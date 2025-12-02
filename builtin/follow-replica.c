/*
 * builtin/follow-replica.c - Consume replicate binary stream and apply to repo
 *
 * Reads the binary protocol from stdin emitted by `git replicate` and:
 *   - Writes pack and idx files to objects/pack/
 *   - Applies ref updates atomically at batch boundaries
 */
#define USE_THE_REPOSITORY_VARIABLE

#include "builtin.h"
#include "config.h"
#include "environment.h"
#include "gettext.h"
#include "hash.h"
#include "hex.h"
#include "parse-options.h"
#include "refs.h"
#include "repository.h"
#include "strbuf.h"
#include "replicate.h"

/*
 * Reader state for consuming the binary stream
 */
struct follow_replica_state {
	const struct git_hash_algo *algop;
	int oid_size;
	unsigned verbose : 1;

	/* Current batch state */
	uint64_t batch_seq;
	struct strbuf batch_remote;

	/* Pending ref updates for current batch */
	struct {
		char *refname;
		struct object_id old_oid;
		struct object_id new_oid;
		uint16_t flags;
	} *ref_updates;
	size_t ref_update_nr;
	size_t ref_update_alloc;

	/* Pending pack files for current batch */
	struct {
		struct object_id pack_id;
		struct strbuf pack_data;
		struct strbuf idx_data;
		int have_pack;
		int have_idx;
	} *pending_packs;
	size_t pending_pack_nr;
	size_t pending_pack_alloc;
};

#define FOLLOW_REPLICA_STATE_INIT { \
	.algop = NULL, \
	.oid_size = 0, \
	.verbose = 0, \
	.batch_seq = 0, \
	.batch_remote = STRBUF_INIT, \
	.ref_updates = NULL, \
	.ref_update_nr = 0, \
	.ref_update_alloc = 0, \
	.pending_packs = NULL, \
	.pending_pack_nr = 0, \
	.pending_pack_alloc = 0 \
}

static void state_clear_batch(struct follow_replica_state *state)
{
	size_t i;

	for (i = 0; i < state->ref_update_nr; i++)
		free(state->ref_updates[i].refname);
	state->ref_update_nr = 0;

	for (i = 0; i < state->pending_pack_nr; i++) {
		strbuf_release(&state->pending_packs[i].pack_data);
		strbuf_release(&state->pending_packs[i].idx_data);
	}
	state->pending_pack_nr = 0;

	strbuf_reset(&state->batch_remote);
}

static void state_release(struct follow_replica_state *state)
{
	state_clear_batch(state);
	free(state->ref_updates);
	free(state->pending_packs);
	strbuf_release(&state->batch_remote);
}

/*
 * Binary protocol readers
 */
static int read_exact(int fd, void *buf, size_t len)
{
	size_t total = 0;

	while (total < len) {
		ssize_t n = xread(fd, (char *)buf + total, len - total);
		if (n < 0)
			return -1;
		if (n == 0)
			return total > 0 ? -1 : 0; /* EOF */
		total += n;
	}
	return 1;
}

static uint8_t read_u8(const unsigned char **p)
{
	uint8_t val = **p;
	(*p)++;
	return val;
}

static uint16_t read_u16(const unsigned char **p)
{
	uint16_t val = ((*p)[0] << 8) | (*p)[1];
	*p += 2;
	return val;
}

static uint32_t read_u32(const unsigned char **p)
{
	uint32_t val = ((uint32_t)(*p)[0] << 24) |
		       ((uint32_t)(*p)[1] << 16) |
		       ((uint32_t)(*p)[2] << 8) |
		       (uint32_t)(*p)[3];
	*p += 4;
	return val;
}

static uint64_t read_u64(const unsigned char **p)
{
	uint64_t val = ((uint64_t)(*p)[0] << 56) |
		       ((uint64_t)(*p)[1] << 48) |
		       ((uint64_t)(*p)[2] << 40) |
		       ((uint64_t)(*p)[3] << 32) |
		       ((uint64_t)(*p)[4] << 24) |
		       ((uint64_t)(*p)[5] << 16) |
		       ((uint64_t)(*p)[6] << 8) |
		       (uint64_t)(*p)[7];
	*p += 8;
	return val;
}

