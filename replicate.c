/*
 * replicate.c - Wire protocol frame builders and snapshot utilities
 *               for the git replicate event stream.
 */
#define USE_THE_REPOSITORY_VARIABLE

#include "git-compat-util.h"
#include "replicate.h"
#include "hash.h"
#include "hex.h"
#include "refs.h"
#include "packfile.h"
#include "repository.h"
#include "strbuf.h"
#include "alloc.h"

#include <sys/time.h>

/*
 * Base64 encoding for JSON output
 */
static const char base64_chars[] =
	"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static void strbuf_add_base64(struct strbuf *sb,
			      const unsigned char *data, size_t len)
{
	size_t i;

	for (i = 0; i < len; i += 3) {
		unsigned int val = data[i] << 16;
		if (i + 1 < len)
			val |= data[i + 1] << 8;
		if (i + 2 < len)
			val |= data[i + 2];

		strbuf_addch(sb, base64_chars[(val >> 18) & 0x3f]);
		strbuf_addch(sb, base64_chars[(val >> 12) & 0x3f]);
		if (i + 1 < len)
			strbuf_addch(sb, base64_chars[(val >> 6) & 0x3f]);
		else
			strbuf_addch(sb, '=');
		if (i + 2 < len)
			strbuf_addch(sb, base64_chars[val & 0x3f]);
		else
			strbuf_addch(sb, '=');
	}
}

/*
 * Frame building
 */

void replicate_frame_init(struct replicate_frame *frame, uint8_t event_type)
{
	strbuf_init(&frame->payload, 256);
	frame->event_type = event_type;
	frame->flags = 0;
}

void replicate_frame_release(struct replicate_frame *frame)
{
	strbuf_release(&frame->payload);
}

void replicate_write_u8(struct replicate_frame *frame, uint8_t val)
{
	strbuf_addch(&frame->payload, val);
}

void replicate_write_u16(struct replicate_frame *frame, uint16_t val)
{
	unsigned char buf[2];
	buf[0] = (val >> 8) & 0xff;
	buf[1] = val & 0xff;
	strbuf_add(&frame->payload, buf, 2);
}

void replicate_write_u32(struct replicate_frame *frame, uint32_t val)
{
	unsigned char buf[4];
	buf[0] = (val >> 24) & 0xff;
	buf[1] = (val >> 16) & 0xff;
	buf[2] = (val >> 8) & 0xff;
	buf[3] = val & 0xff;
	strbuf_add(&frame->payload, buf, 4);
}

void replicate_write_u64(struct replicate_frame *frame, uint64_t val)
{
	unsigned char buf[8];
	buf[0] = (val >> 56) & 0xff;
	buf[1] = (val >> 48) & 0xff;
	buf[2] = (val >> 40) & 0xff;
	buf[3] = (val >> 32) & 0xff;
	buf[4] = (val >> 24) & 0xff;
	buf[5] = (val >> 16) & 0xff;
	buf[6] = (val >> 8) & 0xff;
	buf[7] = val & 0xff;
	strbuf_add(&frame->payload, buf, 8);
}

void replicate_write_oid(struct replicate_frame *frame,
			 const struct object_id *oid,
			 const struct git_hash_algo *algop)
{
	strbuf_add(&frame->payload, oid->hash, algop->rawsz);
}

void replicate_write_str(struct replicate_frame *frame,
			 const char *str, size_t len)
{
	replicate_write_u32(frame, (uint32_t)len);
	strbuf_add(&frame->payload, str, len);
}

void replicate_write_bytes(struct replicate_frame *frame,
			   const unsigned char *data, size_t len)
{
	replicate_write_u32(frame, (uint32_t)len);
	strbuf_add(&frame->payload, data, len);
}

