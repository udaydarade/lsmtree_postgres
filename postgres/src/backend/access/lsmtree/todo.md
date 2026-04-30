Phase 1 is done. Phase 2 and 3 are to be done. 

# Agent Task: Compile, Fix, and Benchmark the LSM Tree PostgreSQL Access Method

## Context

You are working inside a PostgreSQL source tree. An LSM (Log-Structured Merge)
tree index access method has been implemented at:

    src/backend/access/lsmtree/

The header is at:

    src/include/access/lsmtree.h

The files present are:
    lsmtree.c, lsminsert.c, lsmscan.c, lsmcompact.c,
    lsmbloom.c, lsmbgworker.c, lsmutils.c, lsmtree.h

The SQL registration file is at:
    src/backend/access/lsmtree/sql/lsm--1.0.sql

This is NOT a PostgreSQL extension. It is built in-tree, exactly like nbtree
lives at src/backend/access/nbtree/. Do not create .control files. Do not use
CREATE EXTENSION. Do not use PGXS.

---

## Phase 1: Build

### Step 1A — Verify the Makefile

The Makefile at src/backend/access/lsmtree/Makefile must look exactly like:

    subdir = src/backend/access/lsmtree
    top_builddir = ../../../..
    include $(top_builddir)/src/Makefile.global

    OBJS = \
        lsmtree.o \
        lsminsert.o \
        lsmscan.o \
        lsmcompact.o \
        lsmbloom.o \
        lsmbgworker.o \
        lsmutils.o

    include $(top_srcdir)/src/backend/common.mk

If it does not look like this, fix it before proceeding.

### Step 1B — Verify lsmtree is in the access Makefile

Open src/backend/access/Makefile. Confirm that lsmtree appears in the SUBDIRS
list. If it does not, add it alphabetically between the existing entries. The
list should contain an entry like:

    SUBDIRS = brin gin gist hash heap index lsmtree nbtree spgist tablesample transam

### Step 1C — Attempt to compile

Run from the PostgreSQL source root:

    make -C src/backend/access/lsmtree 2>&1 | tee /tmp/lsm_build.log

If this succeeds (exit code 0, no error lines), proceed to Phase 2.

If it fails, go to Step 1D.

### Step 1D — Fix compilation errors iteratively

Read /tmp/lsm_build.log carefully. Fix errors one file at a time, starting
with the first file that errors. After each fix attempt, re-run:

    make -C src/backend/access/lsmtree 2>&1 | tee /tmp/lsm_build.log

Repeat until the build is clean.

Common errors you should know how to fix without asking:

UNDECLARED IDENTIFIER / IMPLICIT FUNCTION:
  - If a function from nbtree internals is undeclared, add the correct include.
    nbtree internal functions (_bt_doinsert etc.) are in:
      src/include/access/nbtree.h  (public)
      src/backend/access/nbtree/nbtree.h  (internal — include with full path
      or copy the needed prototype into lsmtree.h)
  - index_deform_tuple: needs #include "access/itup.h"
  - IndexGetRelation: needs #include "catalog/index.h"
  - table_open / table_close: needs #include "access/tableam.h"
  - GetSysCacheOid1: needs #include "utils/syscache.h"
  - index_getprocid: needs #include "utils/rel.h" or "catalog/pg_index.h"

TYPE ERRORS on btinsert / _bt_doinsert signature:
  - Signature varies by PostgreSQL version. Read the actual declaration in
    src/include/access/nbtree.h for your version and match it exactly.
  - _bt_doinsert may be declared in the internal header at
    src/backend/access/nbtree/nbtree.h — use that if needed.

index_create() signature mismatch:
  - This varies significantly across PostgreSQL versions (13, 14, 15, 16, 17).
  - Run: grep -n "extern Oid index_create" src/include/catalog/index.h
  - Read the exact parameter list and match lsmutils.c to it exactly.
  - The flags parameter changed across versions. Check what flags exist:
    grep "INDEX_CREATE_" src/include/catalog/index.h

BUFFER_LOCK_SHARE / BUFFER_LOCK_EXCLUSIVE not found:
  - Add #include "storage/bufmgr.h"

LsmMetaPage / LsmState not found in a .c file:
  - Add #include "access/lsmtree.h"

### Step 1E — Full build after lsmtree compiles

Once the lsmtree directory compiles cleanly, do a full build to make sure
nothing else broke:

    make -j$(nproc) 2>&1 | tail -20

Then install:

    make install

---

## Phase 2: Register and smoke-test

### Step 2A — Configure shared_preload_libraries

Find postgresql.conf:

    psql -U postgres -c "SHOW config_file;"

