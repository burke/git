/*
 * builtin/replicate.c - Long-running fetch with event stream output
 *
 * Fetches a remote on a timer and emits a binary or JSON event stream
 * describing ref updates and new packs. Never unpacks packfiles;
 * enumerates .idx for fast OID/offset metadata.
 */

#define USE_THE_REPOSITORY_VARIABLE

#include "builtin.h"
#include "config.h"
#include "gettext.h"
#include "hex.h"
#include "parse-options.h"
#include "refs.h"
#include "refspec.h"
#include "remote.h"
#include "repository.h"
#include "transport.h"
#include "packfile.h"
#include "wrapper.h"
#include "replicate.h"

static const char * const builtin_replicate_usage[] = {
	N_("git replicate [<options>]"),
	NULL
};

/*
 * Compute a stable repository identifier from .git path and remote URL.
 * This is a 32-byte hash used to identify the repo in the event stream.
 */
static void compute_repo_id(struct repository *repo, const char *remote_url,
			    unsigned char *repo_id)
{
	struct git_hash_ctx ctx;
	const struct git_hash_algo *algop = repo->hash_algo;

	algop->init_fn(&ctx);
	if (repo->gitdir)
		git_hash_update(&ctx, repo->gitdir, strlen(repo->gitdir));
	git_hash_update(&ctx, ":", 1);
	if (remote_url)
		git_hash_update(&ctx, remote_url, strlen(remote_url));
	git_hash_final(repo_id, &ctx);

	/* Zero-pad if hash is smaller than 32 bytes */
	if (algop->rawsz < 32)
		memset(repo_id + algop->rawsz, 0, 32 - algop->rawsz);
}

/*
 * Compare remote refs against our cached view of them (from last fetch).
 * Populates ref_updates list with changes. Does NOT emit events.
 * Updates cached_refs to match current remote state.
 */
static int compare_remote_refs(const struct ref *remote_refs,
			       struct ref_snapshot *cached_refs,
			       struct ref_update_list *updates,
			       const struct git_hash_algo *algop)
{
	const struct ref *r;
	size_t i;

	ref_update_list_clear(updates);

	/*
	 * For each remote ref, check if it exists in our cache with the same OID.
	 * This detects creates and updates.
	 */
	for (r = remote_refs; r; r = r->next) {
		struct object_id old_oid;
		int found = 0;

		/* Skip symbolic refs and special refs */
		if (r->symref || !starts_with(r->name, "refs/"))
			continue;

		oidclr(&old_oid, algop);

		/* Look for this ref in our cache */
		for (i = 0; i < cached_refs->nr; i++) {
			if (!strcmp(cached_refs->entries[i].refname, r->name)) {
				found = 1;
				oidcpy(&old_oid, &cached_refs->entries[i].oid);
				break;
			}
		}

		if (!found) {
			/* New ref */
			struct ref_update *upd;
			ALLOC_GROW(updates->updates, updates->nr + 1, updates->alloc);
			upd = &updates->updates[updates->nr++];
			upd->refname = xstrdup(r->name);
			oidcpy(&upd->old_oid, &old_oid);
			oidcpy(&upd->new_oid, &r->old_oid);
			upd->flags = REPLICATE_REF_CREATE;
		} else if (!oideq(&old_oid, &r->old_oid)) {
			/* OID changed */
			struct ref_update *upd;
			ALLOC_GROW(updates->updates, updates->nr + 1, updates->alloc);
			upd = &updates->updates[updates->nr++];
			upd->refname = xstrdup(r->name);
			oidcpy(&upd->old_oid, &old_oid);
			oidcpy(&upd->new_oid, &r->old_oid);
			upd->flags = 0;
		}
	}

	/*
	 * Check for deleted refs: refs in cache that aren't on remote anymore.
	 */
	for (i = 0; i < cached_refs->nr; i++) {
		const struct ref *found = NULL;

		for (r = remote_refs; r; r = r->next) {
			if (!strcmp(r->name, cached_refs->entries[i].refname)) {
				found = r;
				break;
			}
		}

		if (!found) {
			/* Ref was deleted */
			struct ref_update *upd;
			ALLOC_GROW(updates->updates, updates->nr + 1, updates->alloc);
			upd = &updates->updates[updates->nr++];
			upd->refname = xstrdup(cached_refs->entries[i].refname);
			oidcpy(&upd->old_oid, &cached_refs->entries[i].oid);
			oidclr(&upd->new_oid, algop);
			upd->flags = REPLICATE_REF_DELETE;
		}
	}

	/*
	 * Update the cache to match current remote state.
	 */
	ref_snapshot_clear(cached_refs);
	for (r = remote_refs; r; r = r->next) {
		struct ref_snapshot_entry *entry;

		if (r->symref || !starts_with(r->name, "refs/"))
			continue;

		ALLOC_GROW(cached_refs->entries, cached_refs->nr + 1, cached_refs->alloc);
		entry = &cached_refs->entries[cached_refs->nr++];
		oidcpy(&entry->oid, &r->old_oid);
		entry->refname = xstrdup(r->name);
		entry->is_symref = 0;
	}

	return 0;
}

