/*-------------------------------------------------------------------------
 * lsmbgworker.c
 *   Background worker for asynchronous LSM compaction.  [BONUS FEATURE]
 *
 * Without a background worker, compaction blocks the inserting transaction
 * (synchronous compaction in lsminsert.c).  This worker decouples compaction
 * from the insert path:
 *
 *   Insert transaction:
 *     1. Insert into L0.
 *     2. If L0 is full, set a flag in shared memory and signal the worker.
 *     3. Return immediately (fast path, no compaction latency).
 *
 *   Background worker:
 *     1. Sleep on a latch.
 *     2. Wake when signalled (or on timeout).
 *     3. For each LSM index that needs compaction, open the index and call
 *        lsm_compact_levels().
 *     4. Go back to sleep.
 *
 * Shared memory layout
 * --------------------
 *   LsmSharedState is allocated in the main shared-memory segment.
 *   It holds a list of index OIDs that need compaction and a latch
 *   for the worker to sleep on.
 *
 * Registration
 * ------------
 *   The worker is registered in _PG_init() (module load hook).
 *   PostgreSQL starts it automatically when the first LSM index is created
 *   via pg_background_worker / RegisterDynamicBackgroundWorker().
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include "access/lsmtree.h"
#include "access/xact.h"
#include "catalog/index.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "pgstat.h"
#include "postmaster/bgworker.h"
#include "storage/ipc.h"
#include "storage/latch.h"
#include "storage/lwlock.h"
#include "storage/proc.h"
#include "storage/shmem.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/resowner.h"
#include "utils/snapmgr.h"
#include "utils/wait_event.h"


/* -------------------------------------------------------------------------
 * Shmem startup hook
 * -------------------------------------------------------------------------
 */

static shmem_startup_hook_type prev_shmem_startup_hook = NULL;

/* Signal handler for SIGTERM in background worker */
static void
lsm_sigterm_handler(SIGNAL_ARGS)
{
    int         save_errno = errno;

    SetLatch(MyLatch);
    if (MyProc)
        InterruptPending = true;

    errno = save_errno;
}


/* -------------------------------------------------------------------------
 * Shared memory
 * -------------------------------------------------------------------------
 */

#define LSM_BGW_MAX_PENDING 64  /* max queued compaction requests */

typedef struct LsmCompactRequest
{
    Oid     database_oid;
    Oid     index_oid;
    int     level;              /* compact this level → level+1 */
    bool    valid;
} LsmCompactRequest;

typedef struct LsmSharedState
{
    LWLock              lock;
    Latch              *worker_latch;   /* set by insert; wait by worker */
    int                 nrequests;
    LsmCompactRequest   requests[LSM_BGW_MAX_PENDING];
} LsmSharedState;

static LsmSharedState *lsm_shared = NULL;   /* points into shared memory */

/* Wait event for LSM background worker */
static uint32 lsm_wait_event_info = 0;


/* -------------------------------------------------------------------------
 * Shmem hooks
 * -------------------------------------------------------------------------
 */

static Size
lsm_shmem_size(void)
{
    return sizeof(LsmSharedState);
}

static void
lsm_shmem_startup(void)
{
    bool found;

    if (prev_shmem_startup_hook)
        prev_shmem_startup_hook();

    LWLockAcquire(AddinShmemInitLock, LW_EXCLUSIVE);
    lsm_shared = (LsmSharedState *)
        ShmemInitStruct("lsm_shared", sizeof(LsmSharedState), &found);

    if (!found)
    {
        memset(lsm_shared, 0, sizeof(LsmSharedState));
        LWLockInitialize(&lsm_shared->lock, LWLockNewTrancheId("lsm"));
        lsm_shared->worker_latch = NULL;
        lsm_shared->nrequests    = 0;
    }
    LWLockRelease(AddinShmemInitLock);
}


/* -------------------------------------------------------------------------
 * Request API  (called from insert path when L0 is full)
 * -------------------------------------------------------------------------
 */

/*
 * lsm_request_compact
 *   Queue a compaction request from an inserting transaction.
 *   Does not block: if the queue is full the caller falls back to
 *   synchronous compaction.
 *
 *   Returns true if the request was queued, false if the queue is full.
 */
bool
lsm_request_compact(Oid index_oid, int level)
{
    bool queued = false;

    if (lsm_shared == NULL)
        return false;   /* shared memory not initialised */

    LWLockAcquire(&lsm_shared->lock, LW_EXCLUSIVE);

    if (lsm_shared->nrequests < LSM_BGW_MAX_PENDING)
    {
        LsmCompactRequest *req =
            &lsm_shared->requests[lsm_shared->nrequests++];
        req->database_oid = MyDatabaseId;
        req->index_oid    = index_oid;
        req->level        = level;
        req->valid        = true;
        queued = true;
    }

    LWLockRelease(&lsm_shared->lock);

    /* Signal the background worker to wake up */
    if (queued && lsm_shared->worker_latch != NULL)
        SetLatch(lsm_shared->worker_latch);

    return queued;
}


/* -------------------------------------------------------------------------
 * Background worker main loop
 * -------------------------------------------------------------------------
 */

