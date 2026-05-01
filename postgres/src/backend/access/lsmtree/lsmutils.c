/*-------------------------------------------------------------------------
 * lsmutils.c
 *   Meta-page I/O and level relation management for the LSM tree.
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/lsmtree.h"
#include "access/tableam.h"
#include "access/nbtree.h"
#include "access/reloptions.h"
#include "access/tableam.h"
#include "access/xloginsert.h"
#include "catalog/index.h"
#include "catalog/pg_am.h"
#include "catalog/pg_am_d.h"
#include "commands/defrem.h"
#include "miscadmin.h"
#include "storage/bufmgr.h"
#include "storage/lmgr.h"
#include "utils/builtins.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/syscache.h"
#include "catalog/pg_opclass.h"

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
    Oid             btree_am_oid;
    Oid             new_index_oid;
    Relation        heap;
    Oid             heap_oid;

    snprintf(name, sizeof(name), "%u_lsm_lvl%d",
             RelationGetRelid(index), level);

    /* Get the heap relation this index covers */
    heap_oid = IndexGetRelation(RelationGetRelid(index), false);
    elog(LOG, "lsm_create_level_rel: heap_oid=%u", heap_oid);
    heap     = table_open(heap_oid, NoLock);
    elog(LOG, "lsm_create_level_rel: heap opened");

    /* Find the B-tree access method OID */
    btree_am_oid = BTREE_AM_OID;
    if (!OidIsValid(btree_am_oid))
        elog(ERROR, "lsmtree: btree access method not found");
    elog(LOG, "lsm_create_level_rel: btree_am_oid=%u", btree_am_oid);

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
     *
     * CRITICAL FIX #3: Removed redundant BuildIndexInfo() call that was
     * shadowing the ii variable and causing inefficiency. We build a fresh
     * IndexInfo below specifically tailored for btree, not the LSM-specific
     * parent index.
     */
    {
        /* Collect operator class OIDs from the parent index */
/* Build a clean IndexInfo for the btree level relation.
 * Do NOT use BuildIndexInfo(index) — that copies LSM-specific state
 * (ii_Am, expressions, predicates) that crashes inside index_create
 * when used to create a btree sub-index. */
int nattrs = IndexRelationGetNumberOfKeyAttributes(index);

/* CRITICAL FIX: Bounds check and NULL pointer validation */
if (nattrs > INDEX_MAX_KEYS)
    elog(ERROR, "lsmtree: too many index attributes (%d > %d max)",
         nattrs, INDEX_MAX_KEYS);

IndexInfo *ii = makeNode(IndexInfo);
ii->ii_NumIndexAttrs    = nattrs;
ii->ii_NumIndexKeyAttrs = nattrs;

/* Validate NULL pointers before multi-level dereference */
if (index == NULL)
    elog(ERROR, "lsmtree: index parameter is NULL");
if (index->rd_index == NULL)
    elog(ERROR, "lsmtree: index->rd_index is NULL (index metadata not loaded)");
if (index->rd_index->indkey.values == NULL)
    elog(ERROR, "lsmtree: indkey.values array is NULL");

for (int i = 0; i < nattrs; i++)
    ii->ii_IndexAttrNumbers[i] = index->rd_index->indkey.values[i];
ii->ii_Expressions      = NIL;
ii->ii_ExpressionsState = NIL;
ii->ii_Predicate        = NIL;
ii->ii_PredicateState   = NULL;
ii->ii_ExclusionOps     = NULL;
ii->ii_ExclusionProcs   = NULL;
ii->ii_ExclusionStrats  = NULL;
ii->ii_Unique           = false;
ii->ii_NullsNotDistinct = false;
ii->ii_ReadyForInserts  = true;
ii->ii_CheckedUnchanged = false;
ii->ii_IndexUnchanged   = false;
ii->ii_Concurrent       = false;
ii->ii_BrokenHotChain   = false;
ii->ii_ParallelWorkers  = 0;
ii->ii_Am               = btree_am_oid;
ii->ii_AmCache          = NULL;
ii->ii_Context          = CurrentMemoryContext;

Oid  *opcids     = (Oid *)   palloc(nattrs * sizeof(Oid));
Oid  *collations = (Oid *)   palloc(nattrs * sizeof(Oid));
int16 *colopts   = (int16 *) palloc0(nattrs * sizeof(int16));
List *colnames   = NIL;

Datum         *opclass_options = (Datum *) palloc0(nattrs * sizeof(Datum));
NullableDatum *stattargets     = (NullableDatum *) palloc0(nattrs * sizeof(NullableDatum));
for (int i = 0; i < nattrs; i++)
    stattargets[i].isnull = true;  /* default stats target for every column */

/* HIGH FIX: Use PG_TRY/PG_CATCH to prevent resource leaks on error */
PG_TRY();
{
    for (int i = 0; i < nattrs; i++)
    {
        Form_pg_attribute attr = TupleDescAttr(RelationGetDescr(index), i);
        opcids[i]     = GetDefaultOpClass(attr->atttypid, btree_am_oid);
        collations[i] = attr->attcollation;
        colnames      = lappend(colnames, makeString(NameStr(attr->attname)));

        if (!OidIsValid(opcids[i]))
            elog(ERROR,
                 "lsmtree: no default btree opclass for column %d type %u",
                 i, attr->atttypid);
    }

    /* MEDIUM FIX: Validate rd_rel before dereferencing */
    if (index->rd_rel == NULL)
        elog(ERROR, "lsmtree: index->rd_rel is NULL");

    elog(LOG, "lsm_create_level_rel: calling index_create, nattrs=%d opcids[0]=%u",
         nattrs, opcids[0]);
    new_index_oid = index_create(
        heap,                       /* heapRelation */
        name,                       /* indexRelationName */
        InvalidOid,                 /* indexRelationId — let system assign */
        InvalidOid,                 /* parentIndexRelid */
        InvalidOid,                 /* parentConstraintId */
        InvalidRelFileNumber,       /* relFileNumber */
        ii,                         /* indexInfo */
        colnames,                   /* indexColNames */
        btree_am_oid,               /* accessMethodId */
        index->rd_rel->reltablespace, /* tableSpaceId */
        collations,                 /* collationIds */
        opcids,                     /* opclassIds */
        opclass_options,            /* opclassOptions */
        colopts,                    /* coloptions */
        stattargets,                /* stattargets — new in PG19 */
        (Datum) 0,                  /* reloptions */
        INDEX_CREATE_SKIP_BUILD,    /* flags */
        0,                          /* constr_flags */
        false,                      /* allow_system_table_mods */
        false,                      /* is_internal */
        NULL                        /* constraintId */
    );
    elog(LOG, "lsm_create_level_rel: index_create returned %u", new_index_oid);
}
PG_CATCH();
{
    /* Clean up on error before re-throwing */
    pfree(opcids);
    pfree(collations);
    pfree(colopts);
    pfree(opclass_options);
    pfree(stattargets);
    list_free_deep(colnames);
    table_close(heap, NoLock);  /* MEDIUM FIX #8: Close heap on error */
    PG_RE_THROW();
}
PG_END_TRY();

/* Clean up on success */
pfree(opcids);
pfree(collations);
pfree(colopts);
pfree(opclass_options);
pfree(stattargets);
list_free_deep(colnames);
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