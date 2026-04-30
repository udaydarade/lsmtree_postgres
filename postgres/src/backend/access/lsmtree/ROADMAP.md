# LSM Tree in PostgreSQL — Project Roadmap

## Architecture Overview

```
PostgreSQL AM Interface (looks like a B-Tree to the planner)
        │
        ▼
┌─────────────────────────────────────────────────────┐
│                  LSM Meta-Index                      │
│  (manages level routing, compaction triggers,        │
│   bloom filter registry, tombstone tracking)         │
└────────────────────────┬────────────────────────────┘
                         │
        ┌────────────────┼────────────────────┐
        ▼                ▼                    ▼
   [L0 B-Tree]     [L1 B-Tree]   ...   [Ln B-Tree]
   (small/hot)   (10x L0 size)       (10^n x L0)
   fast writes   background merge    cold/large data

Optional per-level Bloom Filters → skip levels on reads
Background Worker → async compaction (bonus)
```

## Phase Breakdown

### Phase 1 – Scaffold & AM Registration (Week 1)
- [ ] Create `src/backend/access/lsmtree/` directory
- [ ] Write `lsmtree.h` — all structs, constants, function prototypes
- [ ] Write `lsmtree.c` — AM handler (`lsmhandler`), `lsmbuild`, `lsmbuildempty`
- [ ] Add `Makefile` entry; register AM via SQL (`CREATE ACCESS METHOD lsm ...`)
- [ ] `CREATE INDEX USING lsm` should work (no-op insert/scan for now)

### Phase 2 – Write Path (Week 1–2)
- [ ] Write `lsminsert.c`
  - Insert into L0's internal B-tree using `btinsert`
  - Maintain per-level entry counts in the meta-page
  - Trigger synchronous compaction when L0 exceeds `LSM_L0_MAX_ENTRIES`
- [ ] Write `lsmcompact.c`
  - `lsm_compact_levels(index, src, dst)`: merge two B-trees
  - Full scan of src B-tree → insert each key into dst B-tree
  - Handle tombstones (DELETE markers) during merge
  - Drop src after merge completes

### Phase 3 – Read Path (Week 2)
- [ ] Write `lsmscan.c`
  - `lsmbeginscan` — open a scan descriptor per level
  - `lsmgettuple` — check L0 first, then L1 ... Ln
  - Handle tombstones: suppress keys that have been deleted
  - Return the first (most recent) live match across levels

### Phase 4 – Delete / Vacuum (Week 3)
- [ ] Implement DELETE as tombstone insertion in L0
- [ ] `lsmbulkdelete` — insert tombstones during VACUUM pass
- [ ] `lsmvacuumcleanup` — trigger compaction to physically remove tombstones

### Phase 5 – Bonus: Bloom Filters (Week 3)
- [ ] Write `lsmbloom.c`
  - Fixed-size bit array per level, stored in the meta-page extension
  - k = 7 hash functions (derived from two base hashes, Kirsch-Mitzenmacher)
  - `lsm_bloom_add(level, key)` — set bits on insert/compact
  - `lsm_bloom_test(level, key)` → false = definitely not in level; skip B-tree scan

### Phase 6 – Bonus: Background Compaction Worker (Week 4)
- [ ] Write `lsmbgworker.c`
  - Register a dynamic background worker on first LSM index creation
  - Worker sleeps; wakes on `pg_lsm_compact` signal or when level fills
  - Performs async compaction; frees the inserting transaction

### Phase 7 – Bonus: Statistics & Monitoring (Week 4)
- [ ] `pg_lsm_stats(index_oid)` — returns level sizes, bloom FPR, compaction count
- [ ] `pg_lsm_force_compact(index_oid)` — manually trigger a full compaction
- [ ] `EXPLAIN` integration — show level scan counts

---

## File Structure

```
src/backend/access/lsmtree/
├── lsmtree.h          ← structs, constants, all prototypes
├── lsmtree.c          ← AM handler, build, cost estimate
├── lsminsert.c        ← insert + compaction trigger
├── lsmscan.c          ← multi-level scan, tombstone filtering
├── lsmcompact.c       ← merge two B-trees, drop old level
├── lsmbloom.c         ← [BONUS] bloom filter implementation
├── lsmbgworker.c      ← [BONUS] background compaction worker
├── lsmutils.c         ← meta-page I/O helpers
└── Makefile

src/include/access/
└── lsmtree.h          ← copied here so other modules can include it

sql/
└── lsm--1.0.sql       ← CREATE ACCESS METHOD + operator class
```

## Key Design Decisions

| Decision | Rationale |
|---|---|
| Each level = a real B-tree relation | Reuse all nbtree logic (locking, WAL, split, vacuum) for free |
| Meta-page at block 0 of LSM index file | Single source of truth; no catalog pollution |
| Synchronous L0→L1 compaction | Simple to implement; async (bgworker) is the bonus |
| Tombstones as special index tuples | Avoids heap access during deletes |
| Bloom filters stored in-memory + meta-page | Fast lookup; persisted across restarts |

## Bonus Mark Targets

| Bonus Feature | Description | Marks |
|---|---|---|
| Bloom Filters | Skip levels on reads; configurable FPR | ★★★ |
| Background Worker | Async compaction, non-blocking inserts | ★★★ |
| Statistics View | `pg_lsm_stats()` monitoring function | ★★ |
| Force Compact SQL | `pg_lsm_force_compact()` | ★ |
| Benchmarks | Write-heavy vs B-tree, read after bulk load | ★★ |