int replicate_frame_emit(struct replicate_frame *frame)
{
	unsigned char header[8];
	uint32_t len = (uint32_t)frame->payload.len;
	ssize_t written;

	/* 4-byte length (big-endian) */
	header[0] = (len >> 24) & 0xff;
	header[1] = (len >> 16) & 0xff;
	header[2] = (len >> 8) & 0xff;
	header[3] = len & 0xff;

	/* 1-byte event type */
	header[4] = frame->event_type;

	/* 1-byte flags */
	header[5] = frame->flags;

	/* 2-byte reserved (zero) */
	header[6] = 0;
	header[7] = 0;

	/* Write header */
	written = xwrite(1, header, sizeof(header));
	if (written != sizeof(header))
		return -1;

	/* Write payload */
	if (frame->payload.len > 0) {
		written = xwrite(1, frame->payload.buf, frame->payload.len);
		if (written != (ssize_t)frame->payload.len)
			return -1;
	}

	return 0;
}

/*
 * High-level event emitters
 */

int replicate_emit_stream_header(const struct git_hash_algo *algop,
				 uint32_t features,
				 const unsigned char *repo_id)
{
	struct replicate_frame frame;
	uint8_t hash_id;
	int ret;

	if (algop->rawsz == GIT_SHA256_RAWSZ)
		hash_id = REPLICATE_HASH_SHA256;
	else
		hash_id = REPLICATE_HASH_SHA1;

	replicate_frame_init(&frame, REPLICATE_EVENT_STREAM_HEADER);

	replicate_write_u8(&frame, REPLICATE_PROTOCOL_VERSION);
	replicate_write_u8(&frame, hash_id);
	replicate_write_u32(&frame, features);
	strbuf_add(&frame.payload, repo_id, 32);

	ret = replicate_frame_emit(&frame);
	replicate_frame_release(&frame);
	return ret;
}

int replicate_emit_batch_start(uint64_t seq,
			       const char *remote,
			       uint64_t started_ns)
{
	struct replicate_frame frame;
	int ret;

	replicate_frame_init(&frame, REPLICATE_EVENT_BATCH_START);

	replicate_write_u64(&frame, seq);
	replicate_write_str(&frame, remote, strlen(remote));
	replicate_write_u64(&frame, started_ns);

	ret = replicate_frame_emit(&frame);
	replicate_frame_release(&frame);
	return ret;
}

int replicate_emit_ref_update(const char *refname,
			      const struct object_id *old_oid,
			      const struct object_id *new_oid,
			      uint16_t flags,
			      const struct git_hash_algo *algop)
{
	struct replicate_frame frame;
	int ret;

	replicate_frame_init(&frame, REPLICATE_EVENT_REF_UPDATE);

	replicate_write_str(&frame, refname, strlen(refname));
	replicate_write_oid(&frame, old_oid, algop);
	replicate_write_oid(&frame, new_oid, algop);
	replicate_write_u16(&frame, flags);

	ret = replicate_frame_emit(&frame);
	replicate_frame_release(&frame);
	return ret;
}

int replicate_emit_pack_add(const struct object_id *pack_id,
			    const struct object_id *idx_id,
			    uint32_t count,
			    uint64_t size_bytes,
			    const char *path,
			    uint8_t source,
			    const struct git_hash_algo *algop)
{
	struct replicate_frame frame;
	int ret;

	replicate_frame_init(&frame, REPLICATE_EVENT_PACK_ADD);

	replicate_write_oid(&frame, pack_id, algop);
	replicate_write_oid(&frame, idx_id, algop);
	replicate_write_u32(&frame, count);
	replicate_write_u64(&frame, size_bytes);
	replicate_write_str(&frame, path, strlen(path));
	replicate_write_u8(&frame, source);

	ret = replicate_frame_emit(&frame);
	replicate_frame_release(&frame);
	return ret;
}

int replicate_emit_object_in_pack(const struct object_id *pack_id,
				  const struct object_id *obj_id,
				  uint64_t offset,
				  const struct git_hash_algo *algop)
{
	struct replicate_frame frame;
	int ret;

	replicate_frame_init(&frame, REPLICATE_EVENT_OBJECT_IN_PACK);

	replicate_write_oid(&frame, pack_id, algop);
	replicate_write_oid(&frame, obj_id, algop);
	replicate_write_u64(&frame, offset);

	ret = replicate_frame_emit(&frame);
	replicate_frame_release(&frame);
	return ret;
}

