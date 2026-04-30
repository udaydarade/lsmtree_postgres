# LSM Tree Index — Instructions

This project implements a Log-Structured Merge (LSM) tree as a native
PostgreSQL index access method, built directly inside the PostgreSQL source
tree alongside the existing `nbtree` implementation. Each LSM level is backed
by a real internal B-tree, making all writes go to a small fast L0 level that
is periodically compacted downward, reducing write amplification compared to a
standard B-tree index.

**Current status: Phase 1 complete** (scaffold, AM registration, build system,
SQL registration). See `TODO.md` for remaining phases.

---

## File Layout

```
postgresql/
├── src/
│   ├── backend/access/lsmtree/    ← all .c source files live here
│   │   ├── lsmtree.c              (AM handler, build, cost estimation)
│   │   ├── lsminsert.c            (write path, tombstones, compaction trigger)
│   │   ├── lsmscan.c              (multi-level scan, tombstone filtering)
│   │   ├── lsmcompact.c           (merge two B-tree levels)
│   │   ├── lsmbloom.c             (bloom filters — bonus)
│   │   ├── lsmbgworker.c          (background compaction worker — bonus)
│   │   ├── lsmutils.c             (meta-page I/O, level relation management)
│   │   ├── Makefile
│   │   └── sql/
│   │       └── lsm--1.0.sql       (SQL registration: CREATE ACCESS METHOD etc.)
│   └── include/access/
│       └── lsmtree.h              ← header file lives here (not in lsmtree/)
```

---

## Part 1 — Building

### 1. Add lsmtree to the PostgreSQL build system

Open `src/backend/access/Makefile` and add `lsmtree` to the `SUBDIRS` list:

```makefile
SUBDIRS = brin gin gist hash heap index lsmtree nbtree spgist tablesample transam
```

### 2. Verify the lsmtree Makefile

`src/backend/access/lsmtree/Makefile` must contain:

```makefile
subdir        = src/backend/access/lsmtree
top_builddir  = ../../../..
include $(top_builddir)/src/Makefile.global

OBJS = \
    lsmtree.o   \
    lsminsert.o \
    lsmscan.o   \
    lsmcompact.o \
    lsmbloom.o  \
    lsmbgworker.o \
    lsmutils.o

include $(top_srcdir)/src/backend/common.mk
```

### 3. Build PostgreSQL (includes lsmtree)

Run from the PostgreSQL source root:

```bash
./configure --prefix=/usr/local/pgsql   # skip if already configured
make -j$(nproc)
make install
```

To build only the lsmtree directory during development:

```bash
make -C src/backend/access/lsmtree
make install
```

---

## Part 2 — Configuration

### 1. Enable the background worker

The background compaction worker must be loaded at server start.
Add this line to `postgresql.conf`:

```
shared_preload_libraries = 'lsmtree'
```

Find your `postgresql.conf` with:

```bash
psql -U postgres -c "SHOW config_file;"
```

### 2. Restart PostgreSQL

```bash
pg_ctl restart -D /path/to/your/data/directory
```

Verify the server started cleanly:

```bash
psql -U postgres -c "SELECT version();"
```

---

## Part 3 — Registering the Access Method

This only needs to be done once per database. Run the SQL registration file:

```bash
psql -U postgres -d your_database \
    -f src/backend/access/lsmtree/sql/lsm--1.0.sql
```

Expected output:

```
CREATE FUNCTION
CREATE ACCESS METHOD
CREATE OPERATOR CLASS
...
NOTICE:  LSM access method registered and tested successfully
```

If you see that NOTICE, the access method is registered and the basic
self-test passed.

---

## Part 4 — Using the LSM Index

### Creating an index

The syntax is identical to a standard B-tree index. Replace `USING btree`
with `USING lsm`:

```sql
-- On an integer column
CREATE INDEX idx_name ON my_table USING lsm (column_name);

-- On a text column
CREATE INDEX idx_name ON my_table USING lsm (column_name);

-- Multi-column
CREATE INDEX idx_name ON my_table USING lsm (col1, col2);
```

Supported column types out of the box: `int4`, `int8`, `float8`, `text`,
`timestamp`. These match the operator classes registered in `lsm--1.0.sql`.

### Inserting data

No special syntax. Use standard SQL. Writes always go to L0 and compact
downward automatically:

```sql
INSERT INTO my_table (id, value) VALUES (1, 'hello');

-- Bulk insert (triggers compaction automatically as L0 fills)
INSERT INTO my_table SELECT g, md5(g::text)
FROM generate_series(1, 1000000) g;
```

### Querying

No special syntax. The planner uses the LSM index automatically when it
is the most efficient path:

```sql
-- Point lookup
SELECT * FROM my_table WHERE id = 42;

-- Range scan
SELECT * FROM my_table WHERE id BETWEEN 1000 AND 2000 ORDER BY id;
```

