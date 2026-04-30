/*-------------------------------------------------------------------------
 * lsmtree.c
 *   LSM tree access method — AM handler, build, cost estimation, options.
 *
 * The lsmhandler() function returns an IndexAmRoutine that PostgreSQL uses
 * to call into our implementation.  To the planner and executor the index
 * looks exactly like a B-tree (same strategy numbers, same operator classes).
 * The difference is entirely in how data is stored and retrieved.
 *
 * Build strategy:
 *   lsmbuild   — bulk-loads all existing heap rows into L0, then immediately
 *                compacts L0→L1→... until everything sits in the deepest
 *                appropriate level.
 *   lsmbuildempty — initialises the meta-page for an empty table.
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include <math.h>

#include "access/lsmtree.h"
#include "access/nbtree.h"
#include "access/reloptions.h"
#include "access/tableam.h"
#include "catalog/index.h"
#include "commands/vacuum.h"
#include "miscadmin.h"
#include "nodes/supportnodes.h"
#include "optimizer/optimizer.h"
#include "storage/bufmgr.h"
#include "storage/indexfsm.h"
#include "storage/lmgr.h"
#include "utils/builtins.h"
#include "utils/fmgrprotos.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/lsyscache.h"

PG_MODULE_MAGIC;

/* -------------------------------------------------------------------------
 * AM handler
 * -------------------------------------------------------------------------
 *
 * PostgreSQL calls this function (registered in pg_proc / pg_am) to get the
 * function pointer table for our access method.
 */
PG_FUNCTION_INFO_V1(lsmhandler);

Datum
lsmhandler(PG_FUNCTION_ARGS)
{
    IndexAmRoutine *amroutine = makeNode(IndexAmRoutine);

    /*
     * Reuse B-tree strategy numbers and support functions — the LSM tree
     * accepts the same operator classes (int4_ops, text_ops, …) because
     * each level is a real B-tree that does the actual comparisons.
     */
    amroutine->amstrategies       = BTMaxStrategyNumber;
    amroutine->amsupport          = BTNProcs;
    amroutine->amoptsprocnum      = BTOPTIONS_PROC;

    /* Ordering / scanning capabilities */
    amroutine->amcanorder         = true;
    amroutine->amcanorderbyop     = false;
    amroutine->amcanbackward      = true;
    amroutine->amcanunique        = false;  /* uniqueness is hard with multi-level */
    amroutine->amcanmulticol      = true;
    amroutine->amoptionalkey      = true;
    amroutine->amsearcharray      = true;
    amroutine->amsearchnulls      = true;
    amroutine->amstorage          = false;
    amroutine->amclusterable      = false;
    amroutine->ampredlocks        = false;
    amroutine->amcanparallel      = false;  /* parallel scan: future work */
    amroutine->amcaninclude       = false;
    amroutine->amusemaintenanceworkmem = false;
    amroutine->amparallelvacuumoptions = VACUUM_OPTION_NO_PARALLEL;

    /* Core callbacks */
    amroutine->ambuild            = lsmbuild;
    amroutine->ambuildempty       = lsmbuildempty;
    amroutine->aminsert           = lsminsert;
    amroutine->ambulkdelete       = lsmbulkdelete;
    amroutine->amvacuumcleanup    = lsmvacuumcleanup;
    amroutine->amcanreturn        = NULL;   /* no index-only scans (yet)     */
    amroutine->amcostestimate     = lsmcostestimate;
    amroutine->amoptions          = lsmoptions;
    amroutine->amproperty         = NULL;
    amroutine->ambuildphasename   = NULL;
    amroutine->amvalidate         = lsmvalidate;
    amroutine->amadjustmembers    = NULL;

    /* Scan callbacks */
    amroutine->ambeginscan        = lsmbeginscan;
    amroutine->amrescan           = lsmrescan;
    amroutine->amgettuple         = lsmgettuple;
    amroutine->amgetbitmap        = NULL;   /* bitmap scan: future work       */
    amroutine->amendscan          = lsmendscan;

    amroutine->ammarkpos          = NULL;
    amroutine->amrestrpos         = NULL;
    amroutine->amestimateparallelscan = NULL;
    amroutine->aminitparallelscan     = NULL;
    amroutine->amparallelrescan       = NULL;

    PG_RETURN_POINTER(amroutine);
}


