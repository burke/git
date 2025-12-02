#ifndef REPLICATE_H
#define REPLICATE_H

#include "hash.h"
#include "strbuf.h"

/*
 * Replicate event stream wire protocol
 *
 * Binary framing (network byte order):
 *   4 bytes: payload length (big-endian, excludes header)
 *   1 byte:  event type
 *   1 byte:  flags
 *   2 bytes: reserved (zero)
 *   N bytes: payload
 *
 * All integers are big-endian. OIDs are fixed-size per hash algorithm.
 * Strings are length-prefixed: 4-byte length + raw bytes.
 * Timestamps are 64-bit nanoseconds since UNIX epoch.
 */

/* Protocol version */
#define REPLICATE_PROTOCOL_VERSION 1

/* Event types */
#define REPLICATE_EVENT_STREAM_HEADER   0x01
#define REPLICATE_EVENT_BATCH_START     0x02
#define REPLICATE_EVENT_REF_UPDATE      0x03
#define REPLICATE_EVENT_PACK_ADD        0x04
#define REPLICATE_EVENT_OBJECT_IN_PACK  0x05
#define REPLICATE_EVENT_IDX_BLOB        0x06
#define REPLICATE_EVENT_LOOSE_OBJECT    0x07
#define REPLICATE_EVENT_BATCH_END       0x08
#define REPLICATE_EVENT_HEARTBEAT       0x09
#define REPLICATE_EVENT_ERROR           0x0A
#define REPLICATE_EVENT_PACK_DATA       0x0B

/* Hash algorithm identifiers (for wire protocol) */
#define REPLICATE_HASH_SHA1    1
#define REPLICATE_HASH_SHA256  2

/* Stream header feature flags (bitmask) */
#define REPLICATE_FEATURE_JSON_DEBUG     0x00000001

/* Ref update flags */
#define REPLICATE_REF_CREATE    0x0001
#define REPLICATE_REF_DELETE    0x0002
#define REPLICATE_REF_FORCE     0x0004
#define REPLICATE_REF_ANNOTATED 0x0008

/* Pack source */
#define REPLICATE_PACK_SOURCE_FETCH 1

/* Batch end status */
#define REPLICATE_STATUS_OK    0
#define REPLICATE_STATUS_ERROR 1

/* Output protocol format */
enum replicate_protocol {
	REPLICATE_PROTO_BINARY = 0,
	REPLICATE_PROTO_JSON
};

/*
 * Frame builder context for constructing wire protocol frames.
 */
struct replicate_frame {
	struct strbuf payload;
	uint8_t event_type;
	uint8_t flags;
};

/*
 * Configuration and runtime state for the replicate command.
 */
struct replicate_options {
	const char *remote_name;
	unsigned int min_interval_ms;
	unsigned int heartbeat_ms;
	unsigned int max_backoff_ms;
	unsigned int initial_delay_ms;
	enum replicate_protocol protocol;
	unsigned single_batch : 1;
	unsigned verbose : 1;
};

#define REPLICATE_OPTIONS_INIT { \
	.remote_name = "origin", \
	.min_interval_ms = 30000, \
	.heartbeat_ms = 30000, \
	.max_backoff_ms = 300000, \
	.initial_delay_ms = 0, \
	.protocol = REPLICATE_PROTO_BINARY, \
	.single_batch = 0, \
	.verbose = 0 \
}

/*
 * Ref snapshot entry for detecting changes.
 */
struct ref_snapshot_entry {
	struct object_id oid;
	char *refname;
	unsigned is_symref : 1;
};

/*
 * Ref snapshot for before/after comparison.
 */
struct ref_snapshot {
	struct ref_snapshot_entry *entries;
	size_t nr;
	size_t alloc;
};

#define REF_SNAPSHOT_INIT { NULL, 0, 0 }

/*
 * Pack snapshot entry for detecting new packs.
 */
struct pack_snapshot_entry {
	struct object_id hash;  /* pack checksum from filename */
	char *path;             /* relative path in objects/pack/ */
	uint32_t num_objects;
	off_t pack_size;
};

/*
 * Pack snapshot for before/after comparison.
 */
struct pack_snapshot {
	struct pack_snapshot_entry *entries;
	size_t nr;
	size_t alloc;
};

#define PACK_SNAPSHOT_INIT { NULL, 0, 0 }

/*
 * Computed ref update from diff.
 */
struct ref_update {
	const char *refname;
	struct object_id old_oid;
	struct object_id new_oid;
	uint16_t flags;
};

/*
 * Frame building functions.
 */
void replicate_frame_init(struct replicate_frame *frame, uint8_t event_type);
void replicate_frame_release(struct replicate_frame *frame);

/* Primitive writers (big-endian) */
void replicate_write_u8(struct replicate_frame *frame, uint8_t val);
void replicate_write_u16(struct replicate_frame *frame, uint16_t val);
void replicate_write_u32(struct replicate_frame *frame, uint32_t val);
void replicate_write_u64(struct replicate_frame *frame, uint64_t val);
void replicate_write_oid(struct replicate_frame *frame,
			 const struct object_id *oid,
			 const struct git_hash_algo *algop);
