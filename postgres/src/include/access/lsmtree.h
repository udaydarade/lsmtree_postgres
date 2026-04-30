/*-------------------------------------------------------------------------
 * lsmtree.h
 *   LSM (Log-Structured Merge) Tree index access method for PostgreSQL.
 *
 *   Architecture:
 *     - Each LSM level is backed by an internal PostgreSQL B-tree relation.
 *     - A meta-page (block 0 of the LSM index file) tracks levels.
 *     - Reads check levels L0→Ln, returning the most recent live tuple.
 *     - Writes always go to L0; compaction merges L(i)→L(i+1).
 *     - Bloom filters (optional) allow skipping levels that can't contain a key.
 *
 * Copyright (c) 2024, PostgreSQL Global Development Group
 *-------------------------------------------------------------------------
 */
#ifndef LSMTREE_H
#define LSMTREE_H

#include "postgres.h"

#include "access/amapi.h"
#include "access/genam.h"
#include "access/itup.h"
#include "access/nbtree.h"
#include "access/sdir.h"
#include "nodes/pathnodes.h"
#include "storage/bufmgr.h"
#include "storage/lock.h"
#include "utils/relcache.h"


/* -------------------------------------------------------------------------
 * Constants
 * -------------------------------------------------------------------------
 */

#define LSM_MAX_LEVELS          7       /* maximum hierarchy depth            */
#define LSM_L0_MAX_ENTRIES      1000    /* L0 entry threshold before compaction */
#define LSM_SIZE_RATIO          10      /* L(i+1) is SIZE_RATIO times larger  */
#define LSM_MAGIC               0x4C534D54  /* 'LSMT' in big-endian           */
#define LSM_VERSION             1

/* Bloom filter tuning */
#define LSM_BLOOM_BITS_PER_KEY  10      /* target false-positive rate ~1%     */
#define LSM_BLOOM_NUM_HASHES    7       /* optimal k = ln2 * (m/n)            */
#define LSM_BLOOM_MAX_BYTES     (1 * 1024 * 1024)  /* 1 MB per level         */

/* Block layout of the LSM index file */
#define LSM_METAPAGE_BLKNO_FIXED 0

/* Tombstone flag — stored in itup->t_info or a dedicated column */
#define LSM_TOMB_FLAG           0x8000


/* -------------------------------------------------------------------------
 * On-disk meta-page (stored at block 0 of the LSM index relation)
 * -------------------------------------------------------------------------
 */
typedef struct LsmMetaPageData
{
    uint32      lsm_magic;                          /* sanity check           */
    uint32      lsm_version;                        /* format version         */
    int32       num_levels;                         /* active level count      */

    /*
     * Each level's sub-B-tree is stored as a separate relation.
     * We track its OID here so we can open it on demand.
     */
    Oid         level_relids[LSM_MAX_LEVELS];       /* OID of level i's btree */
    int64       level_nentries[LSM_MAX_LEVELS];     /* live entry count        */
    int64       level_max_entries[LSM_MAX_LEVELS];  /* compaction threshold    */

    /* Bloom filter state (stored outside this page but referenced here) */
    bool        bloom_enabled[LSM_MAX_LEVELS];
    int64       bloom_nbytes[LSM_MAX_LEVELS];       /* byte length of filter   */
    BlockNumber bloom_startblk[LSM_MAX_LEVELS];     /* first bloom block       */

    /* Statistics */
    int64       total_inserts;
    int64       total_compactions;
    int64       total_tombstones;
} LsmMetaPageData;

typedef LsmMetaPageData *LsmMetaPage;

/* Cast a page image to the meta-page struct */
#define LSM_METAPAGE(page)  ((LsmMetaPage) PageGetContents(page))


/* -------------------------------------------------------------------------
 * In-memory per-index state  (cached in index relation's rd_amcache)
 * -------------------------------------------------------------------------
 */
typedef struct LsmBloomFilter
{
    int64       nbytes;         /* allocated byte count                       */
    int64       nentries;       /* number of keys inserted                    */
    int         nhashes;        /* number of hash functions                   */
    uint8       data[FLEXIBLE_ARRAY_MEMBER]; /* bit array                    */
} LsmBloomFilter;

typedef struct LsmState
{
    Oid             index_oid;
    int             num_levels;
    Relation        level_rels[LSM_MAX_LEVELS]; /* open sub-B-tree relations  */
    int64           level_nentries[LSM_MAX_LEVELS];
    int64           level_max_entries[LSM_MAX_LEVELS];

    /* Bloom filters — NULL if not enabled for that level */
    LsmBloomFilter *blooms[LSM_MAX_LEVELS];

    MemoryContext   context;    /* long-lived context for this state           */
} LsmState;


/* -------------------------------------------------------------------------
 * Scan state  (stored in IndexScanDesc->opaque)
 * -------------------------------------------------------------------------
 */
typedef struct LsmScanOpaqueData
{
    int             num_levels;
    IndexScanDesc   level_scans[LSM_MAX_LEVELS]; /* one per active level       */
    bool            scan_started[LSM_MAX_LEVELS];

    /*
     * Heap of the current "best" tuple from each level (for merge-scan).
     * We always return the tuple with the smallest key that is also the
     * most-recently-written (i.e., from the lowest level number).
     */
    ItemPointerData current_tids[LSM_MAX_LEVELS];
    bool            have_current[LSM_MAX_LEVELS];

    bool            first_call;
    ScanDirection   dir;
} LsmScanOpaqueData;

typedef LsmScanOpaqueData *LsmScanOpaque;


/* -------------------------------------------------------------------------
 * Compaction context (passed through merge helpers)
 * -------------------------------------------------------------------------
 */
