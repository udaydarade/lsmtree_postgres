/*-------------------------------------------------------------------------
 * lsminsert.c
 *   LSM tree insert path.
 *
 * All inserts go to L0 (the "memtable" equivalent — a small B-tree that
 * absorbs writes cheaply).  After every insert we check whether L0 has
 * exceeded its threshold.  If so, lsm_maybe_compact() fires a synchronous
 * merge of L0→L1.  The cascade continues: if L1 is now full, L1→L2, etc.
 *
 * Tombstones:
 *   A DELETE is represented as a tombstone — an index tuple with a special
 *   flag bit set in the first byte of the datum.  The compaction pass
 *   recognises tombstones and discards them (along with the matching live
 *   key) rather than copying them to the next level, achieving physical
 *   deletion.
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include <math.h>

#include "access/lsmtree.h"
#include "access/nbtree.h"
#include "access/tableam.h"
#include "catalog/index.h"
#include "storage/bufmgr.h"
#include "storage/lmgr.h"
#include "utils/memutils.h"
#include "utils/rel.h"


/* -------------------------------------------------------------------------
 * Tombstone encoding
 * -------------------------------------------------------------------------
 *
 * We store tombstones as regular index tuples with a sentinel value in the
 * first attribute (an int2 "lsm_tomb" column that the AM adds internally).
 * A simpler alternative — used here — is to set a flag bit in the tuple's
 * t_info field.  This avoids changing the index column count but requires
 * us to handle the bit on every tuple read.
 *
 * t_info layout (16 bits):
 *   [15]    = LSM_TOMB_FLAG (our tombstone marker)
 *   [14:0]  = standard IndexTupleData size bits
 */

static IndexTuple
lsm_make_tombstone(IndexTuple orig)
{
    IndexTuple tomb = CopyIndexTuple(orig);
    tomb->t_info |= LSM_TOMB_FLAG;
    return tomb;
}

bool
lsm_is_tombstone(IndexTuple itup)
{
    return (itup->t_info & LSM_TOMB_FLAG) != 0;
}


/* -------------------------------------------------------------------------
 * lsm_do_insert
 * -------------------------------------------------------------------------
 *
 * Insert a key into L0.  If is_tombstone is true we tag the tuple as a
 * delete marker.
 *
 * Returns true if the key was successfully inserted (always, for non-unique
 * indexes).
 */
bool
lsm_do_insert(Relation index,
              Datum *values, bool *isnull,
              ItemPointer ht_ctid,
              Relation heapRel,
              bool is_tombstone)
{
    LsmState   *state   = lsm_get_state(index);
    Relation    l0      = state->level_rels[0];
    IndexInfo  *ii;
    bool        result;

    /*
     * Build an index tuple from the provided datums.
     * btinsert() normally does this internally, but we need the tuple object
     * if we want to tag it as a tombstone before inserting.
     */
    ii = BuildIndexInfo(index);

    if (is_tombstone)
    {
        /*
         * Build the tuple ourselves so we can set LSM_TOMB_FLAG in t_info.
         * We then bypass btinsert (which would reform the tuple and lose the
         * flag) and call _bt_doinsert directly with the pre-formed tuple.
         * This is legitimate because we are inside the PostgreSQL source tree
         * and share the same link unit as nbtree.
         *
         * Use l0's descriptor (the level relation), not index's descriptor
         * (the parent LSM relation), because we are inserting into l0.
         */
        IndexTuple itup = index_form_tuple(RelationGetDescr(l0),
                                           values, isnull);
        itup->t_info |= LSM_TOMB_FLAG;
        itup->t_tid   = *ht_ctid;

        result = _bt_doinsert(l0, itup, UNIQUE_CHECK_NO, false, heapRel);

        pfree(itup);
        state->level_nentries[0]++;
    }
    else
    {
        /* Normal insert into L0 via the real nbtree insert */
        result = btinsert(l0, values, isnull, ht_ctid,
                          heapRel,
                          UNIQUE_CHECK_NO, false, ii);
        state->level_nentries[0]++;

        /* Update bloom filter for L0 if enabled */
        if (state->blooms[0] != NULL)
        {
            IndexTuple itup = index_form_tuple(RelationGetDescr(index),
                                               values, isnull);
            lsm_bloom_add_itup(state->blooms[0], itup);
            pfree(itup);
        }
    }

    /* Sync entry count to meta-page (we do this lazily every N inserts
     * in a real implementation to avoid per-insert I/O; shown simplified). */
    {
        Buffer          mb;
        LsmMetaPage     meta;
        LsmMetaPageData new_meta;

        meta = lsm_get_metapage(index, &mb, BUFFER_LOCK_EXCLUSIVE);
        memcpy(&new_meta, meta, sizeof(LsmMetaPageData));
        UnlockReleaseBuffer(mb);

        new_meta.level_nentries[0] = state->level_nentries[0];
        new_meta.total_inserts++;
        lsm_update_metapage(index, &new_meta);
    }

    /* Check if L0 needs compacting */
    lsm_maybe_compact(index, state, 0);

    return result;
}


