# IndexInfo Struct Initialization Analysis - PostgreSQL 19

## Executive Summary

The `lsmutils.c` code building an `IndexInfo` struct for btree level relations is **missing 5 critical field initializations** that are required by PostgreSQL 19. These uninitialized fields can cause crashes in `index_create()` or undefined behavior during index operations.

---

## All IndexInfo Fields (Complete List)

| Field | Type | PG19 Status | Current Value in lsmutils.c | Expected Value | Status |
|-------|------|------------|---------------------|-----------------|--------|
| `type` | `NodeTag` | ✓ All | Set by `makeNode()` | NodeTag | ✅ OK |
| `ii_NumIndexAttrs` | `int` | ✓ All | Set to `nattrs` | Count of columns | ✅ OK |
| `ii_NumIndexKeyAttrs` | `int` | ✓ All | Set to `nattrs` | Count of key columns | ✅ OK |
| `ii_IndexAttrNumbers[32]` | `AttrNumber[]` | ✓ All | Set in loop from `indkey.values` | Column OIDs | ✅ OK |
| `ii_Expressions` | `List*` | ✓ All | Set to `NIL` | List or NIL | ✅ OK |
| `ii_ExpressionsState` | `List*` | ✓ All | Set to `NIL` | List or NIL | ✅ OK |
| `ii_Predicate` | `List*` | ✓ All | Set to `NIL` | List or NIL | ✅ OK |
| `ii_PredicateState` | `ExprState*` | ✓ All | Set to `NULL` | ExprState or NULL | ✅ OK |
| `ii_ExclusionOps` | `Oid*` | ✓ All | Set to `NULL` | Oid array or NULL | ✅ OK |
| `ii_ExclusionProcs` | `Oid*` | ✓ All | Set to `NULL` | Oid array or NULL | ✅ OK |
| `ii_ExclusionStrats` | `uint16*` | ✓ All | Set to `NULL` | uint16 array or NULL | ✅ OK |
| `ii_UniqueOps` | `Oid*` | **PG19 NEW** | **NOT SET** | `NULL` | ❌ **MISSING** |
| `ii_UniqueProcs` | `Oid*` | **PG19 NEW** | **NOT SET** | `NULL` | ❌ **MISSING** |
| `ii_UniqueStrats` | `uint16*` | **PG19 NEW** | **NOT SET** | `NULL` | ❌ **MISSING** |
| `ii_Unique` | `bool` | ✓ All | Set to `false` | false (not unique index) | ✅ OK |
| `ii_NullsNotDistinct` | `bool` | ✓ All | Set to `false` | false | ✅ OK |
| `ii_ReadyForInserts` | `bool` | ✓ All | Set to `true` | true | ✅ OK |
| `ii_CheckedUnchanged` | `bool` | ✓ All | Set to `false` | false | ✅ OK |
| `ii_IndexUnchanged` | `bool` | ✓ All | Set to `false` | false | ✅ OK |
| `ii_Concurrent` | `bool` | ✓ All | Set to `false` | false | ✅ OK |
| `ii_BrokenHotChain` | `bool` | ✓ All | Set to `false` | false | ✅ OK |
| `ii_Summarizing` | `bool` | **PG19 NEW** | **NOT SET** | `false` | ❌ **MISSING** |
| `ii_WithoutOverlaps` | `bool` | **PG19 NEW** | **NOT SET** | `false` | ❌ **MISSING** |
| `ii_ParallelWorkers` | `int` | ✓ All | Set to `0` | 0 | ✅ OK |
| `ii_Am` | `Oid` | ✓ All | Set to `btree_am_oid` | Access method OID | ✅ OK |
| `ii_AmCache` | `void*` | ✓ All | Set to `NULL` | NULL | ✅ OK |
| `ii_Context` | `MemoryContext` | ✓ All | Set to `CurrentMemoryContext` | Memory context | ✅ OK |

---

## PostgreSQL 19 New Fields

PostgreSQL 19 introduced two new boolean fields to the IndexInfo struct:

