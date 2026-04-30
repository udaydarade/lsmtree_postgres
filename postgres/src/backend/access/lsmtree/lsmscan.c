/*-------------------------------------------------------------------------
 * lsmscan.c
 *   LSM tree scan path.
 *
 * Strategy
 * --------
 * An LSM tree scan checks levels in order L0 → L1 → ... → Ln.  L0 contains
 * the most recent writes, so the first occurrence of a key across levels is
 * authoritative.
 *
 * For a point lookup  (equality predicate):
 *   1. (Optional) Check bloom filter for each level.  If the filter says
 *      "definitely absent", skip that level entirely.
 *   2. Descend into the level's B-tree with btgettuple().
 *   3. If found and NOT a tombstone → return the TID.
 *   4. If found and IS a tombstone → key has been deleted; stop searching.
 *   5. If not found → try the next level.
 *
 * For a range scan we implement a k-way merge across all level scans,
 * returning tuples in key order.  A tuple at level i shadows the same key at
 * level j > i (same semantics as the point-lookup rule).
 *
 * Tombstone propagation:
 *   A tombstone at level i means the key was deleted after the last
 *   compaction.  We suppress both the tombstone itself and any live copy of
 *   the same key at deeper levels.
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include "access/lsmtree.h"
#include "access/nbtree.h"
#include "access/relscan.h"
#include "storage/bufmgr.h"
#include "utils/memutils.h"
#include "utils/rel.h"


/* -------------------------------------------------------------------------
 * Internal helpers
 * -------------------------------------------------------------------------
 */

/*
 * advance_level_scan
 *   Call btgettuple on the i-th level scan and store the result in
 *   so->have_current[i] / so->current_tids[i].
 */
static bool
advance_level_scan(LsmScanOpaque so, int level, ScanDirection dir)
{
    IndexScanDesc lscan = so->level_scans[level];
    bool          found;

    if (lscan == NULL)
    {
        so->have_current[level] = false;
        return false;
    }

    found = btgettuple(lscan, dir);
    so->have_current[level] = found;
    if (found)
        so->current_tids[level] = lscan->xs_heaptid;

    return found;
}

/*
 * lsm_compare_level_tuples
 *   Compare two IndexTuples by their key attributes using the index's
 *   B-tree support function 1 (btcmp).  Returns negative / zero / positive.
 */
static int
lsm_compare_level_tuples(IndexScanDesc scan, IndexTuple a, IndexTuple b)
{
    Relation    index  = scan->indexRelation;
    TupleDesc   td     = RelationGetDescr(index);
    int         nkeys  = IndexRelationGetNumberOfKeyAttributes(index);
    int         result = 0;

    for (int i = 1; i <= nkeys && result == 0; i++)
    {
        bool    isnull_a, isnull_b;
        Datum   da = index_getattr(a, i, td, &isnull_a);
        Datum   db = index_getattr(b, i, td, &isnull_b);

        if (isnull_a && isnull_b)
            continue;
        if (isnull_a)
        {
            result = 1;
            break;
        }
        if (isnull_b)
        {
            result = -1;
            break;
        }

        FmgrInfo *cmp = index_getprocinfo(index, i, BTORDER_PROC);
        result = (int) DatumGetInt32(
                     FunctionCall2Coll(cmp,
                                       index->rd_indcollation[i - 1],
                                       da, db));
    }
    return result;
}


/* -------------------------------------------------------------------------
 * lsm_scan_next
 * -------------------------------------------------------------------------
 *
 * Core scan function.  Returns true if a live tuple was found and sets
 * scan->xs_heaptid.
 *
 * For simplicity this implementation does a per-level search (suitable for
 * point queries and small range scans).  A production implementation would
 * maintain a priority-queue heap of the current frontier tuple from each
 * level to efficiently merge-scan large ranges.
 */
