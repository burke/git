# Index Format v5: Design Decisions

Each section records a design decision, the alternatives considered,
the chosen approach, and the rationale.

---

## Decision 1: Delta Replacement Layout — Separated Arrays

### Decision

Replacement entries in the delta file use **separated arrays**: a dense
`uint32_t` array of base indices followed by a dense array of 88-byte
entries, position-correlated (`replacement_indices[r]` corresponds to
`replacement_entries[r]`).

### Alternatives Considered

**Interleaved records** (92-byte: uint32 base_index + 88-byte entry) —
simpler layout but wastes cache lines during the merge scan.

### Rationale

The reader's hot loop during merged-view construction walks replacement
indices sequentially to find matches against the current base index.
With separated arrays, the index scan touches 4 bytes per replacement —
an array of `num_replacements` uint32 values fits in L1/L2 for typical
delta sizes (<10K replacements = <40KB). Entry data is only dereferenced
on match, via `replacement_entries[r]` at the same array position.

With interleaved 92-byte records, the index scan wastes cache lines
loading 88 bytes of entry data between each 4-byte index value. For
1000 replacements, that's 92KB vs 4KB for just the index scan.

---

## Decision 2: Change Tracking — Reuse `ce->index`, Propagate on Replace

### Decision

Track which base entry each `cache_entry` was materialized from using
the existing `ce->index` field with the convention `ce->index =
base_index + 1`. A value of 0 means "not from v5 base" (new entry).

### Specification

**Convention**: `ce->index = base_index + 1`. This matches the field's
existing zero-initialized default: `make_empty_cache_entry()` zeroes
the struct via `mem_pool__ce_calloc()`, so newly allocated entries
automatically get `ce->index = 0`.

**Initialization**: Set during materialization (PLAN.md §3.4). Entries
from the base get `ce->index = i + 1`, replacements get
`ce->index = replacement_indices[r] + 1`, additions get `ce->index = 0`.

**Array shifts don't matter**: `add_index_entry()` and
`remove_index_entry_at()` shift the `istate->cache[]` pointer array.
`ce->index` records the *base entry index*, not the cache array
position, so shifts have no effect.

**Propagation on replace**: When `add_index_entry()` replaces an
existing entry at the same name+stage position (via
`replace_index_entry()` in `read-cache.c`), the old entry's base
linkage must transfer to the new entry:

```c
static void replace_index_entry(struct index_state *istate, int nr,
                                struct cache_entry *ce)
{
    struct cache_entry *old = istate->cache[nr];

    /*
     * Propagate v5 base linkage: if the old entry was materialized
     * from the v5 base and the new entry has no base linkage (newly
     * allocated), inherit it. This allows the delta writer to emit
     * a compact replacement instead of a delete + add.
     */
    if (old->index && !ce->index)
        ce->index = old->index;

    /* ... existing code: remove_name_hash, set_index_entry ... */
}
```

This handles the common case: `git add file` creates a new `cache_entry`
(OID changed, `ce->index = 0`), calls `add_index_entry()`, which finds
the existing entry and calls `replace_index_entry()`. The old entry's
`ce->index` (pointing to the base) transfers to the new entry. The delta
writer sees `ce->index > 0`, compares against the base, detects the OID
change, and emits a replacement.

Without propagation, the delta writer would see `ce->index = 0` (looks
like a new addition) and the base entry would appear deleted. The result
is still correct (delete + add instead of replacement) but produces a
slightly larger delta.

**Delta production algorithm** (PLAN.md §4.3):

```
// Phase 1: Classify entries
// Allocate a bitmap of base_entry_count bits, initially all-zero.

for i = 0..istate->cache_nr-1:
    ce = istate->cache[i]
    if ce->index > 0:
        base_idx = ce->index - 1
        set referenced_bitmap[base_idx]
        if v5_entry_changed(ce, &base_entries[base_idx]):
            append (base_idx, ce) to replacements list
    else:
        append ce to additions list

// Phase 2: Detect deletions
// Any base entry not referenced is deleted.
for i = 0..base_entry_count-1:
    if !referenced_bitmap[i]:
        set delete_bitmap[i]
```