int replicate_emit_batch_end(uint64_t seq,
			     uint64_t ended_ns,
			     uint32_t ref_updates,
			     uint32_t packs,
			     uint32_t objects,
			     uint8_t status)
{
	struct replicate_frame frame;
	int ret;

	replicate_frame_init(&frame, REPLICATE_EVENT_BATCH_END);

	replicate_write_u64(&frame, seq);
	replicate_write_u64(&frame, ended_ns);
	replicate_write_u32(&frame, ref_updates);
	replicate_write_u32(&frame, packs);
	replicate_write_u32(&frame, objects);
	replicate_write_u8(&frame, status);

	ret = replicate_frame_emit(&frame);
	replicate_frame_release(&frame);
	return ret;
}

int replicate_emit_heartbeat(uint64_t now_ns)
{
	struct replicate_frame frame;
	int ret;

	replicate_frame_init(&frame, REPLICATE_EVENT_HEARTBEAT);
	replicate_write_u64(&frame, now_ns);

	ret = replicate_frame_emit(&frame);
	replicate_frame_release(&frame);
	return ret;
}

int replicate_emit_error(uint32_t code, const char *message)
{
	struct replicate_frame frame;
	int ret;

	replicate_frame_init(&frame, REPLICATE_EVENT_ERROR);

	replicate_write_u32(&frame, code);
	replicate_write_str(&frame, message, strlen(message));

	ret = replicate_frame_emit(&frame);
	replicate_frame_release(&frame);
	return ret;
}

int replicate_emit_pack_data(const struct object_id *pack_id,
			     const unsigned char *data,
			     size_t len,
			     const struct git_hash_algo *algop)
{
	struct replicate_frame frame;
	int ret;

	replicate_frame_init(&frame, REPLICATE_EVENT_PACK_DATA);

	replicate_write_oid(&frame, pack_id, algop);
	replicate_write_u64(&frame, (uint64_t)len);
	replicate_write_bytes(&frame, data, len);

	ret = replicate_frame_emit(&frame);
	replicate_frame_release(&frame);
	return ret;
}

int replicate_emit_idx_data(const struct object_id *pack_id,
			    const unsigned char *data,
			    size_t len,
			    const struct git_hash_algo *algop)
{
	struct replicate_frame frame;
	int ret;

	replicate_frame_init(&frame, REPLICATE_EVENT_IDX_BLOB);

	replicate_write_oid(&frame, pack_id, algop);
	replicate_write_u64(&frame, (uint64_t)len);
	replicate_write_bytes(&frame, data, len);

	ret = replicate_frame_emit(&frame);
	replicate_frame_release(&frame);
	return ret;
}

/*
 * Time utilities
 */

uint64_t replicate_time_ns(void)
{
	struct timeval tv;
	gettimeofday(&tv, NULL);
	return (uint64_t)tv.tv_sec * 1000000000ULL +
	       (uint64_t)tv.tv_usec * 1000ULL;
}

/*
 * Ref snapshot
 */

void ref_snapshot_init(struct ref_snapshot *snap)
{
	memset(snap, 0, sizeof(*snap));
}

void ref_snapshot_clear(struct ref_snapshot *snap)
{
	size_t i;
	for (i = 0; i < snap->nr; i++)
		free(snap->entries[i].refname);
	free(snap->entries);
	memset(snap, 0, sizeof(*snap));
}

struct ref_snapshot_cb_data {
	struct ref_snapshot *snap;
	const struct git_hash_algo *algop;
};

static int ref_snapshot_cb(const struct reference *ref, void *cb_data)
{
	struct ref_snapshot_cb_data *data = cb_data;
	struct ref_snapshot *snap = data->snap;
	struct ref_snapshot_entry *entry;

	ALLOC_GROW(snap->entries, snap->nr + 1, snap->alloc);
	entry = &snap->entries[snap->nr++];

	oidcpy(&entry->oid, ref->oid);
	entry->refname = xstrdup(ref->name);
	entry->is_symref = (ref->target != NULL);

	return 0;
}

