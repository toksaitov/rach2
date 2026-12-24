/**
 * jbd2_checkpoint.c: the checkpoint of a journal: the room of old
 * transactions, given back once their blocks are in their places.
 */
#include "jbd2_commit.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../proc/sched.h"

/* The blocks written between two looks at the lists: as many numbers as
 * `c->page` holds. */
#define BATCH (4096u / (uint32_t)sizeof(uint64_t))

/* ---- a block to its place ---- */

/** The sectors of a buffer that `jb` has, a bit each. */
static uint32_t record_sectors(const struct jbd2 *j, const struct jbd2_block *jb)
{
    return ((1u << (j->block_size / BLOCK_SECTOR_SIZE)) - 1u) << (jb->at / BLOCK_SECTOR_SIZE);
}

/* A record whose version is 0, or above the one written, has newer bytes than
 * those that reached the disk. */
void jbd2_wrote(void *arg, struct bbuf *b, uint32_t sectors, uint64_t version, int rc)
{
    struct jbd2 *j = arg;
    struct jbd2_block *jb, *beside;
    uint32_t flags = spin_lock_irqsave(&j->lock);
    int failed = 0;

    for (jb = b->journal; jb; jb = beside) {
        beside = jb->beside;
        if (!jb->place_tx || jb->version == 0 || (record_sectors(j, jb) & ~sectors) != 0) {
            continue;
        }
        if (rc != 0) {
            failed = 1;
        } else if (version >= jb->version) {
            jbd2_tx_placed(jb);
        }
    }
    spin_unlock_irqrestore(&j->lock, flags);
    if (failed) {
        jbd2_abort(j, rc);
    }
}

/** Whether the checkpoint of `tx` waits for a block of the held buffer `b` that
 * no younger transaction keeps from its place. After an abort it does not. */
static int buffer_waits(struct jbd2 *j, const struct bbuf *b, const struct jbd2_tx *tx)
{
    uint32_t flags = spin_lock_irqsave(&j->lock);
    const struct jbd2_block *jb = j->error ? 0 : b->journal;

    while (jb && !(jb->place_tx == tx && !jb->tx)) {
        jb = jb->beside;
    }
    spin_unlock_irqrestore(&j->lock, flags);
    return jb != 0;
}

/** Write buffer `blk` of the device in its place if `tx` still waits for it. A
 * younger transaction cannot take its blocks meanwhile, since it would need the
 * buffer. So the cache does not refuse the write as one of kept blocks alone,
 * and if it ever did, `tx_place` would see that nothing was gained. */
static int buffer_place(struct jbd2 *j, const struct jbd2_tx *tx, uint64_t blk)
{
    struct bbuf *b;
    int rc;

    if (!bcache_cached(j->dev, blk)) {
        return 0; /* it was written, and then given up */
    }
    b = bcache_get(j->dev, blk);
    if (!b) {
        return -EIO;
    }
    rc = buffer_waits(j, b, tx) ? bcache_write_unflushed(b) : 0;
    bcache_release(b);
    return rc == -EBUSY ? 0 : rc;
}

/** Put into `to` the numbers of the first BATCH buffers whose blocks `tx` waits
 * for, but for those that a younger transaction keeps. Returns how many such
 * blocks there are in all. */
static uint32_t batch_gather(struct jbd2 *j, const struct jbd2_tx *tx, uint64_t *to)
{
    uint32_t flags = spin_lock_irqsave(&j->lock), n = 0;
    const struct jbd2_block *jb;

    for (jb = tx->places; jb; jb = jb->after) {
        if (!jb->tx) {
            if (n < BATCH) {
                to[n] = jb->b->blk;
            }
            n++;
        }
    }
    spin_unlock_irqrestore(&j->lock, flags);
    return n;
}

/** Sort `n` numbers, the lowest first, by Shell's method. */
static void batch_sort(uint64_t *v, uint32_t n)
{
    uint32_t gap, i, k;
    uint64_t moved;

    for (gap = n / 2; gap > 0; gap /= 2) {
        for (i = gap; i < n; i++) {
            moved = v[i];
            for (k = i; k >= gap && v[k - gap] > moved; k -= gap) {
                v[k] = v[k - gap];
            }
            v[k] = moved;
        }
    }
}

/** Write the blocks of `tx` to their places, but for those that a younger
 * transaction keeps, a batch at a time in rising order. Each batch leaves
 * fewer, since only a commit gives a transaction more of them; otherwise the
 * cache and the journal disagree on what was written, and the log must stay. */