/*
 * Perform a single fetch and emit events for any changes detected.
 * Only emits batch_start/batch_end if there are actual updates.
 * Sets *emitted to 1 if a batch was emitted, 0 otherwise.
 * Returns 0 on success, non-zero on error.
 */
static int do_fetch_batch(struct repository *repo,
			  struct replicate_options *opts,
			  uint64_t seq,
			  struct ref_snapshot *cached_remote_refs,
			  struct pack_snapshot *before_packs,
			  int *emitted)
{
	struct remote *remote;
	struct transport *transport;
	const struct ref *remote_refs;
	struct ref *refs_to_fetch = NULL;
	struct pack_snapshot after_packs = PACK_SNAPSHOT_INIT;
	struct pack_diff_list new_packs = PACK_DIFF_LIST_INIT;
	struct ref_update_list ref_updates = REF_UPDATE_LIST_INIT;
	const struct git_hash_algo *algop = repo->hash_algo;
	uint64_t started_ns, ended_ns;
	uint32_t pack_count = 0;
	uint8_t status = REPLICATE_STATUS_OK;
	size_t i;
	int ret = 0;
	int has_updates = 0;

	*emitted = 0;
	started_ns = replicate_time_ns();

	/* Get remote */
	remote = remote_get(opts->remote_name);
	if (!remote || !remote->url.nr) {
		if (opts->protocol == REPLICATE_PROTO_JSON)
			replicate_emit_json_error(1, "remote not found");
		else
			replicate_emit_error(1, "remote not found");
		return -1;
	}

	/* Create transport */
	transport = transport_get(remote, remote->url.v[0]);
	if (!transport) {
		if (opts->protocol == REPLICATE_PROTO_JSON)
			replicate_emit_json_error(2, "failed to create transport");
		else
			replicate_emit_error(2, "failed to create transport");
		return -1;
	}

	/*
	 * Tell transport to keep pack files instead of unpacking.
	 * This ensures we get .idx files we can enumerate for object IDs.
	 */
	transport_set_option(transport, TRANS_OPT_KEEP, "true");

	/* Get remote refs */
	remote_refs = transport_get_remote_refs(transport, NULL);
	if (!remote_refs) {
		if (opts->protocol == REPLICATE_PROTO_JSON)
			replicate_emit_json_error(3, "failed to get remote refs");
		else
			replicate_emit_error(3, "failed to get remote refs");
		transport_disconnect(transport);
		return -1;
	}

	/*
	 * Compare remote refs against our cached view.
	 * This populates ref_updates and updates the cache.
	 */
	compare_remote_refs(remote_refs, cached_remote_refs, &ref_updates, algop);

	/*
	 * Copy refs for fetching. We need a mutable copy since
	 * transport_fetch_refs modifies the ref list.
	 */
	{
		const struct ref *r;
		struct ref **tail = &refs_to_fetch;
		for (r = remote_refs; r; r = r->next) {
			struct ref *copy = alloc_ref(r->name);
			oidcpy(&copy->old_oid, &r->old_oid);
			*tail = copy;
			tail = &copy->next;
		}
	}

	/* Perform the fetch */
	if (refs_to_fetch) {
		ret = transport_fetch_refs(transport, refs_to_fetch);
		if (ret) {
			if (opts->protocol == REPLICATE_PROTO_JSON)
				replicate_emit_json_error(4, "fetch failed");
			else
				replicate_emit_error(4, "fetch failed");
			status = REPLICATE_STATUS_ERROR;
		}
	}

	/*
	 * Update remote-tracking refs to record what we fetched.
	 * Without this, git doesn't know what objects we have and
	 * will re-fetch everything on the next iteration.
	 */
	if (status == REPLICATE_STATUS_OK && remote->fetch.nr > 0) {
		const struct ref *r;
		struct ref_transaction *transaction;
		struct strbuf err = STRBUF_INIT;

		transaction = ref_store_transaction_begin(
			get_main_ref_store(repo), 0, &err);
		if (!transaction) {
			warning("failed to start ref transaction: %s", err.buf);
			strbuf_release(&err);
		} else {
			for (r = remote_refs; r; r = r->next) {
				struct strbuf remote_ref = STRBUF_INIT;
				const char *dst;

				/* Skip symbolic refs and special refs */
				if (r->symref || !starts_with(r->name, "refs/"))
					continue;

				/*
				 * Apply the fetch refspec to get the local
				 * remote-tracking ref name.
				 */
				dst = apply_refspecs(&remote->fetch, r->name);
				if (!dst)
					continue;

				strbuf_addstr(&remote_ref, dst);

				ref_transaction_update(transaction,
						       remote_ref.buf,
						       &r->old_oid,
						       NULL,
						       NULL, NULL,
						       0,
						       "replicate: fetch",
						       &err);

				strbuf_release(&remote_ref);
			}

			if (ref_transaction_commit(transaction, &err))
				warning("failed to update remote refs: %s", err.buf);

			ref_transaction_free(transaction);
			strbuf_release(&err);
		}
	}

	transport_disconnect(transport);

	/* Free the copied refs */
	free_refs(refs_to_fetch);

	/* Snapshot packs after fetch */
	pack_snapshot_capture(&after_packs, repo);
	pack_snapshot_sort(&after_packs);

	/* Compute pack diffs */
	pack_snapshot_diff(before_packs, &after_packs, &new_packs);
	pack_count = (uint32_t)new_packs.nr;

	/*
	 * Only emit batch events if there are actual updates.
	 * Silent no-ops reduce noise for consumers.
	 */
	has_updates = (ref_updates.nr > 0 || pack_count > 0 ||
		       status == REPLICATE_STATUS_ERROR);

	if (has_updates) {
		*emitted = 1;

		/* Emit batch start */
		if (opts->protocol == REPLICATE_PROTO_JSON)
			replicate_emit_json_batch_start(seq, opts->remote_name, started_ns);
		else
			replicate_emit_batch_start(seq, opts->remote_name, started_ns);

		/* Emit ref updates */
		for (i = 0; i < ref_updates.nr; i++) {
			struct ref_update *upd = &ref_updates.updates[i];
			if (opts->protocol == REPLICATE_PROTO_JSON)
				replicate_emit_json_ref_update(upd->refname,
							       &upd->old_oid,
							       &upd->new_oid,
							       upd->flags,
							       algop);
			else
				replicate_emit_ref_update(upd->refname,
							  &upd->old_oid,
							  &upd->new_oid,
							  upd->flags,
							  algop);
		}

		/* Emit new packs */
		for (i = 0; i < new_packs.nr; i++) {
			struct pack_snapshot_entry *pack = new_packs.new_packs[i];
			struct object_id idx_id;

			/* For now, use pack hash for both pack_id and idx_id */
			oidcpy(&idx_id, &pack->hash);

			if (opts->protocol == REPLICATE_PROTO_JSON)
				replicate_emit_json_pack_add(&pack->hash, &idx_id,
							     pack->num_objects,
							     pack->pack_size,
							     pack->path,
							     REPLICATE_PACK_SOURCE_FETCH,
							     algop);
			else
				replicate_emit_pack_add(&pack->hash, &idx_id,
							pack->num_objects,
							pack->pack_size,
							pack->path,
							REPLICATE_PACK_SOURCE_FETCH,
							algop);

			/* Emit raw pack file contents */
			{
				struct strbuf pack_path = STRBUF_INIT;
				struct strbuf pack_contents = STRBUF_INIT;

				strbuf_addstr(&pack_path, repo->objects->sources->path);
				strbuf_addstr(&pack_path, "/pack/");
				strbuf_addstr(&pack_path, pack->path);

				if (strbuf_read_file(&pack_contents, pack_path.buf, 0) >= 0) {
					if (opts->protocol == REPLICATE_PROTO_JSON)
						replicate_emit_json_pack_data(
							&pack->hash,
							(unsigned char *)pack_contents.buf,
							pack_contents.len, algop);
					else
						replicate_emit_pack_data(
							&pack->hash,
							(unsigned char *)pack_contents.buf,
							pack_contents.len, algop);
				}
				strbuf_release(&pack_contents);
				strbuf_release(&pack_path);
			}

			/* Emit raw idx file contents */
			{
				struct strbuf idx_path = STRBUF_INIT;
				struct strbuf idx_contents = STRBUF_INIT;
				size_t path_len;

				strbuf_addstr(&idx_path, repo->objects->sources->path);
				strbuf_addstr(&idx_path, "/pack/");
				strbuf_addstr(&idx_path, pack->path);

				/* Replace .pack with .idx */
				path_len = idx_path.len;
				if (path_len > 5 &&
				    !strcmp(idx_path.buf + path_len - 5, ".pack")) {
					strbuf_setlen(&idx_path, path_len - 5);
					strbuf_addstr(&idx_path, ".idx");
				}

				if (strbuf_read_file(&idx_contents, idx_path.buf, 0) >= 0) {
					if (opts->protocol == REPLICATE_PROTO_JSON)
						replicate_emit_json_idx_data(
							&pack->hash,
							(unsigned char *)idx_contents.buf,
							idx_contents.len, algop);
					else
						replicate_emit_idx_data(
							&pack->hash,
							(unsigned char *)idx_contents.buf,
							idx_contents.len, algop);
				}
				strbuf_release(&idx_contents);
				strbuf_release(&idx_path);
			}
		}

		/* Emit batch end */
		ended_ns = replicate_time_ns();

		if (opts->protocol == REPLICATE_PROTO_JSON)
			replicate_emit_json_batch_end(seq, ended_ns,
						      (uint32_t)ref_updates.nr,
						      pack_count, 0, status);
		else
			replicate_emit_batch_end(seq, ended_ns,
						 (uint32_t)ref_updates.nr,
						 pack_count, 0, status);
	} else {
		ended_ns = replicate_time_ns();
	}

	/* Log to stderr for observability */
	{
		uint64_t elapsed_ms = (ended_ns - started_ns) / 1000000;
		fprintf(stderr, "replicate: fetch completed in %"PRIu64"ms "
			"(refs:%zu packs:%"PRIu32" status:%s)\n",
			elapsed_ms, ref_updates.nr, pack_count,
			status == REPLICATE_STATUS_OK ? "ok" : "error");
	}

	/* Update before_packs for next iteration */
	pack_snapshot_clear(before_packs);
	*before_packs = after_packs;
	memset(&after_packs, 0, sizeof(after_packs));

	pack_diff_list_clear(&new_packs);
	ref_update_list_clear(&ref_updates);

	return (status == REPLICATE_STATUS_OK) ? 0 : -1;
}