### 1. `ii_Summarizing`
- **Location**: [execnodes.h](postgres/src/include/nodes/execnodes.h#L228)
- **Type**: `bool`
- **Purpose**: Indicates if this is a summarizing index (used for columnar scan operations)
- **Current lsmutils.c Value**: **NOT INITIALIZED** (undefined memory)
- **Expected Value**: `false` (btree level relations are not summarizing indexes)
- **Risk**: Uninitialized boolean can cause random behavior

### 2. `ii_WithoutOverlaps`
- **Location**: [execnodes.h](postgres/src/include/nodes/execnodes.h#L230)
- **Type**: `bool`
- **Purpose**: Indicates if this is a WITHOUT OVERLAPS unique constraint index
- **Current lsmutils.c Value**: **NOT INITIALIZED** (undefined memory)
- **Expected Value**: `false` (btree level relations use standard unique constraints)
- **Risk**: Executor may incorrectly handle speculative inserts

---

## Unique Constraint Fields (Present in All PG Versions)

These fields were present in earlier PostgreSQL versions but are not set in lsmutils.c.

### 1-3. Unique Constraint Arrays
- **Fields**: `ii_UniqueOps`, `ii_UniqueProcs`, `ii_UniqueStrats`
- **Type**: `Oid*`, `Oid*`, `uint16*` (parallel arrays)
- **Purpose**: Metadata for speculative inserts in unique indexes
- **Current lsmutils.c Value**: **NOT INITIALIZED** (undefined memory)
- **Expected Value**: All `NULL` (we're not using unique constraints)
- **Risk**: Random memory values could cause segfaults or memory corruption

---

## Code Comparison

### Current (Incorrect) Implementation
[lsmutils.c lines 218-246](postgres/src/backend/access/lsmtree/lsmutils.c#L218-L246):

```c
IndexInfo *ii = makeNode(IndexInfo);
ii->ii_NumIndexAttrs    = nattrs;
ii->ii_NumIndexKeyAttrs = nattrs;

// ... validation ...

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
// ❌ MISSING: ii_Summarizing, ii_WithoutOverlaps, ii_UniqueOps, ii_UniqueProcs, ii_UniqueStrats
```

### Proper Implementation (Using makeIndexInfo)
[makefuncs.c lines 834-876](postgres/src/backend/nodes/makefuncs.c#L834-L876):

```c
IndexInfo *makeIndexInfo(int numattrs, int numkeyattrs, Oid amoid, List *expressions,
        List *predicates, bool unique, bool nulls_not_distinct,
        bool isready, bool concurrent, bool summarizing,
        bool withoutoverlaps)
{
    IndexInfo *n = makeNode(IndexInfo);
    
    n->ii_NumIndexAttrs = numattrs;
    n->ii_NumIndexKeyAttrs = numkeyattrs;
    n->ii_Unique = unique;
    n->ii_NullsNotDistinct = nulls_not_distinct;
    n->ii_ReadyForInserts = isready;
    n->ii_CheckedUnchanged = false;
    n->ii_IndexUnchanged = false;
    n->ii_Concurrent = concurrent;
    n->ii_Summarizing = summarizing;          // ✅ SET
    n->ii_WithoutOverlaps = withoutoverlaps;  // ✅ SET
    
    // ... expressions and predicates ...
    
    n->ii_ExclusionOps = NULL;
    n->ii_ExclusionProcs = NULL;
    n->ii_ExclusionStrats = NULL;
    
    n->ii_UniqueOps = NULL;      // ✅ SET
    n->ii_UniqueProcs = NULL;    // ✅ SET
    n->ii_UniqueStrats = NULL;   // ✅ SET
    
    n->ii_BrokenHotChain = false;
    n->ii_ParallelWorkers = 0;
    
    n->ii_Am = amoid;
    n->ii_AmCache = NULL;
    n->ii_Context = CurrentMemoryContext;
    
    return n;
}
```

---

## Crash Risk Analysis

### Why These Uninitialized Fields Matter

1. **Memory Safety**: Uninitialized stack memory contains garbage values
2. **Executor Code**: These fields are checked in [execIndexing.c](postgres/src/backend/executor/execIndexing.c):
   - Line 376: `if ((flags & EIIT_ONLY_SUMMARIZING) && !indexInfo->ii_Summarizing)`
   - Line 745: `if (indexInfo->ii_WithoutOverlaps)`
3. **Undefined Behavior**: Random boolean values cause:
   - Incorrect branch selection in conditionals
   - Memory access to garbage pointers (for `ii_UniqueOps`, etc.)
   - Segmentation faults

---

## Summary of Issues

| Issue | Severity | Impact | Fix |
|-------|----------|--------|-----|
| `ii_Summarizing` uninitialized | **HIGH** | Random behavior in summarizing index checks | Add: `ii->ii_Summarizing = false;` |
| `ii_WithoutOverlaps` uninitialized | **HIGH** | Random behavior in executor | Add: `ii->ii_WithoutOverlaps = false;` |
| `ii_UniqueOps` uninitialized | **HIGH** | Possible segfault if accessed | Add: `ii->ii_UniqueOps = NULL;` |
| `ii_UniqueProcs` uninitialized | **HIGH** | Possible segfault if accessed | Add: `ii->ii_UniqueProcs = NULL;` |
| `ii_UniqueStrats` uninitialized | **HIGH** | Possible segfault if accessed | Add: `ii->ii_UniqueStrats = NULL;` |

---

## Recommended Fix

Add these 5 lines after line 246 in [lsmutils.c](postgres/src/backend/access/lsmtree/lsmutils.c#L246):

```c
ii->ii_Summarizing      = false;      // NEW - PG19 field
ii->ii_WithoutOverlaps  = false;      // NEW - PG19 field
ii->ii_UniqueOps        = NULL;       // Speculative insert operators
ii->ii_UniqueProcs      = NULL;       // Speculative insert functions
ii->ii_UniqueStrats     = NULL;       // Speculative insert strategies
```

**Insert Location**: After the line `ii->ii_Context = CurrentMemoryContext;`

---

## Version History

- **PostgreSQL 18 and earlier**: No `ii_Summarizing` or `ii_WithoutOverlaps`
- **PostgreSQL 19+**: Both fields added for columnar storage and WITHOUT OVERLAPS support
- **Current Code**: Built for PostgreSQL 19devel but missing new field initialization