int ref_snapshot_capture(struct ref_snapshot *snap, struct repository *repo)
{
	struct ref_store *refs;
	struct ref_snapshot_cb_data cb_data;

	ref_snapshot_clear(snap);

	refs = get_main_ref_store(repo);
	if (!refs)
		return -1;

	cb_data.snap = snap;
	cb_data.algop = repo->hash_algo;

	return refs_for_each_ref(refs, ref_snapshot_cb, &cb_data);
}

static int ref_snapshot_cmp(const void *a, const void *b)
{
	const struct ref_snapshot_entry *ea = a;
	const struct ref_snapshot_entry *eb = b;
	return strcmp(ea->refname, eb->refname);
}

void ref_snapshot_sort(struct ref_snapshot *snap)
{
	if (snap->nr > 1)
		QSORT(snap->entries, snap->nr, ref_snapshot_cmp);
}

/*
 * Pack snapshot
 */

void pack_snapshot_init(struct pack_snapshot *snap)
{
	memset(snap, 0, sizeof(*snap));
}

void pack_snapshot_clear(struct pack_snapshot *snap)
{
	size_t i;
	for (i = 0; i < snap->nr; i++)
		free(snap->entries[i].path);
	free(snap->entries);
	memset(snap, 0, sizeof(*snap));
}

int pack_snapshot_capture(struct pack_snapshot *snap, struct repository *repo)
{
	struct packed_git *p;

	pack_snapshot_clear(snap);

	/*
	 * Prepare the packfile store to ensure all packs are loaded.
	 * This is required before iterating.
	 */
	if (repo->objects && repo->objects->packfiles)
		packfile_store_prepare(repo->objects->packfiles);

	repo_for_each_pack(repo, p) {
		struct pack_snapshot_entry *entry;
		const char *basename;

		if (!p->pack_local)
			continue;

		/* Open the index to get num_objects */
		if (open_pack_index(p))
			continue;

		ALLOC_GROW(snap->entries, snap->nr + 1, snap->alloc);
		entry = &snap->entries[snap->nr++];

		/* Copy pack hash */
		oidread(&entry->hash, p->hash, repo->hash_algo);

		/* Store just the basename (e.g., "pack-abcd1234.pack") */
		basename = pack_basename(p);
		entry->path = xstrdup(basename ? basename : p->pack_name);

		entry->num_objects = p->num_objects;
		entry->pack_size = p->pack_size;
	}

	return 0;
}

static int pack_snapshot_cmp(const void *a, const void *b)
{
	const struct pack_snapshot_entry *ea = a;
	const struct pack_snapshot_entry *eb = b;
	return oidcmp(&ea->hash, &eb->hash);
}

void pack_snapshot_sort(struct pack_snapshot *snap)
{
	if (snap->nr > 1)
		QSORT(snap->entries, snap->nr, pack_snapshot_cmp);
}

/*
 * Ref diff
 */

void ref_update_list_clear(struct ref_update_list *list)
{
	size_t i;
	for (i = 0; i < list->nr; i++)
		free((char *)list->updates[i].refname);
	free(list->updates);
	memset(list, 0, sizeof(*list));
}