This is O(cache_nr + base_entry_count), one pass over the cache plus
one scan of the bitmap.

**Mutual exclusion with split-index**: `ce->index` is already used by
split-index for a different purpose. Since v5 and split-index are
mutually exclusive (PLAN.md §8.5), there is no conflict. The check in
`tweak_split_index()` (which disables split-index when v5 is active)
ensures the field is never used for both purposes simultaneously.

### Alternatives Considered

1. **Add `int32_t v5_base_index` to `struct cache_entry`** — clean but
   adds 4 bytes to every entry in every format, affecting all of git.
2. **Parallel arrays in `struct index_v5_state`** — avoids struct
   changes but requires maintaining a parallel array that must stay in
   sync with `istate->cache[]` through insertions and removals.

---

## Decision 3: `ce_name()` Accessor Deferred to Series 8

### Decision

The `ce_name()` accessor conversion (~200 callsites) is deferred to
Series 8 (future zero-copy). The Phase 1 materialized-wrapper path
copies names into `cache_entry.name[]`, so `ce->name` works as-is
for all ~125 existing callsites.

### Rationale

- The materialized-wrapper path is the committed Phase 1 strategy.
  It copies names into `ce->name[]`. No accessor is needed.
- The zero-copy path (Phase 2 / Series 8) is where entries in
  `istate->cache[]` point directly into the mmap and have
  `name_offset` instead of `name[]`. That path carries its own prep.
- Deferring removes 8 patches and ~3 weeks from the prep phase.
- If/when Series 8 ships, the `ce_name()` conversion becomes patches
  01–08 of that series.

---

## Decision 4: Merged View — Three-Pointer O(N+R+A) Single-Pass Merge

### Decision

Build the merged cache in a single O(N+R+A) pass using three pointers:
one into the base entry array, one into the replacement indices, and
one into the addition entries.

### Algorithm

```
r = 0    // pointer into delta_replacement_indices (sorted by base_index)
a = 0    // pointer into delta_additions (sorted by name+stage)
out = 0  // write cursor into istate->cache[]

for i = 0..base_entry_count-1:

    // Emit any additions that sort before base entry i.
    // (Only executes when there are additions, which is uncommon
    // for stat-refresh writes. The branch is perfectly predicted
    // as not-taken in the common case.)
    base_name = base_name_table + base_entries[i].name_offset
    while a < num_additions:
        add_name = delta_name_table + delta_additions[a].name_offset
        cmp = cache_name_stage_compare(
            add_name, delta_additions[a].name_len,
            (delta_additions[a].ce_flags & CE_STAGEMASK) >> CE_STAGESHIFT,
            base_name, base_entries[i].name_len,
            (base_entries[i].ce_flags & CE_STAGEMASK) >> CE_STAGESHIFT)
        if cmp >= 0: break
        istate->cache[out++] = materialize(&delta_additions[a],
                                            delta_name_table, 0)
        a++

    // Skip deleted base entries
    if delete_bitmap_size > 0 &&
       (delete_bitmap[i / 8] & (1 << (i % 8))):
        continue

    // Substitute replacement or emit base entry
    if r < num_replacements && replacement_indices[r] == i:
        istate->cache[out++] = materialize(&delta_replacements[r],
                                            delta_name_table,
                                            replacement_indices[r] + 1)
        r++
    else:
        istate->cache[out++] = materialize(&base_entries[i],
                                            base_name_table,
                                            i + 1)

// Emit remaining additions (sort after all base entries)
while a < num_additions:
    istate->cache[out++] = materialize(&delta_additions[a],
                                        delta_name_table, 0)
    a++

istate->cache_nr = out
```

The third argument to `materialize()` is the `ce->index` value (Decision
2): `base_index + 1` for base/replacement entries, `0` for additions.

### Performance Characteristics

| Scenario | Name comparisons | Total work |
|----------|-----------------|------------|
| No delta (base only) | 0 | O(N) — just materialize |
| Stat-refresh delta (R replacements, 0 additions) | 0 | O(N + R) — no name touches for additions |
| Mixed delta (R replacements, A additions, D deletions) | A name comparisons during interleave | O(N + R + A) |