void
lsm_bgworker_main(Datum main_arg)
{
    uint32 wait_event_info;

    /* Set up signal handling */
    pqsignal(SIGTERM, lsm_sigterm_handler);
    pqsignal(SIGHUP, SIG_IGN);
    BackgroundWorkerUnblockSignals();

    elog(LOG, "lsm background compaction worker started");

    /* Initialize the wait event for this worker */
#if PG_VERSION_NUM >= 160000
    wait_event_info = WaitEventExtensionNew("LSMCompaction");
#else
    wait_event_info = WAIT_EVENT_EXTENSION;
#endif

    /* Register our latch in shared memory so inserts can signal us */
    LWLockAcquire(&lsm_shared->lock, LW_EXCLUSIVE);
    lsm_shared->worker_latch = &MyProc->procLatch;
    LWLockRelease(&lsm_shared->lock);

    /* Main loop */
    for (;;)
    {
        LsmCompactRequest pending[LSM_BGW_MAX_PENDING];
        int               npending = 0;
        Oid               connected_db = InvalidOid;

        /* Sleep until signalled or 30-second timeout */
        WaitLatch(&MyProc->procLatch,
                  WL_LATCH_SET | WL_TIMEOUT | WL_EXIT_ON_PM_DEATH,
                  30000L,   /* 30 seconds */
                  wait_event_info);
        ResetLatch(&MyProc->procLatch);

        CHECK_FOR_INTERRUPTS();

        /* Drain the request queue */
        LWLockAcquire(&lsm_shared->lock, LW_EXCLUSIVE);
        npending = lsm_shared->nrequests;
        memcpy(pending, lsm_shared->requests,
               npending * sizeof(LsmCompactRequest));
        lsm_shared->nrequests = 0;
        LWLockRelease(&lsm_shared->lock);

        if (npending == 0)
            continue;

        /* Find the first valid database OID to connect to */
        for (int i = 0; i < npending; i++)
        {
            if (pending[i].valid && OidIsValid(pending[i].database_oid))
            {
                connected_db = pending[i].database_oid;
                break;
            }
        }

        if (!OidIsValid(connected_db))
            continue;

        /* Connect once to the database of the first valid request */
        BackgroundWorkerInitializeConnectionByOid(connected_db,
                                                  InvalidOid, 0);

        /* Process each pending compaction request for this database */
        for (int i = 0; i < npending; i++)
        {
            LsmCompactRequest *req = &pending[i];
            Relation           idx;

            if (!req->valid || !OidIsValid(req->index_oid))
                continue;

            /* Skip requests from other databases in the same batch */
            if (req->database_oid != connected_db)
                continue;

            StartTransactionCommand();
            PushActiveSnapshot(GetTransactionSnapshot());

            PG_TRY();
            {
                idx = index_open(req->index_oid, RowExclusiveLock);

                elog(DEBUG1,
                     "lsm bgworker: compacting L%d → L%d on index %u",
                     req->level, req->level + 1, req->index_oid);

                lsm_compact_levels(idx, req->level, req->level + 1);

                index_close(idx, RowExclusiveLock);
            }
            PG_CATCH();
            {
                elog(WARNING,
                     "lsm bgworker: compaction failed for index %u level %d",
                     req->index_oid, req->level);
                FlushErrorState();
            }
            PG_END_TRY();

            PopActiveSnapshot();
            CommitTransactionCommand();
        }
    }
}


/* -------------------------------------------------------------------------
 * Module init — register bgworker and shmem hooks
 * -------------------------------------------------------------------------
 * NOTE: This is disabled for Phase 2-3 testing. The background worker
 * is a BONUS feature. Core LSM functionality works synchronously.
 */

/*
void
_PG_init(void)
{
    BackgroundWorker worker;

    if (!process_shared_preload_libraries_in_progress)
        ereport(ERROR,
                (errmsg("lsmtree must be loaded via shared_preload_libraries")));

    // Shmem hooks
    RequestAddinShmemSpace(lsm_shmem_size());
    prev_shmem_startup_hook = shmem_startup_hook;
    shmem_startup_hook = lsm_shmem_startup;

    // Background worker descriptor
    memset(&worker, 0, sizeof(worker));
    worker.bgw_flags        = BGWORKER_SHMEM_ACCESS |
                              BGWORKER_BACKEND_DATABASE_CONNECTION;
    worker.bgw_start_time   = BgWorkerStart_RecoveryFinished;
    worker.bgw_restart_time = 5;    // restart 5s after crash
    snprintf(worker.bgw_library_name, BGW_MAXLEN, "lsmtree");
    snprintf(worker.bgw_function_name, BGW_MAXLEN, "lsm_bgworker_main");
    snprintf(worker.bgw_name, BGW_MAXLEN, "lsm compaction worker");
    snprintf(worker.bgw_type, BGW_MAXLEN, "lsm compaction worker");
    worker.bgw_main_arg     = Int32GetDatum(0);
    worker.bgw_notify_pid   = 0;

    RegisterBackgroundWorker(&worker);

    elog(LOG, "lsmtree: registered background compaction worker");
}
*/

