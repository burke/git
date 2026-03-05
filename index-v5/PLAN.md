# Index Format v5: Implementation Plan

This document is the implementation plan for the design described in
[INTENT.md](INTENT.md). It specifies every change needed, the order in which
changes should land, the prerequisite refactoring, and the test strategy.

Sections marked **[PREP]** are prerequisites that carry no user-visible
behaviour change and can be reviewed and merged independently of the v5
format itself. These form the first ~60% of the patch series.

---

## Table of Contents

1. [Orientation: What Exists Today](#1-orientation-what-exists-today)
2. [Phase 0: Preparatory Refactoring (PREP)](#2-phase-0-preparatory-refactoring)
3. [Phase 1: On-Disk Format and Read Path](#3-phase-1-on-disk-format-and-read-path)
4. [Phase 2: Write Path — Delta Production](#4-phase-2-write-path--delta-production)
5. [Phase 3: Compaction](#5-phase-3-compaction)
6. [Phase 4: Pre-Built Hash Table](#6-phase-4-pre-built-hash-table)
7. [Phase 5: Migration and Compatibility](#7-phase-5-migration-and-compatibility)
8. [Phase 6: Testing](#8-phase-6-testing)
9. [Phase 7: Documentation](#9-phase-7-documentation)
10. [Patch Series Ordering](#10-patch-series-ordering)
11. [Risk Register](#11-risk-register)
12. [Success Criteria](#12-success-criteria)
12. [Risk Register](#12-risk-register)

---

## 1. Orientation: What Exists Today

This section catalogues every relevant data structure, function, and
interaction point. All paths are relative to the repository root.

### 1.1 Core Data Structures

#### `struct cache_entry` (`read-cache-ll.h:22–34`)

The fundamental per-file record. On 64-bit:

```
offset  0: struct hashmap_entry ent     [16 bytes: next(8) + hash(4) + pad(4)]
offset 16: struct stat_data ce_stat_data [36 bytes]
offset 52: unsigned int ce_mode          [4]
offset 56: unsigned int ce_flags         [4]
offset 60: unsigned int mem_pool_allocated [4]
offset 64: unsigned int ce_namelen       [4]
offset 68: unsigned int index            [4]  (split-index linkage)
offset 72: struct object_id oid          [36 bytes: hash[32] + algo(4)]
offset 108: char name[FLEX_ARRAY]
```

`sizeof` up to `name` ≈ 108 bytes on LP64 with typical alignment.
The flex array `name` is NUL-terminated. Entries are allocated from
`istate->ce_mem_pool` (a bump allocator).

**Fields that are purely in-memory** (never persisted to any index format):
- `hashmap_entry ent` — name hash bucket chain, populated by `lazy_init_name_hash()`
- `mem_pool_allocated` — 1 if the entry came from a mem_pool (vs malloc)
- `index` — position in split-index base, used only during split-index write
- Bits 16–28 of `ce_flags` (`CE_UPDATE`, `CE_REMOVE`, `CE_UPTODATE`,
  `CE_ADDED`, `CE_HASHED`, `CE_FSMONITOR_VALID`, `CE_WT_REMOVE`,
  `CE_CONFLICTED`, `CE_UNPACKED`, `CE_NEW_SKIP_WORKTREE`, `CE_MATCHED`,
  `CE_UPDATE_IN_BASE`, `CE_STRIP_NAME`)

**Fields that are persisted** (on-disk flags):
- `ce_stat_data` (all fields)
- `ce_mode`
- `ce_flags` bits: `CE_STAGEMASK`, `CE_VALID`, `CE_INTENT_TO_ADD`,
  `CE_SKIP_WORKTREE`
- `oid`
- `name` (the path)

#### `struct index_state` (`read-cache-ll.h:166–193`)

```c
struct index_state {
    struct cache_entry **cache;    // pointer array, sorted by name+stage
    unsigned int version;
    unsigned int cache_nr, cache_alloc, cache_changed;
    struct string_list *resolve_undo;
    struct cache_tree *cache_tree;
    struct split_index *split_index;
    struct cache_time timestamp;   // mtime of the index file at read time
    unsigned name_hash_initialized : 1,
             initialized : 1,
             drop_cache_tree : 1,
             updated_workdir : 1,
             updated_skipworktree : 1,
             fsmonitor_has_run_once : 1;
    enum sparse_index_mode sparse_index;
    struct hashmap name_hash;
    struct hashmap dir_hash;
    struct object_id oid;          // trailing checksum of the on-disk index
    struct untracked_cache *untracked;
    char *fsmonitor_last_update;
    struct ewah_bitmap *fsmonitor_dirty;
    struct mem_pool *ce_mem_pool;
    struct progress *progress;
    struct repository *repo;
    struct pattern_list *sparse_checkout_patterns;
};
```

The v5 implementation will add new fields to this struct (see §2.5).

#### `struct ondisk_cache_entry` (`read-cache.c:1654–1673`)

The on-disk format for v2/v3/v4. All fields big-endian. Variable-length
(name is either padded to 8-byte boundary in v2/v3, or prefix-compressed
in v4). This struct exists only in `read-cache.c` and is not exposed in
any header.

### 1.2 Read Path

Entry point: `repo_read_index()` (`repository.c:429`)
→ `read_index_from()` (`read-cache.c:2317`)
→ `do_read_index()` (`read-cache.c:2183`)

`do_read_index()` performs:
1. `open()` + `fstat()` + `mmap(PROT_READ, MAP_PRIVATE)` of `.git/index`
2. Verify header (magic, version, checksum via `verify_hdr()`)
3. Allocate `istate->cache[]` pointer array
4. Determine thread count from `index.threads` config
5. If threading, find EOIE extension to locate extension boundary
6. Read IEOT extension for per-block offsets
7. If IEOT found, `load_cache_entries_threaded()` — one thread per IEOT
   block; each thread has its own `mem_pool`, calls `create_from_disk()`
   per entry (byte-swap 10 fields, copy OID, reconstruct prefix-compressed
   name)
8. Otherwise, `load_all_cache_entries()` — single-threaded
9. Read extensions (TREE, REUC, UNTR, FSMN, link, sdir)
10. `munmap()` the mmap'd data — all data now lives in heap

After `do_read_index()` returns, `read_index_from()` handles split-index:
reads the shared index via another `do_read_index()`, then
`merge_base_index()` (O(n) copy + apply bitmaps).

`post_read_index_from()` runs `tweak_untracked_cache()`,
`tweak_split_index()`, `tweak_fsmonitor()`.

### 1.3 Write Path

Entry point: `write_locked_index()` (`read-cache.c:3310`)

Dispatch logic:
- If split-index is active and only extension changes: `write_split_index()`
- If split-index and `too_many_not_shared_entries()`: `write_shared_index()`
  + `write_split_index()`
- Otherwise: `do_write_locked_index()` → `do_write_index()`

`do_write_index()` (`read-cache.c:2799`):
1. Create `hashfile` on the lock's tempfile
2. Write `cache_header` (big-endian signature, version, entry count)
3. For each entry: `ce_write_entry()` → `copy_cache_entry_to_ondisk()`
   (10× `htonl()`, hashcpy, flag packing, name + prefix compression for v4)
4. Write extensions (IEOT, link, TREE, REUC, UNTR, FSMN, sdir, EOIE)
5. Finalize hash, close tempfile
6. If `COMMIT_LOCK`: `rename()` lockfile to `.git/index`

### 1.4 Name Hash

`lazy_init_name_hash()` (`name-hash.c:591`): triggered by
`index_file_exists()` or `index_dir_find()`. For each entry: compute
`memihash()` of name, insert into `istate->name_hash` hashmap, plus
build `istate->dir_hash` (linked `struct dir_entry` with parent
pointers). Threaded if `ignore_case` and entry count warrants it.

### 1.5 Entry Access Patterns

Every caller accesses entries via `istate->cache[i]` (a `struct cache_entry *`).
Fields are accessed directly: `ce->name`, `ce->ce_flags`, `ce->ce_stat_data`,
`ce->ce_mode`, `ce->oid`, `ce_namelen(ce)` (reads `ce->ce_namelen`).

The `ie_match_stat()` hot path (`read-cache.c:381`) touches `ce_flags`
(checking CE_VALID, CE_SKIP_WORKTREE, CE_FSMONITOR_VALID) then calls
`ce_match_stat_basic()` which compares `ce_stat_data` fields and `ce_mode`
against a `struct stat`.

`preload_thread()` (`preload-index.c:47`) iterates `index->cache[]`,
checks flags, calls `lstat(ce->name, &st)`, then `ie_match_stat()`.

Binary search in `index_name_stage_pos()` (`read-cache.c:508`) compares
`ce->name` via `cache_name_stage_compare()`.

### 1.6 Entry Lifecycle

- **Allocation**: `make_empty_cache_entry()` → `mem_pool__ce_calloc()` from
  `find_mem_pool()`. Or `make_transient_cache_entry()` for entries not
  intended for the index.
- **Insertion**: `add_index_entry()` (`read-cache.c:1218`) — finds insertion
  position via binary search, shifts array, calls `set_index_entry()` which
  adds to name_hash.
- **Removal**: `remove_index_entry_at()` (`read-cache.c:891`) — shifts array,
  calls `remove_name_hash()`.
- **Deallocation**: `discard_cache_entry()` — no-op if `mem_pool_allocated`,
  otherwise `free()`.
- **Validation**: `validate_cache_entries()` — checks all entries are in the
  expected mem_pool.

### 1.7 Files That Must Change

| File | Lines | Role | v5 Impact |
|------|-------|------|-----------|
| `read-cache-ll.h` | 332 | `cache_entry`, `index_state`, flags | Add v5 fields to `index_state`; accessor macros |
| `read-cache.c` | 3980 | Read/write/entry manipulation | v5 read path, v5 write path, entry accessors |
| `name-hash.c` | 760 | Lazy name hash construction | Pre-built hash table support |
| `split-index.c` | 492 | Split-index read/write/merge | Deprecation path for v5 repos |
| `sparse-index.c` | 751 | Sparse-index conversion | Integration with v5 base/delta |
| `preload-index.c` | 189 | Threaded lstat | No change (uses `istate->cache[]`) |
| `unpack-trees.c` | 3070 | Merge/checkout tree unpacking | No change if accessor approach works |
| `repository.c` | 466 | `repo_read_index()` | v5 dispatch logic |
| `repo-settings.c` | 230 | Config handling | New `index.useV5` setting |
| `lockfile.h` | 332 | Lockfile protocol | No change (v5 uses same protocol) |
| `entry.c` | 557 | Checkout entry to worktree | No change (uses `ce->name`, flags) |
| `Makefile` | — | Build system | New source files |

**New files to create:**

| File | Purpose |
|------|---------|
| `index-v5.h` | v5 on-disk structures, v5-specific `index_state` fields, API |
| `index-v5.c` | v5 read path (base + delta loading, merged view construction) |
| `index-v5-write.c` | v5 write path (delta production, base writing) |
| `index-v5-compact.c` | Compaction logic (merge delta into base) |
| `index-v5-hash.c` | Pre-built hash table read/write |
| `t/helper/test-index-v5.c` | Test helper for dumping/validating v5 files |
| `t/t1710-index-v5.sh` | Main v5 test suite |
| `t/t1711-index-v5-compat.sh` | Compatibility / migration tests |
| `Documentation/technical/index-format-v5.adoc` | Format specification |
| `Documentation/config/index.adoc` | Config option updates |

### 1.8 Builtins That Write the Index

All of these call `write_locked_index()` and are affected by the v5 write
path. They do **not** need individual changes — the dispatch happens inside
`write_locked_index()`.

| Builtin | `write_locked_index()` calls |
|---------|------------------------------|
| `add` | 1 |
| `am` | 2 |
| `checkout-index` | 1 |
| `checkout` | 2 |
| `clone` | 1 |
| `commit` | 6 |
| `difftool` | 1 |
| `merge` | 1 |
| `mv` | 1 |
| `read-tree` | 1 |
| `reset` | 1 |
| `rm` | 1 |
| `sparse-checkout` | 1 |
| `stash` | 3 |
| `update-index` | 1 |

Additionally, `repo_update_index_if_able()` (`read-cache.c:2741`) is used
by `diff`, `commit`, `describe`, `merge`, `rebase` for stat-refresh
write-back.

### 1.9 Builtins That Read the Index (Read-Only)

These call `repo_read_index()` / `repo_read_index_preload()` but never
`write_locked_index()`. They benefit from v5 load-time improvements
without any code changes.

`check-attr`, `check-ignore`, `clean`, `describe`, `diff-files`,
`diff-index`, `diff-tree`, `diff`, `grep`, `ls-files`, `merge-index`,
`merge-ours`, `rev-parse`, `submodule--helper`.

---

## 2. Phase 0: Preparatory Refactoring

These patches carry no user-visible behaviour change. Each is independently
reviewable and can land on `master` ahead of the v5 implementation.

### 2.1 `ce_name()` Accessor — **Series 8 (future zero-copy)**

The materialized-wrapper approach (§3.4) copies names into
`cache_entry.name[]`. All ~125 existing `ce->name` callsites work
unchanged. A `ce_name(istate, ce)` accessor is only needed for the
future zero-copy path (Series 8) where `istate->cache[]` points
directly into the mmap and entries have `name_offset` instead of
`name[]`.

Converting ~200 callsites is the single largest mechanical change in
the plan. It belongs in Series 8 alongside the zero-copy read path,
not in the prep phase. See [DECISIONS.md §3](DECISIONS.md#decision-3-cename-accessor-deferred-to-series-8).

### 2.2 Factor Out `create_from_disk()` Internals — **[PREP]**

`create_from_disk()` (`read-cache.c:1766–1862`) is a monolithic function
that handles both v2/v3 and v4 format parsing. Factor it into:

1. `create_from_disk_v2v3()` — fixed-width entries with padding
2. `create_from_disk_v4()` — prefix-compressed entries

This makes room for `create_from_disk_v5()` without further bloating the
existing function.

**Files**: `read-cache.c` only.

### 2.3 Factor Out Index Write Dispatch — **[PREP]**

Currently `write_locked_index()` contains the split-index dispatch logic
directly. Factor the decision into a `choose_write_strategy()` function:

```c
enum index_write_strategy {
    WRITE_FULL_INDEX,
    WRITE_SPLIT_INDEX,
    WRITE_SPLIT_INDEX_WITH_SHARED,
    /* future: WRITE_V5_DELTA, WRITE_V5_COMPACT */
};
```

This is a pure refactor — the dispatch logic moves to a function, the
callers don't change.

**Files**: `read-cache.c` only.

### 2.4 Add v5 Fields to `struct index_state` — **[PREP]**

Add new fields that will be used by the v5 implementation. Initially
they are always NULL/zero and unused. This gets the struct change through
review without any behavioural impact.

```c
/* in read-cache-ll.h, inside struct index_state: */

/* Index v5 state — NULL when not using v5 */
struct index_v5_state *v5;
```

Where `struct index_v5_state` is defined in the new `index-v5.h`:

```c
struct index_v5_state {
    /* Base file mmap */
    void *base_mmap;
    size_t base_mmap_size;

    /* Delta file mmap */
    void *delta_mmap;
    size_t delta_mmap_size;

    /* Parsed base header */
    uint64_t base_generation;
    uint32_t base_entry_count;
    uint32_t hash_algo;       /* hash format_id from on-disk header */

    /* Pointers into base mmap */
    struct v5_disk_entry *base_entries;   /* entry array start */
    const char *base_name_table;         /* name table start */
    const uint32_t *base_hash_table;     /* hash table start */
    uint32_t base_hash_table_slots;

    /* Parsed delta header */
    uint64_t delta_base_generation;
    uint32_t num_replacements;
    uint32_t num_additions;
    uint32_t delete_bitmap_size;

    /* Pointers into delta mmap */
    struct v5_disk_entry *delta_replacements;
    uint32_t *delta_replacement_indices;
    struct v5_disk_entry *delta_additions;
    const char *delta_name_table;
    const uint8_t *delta_delete_bitmap;

    /* Base file identity — used by delta writer to detect stale base
     * (compaction replaced the base between read and write). */
    ino_t base_inode;
    dev_t base_dev;

    unsigned int using_v5 : 1;
    unsigned int base_hash_table_valid : 1;
    unsigned int case_folded_hash : 1;
};
```

**Files**: `read-cache-ll.h` (one line), new `index-v5.h`.

### 2.5 Add Configuration — **[PREP]**

Add config parsing for v5 options. In this prep phase, the config is
parsed but never acted on.

**`index.useV5`** (bool, default false): Enable index v5.

**`index.v5CompactThreshold`** (int, default 20): Percentage of base
entries in the delta that triggers inline compaction.

**`index.v5DualWrite`** (bool, default true): When v5 is active, also
write a traditional v4 `.git/index` for compatibility with older tools.

Add to `repo-settings.c`:
```c
repo_cfg_bool(r, "index.usev5", &r->settings.index_use_v5, 0);
repo_cfg_int(r, "index.v5compactthreshold", &r->settings.index_v5_compact_threshold, 20);
repo_cfg_bool(r, "index.v5dualwrite", &r->settings.index_v5_dual_write, 1);
```

Add corresponding fields to `struct repo_settings` in `repo-settings.h`.

**Files**: `repo-settings.c`, `repo-settings.h`,
`Documentation/config/index.adoc`.

### 2.6 Add `GIT_TEST_INDEX_V5` Environment Variable — **[PREP]**

Following the pattern of `GIT_TEST_SPLIT_INDEX`, add
`GIT_TEST_INDEX_V5` to force v5 for canonical-index operations in tests
(alternate/non-canonical index paths still use v4 by design).

**Files**: `read-cache.c` (check in read/write dispatch), `t/README`
(document the variable).

### 2.7 Decouple `validate_cache_entries()` from `mem_pool` — **[PREP]**

`validate_cache_entries()` (`read-cache.c:2459`) asserts that every
`istate->cache[i]` points into `istate->ce_mem_pool` or the split-index
base's pool. v5 entries point into the mmap. The validation must learn
about a third valid region: the v5 base mmap and the v5 delta mmap.

Refactor `validate_cache_entries()` to call a helper
`cache_entry_is_valid(istate, ce)` that checks mem_pool, split-index
pool, **and** v5 mmap ranges.

**Files**: `read-cache.c`.

### 2.8 Prepare `discard_cache_entry()` for Non-Pool Entries — **[PREP]**

`discard_cache_entry()` (`read-cache.c:3519`) skips `free()` for
`mem_pool_allocated` entries. v5 entries in the mmap must also be skipped.
Add a check:

```c
void discard_cache_entry(struct cache_entry *ce)
{
    if (!ce)
        return;
    if (should_validate_cache_entries())
        memset(ce, 0xCD, cache_entry_size(ce->ce_namelen));
    if (ce->mem_pool_allocated)
        return;
    /* v5: entries in the mmap have mem_pool_allocated=0 but must not
     * be freed. Identified by a flag or by address range check. */
    free(ce);
}
```

For the prep patch, this is a no-op (no v5 entries exist yet). But the
check infrastructure is in place.

**Files**: `read-cache.c`, `read-cache-ll.h` (potentially add a
`CE_MMAP_RESIDENT` flag or a `mmap_allocated` field).

---

## 3. Phase 1: On-Disk Format and Read Path

### 3.1 Define the V5 On-Disk Structures

In `index-v5.h`:

```c
#define INDEX_V5_BASE_SIGNATURE 0x44495243 /* "DIRC" */
#define INDEX_V5_BASE_MAGIC "DIRCv5B\0"
#define INDEX_V5_DELTA_MAGIC "DIRCv5D\0"

#define INDEX_V5_BASE_HEADER_SIZE 64
#define INDEX_V5_DELTA_HEADER_SIZE 32
#define INDEX_V5_ENTRY_SIZE 88

/*
 * On-disk entry — all fields native endian, fixed 88-byte stride.
 *
 * The layout is chosen so that stat_data fields are at the start,
 * enabling sequential prefetch during ie_match_stat() scans.
 */
struct v5_disk_entry {
    uint32_t sd_ctime_sec;    /*  0 */
    uint32_t sd_ctime_nsec;   /*  4 */
    uint32_t sd_mtime_sec;    /*  8 */
    uint32_t sd_mtime_nsec;   /* 12 */
    uint32_t sd_dev;          /* 16 */
    uint32_t sd_ino;          /* 20 */
    uint32_t sd_uid;          /* 24 */
    uint32_t sd_gid;          /* 28 */
    uint32_t sd_size;         /* 32 */
    uint32_t ce_mode;         /* 36 */
    uint32_t ce_flags;        /* 40 — persistent flags only:
                               *   bits 12–13: CE_STAGEMASK
                               *   bit 15:     CE_VALID
                               *   bit 29:     CE_INTENT_TO_ADD
                               *   bit 30:     CE_SKIP_WORKTREE
                               * All other bits must be 0 on disk.
                               * Bit positions match the in-memory
                               * ce_flags layout (read-cache-ll.h)
                               * for zero-cost load/store.
                               */
    uint32_t name_offset;     /* 44 — offset into name table */
    uint32_t name_len;        /* 48 */
    unsigned char oid[32];     /* 52 — always 32 bytes on disk */
    uint32_t _pad;            /* 84 — reserved for future use (e.g.,
                               * pre-computed name hash to avoid
                               * recomputation in lazy_init_name_hash).
                               * Must be 0 in format_version 1.
                               * Rounds entry to 88 bytes (8-byte aligned),
                               * which ensures entries don't straddle
                               * cache-line boundaries more than necessary
                               * on architectures with 64-byte lines.
                               */
};                            /* 88 bytes total */

/*
 * Compile-time assertions:
 * - Entry size is exactly 88 bytes (format invariant).
 * - On-disk OID field can hold the largest hash git supports.
 *   If GIT_MAX_RAWSZ ever exceeds 32, the format_version must be
 *   incremented and the entry layout revised.
 */
_Static_assert(sizeof(struct v5_disk_entry) == INDEX_V5_ENTRY_SIZE,
               "v5_disk_entry must be exactly 88 bytes");
_Static_assert(GIT_MAX_RAWSZ <= 32,
               "v5 on-disk OID field is 32 bytes; increment format_version if hash grows");

struct v5_base_header {
    char magic[8];             /*  0: "DIRCv5B\0" */
    uint32_t header_size;      /*  8 */
    uint32_t entry_count;      /* 12 */
    uint64_t name_table_offset;/* 16 */
    uint64_t hash_table_offset;/* 24 */
    uint32_t hash_table_slots; /* 32 */
    uint32_t hash_algo;        /* 36: hash_algo->format_id
                                * (GIT_SHA1_FORMAT_ID or
                                *  GIT_SHA256_FORMAT_ID) */
    uint64_t generation;       /* 40 */
    uint64_t extensions_offset;/* 48 */
    uint32_t flags;            /* 56: bit 0 = case-folded hash */
    uint16_t format_version;   /* 60: currently 1 */
    uint16_t _reserved;        /* 62: must be 0 */
};                             /* 64 bytes total */

_Static_assert(sizeof(struct v5_base_header) == INDEX_V5_BASE_HEADER_SIZE,
               "v5_base_header must be exactly 64 bytes");

struct v5_delta_header {
    char magic[8];             /*  0: "DIRCv5D\0" */
    uint64_t base_generation;  /*  8 */
    uint32_t num_replacements; /* 16 */
    uint32_t num_additions;    /* 20 */
    uint32_t delete_bitmap_size; /* 24: 0, or ceil(base_entry_count/8) */
    uint16_t format_version;   /* 28: currently 1 */
    uint16_t _reserved;        /* 30: must be 0 */
};                             /* 32 bytes total */

_Static_assert(sizeof(struct v5_delta_header) == INDEX_V5_DELTA_HEADER_SIZE,
               "v5_delta_header must be exactly 32 bytes");
```

**Note**: `v5_base_header.flags` is native endian. This means a v5 base
file is architecture-specific. This is acceptable because:
- The index is a local working-tree cache, not shared across machines
- NFS sharing of `.git/index` already had issues with v2/v3/v4 (endian
  conversion was the mitigation; NFS use is rare and discouraged)
- The generation counter provides a staleness check

### 3.2 Implement the V5 Read Path

New file: `index-v5.c`

```
enum index_v5_read_result {
    INDEX_V5_READ_OK = 0,
    INDEX_V5_READ_UNAVAILABLE = 1,   /* missing/unsupported v5 */
    INDEX_V5_READ_ERROR = -1         /* corruption or hard I/O failure */
};

int index_v5_read(struct index_state *istate,
                  const char *base_path,
                  const char *delta_path);
```

**Algorithm** (corresponds to INTENT.md "Loading the Merged View"):

```
index_v5_read():
  1. Allocate and zero istate->v5 (struct index_v5_state).

  2. Open and mmap base file:
     fd = open(base_path, O_RDONLY)
     if (fd < 0 && errno == ENOENT)
         return INDEX_V5_READ_UNAVAILABLE; /* no v5 */
     base_mmap = mmap(NULL, size, PROT_READ|PROT_WRITE, MAP_PRIVATE, fd, 0)
     close(fd)

  3. Validate base header:
     - magic == "DIRCv5B\0"
     - format_version == 1
       (format_version > 1 => INDEX_V5_READ_UNAVAILABLE;
        allows fallback to v4 for future unsupported versions)
     - _reserved == 0 (non-zero is structural error)
     - hash_algo matches the_hash_algo
     - header_size == 64
     - entry_count * 88 fits within file
     - name_table_offset within file
     - hash_table_offset within file (or 0 if no hash table)
     - extensions_offset within file (or 0 if no extensions)
     - CRC32C of all bytes except trailing 4 matches stored checksum
       (skip if index.skipHash is true)

  4. Set up pointers:
     v5->base_entries = base_mmap + INDEX_V5_BASE_HEADER_SIZE
     v5->base_name_table = base_mmap + header->name_table_offset
     v5->base_hash_table = base_mmap + header->hash_table_offset
       (NULL if offset is 0 or beyond end of file)
     v5->base_entry_count = header->entry_count
     v5->base_generation = header->generation

  5. Open and mmap delta file:
     fd = open(delta_path, O_RDONLY)
     if (fd < 0 && errno == ENOENT):
       /* No delta: base is the complete index */
       delta is logically empty.
     else:
       delta_mmap = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0)
       close(fd)
       Validate delta header:
         - magic == "DIRCv5D\0"
         - format_version == 1 (higher is hard error; unsupported
           delta cannot be ignored without risking dropped updates)
         - _reserved == 0
         - base_generation == v5->base_generation
         - CRC32C of all bytes except trailing 4 matches stored checksum
           (skip if index.skipHash is true)
         If base_generation mismatches: treat delta as absent (stale).
         If CRC32C or structural validation fails: hard error (corrupt
         delta is not silently ignored).
         See DECISIONS.md §8 for race analysis.

  6. Parse delta sections (if delta present):
     After the 32-byte delta header, sections are laid out sequentially.
     Each section offset is computed from the previous section's end.
     **All arithmetic must be checked for overflow** (use `st_mult()` and
     `st_add()` from `git-compat-util.h`), and each computed end offset
     must be validated against the file size before dereferencing.

     Validation checklist:
       - `st_mult(num_replacements, 4)` does not overflow; end ≤ file size
       - `st_mult(num_replacements, 88)` does not overflow; end ≤ file size
       - `st_mult(num_additions, 88)` does not overflow; end ≤ file size
       - `delete_bitmap_size` is either 0 (no deletions) or
         `ceil(base_entry_count / 8)` (bitmap present)
       - if `delete_bitmap_size > 0`, delete_bitmap end ≤ file size
         (minus trailing 4-byte CRC32C)
       - For each replacement/addition entry: `name_offset + name_len`
         falls within the delta name table region, OR `name_offset`
         is `INDEX_V5_NAME_INHERIT` (0xFFFFFFFF) for replacement
         entries (indicating name inheritance from base; see
         DECISIONS.md §13). Addition entries must NOT use the sentinel.
       - Delta name table entries are NUL-terminated within bounds

     Section layout:
       - delta_replacement_indices: num_replacements × uint32_t
       - delta_replacements: num_replacements × 88-byte entries
       - delta_additions: num_additions × 88-byte entries
       - delta_name_table: packed NUL-terminated strings
       - delta_delete_bitmap: delete_bitmap_size bytes

  7. Set istate->timestamp for racy-clean detection (see Decision 5):
     if delta_mmap:
       istate->timestamp.sec  = delta_stat.st_mtime
       istate->timestamp.nsec = ST_MTIME_NSEC(delta_stat)
     else:
       istate->timestamp.sec  = base_stat.st_mtime
       istate->timestamp.nsec = ST_MTIME_NSEC(base_stat)

  8. Allocate istate->cache[]:
     max_entries = base_entry_count + num_additions
     ALLOC_ARRAY(istate->cache, max_entries)

  9. Build merged entry list (three-pointer merge, O(N+R+A)):

     Both base entries and additions are sorted by name+stage.
     Replacement indices are sorted by base_index. A single pass
     through the base, interleaving additions and substituting
     replacements, produces the final cache in sorted order.
     (See DECISIONS.md §4 for full rationale.)

     r = 0    // pointer into replacement_indices (sorted by base_index)
     a = 0    // pointer into delta_additions (sorted by name+stage)
     out = 0  // write cursor into istate->cache[]

     for i = 0..base_entry_count-1:

         // Emit additions that sort before base entry i.
         // When num_additions == 0 (common: stat-refresh), this
         // loop never executes; branch is perfectly predicted.
         base_name = base_name_table + base_entries[i].name_offset
         while a < num_additions:
             add_name = delta_name_table + delta_additions[a].name_offset
             cmp = cache_name_stage_compare(
                 add_name, delta_additions[a].name_len,
                 (delta_additions[a].ce_flags & CE_STAGEMASK) >> CE_STAGESHIFT,
                 base_name, base_entries[i].name_len,
                 (base_entries[i].ce_flags & CE_STAGEMASK) >> CE_STAGESHIFT)
             if cmp >= 0: break
             emit addition[a] with ce->index = 0
             a++

         // Skip deleted base entries
         if (delete_bitmap_size > 0 &&
             (delete_bitmap[i / 8] & (1 << (i % 8))))
             continue

         // Substitute replacement or emit base entry
         if r < num_replacements && replacement_indices[r] == i:
             emit replacement[r] with ce->index = replacement_indices[r] + 1
             r++
         else:
             emit base_entries[i] with ce->index = i + 1

     // Emit remaining additions
     while a < num_additions:
         emit addition[a] with ce->index = 0
         a++

     istate->cache_nr = out

     "emit" here means appending a (disk_entry, name_table, ce_index)
     descriptor to a lightweight merge list. Materialization into
     cache_entry structs happens in the next step (threaded).

  10. Materialize cache_entry wrappers (threaded, see §3.4):
     Convert the merge list from step 9 into heap-allocated
     cache_entry structs. This is the expensive step (memory
     allocation + field copies) and is parallelized across cores.

  11. Read extensions (see DECISIONS.md §9 for per-extension rules):
      a. Read base extensions from base_mmap + base_header.extensions_offset
         (TREE, REUC, UNTR, FSMN, sdir). Same format as v2/v3/v4.
      b. If delta has an extensions section (bytes between deletion bitmap
         end and trailing CRC32C are non-empty):
         - Parse delta extensions (same four-CC + uint32 length format).
         - Tri-state semantics per extension:
           * length > 0: replace base extension with payload
           * length == 0: explicit tombstone (remove extension)
           * extension absent from delta: inherit from base
         - TREE with size=0 is the TREE tombstone (no cache-tree).
      c. Apply to istate: cache_tree, resolve_undo, untracked,
         fsmonitor_last_update, fsmonitor_dirty, sparse_index.

  12. Set istate->cache_nr, istate->initialized = 1, v5->using_v5 = 1.
      Do NOT set istate->version = 5 — that field governs the v2/v3/v4
      on-disk format and is used by do_write_index() for dual-write.
      Default istate->version to 4 if unset.
      See DECISIONS.md §11.
```

### 3.3 Compatibility: Materialized `cache_entry` Wrappers

`struct cache_entry` and `struct v5_disk_entry` have incompatible
layouts (`cache_entry` has `hashmap_entry` at the front;
`v5_disk_entry` starts with stat fields). A `cache_entry *` cannot
point directly into the v5 mmap.

**Phase 1 approach**: Allocate `cache_entry` wrappers from mem_pools
and populate them from the v5 mmap. This preserves 100% source
compatibility with all ~125 callsites that access `ce->name`,
`ce->ce_flags`, etc. directly. Advantages over v4 parsing:

1. **No byte-swapping** — v5 entries are native endian; field copies
   are direct assignments.
2. **No prefix decompression** — names are stored uncompressed; a
   single `memcpy` per name.
3. **Bulk allocation** — pre-calculated `mem_pool_init()` + sequential
   allocation is cache-friendly.
4. **Embarrassingly parallel** — no serial data dependency between
   entries (see §3.4).

This gets read time from ~300ms (v4) to ~10ms (v5, 8 threads).

**Phase 2 (future, Series 8)**: Introduce `ce_name(istate, ce)` and
other accessors, convert ~200 callsites, then point `istate->cache[]`
directly into the mmap with no per-entry allocation. The on-disk format
is the same — only the read path and accessor layer change. This gets
read time to ~6ms.

### 3.4 Materialized Wrapper Construction (Threaded)

The three-pointer merge (step 9 above) produces a lightweight descriptor
array — not materialized `cache_entry` structs. Materialization (memory
allocation, field copies, name copies) is the expensive step and is
**parallelized across cores**, following the IEOT threading pattern from
`load_cache_entries_threaded()` (`read-cache.c:2038`).

Unlike v4's IEOT blocks, where prefix compression creates serial
dependencies within each block, the v5 materialization loop is
embarrassingly parallel: each iteration reads from the mmap (shared
pages) and writes to its own mem_pool allocation.

See [DECISIONS.md §6](DECISIONS.md#decision-6-thread-the-materialization-loop)
for full rationale and performance analysis.

#### Merge Descriptor

```c
/*
 * Lightweight descriptor produced by the three-pointer merge.
 * 24 bytes per entry on LP64 (two 8-byte pointers + two 4-byte
 * uint32_t). For 3M entries: ~72MB.
 *
 * This intermediate array exists to separate the merge (single-threaded,
 * ~2ms) from materialization (multi-threaded, ~10ms). The 72MB cost is
 * transient — freed after materialization completes.
 */
struct v5_merge_entry {
    const struct v5_disk_entry *disk_entry; /* into base or delta mmap */
    const char *name_table;                 /* base or delta name table */
    uint32_t ce_index;                      /* ce->index value (Decision 2) */
    uint32_t _pad;
};
```

#### Thread Structure

```c
struct v5_load_block {
    /* Inputs (read-only, set by main thread) */
    const struct v5_merge_entry *entries;  /* start of this block */
    uint32_t count;                        /* entries in this block */

    /* Outputs (written by worker thread) */
    struct mem_pool pool;                  /* private bump allocator */
    struct cache_entry **ce_array;         /* materialized entries */
};
```

#### Algorithm

```
1. Determine thread count:
     nr_threads = index_threads_config(istate->repo)
     if nr_threads <= 0: nr_threads = online_cpus()
     nr_threads = min(nr_threads, DIV_ROUND_UP(merged_count, THREAD_COST))
     /* THREAD_COST = 10000, same as v4 */

   If nr_threads == 1, skip threading; materialize inline.

2. Divide merged[] into nr_threads blocks of ~equal size.
   Block boundaries can be at any index (no serial dependencies).

3. Spawn worker threads (pthread_create). Each worker for block b:

     a. Initialize private mem_pool:
          avg_entry_bytes = sizeof(cache_entry) + 80 + 1  /* 80 = avg name */
          mem_pool_init(&block[b].pool, block[b].count * avg_entry_bytes)

     b. Allocate output array:
          ALLOC_ARRAY(block[b].ce_array, block[b].count)

     c. Materialize each entry:
          for j = 0..block[b].count-1:
              me = &block[b].entries[j]
              de = me->disk_entry
              name_len = de->name_len

              /* Resolve name: replacement entries with name_offset ==
               * INDEX_V5_NAME_INHERIT (0xFFFFFFFF) inherit their name
               * from the base entry (see DECISIONS.md §13). */
              if (de->name_offset == INDEX_V5_NAME_INHERIT) {
                  uint32_t base_idx = me->ce_index - 1;
                  const struct v5_disk_entry *base_de = &base_entries[base_idx];
                  name_len = base_de->name_len;
                  name = base_name_table + base_de->name_offset;
              } else {
                  /* Bounds check: name_offset + name_len must fall within
                   * the name table region. Prevents SIGBUS on corrupt files.
                   * name_table_end is passed to each block as a read-only
                   * input. */
                  if (de->name_offset + name_len >= name_table_size)
                      return error("index-v5: name_offset out of bounds");
                  name = me->name_table + de->name_offset;
              }

              ce = mem_pool__ce_alloc(&block[b].pool, name_len)

              /* Direct copy — no byte-swapping (native endian) */
              ce->ce_stat_data.sd_ctime.sec  = de->sd_ctime_sec
              ce->ce_stat_data.sd_ctime.nsec = de->sd_ctime_nsec
              ce->ce_stat_data.sd_mtime.sec  = de->sd_mtime_sec
              ce->ce_stat_data.sd_mtime.nsec = de->sd_mtime_nsec
              ce->ce_stat_data.sd_dev  = de->sd_dev
              ce->ce_stat_data.sd_ino  = de->sd_ino
              ce->ce_stat_data.sd_uid  = de->sd_uid
              ce->ce_stat_data.sd_gid  = de->sd_gid
              ce->ce_stat_data.sd_size = de->sd_size
              ce->ce_mode = de->ce_mode
              ce->ce_flags = de->ce_flags
              ce->ce_namelen = name_len
              ce->index = me->ce_index
              ce->mem_pool_allocated = 1
              oidread(&ce->oid, de->oid, the_repository->hash_algo)
              memcpy(ce->name, name, name_len + 1)

              block[b].ce_array[j] = ce

4. Main thread: join all workers.

5. Concatenate per-block ce_array[] into istate->cache[]:
     offset = 0
     for b = 0..nr_threads-1:
         memcpy(&istate->cache[offset], block[b].ce_array,
                block[b].count * sizeof(struct cache_entry *))
         offset += block[b].count
         free(block[b].ce_array)

6. Adopt per-thread mem_pools:
   Each thread's pool holds cache_entry data for istate's lifetime.
   Link them into a list tracked by istate->v5 (field:
   `struct mem_pool **thread_pools; int nr_thread_pools;`).
   release_index() frees all of them.
```

#### Per-entry cost compared to v4

| Operation | v4 (`create_from_disk()`) | v5 (materialization) |
|-----------|--------------------------|---------------------|
| Byte-swapping | 10× `get_be32()` | 0 (native endian) |
| Prefix decompression | varint decode + `memcpy` from previous | 0 (names stored uncompressed) |
| Serial dependency | Yes (each name depends on previous) | None (embarrassingly parallel) |
| Extended flags branch | `if (flags & CE_EXTENDED)` | 0 (single flags field) |
| Memory access pattern | Variable stride (prefix-compressed) | Fixed 88-byte stride (sequential) |

#### Expected performance (3M entries, Apple Silicon M-series)

| Configuration | Time | Notes |
|--------------|------|-------|
| Single-threaded | ~60ms | Sequential memcpy through ~1.1GB |
| 8-threaded | ~10ms | DRAM-bandwidth limited (~100GB/s, 1.1GB data) |
| v4 8-threaded (IEOT) | ~50ms | Prefix-decompression bottleneck within blocks |
| v5 zero-copy (future) | ~6ms | No materialization, pointer array only |

### 3.5 Integrate V5 Read into `do_read_index()` / `read_index_from()`

Modify `read_index_from()` (`read-cache.c:2317`) to attempt v5 first
**only for the canonical repository index path**:

```c
int read_index_from(struct index_state *istate, const char *path,
                    const char *gitdir)
{
    /* ... existing initialized check ... */

    if (should_use_index_v5(istate->repo, path)) {
        char *base_path = xstrfmt("%s/index-v5-base", gitdir);
        char *delta_path = xstrfmt("%s/index-v5-delta", gitdir);
        int ret = index_v5_read(istate, base_path, delta_path);
        free(base_path);
        free(delta_path);

        if (ret == INDEX_V5_READ_OK) {
            post_read_index_from(istate);
            return ret;
        }
        if (ret != INDEX_V5_READ_UNAVAILABLE)
            die(_("index-v5: failed to read canonical v5 index"));
        /* unavailable/unsupported: fall through to v2/v3/v4 */
    }

    /* existing v2/v3/v4 read path */
    ...
}
```

`should_use_index_v5(repo, path)` checks:
1. `path` is exactly `repo->index_file` (canonical index only)
2. `GIT_TEST_INDEX_V5` environment variable / `repo->settings.index_use_v5`
3. Existence of `.git/index-v5-base` file

`INDEX_V5_READ_UNAVAILABLE` is returned only for "v5 not applicable"
conditions (missing base file, unsupported v5 format version, disabled
for non-canonical path). Corruption/parse/I/O failures are hard errors
and must not silently fall back to v4.

### 3.6 Release / Cleanup

Modify `release_index()` (`read-cache.c:2425`) to clean up v5 state:

```c
if (istate->v5) {
    /* Free per-thread mem_pools from materialization (§3.4 step 6).
     * Each pool holds cache_entry data for entries in istate->cache[].
     * Must be freed before munmap since entries may reference the mmap
     * for name comparisons during discard. */
    for (int i = 0; i < istate->v5->nr_thread_pools; i++)
        mem_pool_discard(&istate->v5->thread_pools[i], 0);
    free(istate->v5->thread_pools);

    if (istate->v5->base_mmap)
        munmap(istate->v5->base_mmap, istate->v5->base_mmap_size);
    if (istate->v5->delta_mmap)
        munmap(istate->v5->delta_mmap, istate->v5->delta_mmap_size);
    FREE_AND_NULL(istate->v5);
}
```

---

## 4. Phase 2: Write Path — Delta Production

### 4.1 Delta Write Overview

When v5 is active and a command writes the index, we produce a **new
delta file** instead of rewriting the entire index. The delta captures
only what changed.

**Freshness check**: After acquiring the delta lock and before computing
the delta, the writer re-stats the base file and compares its inode/dev
against the values recorded at read time (`v5->base_inode`,
`v5->base_dev`). If the base has changed (compaction occurred between
read and write), the writer must release the lock and signal the caller
to re-read + retry. See [DECISIONS.md §8](DECISIONS.md#decision-8-read-snapshot-protocol--no-retry-treat-as-absent).

### 4.2 Tracking Changes

Each `cache_entry` records which base entry (if any) it was materialized
from, using the existing `ce->index` field (already unused when not
using split-index; v5 and split-index are mutually exclusive per §8.5).

See [DECISIONS.md §2](DECISIONS.md#decision-2-change-tracking--reuse-ceindex-propagate-on-replace)
for the full analysis of alternatives and edge cases.

**Convention**: `ce->index = base_index + 1`. A value of 0 means "not
from v5 base" (new entry). This matches the field's existing
zero-initialized default: `make_empty_cache_entry()` zeroes the struct
via `mem_pool__ce_calloc()`, so newly allocated entries automatically
get `ce->index = 0`.

**Initialization**: Set during materialization (§3.4). Entries from the
base get `ce->index = i + 1`, replacements get
`ce->index = replacement_indices[r] + 1`, additions get `ce->index = 0`.

**Array shifts don't matter**: `add_index_entry()` and
`remove_index_entry_at()` shift the `istate->cache[]` pointer array.
`ce->index` records the *base entry index*, not the cache array
position, so shifts have no effect.

**Propagation on replace**: When `add_index_entry()` replaces an
existing entry at the same name+stage position, the old entry's base
linkage must transfer to the new entry. Add to `replace_index_entry()`:

```c
static void replace_index_entry(struct index_state *istate, int nr,
                                struct cache_entry *ce)
{
    struct cache_entry *old = istate->cache[nr];

    /*
     * Propagate v5 base linkage: if the old entry was materialized
     * from the v5 base and the new entry has no base linkage
     * (freshly allocated), inherit it. This lets the delta writer
     * emit a compact replacement instead of a delete + add.
     */
    if (old->index && !ce->index)
        ce->index = old->index;

    /* existing code: remove_name_hash(istate, old); ... */
    ...
}
```

This handles the common case: `git add file` creates a new
`cache_entry` (`ce->index = 0`), which replaces an existing entry
whose `ce->index` points to the base. After propagation, the delta
writer sees `ce->index > 0`, compares against the base, detects the
change, and emits a replacement. Without propagation, the same change
would produce a delete + add (still correct, slightly larger delta).

### 4.3 Delta Production Algorithm

In `index_v5_write_delta()`:

```
NOTE: Steps 0–2 below describe the delta production logic inside
index_v5_write_delta(). The delta lock has already been acquired
and the freshness check has passed in index_v5_write() (§4.6).
Racy-clean smudging has already been performed (§4.6, step 3).
See DECISIONS.md §5 for why smudge must happen after lock +
freshness check.

1. Classify entries (single pass over istate->cache[]).

   Allocate a referenced_bitmap of base_entry_count bits, zeroed.

   for i = 0..istate->cache_nr-1:
       ce = istate->cache[i]
       if ce->index > 0:
           base_idx = ce->index - 1
           set referenced_bitmap[base_idx]
           if v5_entry_changed(ce, &base_entries[base_idx]):
               append (base_idx, ce) to replacements list
       else:
           append ce to additions list

   Replacements list is naturally sorted by base_idx because
   istate->cache[] is sorted by name+stage and base entries are in
   the same order. Entries with ce->index > 0 appear in base_idx
   order within istate->cache[] (the merged view preserves base
   ordering).

2. Detect deletions (scan referenced_bitmap).

   has_deletions = 0
   for i = 0..base_entry_count-1:
       if !referenced_bitmap[i]:
           set delete_bitmap[i]
           has_deletions = 1

   if !has_deletions:
       delete_bitmap_size = 0   // omit section entirely
   else:
       delete_bitmap_size = ceil(base_entry_count / 8)

3. Write delta:
     a. Header (32 bytes): magic, base_generation, num_replacements,
        num_additions, delete_bitmap_size.
     b. Replacement index array: sorted uint32_t base indices.
     c. Replacement entries: 88-byte v5_disk_entry for each.
     d. Addition entries: 88-byte v5_disk_entry for each (sorted by
        name+stage, which they already are from istate->cache[]).
     e. Delta name table: names for replacement and addition entries.
     f. Delete bitmap: flat bitmap, only when delete_bitmap_size > 0.
     g. Extensions (see DECISIONS.md §9 for per-extension rules):
        - TREE: serialize istate->cache_tree via cache_tree_write()
          if istate->cache_changed & CACHE_TREE_CHANGED. The tree
          already reflects partial invalidation. If unchanged,
          inherit from base (omit from delta).
        - FSMN: always write if fsmonitor was active.
        - REUC: write payload if `istate->resolve_undo` changed and is
          non-NULL; emit zero-length REUC tombstone if base had REUC
          but current state has none.
        - UNTR: write if istate->cache_changed & UNTRACKED_CHANGED.
        - sdir: omit to inherit; emit zero-length sdir tombstone when
          sparse marker must be cleared.

4. Atomic rename ".git/index-v5-delta.lock" → ".git/index-v5-delta"
```

Total: O(cache_nr + base_entry_count) — one pass over the cache, one
scan of the bitmap. No reverse lookup array needed.

### 4.4 Entry Comparison for Delta Detection

```c
static int v5_entry_changed(const struct cache_entry *ce,
                            const struct v5_disk_entry *de,
                            const char *base_name_table)
{
    if (ce->ce_stat_data.sd_ctime.sec  != de->sd_ctime_sec)  return 1;
    if (ce->ce_stat_data.sd_ctime.nsec != de->sd_ctime_nsec) return 1;
    if (ce->ce_stat_data.sd_mtime.sec  != de->sd_mtime_sec)  return 1;
    if (ce->ce_stat_data.sd_mtime.nsec != de->sd_mtime_nsec) return 1;
    if (ce->ce_stat_data.sd_dev  != de->sd_dev)  return 1;
    if (ce->ce_stat_data.sd_ino  != de->sd_ino)  return 1;
    if (ce->ce_stat_data.sd_uid  != de->sd_uid)  return 1;
    if (ce->ce_stat_data.sd_gid  != de->sd_gid)  return 1;
    if (ce->ce_stat_data.sd_size != de->sd_size) return 1;
    if (ce->ce_mode  != de->ce_mode)  return 1;

    /* Compare only persistent flags */
    uint32_t ce_pflags = ce->ce_flags & (CE_STAGEMASK | CE_VALID |
                                          CE_INTENT_TO_ADD | CE_SKIP_WORKTREE);
    if (ce_pflags != de->ce_flags) return 1;

    if (memcmp(ce->oid.hash, de->oid, the_hash_algo->rawsz)) return 1;

    /*
     * Defensive check: verify that ce->index points to the correct
     * base entry. A bug in ce->index propagation (e.g., stale linkage
     * surviving a rename) would silently emit a replacement for the
     * wrong base entry, corrupting the index. This is cheap — it only
     * runs for entries that passed all the above checks (ie, entries
     * that appear unchanged), and for entries where the caller already
     * has the base_name_table pointer.
     */
    if (ce_namelen(ce) != de->name_len ||
        memcmp(ce->name, base_name_table + de->name_offset, de->name_len))
        BUG("v5 base linkage mismatch: ce->index %u points to "
            "base entry with different name", ce->index);

    return 0;
}
```

### 4.5 Serializing a `cache_entry` to `v5_disk_entry`

```c
/*
 * Serialize a cache_entry to the v5 on-disk format.
 *
 * name_offset: offset into the name table for this entry's name.
 *   For replacement entries whose name is unchanged from the base,
 *   pass INDEX_V5_NAME_INHERIT (0xFFFFFFFF) to signal that the
 *   reader should inherit the name from the base entry (see
 *   DECISIONS.md §13). The caller is responsible for detecting
 *   unchanged names and skipping the name table append.
 */
#define INDEX_V5_NAME_INHERIT 0xFFFFFFFF

static void v5_write_disk_entry(struct v5_disk_entry *de,
                                const struct cache_entry *ce,
                                uint32_t name_offset)
{
    de->sd_ctime_sec  = ce->ce_stat_data.sd_ctime.sec;
    de->sd_ctime_nsec = ce->ce_stat_data.sd_ctime.nsec;
    de->sd_mtime_sec  = ce->ce_stat_data.sd_mtime.sec;
    de->sd_mtime_nsec = ce->ce_stat_data.sd_mtime.nsec;
    de->sd_dev  = ce->ce_stat_data.sd_dev;
    de->sd_ino  = ce->ce_stat_data.sd_ino;
    de->sd_uid  = ce->ce_stat_data.sd_uid;
    de->sd_gid  = ce->ce_stat_data.sd_gid;
    de->sd_size = ce->ce_stat_data.sd_size;
    de->ce_mode = ce->ce_mode;
    de->ce_flags = ce->ce_flags & (CE_STAGEMASK | CE_VALID |
                                    CE_INTENT_TO_ADD | CE_SKIP_WORKTREE);
    de->name_offset = name_offset;
    de->name_len = ce_namelen(ce);
    memset(de->oid, 0, GIT_MAX_RAWSZ);
    memcpy(de->oid, ce->oid.hash, the_hash_algo->rawsz);
    de->_pad = 0;
}
```

### 4.6 Integrate V5 Write into `write_locked_index()`

**`index_v5_write()` is the single owner of v5 lock management and
dual-write logic.** `write_locked_index()` dispatches to it; no
dual-write logic exists elsewhere. See
[DECISIONS.md §10](DECISIONS.md#decision-10-lock-protocol-and-dual-write-ordering)
for the full lock protocol and error taxonomy.

**Lock ordering**: Callers always hold `.git/index.lock` (via
`hold_locked_index()`) before `write_locked_index()` is called.
The v5 path acquires `.git/index-v5-delta.lock` inside
`index_v5_write()`. Canonical order is `index.lock → delta.lock` —
matching the existing caller pattern, no API changes needed.

`v5_write_targets_main_index()` returns true only for writes targeting
`repo->index_file` (the canonical index). Alternate outputs and temporary
index files remain on the v4 path.
Modify `write_locked_index()` to dispatch to v5 **only for canonical
index writes**:

```c
int write_locked_index(struct index_state *istate, struct lock_file *lock,
                       unsigned flags)
{
    /* ... existing SKIP_IF_UNCHANGED, fsmonitor bitmap checks ... */

    if (istate->v5 && istate->v5->using_v5 &&
        v5_write_targets_main_index(istate, lock, flags)) {
        int ret = index_v5_write(istate, lock, flags);
        if (ret == INDEX_V5_STALE_BASE)
            return ret; /* caller retries */
        if (ret < 0)
            return ret; /* hard failure; do NOT silently fall back to v4 */
        return ret;
    }

    /* existing v4 write path (alternate index files, temp outputs, etc.) */
    ...
}
```

**Error handling**: `INDEX_V5_STALE_BASE` is a retriable error (the
base was replaced by compaction between read and write). It must NOT
be handled by silent fallback to v4 — the in-memory state was built
against a stale base, so writing it as v4 would be equally wrong.
Likewise, hard v5 write failures (`-1`) must not silently fall back to
v4, or canonical v5 state can diverge from `.git/index`.
The caller must re-read the index and retry stale-base races up to
`INDEX_V5_MAX_RETRIES` (3) attempts. On exhaustion, the caller must
`die()`. See DECISIONS.md §10 for the full error taxonomy.

**Retry wrapper pattern** (for builtins that need stale-base retry):

```c
#define INDEX_V5_MAX_RETRIES 3

static int repo_write_index_v5_with_retry(struct repository *repo,
                                          struct lock_file *lock,
                                          unsigned flags)
{
    int attempts = 0;

    while (1) {
        int ret = write_locked_index(repo->index, lock, flags);
        if (ret != INDEX_V5_STALE_BASE)
            return ret;
        if (++attempts >= INDEX_V5_MAX_RETRIES)
            die(_("index-v5: base file replaced %d times during "
                  "write; giving up"), attempts);
        /*
         * Base was replaced by a concurrent compaction.
         * Release locks, re-read, and retry.
         */
        rollback_lock_file(lock);
        discard_index(repo->index);
        repo_read_index(repo);
        repo_hold_locked_index(repo, lock, LOCK_DIE_ON_ERROR);
        /* Caller's in-memory mutations are lost and must be re-applied.
         * For stat-refresh (the common case), re-reading is sufficient
         * because refresh_index() will re-discover the same changes.
         * For mutating commands (git add), the caller must re-drive
         * the mutation logic. See §4.9 for per-command guidance. */
    }
}
```

Note: for read-then-write commands (`git status`, `git diff`) that only
do stat-refresh, the retry is self-contained — re-reading the index and
re-running `refresh_index()` produces the same result. For mutating
commands (`git add`, `git rm`), the caller must re-apply mutations after
re-reading. In practice, `INDEX_V5_STALE_BASE` is extremely rare (it
requires a concurrent compaction during the brief read-to-write window).

```c
int index_v5_write(struct index_state *istate,
                   struct lock_file *v4_lock,  /* caller's .git/index.lock */
                   unsigned flags)
{
    struct lock_file delta_lock = LOCK_INIT;
    char *delta_path = repo_git_path(istate->repo, "index-v5-delta");
    int ret;

    /*
     * Step 1: Acquire v5 delta lock.
     * Caller already holds index.lock → delta.lock is second.
     * Consistent ordering: no deadlock possible.
     */
    if (hold_lock_file_for_update(&delta_lock, delta_path, LOCK_DIE_ON_ERROR) < 0)
        return -1;

    /* Step 2: Freshness check — detect compaction between read and write */
    if (v5_base_is_stale(istate)) {
        rollback_lock_file(&delta_lock);
        free(delta_path);
        return INDEX_V5_STALE_BASE;  /* retriable: caller must re-read */
    }

    /* Step 3: Smudge racily-clean entries (AFTER lock + freshness check;
     * see DECISIONS.md §5 for ordering rationale) */
    v5_smudge_racily_clean_entries(istate);

    /* Step 4: Produce and write delta */
    ret = index_v5_write_delta(istate, &delta_lock);
    if (ret < 0) {
        rollback_lock_file(&delta_lock);
        free(delta_path);
        return ret;  /* hard failure */
    }

    /* Step 5: Check compaction threshold */
    if (index_v5_should_compact(istate))
        ret = index_v5_compact(istate, &delta_lock);

    if (flags & COMMIT_LOCK) {
        /*
         * Commit order: v5 delta first, then v4.
         * The v5 delta is the source of truth. See DECISIONS.md §10.
         */
        commit_lock_file(&delta_lock);

        if (istate->repo->settings.index_v5_dual_write) {
            istate->version = 4; /* ensure v4 header, not v5 */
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

    free(delta_path);
    return ret;
}
```

### 4.7 Handling `repo_update_index_if_able()`

This function (`read-cache.c:2741`) is called by read-then-write commands
(diff, status, commit, describe, merge) to write back refreshed stat info.
Currently it calls `write_locked_index()`.

With v5, the refreshed entries (typically a few hundred after fsmonitor
marks most as CE_FSMONITOR_VALID) become replacements in the delta. The
write is proportional to the number of refreshed entries.

No special handling needed — the delta production algorithm (§4.3) detects
stat changes via `v5_entry_changed()` and emits replacements.

### 4.8 Locking Details

The v5 locking model differs from v4:

| Operation | v4 lock | v5 lock |
|-----------|---------|---------|
| Read | None | None |
| Write (v5-only) | `.git/index.lock` (held by caller, released by v5) | `.git/index-v5-delta.lock` |
| Write (dual-write) | `.git/index.lock` (held by caller, used for v4) | `.git/index-v5-delta.lock` |
| Compaction | `.git/index.lock` (held by caller) | `.git/index-v5-delta.lock` + `.git/index-v5-base.lock` |

**Canonical lock acquisition order** (always, in this order):
1. `.git/index.lock` (held by caller via `hold_locked_index()`)
2. `.git/index-v5-delta.lock` (acquired inside `index_v5_write()`)
3. `.git/index-v5-base.lock` (acquired inside `index_v5_compact()`,
   only during compaction)

Lock 3 is only ever acquired while locks 1 and 2 are already held.
No code path acquires these locks in any other order, so the ordering
is deadlock-free. See [DECISIONS.md §10](DECISIONS.md#decision-10-lock-protocol-and-dual-write-ordering)
for full analysis and error taxonomy.

---

## 5. Phase 3: Compaction

### 5.1 Trigger Conditions

Compaction merges the delta into a new base file. Triggered when:

1. **Inline threshold**: delta entry count > `index.v5CompactThreshold`%
   of base entry count. Default 20%.
2. **`git update-index --compact-v5`**: explicit compaction.

### 5.2 Compaction Algorithm

In `index_v5_compact()`:

```
1. The delta lock is already held (from the write path).

2. Build the merged entry list (same as read path §3.2, step 8).
   Result: an array of (disk_entry*, name_table*) pairs in sorted order.

3. Compute new base:
   a. Calculate total name table size by summing all name lengths + 1.
   b. Allocate output buffer (or use a tempfile).

4. Acquire base lockfile: ".git/index-v5-base.lock"
   (via hold_lock_file_for_update(), same O_CREAT|O_EXCL protocol).

5. Write new base to ".git/index-v5-base.lock":
   a. Header: magic, header_size=64, entry_count, offsets (filled in later),
      hash_algo, generation=old_generation+1, flags, format_version=1.
   b. Entry array: for each merged entry, write 88-byte v5_disk_entry.
      name_offset is the running offset into the name table.
   c. Name table: for each merged entry, write name + NUL.
   d. Hash table: pre-built (see §7).
   e. Extensions: cache-tree, fsmonitor, resolve-undo, untracked cache.
   f. Seek back and fill in offsets in header.
   g. Trailing CRC32C.
   h. fsync (if core.fsync includes index).

6. Write empty delta to ".git/index-v5-delta.lock" (already held):
   Header with base_generation = new generation,
   num_replacements = 0, num_additions = 0, delete_bitmap_size = 0,
   format_version = 1. Trailing CRC32C.
   fsync (if core.fsync includes index).

7. Atomic rename ".git/index-v5-base.lock" → ".git/index-v5-base"
8. Atomic rename ".git/index-v5-delta.lock" → ".git/index-v5-delta"

Crash between 7 and 8: new base (gen G+1), old delta (gen G).
Reader sees generation mismatch → delta treated as absent → new
base used (complete and correct). See DECISIONS.md §7.
```

### 5.3 Extension Handling During Compaction

Extensions stored in the v4 format use the same binary format in v5. The
compaction reads extensions from the current base + delta (already loaded
in `istate`) and writes them to the new base.

| Extension | Handling |
|-----------|----------|
| TREE (cache-tree) | Call `cache_tree_write()` on `istate->cache_tree` |
| REUC (resolve-undo) | `resolve_undo_write()` on `istate->resolve_undo` |
| UNTR (untracked cache) | `write_untracked_extension()` on `istate->untracked` |
| FSMN (fsmonitor) | `write_fsmonitor_extension()` on `istate` |
| sdir (sparse dirs) | Indicator-only extension if `istate->sparse_index` |

### 5.4 Compaction File Safety

During compaction, existing processes that have mmap'd the old base are
unaffected (mmap is inode-based). The rename changes the directory entry
to point to the new inode. When all old mmaps are closed (processes exit),
the old inode's storage is freed by the filesystem.

If the process crashes between renaming the base and renaming the delta,
the new base has a new generation but the old delta has the old generation.
On next read, the generation mismatch causes the delta to be treated as
absent — the new base (which is complete) is used directly. This is safe.

If the process crashes before renaming either file, the lock files are
cleaned up by the `atexit`/signal handler (standard lockfile protocol).

### 5.5 Page Warming After Compaction

After renaming the new base file, call `posix_madvise(MADV_WILLNEED)`
(or `madvise(MADV_WILLNEED)` on Linux) on the new base mmap to
asynchronously pre-fault pages into the page cache. This is a single
non-blocking syscall that ensures the next git command benefits from
warm-cache read times. No background daemon is needed — the kernel
handles the readahead asynchronously.

In practice, the pages are usually already warm after compaction (the
kernel buffer cache retains pages from the write). The `madvise` call
is a safety net for filesystems or configurations where write-behind
pages are evicted before the next read.

---

## 6. Phase 4: Pre-Built Hash Table

### 6.1 Table Structure

Open-addressing hash table stored in the base file. Slots contain
`uint32_t` entry indices. Empty sentinel: `0xFFFFFFFF`.

Size: `next_power_of_2(entry_count * 4 / 3)` slots. For 3M entries:
~4M slots = ~16MB.

### 6.2 Hash Function

Same as `memihash()` (used by `name-hash.c`): case-insensitive hash
on the entry name. The `v5_base_header.flags` bit 0 indicates whether
the table was built with case folding.

On read, if `core.ignoreCase` matches the table's case-folding flag,
the table can be used directly. Otherwise, fall back to
`lazy_init_name_hash()`.

### 6.3 Building the Table (Write Path / Compaction)

```c
void index_v5_build_hash_table(const struct v5_disk_entry *entries,
                                uint32_t entry_count,
                                const char *name_table,
                                uint32_t *table,
                                uint32_t table_slots,
                                int case_fold)
{
    memset(table, 0xFF, table_slots * sizeof(uint32_t));

    for (uint32_t i = 0; i < entry_count; i++) {
        const char *name = name_table + entries[i].name_offset;
        uint32_t name_len = entries[i].name_len;
        uint32_t hash = case_fold ? memihash(name, name_len)
                                  : memhash(name, name_len);
        uint32_t slot = hash & (table_slots - 1);

        /* Linear probing */
        while (table[slot] != 0xFFFFFFFF)
            slot = (slot + 1) & (table_slots - 1);
        table[slot] = i;
    }
}
```

### 6.4 Using the Table (Read Path)

Modify `lazy_init_name_hash()` to detect v5 pre-built table:

```c
static void lazy_init_name_hash(struct index_state *istate)
{
    if (istate->name_hash_initialized)
        return;

    /* Try v5 pre-built hash table for name_hash */
    if (istate->v5 && istate->v5->base_hash_table_valid &&
        v5_hash_table_matches_config(istate)) {
        /* name_hash can use the pre-built table directly.
         * But dir_hash must still be built lazily. */
        index_v5_init_name_hash_from_table(istate);
        /* Fall through to build dir_hash if ignore_case */
    }

    /* Existing path for dir_hash and fallback */
    ...
}
```

**Delta-aware lookup**: The pre-built table maps names to base entry
indices. When a delta is present, a lookup must additionally:
1. Check delta additions first (linear scan or small supplementary
   hash — the delta is typically small).
2. On a base hit, check the deletion bitmap: if the entry is deleted,
   the name does not exist.
3. On a base hit for a replaced entry, the name still exists (replacements
   preserve the name).

For the initial implementation, the pre-built table is a **read
optimization only** — it accelerates `index_file_exists()` calls. The
`dir_hash` (which uses linked `dir_entry` structs with parent pointers)
is always built lazily.

### 6.5 Implementation Priority

The hash table is **Phase 5** — it's an optimization that benefits
commands that do hash-based lookup (mostly `git add`, `git checkout`
for rename detection, `git status` for new file detection). The core v5
format works without it. The hash table should be a separate patch
series.

---

## 7. Phase 5: Migration and Compatibility

### 7.1 Converting to V5

`git update-index --convert-to-v5`:

1. Read current index (v2/v3/v4) via `repo_read_index()`
2. Call `index_v5_compact()` to write the base + empty delta
3. Optionally set `index.useV5 = true` in local config

### 7.2 Converting from V5

`git update-index --convert-from-v5`:

1. Read v5 index via `index_v5_read()`
2. Write traditional v4 index via `do_write_locked_index()`
3. Remove `.git/index-v5-base` and `.git/index-v5-delta`
4. Optionally unset `index.useV5` in local config

### 7.3 Dual-Write Mode

When `index.v5DualWrite` is true (default), every v5 write also produces
a traditional `.git/index` in v4 format. This ensures:

- Older git versions still work
- Tools that read `.git/index` directly (IDE plugins, etc.) still work
- `GIT_INDEX_FILE` override still works

The dual-write adds ~200ms for a 3M entry index (the cost of serializing
v4), but since the v5 delta write is ~0ms, the total write time is
comparable to a single v4 write.

When the user is confident that no older tools need the v4 index,
they can set `index.v5DualWrite = false` to skip the v4 write entirely.

### 7.4 `GIT_INDEX_FILE` Compatibility

v5 is enabled only when the operation targets the **canonical index
path** (`repo->index_file`, typically `.git/index`). Any non-canonical
index path uses the v4 path, regardless of whether it is inside or
outside `.git/`.

Implications:
- `GIT_INDEX_FILE=$GIT_DIR/index` (canonical) keeps v5 active.
- `GIT_INDEX_FILE=/tmp/...` or `GIT_INDEX_FILE=.git/some-other-index`
  disables v5 for that operation.
- Temporary index snapshots and alternate outputs remain compatible with
  existing tooling and command internals.

Additionally, `alternate_index_output` (used internally by split-index,
stash, etc.) bypasses v5 — handled in `write_locked_index()` dispatch.

### 7.5 Split-Index Interaction

v5 and split-index are **mutually exclusive**, same as sparse-index and
split-index today (`sparse-index.c:162`). If v5 is enabled and
split-index is also configured, v5 wins and split-index is silently
disabled.

Add to `tweak_split_index()`:
```c
if (istate->v5 && istate->v5->using_v5) {
    remove_split_index(istate);
    return;
}
```

### 7.6 Sparse-Index Interaction

v5 and sparse-index are **orthogonal**. The v5 base file stores whatever
entries were present at compaction time, including sparse directory
entries. `ensure_full_index()` works normally — it expands in-memory,
the expanded entries become additions in the delta.

**Delta blowup risk**: If the base was compacted while sparse (e.g.,
50K entries), and a command triggers `ensure_full_index()` expanding to
3M entries, the delta would contain ~50K deletions (sparse directory
entries from the base) and ~2.95M additions (expanded file entries).
This delta is larger than the base. The compaction threshold check
(§5.1) detects this and triggers inline compaction, writing a new full
base with 3M entries. This is correct but expensive (~498MB write).

To mitigate: if a command calls `ensure_full_index()` and the index
was loaded from v5, consider triggering compaction eagerly (the
expanded index will be written regardless, so folding it into a new
base costs no additional I/O).

---

## 8. Phase 6: Testing

### 8.1 Test Helper

`t/helper/test-index-v5.c`:

Subcommands:
- `dump-base <path>`: Parse and dump v5 base file (header, entries, names)
- `dump-delta <path>`: Parse and dump v5 delta file
- `verify <base> <delta>`: Validate consistency
- `create-base <path> <count>`: Create a synthetic base for benchmarking
- `round-trip`: Read v4 → write v5 → read v5 → compare

### 8.2 Test Suite: `t/t1710-index-v5.sh`

```
test_expect_success 'v5 base file can be created' '
    git init v5-test &&
    cd v5-test &&
    git config index.useV5 true &&
    echo content >file &&
    git add file &&
    test_path_is_file .git/index-v5-base &&
    test_path_is_file .git/index-v5-delta
'

test_expect_success 'v5 read produces same entries as v4' '
    ... create files, add them with v4, record entries ...
    ... convert to v5 ...
    ... read v5, compare entries ...
'

test_expect_success 'v5 delta captures stat refresh' '
    ... initial add (compacted base) ...
    ... touch file, git status (triggers stat refresh) ...
    ... dump delta, verify replacement entry exists ...
'

test_expect_success 'v5 delta captures new file' '
    ... create and add new file ...
    ... dump delta, verify addition entry ...
'

test_expect_success 'v5 delta captures deletion' '
    ... git rm file ...
    ... dump delta, verify delete bitmap ...
'

test_expect_success 'v5 compaction merges delta into base' '
    ... create many changes exceeding threshold ...
    ... verify new base has all entries ...
    ... verify delta is empty ...
    ... verify generation incremented ...
'

test_expect_success 'v5 stale delta detected and ignored' '
    ... read v5 (get generation G) ...
    ... externally replace base with generation G+1 ...
    ... read v5, verify delta ignored, base used directly ...
'

test_expect_success 'v5 concurrent readers see consistent state' '
    ... background process holds mmap ...
    ... compact (replace base + delta) ...
    ... background process reads entries, verifies correctness ...
'

test_expect_success 'v5 falls back to v4 when base missing' '
    ... delete index-v5-base, verify v4 path works ...
'

test_expect_success 'v5 dual-write produces valid v4 index' '
    ... write with v5 + dual-write ...
    ... read .git/index with v4 reader, compare ...
'
```

### 8.3 Crash, Corruption, and Race Tests

```
test_expect_success 'v5 detects corrupt base (CRC32C mismatch)' '
    ... flip a byte in index-v5-base ...
    ... verify git status fails with error message ...
'

test_expect_success 'v5 detects corrupt delta (CRC32C mismatch)' '
    ... flip a byte in index-v5-delta ...
    ... verify v5 read fails with corruption error ...
'

test_expect_success 'v5 detects truncated base file' '
    ... truncate index-v5-base ...
    ... verify v5 read fails with corruption error ...
'

test_expect_success 'v5 writer detects stale base after compaction' '
    ... read v5 index ...
    ... externally compact (replace base with new generation) ...
    ... attempt write, verify retry or error ...
'

test_expect_success 'v5 handles missing delta gracefully' '
    ... delete index-v5-delta ...
    ... verify base-only read succeeds ...
'

test_expect_success 'v5 handles name_offset out of bounds' '
    ... corrupt a name_offset field in the base ...
    ... verify error on read, not SIGBUS ...
'

test_expect_success 'v5 concurrent compaction does not corrupt reader' '
    ... start background read (sleep holding mmap) ...
    ... compact in foreground ...
    ... background process reads entries, verifies correctness ...
'

test_expect_success 'v5 dual-write crash between renames' '
    ... simulate crash after v5 delta rename, before v4 rename ...
    ... verify v5 read sees updated state and v4 may be stale ...
    ... next canonical write re-syncs v4 compatibility index ...
'
```

### 8.4 Test Suite: `t/t1711-index-v5-compat.sh`

```
test_expect_success 'convert v4 to v5 and back' '...'
test_expect_success 'v5 with sparse-checkout' '...'
test_expect_success 'v5 with fsmonitor' '...'
test_expect_success 'v5 ignores split-index config' '...'
test_expect_success 'v5 disabled for non-canonical GIT_INDEX_FILE path' '...'
test_expect_success 'v5 stays active for canonical GIT_INDEX_FILE path' '...'
test_expect_success 'v5 with unmerged entries (conflict)' '...'
test_expect_success 'v5 with resolve-undo extension' '...'
test_expect_success 'v5 with cache-tree' '...'
test_expect_success 'v5 with intent-to-add entries' '...'
test_expect_success 'v5 with skip-worktree entries' '...'
```

### 8.5 Performance Tests

`t/perf/p0006-index-v5.sh`:

```
test_perf 'read v4 index (3M entries)' '
    git status --no-optional-locks
'

test_perf 'read v5 index (3M entries)' '
    GIT_TEST_INDEX_V5=1 git status --no-optional-locks
'

test_perf 'write v4 index after stat refresh' '
    git status
'

test_perf 'write v5 delta after stat refresh' '
    GIT_TEST_INDEX_V5=1 git status
'

test_perf 'git add single file (v4)' '
    echo content >newfile &&
    git add newfile
'

test_perf 'git add single file (v5)' '
    GIT_TEST_INDEX_V5=1 &&
    echo content >newfile &&
    git add newfile
'
```

### 8.6 Fuzz Testing

The v5 parser performs extensive bounds-checking (§3.2 step 6:
overflow checks via `st_mult()`/`st_add()`, name_offset validation,
delete_bitmap_size consistency, etc.). A fuzzer is the most effective
way to validate these checks exhaustively.

**Fuzz targets** (in `oss-fuzz/` or `fuzz/`):

- `fuzz-index-v5-base`: Takes arbitrary bytes as a v5 base file,
  calls `index_v5_read()` with an empty delta. Must not crash,
  SIGBUS, or leak. May return an error.
- `fuzz-index-v5-delta`: Takes arbitrary bytes as a v5 delta file
  paired with a valid base (generated from a seed corpus). Must not
  crash or corrupt memory.
- `fuzz-index-v5-round-trip`: Takes a valid v4 index (from seed
  corpus), converts to v5, reads back, and asserts entry-level
  equivalence. Detects serialization/deserialization mismatches.

**Seed corpus**: Generate from existing test repositories. Include:
- Minimal base (1 entry)
- Medium base (1K entries) with non-empty delta (replacements,
  additions, deletions)
- Base with all extension types populated
- Base with hash table
- Delta with `name_offset = 0xFFFFFFFF` sentinel entries (Decision 13)

**Integration**: If the project uses OSS-Fuzz, add the targets to
the existing `oss-fuzz/` directory. Otherwise, add a
`t/fuzz/fuzz-index-v5.c` that can be compiled with
`-fsanitize=fuzzer,address` for local fuzzing.

### 8.7 Existing Test Compatibility

Many existing tests should pass with `GIT_TEST_INDEX_V5=1`. Create a CI
job that runs the full test suite with v5 enabled, similar to
`GIT_TEST_SPLIT_INDEX`.

Tests that explicitly check v4-specific behaviour (e.g., `t1700-split-index.sh`)
should be skipped or adapted when v5 is active.

---

## 9. Phase 7: Documentation

### 9.1 Technical Documentation

`Documentation/technical/index-format-v5.adoc`:
- Complete format specification (byte-level, not just intent)
- Endianness assumptions and portability notes
- Locking protocol
- Compaction algorithm
- Generation counter semantics

### 9.2 User-Facing Documentation

Update `Documentation/config/index.adoc`:
```
index.useV5::
    When enabled, use the index v5 format which stores the index
    as a base file plus an incremental delta file. This format
    is optimized for repositories with millions of files where
    index load time is a bottleneck. Defaults to 'false'.
    +
    This option is incompatible with `splitIndex.mode`. When both
    are configured, index v5 takes precedence.

index.v5CompactThreshold::
    The percentage of base entries that may accumulate in the
    delta before a compaction is triggered. Lower values compact
    more frequently (larger writes, smaller reads). Higher values
    compact less frequently (smaller writes, larger reads).
    Defaults to 20.

index.v5DualWrite::
    When index v5 is enabled and this option is true, also write
    a traditional `.git/index` file in v4 format for compatibility
    with older Git versions and third-party tools. Defaults to
    'true'.
```

Update `Documentation/git-update-index.adoc`:
```
--convert-to-v5::
    Convert the current index to v5 format (base + delta).

--convert-from-v5::
    Convert the v5 index back to traditional format and remove
    the v5 files.

--compact-v5::
    Force compaction of the v5 delta into the base file.
```

---

## 10. Patch Series Ordering

The implementation is structured as a sequence of patch series that can
be reviewed and merged incrementally. Each series builds on the previous.

### Series 1: Preparatory Refactoring (§2) — 7 patches

Can be merged independently. No behavioural change.
(`ce_name()` accessor conversion is in Series 8; see §2.1.)

```
01/07  read-cache.c: factor create_from_disk() by version
02/07  read-cache.c: factor write dispatch into choose_write_strategy()
03/07  read-cache.c: decouple validate_cache_entries() from mem_pool
04/07  repo-settings: add index.useV5, v5CompactThreshold, v5DualWrite
05/07  read-cache.c: add GIT_TEST_INDEX_V5 env variable support
06/07  index-v5.h: define on-disk structures (no consumers yet)
07/07  read-cache-ll.h: add struct index_v5_state to index_state
```

### Series 2: V5 Read Path (§3) — 9 patches

```
01/09  index-v5.c: implement base file reading and validation
02/09  index-v5.c: implement delta file reading and validation
03/09  index-v5.c: implement three-pointer merged view construction
04/09  index-v5.c: implement single-threaded cache_entry materialization
05/09  index-v5.c: thread the materialization loop (per-thread mem_pools)
06/09  read-cache.c: integrate v5 read into read_index_from()
07/09  read-cache.c: handle v5 cleanup in release_index()
08/09  t/helper/test-index-v5.c: dump and verify subcommands
09/09  t/t1710-index-v5.sh: basic read path tests
```

### Series 3: V5 Write Path (§4) — 10 patches

```
01/10  read-cache.c: propagate ce->index in replace_index_entry()
02/10  index-v5-write.c: implement v5_disk_entry serialization
03/10  index-v5-write.c: implement v5_entry_changed() comparison
04/10  index-v5-write.c: implement racy-clean smudge (after lock, before diff)
05/10  index-v5-write.c: implement delta production (classify + bitmap)
06/10  index-v5-write.c: implement delta file writing
07/10  read-cache.c: integrate v5 write into write_locked_index()
08/10  index-v5-write.c: implement dual-write mode
09/10  t/t1710-index-v5.sh: write path tests (add, rm, status, racy)
10/10  t/t1710-index-v5.sh: dual-write and v4 compatibility tests
```

### Series 4: Compaction (§5) — ~5 patches

```
01/05  index-v5-compact.c: implement base file writing
02/05  index-v5-compact.c: implement extension serialization
03/05  index-v5-compact.c: implement compaction trigger and dispatch
04/05  builtin/update-index.c: --convert-to-v5, --convert-from-v5, --compact-v5
05/05  t/t1710-index-v5.sh: compaction and conversion tests
```

### Series 5: Compatibility and Integration (§7, §8) — ~5 patches

```
01/05  t/t1711-index-v5-compat.sh: sparse-checkout + v5 tests
02/05  t/t1711-index-v5-compat.sh: fsmonitor + v5 tests
03/05  t/t1711-index-v5-compat.sh: conflict / merge + v5 tests
04/05  Documentation/technical/index-format-v5.adoc: format spec
05/05  Documentation/config/index.adoc, git-update-index.adoc: user docs
```

### Series 6: Pre-Built Hash Table — ~4 patches

```
01/04  index-v5-hash.c: implement hash table construction
02/04  index-v5-hash.c: integrate into compaction write path
03/04  name-hash.c: use pre-built table in lazy_init_name_hash()
04/04  t/t1710-index-v5.sh: hash table tests
```

### Series 7: Performance and Zero-Copy (future) — ~18 patches

This is the future Phase 2 described in §3.3: introduce `ce_name()`
accessors (§2.1), change the accessor model so that `istate->cache[]`
points directly into the mmap without materializing `cache_entry`
wrappers. This is the path from ~10ms to ~6ms.

```
01/18  read-cache-ll.h: introduce ce_name() accessor macro
02/18  read-cache.c: convert ce->name to ce_name(ce)
03/18  unpack-trees.c: convert ce->name to ce_name(ce)
04/18  name-hash.c: convert ce->name to ce_name(ce)
05/18  preload-index.c, sparse-index.c: convert ce->name
06/18  builtin/*.c: convert ce->name to ce_name(ce) (part 1)
07/18  builtin/*.c: convert ce->name to ce_name(ce) (part 2)
08/18  remaining *.c: convert ce->name to ce_name(ce)
09/18  read-cache-ll.h: change ce_name() to take (istate, ce)
10/18  read-cache.c: convert ce_name(istate, ce) callsites
11/18  unpack-trees.c: convert ce_name(istate, ce) callsites
12/18  builtin/*.c: convert ce_name(istate, ce) callsites (part 1)
13/18  builtin/*.c: convert ce_name(istate, ce) callsites (part 2)
14/18  remaining: convert ce_name(istate, ce) callsites
15/18  index-v5.c: point istate->cache[] into mmap (zero-copy)
16/18  index-v5.c: handle ce_flags COW for in-memory flags
17/18  t/t1710-index-v5.sh: zero-copy specific tests
18/18  t/perf/p0006-index-v5.sh: benchmark zero-copy vs materialized
```

### Total: ~58 patches across 7 series (minimum viable v5: Series 1–5, ~36 patches)

---

## 11. Risk Register

### 11.1 Portability: Native Endian Format

**Risk**: The v5 base file uses native endian. An index written on a
big-endian machine cannot be read on a little-endian machine.

**Mitigation**: The index is a local working-tree cache. It is never
transferred between machines (unlike packfiles or commit objects). The
generation counter detects stale files. If someone copies `.git` between
architectures, `git update-index --convert-from-v5` + `--convert-to-v5`
re-creates the index.

**Residual risk**: Low. Note: unlike the commit-graph (which uses
network byte order for portability), the v5 index is explicitly
architecture-specific. This is acceptable because the index is never
transferred between machines — it is a local working-tree cache.

### 11.2 Disk Space: ~2× Larger Base

**Risk**: The v5 base is ~498MB for 3M entries vs ~263MB for v4. With
`index.v5DualWrite = true` (default), both files exist on disk: ~761MB
total vs ~263MB for v4-only. This nearly triples the `.git` directory
disk usage attributable to the index.

**Mitigation**:
- Normal mutations write only the delta (tiny), not the base
- Compaction amortizes the base write cost
- `index.v5DualWrite = false` avoids having both v4 and v5 on disk
  (reduces to ~498MB, still ~1.9× v4)
- The base can be compressed (future: zstd compression of the name
  table, which is the largest component at ~231MB)

**Residual risk**: Medium. Users may complain about disk usage. Document
the tradeoff clearly.

### 11.3 Complexity: Two-File Format

**Risk**: Two files (base + delta) increase the failure modes compared
to a single `.git/index` file. Crashes between writing the two files,
file system corruption, etc.

**Mitigation**:
- Generation counter ensures consistency (stale delta is ignored)
- Compaction atomically replaces both files under the delta lock
- Crash between rename of base and rename of delta → stale delta is
  ignored, new base is complete and correct
- The existing lockfile protocol handles crash cleanup
- `GIT_TEST_INDEX_V5` CI job exercises failure paths

**Residual risk**: Medium. Carefully test all crash scenarios.

### 11.4 `struct cache_entry` Layout Coupling

**Risk**: Hundreds of callsites access `cache_entry` fields directly
(`ce->name`, `ce->ce_flags`, etc.). Changing the struct layout or
introducing accessors is a massive, error-prone refactor.

**Mitigation**: Phase 1 materializes `cache_entry` wrappers that are
exactly the same struct. No callsite changes needed. The accessor
refactor (Phase 2 / Series 8) is optional and incremental.

**Residual risk**: Low for Phase 1. High for Phase 2 (the zero-copy
refactor touches ~200 callsites).

### 11.5 `validate_cache_entries()` and Tooling

**Risk**: Internal validation checks assume all entries come from a
mem_pool. External tools (IDEs, merge tools) may directly parse
`.git/index` in v4 format.

**Mitigation**:
- `validate_cache_entries()` is updated in prep phase (§2.8)
- Dual-write mode (default) ensures `.git/index` is always present
- Document that v5 is opt-in and does not break existing workflows

**Residual risk**: Low.

### 11.6 fsmonitor Integration

**Risk**: The fsmonitor extension stores a bitmap in the index. With v5,
the bitmap is in the base's extensions section. Delta writes need to
carry an updated bitmap.

**Mitigation**: The delta extensions section can carry a full fsmonitor
replacement bitmap. Alternatively, the delta can carry a "dirty list"
that is applied on top of the base bitmap at read time. The simpler
approach (full replacement in delta) is recommended for v1.

**Residual risk**: Low. The fsmonitor daemon itself is unaffected.

### 11.7 Worktree Support

**Risk**: Multiple worktrees share `.git` but have separate index files.
Each worktree needs its own v5 base + delta pair.

**Mitigation**: The v5 file paths are derived from the worktree-specific
git directory (same as the current `.git/index` path). For linked
worktrees, the files would be in `.git/worktrees/<name>/index-v5-base`
and `.git/worktrees/<name>/index-v5-delta`.

**Residual risk**: Low. Follows existing worktree index isolation.

### 11.8 Alternates and Submodules

**Risk**: Submodules have their own `.git/index`. Each needs its own
v5 base + delta pair.

**Mitigation**: Each submodule has its own v5 files in its own `.git`
directory. No cross-repository coordination is needed.

**Residual risk**: Low.

### 11.9 Racy Timestamps

**Risk**: The v4 index has a mechanism for detecting "racily clean"
entries (entries whose mtime matches the index file's mtime). The v5
delta write must preserve this mechanism.

**Mitigation**: The delta file's mtime serves the same role as the v4
index's mtime. The v5 write path runs the same racy-clean predicate and
smudge routine as v4 (`!ce_uptodate(ce) && is_racy_timestamp(...)`
followed by `ce_smudge_racily_clean_entry()`), preserving semantics.

**Residual risk**: Low. The mechanism is well-understood.

### 11.10 `git fsck` and Index Validation

**Risk**: `git fsck` validates the index via `read_index()`. With v5,
it needs to handle the two-file format. There is no `fsck` specific to
v5 internal consistency (e.g., sorted order, valid name_offsets,
consistent generation counters).

**Mitigation**: `git fsck` calls `repo_read_index()`, which will use
the v5 read path when v5 is active. The CRC32C check catches
corruption. Sorted order is validated by `verify_index()` (same as v4).
Internal consistency (name_offset bounds, generation match) is checked
during the read path. No `fsck`-specific changes needed for Phase 1.

For deeper validation, `test-index-v5 verify` (§9.1) provides a
standalone consistency checker that can be integrated into `fsck` later.

**Residual risk**: Low.

### 11.11 `index.skipHash` Interaction

**Risk**: `index.skipHash` (introduced in v2.40) skips the trailing
checksum verification on read. v5 uses CRC32C instead of SHA-1/SHA-256.

**Mitigation**: When `index.skipHash = true`, skip CRC32C verification
on read (same semantics: skip verification cost, not data). The CRC32C
is always written. This matches v4 behavior where `index.skipHash`
writes a zero checksum.

**Residual risk**: Low.

### 11.12 Interaction with `git stash` and Other Multi-Index Commands

**Risk**: Some commands (stash, difftool) create temporary index files
via `GIT_INDEX_FILE`. These should not use v5.

**Mitigation**: v5 is enabled only for canonical index path operations
(`path == repo->index_file`). Any alternate index path (inside or outside
`.git/`) uses v4 (§8.4). Commands like `git stash`/`git difftool` use
non-canonical temporary indexes, so they automatically stay on v4. The
`alternate_index_output` path in `write_locked_index()` also bypasses v5.

**Residual risk**: Low.

---

## 12. Success Criteria

### Phase 1 (Series 1–5: Minimum Viable v5)

**Performance targets** (3M entries, Apple Silicon M-series, 8 P-cores):

| Metric | v4 baseline | Phase 1 target | Method |
|--------|-----------|----------------|--------|
| Warm read | ~100ms | ≤ 15ms | `t/perf/p0006-index-v5.sh` |
| Cold read | 300–500ms | ≤ 200ms | Clear page cache, measure |
| `git add` 1 file (write) | ~200ms | ≤ 10ms (v5 only) | perf test |
| `git status` write-back | ~200ms | ≤ 10ms (v5 only) | perf test |
| Memory (RSS per process) | ~600MB | ≤ 1.2GB | `/usr/bin/time -l` |

"v5 only" means `index.v5DualWrite = false`. With dual-write, the v4
rewrite adds ~200ms to the write path — this is expected and documented.

**Memory accounting** (3M entries, peak during materialization):
- Base mmap (shared via page cache): ~498MB virtual, shared physical
- Delta mmap: ~170KB (typical)
- Merge descriptor array (transient): ~72MB (24 bytes × 3M entries)
- Materialized cache_entries (mem_pools): ~564MB
- `istate->cache[]` pointer array: ~24MB
- **Peak RSS**: ~1.16GB (base mmap pages + heap)

This is ~2× v4's ~600MB. The excess comes from simultaneously holding
the mmap (for reading during materialization) and the materialized
entries (for the rest of the process lifetime). The mmap pages are
shared across concurrent processes via the kernel page cache, so the
marginal cost of the second `git status` is only the heap (~660MB).

The merge descriptor array (~72MB) is freed after materialization.
If memory pressure is a concern, the merge and materialization can be
fused into a single pass (losing the clean thread-boundary separation
but eliminating the 72MB intermediate). This is an implementation-time
optimization, not a format change.

**Correctness targets**:
- Full test suite passes with `GIT_TEST_INDEX_V5=1`
- All crash/corruption tests (§9.3) pass
- `git fsck` reports no errors on repos with v5 index
- Round-trip test: v4→v5→read→compare produces identical entry data

### Phase 2 (Series 8: Zero-Copy)

| Metric | Phase 1 | Phase 2 target |
|--------|---------|----------------|
| Warm read | ≤ 15ms | ≤ 7ms |
| Cold read | ≤ 200ms | ≤ 100ms |
| Memory (RSS per process) | ≤ 1.2GB | ≤ 150MB (shared mmap) |

Phase 2 success requires the `ce_name(istate, ce)` accessor conversion
(~200 callsites) to be complete. Memory savings come from eliminating
per-entry heap allocation; multiple processes share the base mmap's
physical pages.

---

## Appendix A: File-by-File Change Summary

| File | Series | Changes |
|------|--------|---------|
| `read-cache-ll.h` | 1, 2, 3 | `struct index_v5_state *v5` in `index_state`; `CE_MMAP_RESIDENT` flag |
| `read-cache.c` | 1, 2, 3 | v5 read/write dispatch; `validate_cache_entries()` update; `replace_index_entry()` propagation |
| `index-v5.h` | 1, 2, 3, 4, 5, 6 | On-disk structs; `index_v5_state`; API declarations |
| `index-v5.c` | 2 | Read path: mmap, validate, three-pointer merge, threaded materialize |
| `index-v5-write.c` | 3 | Write path: racy smudge, delta production, serialization |
| `index-v5-compact.c` | 4 | Compaction: merge delta into base |
| `index-v5-hash.c` | 6 | Pre-built hash table |
| `name-hash.c` | 6 | Pre-built table integration |
| `split-index.c` | 5 | v5 mutual exclusion check |
| `sparse-index.c` | 5 | v5 compatibility notes |
| `repo-settings.c` | 1 | New config options |
| `repo-settings.h` | 1 | New settings fields |
| `repository.c` | 2 | v5 path construction |
| `builtin/update-index.c` | 4 | `--convert-to-v5`, `--convert-from-v5`, `--compact-v5` |

| `Makefile` | 2, 3, 4, 6 | New source files, test helpers |
| `t/helper/test-index-v5.c` | 2 | Dump/verify test helper |
| `t/t1710-index-v5.sh` | 2, 3, 4, 5 | Main test suite |
| `t/t1711-index-v5-compat.sh` | 5 | Compatibility tests |

| `t/perf/p0006-index-v5.sh` | 8 | Performance benchmarks |
| `Documentation/technical/index-format-v5.adoc` | 5 | Format spec |
| `Documentation/config/index.adoc` | 1, 5 | Config docs |
| `Documentation/git-update-index.adoc` | 4 | Command docs |

## Appendix B: Key Design Decisions

| Decision | Choice | Rationale |
|----------|--------|-----------|
| Endianness | Native | Eliminates all byte-swapping; index is local-only |
| Entry stride | Fixed 88 bytes | Enables O(1) entry access, sequential prefetch |
| Name storage | Separate table, uncompressed | Dense entry array for stat scans; no serial decode dependency |
| OID field | Always 32 bytes (GIT_MAX_RAWSZ) | SHA-256 ready without format change |
| Delta format | Separated arrays (indices + entries) + flat bitmap | O(1) deletion check, O(N+R+A) three-pointer merge |
| Change tracking | Reuse `ce->index`, propagate on replace | No new fields; O(N) bitmap-based delta detection |
| Racy timestamps | Smudge after lock + freshness check, before delta diff | Natural fallthrough to `v5_entry_changed()`; dual-write consistent; safe against stale base |
| Read threading | Per-thread mem_pools, embarrassingly parallel | ~10ms for 3M entries on 8 cores; no serial dependency |
| Hash table | Open addressing, uint32 slots | Minimal overhead; 0xFFFFFFFF sentinel; mmap-friendly |
| Compaction trigger | Configurable percentage (default 20%) | Balances write amplification vs read overhead |
| Phase 1 read path | Materialize `cache_entry` wrappers | Zero source changes to callers; ~3–4× faster than v4 |
| Phase 2 read path | Zero-copy with accessor macros | Maximum performance; large refactor; future work |
| Compatibility | Dual-write v4 by default | No breakage for older tools |
| Split-index | Mutually exclusive with v5 | v5 subsumes split-index benefits |
| Sparse-index | Orthogonal to v5 | Benefits compound |

## Appendix C: Estimated Effort

| Series | Patches | Estimated effort | Dependencies |
|--------|---------|-----------------|--------------|
| 1: Prep refactoring | 7 | 1–2 weeks | None |
| 2: V5 read path | 9 | 2–3 weeks | Series 1 |
| 3: V5 write path | 10 | 2–3 weeks | Series 2 |
| 4: Compaction | 5 | 1–2 weeks | Series 3 |
| 5: Compat & docs | 5 | 1 week | Series 4 |
| 6: Hash table | 4 | 1 week | Series 4 |
| 7: Zero-copy | 18 | 4–6 weeks | Series 5 |
| **Total** | **~58** | **~12–18 weeks** | |

Series 1–5 constitute a **minimum viable v5** (~36 patches, ~7–11
weeks). Series 6–7 are optimizations that can ship later.

The `ce_name()` accessor conversion is in Series 7 (not in prep)
because it is only needed for the zero-copy path. This keeps the
minimum viable v5 to ~36 patches.