Edit it and ensure this line exists (create or append):

    shared_preload_libraries = 'lsmtree'

### Step 2B — Restart PostgreSQL

    pg_ctl restart -D $(psql -U postgres -t -c "SHOW data_directory;")

Wait 3 seconds then verify it is running:

    psql -U postgres -c "SELECT version();"

If it fails to start, check the PostgreSQL log immediately:

    tail -50 $(psql -U postgres -t -c "SHOW log_directory;" 2>/dev/null || echo "/tmp")/postgresql*.log

A crash on startup almost always means either:
  - The background worker registration in _PG_init has a bug
  - shared memory size request is wrong
Fix the C code, rebuild, reinstall, and retry.

### Step 2C — Create a test database and register the access method

    createdb -U postgres lsm_test
    psql -U postgres -d lsm_test -f src/backend/access/lsmtree/sql/lsm--1.0.sql

Expected output should include:
    CREATE ACCESS METHOD
    NOTICE:  LSM access method registered and tested successfully

If the NOTICE does not appear or there is an ERROR, fix the SQL file or the
underlying C function it calls before proceeding.

### Step 2D — Correctness smoke test

Run this exact SQL and verify every expected result:

    psql -U postgres -d lsm_test << 'EOF'
    -- Basic create
    CREATE TABLE smoke (k int, v text);
    CREATE INDEX smoke_idx ON smoke USING lsm (k);

    -- Insert
    INSERT INTO smoke VALUES (1,'a'),(2,'b'),(3,'c'),(10,'j'),(100,'z');

    -- Point lookup
    SELECT k, v FROM smoke WHERE k = 2;
    -- EXPECTED: one row: 2 | b

    -- Range scan
    SELECT k FROM smoke WHERE k BETWEEN 1 AND 5 ORDER BY k;
    -- EXPECTED: three rows: 1, 2, 3

    -- Delete (tombstone)
    DELETE FROM smoke WHERE k = 2;
    SELECT count(*) FROM smoke WHERE k = 2;
    -- EXPECTED: 0

    -- Update = delete + insert
    UPDATE smoke SET v = 'aaa' WHERE k = 1;
    SELECT v FROM smoke WHERE k = 1;
    -- EXPECTED: aaa

    -- Deleted key still absent after update
    SELECT count(*) FROM smoke WHERE k = 2;
    -- EXPECTED: 0

    -- Vacuum triggers compaction
    VACUUM smoke;

    -- Still absent after vacuum
    SELECT count(*) FROM smoke WHERE k = 2;
    -- EXPECTED: 0

    -- Stats view
    SELECT level, num_entries, bloom_enabled
        FROM pg_lsm_index_stats
        WHERE index_name = 'smoke_idx';
    -- EXPECTED: at least one row

    -- Force compact
    SELECT pg_lsm_force_compact('smoke_idx'::regclass);
    -- EXPECTED: no error

    DROP TABLE smoke CASCADE;
    EOF

If any result does not match the EXPECTED comment, stop and diagnose before
continuing. The most common failures at this stage and their causes:

WRONG ROW COUNT after DELETE:
  - Tombstone flag is not being preserved on disk.
  - Check that lsm_do_insert uses _bt_doinsert (not btinsert) for tombstones.
  - Check that lsm_is_tombstone correctly reads LSM_TOMB_FLAG from t_info.

WRONG ORDER in range scan:
  - lsm_scan_next is still comparing TIDs instead of index keys.
  - Check that lsm_compare_level_tuples is implemented and called.

ERROR on pg_lsm_index_stats:
  - The pg_lsm_stats C function is not implemented or crashes.
  - Check lsmtree.c for the PG_FUNCTION_INFO_V1(pg_lsm_stats) implementation.

CRASH on VACUUM:
  - lsmvacuumcleanup or lsm_full_compact has a null pointer.
  - Check that all level_rels are non-NULL before dereferencing.

---

## Phase 3: Performance benchmark

Only proceed here once Phase 2 passes completely.

### Step 3A — Create the benchmark database

    createdb -U postgres lsm_bench
    psql -U postgres -d lsm_bench -f src/backend/access/lsmtree/sql/lsm--1.0.sql

### Step 3B — Create the benchmark script

