/*-------------------------------------------------------------------------
 * lsmutils.c
 *   Meta-page I/O and level relation management for the LSM tree.
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/lsmtree.h"
#include "access/nbtree.h"
#include "access/reloptions.h"
#include "access/tableam.h"
#include "access/xloginsert.h"
#include "catalog/index.h"
#include "catalog/pg_am.h"
#include "commands/defrem.h"
#include "miscadmin.h"
#include "storage/bufmgr.h"
#include "storage/lmgr.h"
#include "utils/builtins.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/syscache.h"

/* -------------------------------------------------------------------------
 * lsm_get_metapage
 * -------------------------------------------------------------------------
 */
LsmMetaPage
lsm_get_metapage(Relation index, Buffer *buf_out, int lockmode)
{
    Buffer      buf;
    Page        page;
    LsmMetaPage meta;

    buf  = ReadBuffer(index, LSM_METAPAGE_BLKNO_FIXED);
    LockBuffer(buf, lockmode);
    page = BufferGetPage(buf);
    meta = LSM_METAPAGE(page);

    if (!LSM_IS_METAPAGE_VALID(meta))
        elog(ERROR, "lsmtree: corrupt meta-page on index \"%s\"",
             RelationGetRelationName(index));

    *buf_out = buf;
    return meta;
}

/* -------------------------------------------------------------------------
 * lsm_update_metapage
 * -------------------------------------------------------------------------
 */
void
lsm_update_metapage(Relation index, LsmMetaPageData *new_meta)
{
    Buffer  buf;
    Page    page;

    buf  = ReadBuffer(index, LSM_METAPAGE_BLKNO_FIXED);
    LockBuffer(buf, BUFFER_LOCK_EXCLUSIVE);
    page = BufferGetPage(buf);

    START_CRIT_SECTION();
    memcpy(PageGetContents(page), new_meta, sizeof(LsmMetaPageData));
    MarkBufferDirty(buf);
    if (RelationNeedsWAL(index))
        log_newpage_buffer(buf, true);
    END_CRIT_SECTION();

    UnlockReleaseBuffer(buf);
}

/* -------------------------------------------------------------------------
 * lsm_get_state
 *   Return (and cache in rd_amcache) the in-memory LsmState.
 * -------------------------------------------------------------------------
 */
LsmState *
lsm_get_state(Relation index)
{
    LsmState       *state;
    MemoryContext   old;
    Buffer          mb;
    LsmMetaPage     meta;
    Oid             relids[LSM_MAX_LEVELS];
    bool            bloom_enabled[LSM_MAX_LEVELS];

    if (index == NULL)
        return NULL;

    state = (LsmState *) index->rd_amcache;
    if (state != NULL)
        return state;

    /* Allocate in the index's memory context */
    old   = MemoryContextSwitchTo(index->rd_indexcxt);
    state = (LsmState *) palloc0(sizeof(LsmState));
    state->context   = index->rd_indexcxt;
    state->index_oid = RelationGetRelid(index);
    MemoryContextSwitchTo(old);

    /* Read meta-page */
    meta = lsm_get_metapage(index, &mb, BUFFER_LOCK_SHARE);
    state->num_levels = meta->num_levels;
    for (int i = 0; i < LSM_MAX_LEVELS; i++)
    {
        state->level_nentries[i]    = meta->level_nentries[i];
        state->level_max_entries[i] = meta->level_max_entries[i];
        relids[i]                   = meta->level_relids[i];
        bloom_enabled[i]            = meta->bloom_enabled[i];
    }
    UnlockReleaseBuffer(mb);

    /* Open sub-B-tree relations */
    for (int i = 0; i < state->num_levels; i++)
    {
        if (OidIsValid(relids[i]))
            state->level_rels[i] = index_open(relids[i],
                                               RowExclusiveLock);
    }

    /* Load bloom filters */
    for (int i = 0; i < state->num_levels; i++)
    {
        if (bloom_enabled[i])
            state->blooms[i] = lsm_bloom_load(index, i);
    }

    index->rd_amcache = state;
    return state;
}

void
lsm_open_level_rels(LsmState *state)
{
    /* Handled inside lsm_get_state */
}

void
lsm_close_level_rels(LsmState *state)
{
    for (int i = 0; i < LSM_MAX_LEVELS; i++)
    {
        if (state->level_rels[i] != NULL)
        {
            index_close(state->level_rels[i], NoLock);
            state->level_rels[i] = NULL;
        }
    }
}