int ref_snapshot_diff(const struct ref_snapshot *before,
		      const struct ref_snapshot *after,
		      struct ref_update_list *updates,
		      const struct git_hash_algo *algop)
{
	size_t i = 0, j = 0;

	ref_update_list_clear(updates);

	/*
	 * Both snapshots should be sorted by refname.
	 * Walk them in parallel to detect creates, deletes, and updates.
	 */
	while (i < before->nr || j < after->nr) {
		struct ref_update *upd;
		int cmp;

		if (i >= before->nr) {
			cmp = 1;  /* only 'after' has entries left -> creates */
		} else if (j >= after->nr) {
			cmp = -1; /* only 'before' has entries left -> deletes */
		} else {
			cmp = strcmp(before->entries[i].refname,
				     after->entries[j].refname);
		}

		if (cmp < 0) {
			/* Ref deleted: exists in before, not in after */
			ALLOC_GROW(updates->updates, updates->nr + 1, updates->alloc);
			upd = &updates->updates[updates->nr++];

			upd->refname = xstrdup(before->entries[i].refname);
			oidcpy(&upd->old_oid, &before->entries[i].oid);
			oidclr(&upd->new_oid, algop);
			upd->flags = REPLICATE_REF_DELETE;

			i++;
		} else if (cmp > 0) {
			/* Ref created: exists in after, not in before */
			ALLOC_GROW(updates->updates, updates->nr + 1, updates->alloc);
			upd = &updates->updates[updates->nr++];

			upd->refname = xstrdup(after->entries[j].refname);
			oidclr(&upd->old_oid, algop);
			oidcpy(&upd->new_oid, &after->entries[j].oid);
			upd->flags = REPLICATE_REF_CREATE;

			j++;
		} else {
			/* Same refname: check if OID changed */
			if (!oideq(&before->entries[i].oid,
				   &after->entries[j].oid)) {
				ALLOC_GROW(updates->updates, updates->nr + 1,
					   updates->alloc);
				upd = &updates->updates[updates->nr++];

				upd->refname = xstrdup(after->entries[j].refname);
				oidcpy(&upd->old_oid, &before->entries[i].oid);
				oidcpy(&upd->new_oid, &after->entries[j].oid);
				upd->flags = 0;  /* regular update */
			}

			i++;
			j++;
		}
	}

	return 0;
}

/*
 * Pack diff
 */

void pack_diff_list_clear(struct pack_diff_list *list)
{
	free(list->new_packs);
	memset(list, 0, sizeof(*list));
}

int pack_snapshot_diff(const struct pack_snapshot *before,
		       const struct pack_snapshot *after,
		       struct pack_diff_list *new_packs)
{
	size_t i, j;

	pack_diff_list_clear(new_packs);

	/*
	 * Find packs in 'after' that don't exist in 'before'.
	 * Both snapshots should be sorted by hash.
	 */
	for (j = 0; j < after->nr; j++) {
		int found = 0;

		for (i = 0; i < before->nr; i++) {
			if (oideq(&after->entries[j].hash,
				  &before->entries[i].hash)) {
				found = 1;
				break;
			}
		}

		if (!found) {
			ALLOC_GROW(new_packs->new_packs, new_packs->nr + 1,
				   new_packs->alloc);
			new_packs->new_packs[new_packs->nr++] = &after->entries[j];
		}
	}

	return 0;
}

/*
 * JSON protocol support
 */

static void json_write_string(struct strbuf *buf, const char *s)
{
	strbuf_addch(buf, '"');
	while (*s) {
		char c = *s++;
		switch (c) {
		case '"':
			strbuf_addstr(buf, "\\\"");
			break;
		case '\\':
			strbuf_addstr(buf, "\\\\");
			break;
		case '\n':
			strbuf_addstr(buf, "\\n");
			break;
		case '\r':
			strbuf_addstr(buf, "\\r");
			break;
		case '\t':
			strbuf_addstr(buf, "\\t");
			break;
		default:
			if ((unsigned char)c < 0x20)
				strbuf_addf(buf, "\\u%04x", (unsigned char)c);
			else
				strbuf_addch(buf, c);
		}
	}
	strbuf_addch(buf, '"');
}

static int emit_json_line(struct strbuf *buf)
{
	ssize_t written;

	strbuf_addch(buf, '\n');
	written = xwrite(1, buf->buf, buf->len);
	return (written == (ssize_t)buf->len) ? 0 : -1;
}

int replicate_emit_json_stream_header(const struct git_hash_algo *algop,
				      uint32_t features,
				      const unsigned char *repo_id)
{
	struct strbuf buf = STRBUF_INIT;
	char hex[65];
	int ret;

	strbuf_addstr(&buf, "{\"event\":\"stream_header\"");
	strbuf_addf(&buf, ",\"version\":%d", REPLICATE_PROTOCOL_VERSION);
	strbuf_addf(&buf, ",\"hash_algo\":\"%s\"", algop->name);
	strbuf_addf(&buf, ",\"features\":%u", features);

	/* Convert repo_id to hex */
	for (int i = 0; i < 32; i++)
		snprintf(hex + i * 2, 3, "%02x", repo_id[i]);
	hex[64] = '\0';
	strbuf_addf(&buf, ",\"repo_id\":\"%s\"", hex);

	strbuf_addch(&buf, '}');
	ret = emit_json_line(&buf);
	strbuf_release(&buf);
	return ret;
}

