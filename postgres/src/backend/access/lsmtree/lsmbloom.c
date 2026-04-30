/*-------------------------------------------------------------------------
 * lsmbloom.c
 *   Bloom filter implementation for LSM tree levels.  [BONUS FEATURE]
 *
 * Why bloom filters matter for LSM trees
 * ----------------------------------------
 * Without bloom filters, a point-lookup must probe every level's B-tree
 * until the key is found (or all levels are exhausted).  With a well-tuned
 * bloom filter per level the expected number of B-tree descents for a
 * "negative" lookup (key not in that level) collapses to nearly zero.
 *
 * For a filter with m bits per key and k hash functions:
 *   false-positive rate ≈ (1 - e^(-kn/m))^k
 * With m=10, k=7, n keys:  FPR ≈ 0.8%
 *
 * Implementation
 * --------------
 * We use the Kirsch-Mitzenmacher double-hashing trick to simulate k
 * independent hash functions from just two base hashes (h1, h2):
 *   g_i(x) = h1(x) + i * h2(x)   mod m
 *
 * The bit array is stored in memory (LsmBloomFilter.data) and persisted
 * to the LSM index file in dedicated overflow pages recorded in the
 * meta-page (bloom_startblk[level]).
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include <math.h>

#include "access/lsmtree.h"
#include "access/xloginsert.h"
#include "common/hashfn.h"
#include "miscadmin.h"
#include "storage/bufmgr.h"
#include "utils/memutils.h"
#include "utils/rel.h"


/* -------------------------------------------------------------------------
 * Low-level bit manipulation
 * -------------------------------------------------------------------------
 */

static inline void
bloom_set_bit(uint8 *data, int64 bit_pos)
{
    data[bit_pos / 8] |= (uint8)(1 << (bit_pos % 8));
}

static inline bool
bloom_get_bit(const uint8 *data, int64 bit_pos)
{
    return (data[bit_pos / 8] >> (bit_pos % 8)) & 1;
}


/* -------------------------------------------------------------------------
 * Hash functions
 * -------------------------------------------------------------------------
 *
 * We compute two 64-bit hashes of the key (using pg's hash_any_extended)
 * and derive all k probes via double hashing.
 */

static void
bloom_hashes(const char *key, int keylen,
             uint64 *h1_out, uint64 *h2_out)
{
    /* First hash: seed = 0 */
    *h1_out = DatumGetUInt64(
        hash_any_extended((const unsigned char *) key, keylen, 0));

    /* Second hash: seed = h1 (avalanche to get independence) */
    *h2_out = DatumGetUInt64(
        hash_any_extended((const unsigned char *) key, keylen, *h1_out));

    /* Ensure h2 is odd so it is coprime with the filter size (power-of-2) */
    *h2_out |= 1;
}


/* -------------------------------------------------------------------------
 * Public API
 * -------------------------------------------------------------------------
 */

/*
 * lsm_bloom_create
 *   Allocate a new in-memory bloom filter sized for expected_entries keys.
 */
LsmBloomFilter *
lsm_bloom_create(int64 expected_entries, int nhashes)
{
    int64           nbits;
    int64           nbytes;
    LsmBloomFilter *bf;

    if (nhashes <= 0)
        nhashes = LSM_BLOOM_NUM_HASHES;

    /* m = ceil(n * bits_per_key / 8) bytes, rounded up to page boundary */
    nbits  = Max(expected_entries * LSM_BLOOM_BITS_PER_KEY, 64);
    nbytes = (nbits + 7) / 8;
    nbytes = Min(nbytes, LSM_BLOOM_MAX_BYTES);

    bf = (LsmBloomFilter *) palloc0(
             offsetof(LsmBloomFilter, data) + nbytes);
    bf->nbytes   = nbytes;
    bf->nentries = 0;
    bf->nhashes  = nhashes;

    elog(DEBUG2, "lsm_bloom_create: %ld bytes for %ld expected entries "
                 "(FPR ≈ %.2f%%)",
         nbytes, expected_entries,
         100.0 * pow(1.0 - exp(-(double)nhashes * expected_entries /
                               (nbytes * 8.0)), nhashes));

    return bf;
}

void
lsm_bloom_free(LsmBloomFilter *bf)
{
    if (bf)
        pfree(bf);
}

/*
 * lsm_bloom_add
 *   Record `key` (byte string of length `keylen`) in the filter.
 */
void
lsm_bloom_add(LsmBloomFilter *bf, const char *key, int keylen)
{
    uint64  h1, h2;
    int64   nbits = bf->nbytes * 8;

    bloom_hashes(key, keylen, &h1, &h2);

    for (int i = 0; i < bf->nhashes; i++)
    {
        int64 bit_pos = (int64)((h1 + (uint64)i * h2) % (uint64)nbits);
        bloom_set_bit(bf->data, bit_pos);
    }

    bf->nentries++;
}

/*
 * lsm_bloom_test
 *   Return true if `key` MIGHT be in the set; false if it is DEFINITELY NOT.
 */