/* -------------------------------------------------------------------------
 * lsm_create_level_rel
 *   Create an internal B-tree index relation to back one LSM level.
 *
 *   We use index_create() with the same IndexInfo as the parent LSM index
 *   but with a generated name and marked as not visible to the user.
 * -------------------------------------------------------------------------
 */
Relation
lsm_create_level_rel(Relation index, int level)
{
    char            name[NAMEDATALEN];
    IndexInfo      *ii;
    Oid             btree_am_oid;
    Oid             new_index_oid;
    Relation        heap;
    Oid             heap_oid;

    snprintf(name, sizeof(name), "%u_lsm_lvl%d",
             RelationGetRelid(index), level);

    /* Get the heap relation this index covers */
    heap_oid = IndexGetRelation(RelationGetRelid(index), false);
    heap     = table_open(heap_oid, NoLock);

    /* Build an IndexInfo matching the parent LSM index */
    ii = BuildIndexInfo(index);

    /* Find the B-tree access method OID */
    btree_am_oid = GetSysCacheOid1(AMNAME, Anum_pg_am_oid,
                                   CStringGetDatum("btree"));
    if (!OidIsValid(btree_am_oid))
        elog(ERROR, "lsmtree: btree access method not found");

    /*
     * index_create() parameters (PostgreSQL 15+ signature):
     *   heapRelation, indexRelationName, indexRelationId,
     *   parentIndexRelid, parentConstraintId,
     *   relFileNumber, indexInfo, indexColNames,
     *   accessMethodObjectId, tableSpaceId,
     *   collationIds, opclassIds, coloptions, opclassOptions,
     *   reloptions, flags, constr_flags,
     *   allow_system_table_mods, is_internal, constraintId
     *
     * Use INDEX_CREATE_SKIP_BUILD so the level starts empty.
     * Use INDEX_CREATE_IS_INTERNAL to hide it from pg_stat_user_indexes.
     */
    {
        /* Collect operator class OIDs from the parent index */
        int         nattrs   = ii->ii_NumIndexAttrs;
        Oid        *collations = index->rd_indcollation;
        Oid        *opcids;
        int16      *colopts;
        List       *colnames = NIL;

        opcids  = (Oid *)   palloc(nattrs * sizeof(Oid));
        colopts = (int16 *) palloc(nattrs * sizeof(int16));

        for (int i = 0; i < nattrs; i++)
        {
            opcids[i]  = index->rd_opfamily[i]; /* reuse parent opfamilies */
            colopts[i] = 0;
            colnames   = lappend(colnames,
                                 makeString(NameStr(
                                     TupleDescAttr(RelationGetDescr(index), i)
                                         ->attname)));
        }

        new_index_oid = index_create(
            heap,
            name,
            InvalidOid,         /* let system assign OID */
            InvalidOid,         /* no parent index */
            InvalidOid,         /* no parent constraint */
            InvalidRelFileNumber,
            ii,
            colnames,
            btree_am_oid,
            index->rd_rel->reltablespace,
            collations,
            opcids,
            NULL,               /* no opclass options */
            colopts,
            NULL,               /* no stat targets */
            (Datum) 0,          /* no reloptions */
            INDEX_CREATE_SKIP_BUILD,
            0,                  /* no constraint flags */
            false,              /* allow_system_table_mods */
            true,               /* is_internal */
            NULL                /* no constraintId out */
        );

        pfree(opcids);
        pfree(colopts);
    }

    table_close(heap, NoLock);

    if (!OidIsValid(new_index_oid))
        elog(ERROR, "lsmtree: failed to create level %d relation", level);

    return index_open(new_index_oid, RowExclusiveLock);
}

/* -------------------------------------------------------------------------
 * lsm_drop_level_rel
 *   Drop the B-tree relation backing one LSM level.
 *   Caller must have closed the relation already (see FIX 10).
 * -------------------------------------------------------------------------
 */
void
lsm_drop_level_rel(Relation index, int level)
{
    LsmState *state = (LsmState *) index->rd_amcache;
    Oid       relid;

    if (state == NULL)
        return;

    /* state->level_rels[level] must be NULL here (closed by caller) */
    Assert(state->level_rels[level] == NULL);

    /* Re-read relid from meta-page since the cached relation is gone */
    {
        Buffer      mb;
        LsmMetaPage meta = lsm_get_metapage(index, &mb,
                                             BUFFER_LOCK_SHARE);
        relid = meta->level_relids[level];
        UnlockReleaseBuffer(mb);
    }

    if (!OidIsValid(relid))
        return;

    index_drop(relid, false, false);
}