-- lsm--1.0.sql
-- Register the LSM tree access method and associated monitoring functions.
--
-- Install:
--   psql -U postgres -f sql/lsm--1.0.sql
--
-- Usage:
--   CREATE INDEX idx_name ON my_table USING lsm (column);

-- =========================================================================
-- 1. Register the access method
-- =========================================================================

CREATE OR REPLACE FUNCTION pg_catalog.lsmhandler(internal)
    RETURNS index_am_handler
    AS 'MODULE_PATHNAME'
    LANGUAGE C;

CREATE ACCESS METHOD lsm
    TYPE INDEX
    HANDLER pg_catalog.lsmhandler;

COMMENT ON ACCESS METHOD lsm IS
    'LSM (Log-Structured Merge) tree index — optimised for write-heavy workloads';


-- =========================================================================
-- 2. Operator class: reuse all B-tree operator classes
--    (LSM levels are real B-trees; same comparison semantics)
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
        FUNCTION 2 btint4sortsupport(internal),
        FUNCTION 3 btequalimage(oid);

-- int8
CREATE OPERATOR CLASS lsm_int8_ops
    DEFAULT FOR TYPE int8 USING lsm AS
        OPERATOR 1 <  ,
        OPERATOR 2 <= ,
        OPERATOR 3 =  ,
        OPERATOR 4 >= ,
        OPERATOR 5 >  ,
        FUNCTION 1 btint8cmp(int8, int8),
        FUNCTION 2 btint8sortsupport(internal),
        FUNCTION 3 btequalimage(oid);

-- text
CREATE OPERATOR CLASS lsm_text_ops
    DEFAULT FOR TYPE text USING lsm AS
        OPERATOR 1 <  (text, text),
        OPERATOR 2 <= (text, text),
        OPERATOR 3 =  (text, text),
        OPERATOR 4 >= (text, text),
        OPERATOR 5 >  (text, text),
        FUNCTION 1 bttextcmp(text, text),
        FUNCTION 2 bttextsortsupport(internal),
        FUNCTION 3 btequalimage(oid);

-- float8
CREATE OPERATOR CLASS lsm_float8_ops
    DEFAULT FOR TYPE float8 USING lsm AS
        OPERATOR 1 <  ,
        OPERATOR 2 <= ,
        OPERATOR 3 =  ,
        OPERATOR 4 >= ,
        OPERATOR 5 >  ,
        FUNCTION 1 btfloat8cmp(float8, float8),
        FUNCTION 2 btfloat8sortsupport(internal),
        FUNCTION 3 btequalimage(oid);

-- timestamp
CREATE OPERATOR CLASS lsm_timestamp_ops
    DEFAULT FOR TYPE timestamp USING lsm AS
        OPERATOR 1 <  ,
        OPERATOR 2 <= ,
        OPERATOR 3 =  ,
        OPERATOR 4 >= ,
        OPERATOR 5 >  ,
        FUNCTION 1 timestamp_cmp(timestamp, timestamp),
        FUNCTION 2 timestamp_sortsupport(internal),
        FUNCTION 3 btequalimage(oid);


-- =========================================================================
-- 3. Monitoring view  [BONUS]
-- =========================================================================

CREATE OR REPLACE FUNCTION pg_lsm_stats(index_oid oid,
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
AS 'MODULE_PATHNAME', 'pg_lsm_stats';

COMMENT ON FUNCTION pg_lsm_stats(oid) IS
    'Return per-level statistics for an LSM index';

-- Convenience view across all LSM indexes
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
    AS 'MODULE_PATHNAME', 'pg_lsm_force_compact';

COMMENT ON FUNCTION pg_lsm_force_compact(oid) IS
    'Force an immediate full compaction of all levels in the LSM index';


-- =========================================================================
-- 5. Quick sanity test
-- =========================================================================

DO $$
BEGIN
    -- Create a test table and LSM index to verify registration worked
    CREATE TEMP TABLE _lsm_test (id int, val text);
    CREATE INDEX ON _lsm_test USING lsm (id);
    INSERT INTO _lsm_test SELECT g, 'value_' || g FROM generate_series(1,100) g;
    PERFORM * FROM _lsm_test WHERE id = 42;
    DROP TABLE _lsm_test;
    RAISE NOTICE 'LSM access method registered and tested successfully';
END;
$$;
