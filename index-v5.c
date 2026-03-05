#define USE_THE_REPOSITORY_VARIABLE

#include "git-compat-util.h"
#include "abspath.h"
#include "cache-tree.h"
#include "config.h"
#include "dir.h"
#include "environment.h"
#include "ewah/ewok.h"
#include "fsmonitor-ll.h"
#include "gettext.h"
#include "git-zlib.h"
#include "hashmap.h"
#include "index-v5.h"
#include "lockfile.h"
#include "mem-pool.h"
#include "parse.h"
#include "path.h"
#include "read-cache.h"
#include "repo-settings.h"
#include "repository.h"
#include "resolve-undo.h"
#include "thread-utils.h"
#include "split-index.h"
#include "sparse-index.h"
#include "tempfile.h"
#include "tree.h"

_Static_assert(sizeof(struct v5_disk_entry) == INDEX_V5_ENTRY_SIZE,
	       "v5_disk_entry must be exactly 88 bytes");
_Static_assert(sizeof(struct v5_base_header) == INDEX_V5_BASE_HEADER_SIZE,
	       "v5_base_header must be exactly 64 bytes");
_Static_assert(sizeof(struct v5_delta_header) == INDEX_V5_DELTA_HEADER_SIZE,
	       "v5_delta_header must be exactly 32 bytes");
_Static_assert(GIT_MAX_RAWSZ <= 32,
	       "v5 on-disk OID field is fixed at 32 bytes");

struct v5_replacement {
	uint32_t base_index;
	struct cache_entry *ce;
	unsigned int inherit_name : 1;
};

struct v5_delta_plan {
	struct v5_replacement *replacements;
	size_t nr_replacements;
	size_t alloc_replacements;

	struct cache_entry **additions;
	size_t nr_additions;
	size_t alloc_additions;

	uint8_t *delete_bitmap;
	uint32_t delete_bitmap_size;
	uint32_t nr_deletions;
};

struct v5_materialize_item {
	const struct v5_disk_entry *de;
	const char *name_table;
	uint32_t ce_index;
};

struct v5_materialize_thread {
	pthread_t thread;
	const struct index_v5_state *v5;
	const struct v5_materialize_item *items;
	uint32_t count;
	struct mem_pool pool;
	struct cache_entry **out;
	int error;
};

#define INDEX_V5_THREAD_COST 10000

static uint32_t v5_next_power_of_two(uint32_t value)
{
	if (!value)
		return 1;
	value--;
	value |= value >> 1;
	value |= value >> 2;
	value |= value >> 4;
	value |= value >> 8;
	value |= value >> 16;
	return value + 1;
}

static uint32_t v5_hash_table_slots(uint32_t entry_count)
{
	uint64_t desired;
	if (!entry_count)
		return 0;
	desired = ((uint64_t)entry_count * 4 + 2) / 3;
	if (desired > UINT32_MAX)
		desired = UINT32_MAX;
	return v5_next_power_of_two((uint32_t)desired);
}

static int v5_hash_table_is_power_of_two(uint32_t value)
{
	return value && !(value & (value - 1));
}

static int v5_build_hash_table(const struct cache_entry *const *cache,
			       uint32_t entry_count,
			       uint32_t *table,
			       uint32_t table_slots,
			       int case_folded)
{
	uint32_t i;

	if (!table_slots)
		return 0;
	memset(table, 0xFF, (size_t)table_slots * sizeof(*table));

	for (i = 0; i < entry_count; i++) {
		const struct cache_entry *ce = cache[i];
		uint32_t hash = case_folded ? memihash(ce->name, ce_namelen(ce))
					   : memhash(ce->name, ce_namelen(ce));
		uint32_t slot = hash & (table_slots - 1);
		while (table[slot] != UINT32_MAX)
			slot = (slot + 1) & (table_slots - 1);
		table[slot] = i;
	}

	return 0;
}

static int v5_name_stage_compare(const char *name1, int len1, int stage1,
				 const char *name2, int len2, int stage2)
{
	int cmp = name_compare(name1, len1, name2, len2);
	if (cmp)
		return cmp;
	if (stage1 < stage2)
		return -1;
	if (stage1 > stage2)
		return 1;
	return 0;
}

static unsigned int v5_read_compat_index_version(const char *index_path)
{
	struct cache_header hdr;
	int fd;

	fd = open(index_path, O_RDONLY);
	if (fd < 0)
		return 0;
	if (read_in_full(fd, &hdr, sizeof(hdr)) != sizeof(hdr)) {
		close(fd);
		return 0;
	}
	close(fd);

	if (ntohl(hdr.hdr_signature) != CACHE_SIGNATURE)
		return 0;
	if (ntohl(hdr.hdr_version) < INDEX_FORMAT_LB ||
	    ntohl(hdr.hdr_version) > INDEX_FORMAT_UB)
		return 0;
	return ntohl(hdr.hdr_version);
}

static int v5_verify_checksum(const void *data, size_t data_size,
			      int skip_hash, const char *path)
{
	uint32_t expected, actual;
	const unsigned char *p = data;

	if (data_size < sizeof(expected))
		return error(_("index-v5: %s is too small"), path);
	if (skip_hash)
		return 0;

	memcpy(&expected, p + data_size - sizeof(expected), sizeof(expected));
	actual = crc32(0, (const Bytef *)p, data_size - sizeof(expected));
	if (actual != expected)
		return error(_("index-v5: checksum mismatch in %s"), path);
	return 0;
}

static int v5_name_in_bounds(uint32_t name_offset, uint32_t name_len,
			     size_t name_table_size)
{
	if ((size_t)name_offset >= name_table_size)
		return 0;
	if ((size_t)name_len >= name_table_size - (size_t)name_offset)
		return 0;
	return 1;
}

static int v5_name_matches_base(const struct cache_entry *ce,
				const struct v5_disk_entry *base_de,
				const char *base_name_table)
{
	if (ce_namelen(ce) != base_de->name_len)
		return 0;
	return !memcmp(ce->name,
		       base_name_table + base_de->name_offset,
		       base_de->name_len);
}

static int v5_base_entry_matches_ce(const struct index_v5_state *v5,
				    uint32_t base_index,
				    const struct cache_entry *ce)
{
	const struct v5_disk_entry *base_de = &v5->base_entries[base_index];

	if ((base_de->ce_flags & CE_STAGEMASK) != (ce->ce_flags & CE_STAGEMASK))
		return 0;
	return v5_name_matches_base(ce, base_de, v5->base_name_table);
}

static int v5_find_base_index(const struct index_v5_state *v5,
			      const struct cache_entry *ce)
{
	if (v5->base_hash_table_valid && v5->base_hash_table_slots) {
		uint32_t hash = v5->case_folded_hash ?
			memihash(ce->name, ce_namelen(ce)) :
			memhash(ce->name, ce_namelen(ce));
		uint32_t slot = hash & (v5->base_hash_table_slots - 1);

		while (v5->base_hash_table[slot] != UINT32_MAX) {
			uint32_t base_index = v5->base_hash_table[slot];

			if (base_index < v5->base_entry_count &&
			    v5_base_entry_matches_ce(v5, base_index, ce))
				return base_index;
			slot = (slot + 1) & (v5->base_hash_table_slots - 1);
		}
		return -1;
	}

	{
		uint32_t left = 0;
		uint32_t right = v5->base_entry_count;
		int stage = ce_stage(ce);

		while (left < right) {
			uint32_t mid = left + (right - left) / 2;
			const struct v5_disk_entry *base_de = &v5->base_entries[mid];
			const char *base_name = v5->base_name_table + base_de->name_offset;
			int base_stage = (base_de->ce_flags & CE_STAGEMASK) >> CE_STAGESHIFT;
			int cmp = v5_name_stage_compare(ce->name, ce_namelen(ce), stage,
							base_name, base_de->name_len, base_stage);

			if (cmp < 0)
				right = mid;
			else if (cmp > 0)
				left = mid + 1;
			else
				return mid;
		}
	}

	return -1;
}