/* -------------------------------------------------------------------------
 * lsmbuildempty  —  called for CREATE TABLE ... (empty table case)
 * -------------------------------------------------------------------------
 */
void
lsmbuildempty(Relation index)
{
    Buffer          metabuf;
    Page            metapage;
    LsmMetaPageData meta;

    /* Initialise the in-memory meta struct */
    memset(&meta, 0, sizeof(meta));
    meta.lsm_magic   = LSM_MAGIC;
    meta.lsm_version = LSM_VERSION;
    meta.num_levels  = 1;   /* start with L0 only */

    /* Populate per-level thresholds */
    for (int i = 0; i < LSM_MAX_LEVELS; i++)
        meta.level_max_entries[i] = LSM_LEVEL_MAX_ENTRIES(i);

    /* Create the L0 sub-B-tree relation */
    /* (lsm_create_level_rel also records its OID in meta.level_relids[0]) */
    {
        Relation l0 = lsm_create_level_rel(index, 0);
        meta.level_relids[0] = RelationGetRelid(l0);
        relation_close(l0, NoLock);
    }

    /* Write meta-page to block 0 of the LSM index file */
    metabuf  = ReadBuffer(index, P_NEW);    /* allocates block 0 */
    if (BufferGetBlockNumber(metabuf) != LSM_METAPAGE_BLKNO_FIXED)
        elog(ERROR, "lsmbuildempty: meta-page not at block 0");
    metapage = BufferGetPage(metabuf);

    START_CRIT_SECTION();
    PageInit(metapage, BLCKSZ, 0);
    memcpy(PageGetContents(metapage), &meta, sizeof(meta));
    MarkBufferDirty(metabuf);

    /* WAL-log the meta-page */
    if (RelationNeedsWAL(index))
    {
        log_newpage_buffer(metabuf, true);
    }
    END_CRIT_SECTION();

    UnlockReleaseBuffer(metabuf);
}


/* -------------------------------------------------------------------------
 * lsmbuild  —  called for CREATE INDEX on a non-empty table
 * -------------------------------------------------------------------------
 */

/* State threaded through IndexBuildHeapScan callback */
typedef struct LsmBuildState
{
    Relation    heap;
    Relation    index;
    LsmState   *lsm;
    int64       ntuples;
} LsmBuildState;

static void
lsm_build_callback(Relation index,
                   ItemPointer tid,
                   Datum *values,
                   bool *isnull,
                   bool tupleIsAlive,
                   void *state)
{
    LsmBuildState *bstate = (LsmBuildState *) state;

    if (!tupleIsAlive)
        return;

    /* Insert directly into L0; compaction fires automatically */
    lsm_do_insert(index, values, isnull, tid, bstate->heap, false /* not a tombstone */);
    bstate->ntuples++;
}

IndexBuildResult *
lsmbuild(Relation heap, Relation index, struct IndexInfo *indexInfo)
{
    IndexBuildResult *result;
    LsmBuildState     bstate;

    /* Initialise the on-disk structure first */
    lsmbuildempty(index);

    /* Populate state */
    bstate.heap    = heap;
    bstate.index   = index;
    bstate.lsm     = lsm_get_state(index);
    bstate.ntuples = 0;

    /* Scan the heap and insert every live tuple */
    table_index_build_scan(heap, index, indexInfo,
                           true,    /* allow sync scan */
                           true,    /* progress reporting */
                           lsm_build_callback,
                           &bstate,
                           NULL);   /* no existing scan */

    /*
     * After the heap scan, L0 may be over the threshold (or very full).
     * Compact everything down so the initial state is tidy.
     */
    lsm_full_compact(index);

    result = (IndexBuildResult *) palloc0(sizeof(IndexBuildResult));
    result->heap_tuples  = bstate.ntuples;
    result->index_tuples = bstate.ntuples;

    return result;
}