The common case (stat-refresh after `git status`) has zero additions,
so the inner `while` loop never executes and the merge degenerates to a
single pass over base entries checking the deletion bitmap and
replacement indices. No name comparisons, no name table access for
non-replaced base entries beyond what materialization already requires.

The delta encodes "no deletions" with `delete_bitmap_size = 0`
(section omitted). Readers treat this as an all-zero bitmap.

### Alternatives Considered

- **Binary search** O(N log R) — strictly worse when both sequences are sorted.
- **Two-pass** (apply replacements/deletions, then merge additions) — requires
  a temporary array (~24MB) or in-place insertion with memmove O(N × A).

---

## Decision 5: Racy Timestamp Handling — Explicit Smudge After Lock

### Decision

The write path runs the same racy-clean smudge logic as v4
(`ce_smudge_racily_clean_entry()`), preserving existing semantics.
This happens **after** the delta lock is acquired and the base
freshness check passes, but **before** computing the delta diff.

### Read Path

`istate->timestamp` is set from the delta file's `fstat()` mtime. If
no delta exists (base only), use the base file's mtime:

```c
if (delta_mmap) {
    istate->timestamp.sec  = delta_stat.st_mtime;
    istate->timestamp.nsec = ST_MTIME_NSEC(delta_stat);
} else {
    istate->timestamp.sec  = base_stat.st_mtime;
    istate->timestamp.nsec = ST_MTIME_NSEC(base_stat);
}
```

### Write Path

```c
static void v5_smudge_racily_clean_entries(struct index_state *istate)
{
    for (uint32_t i = 0; i < istate->cache_nr; i++) {
        struct cache_entry *ce = istate->cache[i];

        if (!ce_uptodate(ce) && is_racy_timestamp(istate, ce))
            ce_smudge_racily_clean_entry(istate, ce);
    }
}
```

Entries that are truly racily clean (as determined by
`ce_smudge_racily_clean_entry()`) get `sd_size` smudged to 0, so
`v5_entry_changed()` sees a difference and emits replacements.
No special-case code is needed downstream. The dual-write path also
sees the same smudged entries, keeping v4 and v5 files consistent.

### Ordering: After Lock + Freshness Check

The smudge step mutates `istate->cache[]` entries (zeroing `sd_size`).
It must happen **after** the delta lock is acquired and the base
freshness check passes (Decision 8). If the base is stale,
`INDEX_V5_STALE_BASE` is returned and the caller re-reads — smudging
against stale data would be wasted work and potentially incorrect
(the reference timestamp came from a now-replaced delta file).

The sequence inside `index_v5_write()` is:
1. Acquire delta lock
2. Freshness check (may return `INDEX_V5_STALE_BASE`)
3. Smudge racily-clean entries
4. Compute delta (classify, diff, write)
5. Dual-write v4 if enabled

### Why Before Delta Diff, Not During?

Placing the smudge step before the delta diff (rather than inside the
serialization loop) means:
1. The diff loop (`v5_entry_changed`) has a single uniform code path.
2. Smudged entries are visible in `istate->cache[]` for the rest of
   the process's lifetime (matches v4 behavior — once smudged, the
   entry stays smudged until the next refresh).
3. The dual-write path (writing a v4 `.git/index` alongside the v5
   delta) also sees the smudged entries, so both files are consistent.

### Compaction

When writing a new base during compaction, run the same v4
racy-clean smudge pass with the compaction-write timestamp as the
reference time.

---

## Decision 6: Thread the Materialization Loop

### Decision

**Thread the materialization loop**, following the existing IEOT pattern
in `load_cache_entries_threaded()` (`read-cache.c:2038`).

### Thread Structure

```c
struct v5_load_block {
    /* Inputs (read-only, set by main thread) */
    const struct v5_disk_entry *entries;
    const char *name_table;
    const uint32_t *base_indices;  /* ce->index values; NULL for additions */
    uint32_t count;

    /* Outputs (written by worker thread) */
    struct mem_pool pool;          /* private bump allocator */
    struct cache_entry **ce_array; /* materialized entries */
};
```

### Algorithm