static int v5_entry_changed(const struct cache_entry *ce,
			    const struct v5_disk_entry *de)
{
	uint32_t persistent_flags;

	if (ce->ce_stat_data.sd_ctime.sec != de->sd_ctime_sec)
		return 1;
	if (ce->ce_stat_data.sd_ctime.nsec != de->sd_ctime_nsec)
		return 1;
	if (ce->ce_stat_data.sd_mtime.sec != de->sd_mtime_sec)
		return 1;
	if (ce->ce_stat_data.sd_mtime.nsec != de->sd_mtime_nsec)
		return 1;
	if (ce->ce_stat_data.sd_dev != de->sd_dev)
		return 1;
	if (ce->ce_stat_data.sd_ino != de->sd_ino)
		return 1;
	if (ce->ce_stat_data.sd_uid != de->sd_uid)
		return 1;
	if (ce->ce_stat_data.sd_gid != de->sd_gid)
		return 1;
	if (ce->ce_stat_data.sd_size != de->sd_size)
		return 1;
	if (ce->ce_mode != de->ce_mode)
		return 1;

	persistent_flags = ce->ce_flags & (CE_STAGEMASK | CE_VALID |
					   CE_INTENT_TO_ADD | CE_SKIP_WORKTREE);
	if (persistent_flags != de->ce_flags)
		return 1;

	if (memcmp(ce->oid.hash, de->oid, the_hash_algo->rawsz))
		return 1;

	return 0;
}

static void v5_write_disk_entry(struct v5_disk_entry *de,
				const struct cache_entry *ce,
				uint32_t name_offset)
{
	de->sd_ctime_sec = ce->ce_stat_data.sd_ctime.sec;
	de->sd_ctime_nsec = ce->ce_stat_data.sd_ctime.nsec;
	de->sd_mtime_sec = ce->ce_stat_data.sd_mtime.sec;
	de->sd_mtime_nsec = ce->ce_stat_data.sd_mtime.nsec;
	de->sd_dev = ce->ce_stat_data.sd_dev;
	de->sd_ino = ce->ce_stat_data.sd_ino;
	de->sd_uid = ce->ce_stat_data.sd_uid;
	de->sd_gid = ce->ce_stat_data.sd_gid;
	de->sd_size = ce->ce_stat_data.sd_size;
	de->ce_mode = ce->ce_mode;
	de->ce_flags = ce->ce_flags & (CE_STAGEMASK | CE_VALID |
				      CE_INTENT_TO_ADD | CE_SKIP_WORKTREE);
	de->name_offset = name_offset;
	de->name_len = ce_namelen(ce);
	memset(de->oid, 0, sizeof(de->oid));
	memcpy(de->oid, ce->oid.hash, the_hash_algo->rawsz);
	de->_pad = 0;
}

static int v5_write_and_crc(int fd, const void *buf, size_t len, uint32_t *crc)
{
	if (write_in_full(fd, buf, len) != (ssize_t)len)
		return -1;
	*crc = crc32(*crc, (const Bytef *)buf, len);
	return 0;
}

static int v5_check_base_structural(const struct v5_base_header *hdr,
				    size_t base_size,
				    size_t *name_table_size,
				    size_t *entry_bytes)
{
	size_t content_size = base_size - sizeof(uint32_t);
	size_t entries_end;
	size_t name_end = content_size;
	size_t hash_table_end = 0;

	if (memcmp(hdr->magic, INDEX_V5_BASE_MAGIC, sizeof(hdr->magic)))
		return error(_("index-v5: bad base signature"));
	if (hdr->format_version > INDEX_V5_FORMAT_VERSION)
		return INDEX_V5_READ_UNAVAILABLE;
	if (hdr->format_version != INDEX_V5_FORMAT_VERSION)
		return error(_("index-v5: unsupported base format version %u"),
			     hdr->format_version);
	if (hdr->_reserved)
		return error(_("index-v5: non-zero reserved bits in base header"));
	if (hdr->header_size != INDEX_V5_BASE_HEADER_SIZE)
		return error(_("index-v5: unsupported base header size %u"),
			     hdr->header_size);
	if (hdr->hash_algo != the_hash_algo->format_id)
		return error(_("index-v5: hash algorithm mismatch"));

	*entry_bytes = st_mult((size_t)hdr->entry_count, sizeof(struct v5_disk_entry));
	entries_end = st_add((size_t)hdr->header_size, *entry_bytes);
	if (entries_end > content_size)
		return error(_("index-v5: base entries out of bounds"));
	if (hdr->name_table_offset < entries_end ||
	    hdr->name_table_offset > content_size)
		return error(_("index-v5: invalid base name table offset"));
	if (!!hdr->hash_table_offset != !!hdr->hash_table_slots)
		return error(_("index-v5: hash table offset/slot mismatch"));
	if (hdr->hash_table_offset) {
		size_t hash_table_bytes;

		if (!v5_hash_table_is_power_of_two(hdr->hash_table_slots))
			return error(_("index-v5: hash table slots must be a power of 2"));
		hash_table_bytes = st_mult((size_t)hdr->hash_table_slots,
					  sizeof(uint32_t));
		hash_table_end = st_add((size_t)hdr->hash_table_offset,
				       hash_table_bytes);
		if (hdr->hash_table_offset < hdr->name_table_offset ||
		    hash_table_end > content_size)
			return error(_("index-v5: invalid base hash table bounds"));
		if (hdr->hash_table_offset < name_end)
			name_end = hdr->hash_table_offset;
	}
	if (hdr->extensions_offset) {
		if (hdr->extensions_offset >= content_size)
			return error(_("index-v5: invalid base extensions offset"));
		if (hdr->hash_table_offset && hdr->extensions_offset < hash_table_end)
			return error(_("index-v5: base extensions overlap hash table"));
		if (hdr->extensions_offset > hdr->name_table_offset &&
		    hdr->extensions_offset < name_end)
			name_end = hdr->extensions_offset;
	}
	if (name_end < hdr->name_table_offset)
		return error(_("index-v5: invalid base name table bounds"));
	*name_table_size = name_end - (size_t)hdr->name_table_offset;
	return 0;
}

static int v5_validate_base_entries(const struct index_v5_state *v5)
{
	uint32_t i;
	for (i = 0; i < v5->base_entry_count; i++) {
		const struct v5_disk_entry *de = &v5->base_entries[i];
		const char *name;

		if (!v5_name_in_bounds(de->name_offset, de->name_len,
					      v5->base_name_table_size))
			return error(_("index-v5: base name out of bounds"));
		name = v5->base_name_table + de->name_offset;
		if (name[de->name_len])
			return error(_("index-v5: base name is not NUL terminated"));
		if (de->_pad)
			return error(_("index-v5: base entry padding must be zero"));
		if (de->ce_flags & ~(CE_STAGEMASK | CE_VALID |
				    CE_INTENT_TO_ADD | CE_SKIP_WORKTREE))
			return error(_("index-v5: base entry has unsupported flags"));
	}
	return 0;
}