static int git_replicate_config(const char *k, const char *v,
				const struct config_context *ctx,
				void *cb)
{
	struct replicate_options *opts = cb;

	if (!strcmp(k, "replicate.remote")) {
		opts->remote_name = xstrdup(v);
		return 0;
	}
	if (!strcmp(k, "replicate.mininterval")) {
		opts->min_interval_ms = git_config_int(k, v, ctx->kvi);
		return 0;
	}
	if (!strcmp(k, "replicate.heartbeat")) {
		opts->heartbeat_ms = git_config_int(k, v, ctx->kvi);
		return 0;
	}
	if (!strcmp(k, "replicate.maxbackoff")) {
		opts->max_backoff_ms = git_config_int(k, v, ctx->kvi);
		return 0;
	}
	if (!strcmp(k, "replicate.protocol")) {
		if (!strcmp(v, "json"))
			opts->protocol = REPLICATE_PROTO_JSON;
		else
			opts->protocol = REPLICATE_PROTO_BINARY;
		return 0;
	}

	return 0;
}

int cmd_replicate(int argc, const char **argv, const char *prefix,
		  struct repository *repo)
{
	struct replicate_options opts = REPLICATE_OPTIONS_INIT;
	struct ref_snapshot before_refs = REF_SNAPSHOT_INIT;
	struct pack_snapshot before_packs = PACK_SNAPSHOT_INIT;
	unsigned char repo_id[32];
	uint64_t seq = 0;
	uint32_t features = 0;
	const char *remote_name = NULL;
	int min_interval_ms = -1;
	int heartbeat_ms = -1;
	int json = 0;
	int single_batch = 0;
	int verbose = 0;

