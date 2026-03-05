#ifndef INDEX_V5_H
#define INDEX_V5_H

#include "hash.h"

struct index_state;
struct repository;
struct lock_file;

#define INDEX_V5_BASE_MAGIC "DIRCv5B\0"
#define INDEX_V5_DELTA_MAGIC "DIRCv5D\0"

#define INDEX_V5_BASE_HEADER_SIZE 64
#define INDEX_V5_DELTA_HEADER_SIZE 32
#define INDEX_V5_ENTRY_SIZE 88
#define INDEX_V5_FORMAT_VERSION 1

#define INDEX_V5_FLAG_CASE_FOLDED_HASH (1u << 0)
#define INDEX_V5_NAME_INHERIT 0xFFFFFFFFu

struct v5_disk_entry {
	uint32_t sd_ctime_sec;
	uint32_t sd_ctime_nsec;
	uint32_t sd_mtime_sec;
	uint32_t sd_mtime_nsec;
	uint32_t sd_dev;
	uint32_t sd_ino;
	uint32_t sd_uid;
	uint32_t sd_gid;
	uint32_t sd_size;
	uint32_t ce_mode;
	uint32_t ce_flags;
	uint32_t name_offset;
	uint32_t name_len;
	unsigned char oid[32];
	uint32_t _pad;
};

struct v5_base_header {
	char magic[8];
	uint32_t header_size;
	uint32_t entry_count;
	uint64_t name_table_offset;
	uint64_t hash_table_offset;
	uint32_t hash_table_slots;
	uint32_t hash_algo;
	uint64_t generation;
	uint64_t extensions_offset;
	uint32_t flags;
	uint16_t format_version;
	uint16_t _reserved;
};

struct v5_delta_header {
	char magic[8];
	uint64_t base_generation;
	uint32_t num_replacements;
	uint32_t num_additions;
	uint32_t delete_bitmap_size;
	uint16_t format_version;
	uint16_t _reserved;
};

struct index_v5_state {
	void *base_mmap;
	size_t base_mmap_size;
	void *delta_mmap;
	size_t delta_mmap_size;

	uint64_t base_generation;
	uint32_t base_entry_count;
	uint32_t hash_algo;
	uint32_t flags;

	const struct v5_disk_entry *base_entries;
	const char *base_name_table;
	size_t base_name_table_size;
	const uint32_t *base_hash_table;
	uint32_t base_hash_table_slots;

	uint64_t delta_base_generation;
	uint32_t num_replacements;
	uint32_t num_additions;
	uint32_t delete_bitmap_size;

	const uint32_t *delta_replacement_indices;
	const struct v5_disk_entry *delta_replacements;
	const struct v5_disk_entry *delta_additions;
	const char *delta_name_table;
	size_t delta_name_table_size;
	const uint8_t *delta_delete_bitmap;

	uint64_t base_inode;
	uint64_t base_dev;

	unsigned int using_v5 : 1;
	unsigned int base_hash_table_valid : 1;
	unsigned int case_folded_hash : 1;
};

enum index_v5_read_result {
	INDEX_V5_READ_OK = 0,
	INDEX_V5_READ_UNAVAILABLE = 1,
	INDEX_V5_READ_ERROR = -1,
};

enum index_v5_write_result {
	INDEX_V5_WRITE_OK = 0,
	INDEX_V5_STALE_BASE = 2,
	INDEX_V5_WRITE_ERROR = -1,
};

int should_use_index_v5(struct repository *repo, const char *path);
int index_v5_read(struct index_state *istate, const char *base_path,
		  const char *delta_path);
int index_v5_write(struct index_state *istate, unsigned flags);
int index_v5_convert_to(struct repository *repo);
int index_v5_compact_now(struct repository *repo);
int index_v5_remove_files(struct repository *repo);
int index_v5_verify_index(const struct index_state *istate,
			 const char *base_path, const char *delta_path);
void index_v5_release_state(struct index_state *istate);

#endif /* INDEX_V5_H */