static int v5_check_delta_structural(struct index_v5_state *v5,
				     const struct v5_delta_header *hdr,
				     size_t delta_size)
{
	size_t content_size = delta_size - sizeof(uint32_t);
	size_t offset = sizeof(*hdr);
	size_t indices_bytes, replacement_bytes, addition_bytes;
	size_t expected_bitmap_size = (v5->base_entry_count + 7) / 8;
	size_t name_table_size;

	if (memcmp(hdr->magic, INDEX_V5_DELTA_MAGIC, sizeof(hdr->magic)))
		return error(_("index-v5: bad delta signature"));
	if (hdr->format_version != INDEX_V5_FORMAT_VERSION)
		return error(_("index-v5: unsupported delta format version %u"),
			     hdr->format_version);
	if (hdr->_reserved)
		return error(_("index-v5: non-zero reserved bits in delta header"));
	if (hdr->base_generation != v5->base_generation)
		return INDEX_V5_READ_UNAVAILABLE;

	indices_bytes = st_mult((size_t)hdr->num_replacements, sizeof(uint32_t));
	replacement_bytes = st_mult((size_t)hdr->num_replacements,
				   sizeof(struct v5_disk_entry));
	addition_bytes = st_mult((size_t)hdr->num_additions,
				 sizeof(struct v5_disk_entry));

	offset = st_add(offset, indices_bytes);
	if (offset > content_size)
		return error(_("index-v5: delta replacement index array out of bounds"));
	offset = st_add(offset, replacement_bytes);
	if (offset > content_size)
		return error(_("index-v5: delta replacement entry array out of bounds"));
	offset = st_add(offset, addition_bytes);
	if (offset > content_size)
		return error(_("index-v5: delta additions array out of bounds"));

	if (hdr->delete_bitmap_size && hdr->delete_bitmap_size != expected_bitmap_size)
		return error(_("index-v5: delta delete bitmap has unexpected size"));
	if (hdr->delete_bitmap_size > content_size - offset)
		return error(_("index-v5: delta delete bitmap out of bounds"));

	name_table_size = content_size - offset - hdr->delete_bitmap_size;

	v5->num_replacements = hdr->num_replacements;
	v5->num_additions = hdr->num_additions;
	v5->delete_bitmap_size = hdr->delete_bitmap_size;
	v5->delta_base_generation = hdr->base_generation;

	v5->delta_replacement_indices = (const uint32_t *)
		((const char *)v5->delta_mmap + sizeof(*hdr));
	v5->delta_replacements = (const struct v5_disk_entry *)
		((const char *)v5->delta_replacement_indices + indices_bytes);
	v5->delta_additions = (const struct v5_disk_entry *)
		((const char *)v5->delta_replacements + replacement_bytes);
	v5->delta_name_table = (const char *)v5->delta_additions + addition_bytes;
	v5->delta_name_table_size = name_table_size;
	if (hdr->delete_bitmap_size)
		v5->delta_delete_bitmap = (const uint8_t *)
			(v5->delta_name_table + name_table_size);
	else
		v5->delta_delete_bitmap = NULL;

	return 0;
}

static int v5_validate_delta_entries(const struct index_v5_state *v5)
{
	uint32_t i;
	uint32_t previous = 0;
	int have_previous = 0;

	for (i = 0; i < v5->num_replacements; i++) {
		uint32_t base_index = v5->delta_replacement_indices[i];
		const struct v5_disk_entry *de = &v5->delta_replacements[i];

		if (base_index >= v5->base_entry_count)
			return error(_("index-v5: replacement index out of bounds"));
		if (have_previous && base_index <= previous)
			return error(_("index-v5: replacement indices must be sorted"));
		have_previous = 1;
		previous = base_index;

		if (de->name_offset == INDEX_V5_NAME_INHERIT)
			continue;
		if (!v5_name_in_bounds(de->name_offset, de->name_len,
					      v5->delta_name_table_size))
			return error(_("index-v5: replacement name out of bounds"));
		if (v5->delta_name_table[de->name_offset + de->name_len])
			return error(_("index-v5: replacement name is not NUL terminated"));
	}

	for (i = 0; i < v5->num_additions; i++) {
		const struct v5_disk_entry *de = &v5->delta_additions[i];
		if (de->name_offset == INDEX_V5_NAME_INHERIT)
			return error(_("index-v5: additions cannot inherit names"));
		if (!v5_name_in_bounds(de->name_offset, de->name_len,
					      v5->delta_name_table_size))
			return error(_("index-v5: addition name out of bounds"));
		if (v5->delta_name_table[de->name_offset + de->name_len])
			return error(_("index-v5: addition name is not NUL terminated"));
	}

	return 0;
}

static int v5_delta_entry_cmp_with_base(const struct index_v5_state *v5,
					const struct v5_disk_entry *delta_de,
					const struct v5_disk_entry *base_de)
{
	const char *delta_name = v5->delta_name_table + delta_de->name_offset;
	const char *base_name = v5->base_name_table + base_de->name_offset;
	int delta_stage = (delta_de->ce_flags & CE_STAGEMASK) >> CE_STAGESHIFT;
	int base_stage = (base_de->ce_flags & CE_STAGEMASK) >> CE_STAGESHIFT;

	return v5_name_stage_compare(delta_name, delta_de->name_len, delta_stage,
				     base_name, base_de->name_len, base_stage);
}

static int v5_base_entry_deleted(const struct index_v5_state *v5, uint32_t base_index)
{
	if (!v5->delete_bitmap_size)
		return 0;
	return !!(v5->delta_delete_bitmap[base_index / 8] &
		  (1u << (base_index % 8)));
}

static struct cache_entry *v5_materialize_entry(struct mem_pool *pool,
					const struct index_v5_state *v5,
					const struct v5_disk_entry *de,
					const char *name_table,
					uint32_t ce_index)
{
	const char *name;
	uint32_t name_len;
	struct cache_entry *ce;

	if (de->name_offset == INDEX_V5_NAME_INHERIT) {
		uint32_t base_index;
		const struct v5_disk_entry *base_de;

		if (!ce_index)
			return NULL;
		base_index = ce_index - 1;
		if (base_index >= v5->base_entry_count)
			return NULL;
		base_de = &v5->base_entries[base_index];
		name_len = base_de->name_len;
		name = v5->base_name_table + base_de->name_offset;
	} else {
		name_len = de->name_len;
		name = name_table + de->name_offset;
	}

	ce = make_empty_transient_cache_entry(name_len, pool);
	ce->ce_stat_data.sd_ctime.sec = de->sd_ctime_sec;
	ce->ce_stat_data.sd_ctime.nsec = de->sd_ctime_nsec;
	ce->ce_stat_data.sd_mtime.sec = de->sd_mtime_sec;
	ce->ce_stat_data.sd_mtime.nsec = de->sd_mtime_nsec;
	ce->ce_stat_data.sd_dev = de->sd_dev;
	ce->ce_stat_data.sd_ino = de->sd_ino;
	ce->ce_stat_data.sd_uid = de->sd_uid;
	ce->ce_stat_data.sd_gid = de->sd_gid;
	ce->ce_stat_data.sd_size = de->sd_size;
	ce->ce_mode = de->ce_mode;
	ce->ce_flags = de->ce_flags;
	ce->ce_namelen = name_len;
	ce->index = 0;
	memcpy(ce->name, name, name_len + 1);
	oidread(&ce->oid, de->oid, the_repository->hash_algo);

	return ce;
}