typedef struct LsmCompactContext
{
    Relation    index;          /* the parent LSM index                        */
    Relation    src_rel;        /* source level B-tree                         */
    Relation    dst_rel;        /* destination level B-tree                    */
    Relation    heap;           /* heap relation (for index_insert)            */
    int         src_level;
    int         dst_level;
    int64       keys_merged;
    int64       tombstones_removed;
} LsmCompactContext;


/* -------------------------------------------------------------------------
 * Function prototypes — lsmtree.c  (AM handler + build)
 * -------------------------------------------------------------------------
 */
extern Datum lsmhandler(PG_FUNCTION_ARGS);

extern IndexBuildResult *lsmbuild(Relation heap, Relation index,
                                   struct IndexInfo *indexInfo);
extern void              lsmbuildempty(Relation index);
extern bool              lsminsert(Relation index,
                                   Datum *values, bool *isnull,
                                   ItemPointer ht_ctid,
                                   Relation heapRel,
                                   IndexUniqueCheck checkUnique,
                                   bool indexUnchanged,
                                   struct IndexInfo *indexInfo);

extern IndexScanDesc     lsmbeginscan(Relation rel, int nkeys, int norderbys);
extern void              lsmrescan(IndexScanDesc scan,
                                   ScanKey scankey, int nscankeys,
                                   ScanKey orderbys, int norderbys);
extern bool              lsmgettuple(IndexScanDesc scan, ScanDirection dir);
extern void              lsmendscan(IndexScanDesc scan);

extern IndexBulkDeleteResult *lsmbulkdelete(IndexVacuumInfo *info,
                                             IndexBulkDeleteResult *stats,
                                             IndexBulkDeleteCallback callback,
                                             void *callback_state);
extern IndexBulkDeleteResult *lsmvacuumcleanup(IndexVacuumInfo *info,
                                                IndexBulkDeleteResult *stats);
extern void              lsmcostestimate(struct PlannerInfo *root,
                                         struct IndexPath *path,
                                         double loop_count,
                                         Cost *indexStartupCost,
                                         Cost *indexTotalCost,
                                         Selectivity *indexSelectivity,
                                         double *indexCorrelation,
                                         double *indexPages);
extern bytea            *lsmoptions(Datum reloptions, bool validate);
extern bool              lsmvalidate(Oid opclassoid);


/* -------------------------------------------------------------------------
 * Function prototypes — lsmutils.c
 * -------------------------------------------------------------------------
 */
extern LsmMetaPage  lsm_get_metapage(Relation index, Buffer *buf_out,
                                      int lockmode);
extern void         lsm_update_metapage(Relation index,
                                         LsmMetaPageData *meta);
extern LsmState    *lsm_get_state(Relation index);
extern void         lsm_open_level_rels(LsmState *state);
extern void         lsm_close_level_rels(LsmState *state);
extern Relation     lsm_create_level_rel(Relation index, int level);
extern void         lsm_drop_level_rel(Relation index, int level);


/* -------------------------------------------------------------------------
 * Function prototypes — lsminsert.c
 * -------------------------------------------------------------------------
 */
extern bool lsm_do_insert(Relation index, Datum *values, bool *isnull,
                           ItemPointer ht_ctid, Relation heapRel,
                           bool is_tombstone);
extern void lsm_maybe_compact(Relation index, LsmState *state, int level);
extern bool lsm_is_tombstone(IndexTuple itup);


/* -------------------------------------------------------------------------
 * Function prototypes — lsmscan.c
 * -------------------------------------------------------------------------
 */
extern bool lsm_scan_next(IndexScanDesc scan, ScanDirection dir);


/* -------------------------------------------------------------------------
 * Function prototypes — lsmcompact.c
 * -------------------------------------------------------------------------
 */
extern void lsm_compact_levels(Relation index, int src_level, int dst_level);
extern void lsm_full_compact(Relation index);


/* -------------------------------------------------------------------------
 * Function prototypes — lsmbloom.c  (bonus)
 * -------------------------------------------------------------------------
 */
extern LsmBloomFilter *lsm_bloom_create(int64 expected_entries, int nhashes);
extern void            lsm_bloom_free(LsmBloomFilter *bf);
extern void            lsm_bloom_add(LsmBloomFilter *bf,
                                     const char *key, int keylen);
extern bool            lsm_bloom_test(LsmBloomFilter *bf,
                                      const char *key, int keylen);
extern void            lsm_bloom_persist(Relation index, int level,
                                         LsmBloomFilter *bf);
extern LsmBloomFilter *lsm_bloom_load(Relation index, int level);

/* Convenience wrapper that hashes an IndexTuple */
extern void lsm_bloom_add_itup(LsmBloomFilter *bf, IndexTuple itup);
extern bool lsm_bloom_test_itup(LsmBloomFilter *bf, IndexTuple itup);


/* -------------------------------------------------------------------------
 * Function prototypes — lsmbgworker.c  (bonus)
 * -------------------------------------------------------------------------
 */
extern void lsm_bgworker_main(Datum main_arg);
extern bool lsm_request_compact(Oid index_oid, int level);


/* -------------------------------------------------------------------------
 * Utility macros
 * -------------------------------------------------------------------------
 */
#define LSM_LEVEL_MAX_ENTRIES(level) \
    ((int64)(LSM_L0_MAX_ENTRIES) * (int64)pow(LSM_SIZE_RATIO, (level)))

#define LSM_IS_METAPAGE_VALID(meta) \
    ((meta)->lsm_magic == LSM_MAGIC && (meta)->lsm_version == LSM_VERSION)

#endif /* LSMTREE_H */