static void read_oid(const unsigned char **p, struct object_id *oid,
		     const struct git_hash_algo *algop)
{
	oidread(oid, *p, algop);
	*p += algop->rawsz;
}

static char *read_str(const unsigned char **p, size_t *out_len)
{
	uint32_t len = read_u32(p);
	char *str = xmemdupz((const char *)*p, len);
	*p += len;
	if (out_len)
		*out_len = len;
	return str;
}

static void read_bytes(const unsigned char **p, struct strbuf *out)
{
	uint32_t len = read_u32(p);
	strbuf_reset(out);
	strbuf_add(out, *p, len);
	*p += len;
}

/*
 * Frame reader
 */
struct frame {
	uint32_t payload_len;
	uint8_t event_type;
	uint8_t flags;
	unsigned char *payload;
};

static int read_frame(int fd, struct frame *f)
{
	unsigned char header[8];
	int ret;

	ret = read_exact(fd, header, sizeof(header));
	if (ret <= 0)
		return ret;

	f->payload_len = ((uint32_t)header[0] << 24) |
			 ((uint32_t)header[1] << 16) |
			 ((uint32_t)header[2] << 8) |
			 (uint32_t)header[3];
	f->event_type = header[4];
	f->flags = header[5];
	/* header[6..7] reserved */

	if (f->payload_len > 0) {
		f->payload = xmalloc(f->payload_len);
		ret = read_exact(fd, f->payload, f->payload_len);
		if (ret <= 0) {
			free(f->payload);
			f->payload = NULL;
			return -1;
		}
	} else {
		f->payload = NULL;
	}

	return 1;
}

static void frame_release(struct frame *f)
{
	free(f->payload);
	f->payload = NULL;
}

/*
 * Event handlers
 */
static int handle_stream_header(struct follow_replica_state *state,
				const unsigned char *payload,
				UNUSED size_t len)
{
	const unsigned char *p = payload;
	uint8_t version, hash_id;

	version = read_u8(&p);
	if (version != REPLICATE_PROTOCOL_VERSION) {
		error(_("unsupported protocol version %d"), version);
		return -1;
	}

	hash_id = read_u8(&p);
	if (hash_id == REPLICATE_HASH_SHA256)
		state->algop = &hash_algos[GIT_HASH_SHA256];
	else
		state->algop = &hash_algos[GIT_HASH_SHA1];

	state->oid_size = state->algop->rawsz;

	/* Skip features (4 bytes) and repo_id (32 bytes) */
	/* We might want to validate these later */

	if (state->verbose)
		fprintf(stderr, "follow-replica: stream header, hash=%s\n",
			state->algop->name);

	return 0;
}

static int handle_batch_start(struct follow_replica_state *state,
			      const unsigned char *payload,
			      UNUSED size_t len)
{
	const unsigned char *p = payload;
	char *remote;

	state->batch_seq = read_u64(&p);
	remote = read_str(&p, NULL);
	strbuf_reset(&state->batch_remote);
	strbuf_addstr(&state->batch_remote, remote);
	free(remote);
	/* skip started_ns */

	if (state->verbose)
		fprintf(stderr, "follow-replica: batch %"PRIu64" start from %s\n",
			state->batch_seq, state->batch_remote.buf);

	return 0;
}

static int handle_ref_update(struct follow_replica_state *state,
			     const unsigned char *payload,
			     UNUSED size_t len)
{
	const unsigned char *p = payload;
	char *refname;
	struct object_id old_oid, new_oid;
	uint16_t flags;

	refname = read_str(&p, NULL);
	read_oid(&p, &old_oid, state->algop);
	read_oid(&p, &new_oid, state->algop);
	flags = read_u16(&p);

	ALLOC_GROW(state->ref_updates, state->ref_update_nr + 1,
		   state->ref_update_alloc);

	state->ref_updates[state->ref_update_nr].refname = refname;
	oidcpy(&state->ref_updates[state->ref_update_nr].old_oid, &old_oid);
	oidcpy(&state->ref_updates[state->ref_update_nr].new_oid, &new_oid);
	state->ref_updates[state->ref_update_nr].flags = flags;
	state->ref_update_nr++;

	if (state->verbose)
		fprintf(stderr, "follow-replica: ref_update %s %s -> %s\n",
			refname, oid_to_hex(&old_oid), oid_to_hex(&new_oid));

	return 0;
}