static void *v5_materialize_thread(void *data)
{
	struct v5_materialize_thread *t = data;
	uint32_t i;

	CALLOC_ARRAY(t->out, t->count);
	for (i = 0; i < t->count; i++) {
		const struct v5_materialize_item *item = &t->items[i];

		t->out[i] = v5_materialize_entry(&t->pool, t->v5, item->de,
						 item->name_table, item->ce_index);
		if (!t->out[i]) {
			t->error = 1;
			break;
		}
	}

	return NULL;
}

static unsigned int v5_materialize_thread_count(uint32_t nr_items)
{
	int nr_threads;
	unsigned long thread_cost;

	if (!HAVE_THREADS)
		return 1;

	if (repo_config_get_index_threads(the_repository, &nr_threads))
		nr_threads = 1;

	if (!nr_threads)
		nr_threads = online_cpus();
	if (nr_threads < 1)
		nr_threads = 1;

	thread_cost = git_env_ulong("GIT_TEST_INDEX_V5_THREAD_COST",
				    INDEX_V5_THREAD_COST);
	if (!thread_cost)
		thread_cost = INDEX_V5_THREAD_COST;

	if (nr_threads > (int)(nr_items / thread_cost))
		nr_threads = nr_items / thread_cost;
	if (nr_threads < 1)
		nr_threads = 1;

	return nr_threads;
}

static int v5_materialize_entries(struct index_state *istate,
				  const struct index_v5_state *v5,
				  const struct v5_materialize_item *items,
				  uint32_t nr_items)
{
	unsigned int nr_threads;
	unsigned int t, started = 0;
	uint32_t out = 0;
	struct v5_materialize_thread *threads = NULL;
	int ret = 0;

	if (!istate->ce_mem_pool) {
		CALLOC_ARRAY(istate->ce_mem_pool, 1);
		mem_pool_init(istate->ce_mem_pool, 0);
	}

	if (!nr_items)
		return 0;

	nr_threads = v5_materialize_thread_count(nr_items);
	if (nr_threads > nr_items)
		nr_threads = nr_items;

	if (nr_threads <= 1) {
		for (out = 0; out < nr_items; out++) {
			const struct v5_materialize_item *item = &items[out];
			struct cache_entry *ce;

			ce = v5_materialize_entry(istate->ce_mem_pool, v5, item->de,
						  item->name_table, item->ce_index);
			if (!ce)
				return error(_("index-v5: malformed entry data"));
			istate->cache[out] = ce;
			if (S_ISSPARSEDIR(ce->ce_mode))
				istate->sparse_index = INDEX_COLLAPSED;
		}
		return 0;
	}

	CALLOC_ARRAY(threads, nr_threads);

	{
		uint32_t start = 0;
		uint32_t base_count = nr_items / nr_threads;
		uint32_t remainder = nr_items % nr_threads;

		for (t = 0; t < nr_threads; t++) {
			uint32_t count = base_count + (t < remainder);

			threads[t].v5 = v5;
			threads[t].items = items + start;
			threads[t].count = count;
			mem_pool_init(&threads[t].pool, 0);
			start += count;

			if (pthread_create(&threads[t].thread, NULL,
					   v5_materialize_thread, &threads[t])) {
				ret = error(_("index-v5: failed to spawn materialization thread"));
				goto join_threads;
			}
			started++;
		}
	}

join_threads:
	for (t = 0; t < started; t++)
		pthread_join(threads[t].thread, NULL);

	if (ret)
		goto cleanup;

	for (t = 0; t < started; t++) {
		if (threads[t].error) {
			ret = error(_("index-v5: malformed entry data"));
			goto cleanup;
		}
	}

	for (t = 0; t < started; t++) {
		uint32_t i;
		for (i = 0; i < threads[t].count; i++) {
			struct cache_entry *ce = threads[t].out[i];
			istate->cache[out++] = ce;
			if (S_ISSPARSEDIR(ce->ce_mode))
				istate->sparse_index = INDEX_COLLAPSED;
		}
		mem_pool_combine(istate->ce_mem_pool, &threads[t].pool);
	}

cleanup:
	for (t = 0; t < started; t++) {
		if (ret)
			mem_pool_discard(&threads[t].pool, 0);
		free(threads[t].out);
	}
	for (; t < nr_threads; t++)
		mem_pool_discard(&threads[t].pool, 0);
	free(threads);

	return ret;
}

static int v5_same_cache_entry_identity(const struct cache_entry *a,
					const struct cache_entry *b)
{
	if (ce_namelen(a) != ce_namelen(b))
		return 0;
	if ((a->ce_flags & CE_STAGEMASK) != (b->ce_flags & CE_STAGEMASK))
		return 0;
	return !memcmp(a->name, b->name, ce_namelen(a));
}

static void v5_fsmonitor_mark_dirty(size_t pos, void *payload)
{
	struct index_state *istate = payload;

	if (pos < istate->cache_nr)
		istate->cache[pos]->ce_flags &= ~CE_FSMONITOR_VALID;
}

static void v5_import_compat_extensions(struct index_state *istate)
{
	struct repository *repo = istate->repo;
	struct index_state compat = INDEX_STATE_INIT(repo);
	unsigned int i;
	int entries_match = 1;

	if (do_read_index(&compat, repo->index_file, 1) < 0)
		goto out;

	cache_tree_free(&istate->cache_tree);
	istate->cache_tree = compat.cache_tree;
	compat.cache_tree = NULL;

	resolve_undo_clear_index(istate);
	istate->resolve_undo = compat.resolve_undo;
	compat.resolve_undo = NULL;

	free_untracked_cache(istate->untracked);
	istate->untracked = compat.untracked;
	compat.untracked = NULL;

	remove_fsmonitor(istate);
	istate->fsmonitor_last_update = compat.fsmonitor_last_update;
	compat.fsmonitor_last_update = NULL;
	istate->fsmonitor_dirty = compat.fsmonitor_dirty;
	compat.fsmonitor_dirty = NULL;
	istate->fsmonitor_has_run_once = compat.fsmonitor_has_run_once;

	if (compat.cache_nr != istate->cache_nr)
		entries_match = 0;
	for (i = 0; entries_match && i < istate->cache_nr; i++) {
		if (!v5_same_cache_entry_identity(compat.cache[i], istate->cache[i]))
			entries_match = 0;
	}
	if (entries_match && istate->fsmonitor_last_update) {
		for (i = 0; i < istate->cache_nr; i++) {
			if (S_ISGITLINK(istate->cache[i]->ce_mode))
				continue;
			istate->cache[i]->ce_flags |= CE_FSMONITOR_VALID;
		}
		if (istate->fsmonitor_dirty)
			ewah_each_bit(istate->fsmonitor_dirty,
				      v5_fsmonitor_mark_dirty,
				      istate);
	}

out:
	release_index(&compat);
}

void index_v5_release_state(struct index_state *istate)
{
	if (!istate || !istate->v5)
		return;

	if (istate->v5->base_mmap)
		munmap(istate->v5->base_mmap, istate->v5->base_mmap_size);
	if (istate->v5->delta_mmap)
		munmap(istate->v5->delta_mmap, istate->v5->delta_mmap_size);
	FREE_AND_NULL(istate->v5);
}