bool
lsm_bloom_test(LsmBloomFilter *bf, const char *key, int keylen)
{
    uint64  h1, h2;
    int64   nbits = bf->nbytes * 8;

    bloom_hashes(key, keylen, &h1, &h2);

    for (int i = 0; i < bf->nhashes; i++)
    {
        int64 bit_pos = (int64)((h1 + (uint64)i * h2) % (uint64)nbits);
        if (!bloom_get_bit(bf->data, bit_pos))
            return false;   /* definitely absent */
    }

    return true;    /* probably present */
}

/*
 * IndexTuple convenience wrappers
 * --------------------------------
 * We hash the raw bytes of the IndexTuple (excluding the TID at the start,
 * which changes across levels for the same logical key — we hash only the
 * data portion).
 */

void
lsm_bloom_add_itup(LsmBloomFilter *bf, IndexTuple itup)
{
    /*
     * Hash the "key" portion: bytes after t_tid and t_info.
     * IndexTupleSize gives the total size; the data starts at
     * itup + sizeof(IndexTupleData).
     */
    const char *data    = (const char *) itup + sizeof(IndexTupleData);
    int         datalen = (int)(IndexTupleSize(itup) - sizeof(IndexTupleData));

    if (datalen > 0)
        lsm_bloom_add(bf, data, datalen);
}

bool
lsm_bloom_test_itup(LsmBloomFilter *bf, IndexTuple itup)
{
    const char *data    = (const char *) itup + sizeof(IndexTupleData);
    int         datalen = (int)(IndexTupleSize(itup) - sizeof(IndexTupleData));

    if (datalen <= 0)
        return true;    /* empty key: conservatively say "present" */

    return lsm_bloom_test(bf, data, datalen);
}


/* -------------------------------------------------------------------------
 * Persistence  (store bloom filter in the index file)
 * -------------------------------------------------------------------------
 *
 * The bloom filter bytes are stored in consecutive pages of the LSM index
 * file starting at bloom_startblk[level].  Each page stores
 *   BLCKSZ - SizeOfPageHeaderData  bytes of filter data.
 */

void
lsm_bloom_persist(Relation index, int level, LsmBloomFilter *bf)
{
    Buffer          mb;
    LsmMetaPage     meta;
    LsmMetaPageData new_meta;
    BlockNumber     startblk;
    int64           remaining;
    const uint8    *src;
    int             bytes_per_page = BLCKSZ - SizeOfPageHeaderData;

    /* Allocate pages for the bloom data */
    meta = lsm_get_metapage(index, &mb, BUFFER_LOCK_EXCLUSIVE);
    memcpy(&new_meta, meta, sizeof(LsmMetaPageData));
    UnlockReleaseBuffer(mb);

    /* First bloom page comes right after the last used block */
    startblk = RelationGetNumberOfBlocks(index);
    new_meta.bloom_enabled[level]  = true;
    new_meta.bloom_nbytes[level]   = bf->nbytes;
    new_meta.bloom_startblk[level] = startblk;
    lsm_update_metapage(index, &new_meta);

    /* Write filter bytes page by page */
    remaining = bf->nbytes;
    src = bf->data;

    while (remaining > 0)
    {
        Buffer  buf = ReadBuffer(index, P_NEW);
        Page    page;
        int     to_write = (int) Min(remaining, bytes_per_page);

        LockBuffer(buf, BUFFER_LOCK_EXCLUSIVE);
        page = BufferGetPage(buf);

        START_CRIT_SECTION();
        PageInit(page, BLCKSZ, 0);
        memcpy(PageGetContents(page), src, to_write);
        MarkBufferDirty(buf);
        if (RelationNeedsWAL(index))
            log_newpage_buffer(buf, true);
        END_CRIT_SECTION();

        UnlockReleaseBuffer(buf);

        src       += to_write;
        remaining -= to_write;
    }
}

LsmBloomFilter *
lsm_bloom_load(Relation index, int level)
{
    Buffer          mb;
    LsmMetaPage     meta;
    LsmMetaPageData snap;
    LsmBloomFilter *bf;
    BlockNumber     blkno;
    int64           remaining;
    uint8          *dst;
    int             bytes_per_page = BLCKSZ - SizeOfPageHeaderData;

    meta = lsm_get_metapage(index, &mb, BUFFER_LOCK_SHARE);
    memcpy(&snap, meta, sizeof(LsmMetaPageData));
    UnlockReleaseBuffer(mb);

    if (!snap.bloom_enabled[level] || snap.bloom_nbytes[level] == 0)
        return NULL;

    bf = (LsmBloomFilter *) palloc0(
             offsetof(LsmBloomFilter, data) + snap.bloom_nbytes[level]);
    bf->nbytes   = snap.bloom_nbytes[level];
    bf->nhashes  = LSM_BLOOM_NUM_HASHES;

    blkno     = snap.bloom_startblk[level];
    remaining = bf->nbytes;
    dst       = bf->data;

    while (remaining > 0)
    {
        Buffer  buf = ReadBuffer(index, blkno++);
        Page    page;
        int     to_read = (int) Min(remaining, bytes_per_page);

        LockBuffer(buf, BUFFER_LOCK_SHARE);
        page = BufferGetPage(buf);
        memcpy(dst, PageGetContents(page), to_read);
        UnlockReleaseBuffer(buf);

        dst       += to_read;
        remaining -= to_read;
    }

    elog(DEBUG2, "lsm_bloom_load: loaded %ld bytes for level %d",
         bf->nbytes, level);

    return bf;
}