```
1. Build the merged entry list (three-pointer merge from Decision 4).
   Result: an array of lightweight descriptors in final sorted order.
   Materialization is deferred to the parallel step.

2. Determine thread count:
     nr_threads = index_threads_config(istate->repo)
     if nr_threads <= 0:
         nr_threads = online_cpus()
     nr_threads = min(nr_threads, DIV_ROUND_UP(merged_count, THREAD_COST))
     /* THREAD_COST = 10000, same as v4 */

   If nr_threads == 1, skip threading overhead; materialize inline.

3. Divide merged[] into nr_threads blocks of ~equal size.
   Block boundaries can be at any index (no serial dependencies).

4. Spawn worker threads.
   Each worker for block b:
     a. Initialize private mem_pool (sized for block's entry count).
     b. Allocate output ce_array.
     c. Materialize each entry: copy fields from mmap, copy name,
        set ce->index.

5. Main thread: join all workers.

6. Concatenate per-block ce_array[] into istate->cache[].

7. Adopt per-thread mem_pools into istate->v5->thread_pools.
   Freed in release_index() via mem_pool_discard().
```

### Expected Performance (3M entries, Apple Silicon M-series, 8 P-cores)

| Configuration | Time | Bottleneck |
|--------------|------|------------|
| Single-threaded materialization | ~60ms | Sequential memcpy through 1.1GB |
| 8-threaded materialization | ~10ms | DRAM bandwidth (~100GB/s) |
| v4 8-threaded (IEOT) | ~50ms | Prefix decompression serial dependency |
| v5 zero-copy (future Phase 2) | ~6ms | Pointer array construction only |

### Why Per-Thread mem_pools?

The existing `istate->ce_mem_pool` is a single bump allocator. Concurrent
`mem_pool_alloc()` from multiple threads would require locking,
serializing the allocation. Per-thread pools eliminate contention
entirely. After materialization, the pools are linked into `istate->v5`.
`release_index()` frees all of them.

---

## Decision 7: File Integrity — CRC32C Trailing Checksums

### Decision

Both the base and delta files have a **trailing 4-byte CRC32C checksum**
covering all preceding bytes.

### Read Path

After mmap, compute CRC32C of the mapped data (excluding the trailing
4 bytes) and compare against the stored checksum.
- Base file CRC mismatch: fatal error (the base is required).
- Delta file CRC mismatch: fatal error (corruption must not be silently
  ignored, since that can drop un-compacted updates).

Only `base_generation` mismatch (Decision 8) is treated as "stale delta,
ignore and use base-only".

When `index.skipHash = true`, skip CRC32C verification on read (but the
checksum is always written). This matches v4 *read* semantics (skip
verification); unlike v4, v5 still writes the checksum field.

### Write Path

Compute CRC32C and append before closing the lockfile.

### Why CRC32C, Not SHA-1?

| Property | SHA-1 | CRC32C |
|----------|-------|--------|
| Base file (~498MB) compute time | ~1.2s | ~5ms (HW-accelerated) |
| Delta file (~170KB) compute time | <1ms | <1μs |
| Collision resistance | Cryptographic | 32-bit, ~1 in 4 billion |

The index checksum's purpose is **corruption detection**, not
cryptographic integrity (the index is local, never transferred to
untrusted parties). CRC32C provides adequate error detection at 3
orders of magnitude less cost. Apple Silicon has hardware CRC32C
via the ARMv8 `crc32c` instruction; x86-64 has SSE4.2 `_mm_crc32_*`.

### fsync Discipline

On `core.fsync = index`, the write path must:

1. Write all data to the lockfile.
2. `fsync()` the lockfile fd.
3. `close()` + `rename()`.

For dual-write (two files):

1. Write + fsync delta lockfile.
2. Rename delta lockfile → delta.
3. Write + fsync v4 index lockfile (if dual-write).
4. Rename v4 lockfile → index.

Crash between steps 2 and 4: the v5 delta is updated but `.git/index`
is stale. On next v5 read, the delta is authoritative. On next v4
read, the stale index is used — this is the inherent dual-write
consistency gap (see Decision 10). The v4 index is a best-effort
compatibility artifact, not the source of truth when v5 is active.

