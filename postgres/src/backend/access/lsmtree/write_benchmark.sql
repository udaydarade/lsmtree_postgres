-- bench/write_benchmark.sql
-- Write-heavy benchmark: LSM tree vs standard B-tree
-- Run after installing the extension.
--
-- Measures:
--   1. Bulk insert throughput  (N=1,000,000 rows)
--   2. Point query latency
--   3. Range scan latency
--   4. Delete + read (tombstone) performance

\timing on
\set N 1000000

-- =========================================================================
-- Setup
-- =========================================================================
DROP TABLE IF EXISTS bench_lsm   CASCADE;
DROP TABLE IF EXISTS bench_btree CASCADE;

CREATE TABLE bench_lsm   (id bigint, payload text);
CREATE TABLE bench_btree (id bigint, payload text);

-- Pre-generate data in a temp table so both tests use identical data
CREATE TEMP TABLE bench_data AS
    SELECT g AS id,
           md5(g::text) AS payload
    FROM generate_series(1, :N) g;

-- =========================================================================
-- 1. Bulk INSERT — LSM
-- =========================================================================
\echo '--- LSM: creating index BEFORE bulk insert (write-path test) ---'
CREATE INDEX idx_lsm ON bench_lsm USING lsm (id);

\echo '--- LSM: bulk inserting :N rows ---'
INSERT INTO bench_lsm SELECT * FROM bench_data;

-- =========================================================================
-- 2. Bulk INSERT — B-tree (baseline)
-- =========================================================================
\echo '--- B-tree: creating index BEFORE bulk insert ---'
CREATE INDEX idx_btree ON bench_btree USING btree (id);

\echo '--- B-tree: bulk inserting :N rows ---'
INSERT INTO bench_btree SELECT * FROM bench_data;

-- =========================================================================
-- 3. Point query latency  (repeat 10 times, look at avg)
-- =========================================================================
\echo '--- Point query: LSM ---'
EXPLAIN (ANALYZE, BUFFERS, FORMAT TEXT)
    SELECT * FROM bench_lsm WHERE id = 500000;

\echo '--- Point query: B-tree ---'
EXPLAIN (ANALYZE, BUFFERS, FORMAT TEXT)
    SELECT * FROM bench_btree WHERE id = 500000;

-- =========================================================================
-- 4. Range scan
-- =========================================================================
\echo '--- Range scan (10k rows): LSM ---'
EXPLAIN (ANALYZE, BUFFERS, FORMAT TEXT)
    SELECT count(*) FROM bench_lsm WHERE id BETWEEN 100000 AND 110000;

\echo '--- Range scan (10k rows): B-tree ---'
EXPLAIN (ANALYZE, BUFFERS, FORMAT TEXT)
    SELECT count(*) FROM bench_btree WHERE id BETWEEN 100000 AND 110000;

-- =========================================================================
-- 5. Random UPDATE (write amplification test)
-- =========================================================================
\echo '--- Random UPDATE 10k rows: LSM ---'
UPDATE bench_lsm
    SET payload = md5(id::text || 'updated')
    WHERE id IN (SELECT (random() * :N)::bigint
                 FROM generate_series(1, 10000));

\echo '--- Random UPDATE 10k rows: B-tree ---'
UPDATE bench_btree
    SET payload = md5(id::text || 'updated')
    WHERE id IN (SELECT (random() * :N)::bigint
                 FROM generate_series(1, 10000));

-- =========================================================================
-- 6. LSM-specific: level statistics after workload
-- =========================================================================
\echo '--- LSM level statistics ---'
SELECT * FROM pg_lsm_index_stats
    WHERE index_name = 'idx_lsm'
    ORDER BY level;

-- =========================================================================
-- 7. Force compaction then re-measure query latency
-- =========================================================================
\echo '--- Force full compaction ---'
SELECT pg_lsm_force_compact('idx_lsm'::regclass);

\echo '--- Point query after compaction: LSM ---'
EXPLAIN (ANALYZE, BUFFERS, FORMAT TEXT)
    SELECT * FROM bench_lsm WHERE id = 500000;

-- =========================================================================
-- Regression tests (lsm_basic)
-- =========================================================================

\echo '=== Regression: basic correctness ==='

CREATE TABLE lsm_test (k int, v text);
CREATE INDEX lsm_test_idx ON lsm_test USING lsm (k);

-- Insert
INSERT INTO lsm_test VALUES (1,'a'),(2,'b'),(3,'c'),(10,'j'),(100,'z');

-- Point lookup
SELECT k, v FROM lsm_test WHERE k = 2;           -- expect: 2, b

-- Range
SELECT k FROM lsm_test WHERE k BETWEEN 1 AND 5 ORDER BY k;  -- expect 1,2,3

-- Delete (tombstone)
DELETE FROM lsm_test WHERE k = 2;
SELECT count(*) FROM lsm_test WHERE k = 2;       -- expect: 0

-- Update = delete + insert
UPDATE lsm_test SET v = 'aaa' WHERE k = 1;
SELECT v FROM lsm_test WHERE k = 1;              -- expect: aaa

-- VACUUM (triggers compaction)
VACUUM lsm_test;

-- After vacuum, deleted key still absent
SELECT count(*) FROM lsm_test WHERE k = 2;       -- expect: 0

-- Bloom filter stats
SELECT bloom_enabled, bloom_fpr_pct
    FROM pg_lsm_index_stats
    WHERE index_name = 'lsm_test_idx';

DROP TABLE lsm_test CASCADE;