Create a file at /tmp/bench.sql with this exact content:

    \timing on

    -- ================================================================
    -- Setup
    -- ================================================================
    DROP TABLE IF EXISTS bench_lsm   CASCADE;
    DROP TABLE IF EXISTS bench_btree CASCADE;

    CREATE TABLE bench_lsm   (id bigint, payload text);
    CREATE TABLE bench_btree (id bigint, payload text);

    -- Pre-generate 1 million rows into a temp table
    -- so both indexes use identical data
    CREATE TEMP TABLE bench_data AS
        SELECT g AS id, md5(g::text) AS payload
        FROM generate_series(1, 1000000) g;

    -- ================================================================
    -- TEST 1: Bulk INSERT with index maintained during load
    -- ================================================================
    \echo ''
    \echo '=== TEST 1: Bulk INSERT (1M rows) ==='

    CREATE INDEX idx_lsm ON bench_lsm USING lsm (id);
    \echo 'LSM: creating index then inserting'
    INSERT INTO bench_lsm SELECT * FROM bench_data;

    CREATE INDEX idx_btree ON bench_btree USING btree (id);
    \echo 'BTREE: creating index then inserting'
    INSERT INTO bench_btree SELECT * FROM bench_data;

    -- ================================================================
    -- TEST 2: Point query latency
    -- ================================================================
    \echo ''
    \echo '=== TEST 2: Point query (single row lookup) ==='

    \echo 'LSM point query:'
    EXPLAIN (ANALYZE, BUFFERS, FORMAT TEXT)
        SELECT * FROM bench_lsm WHERE id = 500000;

    \echo 'BTREE point query:'
    EXPLAIN (ANALYZE, BUFFERS, FORMAT TEXT)
        SELECT * FROM bench_btree WHERE id = 500000;

    -- ================================================================
    -- TEST 3: Range scan
    -- ================================================================
    \echo ''
    \echo '=== TEST 3: Range scan (10,000 rows) ==='

    \echo 'LSM range scan:'
    EXPLAIN (ANALYZE, BUFFERS, FORMAT TEXT)
        SELECT count(*) FROM bench_lsm
        WHERE id BETWEEN 100000 AND 110000;

    \echo 'BTREE range scan:'
    EXPLAIN (ANALYZE, BUFFERS, FORMAT TEXT)
        SELECT count(*) FROM bench_btree
        WHERE id BETWEEN 100000 AND 110000;

    -- ================================================================
    -- TEST 4: Random UPDATE (write amplification test)
    -- ================================================================
    \echo ''
    \echo '=== TEST 4: Random UPDATE (10,000 rows) ==='

    \echo 'LSM random update:'
    UPDATE bench_lsm
        SET payload = md5(id::text || 'updated')
        WHERE id IN (
            SELECT (random() * 1000000)::bigint
            FROM generate_series(1, 10000)
        );

    \echo 'BTREE random update:'
    UPDATE bench_btree
        SET payload = md5(id::text || 'updated')
        WHERE id IN (
            SELECT (random() * 1000000)::bigint
            FROM generate_series(1, 10000)
        );

    -- ================================================================
    -- TEST 5: Sequential INSERT (pure write throughput, no index first)
    -- ================================================================
    \echo ''
    \echo '=== TEST 5: Sequential insert into pre-indexed table (10k rows) ==='

    \echo 'LSM sequential inserts:'
    INSERT INTO bench_lsm
        SELECT g + 1000000, md5(g::text)
        FROM generate_series(1, 10000) g;

    \echo 'BTREE sequential inserts:'
    INSERT INTO bench_btree
        SELECT g + 1000000, md5(g::text)
        FROM generate_series(1, 10000) g;

    -- ================================================================
    -- TEST 6: DELETE performance (tombstones vs immediate removal)
    -- ================================================================
    \echo ''
    \echo '=== TEST 6: DELETE 10,000 rows ==='

    \echo 'LSM delete:'
    DELETE FROM bench_lsm
        WHERE id IN (
            SELECT (random() * 1000000)::bigint
            FROM generate_series(1, 10000)
        );

    \echo 'BTREE delete:'
    DELETE FROM bench_btree
        WHERE id IN (
            SELECT (random() * 1000000)::bigint
            FROM generate_series(1, 10000)
        );

    -- ================================================================
    -- TEST 7: LSM-specific stats and compaction
    -- ================================================================
    \echo ''
    \echo '=== LSM level statistics before compaction ==='
    SELECT level, num_entries, max_entries, fill_ratio,
           bloom_enabled, bloom_fpr_pct
        FROM pg_lsm_index_stats
        WHERE index_name = 'idx_lsm'
        ORDER BY level;

    \echo ''
    \echo '=== Forcing full compaction ==='
    SELECT pg_lsm_force_compact('idx_lsm'::regclass);

    \echo ''
    \echo '=== LSM level statistics after compaction ==='
    SELECT level, num_entries, max_entries, fill_ratio,
           bloom_enabled, bloom_fpr_pct
        FROM pg_lsm_index_stats
        WHERE index_name = 'idx_lsm'
        ORDER BY level;

    \echo ''
    \echo '=== TEST 8: Point query AFTER compaction (bloom filter effect) ==='

    \echo 'LSM point query after compaction:'
    EXPLAIN (ANALYZE, BUFFERS, FORMAT TEXT)
        SELECT * FROM bench_lsm WHERE id = 500000;

    \echo 'BTREE point query (baseline):'
    EXPLAIN (ANALYZE, BUFFERS, FORMAT TEXT)
        SELECT * FROM bench_btree WHERE id = 500000;

    -- ================================================================
    -- TEST 9: Vary LSM L0 size effect — show read vs write tradeoff
    -- ================================================================
    \echo ''
    \echo '=== TEST 9: Count queries to verify correctness after all operations ==='
    SELECT count(*) AS lsm_total   FROM bench_lsm;
    SELECT count(*) AS btree_total FROM bench_btree;
    -- These two numbers should be equal