/* -------------------------------------------------------------------------
 * lsm_maybe_compact
 * -------------------------------------------------------------------------
 *
 * Check level `level`.  If it has exceeded its entry threshold, compact it
 * into level+1.  Then recursively check level+1, etc.
 *
 * This implements the "leveled" compaction strategy: each level is at most
 * SIZE_RATIO times larger than the one above it.
 */
void
lsm_maybe_compact(Relation index, LsmState *state, int level)
{
    if (level >= LSM_MAX_LEVELS - 1)
        return;  /* already at the deepest level */

    if (state->level_nentries[level] < state->level_max_entries[level])
        return;  /* not yet full */

    elog(DEBUG1, "lsmtree: compacting level %d → %d (entries: %ld, max: %ld)",
         level, level + 1,
         state->level_nentries[level],
         state->level_max_entries[level]);

    /*
     * Create L(level+1) if it doesn't exist yet.
     */
    if (state->level_rels[level + 1] == NULL)
    {
        Relation new_level = lsm_create_level_rel(index, level + 1);

        Buffer          mb;
        LsmMetaPage     meta;
        LsmMetaPageData new_meta;

        meta = lsm_get_metapage(index, &mb, BUFFER_LOCK_EXCLUSIVE);
        memcpy(&new_meta, meta, sizeof(LsmMetaPageData));
        UnlockReleaseBuffer(mb);

        new_meta.level_relids[level + 1]     = RelationGetRelid(new_level);
        new_meta.level_nentries[level + 1]   = 0;
        new_meta.level_max_entries[level + 1] =
            LSM_LEVEL_MAX_ENTRIES(level + 1);
        new_meta.num_levels = Max(new_meta.num_levels, level + 2);

        lsm_update_metapage(index, &new_meta);

        state->level_rels[level + 1]        = new_level;
        state->level_max_entries[level + 1] =
            LSM_LEVEL_MAX_ENTRIES(level + 1);
        state->num_levels = new_meta.num_levels;
    }

    /* Merge level → level+1 */
    lsm_compact_levels(index, level, level + 1);

    /*
     * After compaction, level is empty — drop its relation and reset counters.
     * (lsm_compact_levels rebuilds level+1 with the merged content, then
     *  we drop the old level-i relation.)
     */
    if (state->level_rels[level] != NULL)
    {
        relation_close(state->level_rels[level], NoLock);
        state->level_rels[level] = NULL;
    }
    lsm_drop_level_rel(index, level);

    /* Recreate an empty L0 (or Li) for future inserts */
    {
        Relation fresh = lsm_create_level_rel(index, level);

        Buffer          mb;
        LsmMetaPage     meta;
        LsmMetaPageData new_meta;

        meta = lsm_get_metapage(index, &mb, BUFFER_LOCK_EXCLUSIVE);
        memcpy(&new_meta, meta, sizeof(LsmMetaPageData));
        UnlockReleaseBuffer(mb);

        new_meta.level_relids[level]  = RelationGetRelid(fresh);
        new_meta.level_nentries[level] = 0;
        lsm_update_metapage(index, &new_meta);

        state->level_rels[level]    = fresh;
        state->level_nentries[level] = 0;
    }

    /* Cascade: check if level+1 now needs compacting */
    {
        Buffer      mb;
        LsmMetaPage mp = lsm_get_metapage(index, &mb, BUFFER_LOCK_SHARE);
        state->level_nentries[level + 1] = mp->level_nentries[level + 1];
        UnlockReleaseBuffer(mb);
    }

    lsm_maybe_compact(index, state, level + 1);
}