	struct option options[] = {
		OPT_STRING(0, "remote", &remote_name, N_("name"),
			   N_("remote to fetch from (default: origin)")),
		OPT_INTEGER(0, "min-interval", &min_interval_ms,
			    N_("minimum time between fetch attempts in milliseconds")),
		OPT_INTEGER(0, "heartbeat", &heartbeat_ms,
			    N_("heartbeat interval in milliseconds")),
		OPT_BOOL(0, "json", &json,
			 N_("emit JSON instead of binary protocol")),
		OPT_BOOL(0, "single-batch", &single_batch,
			 N_("run one fetch then exit")),
		OPT__VERBOSE(&verbose, N_("be verbose")),
		OPT_END()
	};

	/* Load config */
	repo_config(repo, git_replicate_config, &opts);

	argc = parse_options(argc, argv, prefix, options,
			     builtin_replicate_usage, 0);

	/* Apply command-line overrides */
	if (remote_name)
		opts.remote_name = remote_name;
	if (min_interval_ms >= 0)
		opts.min_interval_ms = min_interval_ms;
	if (heartbeat_ms >= 0)
		opts.heartbeat_ms = heartbeat_ms;
	if (json)
		opts.protocol = REPLICATE_PROTO_JSON;
	if (single_batch)
		opts.single_batch = 1;
	if (verbose)
		opts.verbose = 1;