### Step 3C — Run the benchmark

    psql -U postgres -d lsm_bench \
         -f /tmp/bench.sql \
         2>&1 | tee /tmp/bench_results.txt

### Step 3D — Extract and display the timing summary

After the benchmark completes, parse and print a clean summary table.
Run this script:

    python3 << 'PYEOF'
    import re, sys

    results = {}
    current_test = None

    with open('/tmp/bench_results.txt') as f:
        for line in f:
            line = line.strip()
            # Detect test section headers
            if line.startswith('=== TEST') or line.startswith('==='):
                current_test = line.strip('= ').strip()
            # Detect \timing output: "Time: 1234.567 ms"
            m = re.match(r'Time:\s+([\d.]+)\s+ms', line)
            if m and current_test:
                ms = float(m.group(1))
                if current_test not in results:
                    results[current_test] = []
                results[current_test].append(ms)
            # Detect EXPLAIN ANALYZE actual time
            m2 = re.search(r'Execution Time:\s+([\d.]+)\s+ms', line)
            if m2 and current_test:
                ms = float(m2.group(1))
                label = current_test + ' [query]'
                if label not in results:
                    results[label] = []
                results[label].append(ms)

    print('\n' + '='*65)
    print(f'{"BENCHMARK SUMMARY":^65}')
    print('='*65)
    print(f'{"Test":<45} {"Time (ms)":>12}')
    print('-'*65)
    for test, times in results.items():
        for t in times:
            print(f'{test:<45} {t:>12.1f}')
    print('='*65)
    PYEOF

### Step 3E — If any test produces ERROR lines in bench_results.txt

    grep -n "ERROR\|FATAL\|panic" /tmp/bench_results.txt

Fix each error by going back to the relevant C file, rebuilding, reinstalling,
restarting PostgreSQL, and re-running from Step 3C.

---

## Phase 4: Acceptance criteria

The task is complete when ALL of the following are true:

1. `make -C src/backend/access/lsmtree` exits with code 0 and no warnings.

2. The smoke test in Phase 2D produces exactly the expected results for every
   query. Specifically:
   - Point lookup returns exactly 1 row with the correct value.
   - Range scan returns rows in ascending key order.
   - Count after DELETE returns 0.
   - Count after VACUUM still returns 0.
   - pg_lsm_index_stats returns at least one row without error.
   - pg_lsm_force_compact completes without error.

3. The benchmark in Phase 3C completes without any ERROR lines.

4. The timing summary from Phase 3D shows valid (non-zero, non-null) times for
   both LSM and BTREE in every test.

5. The counts in TEST 9 are equal between bench_lsm and bench_btree, proving
   data integrity is maintained.

---

## Constraints and rules for the agent

- Never modify files outside src/backend/access/lsmtree/ and
  src/include/access/lsmtree.h unless the fix is purely additive
  (e.g., adding lsmtree to the SUBDIRS list in src/backend/access/Makefile).

- When fixing a compile error, read the actual function signature from the
  installed header file before writing the fix. Do not guess signatures.

- After every C code change, always rebuild before testing:
      make -C src/backend/access/lsmtree && make install
  Then restart PostgreSQL before retesting behavior.

- If PostgreSQL crashes (not just an ERROR in psql but an actual server crash),
  always check the server log before attempting any fix:
      tail -100 <data_dir>/log/postgresql*.log

- Do not add printf or fprintf debugging to C files. Use elog(DEBUG1, ...) or
  elog(LOG, ...) instead — these go to the PostgreSQL log and do not break the
  build.

- Do not change the LSM algorithm logic. Only fix compilation errors, type
  mismatches, missing includes, and missing function implementations that
  prevent the code from running.