void replicate_write_str(struct replicate_frame *frame,
			 const char *str, size_t len);
void replicate_write_bytes(struct replicate_frame *frame,
			   const unsigned char *data, size_t len);

/* Emit a completed frame to stdout */
int replicate_frame_emit(struct replicate_frame *frame);

/*
 * High-level event emitters.
 */
int replicate_emit_stream_header(const struct git_hash_algo *algop,
				 uint32_t features,
				 const unsigned char *repo_id);

int replicate_emit_batch_start(uint64_t seq,
			       const char *remote,
			       uint64_t started_ns);

int replicate_emit_ref_update(const char *refname,
			      const struct object_id *old_oid,
			      const struct object_id *new_oid,
			      uint16_t flags,
			      const struct git_hash_algo *algop);

int replicate_emit_pack_add(const struct object_id *pack_id,
			    const struct object_id *idx_id,
			    uint32_t count,
			    uint64_t size_bytes,
			    const char *path,
			    uint8_t source,
			    const struct git_hash_algo *algop);

int replicate_emit_batch_end(uint64_t seq,
			     uint64_t ended_ns,
			     uint32_t ref_updates,
			     uint32_t packs,
			     uint32_t objects,
			     uint8_t status);

int replicate_emit_heartbeat(uint64_t now_ns);

int replicate_emit_error(uint32_t code, const char *message);

int replicate_emit_pack_data(const struct object_id *pack_id,
			     const unsigned char *data,
			     size_t len,
			     const struct git_hash_algo *algop);

int replicate_emit_idx_data(const struct object_id *pack_id,
			    const unsigned char *data,
			    size_t len,
			    const struct git_hash_algo *algop);

/*
 * Snapshot functions.
 */
void ref_snapshot_init(struct ref_snapshot *snap);
void ref_snapshot_clear(struct ref_snapshot *snap);
int ref_snapshot_capture(struct ref_snapshot *snap, struct repository *repo);
void ref_snapshot_sort(struct ref_snapshot *snap);

void pack_snapshot_init(struct pack_snapshot *snap);
void pack_snapshot_clear(struct pack_snapshot *snap);
int pack_snapshot_capture(struct pack_snapshot *snap, struct repository *repo);
void pack_snapshot_sort(struct pack_snapshot *snap);

/*
 * Diff functions.
 */
struct ref_update_list {
	struct ref_update *updates;
	size_t nr;
	size_t alloc;
};

#define REF_UPDATE_LIST_INIT { NULL, 0, 0 }

void ref_update_list_clear(struct ref_update_list *list);
int ref_snapshot_diff(const struct ref_snapshot *before,
		      const struct ref_snapshot *after,
		      struct ref_update_list *updates,
		      const struct git_hash_algo *algop);

struct pack_diff_list {
	struct pack_snapshot_entry **new_packs;
	size_t nr;
	size_t alloc;
};

#define PACK_DIFF_LIST_INIT { NULL, 0, 0 }

void pack_diff_list_clear(struct pack_diff_list *list);
int pack_snapshot_diff(const struct pack_snapshot *before,
		       const struct pack_snapshot *after,
		       struct pack_diff_list *new_packs);

/*
 * Time utilities.
 */
uint64_t replicate_time_ns(void);

/*
 * JSON protocol support (when --json is used).
 */
int replicate_emit_json_stream_header(const struct git_hash_algo *algop,
				      uint32_t features,
				      const unsigned char *repo_id);
int replicate_emit_json_batch_start(uint64_t seq,
				    const char *remote,
				    uint64_t started_ns);
int replicate_emit_json_ref_update(const char *refname,
				   const struct object_id *old_oid,
				   const struct object_id *new_oid,
				   uint16_t flags,
				   const struct git_hash_algo *algop);
int replicate_emit_json_pack_add(const struct object_id *pack_id,
				 const struct object_id *idx_id,
				 uint32_t count,
				 uint64_t size_bytes,
				 const char *path,
				 uint8_t source,
				 const struct git_hash_algo *algop);
int replicate_emit_json_batch_end(uint64_t seq,
				  uint64_t ended_ns,
				  uint32_t ref_updates,
				  uint32_t packs,
				  uint32_t objects,
				  uint8_t status);
int replicate_emit_json_heartbeat(uint64_t now_ns);
int replicate_emit_json_error(uint32_t code, const char *message);
int replicate_emit_json_pack_data(const struct object_id *pack_id,
				  const unsigned char *data,
				  size_t len,
				  const struct git_hash_algo *algop);

int replicate_emit_json_idx_data(const struct object_id *pack_id,
				 const unsigned char *data,
				 size_t len,
				 const struct git_hash_algo *algop);

#endif /* REPLICATE_H */