For compaction (two files):

1. Write + fsync new base lockfile.
2. Write + fsync empty delta lockfile.
3. Rename base lockfile → base.
4. Rename delta lockfile → delta.

Crash between 3 and 4: new base (gen G+1) is on disk, old delta
(gen G) is on disk. Reader sees generation mismatch → delta treated
as absent → new base is used (complete and correct).

---

## Decision 8: Read Snapshot Protocol — No Retry, Treat-as-Absent

### Decision

**No retry. On generation mismatch, treat the delta as absent.** The
base (which is always a complete, self-consistent snapshot) is used
directly. Writers validate base freshness after acquiring the delta
lock, and return `INDEX_V5_STALE_BASE` if the base was replaced.

### Race Analysis

**Definitions**:
- Base generation before compaction: G
- Base generation after compaction: G+1
- Reader opens files by path (getting whatever inode the path points to)

**Scenario 1**: Reader opens old base (gen G), compaction replaces
both files, reader opens new delta (gen G+1).
→ Mismatch (G ≠ G+1) → delta ignored → reader uses old base (gen G).
→ **Correct**: the old base is a consistent snapshot (the state at the
last compaction). The reader sees a stale but self-consistent view.

A stale base-only snapshot is acceptable because:
1. It is equivalent to the state at the last compaction.
2. Read-only commands see a valid (if slightly old) snapshot — no harm.
3. Write commands acquire the delta lock and validate freshness before
   writing (see below). If the base changed, they return
   `INDEX_V5_STALE_BASE` and the caller re-reads.
4. This is analogous to `git status` running concurrently with
   `git add` — you see a snapshot, not a live view.

**Scenario 2**: Reader opens new base (gen G+1), reader opens old
delta (gen G).
→ Mismatch (G+1 ≠ G) → delta ignored → reader uses new base (G+1).
→ **Correct**: new base is complete (compaction merged old delta in).

**Scenario 3**: Reader opens new base (gen G+1), reader opens new
delta (gen G+1, empty).
→ Match → normal read.

**Scenario 4**: No compaction, normal read.
→ Match → normal read.

### Writer Freshness Check

Writers must validate freshness before writing. After acquiring the
delta lock, before computing the delta, re-stat the base file. If
the base inode or generation has changed since the read, the writer
returns `INDEX_V5_STALE_BASE`:

```c
/* In index_v5_write(), after acquiring delta lock: */
struct stat base_st;
if (stat(base_path, &base_st) == 0 &&
    (base_st.st_ino != istate->v5->base_inode ||
     base_st.st_dev != istate->v5->base_dev)) {
    rollback_lock_file(&delta_lock);
    return INDEX_V5_STALE_BASE;
}
```

The caller handles `INDEX_V5_STALE_BASE` by re-reading and retrying,
up to a maximum of `INDEX_V5_MAX_RETRIES` (3) attempts. If the retry
limit is exhausted, the write fails with a fatal error. This prevents
an infinite retry loop if compaction keeps racing with the writer
(theoretically possible if an external process is compacting in a
tight loop, but extremely unlikely in practice).

This race is extremely rare — compaction only happens when the delta is
large, and the window is the time between `read_index` and
`write_locked_index`.

---

## Decision 9: Per-Extension Semantics with Non-Empty Delta

### Decision

When a delta is written, extension updates are **tri-state** per
extension four-CC:
- entry present with `length > 0`: replace the base extension with payload
- entry present with `length == 0`: explicit tombstone (remove extension)
- entry absent: inherit extension from base

This avoids ambiguity between "inherit" and "clear" for extensions like
REUC/sdir.