### Deleting

Standard SQL. Internally, a DELETE writes a tombstone into L0 rather than
immediately removing the key. The tombstone is physically eliminated during
the next compaction:

```sql
DELETE FROM my_table WHERE id = 42;
```

### Triggering compaction manually

```sql
-- Force a full compaction of all levels right now
SELECT pg_lsm_force_compact('idx_name'::regclass);
```

### Inspecting index internals

```sql
-- See how many entries are at each level, fill ratio, bloom filter status
SELECT level, num_entries, max_entries, fill_ratio,
       bloom_enabled, bloom_fpr_pct
FROM pg_lsm_index_stats
WHERE index_name = 'idx_name'
ORDER BY level;
```

Example output:

```
 level | num_entries | max_entries | fill_ratio | bloom_enabled | bloom_fpr_pct
-------+-------------+-------------+------------+---------------+---------------
     0 |         423 |        1000 |      0.423 | t             |          0.82
     1 |       10000 |       10000 |      1.000 | t             |          0.81
     2 |      100000 |      100000 |      1.000 | t             |          0.80
```

### VACUUM

Works identically to a standard table. VACUUM triggers a full compaction,
physically removing all tombstones:

```sql
VACUUM my_table;
-- or
VACUUM ANALYZE my_table;
```

---

## Part 5 — Running the Performance Benchmark

This compares the LSM index against a standard B-tree on write-heavy workloads.

### Quick benchmark (included script)

```bash
psql -U postgres -d your_database \
    -f src/backend/access/lsmtree/sql/write_benchmark.sql \
    2>&1 | tee benchmark_results.txt
```

The script tests (with `\timing on` so every statement prints its wall time):

| Test | What it measures |
|---|---|
| Bulk INSERT 1M rows | Raw write throughput with index maintained |
| Point query | Single-row lookup latency (LSM vs B-tree) |
| Range scan 10k rows | Sequential read across 10,000 rows |
| Random UPDATE 10k rows | Write amplification under random updates |
| DELETE 10k rows | Delete performance (tombstone vs immediate) |
| Query after compaction | Read latency benefit of a fully compacted LSM |

### Manual one-off comparison

```sql
\timing on

-- Create both tables
CREATE TABLE t_lsm   (id bigint, payload text);
CREATE TABLE t_btree (id bigint, payload text);
CREATE INDEX ON t_lsm   USING lsm   (id);
CREATE INDEX ON t_btree USING btree (id);

-- Insert 500k rows into each and compare the timing output
INSERT INTO t_lsm   SELECT g, md5(g::text) FROM generate_series(1,500000) g;
INSERT INTO t_btree SELECT g, md5(g::text) FROM generate_series(1,500000) g;

-- Point query comparison
EXPLAIN (ANALYZE, BUFFERS) SELECT * FROM t_lsm   WHERE id = 250000;
EXPLAIN (ANALYZE, BUFFERS) SELECT * FROM t_btree WHERE id = 250000;

-- Cleanup
DROP TABLE t_lsm, t_btree CASCADE;
```

---

## Part 6 — Tuning Parameters

These constants are in `src/include/access/lsmtree.h`. Changing them requires
a full rebuild and restart:

| Constant | Default | Effect |
|---|---|---|
| `LSM_L0_MAX_ENTRIES` | 1000 | Rows in L0 before compaction fires. Lower = more frequent compaction, better read performance. Higher = faster writes, more read amplification. |
| `LSM_SIZE_RATIO` | 10 | Each level is this many times larger than the level above. Higher ratio = fewer levels, more data per compaction. |
| `LSM_MAX_LEVELS` | 7 | Maximum depth of the level hierarchy. |
| `LSM_BLOOM_BITS_PER_KEY` | 10 | Bloom filter size. Higher = lower false-positive rate, more memory. |
| `LSM_BLOOM_NUM_HASHES` | 7 | Number of hash functions per bloom filter. |

After changing any constant:

```bash
make -C src/backend/access/lsmtree
make install
pg_ctl restart -D /path/to/data
```

---

## Quick Reference

```sql
-- Register (once per database)
\i src/backend/access/lsmtree/sql/lsm--1.0.sql

-- Create index
CREATE INDEX idx ON my_table USING lsm (id);

-- Normal queries — no special syntax
SELECT * FROM my_table WHERE id = 42;
SELECT * FROM my_table WHERE id BETWEEN 1 AND 100 ORDER BY id;
INSERT INTO my_table VALUES (...);
DELETE FROM my_table WHERE id = 42;

-- LSM-specific operations
SELECT pg_lsm_force_compact('idx'::regclass);
SELECT * FROM pg_lsm_index_stats WHERE index_name = 'idx';
```