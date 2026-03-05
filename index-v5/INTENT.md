# Index Format v5: Design Intent

## Problem Statement

In large repositories (~3M index entries), the index parse cost dominates
wall-clock time for most git commands when fsmonitor is active. With
fsmonitor eliminating the lstat() overhead that would otherwise dwarf parse
time, `do_read_index()` becomes the bottleneck at 300–500ms per invocation.
Every git command pays this cost — status, diff, add, commit, grep — and
in a workflow with rapid command sequences, it compounds to seconds of
pure overhead.

The existing mitigations (threaded loading via IEOT, split-index, sparse-index)
are insufficient for this workload:

- **Threaded loading** (`index.threads`, IEOT/EOIE extensions) parallelizes
  parsing across cores, but each thread still does per-entry byte-swapping,
  memory allocation, and name reconstruction. v4 prefix compression creates
  serial dependencies within each IEOT block (each name depends on the
  previous entry). The theoretical floor with 8 threads is still ~37ms, and
  real-world numbers are far higher.

- **Split-index** reduces write amplification but does not help reads.
  `merge_base_index()` (`split-index.c:163`) copies the entire base cache
  array, applies replacement/deletion bitmaps, and calls `add_index_entry()`
  for new entries — O(n) work with heavy allocation, comparable to a full
  parse.