/* -------------------------------------------------------------------------
 * lsminsert  —  called for every INSERT / UPDATE
 * -------------------------------------------------------------------------
 */
bool
lsminsert(Relation index,
          Datum *values, bool *isnull,
          ItemPointer ht_ctid,
          Relation heapRel,
          IndexUniqueCheck checkUnique,
          bool indexUnchanged,
          struct IndexInfo *indexInfo)
{
    /*
     * We do not support unique constraints across multiple levels because
     * checking uniqueness would require scanning all levels — expensive and
     * tricky with concurrent compaction.  The AM declaration sets
     * amcanunique = false, so PostgreSQL will not ask us to enforce it.
     */
    return lsm_do_insert(index, values, isnull, ht_ctid, heapRel, false);
}


/* -------------------------------------------------------------------------
 * Scan callbacks
 * -------------------------------------------------------------------------
 */
IndexScanDesc
lsmbeginscan(Relation rel, int nkeys, int norderbys)
{
    IndexScanDesc   scan;
    LsmScanOpaque   so;
    LsmState       *state = lsm_get_state(rel);

    scan = RelationGetIndexScan(rel, nkeys, norderbys);

    so = (LsmScanOpaque) palloc0(sizeof(LsmScanOpaqueData));
    so->num_levels  = state->num_levels;
    so->first_call  = true;

    /*
     * Open one IndexScanDesc per level using the underlying B-tree AM.
     * We pass nkeys / norderbys so each level scan allocates the right
     * amount of space.
     */
    for (int i = 0; i < state->num_levels; i++)
    {
        if (state->level_rels[i] != NULL)
        {
            so->level_scans[i] = btbeginscan(state->level_rels[i],
                                             nkeys, norderbys);
            so->scan_started[i] = false;
        }
    }

    scan->opaque = so;
    return scan;
}

void
lsmrescan(IndexScanDesc scan,
          ScanKey scankey, int nscankeys,
          ScanKey orderbys, int norderbys)
{
    LsmScanOpaque so    = (LsmScanOpaque) scan->opaque;
    LsmState     *state = lsm_get_state(scan->indexRelation);

    for (int i = 0; i < so->num_levels; i++)
    {
        if (so->level_scans[i] == NULL)
            continue;

        /* Check bloom filter for equality predicates */
        bool skip = false;
        if (nscankeys > 0 && state->blooms[i] != NULL)
        {
            Datum  values[INDEX_MAX_KEYS];
            bool   isnull[INDEX_MAX_KEYS];

            for (int k = 0; k < nscankeys; k++)
            {
                values[k] = scankey[k].sk_argument;
                isnull[k] = (scankey[k].sk_flags & SK_ISNULL) != 0;
            }
            skip = lsm_bloom_can_skip_level(state, i, values, isnull,
                                            scan->indexRelation);
        }

        if (skip)
        {
            so->have_current[i] = false;
            so->scan_started[i] = false;
            /* Do not rescan this level at all */
        }
        else
        {
            btrescan(so->level_scans[i], scankey, nscankeys,
                     orderbys, norderbys);
            so->have_current[i] = false;
            so->scan_started[i] = false;
        }
    }
    so->first_call = true;
}

bool
lsmgettuple(IndexScanDesc scan, ScanDirection dir)
{
    return lsm_scan_next(scan, dir);
}

void
lsmendscan(IndexScanDesc scan)
{
    LsmScanOpaque so = (LsmScanOpaque) scan->opaque;

    for (int i = 0; i < so->num_levels; i++)
    {
        if (so->level_scans[i])
            btendscan(so->level_scans[i]);
    }
    pfree(so);
    scan->opaque = NULL;
}