int should_use_index_v5(struct repository *repo, const char *path)
{
	char *canonical_index, *canonical_real = NULL, *path_real = NULL;
	int enabled;

	if (!repo || !repo->index_file || !path)
		return 0;

	canonical_index = xstrfmt("%s/index", repo->gitdir);
	path_real = real_pathdup(path, 0);
	canonical_real = real_pathdup(canonical_index, 0);
	if (path_real && canonical_real)
		enabled = !fspathcmp(path_real, canonical_real);
	else
		enabled = !fspathcmp(path, canonical_index);
	if (enabled) {
		const char *env_index = getenv("GIT_INDEX_FILE");
		if (env_index && *env_index) {
			char *env_real = real_pathdup(env_index, 0);
			if (env_real && canonical_real)
				enabled = !fspathcmp(env_real, canonical_real);
			else
				enabled = !fspathcmp(env_index, canonical_index);
			free(env_real);
		}
	}
	free(path_real);
	free(canonical_real);
	free(canonical_index);
	if (!enabled)
		return 0;

	if (git_env_bool("GIT_TEST_INDEX_V5", 0))
		return 1;
	prepare_repo_settings(repo);
	return !!repo->settings.index_use_v5;
}

int index_v5_read(struct index_state *istate, const char *base_path,
		  const char *delta_path)
{
	struct index_v5_state *v5;
	struct stat base_st, delta_st, compat_st;
	int have_compat_st = 0;
	int fd = -1;
	int skip_hash;
	const struct v5_base_header *base_hdr;
	size_t base_entry_bytes = 0;
	size_t base_name_table_size = 0;
	int has_delta = 0;
	uint32_t i, r, a, out;
	struct v5_materialize_item *items = NULL;
	int ret;

	CALLOC_ARRAY(v5, 1);
	prepare_repo_settings(istate->repo);
	skip_hash = istate->repo->settings.index_skip_hash;

	if (istate->repo->settings.index_v5_dual_write) {
		if (stat(istate->repo->index_file, &compat_st)) {
			if (errno == ENOENT) {
				free(v5);
				return INDEX_V5_READ_UNAVAILABLE;
			}
			free(v5);
			return error_errno(_("index-v5: cannot stat %s"),
					 istate->repo->index_file);
		}
		have_compat_st = 1;
	}

	fd = open(base_path, O_RDONLY);
	if (fd < 0) {
		if (errno == ENOENT) {
			free(v5);
			return INDEX_V5_READ_UNAVAILABLE;
		}
		free(v5);
		return error_errno(_("index-v5: cannot open %s"), base_path);
	}

	if (fstat(fd, &base_st)) {
		ret = error_errno(_("index-v5: cannot stat %s"), base_path);
		goto fail;
	}
	if (base_st.st_size < INDEX_V5_BASE_HEADER_SIZE + (off_t)sizeof(uint32_t)) {
		ret = error(_("index-v5: base file is too small"));
		goto fail;
	}

	v5->base_mmap_size = xsize_t(base_st.st_size);
	v5->base_mmap = xmmap_gently(NULL, v5->base_mmap_size,
				     PROT_READ | PROT_WRITE,
				     MAP_PRIVATE, fd, 0);
	close(fd);
	fd = -1;
	if (v5->base_mmap == MAP_FAILED) {
		v5->base_mmap = NULL;
		ret = error_errno(_("index-v5: unable to map %s%s"),
				 base_path, mmap_os_err());
		goto fail;
	}

	ret = v5_verify_checksum(v5->base_mmap, v5->base_mmap_size,
				skip_hash, base_path);
	if (ret)
		goto fail;

	base_hdr = (const struct v5_base_header *)v5->base_mmap;
	ret = v5_check_base_structural(base_hdr, v5->base_mmap_size,
				       &base_name_table_size,
				       &base_entry_bytes);
	if (ret == INDEX_V5_READ_UNAVAILABLE)
		goto unavailable;
	if (ret)
		goto fail;

	v5->base_generation = base_hdr->generation;
	v5->base_entry_count = base_hdr->entry_count;
	v5->hash_algo = base_hdr->hash_algo;
	v5->flags = base_hdr->flags;
	v5->case_folded_hash = !!(base_hdr->flags & INDEX_V5_FLAG_CASE_FOLDED_HASH);
	v5->base_entries = (const struct v5_disk_entry *)
		((const char *)v5->base_mmap + base_hdr->header_size);
	v5->base_name_table = (const char *)v5->base_mmap +
		(size_t)base_hdr->name_table_offset;
	v5->base_name_table_size = base_name_table_size;
	if (base_hdr->hash_table_offset && base_hdr->hash_table_slots) {
		v5->base_hash_table = (const uint32_t *)
			((const char *)v5->base_mmap + base_hdr->hash_table_offset);
		v5->base_hash_table_slots = base_hdr->hash_table_slots;
		v5->base_hash_table_valid = 1;
	}
	v5->base_inode = (uint64_t)base_st.st_ino;
	v5->base_dev = (uint64_t)base_st.st_dev;

	ret = v5_validate_base_entries(v5);
	if (ret)
		goto fail;

	fd = open(delta_path, O_RDONLY);
	if (fd >= 0)
		has_delta = 1;
	else if (errno != ENOENT) {
		ret = error_errno(_("index-v5: cannot open %s"), delta_path);
		goto fail;
	}

	if (has_delta) {
		const struct v5_delta_header *delta_hdr;

		if (fstat(fd, &delta_st)) {
			ret = error_errno(_("index-v5: cannot stat %s"), delta_path);
			goto fail;
		}
		if (delta_st.st_size < INDEX_V5_DELTA_HEADER_SIZE + (off_t)sizeof(uint32_t)) {
			ret = error(_("index-v5: delta file is too small"));
			goto fail;
		}
		v5->delta_mmap_size = xsize_t(delta_st.st_size);
		v5->delta_mmap = xmmap_gently(NULL, v5->delta_mmap_size,
					      PROT_READ, MAP_PRIVATE, fd, 0);
		close(fd);
		fd = -1;
		if (v5->delta_mmap == MAP_FAILED) {
			v5->delta_mmap = NULL;
			ret = error_errno(_("index-v5: unable to map %s%s"),
					 delta_path, mmap_os_err());
			goto fail;
		}
		ret = v5_verify_checksum(v5->delta_mmap, v5->delta_mmap_size,
					skip_hash, delta_path);
		if (ret)
			goto fail;

		delta_hdr = (const struct v5_delta_header *)v5->delta_mmap;
		ret = v5_check_delta_structural(v5, delta_hdr, v5->delta_mmap_size);
		if (ret == INDEX_V5_READ_UNAVAILABLE) {
			munmap(v5->delta_mmap, v5->delta_mmap_size);
			v5->delta_mmap = NULL;
			v5->delta_mmap_size = 0;
			v5->num_replacements = 0;
			v5->num_additions = 0;
			v5->delete_bitmap_size = 0;
			v5->delta_replacement_indices = NULL;
			v5->delta_replacements = NULL;
			v5->delta_additions = NULL;
			v5->delta_name_table = NULL;
			v5->delta_name_table_size = 0;
			v5->delta_delete_bitmap = NULL;
			has_delta = 0;
		} else if (ret)
			goto fail;
	}

	if (has_delta) {
		ret = v5_validate_delta_entries(v5);
		if (ret)
			goto fail;
	}

	istate->cache_alloc = v5->base_entry_count + v5->num_additions;
	CALLOC_ARRAY(istate->cache, istate->cache_alloc);

	ALLOC_ARRAY(items, istate->cache_alloc);

	out = 0;
	r = 0;
	a = 0;
	for (i = 0; i < v5->base_entry_count; i++) {
		const struct v5_disk_entry *base_de = &v5->base_entries[i];

		while (a < v5->num_additions) {
			const struct v5_disk_entry *add_de = &v5->delta_additions[a];
			int cmp;

			cmp = v5_delta_entry_cmp_with_base(v5, add_de, base_de);
			if (cmp >= 0)
				break;

			items[out].de = add_de;
			items[out].name_table = v5->delta_name_table;
			items[out].ce_index = 0;
			out++;
			a++;
		}

		if (v5_base_entry_deleted(v5, i)) {
			if (r < v5->num_replacements &&
			    v5->delta_replacement_indices[r] == i) {
				ret = error(_("index-v5: base entry is both deleted and replaced"));
				goto fail;
			}
			continue;
		}

		if (r < v5->num_replacements && v5->delta_replacement_indices[r] == i) {
			items[out].de = &v5->delta_replacements[r];
			items[out].name_table = v5->delta_name_table;
			items[out].ce_index = i + 1;
			r++;
		} else {
			items[out].de = base_de;
			items[out].name_table = v5->base_name_table;
			items[out].ce_index = i + 1;
		}
		out++;
	}

	while (a < v5->num_additions) {
		const struct v5_disk_entry *add_de = &v5->delta_additions[a];
		items[out].de = add_de;
		items[out].name_table = v5->delta_name_table;
		items[out].ce_index = 0;
		out++;
		a++;
	}
	if (r != v5->num_replacements) {
		ret = error(_("index-v5: replacement index array did not fully apply"));
		goto fail;
	}

	ret = v5_materialize_entries(istate, v5, items, out);
	if (ret)
		goto fail;
	FREE_AND_NULL(items);

	istate->cache_nr = out;
	istate->initialized = 1;
	if (!istate->version) {
		unsigned int compat_version = 0;

		if (istate->repo->settings.index_v5_dual_write)
			compat_version = v5_read_compat_index_version(istate->repo->index_file);

		if (!compat_version) {
			compat_version = INDEX_FORMAT_LB;
			for (i = 0; i < istate->cache_nr; i++) {
				if (istate->cache[i]->ce_flags & CE_EXTENDED_FLAGS) {
					compat_version = 3;
					break;
				}
			}
		}
		istate->version = compat_version;
	}

	if (has_delta) {
		istate->timestamp.sec = delta_st.st_mtime;
		istate->timestamp.nsec = ST_MTIME_NSEC(delta_st);
	} else {
		istate->timestamp.sec = base_st.st_mtime;
		istate->timestamp.nsec = ST_MTIME_NSEC(base_st);
	}
	if (istate->repo->settings.index_v5_dual_write && have_compat_st) {
		istate->timestamp.sec = compat_st.st_mtime;
		istate->timestamp.nsec = ST_MTIME_NSEC(compat_st);
		v5_import_compat_extensions(istate);
	}

	v5->using_v5 = 1;
	istate->v5 = v5;
	return INDEX_V5_READ_OK;

unavailable:
	FREE_AND_NULL(items);
	if (fd >= 0)
		close(fd);
	if (v5) {
		if (v5->base_mmap)
			munmap(v5->base_mmap, v5->base_mmap_size);
		if (v5->delta_mmap)
			munmap(v5->delta_mmap, v5->delta_mmap_size);
		free(v5);
	}
	return INDEX_V5_READ_UNAVAILABLE;

fail:
	FREE_AND_NULL(items);
	if (fd >= 0)
		close(fd);
	if (istate->ce_mem_pool) {
		mem_pool_discard(istate->ce_mem_pool, should_validate_cache_entries());
		FREE_AND_NULL(istate->ce_mem_pool);
	}
	FREE_AND_NULL(istate->cache);
	istate->cache_nr = 0;
	istate->cache_alloc = 0;
	if (v5) {
		if (v5->base_mmap)
			munmap(v5->base_mmap, v5->base_mmap_size);
		if (v5->delta_mmap)
			munmap(v5->delta_mmap, v5->delta_mmap_size);
		free(v5);
	}
	return INDEX_V5_READ_ERROR;
}