| Extension | Delta semantics | Rationale |
|-----------|----------------|-----------|
| TREE (cache-tree) | **Serialize as-is**: delta carries the in-memory `istate->cache_tree`, which has already been partially invalidated by `cache_tree_invalidate_path()` during `add_index_entry()` / `remove_index_entry_at()`. Subtrees unaffected by the mutation remain valid; only the affected path to root is invalidated. | The in-memory cache-tree already tracks partial invalidation — `cache_tree_invalidate_path()` walks from the affected entry to the root, setting `entry_count = -1` on each traversed subtree. Serializing this via `cache_tree_write()` (same as v4) preserves valid subtrees. Full invalidation (empty TREE) would force `cache_tree_update()` to re-hash the entire tree on next `git commit` (~500ms for 3M entries), even when only one file changed. The partial tree is free — it's already in memory. |
| FSMN (fsmonitor) | **Replace**: delta carries a complete fsmonitor extension (new bitmap + token). | The fsmonitor bitmap tracks "dirty since last query" — any index mutation changes which entries are dirty. A full replacement is the only correct option. |
| REUC (resolve-undo) | **Replace or remove**: delta carries full resolve-undo data, or emits a zero-length REUC tombstone to clear inherited REUC from base when conflicts are gone. | Small and rare. |
| UNTR (untracked cache) | **Replace**: delta carries the full untracked cache. | Invalidated by directory changes. Full replacement is safe. |
| sdir (sparse-index) | **Inherit or remove**: inherit by omission; emit zero-length sdir tombstone when `ensure_full_index()` expands to full index and sparse marker must be cleared. | The sdir extension is a flag, not data. |

### Detection

Delta extensions use the same four-CC + uint32 length format as
v2/v3/v4 extensions. `length == 0` is reserved in v5 as an explicit
"remove this extension" tombstone. If the delta extensions section is
empty (zero bytes between the deletion bitmap end and the CRC32C), all
extensions are inherited from the base.

### Write Path Rules

```
Extensions section in the delta:
  - TREE: if istate->cache_tree is non-NULL and
    istate->cache_changed & CACHE_TREE_CHANGED, serialize it
    via cache_tree_write(). The in-memory tree already reflects
    partial invalidation from cache_tree_invalidate_path().
    If only replacements (stat-refresh) and cache_tree is
    unchanged, inherit from base (omit from delta).
  - FSMN: always write if fsmonitor was active during this
    command (the bitmap and token have been updated in memory).
  - REUC: write full REUC payload if `istate->resolve_undo` is non-NULL
    and differs from base. If base had REUC but current state has none,
    emit zero-length REUC tombstone.
  - UNTR: write if istate->untracked is non-NULL and
    istate->cache_changed & UNTRACKED_CHANGED.
  - sdir: omit to inherit; emit zero-length sdir tombstone when
    sparse marker must be cleared (e.g., `ensure_full_index()`).
```

---

## Decision 10: Lock Protocol and Dual-Write Ordering

### The Existing Caller Pattern

Every builtin that writes the index follows this pattern:

```c
repo_hold_locked_index(repo, &lock_file, LOCK_DIE_ON_ERROR);
/* ... modify in-memory index ... */
write_locked_index(repo->index, &lock_file, COMMIT_LOCK);
```

The caller **already holds `.git/index.lock`** before
`write_locked_index()` is called. This is true for `git add`,
`git rm`, `git mv`, `git checkout`, `git commit`, `git reset`,
`git stash`, and all other index-writing builtins (~15 commands,
~23 callsites). Changing this pattern would require modifying
every caller — an unnecessarily invasive change.

### Decision

**Canonical lock order: `index.lock` first, then `delta.lock`.**

This matches the existing caller pattern. The v5 delta lock is
acquired *inside* `write_locked_index()`, after the caller already
holds `index.lock`. No caller changes are needed.

**Lock acquisition order** (always, in this order):
1. `.git/index.lock` (held by caller via `hold_locked_index()`)
2. `.git/index-v5-delta.lock` (acquired inside `index_v5_write()`)
3. `.git/index-v5-base.lock` (acquired inside `index_v5_compact()`,
   only during compaction)

This order is deadlock-free because it is the **only** order used
by any code path. Lock 3 is only ever acquired while locks 1 and 2
are already held, and only during compaction (which runs inside
`index_v5_write()`, step 5). No code path acquires these locks in
any other order.

**`index_v5_write()` is the single owner of v5 lock management
and dual-write logic.** `write_locked_index()` dispatches to it;
no dual-write logic exists in the caller or in `write_locked_index()`
itself.