/* -------------------------------------------------------------------------
 * Bulk-delete and vacuum
 * -------------------------------------------------------------------------
 */
IndexBulkDeleteResult *
lsmbulkdelete(IndexVacuumInfo *info,
              IndexBulkDeleteResult *stats,
              IndexBulkDeleteCallback callback,
              void *callback_state)
{
    Relation    index = info->index;
    LsmState   *state = lsm_get_state(index);

    if (stats == NULL)
        stats = (IndexBulkDeleteResult *) palloc0(sizeof(IndexBulkDeleteResult));

    /*
     * Delegate to each level's B-tree bulk-delete.
     * The callback identifies which TIDs are dead; nbtree will remove them.
     */
    for (int i = 0; i < state->num_levels; i++)
    {
        if (state->level_rels[i] == NULL)
            continue;

        IndexVacuumInfo level_info = *info;
        level_info.index = state->level_rels[i];

        IndexBulkDeleteResult *level_stats =
            btbulkdelete(&level_info, NULL, callback, callback_state);

        if (level_stats)
        {
            stats->num_index_tuples  += level_stats->num_index_tuples;
            stats->tuples_removed    += level_stats->tuples_removed;
            pfree(level_stats);
        }
    }

    return stats;
}

IndexBulkDeleteResult *
lsmvacuumcleanup(IndexVacuumInfo *info, IndexBulkDeleteResult *stats)
{
    if (stats == NULL)
        stats = (IndexBulkDeleteResult *) palloc0(sizeof(IndexBulkDeleteResult));

    /*
     * After VACUUM removes dead tuples, compact all levels so that
     * tombstones and gaps are physically eliminated.
     */
    lsm_full_compact(info->index);

    return stats;
}


/* -------------------------------------------------------------------------
 * Cost estimation
 * -------------------------------------------------------------------------
 *
 * We model the LSM tree similarly to a B-tree but multiply the startup cost
 * by the number of active levels (because a point query must check each level
 * until it finds the key, though bloom filters can reduce this significantly).
 */
void
lsmcostestimate(struct PlannerInfo *root,
                struct IndexPath *path,
                double loop_count,
                Cost *indexStartupCost,
                Cost *indexTotalCost,
                Selectivity *indexSelectivity,
                double *indexCorrelation,
                double *indexPages)
{
    LsmState   *state;
    int         nlevels;
    Cost        base_startup, base_total;
    Selectivity sel;
    double      corr, pages;

    /*
     * First, get B-tree estimates for L0 (the representative level).
     * We pass the L0 sub-relation as the index for btcostestimate.
     */
    {
        Relation index_rel = index_open(path->indexinfo->indexoid,
                                        AccessShareLock);
        state   = lsm_get_state(index_rel);
        nlevels = state ? state->num_levels : 1;
        index_close(index_rel, AccessShareLock);
    }

    /* Use the standard B-tree estimator as a baseline */
    btcostestimate(root, path, loop_count,
                   &base_startup, &base_total,
                   &sel, &corr, &pages);

    /*
     * Scale startup cost by level count.
     * With bloom filters the expected number of levels probed is close to 1,
     * so the penalty is small in practice.
     */
    *indexStartupCost  = base_startup  * nlevels;
    *indexTotalCost    = base_total    * nlevels;
    *indexSelectivity  = sel;
    *indexCorrelation  = corr / nlevels; /* data is less clustered across levels */
    *indexPages        = pages * nlevels;
}


/* -------------------------------------------------------------------------
 * Options and validation
 * -------------------------------------------------------------------------
 */
bytea *
lsmoptions(Datum reloptions, bool validate)
{
    /* Reuse B-tree's option parsing for now.
     * Custom options (e.g., lsm_l0_size, bloom_enabled) can be added later
     * by defining a custom relopt_kind with add_reloption_kind(). */
    return btoptions(reloptions, validate);
}

bool
lsmvalidate(Oid opclassoid)
{
    /* Same operator class requirements as B-tree */
    return btvalidate(opclassoid);
}
