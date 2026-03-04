# Index v5: Open Items

## Design Decisions Needed

### 1. Merge/Materialize Fusion vs. Separation

The read path separates the three-pointer merge (single-threaded, ~2ms)
from materialization (multi-threaded, ~10ms) using a 72MB intermediate
descriptor array (`struct v5_merge_entry`, 24 bytes × 3M entries). This
is clean and correct but costs ~72MB of transient peak memory.

Fusing the two steps would eliminate that cost but requires partitioning
the addition merge points across threads — additions are interleaved
with base entries by name order, so thread boundaries must align with
addition insertion points.

The on-disk format is the same either way. This is an implementation-time
decision that can be deferred to benchmarking during Series 2.

### 2. Upstream Review Cycle

Appendix C estimates ~14–21 weeks of coding for all 8 series. For
upstream git, the mailing list review cycle is typically 2–3× coding
time for changes of this scope (64 patches touching core index code).

Consider:
- Submitting Series 1 (prep, 7 patches) early to start review while
  Series 2–3 are developed.
- Scoping a "minimum viable submission" (Series 1–3: read + write,
  ~26 patches) that demonstrates the format and perf benefit without
  compaction or the hash table.
- The prep patches (Series 1) carry no behavioral change and are the
  lowest-risk way to build reviewer familiarity with the direction.