static int v5_plan_replacement_cmp(const void *a_, const void *b_)
{
	const struct v5_replacement *a = a_;
	const struct v5_replacement *b = b_;
	if (a->base_index < b->base_index)
		return -1;
	if (a->base_index > b->base_index)
		return 1;
	return 0;
}

static void v5_clear_delta_plan(struct v5_delta_plan *plan)
{
	FREE_AND_NULL(plan->replacements);
	FREE_AND_NULL(plan->additions);
	FREE_AND_NULL(plan->delete_bitmap);
	memset(plan, 0, sizeof(*plan));
}

static int v5_plan_delta(struct index_state *istate, struct v5_delta_plan *plan)
{
	const struct index_v5_state *v5 = istate->v5;
	size_t referenced_size = (v5->base_entry_count + 7) / 8;
	uint8_t *referenced;
	uint32_t i;

	if (!v5)
		return error(_("index-v5: no v5 state loaded"));

	CALLOC_ARRAY(referenced, referenced_size ? referenced_size : 1);

	for (i = 0; i < istate->cache_nr; i++) {
		struct cache_entry *ce = istate->cache[i];
		int base_index;
		const struct v5_disk_entry *base_de;

		base_index = v5_find_base_index(v5, ce);
		if (base_index < 0)
			goto addition;

		base_de = &v5->base_entries[base_index];

		if (referenced_size)
			referenced[(uint32_t)base_index / 8] |=
				(1u << ((uint32_t)base_index % 8));
		if (v5_entry_changed(ce, base_de)) {
			struct v5_replacement replacement = {
				.base_index = (uint32_t)base_index,
				.ce = ce,
				.inherit_name = 1,
			};
			ALLOC_GROW(plan->replacements,
				   plan->nr_replacements + 1,
				   plan->alloc_replacements);
			plan->replacements[plan->nr_replacements++] = replacement;
		}
		continue;

addition:
		ALLOC_GROW(plan->additions,
			   plan->nr_additions + 1,
			   plan->alloc_additions);
		plan->additions[plan->nr_additions++] = ce;
	}

	if (v5->base_entry_count) {
		CALLOC_ARRAY(plan->delete_bitmap, referenced_size);
		for (i = 0; i < v5->base_entry_count; i++) {
			if (!(referenced[i / 8] & (1u << (i % 8)))) {
				plan->delete_bitmap[i / 8] |= (1u << (i % 8));
				plan->nr_deletions++;
			}
		}
		if (plan->nr_deletions)
			plan->delete_bitmap_size = referenced_size;
		else
			FREE_AND_NULL(plan->delete_bitmap);
	}

	free(referenced);

	if (plan->nr_replacements > 1)
		QSORT(plan->replacements, plan->nr_replacements,
		      v5_plan_replacement_cmp);

	return 0;
}

static void v5_smudge_racy_entries(struct index_state *istate)
{
	uint32_t i;

	for (i = 0; i < istate->cache_nr; i++) {
		struct cache_entry *ce = istate->cache[i];
		struct stat st;

		if (ce_uptodate(ce) || !is_racy_timestamp(istate, ce))
			continue;
		if (lstat(ce->name, &st) < 0)
			continue;
		if (ie_match_stat(istate, ce, &st, 0))
			ce->ce_stat_data.sd_size = 0;
	}
}