`v5_write_targets_main_index()` is true only when writing the canonical
repository index (`repo->index_file`, typically `.git/index`) and not an
alternate output path. Temporary/alternate index files continue to use the
v4 serializer to preserve existing multi-index workflows.

### Dispatch in `write_locked_index()`

```c
int write_locked_index(struct index_state *istate,
                       struct lock_file *lock, unsigned flags)
{
    /* ... existing SKIP_IF_UNCHANGED, fsmonitor bitmap ... */

    if (istate->v5 && istate->v5->using_v5 &&
        v5_write_targets_main_index(istate, lock, flags)) {
        int ret = index_v5_write(istate, lock, flags);
        if (ret == INDEX_V5_STALE_BASE)
            return ret; /* caller retries */
        if (ret < 0)
            return ret; /* hard failure; do NOT silently fork index truth */
        return ret;
    }

    /* existing v2/v3/v4 write path (alternate index files, etc.) */
    ...
}
```

### `index_v5_write()` Protocol

```c
int index_v5_write(struct index_state *istate,
                   struct lock_file *v4_lock,
                   unsigned flags)
{
    struct lock_file delta_lock = LOCK_INIT;

    /*
     * Step 1: Acquire delta lock.
     * Caller already holds index.lock → delta.lock is second.
     * Consistent ordering: no deadlock possible.
     */
    hold_lock_file_for_update(&delta_lock, delta_path,
                              LOCK_DIE_ON_ERROR);

    /* Step 2: Freshness check */
    if (v5_base_is_stale(istate)) {
        rollback_lock_file(&delta_lock);
        return INDEX_V5_STALE_BASE; /* retriable */
    }

    /* Step 3: Smudge racily-clean entries (must be after lock +
     * freshness check — see Decision 5) */
    v5_smudge_racily_clean_entries(istate);

    /* Step 4: Produce and write delta */
    ret = index_v5_write_delta(istate, &delta_lock);
    if (ret < 0) {
        rollback_lock_file(&delta_lock);
        return ret;  /* hard failure */
    }

    /* Step 5: Check compaction threshold */
    if (index_v5_should_compact(istate))
        index_v5_compact(istate, &delta_lock);

    if (flags & COMMIT_LOCK) {
        /*
         * Commit order: v5 delta first, then v4.
         *
         * The v5 delta is the source of truth. By committing it
         * first, v5 readers see the new state immediately. If we
         * crash between the two renames, the v4 index is stale
         * but the v5 delta is current — v5 readers are fine, and
         * v4 readers see a slightly stale (but self-consistent)
         * snapshot.
         */
        commit_lock_file(&delta_lock);

        if (istate->repo->settings.index_v5_dual_write) {
            istate->version = 4;
            do_write_locked_index(istate, v4_lock, flags,
                                  ~WRITE_SPLIT_INDEX_EXTENSION);
            commit_lock_file(v4_lock);
        } else {
            /* v5-only: release the caller's unused index.lock */
            rollback_lock_file(v4_lock);
        }
    } else {
        close_lock_file_gently(&delta_lock);
    }

    return 0;
}
```

### Error Taxonomy

| Return value | Meaning | Caller action |
|-------------|---------|---------------|
| `0` | Success | Done |
| `INDEX_V5_STALE_BASE` | Base replaced by compaction between read and write | Release locks, re-read index, re-apply mutations, retry (max `INDEX_V5_MAX_RETRIES` = 3) |
| `-1` | Hard v5 write failure (I/O/corruption/serialization) | Abort write; surface error (do not silently fall back to v4) |

`INDEX_V5_STALE_BASE` must NOT be handled by silent fallback to v4.
The in-memory state was built against a stale base; writing it as v4
would be equally wrong. Likewise, hard v5 write failures must not
silently fall back to v4, or v5/v4 state can diverge and future reads
will observe stale v5 data. The retry limit (`INDEX_V5_MAX_RETRIES = 3`)
prevents infinite loops if compaction keeps racing with the writer.
On exhaustion, the caller must `die()` with a diagnostic message.

### Rollback

On any failure after acquiring the delta lock:
```c
rollback_lock_file(&delta_lock);
/* Caller's v4_lock is rolled back by caller or write_locked_index */
```

