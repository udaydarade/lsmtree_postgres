-- lsm--1.0.sql
-- Register the LSM tree access method and associated monitoring functions.
--
-- Install:
--   psql -p 5374 -d testdb -f src/backend/access/lsmtree/lsm--1.0.sql
--
-- Usage:
--   CREATE INDEX idx_name ON my_table USING lsm (column);

-- =========================================================================
-- 0. Clean up any previous (failed) registration attempt
-- =========================================================================
DROP VIEW  IF EXISTS pg_lsm_index_stats CASCADE;
DROP FUNCTION IF EXISTS pg_lsm_stats(oid) CASCADE;
DROP FUNCTION IF EXISTS pg_lsm_force_compact(oid) CASCADE;
DROP ACCESS METHOD IF EXISTS lsm CASCADE;
DROP FUNCTION IF EXISTS pg_catalog.lsmhandler(internal) CASCADE;


-- =========================================================================
-- 1. Register the access method
-- =========================================================================

CREATE OR REPLACE FUNCTION pg_catalog.lsmhandler(internal)
    RETURNS index_am_handler
    AS '$libdir/lsmtree'          -- shared library built from lsmtree.c
    LANGUAGE C;

CREATE ACCESS METHOD lsm
    TYPE INDEX
    HANDLER pg_catalog.lsmhandler;

COMMENT ON ACCESS METHOD lsm IS
    'LSM (Log-Structured Merge) tree index — optimised for write-heavy workloads';


-- =========================================================================
-- 2. Operator classes
--
-- Each LSM level is a real B-tree, so we reuse btree comparison semantics.
-- We register only support functions 1 (comparison) and 2 (sort support).
-- We do NOT register function 3 (in_range — requires 5 args, not implemented)
-- or function 4 (btequalimage — only needed for index deduplication).
-- =========================================================================

-- int4
CREATE OPERATOR CLASS lsm_int4_ops
    DEFAULT FOR TYPE int4 USING lsm AS
        OPERATOR 1 <  ,
        OPERATOR 2 <= ,
        OPERATOR 3 =  ,
        OPERATOR 4 >= ,
        OPERATOR 5 >  ,
        FUNCTION 1 btint4cmp(int4, int4),
        FUNCTION 2 btint4sortsupport(internal);

-- int8  (bigint)
CREATE OPERATOR CLASS lsm_int8_ops
    DEFAULT FOR TYPE int8 USING lsm AS
        OPERATOR 1 <  ,
        OPERATOR 2 <= ,
        OPERATOR 3 =  ,
        OPERATOR 4 >= ,
        OPERATOR 5 >  ,
        FUNCTION 1 btint8cmp(int8, int8),
        FUNCTION 2 btint8sortsupport(internal);

-- text
CREATE OPERATOR CLASS lsm_text_ops
    DEFAULT FOR TYPE text USING lsm AS
        OPERATOR 1 <  (text, text),
        OPERATOR 2 <= (text, text),
        OPERATOR 3 =  (text, text),
        OPERATOR 4 >= (text, text),
        OPERATOR 5 >  (text, text),
        FUNCTION 1 bttextcmp(text, text),
        FUNCTION 2 bttextsortsupport(internal);

-- float8
CREATE OPERATOR CLASS lsm_float8_ops
    DEFAULT FOR TYPE float8 USING lsm AS
        OPERATOR 1 <  ,
        OPERATOR 2 <= ,
        OPERATOR 3 =  ,
        OPERATOR 4 >= ,
        OPERATOR 5 >  ,
        FUNCTION 1 btfloat8cmp(float8, float8),
        FUNCTION 2 btfloat8sortsupport(internal);

-- timestamp
CREATE OPERATOR CLASS lsm_timestamp_ops
    DEFAULT FOR TYPE timestamp USING lsm AS
        OPERATOR 1 <  ,
        OPERATOR 2 <= ,
        OPERATOR 3 =  ,
        OPERATOR 4 >= ,
        OPERATOR 5 >  ,
        FUNCTION 1 timestamp_cmp(timestamp, timestamp),
        FUNCTION 2 timestamp_sortsupport(internal);


-- =========================================================================
-- 3. Monitoring function and view  [BONUS]
-- =========================================================================

CREATE OR REPLACE FUNCTION pg_lsm_stats(
    index_oid     oid,
    OUT level         int,
    OUT num_entries   bigint,
    OUT max_entries   bigint,
    OUT fill_ratio    numeric,
    OUT bloom_enabled boolean,
    OUT bloom_bytes   bigint,
    OUT bloom_fpr_pct numeric
)
RETURNS SETOF record
LANGUAGE C STRICT
AS '$libdir/lsmtree', 'pg_lsm_stats';

COMMENT ON FUNCTION pg_lsm_stats(oid) IS
    'Return per-level statistics for an LSM index';

CREATE VIEW pg_lsm_index_stats AS
    SELECT
        c.relname                           AS index_name,
        t.relname                           AS table_name,
        s.level,
        s.num_entries,
        s.max_entries,
        s.fill_ratio,
        s.bloom_enabled,
        s.bloom_bytes,
        s.bloom_fpr_pct
    FROM pg_class c
    JOIN pg_index i  ON i.indexrelid = c.oid
    JOIN pg_class t  ON t.oid = i.indrelid
    JOIN pg_am    a  ON a.oid = c.relam
    CROSS JOIN LATERAL pg_lsm_stats(c.oid) s
    WHERE a.amname = 'lsm';

COMMENT ON VIEW pg_lsm_index_stats IS
    'Per-level statistics for all LSM indexes in this database';


-- =========================================================================
-- 4. Manual compaction trigger  [BONUS]
-- =========================================================================

CREATE OR REPLACE FUNCTION pg_lsm_force_compact(index_oid oid)
    RETURNS void
    LANGUAGE C STRICT
    AS '$libdir/lsmtree', 'pg_lsm_force_compact';

COMMENT ON FUNCTION pg_lsm_force_compact(oid) IS
    'Force an immediate full compaction of all levels in the LSM index';


-- =========================================================================
-- 5. Quick sanity test
-- =========================================================================

DO $$
BEGIN
    CREATE TEMP TABLE _lsm_test (id int, val text);
    CREATE INDEX ON _lsm_test USING lsm (id);
    INSERT INTO _lsm_test SELECT g, 'value_' || g FROM generate_series(1,100) g;
    PERFORM * FROM _lsm_test WHERE id = 42;
    DROP TABLE _lsm_test;
    RAISE NOTICE 'LSM access method registered and tested successfully';
EXCEPTION WHEN OTHERS THEN
    RAISE EXCEPTION 'LSM sanity test failed: %', SQLERRM;
END;
$$;