- **Sparse-index** reduces entry count by collapsing unexpanded subtrees
  into sparse directory entries. In practice, too many codepaths trigger
  `ensure_full_index()` (43 callsites across `*.c` and `builtin/*.c`),
  negating the benefit. The sparse index is also explicitly incompatible
  with split-index (`sparse-index.c:162`: "The sparse index is not (yet)
  integrated with a split index").

## Root Cause Analysis

`do_read_index()` (`read-cache.c:2183`) performs the following work per
entry via `create_from_disk()` (`read-cache.c:1766`):

1. **10× `get_be32()` calls** to byte-swap stat fields from the big-endian
   on-disk format (`ondisk_cache_entry`, `read-cache.c:1652`) to native
   endian. The on-disk format uses network byte order, requiring
   `copy_cache_entry_to_ondisk()` (`read-cache.c:2604`) to `htonl()` on
   write and `get_be32()` on read.

2. **1× `oidread()`** to copy the object hash (20 or 32 bytes).

3. **1× `mem_pool__ce_alloc()`** (`read-cache.c:95`) to allocate the
   in-memory `cache_entry` from a bump allocator. While cheap per-call,
   this still touches ~500MB of memory for 3M entries.

4. **1× name copy/reconstruction**. Index format v4 uses prefix compression:
   each entry stores a varint strip length and a suffix, requiring the
   previous entry's name to reconstruct. This creates a serial data
   dependency — `create_from_disk()` takes `previous_ce` and does
   `memcpy(ce->name, previous_ce->name, copy_len)`. The IEOT extension
   breaks entries into blocks to enable parallelism, but within each block
   (10,000 entries, per `THREAD_COST` at `read-cache.c:2063`), the
   decompression is inherently sequential.

5. **1× pointer write** into `istate->cache[]` via `set_index_entry()`
   (`read-cache.c:130`).

After all entries are loaded, the entire mmap is released
(`munmap()` at `read-cache.c:2296`). The parsed data lives entirely in
heap-allocated `cache_entry` structs referenced by `istate->cache[]`.

Additionally, `lazy_init_name_hash()` (`name-hash.c:591`) builds the
`istate->name_hash` and `istate->dir_hash` hashmaps on first use (3M
hashmap insertions), though this is deferred and not all commands trigger it.

## Design: Flat Native-Endian Format with Built-In Split Semantics

Index v5 consists of two files:

- A **base file** (large, rewritten infrequently) containing all entries in a
  flat, native-endian, fixed-stride format that can be mmap'd and used
  directly without per-entry parsing.

- A **delta file** (small, rewritten on every mutation) containing only the
  differences from the base: replaced entries, added entries, and a deletion
  bitmap.

This design eliminates per-entry parse cost on read (entries are used
directly from the mmap) and eliminates write amplification on mutation
(only the delta is rewritten, not the full index). Compaction — merging
the delta back into the base — is triggered inline when the delta
exceeds a configurable threshold.

### Phased Implementation

The v5 format is designed for eventual zero-copy access (entries used
directly from the mmap), but the implementation is phased:

**Phase 1 (initial implementation)**: Materialize `cache_entry` wrappers.
The read path mmaps the base and delta, builds a merged entry list, then
allocates `cache_entry` structs from mem_pools and copies fields from the
mmap. This preserves 100% source compatibility with all ~125 callsites that
access `ce->name`, `ce->ce_flags`, etc. directly. It is ~3–5× faster than
v4 parsing (no byte-swapping, no prefix decompression, embarrassingly
parallel materialization), but still O(n) in allocation and memory.

**Phase 2 (future)**: Zero-copy access. Introduce `ce_name(istate, ce)` and
other accessor macros, convert all callsites, then point `istate->cache[]`
directly into the mmap with no per-entry allocation. This requires touching
~200 callsites across the tree and is a large refactor. The on-disk format
is the same — only the read path and accessor layer change.

### Performance Characteristics

Measurements on Apple Silicon (M-series, 16KB pages), simulating 3M entries:

**Read path:**

| Configuration | Warm cache | Cold cache |
|--------------|-----------|-----------|
| Current v4 (8 threads) | ~100ms | 300–500ms |
| v5 Phase 1 (1 thread) | ~62ms | ~215ms |
| v5 Phase 1 (8 threads) | ~12ms | ~160ms |
| v5 Phase 2 zero-copy (future) | ~6ms | ~80ms |

Cold-cache Phase 1 is slower than the zero-copy target because the
~498MB base file must be read (page faulted) AND ~564MB of heap must
be written (materialization). The benefit over v4 comes from:
elimination of byte-swapping, elimination of prefix decompression
serial dependencies, and embarrassingly parallel materialization.

**Write path** (identical for Phase 1 and Phase 2):

| Operation | Current v4 | v5 delta size |
|-----------|-----------|--------------|
| `git add` of 1 file | 263MB rewrite | ~232 byte delta |
| `git status` stat refresh | 263MB rewrite | ~9KB delta |
| `git add -A` staging 1000 files | 263MB rewrite | ~170KB delta |

With `index.v5DualWrite = true` (default), the v4 `.git/index` is also
rewritten (~200ms), so total write time is comparable to v4. Set
`index.v5DualWrite = false` to get the full write-path benefit.

The v5 read path consists of:
1. `mmap(MAP_PRIVATE)` of the base file (~240MB entry array + name table)
2. `mmap(MAP_PRIVATE)` of the delta file (typically <1MB)
3. Building a merged entry list, then materializing `cache_entry` structs
   (Phase 1) or building a pointer array directly (Phase 2).

Step 3 is O(base_entries + delta_entries). There is no byte-swapping,
no prefix decompression, and no serial data dependency between entries.

## File Format

### Base File (`.git/index-v5-base`)

```
┌───────────────────────────────────────────┐
│ Header (64 bytes)                         │
│   magic: "DIRCv5B\0" (8 bytes)           │
│   header_size: uint32                     │
│   entry_count: uint32                     │
│   name_table_offset: uint64               │
│   hash_table_offset: uint64               │
│   hash_table_slots: uint32                │
│   hash_algo: uint32 (hash_algo->format_id)│
│   generation: uint64                      │
│   extensions_offset: uint64               │
│   flags: uint32 (bit 0=case-folded hash)  │
│   format_version: uint16 (currently 1)    │
│   _reserved: uint16 (must be 0)           │
├───────────────────────────────────────────┤
│ Entry Array (fixed stride, 88 bytes each) │
│   Entries are sorted by name+stage, same  │
│   as current index ordering.              │
│   All fields native endian.               │
│                                           │
│   Per entry (88 bytes):                   │
│     sd_ctime_sec:  uint32     (offset 0)  │
│     sd_ctime_nsec: uint32     (offset 4)  │
│     sd_mtime_sec:  uint32     (offset 8)  │
│     sd_mtime_nsec: uint32     (offset 12) │
│     sd_dev:        uint32     (offset 16) │
│     sd_ino:        uint32     (offset 20) │
│     sd_uid:        uint32     (offset 24) │
│     sd_gid:        uint32     (offset 28) │
│     sd_size:       uint32     (offset 32) │
│     ce_mode:       uint32     (offset 36) │
│     ce_flags:      uint32     (offset 40) │
│     name_offset:   uint32     (offset 44) │
│     name_len:      uint32     (offset 48) │
│     oid:           [32 bytes] (offset 52) │
│     _pad:          uint32     (offset 84) │
│                                           │
│   OID field is always 32 bytes            │
│   (GIT_MAX_RAWSZ, per hash.h:207).       │
│   SHA-1 uses the first 20 bytes; the     │
│   remaining 12 are zeroed.               │
│                                           │
│   hash_algo stores the hash format id     │
│   (`struct git_hash_algo.format_id`),     │
│   e.g. GIT_SHA1_FORMAT_ID ("sha1") or    │
│   GIT_SHA256_FORMAT_ID ("s256").         │
│                                           │
│   ce_flags stores only persistent flags:  │
│     CE_STAGEMASK, CE_VALID,              │
│     CE_INTENT_TO_ADD, CE_SKIP_WORKTREE.  │
│   In-memory-only flags (CE_UPDATE,       │
│     CE_REMOVE, CE_UPTODATE, CE_MATCHED,  │
│     etc. — bits 16–28 in                 │
│     read-cache-ll.h:48–65) are written   │
│     by the process into its MAP_PRIVATE  │
│     pages and lost on exit (by design).  │
├───────────────────────────────────────────┤
│ Name Table                                │
│   Packed, NUL-terminated name strings.    │
│   No prefix compression.                 │
│   Sorted in the same order as the entry  │
│   array (entry[i].name_offset points     │
│   into this section).                    │
│   Stored separately from entries so that │
│   the entry array is dense for           │
│   sequential stat-comparison scans       │
│   (ie_match_stat at read-cache.c:381     │
│   touches only stat_data + flags, not    │
│   names).                                │
├───────────────────────────────────────────┤
│ Hash Table (pre-built name lookup)        │
│   Open-addressing table of uint32 entry  │
│   indices. Size is                        │
│   next_power_of_2(entry_count * 4 / 3).  │
│   Empty sentinel: 0xFFFFFFFF.            │
│   Replaces the lazily-built name_hash    │
│   (name-hash.c:591) for the base.        │
│                                           │
│   On case-insensitive filesystems         │
│   (core.ignoreCase), the hash function   │
│   must fold case. Whether to use a       │
│   case-folded hash is indicated by a     │
│   flag in the header. The table can only │
│   be used when the process's             │
│   core.ignoreCase matches the flag.      │
│   On mismatch, fall back to              │
│   lazy_init_name_hash().                 │
│                                           │
│   dir_hash (name-hash.c:23, used by      │
│   index_dir_find) is NOT pre-built: it   │
│   requires linked dir_entry structs with │
│   parent pointers and must remain lazily │
│   constructed.                           │
├───────────────────────────────────────────┤
│ Extensions                                │
│   cache-tree, fsmonitor bitmap, resolve- │
│   undo, untracked cache. Same extension  │
│   format and semantics as v2/v3/v4.      │
├───────────────────────────────────────────┤
│ Trailing CRC32C (4 bytes)                 │
│   CRC32C of all preceding bytes.         │
│   Hardware-accelerated on ARM (crc32c    │
│   instruction) and x86 (SSE4.2).        │
│   See DECISIONS.md §7.                   │
└───────────────────────────────────────────┘
```

### Delta File (`.git/index-v5-delta`)

```
┌───────────────────────────────────────────┐
│ Header (32 bytes)                         │
│   magic: "DIRCv5D\0" (8 bytes)           │
│   base_generation: uint64 (must match     │
│     base header's generation field)       │
│   num_replacements: uint32                │
│   num_additions: uint32                   │
│   delete_bitmap_size: uint32              │
│     (0, or ceil(base.entry_count / 8))    │
│   format_version: uint16 (currently 1)    │
│   _reserved: uint16 (must be 0)           │
├───────────────────────────────────────────┤
│ Replacement Index Array                   │
│   num_replacements × uint32 base indices. │
│   Sorted by base_index.                  │
│   Position-correlated with the           │
│   replacement entry array below:         │
│   replacement_indices[r] corresponds to  │
│   replacement_entries[r].                │
│   Stored separately from entries so the  │
│   merge scan touches only 4 bytes per    │
│   replacement (cache-friendly).          │
├───────────────────────────────────────────┤
│ Replacement Entry Array                   │
│   num_replacements × 88-byte entries     │
│   (same layout as base entries).         │
│   replacement_entries[r] supersedes      │
│   base[replacement_indices[r]].          │
│   (Replacement name_offsets point into   │
│   the delta's own name table below.)     │
├───────────────────────────────────────────┤
│ Addition Entries                          │
│   88-byte entries, same layout as base.  │
│   Sorted by name+stage.                  │
│   These are entries not present in the   │
│   base (new files).                      │
│   (Addition name_offsets point into the  │
│   delta's own name table below.)         │
├───────────────────────────────────────────┤
│ Delta Name Table                          │
│   Names for replacement and addition     │
│   entries. Same format as base name      │
│   table.                                 │
│                                           │
│   Optimization: replacement entries that │
│   did not change their name (e.g., stat- │
│   refresh only) may set name_offset =    │
│   0xFFFFFFFF as a sentinel meaning       │
│   "inherit name from corresponding base  │
│   entry". The reader resolves the name   │
│   from base_name_table +                 │
│   base_entries[replacement_indices[r]]   │
│   .name_offset. This avoids duplicating  │
│   names for the common stat-refresh      │
│   case (e.g., 10K refreshed entries ×    │
│   80-byte avg name = ~800KB saved).      │
├───────────────────────────────────────────┤
│ Deletion Bitmap                           │
│   Flat bitmap over base entry indices.   │
│   Bit i set ⟹ base entry[i] is deleted. │
│   Encoding:                               │
│     delete_bitmap_size == 0              │
│       ⟹ no deletions (section omitted)   │
│     delete_bitmap_size ==                │
│       ceil(base.entry_count / 8)         │
│       ⟹ bitmap present                   │
│   (Flat bitmap is ~375KB for 3M entries  │
│   when present and allows O(1) probing   │
│   without decompression.)                │
├───────────────────────────────────────────┤
│ Extension Updates                         │
│   Delta-specific extension records. For  │
│   each extension four-CC:                │
│     - length > 0: replace base extension │
│       with payload bytes                 │
│     - length == 0: explicit tombstone    │
│       (remove extension from merged view)│
│   Extensions absent from delta are       │
│   inherited from base; empty section     │
│   means all inherited.                   │
│   See DECISIONS.md §9 for per-extension  │
│   semantics.                             │
├───────────────────────────────────────────┤
│ Trailing CRC32C (4 bytes)                 │
│   CRC32C of all preceding bytes.         │
└───────────────────────────────────────────┘
```

An **absent or empty delta file** means the base is the complete index.
A **stale delta** (base_generation mismatch) is treated as absent; the
base is used directly.
A **corrupt delta** (CRC32C mismatch or structural parse failure) is a
hard error (it is not silently ignored).

### On-Disk Sizes

For 3M entries with 80-byte average path names:

| Component | Size |
|-----------|------|
| Base entry array (3M × 88 bytes) | 252 MB |
| Base name table (3M × ~81 bytes) | 231 MB |
| Base hash table (4M × 4 bytes) | 15 MB |
| **Base total** | **~498 MB** |
| Delta (typical, 1000 changes) | ~170 KB |
| v4 index for comparison | ~263 MB |

The base is ~1.9× larger than v4 on disk. This is the cost of:
- No prefix compression (names stored in full)
- Fixed-stride entries (4 bytes of padding per entry)
- Pre-built hash table
- 32-byte OID field (SHA-256 ready) vs 20-byte SHA-1

**Disk space with dual-write** (default): When `index.v5DualWrite = true`,
both the v5 base (~498MB) and the v4 `.git/index` (~263MB) exist on disk
simultaneously — **~761MB total**. For repositories where `.git` is 1–2GB
(typical for large monorepos with shallow clones or partial clones), this
is significant. Users should set `index.v5DualWrite = false` once older
git versions and third-party tools are no longer a concern. With v5-only
mode, the on-disk footprint is ~498MB (base) + delta (typically <1MB).

This larger size is acceptable because **the base is written infrequently**
(only on compaction). Normal mutations write only the delta. Amortized I/O
per command is dramatically lower than v4, where every mutation rewrites
the entire 263MB index.

### Page Sharing via MAP_PRIVATE

Both base and delta are opened with `mmap(PROT_READ|PROT_WRITE, MAP_PRIVATE)`.

- **Reads share physical pages**. Multiple concurrent git processes
  (status, diff, grep) reading the same base file share the same physical
  memory through the kernel's page cache. No per-process copy. In Phase 1
  (materialized wrappers), the mmap is read during materialization; the
  shared pages reduce physical memory when multiple processes are
  materializing concurrently. In Phase 2 (zero-copy), the mmap pages ARE
  the entries — sharing eliminates per-process memory entirely.

- **Writes trigger copy-on-write at page granularity** *(Phase 2 only)*.
  When a command writes an in-memory-only flag (e.g., CE_MATCHED,
  CE_UPTODATE) into an entry's ce_flags, the kernel copies only that page
  into private anonymous memory. On Apple Silicon (16KB pages), each page
  holds ~195 entries (16384 / 84 usable bytes). A command touching 10K
  entries dirties ~50 pages = ~800KB of COW memory. In Phase 1, entries
  are heap-allocated and COW is not relevant.

- **COW pages are discarded on exit** *(Phase 2 only)*. In-memory-only
  flags written into the mmap region are never persisted (they are lost
  when the process exits and its private pages are freed). This matches the
  existing semantics: in-memory flags like CE_UPTODATE, CE_MATCHED,
  CE_UPDATE, etc. (`read-cache-ll.h:48–65`) are explicitly not saved to
  disk.

- **Renaming the base during compaction is safe**. `mmap()` is inode-based,
  not path-based. When compaction renames a new base over the old
  one, existing processes retain their mapping of the old inode. The old
  inode's storage is freed when all mappings are closed. This is the same
  guarantee documented in `lockfile.h:27`: "lockfiles only block other
  writers. Readers do not block, but they are guaranteed to see either the
  old contents of the file or the new contents."

### Entry Array / Name Table Separation

The entry array and name table are stored in separate regions of the base
file so that the entry array is **dense** — every cache line touched during
a sequential scan contains stat comparison data, not interleaved path
strings.

The `ie_match_stat()` hot path (`read-cache.c:381`) checks `ce_flags`
(for CE_VALID, CE_SKIP_WORKTREE, CE_FSMONITOR_VALID) and then calls
`ce_match_stat_basic()` which compares `ce_stat_data` against a `struct
stat`. Both of these are in the fixed-stride entry. The name is only needed
later for `lstat()` (in `preload_thread()`, `preload-index.c:47`) and for
display. By deferring name access, the entry array scan benefits from
sequential prefetch and avoids polluting the cache with name data for
entries that short-circuit on CE_FSMONITOR_VALID.

## Read Path

### Loading the Merged View

```
1. fd_base = open(".git/index-v5-base", O_RDONLY)
2. base = mmap(NULL, base_size, PROT_READ|PROT_WRITE, MAP_PRIVATE, fd_base, 0)
   close(fd_base)

3. fd_delta = open(".git/index-v5-delta", O_RDONLY)
   // May not exist or may be stale; if so, delta is logically empty.
   delta = mmap(NULL, delta_size, PROT_READ, MAP_PRIVATE, fd_delta, 0)
   close(fd_delta)

4. Validate base header (magic, hash_algo, CRC32C, bounds).
   If delta exists, validate delta header/body (magic, base_generation,
   CRC32C, section bounds).
   - If base_generation mismatches, treat delta as absent (stale snapshot).
   - If CRC32C or structural validation fails, raise a hard error.

5. Allocate istate->cache[] pointer array:
     size = base.entry_count + delta.num_additions

6. Build merged pointer array:
     Walk i = 0..base.entry_count-1:
       - if delete_bitmap exists and delete_bitmap[i]: skip
       - if replacement exists for i: emit pointer to delta replacement entry
       - else: emit pointer to base entry[i]
     Merge in addition entries at their sorted positions
       (sorted merge of base sequence and delta additions sequence)

7. istate->cache_nr = resulting count
   istate->initialized = 1
```

Step 6 is the only O(n) work and involves no byte-swapping, no memory
allocation per entry, and no string operations on the base entries. The
additions merge requires string comparisons, but only for the delta
additions (typically a small number), not for base entries.

### Random Access (Binary Search)

`index_name_stage_pos()` (`read-cache.c:508`) binary-searches
`istate->cache[]` comparing names. After step 6 above, `istate->cache[i]`
is a pointer into either the base mmap or the delta mmap. Name comparison
follows the pointer's `name_offset` to the appropriate name table (base or
delta, determined by whether the pointer falls within the base or delta mmap
range).