	/* Compute features bitmask */
	if (opts.protocol == REPLICATE_PROTO_JSON)
		features |= REPLICATE_FEATURE_JSON_DEBUG;

	/* Compute stable repo ID */
	{
		struct remote *remote = remote_get(opts.remote_name);
		const char *url = (remote && remote->url.nr) ?
				  remote->url.v[0] : "";
		compute_repo_id(repo, url, repo_id);
	}

	/* Emit stream header */
	if (opts.protocol == REPLICATE_PROTO_JSON)
		replicate_emit_json_stream_header(repo->hash_algo, features,
						  repo_id);
	else
		replicate_emit_stream_header(repo->hash_algo, features, repo_id);

	/*
	 * Initialize snapshots. The ref cache starts empty so the first
	 * batch will report all remote refs as "created". This establishes
	 * the baseline.
	 */
	ref_snapshot_init(&before_refs);
	pack_snapshot_capture(&before_packs, repo);
	pack_snapshot_sort(&before_packs);

	/* Main loop */
	for (;;) {
		uint64_t batch_start, batch_end, elapsed;
		unsigned int sleep_time;
		int emitted = 0;

		batch_start = replicate_time_ns();

		do_fetch_batch(repo, &opts, seq + 1, &before_refs, &before_packs,
			       &emitted);
		if (emitted)
			seq++;

		batch_end = replicate_time_ns();
		elapsed = (batch_end - batch_start) / 1000000; /* to ms */

		if (opts.single_batch)
			break;

		/*
		 * Calculate sleep time. If fetch took longer than min_interval,
		 * start the next fetch immediately. Otherwise wait for the
		 * remainder of min_interval.
		 */
		if (elapsed < opts.min_interval_ms)
			sleep_time = opts.min_interval_ms - (unsigned int)elapsed;
		else
			sleep_time = 0;

		if (sleep_time > 0) {
			/*
			 * Sleep in heartbeat intervals so we can emit
			 * heartbeat events to keep consumers alive.
			 */
			while (sleep_time > 0) {
				unsigned int chunk = (sleep_time < opts.heartbeat_ms) ?
						     sleep_time : opts.heartbeat_ms;

				sleep_millisec(chunk);
				sleep_time -= chunk;

				if (sleep_time > 0) {
					uint64_t now = replicate_time_ns();
					if (opts.protocol == REPLICATE_PROTO_JSON)
						replicate_emit_json_heartbeat(now);
					else
						replicate_emit_heartbeat(now);
				}
			}
		}
	}

	ref_snapshot_clear(&before_refs);
	pack_snapshot_clear(&before_packs);

	return 0;
}