static int tx_place(struct jbd2 *j, const struct jbd2_tx *tx)
{
    uint64_t *blk = (uint64_t *)(void *)((struct jbd2_commit *)j->commit)->page;
    uint32_t left, last = ~0u, n, i;
    int rc = j->error;

    while (rc == 0 && (left = batch_gather(j, tx, blk)) != 0) {
        if (left >= last) {
            klog(KLOG_ERR, "jbd2", "checkpoint: transaction %lu waits for %lu blocks for ever",
                 (unsigned long)tx->tid, (unsigned long)left);
            return -EIO;
        }
        last = left;
        n = left < BATCH ? left : BATCH;
        batch_sort(blk, n);
        for (i = 0; i < n && rc == 0; i++) {
            rc = i > 0 && blk[i] == blk[i - 1] ? 0 : buffer_place(j, tx, blk[i]);
        }
        rc = rc ? rc : j->error;
        sched_service_point();
    }
    return rc;
}

/* ---- the tail ---- */

/** Whether blocks of `tx` are still to reach their places. */
static int tx_waits(struct jbd2 *j, const struct jbd2_tx *tx)
{
    uint32_t flags = spin_lock_irqsave(&j->lock);
    int waits = tx->nplaces != 0;

    spin_unlock_irqrestore(&j->lock, flags);
    return waits;
}

/** Give back the records of transactions that wait for no block any more but
 * stand behind one that does: their part of the log is counted to that one. */
static void placing_join(struct jbd2 *j)
{
    struct jbd2_commit *c = j->commit;
    struct jbd2_tx *tx = j->placing, *next;

    while (tx && (next = tx->next) != 0) {
        if (tx_waits(j, next)) {
            tx = next;
            continue;
        }
        tx->log_count += next->log_count;
        tx->next = next->next;
        c->waiting--;
        jbd2_tx_drop(next);
    }
}

/**
 * Move the tail of the log past the oldest transactions whose blocks are all in
 * their places. The first flush puts those on the medium before the superblock
 * can say that the log no longer has them, and the second the superblock before
 * a commit writes over them. A log with nothing left in it is marked empty.
 */
static int tail_move(struct jbd2 *j)
{
    struct jbd2_commit *c = j->commit;
    struct jbd2_tx *tx, *next, *end = j->placing;
    uint32_t gain = 0, sequence, flags;
    uint64_t cpus = 0;
    int rc;

    while (end && !tx_waits(j, end)) {
        gain += end->log_count;
        end = end->next;
    }
    if (gain == 0) {
        return 0;
    }
    flags = spin_lock_irqsave(&j->lock);
    sequence = end ? end->tid : j->running ? j->running->tid : j->next_tid;
    spin_unlock_irqrestore(&j->lock, flags);
    rc = bcache_flush(j->dev);
    rc = rc ? rc : j->error;
    if (rc == 0) {
        rc = jbd2_super_write(j, sequence, end ? end->log_first : 0);
    }
    if (rc == 0) {
        rc = bcache_flush(j->dev);
    }
    if (rc != 0) {
        return rc;
    }
    flags = spin_lock_irqsave(&j->lock);
    tx = j->placing;
    j->placing = end;
    j->tail = end ? end->log_first : j->head;
    j->free += gain;
    wq_wake_all_deferred(&j->room_wq, &cpus);
    spin_unlock_irqrestore(&j->lock, flags);
    sched_kick_cpus(cpus);
    for (; tx != end; tx = next) {
        next = tx->next;
        c->waiting--;
        jbd2_tx_drop(tx);
    }
    return 0;
}

/* The transactions are gone over from the oldest until enough of the log is
 * theirs, so that the two flushes serve all of them. One that a younger
 * transaction holds up ends the walk, since the tail cannot pass it. So does a
 * commit that somebody waits for, when nobody waits for the room. */
int jbd2_checkpoint(struct jbd2 *j, uint32_t room)
{
    struct jbd2_tx *tx;
    uint32_t gain = 0;
    int rc = j->error;

    if (rc != 0) {
        return rc;
    }
    placing_join(j);
    for (tx = j->placing; tx && rc == 0 && j->free + gain < room; tx = tx->next) {
        if (j->asked_room == 0 && jbd2_commit_asked(j)) {
            break;
        }
        rc = tx_place(j, tx);
        if (rc != 0 || tx_waits(j, tx)) {
            break;
        }
        gain += tx->log_count;
    }
    if (rc == 0) {
        rc = tail_move(j);
    }
    if (rc != 0) {
        jbd2_abort(j, rc);
    }
    return rc;
}