bool
lsm_scan_next(IndexScanDesc scan, ScanDirection dir)
{
    LsmScanOpaque   so    = (LsmScanOpaque) scan->opaque;
    LsmState       *state = lsm_get_state(scan->indexRelation);

    /*
     * On first call, start all level scans with the current scan keys.
     */
    if (so->first_call)
    {
        for (int i = 0; i < so->num_levels; i++)
        {
            if (so->level_scans[i] != NULL && !so->scan_started[i])
            {
                btrescan(so->level_scans[i],
                         scan->keyData, scan->numberOfKeys,
                         scan->orderByData, scan->numberOfOrderBys);
                so->scan_started[i] = true;
                advance_level_scan(so, i, dir);
            }
        }
        so->first_call = false;
        so->dir        = dir;
    }

    /*
     * Main loop: find the "best" tuple across all levels.
     *
     * "Best" in forward-scan means the tuple with the smallest key.
     * If two levels have the same key, prefer the lower-numbered level
     * (more recent write).  If the winner is a tombstone, suppress the
     * key and advance that level.
     */
    for (;;)
    {
        int     best_level = -1;
        bool    any_active = false;

        /* Find the level with the minimum current tuple */
        for (int i = 0; i < so->num_levels; i++)
        {
            if (!so->have_current[i])
                continue;
            any_active = true;

            if (best_level < 0)
            {
                best_level = i;
            }
            else
            {
                /* Compare the index tuples by key using the index AM's ordering. */
                IndexTuple itup_best = so->level_scans[best_level]->xs_itup;
                IndexTuple itup_i    = so->level_scans[i]->xs_itup;
                int cmp = lsm_compare_level_tuples(scan, itup_i, itup_best);

                if (dir == ForwardScanDirection ? cmp < 0 : cmp > 0)
                    best_level = i;
                else if (cmp == 0)
                {
                    /* Same key from two levels: lower-numbered (more recent) wins */
                    if (i < best_level)
                    {
                        advance_level_scan(so, best_level, dir);
                        best_level = i;
                    }
                    else
                    {
                        advance_level_scan(so, i, dir);
                    }
                }
            }
        }

        if (!any_active)
            return false;   /* no more tuples in any level */

        /* Retrieve the IndexTuple from the winning level's scan */
        {
            IndexScanDesc winner   = so->level_scans[best_level];
            IndexTuple    itup     = (IndexTuple) winner->xs_itup;
            bool          is_tomb  = lsm_is_tombstone(itup);

            if (is_tomb)
            {
                /*
                 * This key has been deleted.  We must:
                 *   1. Suppress the tombstone itself.
                 *   2. Suppress any live copy of the same key from deeper levels.
                 */
                IndexTuple tomb_itup = winner->xs_itup;

                for (int j = best_level + 1; j < so->num_levels; j++)
                {
                    if (so->have_current[j])
                    {
                        IndexTuple deep_itup = so->level_scans[j]->xs_itup;
                        if (lsm_compare_level_tuples(scan, tomb_itup, deep_itup) == 0)
                        {
                            advance_level_scan(so, j, dir);   /* suppress this live copy */
                        }
                    }
                }

                /* Advance the level that held the tombstone */
                advance_level_scan(so, best_level, dir);
                continue;   /* try the next tuple */
            }

            /*
             * We have a live, non-tombstoned tuple.  Return it.
             */
            scan->xs_heaptid = so->current_tids[best_level];
            scan->xs_recheck = false;   /* nbtree already checked predicates */

            /* Advance this level so the next call gets the following tuple */
            advance_level_scan(so, best_level, dir);

            return true;
        }
    }
}


/* -------------------------------------------------------------------------
 * Bloom-filter-accelerated point lookup
 * -------------------------------------------------------------------------
 *
 * Before opening a B-tree scan on a level, check that level's bloom filter.
 * If the filter reports the key is definitely absent, skip the level entirely.
 * This collapses the average read amplification from O(L) to O(1) for
 * point queries when bloom filters are well-tuned.
 *
 * This is called from lsmbeginscan when the scan has equality predicates.
 */
bool
lsm_bloom_can_skip_level(LsmState *state, int level,
                          Datum *values, bool *isnull,
                          Relation index)
{
    LsmBloomFilter *bf = state->blooms[level];
    IndexTuple      probe;
    bool            might_contain;

    if (bf == NULL)
        return false;   /* no bloom filter → must search */

    /* Form a tuple to get a canonical byte representation for hashing */
    probe = index_form_tuple(RelationGetDescr(index), values, isnull);
    might_contain = lsm_bloom_test_itup(bf, probe);
    pfree(probe);

    /* If bloom says "definitely not", we can skip */
    return !might_contain;
}