### Atomicity Gap

Between committing the delta lock and committing the v4 lock, there is
a brief window where v5 is updated but v4 is stale. This is accepted
as a design limitation of dual-write mode. The v5 delta is the source
of truth; the v4 index is a best-effort compatibility copy.

### Compaction Lock Protocol

Compaction runs inside `index_v5_write()` (step 5), so both
`index.lock` and `delta.lock` are already held. Compaction writes a
new base file via `hold_lock_file_for_update("index-v5-base.lock")`,
renames it, then writes an empty delta to the already-held
`delta.lock`.

---

## Decision 11: `istate->version` Handling in Dual-Write Mode

### Decision

**Do not set `istate->version = 5`.** The `version` field in
`index_state` refers to the *v2/v3/v4 on-disk format version* and
must remain a valid v2/v3/v4 value for the dual-write path.

Track v5 state exclusively through `istate->v5->using_v5`.

**Read path**: After a successful v5 read:
```c
istate->v5->using_v5 = 1;
if (!istate->version)
    istate->version = 4;
```

**Write path dispatch** (in `write_locked_index()`):
```c
if (istate->v5 && istate->v5->using_v5)
    return index_v5_write(istate, lock, flags);
```

**Dual-write**: When `index_v5_write()` calls `do_write_index()` for
the v4 compatibility copy, `istate->version` is 4 (or 2/3), so the
v4 header is valid.

**`repo_verify_index()`**: When v5 is active, verify the delta file
instead of `.git/index`:
```c
if (istate->v5 && istate->v5->using_v5)
    return v5_verify_index(istate);
```

---

## Decision 12: Format Version Field

### Decision

The base and delta headers include a `format_version` field (uint16,
currently 1) and a `_reserved` field (uint16, must be 0).

```c
struct v5_base_header {
    ...
    uint32_t flags;            /* 56: bit 0 = case-folded hash */
    uint16_t format_version;   /* 60: currently 1 */
    uint16_t _reserved;        /* 62: must be 0 */
};

struct v5_delta_header {
    ...
    uint16_t format_version;   /* 28: currently 1 */
    uint16_t _reserved;        /* 30: must be 0 */
};
```

**Read path**: `format_version > 1` is treated as unsupported (eligible
for v4 fallback at dispatch), while non-zero `_reserved` in
`format_version == 1` is a structural error. This allows future versions
to increment the field while still treating malformed v1 files as
corruption.

---

## Decision 13: Delta Name Inheritance for Replacement Entries

### Decision

Replacement entries in the delta that did not change their name (the
common stat-refresh case) may set `name_offset = 0xFFFFFFFF` as a
sentinel meaning "inherit name from the corresponding base entry".
The reader resolves the name via
`base_name_table + base_entries[replacement_indices[r]].name_offset`.

### Rationale

The most common delta write is a stat-refresh after `git status`:
fsmonitor marks most entries as clean, and `refresh_index()` lstats
and updates stat fields for a few hundred to a few thousand entries.
These replacements change `sd_mtime`, `sd_ctime`, etc. but never
change the file name.

Without this optimization, every replacement entry duplicates its
name into the delta name table. For 10K stat-refresh replacements
with 80-byte average names, that's ~800KB of redundant name data in
every delta write. With the sentinel, the delta name table contains
only names for entries that actually changed their path (renames, or
additions), which is typically zero for stat-refresh writes.

### Reader Impact

The merge loop (Decision 4) already knows the base entry index for
each replacement (`replacement_indices[r]`). When materializing a
replacement with `name_offset == 0xFFFFFFFF`, the reader fetches
the name from `base_name_table + base_entries[replacement_indices[r]].name_offset`
instead of from the delta name table. This adds one branch per
replacement entry (well-predicted: the sentinel case is either
always or never taken within a given delta).

### Writer Impact

`v5_write_disk_entry()` checks whether the replacement name matches
the base entry name. If so, it writes `0xFFFFFFFF` as `name_offset`
and skips appending to the delta name table. The name comparison is
already done by `v5_entry_changed()` (as a defensive check), so no
additional work is needed.