static int handle_pack_add(struct follow_replica_state *state,
			   const unsigned char *payload,
			   UNUSED size_t len)
{
	const unsigned char *p = payload;
	struct object_id pack_id;
	size_t idx;

	read_oid(&p, &pack_id, state->algop);
	/* skip idx_id, count, size_bytes, path, source - we get data inline */

	ALLOC_GROW(state->pending_packs, state->pending_pack_nr + 1,
		   state->pending_pack_alloc);

	idx = state->pending_pack_nr++;
	oidcpy(&state->pending_packs[idx].pack_id, &pack_id);
	strbuf_init(&state->pending_packs[idx].pack_data, 0);
	strbuf_init(&state->pending_packs[idx].idx_data, 0);
	state->pending_packs[idx].have_pack = 0;
	state->pending_packs[idx].have_idx = 0;

	if (state->verbose)
		fprintf(stderr, "follow-replica: pack_add %s\n",
			oid_to_hex(&pack_id));

	return 0;
}

static size_t find_pending_pack(struct follow_replica_state *state,
				const struct object_id *pack_id)
{
	size_t i;

	for (i = 0; i < state->pending_pack_nr; i++) {
		if (oideq(&state->pending_packs[i].pack_id, pack_id))
			return i;
	}
	return (size_t)-1;
}

static int handle_pack_data(struct follow_replica_state *state,
			    const unsigned char *payload,
			    UNUSED size_t len)
{
	const unsigned char *p = payload;
	struct object_id pack_id;
	uint64_t data_len;
	size_t idx;

	read_oid(&p, &pack_id, state->algop);
	data_len = read_u64(&p);

	idx = find_pending_pack(state, &pack_id);
	if (idx == (size_t)-1) {
		/* Pack not announced via pack_add - create entry */
		ALLOC_GROW(state->pending_packs, state->pending_pack_nr + 1,
			   state->pending_pack_alloc);
		idx = state->pending_pack_nr++;
		oidcpy(&state->pending_packs[idx].pack_id, &pack_id);
		strbuf_init(&state->pending_packs[idx].pack_data, 0);
		strbuf_init(&state->pending_packs[idx].idx_data, 0);
		state->pending_packs[idx].have_pack = 0;
		state->pending_packs[idx].have_idx = 0;
	}

	read_bytes(&p, &state->pending_packs[idx].pack_data);
	state->pending_packs[idx].have_pack = 1;

	if (state->verbose)
		fprintf(stderr, "follow-replica: pack_data %s (%"PRIu64" bytes)\n",
			oid_to_hex(&pack_id), data_len);

	return 0;
}

static int handle_idx_data(struct follow_replica_state *state,
			   const unsigned char *payload,
			   UNUSED size_t len)
{
	const unsigned char *p = payload;
	struct object_id pack_id;
	uint64_t data_len;
	size_t idx;

	read_oid(&p, &pack_id, state->algop);
	data_len = read_u64(&p);

	idx = find_pending_pack(state, &pack_id);
	if (idx == (size_t)-1) {
		error(_("idx_data for unknown pack %s"), oid_to_hex(&pack_id));
		return -1;
	}

	read_bytes(&p, &state->pending_packs[idx].idx_data);
	state->pending_packs[idx].have_idx = 1;

	if (state->verbose)
		fprintf(stderr, "follow-replica: idx_data %s (%"PRIu64" bytes)\n",
			oid_to_hex(&pack_id), data_len);

	return 0;
}

static int write_pack_files(struct follow_replica_state *state,
			    struct repository *repo)
{
	size_t i;
	struct strbuf path = STRBUF_INIT;
	const char *objects_dir;
	int ret = 0;

	objects_dir = repo_get_object_directory(repo);