### Hash-Based Lookup

`index_file_exists()` (`name-hash.c:735`) triggers `lazy_init_name_hash()`
on first call. For v5:

- If the base file contains a pre-built hash table and `core.ignoreCase`
  matches the table's case-folding flag, the base hash table is used
  directly from the mmap (zero cost). Delta entries are checked first via
  a small supplementary hash table or linear scan of the delta (the delta
  is typically small enough that linear scan is competitive).

- If the pre-built table is unusable (case mismatch, or the delta is large
  enough that linear scan is unacceptable), fall back to building the
  hashmap the traditional way from `istate->cache[]`. This is no worse than
  the current v4 path.

`dir_hash` (`name-hash.c:23`) is always built lazily. It constructs linked
`dir_entry` structs with parent pointers that cannot be represented in a flat
file.

## Write Path

### Mutating Commands

Commands that modify the index (add, checkout, commit, rm, mv, etc.):

```
1. Acquire lock on delta: create ".git/index-v5-delta.lock"
   (Same O_CREAT|O_EXCL semantics as current index.lock)

2. Load merged view (read path above). The base is NOT locked;
   it is immutable between compactions.

3. Apply mutations in memory via the existing cache_entry API.
   Modifications to existing entries write into COW'd mmap pages.
   New entries are heap-allocated and inserted into istate->cache[].
   Deleted entries are removed from istate->cache[].

4. Compute delta: diff the current istate->cache[] against the base.
   For each entry in istate->cache[]:
     - If it points into the base mmap and is unmodified: skip (still in base)
     - If it points into the base mmap but the page is COW'd (flags or stat
       changed): emit as a replacement in the new delta
     - If it's heap-allocated: emit as an addition in the new delta
   For each base entry not in istate->cache[]: set bit in deletion bitmap.
   If no deletion bits are set, write `delete_bitmap_size = 0` and omit
   the deletion bitmap section.

5. Write the new delta to ".git/index-v5-delta.lock".

6. If delta entry count exceeds a compaction threshold
   (e.g., 20% of base entry count):
     Also write a new base file (".git/index-v5-base.lock"),
     atomic rename to ".git/index-v5-base",
     and write an empty delta.
   Otherwise:
     Atomic rename ".git/index-v5-delta.lock" → ".git/index-v5-delta"

7. Release lock.
```