int replicate_emit_json_batch_start(uint64_t seq,
				    const char *remote,
				    uint64_t started_ns)
{
	struct strbuf buf = STRBUF_INIT;
	int ret;

	strbuf_addstr(&buf, "{\"event\":\"batch_start\"");
	strbuf_addf(&buf, ",\"seq\":%" PRIu64, seq);
	strbuf_addstr(&buf, ",\"remote\":");
	json_write_string(&buf, remote);
	strbuf_addf(&buf, ",\"started_ns\":%" PRIu64, started_ns);

	strbuf_addch(&buf, '}');
	ret = emit_json_line(&buf);
	strbuf_release(&buf);
	return ret;
}

int replicate_emit_json_ref_update(const char *refname,
				   const struct object_id *old_oid,
				   const struct object_id *new_oid,
				   uint16_t flags,
				   const struct git_hash_algo *algop)
{
	struct strbuf buf = STRBUF_INIT;
	int ret;

	strbuf_addstr(&buf, "{\"event\":\"ref_update\"");
	strbuf_addstr(&buf, ",\"refname\":");
	json_write_string(&buf, refname);
	strbuf_addf(&buf, ",\"old_oid\":\"%s\"",
		    hash_to_hex_algop(old_oid->hash, algop));
	strbuf_addf(&buf, ",\"new_oid\":\"%s\"",
		    hash_to_hex_algop(new_oid->hash, algop));
	strbuf_addf(&buf, ",\"flags\":%u", flags);

	strbuf_addch(&buf, '}');
	ret = emit_json_line(&buf);
	strbuf_release(&buf);
	return ret;
}

int replicate_emit_json_pack_add(const struct object_id *pack_id,
				 const struct object_id *idx_id,
				 uint32_t count,
				 uint64_t size_bytes,
				 const char *path,
				 uint8_t source,
				 const struct git_hash_algo *algop)
{
	struct strbuf buf = STRBUF_INIT;
	int ret;

	strbuf_addstr(&buf, "{\"event\":\"pack_add\"");
	strbuf_addf(&buf, ",\"pack_id\":\"%s\"",
		    hash_to_hex_algop(pack_id->hash, algop));
	strbuf_addf(&buf, ",\"idx_id\":\"%s\"",
		    hash_to_hex_algop(idx_id->hash, algop));
	strbuf_addf(&buf, ",\"count\":%u", count);
	strbuf_addf(&buf, ",\"size_bytes\":%" PRIu64, size_bytes);
	strbuf_addstr(&buf, ",\"path\":");
	json_write_string(&buf, path);
	strbuf_addf(&buf, ",\"source\":%u", source);

	strbuf_addch(&buf, '}');
	ret = emit_json_line(&buf);
	strbuf_release(&buf);
	return ret;
}

int replicate_emit_json_batch_end(uint64_t seq,
				  uint64_t ended_ns,
				  uint32_t ref_updates,
				  uint32_t packs,
				  uint32_t objects,
				  uint8_t status)
{
	struct strbuf buf = STRBUF_INIT;
	int ret;

	strbuf_addstr(&buf, "{\"event\":\"batch_end\"");
	strbuf_addf(&buf, ",\"seq\":%" PRIu64, seq);
	strbuf_addf(&buf, ",\"ended_ns\":%" PRIu64, ended_ns);
	strbuf_addf(&buf, ",\"ref_updates\":%u", ref_updates);
	strbuf_addf(&buf, ",\"packs\":%u", packs);
	strbuf_addf(&buf, ",\"objects\":%u", objects);
	strbuf_addf(&buf, ",\"status\":%u", status);

	strbuf_addch(&buf, '}');
	ret = emit_json_line(&buf);
	strbuf_release(&buf);
	return ret;
}