	for (i = 0; i < state->pending_pack_nr; i++) {
		int fd;

		if (!state->pending_packs[i].have_pack ||
		    !state->pending_packs[i].have_idx) {
			if (state->verbose)
				fprintf(stderr, "follow-replica: skipping incomplete pack %s\n",
					oid_to_hex(&state->pending_packs[i].pack_id));
			continue;
		}

		/* Write .pack file */
		strbuf_reset(&path);
		strbuf_addf(&path, "%s/pack/pack-%s.pack",
			    objects_dir,
			    oid_to_hex(&state->pending_packs[i].pack_id));

		fd = open(path.buf, O_WRONLY | O_CREAT | O_EXCL, 0444);
		if (fd < 0) {
			if (errno == EEXIST) {
				/* Pack already exists, skip */
				if (state->verbose)
					fprintf(stderr, "follow-replica: pack %s already exists\n",
						oid_to_hex(&state->pending_packs[i].pack_id));
				continue;
			}
			error_errno(_("cannot create %s"), path.buf);
			ret = -1;
			continue;
		}

		if (write_in_full(fd, state->pending_packs[i].pack_data.buf,
				  state->pending_packs[i].pack_data.len) < 0) {
			error_errno(_("cannot write %s"), path.buf);
			close(fd);
			unlink(path.buf);
			ret = -1;
			continue;
		}
		close(fd);

		if (state->verbose)
			fprintf(stderr, "follow-replica: wrote %s (%zu bytes)\n",
				path.buf, state->pending_packs[i].pack_data.len);

		/* Write .idx file */
		strbuf_reset(&path);
		strbuf_addf(&path, "%s/pack/pack-%s.idx",
			    objects_dir,
			    oid_to_hex(&state->pending_packs[i].pack_id));

		fd = open(path.buf, O_WRONLY | O_CREAT | O_EXCL, 0444);
		if (fd < 0) {
			if (errno != EEXIST) {
				error_errno(_("cannot create %s"), path.buf);
				ret = -1;
			}
			continue;
		}

		if (write_in_full(fd, state->pending_packs[i].idx_data.buf,
				  state->pending_packs[i].idx_data.len) < 0) {
			error_errno(_("cannot write %s"), path.buf);
			close(fd);
			unlink(path.buf);
			ret = -1;
			continue;
		}
		close(fd);

		if (state->verbose)
			fprintf(stderr, "follow-replica: wrote %s (%zu bytes)\n",
				path.buf, state->pending_packs[i].idx_data.len);
	}

	strbuf_release(&path);
	return ret;
}

static int apply_ref_updates(struct follow_replica_state *state,
			     struct repository *repo)
{
	struct ref_transaction *transaction;
	struct strbuf err = STRBUF_INIT;
	size_t i;
	int ret = 0;

	if (state->ref_update_nr == 0)
		return 0;

	transaction = ref_store_transaction_begin(get_main_ref_store(repo),
						  0, &err);
	if (!transaction) {
		error(_("failed to start ref transaction: %s"), err.buf);
		strbuf_release(&err);
		return -1;
	}

	for (i = 0; i < state->ref_update_nr; i++) {
		const char *refname = state->ref_updates[i].refname;
		const struct object_id *new_oid = &state->ref_updates[i].new_oid;
		uint16_t flags = state->ref_updates[i].flags;

		if (flags & REPLICATE_REF_DELETE) {
			if (ref_transaction_delete(transaction, refname, NULL,
						   NULL, 0, "follow-replica",
						   &err)) {
				error(_("failed to queue delete for %s: %s"),
				      refname, err.buf);
				ret = -1;
				break;
			}
		} else {
			if (ref_transaction_update(transaction, refname,
						   new_oid, NULL, NULL, NULL,
						   0, "follow-replica", &err)) {
				error(_("failed to queue update for %s: %s"),
				      refname, err.buf);
				ret = -1;
				break;
			}
		}
	}

	if (ret == 0) {
		if (ref_transaction_commit(transaction, &err)) {
			error(_("failed to commit ref transaction: %s"), err.buf);
			ret = -1;
		}
	}

	ref_transaction_free(transaction);
	strbuf_release(&err);
	return ret;
}