### Read-Then-Write Commands

Several commands that are logically read-only still write back refreshed
stat info. `git diff` and `git status` call `refresh_index()`
(`read-cache.c:1510`), which calls `refresh_cache_ent()` to `lstat()` and
update `stat_data` for entries that have changed. The updated entries are
written back via `repo_update_index_if_able()` (`read-cache.c:2741`).

Currently this rewrites the entire v4 index. With v5, the updated
entries (typically a small number, since fsmonitor marks most entries as
CE_FSMONITOR_VALID and they are skipped) become replacements in the delta.
The write is proportional to the number of refreshed entries, not the total
index size.

## Compaction

Compaction merges the delta into the base, producing a new base file and an
empty delta.

### Triggering

Compaction is triggered when:

1. **Inline threshold exceeded**: a mutating command computes a delta
   exceeding a configurable percentage of the base entry count (e.g., 20%).
   The command performs compaction synchronously before releasing the lock.

2. **Explicit**: `git update-index --compact-v5` or equivalent.

### Procedure

```
1. Acquire delta lock (already held from write path).
2. mmap current base and delta.
3. Build merged entry list (same as read path step 6).
4. Acquire base lockfile: ".git/index-v5-base.lock"
   (via hold_lock_file_for_update(), same O_CREAT|O_EXCL protocol
   used for all lockfiles — ensures atexit cleanup on crash).
5. Write new base to ".git/index-v5-base.lock":
     - Header with incremented generation
     - Entry array: all merged entries in sorted order, 88 bytes each
     - Name table: all names, packed
     - Hash table: pre-built from all entries
     - Extensions: cache-tree, fsmonitor bitmap, etc.
     - Trailing CRC32C
6. Write empty delta to ".git/index-v5-delta.lock" (already held).
7. Atomic rename ".git/index-v5-base.lock" → ".git/index-v5-base"
8. Atomic rename ".git/index-v5-delta.lock" → ".git/index-v5-delta"
9. Release lock.
```