int replicate_emit_json_heartbeat(uint64_t now_ns)
{
	struct strbuf buf = STRBUF_INIT;
	int ret;

	strbuf_addstr(&buf, "{\"event\":\"heartbeat\"");
	strbuf_addf(&buf, ",\"now_ns\":%" PRIu64, now_ns);

	strbuf_addch(&buf, '}');
	ret = emit_json_line(&buf);
	strbuf_release(&buf);
	return ret;
}

int replicate_emit_json_error(uint32_t code, const char *message)
{
	struct strbuf buf = STRBUF_INIT;
	int ret;

	strbuf_addstr(&buf, "{\"event\":\"error\"");
	strbuf_addf(&buf, ",\"code\":%u", code);
	strbuf_addstr(&buf, ",\"message\":");
	json_write_string(&buf, message);

	strbuf_addch(&buf, '}');
	ret = emit_json_line(&buf);
	strbuf_release(&buf);
	return ret;
}

int replicate_emit_json_object_in_pack(const struct object_id *pack_id,
				       const struct object_id *obj_id,
				       uint64_t offset,
				       const struct git_hash_algo *algop)
{
	struct strbuf buf = STRBUF_INIT;
	int ret;

	strbuf_addstr(&buf, "{\"event\":\"object_in_pack\"");
	strbuf_addf(&buf, ",\"pack_id\":\"%s\"",
		    hash_to_hex_algop(pack_id->hash, algop));
	strbuf_addf(&buf, ",\"obj_id\":\"%s\"",
		    hash_to_hex_algop(obj_id->hash, algop));
	strbuf_addf(&buf, ",\"offset\":%" PRIu64, offset);

	strbuf_addch(&buf, '}');
	ret = emit_json_line(&buf);
	strbuf_release(&buf);
	return ret;
}

int replicate_emit_json_pack_data(const struct object_id *pack_id,
				  const unsigned char *data,
				  size_t len,
				  const struct git_hash_algo *algop)
{
	struct strbuf buf = STRBUF_INIT;
	struct strbuf b64 = STRBUF_INIT;
	int ret;

	/* Base64 encode the pack data for JSON safety */
	strbuf_addstr(&b64, "base64:");
	strbuf_add_base64(&b64, data, len);

	strbuf_addstr(&buf, "{\"event\":\"pack_data\"");
	strbuf_addf(&buf, ",\"pack_id\":\"%s\"",
		    hash_to_hex_algop(pack_id->hash, algop));
	strbuf_addf(&buf, ",\"size\":%zu", len);
	strbuf_addstr(&buf, ",\"data\":\"");
	strbuf_addbuf(&buf, &b64);
	strbuf_addstr(&buf, "\"");

	strbuf_addch(&buf, '}');
	ret = emit_json_line(&buf);
	strbuf_release(&buf);
	strbuf_release(&b64);
	return ret;
}

int replicate_emit_json_idx_data(const struct object_id *pack_id,
				 const unsigned char *data,
				 size_t len,
				 const struct git_hash_algo *algop)
{
	struct strbuf buf = STRBUF_INIT;
	struct strbuf b64 = STRBUF_INIT;
	int ret;

	/* Base64 encode the idx data for JSON safety */
	strbuf_addstr(&b64, "base64:");
	strbuf_add_base64(&b64, data, len);

	strbuf_addstr(&buf, "{\"event\":\"idx_data\"");
	strbuf_addf(&buf, ",\"pack_id\":\"%s\"",
		    hash_to_hex_algop(pack_id->hash, algop));
	strbuf_addf(&buf, ",\"size\":%zu", len);
	strbuf_addstr(&buf, ",\"data\":\"");
	strbuf_addbuf(&buf, &b64);
	strbuf_addstr(&buf, "\"");

	strbuf_addch(&buf, '}');
	ret = emit_json_line(&buf);
	strbuf_release(&buf);
	strbuf_release(&b64);
	return ret;
}