static int v5_should_compact(struct index_state *istate,
			     const struct v5_delta_plan *plan)
{
	uint64_t delta_entries;
	uint64_t base_entries;
	int threshold;

	if (!istate->v5 || !istate->v5->base_entry_count)
		return 1;

	prepare_repo_settings(istate->repo);
	threshold = istate->repo->settings.index_v5_compact_threshold;
	if (threshold <= 0)
		return 1;
	if (threshold >= 100)
		return 0;

	delta_entries = (uint64_t)plan->nr_replacements +
		(uint64_t)plan->nr_additions +
		(uint64_t)plan->nr_deletions;
	base_entries = istate->v5->base_entry_count;

	return delta_entries * 100 > base_entries * (uint64_t)threshold;
}

static int v5_write_base_locked(struct index_state *istate,
				uint64_t generation,
				struct lock_file *base_lock)
{
	struct v5_base_header hdr = {
		.header_size = INDEX_V5_BASE_HEADER_SIZE,
		.entry_count = istate->cache_nr,
		.hash_algo = the_hash_algo->format_id,
		.generation = generation,
		.flags = ignore_case ? INDEX_V5_FLAG_CASE_FOLDED_HASH : 0,
		.format_version = INDEX_V5_FORMAT_VERSION,
	};
	uint64_t entry_bytes = (uint64_t)istate->cache_nr *
		(uint64_t)sizeof(struct v5_disk_entry);
	uint64_t name_table_bytes = 0;
	uint32_t table_slots = v5_hash_table_slots(istate->cache_nr);
	size_t table_bytes = table_slots ?
		st_mult((size_t)table_slots, sizeof(uint32_t)) : 0;
	uint32_t *hash_table = NULL;
	uint32_t crc = crc32(0, NULL, 0);
	uint32_t name_offset = 0;
	uint32_t i;
	int fd = get_lock_file_fd(base_lock);

	for (i = 0; i < istate->cache_nr; i++)
		name_table_bytes += ce_namelen(istate->cache[i]) + 1;
	if (name_table_bytes > UINT32_MAX)
		return error(_("index-v5: name table too large"));

	memcpy(hdr.magic, INDEX_V5_BASE_MAGIC, sizeof(hdr.magic));
	hdr.name_table_offset = hdr.header_size + entry_bytes;
	hdr.hash_table_offset = table_slots ?
		hdr.name_table_offset + name_table_bytes : 0;
	hdr.hash_table_slots = table_slots;
	hdr.extensions_offset = 0;

	if (v5_write_and_crc(fd, &hdr, sizeof(hdr), &crc) < 0)
		goto io_error;

	for (i = 0; i < istate->cache_nr; i++) {
		struct v5_disk_entry de;
		struct cache_entry *ce = istate->cache[i];
		uint32_t name_len = ce_namelen(ce) + 1;

		if ((uint64_t)name_offset + name_len > UINT32_MAX)
			return error(_("index-v5: name offset overflow"));
		v5_write_disk_entry(&de, ce, name_offset);
		if (v5_write_and_crc(fd, &de, sizeof(de), &crc) < 0)
			goto io_error;
		name_offset += name_len;
	}
	for (i = 0; i < istate->cache_nr; i++) {
		struct cache_entry *ce = istate->cache[i];
		size_t name_len = ce_namelen(ce) + 1;
		if (v5_write_and_crc(fd, ce->name, name_len, &crc) < 0)
			goto io_error;
	}

	if (table_slots) {
		hash_table = xmalloc(table_bytes);
		if (v5_build_hash_table((const struct cache_entry *const *)istate->cache,
					istate->cache_nr,
					hash_table,
					table_slots,
					!!(hdr.flags & INDEX_V5_FLAG_CASE_FOLDED_HASH))) {
			free(hash_table);
			return error(_("index-v5: unable to build base hash table"));
		}
		if (v5_write_and_crc(fd, hash_table, table_bytes, &crc) < 0)
			goto io_error;
	}

	if (write_in_full(fd, &crc, sizeof(crc)) != (ssize_t)sizeof(crc))
		goto io_error;

	free(hash_table);
	return 0;

io_error:
	free(hash_table);
	return error_errno(_("index-v5: unable to write base file"));
}

static int v5_write_empty_delta_locked(struct lock_file *delta_lock,
				       uint64_t base_generation)
{
	struct v5_delta_header hdr = {
		.base_generation = base_generation,
		.num_replacements = 0,
		.num_additions = 0,
		.delete_bitmap_size = 0,
		.format_version = INDEX_V5_FORMAT_VERSION,
	};
	uint32_t crc = crc32(0, NULL, 0);
	int fd = get_lock_file_fd(delta_lock);

	memcpy(hdr.magic, INDEX_V5_DELTA_MAGIC, sizeof(hdr.magic));
	if (ftruncate(fd, 0) < 0 || lseek(fd, 0, SEEK_SET) < 0)
		return error_errno(_("index-v5: unable to reset delta lockfile"));

	if (v5_write_and_crc(fd, &hdr, sizeof(hdr), &crc) < 0)
		return error_errno(_("index-v5: unable to write empty delta header"));
	if (write_in_full(fd, &crc, sizeof(crc)) != (ssize_t)sizeof(crc))
		return error_errno(_("index-v5: unable to write empty delta checksum"));
	return 0;
}

static int v5_write_delta_locked(struct index_state *istate,
				 struct lock_file *delta_lock,
				 const struct v5_delta_plan *plan)
{
	struct v5_delta_header hdr = {
		.base_generation = istate->v5->base_generation,
		.num_replacements = plan->nr_replacements,
		.num_additions = plan->nr_additions,
		.delete_bitmap_size = plan->delete_bitmap_size,
		.format_version = INDEX_V5_FORMAT_VERSION,
	};
	uint32_t crc = crc32(0, NULL, 0);
	uint32_t i;
	uint32_t name_offset = 0;
	int fd = get_lock_file_fd(delta_lock);

	memcpy(hdr.magic, INDEX_V5_DELTA_MAGIC, sizeof(hdr.magic));
	if (ftruncate(fd, 0) < 0 || lseek(fd, 0, SEEK_SET) < 0)
		return error_errno(_("index-v5: unable to reset delta lockfile"));

	if (v5_write_and_crc(fd, &hdr, sizeof(hdr), &crc) < 0)
		return error_errno(_("index-v5: unable to write delta header"));

	for (i = 0; i < plan->nr_replacements; i++) {
		uint32_t base_index = plan->replacements[i].base_index;
		if (v5_write_and_crc(fd, &base_index, sizeof(base_index), &crc) < 0)
			return error_errno(_("index-v5: unable to write replacement index"));
	}

	for (i = 0; i < plan->nr_replacements; i++) {
		struct v5_disk_entry de;
		uint32_t entry_name_offset;
		struct cache_entry *ce = plan->replacements[i].ce;

		if (plan->replacements[i].inherit_name)
			entry_name_offset = INDEX_V5_NAME_INHERIT;
		else {
			entry_name_offset = name_offset;
			name_offset += ce_namelen(ce) + 1;
		}
		v5_write_disk_entry(&de, ce, entry_name_offset);
		if (v5_write_and_crc(fd, &de, sizeof(de), &crc) < 0)
			return error_errno(_("index-v5: unable to write replacement entry"));
	}

	for (i = 0; i < plan->nr_additions; i++) {
		struct v5_disk_entry de;
		struct cache_entry *ce = plan->additions[i];
		v5_write_disk_entry(&de, ce, name_offset);
		name_offset += ce_namelen(ce) + 1;
		if (v5_write_and_crc(fd, &de, sizeof(de), &crc) < 0)
			return error_errno(_("index-v5: unable to write addition entry"));
	}

	for (i = 0; i < plan->nr_replacements; i++) {
		struct cache_entry *ce;
		size_t name_len;

		if (plan->replacements[i].inherit_name)
			continue;
		ce = plan->replacements[i].ce;
		name_len = ce_namelen(ce) + 1;
		if (v5_write_and_crc(fd, ce->name, name_len, &crc) < 0)
			return error_errno(_("index-v5: unable to write replacement name"));
	}
	for (i = 0; i < plan->nr_additions; i++) {
		struct cache_entry *ce = plan->additions[i];
		size_t name_len = ce_namelen(ce) + 1;
		if (v5_write_and_crc(fd, ce->name, name_len, &crc) < 0)
			return error_errno(_("index-v5: unable to write addition name"));
	}
	if (plan->delete_bitmap_size) {
		if (v5_write_and_crc(fd, plan->delete_bitmap,
				     plan->delete_bitmap_size, &crc) < 0)
			return error_errno(_("index-v5: unable to write delete bitmap"));
	}
	if (write_in_full(fd, &crc, sizeof(crc)) != (ssize_t)sizeof(crc))
		return error_errno(_("index-v5: unable to write delta checksum"));
	return 0;
}