Existing readers that have the old base mmap'd are unaffected — their
mapping points to the old inode, which remains valid until they munmap.

## Page Warming

After compaction writes a new base file, the compaction path calls
`posix_madvise(MADV_WILLNEED)` to asynchronously pre-fault pages into
the page cache. This is a single non-blocking syscall — no background
daemon is needed. The kernel handles readahead asynchronously, ensuring
the next git command benefits from warm-cache read times.

In practice, pages are usually already warm after compaction (the kernel
buffer cache retains pages from the write). The `madvise` call is a
safety net, not a critical path optimization.

## Locking Model

The base file is **immutable between compactions**. No lock is required to
read it. Multiple processes can mmap it concurrently.

The delta file is protected by `.git/index-v5-delta.lock`, using the
existing lockfile protocol (`lockfile.h`): `O_CREAT|O_EXCL` to create,
write the new delta to the lockfile, atomic `rename()` to commit.

The generation counter in both headers ensures consistency: if a reader
opens the base and delta and finds a generation mismatch (the base was
compacted between the two opens), the delta is treated as absent and the
base is used directly. The base is always a complete, self-consistent
snapshot (compaction merges the delta into it), so this produces a valid
(if slightly stale) view. This treat-as-absent rule applies only to
generation mismatch; CRC32C or structural parse failures are corruption
errors and are not silently ignored. Writers validate base freshness after
acquiring the delta lock; see [DECISIONS.md §8](DECISIONS.md#decision-8-read-snapshot-protocol--no-retry-treat-as-absent).

Compaction acquires the delta lock (preventing concurrent mutations),
replaces both files atomically, and releases the lock. This is the only
operation that modifies the base file.

## Interaction with Existing Features

### Sparse Index

The base file stores whatever entries existed at compaction time. If the
index was sparse (containing sparse directory entries with `S_ISSPARSEDIR`
mode), the base file contains those sparse entries. If
`ensure_full_index()` is triggered during a command, the expansion happens
in memory (heap-allocating new entries from tree objects, as it does today
in `expand_index()` at `sparse-index.c:321`). The expanded entries are
written to the delta if the index is written back.

The two mechanisms are orthogonal: v5's flat format accelerates loading
regardless of whether the entries are sparse or full. If sparse-index
support improves in the future (more commands opting into
`command_requires_full_index = 0`), the benefits compound — fewer entries
to load AND zero per-entry parse cost.

### fsmonitor

The fsmonitor extension stores a bitmap of "dirty" entries and a last-update
token. In v5, this extension is stored in the base file's extensions section.
Delta writes can include an updated fsmonitor bitmap reflecting changes since
the base was written.

The fsmonitor daemon (`builtin/fsmonitor--daemon.c`) is not affected by the
v5 format — it watches filesystem events, not the index.

### cache-tree

The cache-tree extension is stored in the base file's extensions section.
When the delta is non-empty, the cache-tree may be partially invalidated
(entries have been added, removed, or replaced). The delta's extension
section can carry cache-tree invalidation markers, or the cache-tree can
be rebuilt lazily as it is today (`cache_tree_update()` in
`cache-tree.c`).

## Compatibility and Migration

### Coexistence with v4

The v5 files (`.git/index-v5-base`, `.git/index-v5-delta`) exist alongside
the traditional `.git/index` file. A v5-aware git can:

- **Prefer v5 for the canonical index only**: when reading
  `repo->index_file` (normally `.git/index`), if the v5 base exists and
  validates, load from v5 (using the delta when valid/current, ignoring it
  only on generation mismatch). CRC32C/structural corruption in v5 files is
  a hard error. If v5 files are absent (or use an unsupported format
  version), fall back to `.git/index`.

- **Keep alternate index paths on v4**: reads/writes using non-canonical
  index paths (e.g., temporary lockfile snapshots, `GIT_INDEX_FILE` pointing
  to a different path, `alternate_index_output`) use the traditional v4
  serialization path. This preserves multi-index workflows.

- **Write both**: after a mutation to the canonical index, write the v5
  delta AND the traditional v4 `.git/index`. This allows older git versions
  and tools that read the index directly to continue working.

- **Write v5 only** (opt-in): when compatibility with older git is not
  needed, skip writing `.git/index` entirely.

Controlled by `index.useV5 = true`. `istate->version` remains a v2/v3/v4
format selector and is never set to 5.

### Migration

`git update-index --convert-to-v5` reads the current v4 index and writes
the v5 base + empty delta. This is a one-time operation. Subsequent
mutations use the v5 write path.

The reverse (`git update-index --convert-from-v5`) reads the v5 merged
view and writes a traditional v4 index.

## Refactoring Surface

The primary refactoring required is an abstraction layer between callers
and the `istate->cache[]` array, so that entries can be pointers into an
mmap'd region rather than heap-allocated `cache_entry` structs.

### Scale of the change

| Pattern | Count | Notes |
|---------|-------|-------|
| `ce = istate->cache[i]` or `ce = repo->index->cache[i]` | 139 callsites | Across `*.c` and `builtin/*.c`. These continue to work as-is — after the merged pointer array is built, `istate->cache[i]` returns a valid pointer. |
| Functions taking `struct cache_entry *` | 44 declarations | In `*.h` files. These need no change if the pointer points into the mmap (same field layout). |
| Commands calling `repo_read_index()` | 30 builtins | The `repo_read_index()` implementation changes internally; callers are unaffected. |
| Commands writing the index | 15 builtins | These need the delta write path. |
| Commands doing read-then-write-back | 5 builtins | diff, commit, describe, merge, rebase — via `repo_update_index_if_able()`. These write small deltas. |

### Accessor strategy

The v5 entry layout stores the same fields as `struct cache_entry` (minus
`hashmap_entry ent`, `mem_pool_allocated`, and `index`). The pointer
returned by `istate->cache[i]` can point into the mmap if the caller
only reads/writes fields that exist in both layouts.

Two approaches:

1. **Make the on-disk v5 entry layout match `cache_entry` closely enough**
   that a cast or thin wrapper works. The mmap'd entry region would need
   dummy space for the `hashmap_entry` and `mem_pool_allocated` fields.
   This wastes ~12 bytes per entry but allows existing `ce->field` access
   patterns to work without any source changes.

2. **Introduce accessor macros/functions** (`ce_mode(ce)`, `ce_oid(ce)`,
   `ce_name(istate, ce)`) that abstract over the layout. More invasive
   to introduce (touching all 139 callsites) but cleaner long-term and
   doesn't waste mmap space.

The choice between these approaches is an implementation decision. Option 1
is faster to land; option 2 is more maintainable.

### Heap-allocated entries for mutations

When `add_index_entry()` (`read-cache.c:1286`) inserts a new entry, it must
be heap-allocated (there is no space in the mmap'd base for new entries).
The `istate->cache[]` pointer array can contain a mix of pointers into the
base mmap, pointers into the delta mmap, and pointers to heap-allocated
entries. The delta write path (step 4 in the write path above) distinguishes
these by checking whether each pointer falls within the base mmap address
range.

## Key Source References

All paths relative to the repository root.

| File | Lines | Relevance |
|------|-------|-----------|
| `read-cache-ll.h` | 22–34 | `struct cache_entry` definition |
| `read-cache-ll.h` | 48–65 | In-memory-only CE flags (CE_UPDATE through CE_STRIP_NAME) |
| `read-cache-ll.h` | 70–71 | Persistent CE flags (CE_INTENT_TO_ADD, CE_SKIP_WORKTREE) |
| `read-cache-ll.h` | 166–193 | `struct index_state` definition |
| `read-cache.c` | 1652–1678 | `struct ondisk_cache_entry` (current on-disk layout) |
| `read-cache.c` | 1766–1862 | `create_from_disk()` — per-entry parse with byte-swap and prefix decompression |
| `read-cache.c` | 2015–2036 | `load_cache_entry_block()` — sequential entry loading loop |
| `read-cache.c` | 2063 | `THREAD_COST` = 10000 entries per IEOT block |
| `read-cache.c` | 2183–2320 | `do_read_index()` — full index load path including mmap, threading, and munmap |
| `read-cache.c` | 2604–2630 | `copy_cache_entry_to_ondisk()` — write path with `htonl()` per field |
| `read-cache.c` | 2799–2900 | `do_write_index()` — full index write path |
| `read-cache.c` | 3310–3395 | `write_locked_index()` — split-index aware write dispatch |
| `read-cache.c` | 3282–3308 | `too_many_not_shared_entries()` — split-index compaction threshold |
| `read-cache.c` | 508–549 | `index_name_stage_pos()` — binary search on sorted entries |
| `read-cache.c` | 381–441 | `ie_match_stat()` — stat comparison hot path |
| `read-cache.c` | 1286–1310 | `add_index_entry()` — entry insertion with array shift |
| `read-cache.c` | 1510–1595 | `refresh_index()` — lstat refresh loop |
| `read-cache.c` | 2741–2751 | `repo_update_index_if_able()` — conditional write-back |
| `statinfo.h` | 11–24 | `struct cache_time`, `struct stat_data` definitions |
| `hash.h` | 192, 201, 207 | SHA-1/SHA-256/MAX raw sizes |
| `preload-index.c` | 47–103 | `preload_thread()` — threaded lstat with fsmonitor short-circuit |
| `name-hash.c` | 591–617 | `lazy_init_name_hash()` — deferred hashmap construction |
| `name-hash.c` | 23–29 | `struct dir_entry` — linked directory entry (not flattenable) |
| `name-hash.c` | 735–749 | `index_file_exists()` — hash-based lookup entry point |
| `split-index.h` | 10–22 | `struct split_index` definition |
| `split-index.c` | 163–198 | `merge_base_index()` — current split-index merge (O(n) copy + apply) |
| `sparse-index.c` | 162 | "The sparse index is not (yet) integrated with a split index" |
| `sparse-index.c` | 199–254 | `convert_to_sparse()` — sparse collapse |
| `sparse-index.c` | 321–443 | `expand_index()` — sparse expansion (43 callsites trigger this) |
| `sparse-index.c` | 460–465 | `ensure_full_index()` |
| `simple-ipc.h` | 1–243 | Simple IPC client/server framework |
| `lockfile.h` | 7–30 | Lockfile protocol, reader/writer guarantees |
| `commit-graph.h` | 84–114 | `struct commit_graph` — precedent for flat mmap'd data structure with chunk pointers |
| `Documentation/config/index.adoc` | | Existing index configuration options |
| `Documentation/technical/api-simple-ipc.adoc` | | Simple IPC protocol documentation |