static int handle_batch_end(struct follow_replica_state *state,
			    struct repository *repo,
			    const unsigned char *payload,
			    UNUSED size_t len)
{
	const unsigned char *p = payload;
	uint64_t seq;
	uint8_t status;
	int ret = 0;

	seq = read_u64(&p);
	/* skip ended_ns, ref_updates, packs, objects */
	p += 8 + 4 + 4 + 4;
	status = read_u8(&p);

	if (state->verbose)
		fprintf(stderr, "follow-replica: batch %"PRIu64" end (status=%d, refs=%zu, packs=%zu)\n",
			seq, status, state->ref_update_nr, state->pending_pack_nr);

	if (status != REPLICATE_STATUS_OK) {
		error(_("upstream reported batch error"));
		state_clear_batch(state);
		return -1;
	}

	/* Write pack files first */
	ret = write_pack_files(state, repo);
	if (ret < 0) {
		state_clear_batch(state);
		return ret;
	}

	/* Then apply ref updates */
	ret = apply_ref_updates(state, repo);

	state_clear_batch(state);
	return ret;
}

static int handle_heartbeat(struct follow_replica_state *state,
			    UNUSED const unsigned char *payload,
			    UNUSED size_t len)
{
	if (state->verbose)
		fprintf(stderr, "follow-replica: heartbeat\n");
	return 0;
}

static int handle_error(UNUSED struct follow_replica_state *state,
			const unsigned char *payload,
			UNUSED size_t len)
{
	const unsigned char *p = payload;
	uint32_t code;
	char *message;

	code = read_u32(&p);
	message = read_str(&p, NULL);

	error(_("upstream error %u: %s"), code, message);
	free(message);

	return -1;
}

static int process_frame(struct follow_replica_state *state,
			 struct repository *repo,
			 struct frame *f)
{
	switch (f->event_type) {
	case REPLICATE_EVENT_STREAM_HEADER:
		return handle_stream_header(state, f->payload, f->payload_len);
	case REPLICATE_EVENT_BATCH_START:
		return handle_batch_start(state, f->payload, f->payload_len);
	case REPLICATE_EVENT_REF_UPDATE:
		return handle_ref_update(state, f->payload, f->payload_len);
	case REPLICATE_EVENT_PACK_ADD:
		return handle_pack_add(state, f->payload, f->payload_len);
	case REPLICATE_EVENT_PACK_DATA:
		return handle_pack_data(state, f->payload, f->payload_len);
	case REPLICATE_EVENT_IDX_BLOB:
		return handle_idx_data(state, f->payload, f->payload_len);
	case REPLICATE_EVENT_BATCH_END:
		return handle_batch_end(state, repo, f->payload, f->payload_len);
	case REPLICATE_EVENT_HEARTBEAT:
		return handle_heartbeat(state, f->payload, f->payload_len);
	case REPLICATE_EVENT_ERROR:
		return handle_error(state, f->payload, f->payload_len);
	default:
		/* Unknown event type - skip */
		if (state->verbose)
			fprintf(stderr, "follow-replica: unknown event type 0x%02x\n",
				f->event_type);
		return 0;
	}
}

static const char * const follow_replica_usage[] = {
	N_("git follow-replica [<options>]"),
	NULL
};

int cmd_follow_replica(int argc, const char **argv, const char *prefix,
		       struct repository *repo)
{
	struct follow_replica_state state = FOLLOW_REPLICA_STATE_INIT;
	int verbose = 0;
	struct option options[] = {
		OPT__VERBOSE(&verbose, N_("be verbose")),
		OPT_END()
	};
	struct frame f;
	int ret = 0;

	argc = parse_options(argc, argv, prefix, options, follow_replica_usage, 0);

	if (argc > 0) {
		error(_("too many arguments"));
		usage_with_options(follow_replica_usage, options);
	}

	repo_config(repo, git_default_config, NULL);

	state.verbose = verbose;

	/* Main loop: read and process frames from stdin */
	while ((ret = read_frame(0, &f)) > 0) {
		ret = process_frame(&state, repo, &f);
		frame_release(&f);
		if (ret < 0)
			break;
	}

	if (ret < 0 && !state.verbose)
		error(_("error reading stream"));

	state_release(&state);
	return ret < 0 ? 1 : 0;
}