static int v5_compact_locked(struct index_state *istate,
			     struct lock_file *delta_lock)
{
	struct lock_file base_lock = LOCK_INIT;
	char *base_path = repo_git_path(istate->repo, "index-v5-base");
	uint64_t generation = 1;
	int ret;
	struct stat st;

	if (hold_lock_file_for_update(&base_lock, base_path, LOCK_DIE_ON_ERROR) < 0) {
		ret = error_errno(_("index-v5: unable to lock %s"), base_path);
		free(base_path);
		return ret;
	}

	if (istate->v5)
		generation = istate->v5->base_generation + 1;

	ret = v5_write_base_locked(istate, generation, &base_lock);
	if (ret)
		goto out;
	ret = commit_lock_file(&base_lock);
	if (ret)
		goto out;

	ret = v5_write_empty_delta_locked(delta_lock, generation);
	if (ret)
		goto out;

	if (istate->v5)
		istate->v5->base_generation = generation;
	if (!stat(base_path, &st) && istate->v5) {
		istate->v5->base_inode = (uint64_t)st.st_ino;
		istate->v5->base_dev = (uint64_t)st.st_dev;
	}

out:
	if (ret)
		rollback_lock_file(&base_lock);
	free(base_path);
	return ret;
}

static int v5_needs_sparse_recollapse(struct index_state *istate)
{
	unsigned int i;

	if (!is_sparse_index_allowed(istate, 0))
		return 0;

	for (i = 0; i < istate->cache_nr; i++) {
		const struct cache_entry *ce = istate->cache[i];

		if (S_ISSPARSEDIR(ce->ce_mode) || ce_stage(ce))
			continue;
		if (!path_in_sparse_checkout(ce->name, istate))
			return 1;
	}

	return 0;
}

int index_v5_write(struct index_state *istate, unsigned flags)
{
	struct v5_delta_plan plan = { 0 };
	struct lock_file delta_lock = LOCK_INIT;
	char *delta_path;
	int ret;
	int do_compact;
	int recollapse = 0;

	if (!istate->v5 || !istate->v5->using_v5)
		return error(_("index-v5: write requested without active v5 index"));

	delta_path = repo_git_path(istate->repo, "index-v5-delta");
	if (hold_lock_file_for_update(&delta_lock, delta_path, LOCK_DIE_ON_ERROR) < 0) {
		ret = error_errno(_("index-v5: unable to lock %s"), delta_path);
		free(delta_path);
		return ret;
	}

	if (istate->sparse_index != INDEX_EXPANDED)
		recollapse = v5_needs_sparse_recollapse(istate);

	if (istate->sparse_index != INDEX_EXPANDED && recollapse) {
		istate->sparse_index = INDEX_PARTIALLY_SPARSE;
		ret = convert_to_sparse(istate, 0);
		if (ret) {
			warning(_("failed to convert to a sparse-index"));
			goto out;
		}
	}

	v5_smudge_racy_entries(istate);
	ret = v5_plan_delta(istate, &plan);
	if (ret)
		goto out;

	do_compact = v5_should_compact(istate, &plan);

	if (do_compact)
		ret = v5_compact_locked(istate, &delta_lock);
	else
		ret = v5_write_delta_locked(istate, &delta_lock, &plan);
	if (ret)
		goto out;

	if (flags & COMMIT_LOCK)
		ret = commit_lock_file(&delta_lock);
	else {
		rollback_lock_file(&delta_lock);
		ret = 0;
	}

out:
	if (ret)
		rollback_lock_file(&delta_lock);
	v5_clear_delta_plan(&plan);
	free(delta_path);
	return ret;
}

int index_v5_convert_to(struct repository *repo)
{
	struct lock_file delta_lock = LOCK_INIT;
	struct index_state *istate = repo->index;
	char *delta_path = repo_git_path(repo, "index-v5-delta");
	int ret;

	if (!istate->v5) {
		CALLOC_ARRAY(istate->v5, 1);
		istate->v5->using_v5 = 1;
	}

	if (hold_lock_file_for_update(&delta_lock, delta_path, LOCK_DIE_ON_ERROR) < 0) {
		ret = error_errno(_("index-v5: unable to lock %s"), delta_path);
		free(delta_path);
		return ret;
	}

	ret = v5_compact_locked(istate, &delta_lock);
	if (!ret)
		ret = commit_lock_file(&delta_lock);
	if (ret)
		rollback_lock_file(&delta_lock);

	free(delta_path);
	return ret;
}

int index_v5_compact_now(struct repository *repo)
{
	if (!repo->index || !repo->index->v5 || !repo->index->v5->using_v5)
		return error(_("index-v5: cannot compact when v5 is not active"));
	return index_v5_convert_to(repo);
}

int index_v5_remove_files(struct repository *repo)
{
	char *base_path = repo_git_path(repo, "index-v5-base");
	char *delta_path = repo_git_path(repo, "index-v5-delta");
	int ret = 0;

	if (unlink(base_path) && errno != ENOENT)
		ret = error_errno(_("index-v5: cannot remove %s"), base_path);
	if (unlink(delta_path) && errno != ENOENT)
		ret = error_errno(_("index-v5: cannot remove %s"), delta_path);

	free(base_path);
	free(delta_path);
	return ret;
}

int index_v5_verify_index(const struct index_state *istate,
			 const char *base_path, const char *delta_path)
{
	struct stat st;

	if (!istate || !istate->v5 || !istate->v5->using_v5)
		return 0;
	if (stat(base_path, &st))
		return 0;
	if (istate->v5->base_inode &&
	    ((uint64_t)st.st_ino != istate->v5->base_inode ||
	     (uint64_t)st.st_dev != istate->v5->base_dev))
		return 0;
	if (stat(delta_path, &st) && errno != ENOENT)
		return 0;
	return 1;
}
