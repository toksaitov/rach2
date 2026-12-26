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

/** Put into `to` the numbers of the first BATCH buffers whose blocks `tx` waits
 * for, but for those that a younger transaction keeps or is to log again.
 * Returns how many such blocks there are in all. */
static uint32_t batch_gather(struct jbd2 *j, const struct jbd2_tx *tx, uint64_t *to)
{
    uint32_t flags = spin_lock_irqsave(&j->lock), n = 0;
    const struct jbd2_block *jb;

    for (jb = tx->places; jb; jb = jb->after) {
        if (!jb->tx && !jb->kept) {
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

/** Leave each of the `n` sorted numbers once, since a buffer may have several
 * blocks of the transaction. Returns how many are left. */
static uint32_t batch_once(uint64_t *v, uint32_t n)
{
    uint32_t i, k = 1;

    for (i = 1; i < n; i++) {
        if (v[i] != v[k - 1]) {
            v[k++] = v[i];
        }
    }
    return k;
}

/** Write the blocks of `tx` to their places, but for those that a younger
 * transaction keeps or is to log again, a batch at a time in rising order. The
 * transaction's commit is on the medium, so no order binds them, and the disk
 * has several at once. Each batch leaves fewer, since only a commit gives a
 * transaction more of them; otherwise the cache and the journal disagree on
 * what was written, and the log must stay. */
static int tx_place(struct jbd2 *j, const struct jbd2_tx *tx)
{
    uint64_t *blk = (uint64_t *)(void *)((struct jbd2_commit *)j->commit)->page;
    uint32_t left, last = ~0u, n;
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
        rc = bcache_write_blocks(j->dev, blk, batch_once(blk, n));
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

int jbd2_held_up(struct jbd2 *j)
{
    uint32_t flags = spin_lock_irqsave(&j->lock);
    const struct jbd2_tx *tx = j->placing;
    const struct jbd2_block *jb;
    int held;

    while (tx && tx->nplaces == 0) {
        tx = tx->next;
    }
    for (jb = tx ? tx->places : 0; jb && jb->kept && !jb->tx; jb = jb->after) {
    }
    held = tx && !jb;
    spin_unlock_irqrestore(&j->lock, flags);
    return held;
}

/** Give back the records of transactions that wait for no block any more but
 * stand behind one that does: their part of the log is counted to that one. The
 * lock keeps out who walks the list beside the thread (`jbd2_kept`). */
static void placing_join(struct jbd2 *j)
{
    struct jbd2_commit *c = j->commit;
    struct jbd2_tx *tx = j->placing, *next;
    uint32_t flags;

    while (tx && (next = tx->next) != 0) {
        if (tx_waits(j, next)) {
            tx = next;
            continue;
        }
        flags = spin_lock_irqsave(&j->lock);
        tx->log_count += next->log_count;
        tx->next = next->next;
        spin_unlock_irqrestore(&j->lock, flags);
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
    spin_unlock_irqrestore(&j->lock, flags);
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
