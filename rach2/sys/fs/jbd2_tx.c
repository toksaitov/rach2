/*
 * jbd2_tx.c: the running transaction of a journal: handles, leave to change a
 * block, frozen copies and room, and what a commit hands on (jbd2.h).
 */

#include "jbd2.h"
#include "../klog.h"
#include "../lib/kdef.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/lockdep.h"
#include "../mm/kheap.h"
#include "../panic.h"
#include "../proc/sched.h"
#include "../timer.h"

/* The most bytes of a block of the log that hold no tag or revoke: a header, a
 * UUID and a checksum for a descriptor, a header with its count and a checksum
 * for a revoke block. And the longest tag and revoke. */
#define TAGS_OVERHEAD    (12u + 16u + 4u)
#define TAG_BYTES        16u
#define REVOKES_OVERHEAD (16u + 4u)
#define REVOKE_BYTES     8u

/* A transaction's part of the log and of the cache: as in Linux
 * (`journal_get_max_txn_bufs`) a quarter of the log, so that a commit finds
 * room while the checkpoint empties the rest; and half the journal's buffers,
 * since one transaction commits while the next runs. */
#define LOG_PART   4u
#define SHARE_PART 2u

/* The caller of a function, for the lock checker. */
#define CALLER ((uintptr_t)(const char *)__builtin_return_address(0))

/* ---- the shares ---- */

#ifdef RACH2_LOCKDEP
/* The handles of a journal on a disk, and of one on a device upon a file of
 * such a volume, whose transfers open handles below while its own are open. */
static struct lockdep_key handle_keys[BLOCK_MAX_DEPTH + 1];
#endif

/** Set `j->most` for a transaction of a journal that may keep `share`
 * buffers. */
static void most_set(struct jbd2 *j, uint32_t share)
{
    uint32_t log = (j->last - j->first) / LOG_PART;

    share /= SHARE_PART;
    j->most = share < log ? share : log;
}

void jbd2_tx_setup(struct jbd2 *j, uint32_t share)
{
    most_set(j, share);
#ifdef RACH2_LOCKDEP
    {
        int depth = block_depth(j->dev);

        lockdep_init_map(&j->dep, "jbd2_handle",
                         &handle_keys[depth < BLOCK_MAX_DEPTH ? depth : BLOCK_MAX_DEPTH]);
    }
#endif
}

/** `n` things in blocks of `per` each. */
static uint32_t in_blocks(uint32_t n, uint32_t per)
{
    return n / per + (n % per != 0);
}

/* A number that does not fit is the largest, which no journal has. */
uint32_t jbd2_tx_cost(const struct jbd2 *j, uint32_t blocks, uint32_t revokes)
{
    uint32_t more = in_blocks(blocks, (j->block_size - TAGS_OVERHEAD) / TAG_BYTES) +
                    in_blocks(revokes, (j->block_size - REVOKES_OVERHEAD) / REVOKE_BYTES) + 1;

    return blocks > ~(uint32_t)0 - more ? ~(uint32_t)0 : blocks + more;
}

void jbd2_tx_may_wait(struct jbd2 *j)
{
    lockdep_acquire(&j->dep, 0, LOCKDEP_SLEEPING, CALLER);
    lockdep_release(&j->dep, CALLER);
    (void)j;
}

/* ---- the records ---- */

/* How far the number of a block of the volume is shifted for that of its
 * buffer: a buffer holds one, two or four blocks. */
static uint32_t buffer_shift(const struct jbd2 *j)
{
    return j->block_size == BCACHE_BLOCK_BYTES       ? 0
           : j->block_size == BCACHE_BLOCK_BYTES / 2 ? 1
                                                     : 2;
}

/** The record of the block at byte `at` of `b`, or NULL. The caller holds `b`
 * or has `j->lock`. */
static struct jbd2_block *block_find(const struct bbuf *b, uint32_t at)
{
    struct jbd2_block *jb = b->journal;

    while (jb && jb->at != at) {
        jb = jb->beside;
    }
    return jb;
}

/** Put the empty record `jb` on the buffer `b` for the block at `at`. */
static void block_attach(const struct jbd2 *j, struct jbd2_block *jb, struct bbuf *b, uint32_t at)
{
    jb->b = b;
    jb->at = at;
    jb->blk = (b->blk << buffer_shift(j)) + at / j->block_size;
    jb->beside = b->journal;
    b->journal = jb;
}

/** Take `jb`, which no transaction has, off its buffer and give it back. The
 * cache may use the buffer for another block once its holder lets it go. */
static void block_free(struct jbd2_block *jb)
{
    struct jbd2_block *p = jb->b->journal;

    if (p == jb) {
        jb->b->journal = jb->beside;
    } else {
        while (p->beside != jb) {
            p = p->beside;
        }
        p->beside = jb->beside;
    }
    kfree(jb);
}

/** Give `jb` to `tx` and list it there; the caller counts it. */
static void block_file(struct jbd2_block *jb, struct jbd2_tx *tx)
{
    jb->tx = tx;
    jb->prev = 0;
    jb->next = tx->blocks;
    if (tx->blocks) {
        tx->blocks->prev = jb;
    }
    tx->blocks = jb;
}

/** Take `jb` from the transaction that has it. */
static void block_unfile(struct jbd2_block *jb)
{
    if (jb->next) {
        jb->next->prev = jb->prev;
    }
    if (jb->prev) {
        jb->prev->next = jb->next;
    } else {
        jb->tx->blocks = jb->next;
    }
    jb->next = jb->prev = 0;
    jb->tx = 0;
}

/** Let the checkpoint of `tx` wait for `jb`. */
static void block_place(struct jbd2_block *jb, struct jbd2_tx *tx)
{
    jb->place_tx = tx;
    jb->before = 0;
    jb->after = tx->places;
    if (tx->places) {
        tx->places->before = jb;
    }
    tx->places = jb;
    tx->nplaces++;
    if (jb->kept) {
        tx->j->nkept++;
    }
}

/** Let no checkpoint wait for `jb`. */
static void block_unplace(struct jbd2_block *jb)
{
    struct jbd2_tx *tx = jb->place_tx;

    jb->version = 0;
    if (!tx) {
        return;
    }
    if (jb->after) {
        jb->after->before = jb->before;
    }
    if (jb->before) {
        jb->before->after = jb->after;
    } else {
        tx->places = jb->after;
    }
    jb->after = jb->before = 0;
    jb->place_tx = 0;
    tx->nplaces--;
    if (jb->kept) {
        tx->j->nkept--;
    }
}

/** Hand `jb` from the transaction that had it to the younger one that has
 * changed or freed it since, if any. */
static void block_hand_on(struct jbd2_block *jb)
{
    struct jbd2_tx *younger = jb->next_tx;

    block_unfile(jb);
    jb->copied = 0;
    jb->fresh = jb->next_fresh;
    jb->forgotten = jb->next_forgotten;
    jb->next_tx = 0;
    jb->next_fresh = jb->next_forgotten = 0;
    if (younger) {
        block_file(jb, younger);
    }
}

/* ---- room ---- */

/* What a start or an extension finds. */
enum room {
    ROOM_YES,
    ROOM_NONE,    /* no transaction runs: a new one has room */
    ROOM_CLOSING, /* the running one takes no more handles */
    ROOM_FULL,    /* it has no room for these */
    ROOM_LOG      /* the log has none */
};

/** The blocks of the log that the committing transaction has yet to take. */
static uint32_t still_to_take(const struct jbd2 *j)
{
    const struct jbd2_tx *tx = j->committing;

    return tx && tx->log_count == 0 ? jbd2_tx_cost(j, tx->nblocks, tx->nrevokes) : 0;
}

/**
 * Whether `blocks` and `revokes` more fit in the running transaction and that
 * in the log, beside what the committing one takes: a commit then never waits
 * for a checkpoint, which may itself wait for a commit. The free blocks of the
 * log that it takes go to `*need`. `j->lock` is held.
 */
static enum room room_for(const struct jbd2 *j, uint32_t blocks, uint32_t revokes, uint32_t *need)
{
    const struct jbd2_tx *tx = j->running;
    uint32_t cost;

    *need = 0;
    if (tx && tx->state != JBD2_TX_RUNNING) {
        return ROOM_CLOSING;
    }
    cost = jbd2_tx_cost(j, blocks, revokes);
    if (tx && cost <= j->most) { /* so the sums do not wrap */
        cost = jbd2_tx_cost(j, blocks + tx->nblocks + tx->promised,
                            revokes + tx->nrevokes + tx->promised_revokes);
    }
    if (cost > j->most) {
        return ROOM_FULL;
    }
    *need = cost + still_to_take(j);
    if (*need > j->free) {
        return ROOM_LOG;
    }
    return tx ? ROOM_YES : ROOM_NONE;
}

/** Make `tx`, a record of zeros, the running transaction. Its first handle's
 * time is the start of the interval after which it commits, so the thread is
 * woken to reckon with it. */
static void tx_begin(struct jbd2 *j, struct jbd2_tx *tx, uint64_t *cpus)
{
    tx->j = j;
    tx->tid = j->next_tid++;
    tx->state = JBD2_TX_RUNNING;
    tx->born = tick_count();
    j->running = tx;
    wq_wake_all_deferred(&j->commit_wq, cpus);
}

/** Take the room `room_for` found for `h` in the running transaction. */
static void room_take(struct jbd2_handle *h, uint32_t blocks, uint32_t revokes)
{
    h->blocks += blocks;
    h->revokes += revokes;
    h->tx->promised += blocks;
    h->tx->promised_revokes += revokes;
}

/* What a start waits for. */
struct start_wait {
    struct jbd2 *j;
    uint32_t blocks, revokes;
    enum room why;
    uint32_t tid; /* the running transaction's when it looked, or 0 */
};

/** The ID of the running transaction, or 0: a wait that takes another's 0 for
 * it only looks again. */
static uint32_t running_tid(const struct jbd2 *j)
{
    return j->running ? j->running->tid : 0;
}

/** The end of a start's wait: what it found has changed, or the thread has
 * answered its request for room, which it then makes again. */
static int start_again(void *arg)
{
    const struct start_wait *w = arg;
    struct jbd2 *j = w->j;
    uint32_t flags = spin_lock_irqsave(&j->lock);
    uint32_t need;
    int again = j->error != 0 || room_for(j, w->blocks, w->revokes, &need) != w->why ||
                running_tid(j) != w->tid || (w->why == ROOM_LOG && j->asked_room < need);

    spin_unlock_irqrestore(&j->lock, flags);
    return again;
}

/** One try of `jbd2_start`: 0 with `h` open, 1 for a wait that `w` describes, 2
 * when it needs a record for a new transaction in `*spare`, -ENOSPC when no
 * transaction holds so much, or `j->error`. */
static int start_try(struct jbd2_handle *h, struct start_wait *w, struct jbd2_tx **spare)
{
    struct jbd2 *j = w->j;
    uint32_t flags = spin_lock_irqsave(&j->lock);
    uint64_t cpus = 0;
    uint32_t need;
    int rc = j->error;

    if (rc == 0) {
        w->why = room_for(j, w->blocks, w->revokes, &need);
        w->tid = running_tid(j);
        if (w->why == ROOM_NONE && !*spare) {
            rc = 2;
        } else if (w->why == ROOM_NONE || w->why == ROOM_YES) {
            if (!j->running) {
                tx_begin(j, *spare, &cpus);
                *spare = 0;
            }
            h->tx = j->running;
            h->tx->handles++;
            room_take(h, w->blocks, w->revokes);
        } else if (w->why == ROOM_FULL && !j->running) {
            rc = -ENOSPC;
        } else {
            rc = 1;
            if (w->why == ROOM_LOG && j->asked_room < need) {
                j->asked_room = need;
                wq_wake_all_deferred(&j->commit_wq, &cpus);
            }
        }
    }
    spin_unlock_irqrestore(&j->lock, flags);
    sched_kick_cpus(cpus);
    return rc;
}

/* ---- handles ---- */

/** Record that the call which opened `h` is at fault, for `what`: it reserved
 * too little, or changed a block without leave. The kernels of the tests stop
 * here, so that the first such call is found. */
static void handle_fault(const struct jbd2_handle *h, const char *what)
{
    klog(KLOG_ERR, "jbd2", "handle: %s in transaction %lu", what, (unsigned long)h->tx->tid);
#if defined(RACH2_LOCKDEP) || defined(RACH2_HARNESS)
    k_panic("jbd2: a handle's opener is at fault");
#endif
}

/** Set `j->most` again: the journal's share of the cache shrinks when another
 * volume with a journal is mounted, and grows when one is unmounted. The cache
 * is asked before `j->lock`, which comes after its locks. */
static void most_again(struct jbd2 *j)
{
    uint32_t share = bcache_journal_share();
    uint32_t flags = spin_lock_irqsave(&j->lock);

    most_set(j, share);
    spin_unlock_irqrestore(&j->lock, flags);
}

/** A record for a new transaction of `j`, or NULL, with `j->most` set again for
 * it. */
static struct jbd2_tx *spare_tx(struct jbd2 *j)
{
    most_again(j);
    return kzalloc(sizeof(struct jbd2_tx));
}

/** The refusal of a handle that no transaction of `j` holds: -ENOSPC. */
static int too_large(const struct jbd2 *j, uint32_t blocks, uint32_t revokes)
{
    klog(KLOG_ERR, "jbd2", "handle: %lu blocks and %lu revokes, a transaction holds %lu",
         (unsigned long)blocks, (unsigned long)revokes, (unsigned long)j->most);
    return -ENOSPC;
}

int jbd2_start(struct jbd2 *j, struct jbd2_handle *h, uint32_t blocks, uint32_t revokes)
{
    struct jbd2_tx *spare = 0;
    struct start_wait w;
    int rc;

    k_memset(h, 0, sizeof(*h));
    h->j = j;
    if (jbd2_tx_cost(j, blocks, revokes) > j->most) {
        most_again(j);
    }
    if (jbd2_tx_cost(j, blocks, revokes) > j->most) {
        return too_large(j, blocks, revokes);
    }
    w.j = j;
    w.blocks = blocks;
    w.revokes = revokes;
    lockdep_acquire(&j->dep, 0, LOCKDEP_SLEEPING, CALLER);
    while ((rc = start_try(h, &w, &spare)) > 0) {
        if (rc == 2) {
            spare = spare_tx(j);
            if (!spare) {
                rc = -ENOMEM;
                break;
            }
            continue;
        }
        if (w.why == ROOM_FULL) {
            jbd2_commit_ask(j, w.tid);
        }
        if (!jbd2_turn_here(j)) {
            (void)wq_wait_event_nointr(&j->room_wq, start_again, &w);
        }
    }
    kfree(spare);
    if (rc < 0) {
        lockdep_release(&j->dep, CALLER);
    }
    return rc == -ENOSPC ? too_large(j, blocks, revokes) : rc;
}

int jbd2_extend(struct jbd2_handle *h, uint32_t blocks, uint32_t revokes)
{
    struct jbd2 *j = h->j;
    uint32_t flags = spin_lock_irqsave(&j->lock);
    uint32_t need;
    int rc = j->error;

    if (rc == 0) {
        rc = room_for(j, blocks, revokes, &need) != ROOM_YES;
        if (rc == 0) {
            room_take(h, blocks, revokes);
        }
    }
    spin_unlock_irqrestore(&j->lock, flags);
    return rc;
}

/* The commit is asked for while the handle is open, and the wakes are made
 * under the lock: once the last handle of the journal has let the lock go, an
 * unmount may give `j` back. */
void jbd2_stop(struct jbd2_handle *h)
{
    struct jbd2 *j = h->j;
    struct jbd2_tx *tx = h->tx;
    uint64_t cpus = 0;
    uint32_t flags;

    if (h->sync) {
        jbd2_commit_ask(j, tx->tid);
    }
    lockdep_release(&j->dep, CALLER);
    flags = spin_lock_irqsave(&j->lock);
    tx->promised -= h->blocks;
    tx->promised_revokes -= h->revokes;
    tx->handles--;
    if (tx->handles == 0 && tx->state == JBD2_TX_CLOSING) {
        wq_wake_all_deferred(&j->handles_wq, &cpus);
    }
    if ((h->blocks | h->revokes) != 0 && wq_active(&j->room_wq)) {
        wq_wake_all_deferred(&j->room_wq, &cpus);
    }
    spin_unlock_irqrestore(&j->lock, flags);
    sched_kick_cpus(cpus);
    k_memset(h, 0, sizeof(*h));
}

/* ---- leave to change a block ---- */

/** Bring `jb` into the transaction of `h`, or back into it when it was freed
 * there. A revoke of it there is taken back: it would keep the replay from this
 * transaction's own copy too. The older copies are then the journal's again, so
 * that a second release needs a revoke, whoever made the block. */
static void block_join(struct jbd2_handle *h, struct jbd2_block *jb, int fresh)
{
    struct jbd2_tx *tx = h->tx;

    if (jbd2_revoke_cancel(tx, jb->blk)) {
        h->revokes++;
        tx->promised_revokes++;
        fresh = 0;
    }
    h->blocks--;
    tx->promised--;
    tx->nblocks++;
    if (!jb->tx) {
        block_file(jb, tx);
        jb->fresh = fresh && !jb->place_tx;
    } else if (jb->tx == tx) {
        jb->forgotten = 0;
        jb->fresh = 0;
    } else {
        jb->next_fresh = fresh && jb->forgotten && jb->next_tx != tx;
        jb->next_forgotten = 0;
        jb->next_tx = tx;
    }
}

/** Whether the transaction of `h` logs `jb` already. */
static int block_joined(const struct jbd2_handle *h, const struct jbd2_block *jb)
{
    return (jb->tx == h->tx && !jb->forgotten) || (jb->next_tx == h->tx && !jb->next_forgotten);
}

/** Whether the bytes of `jb` in its buffer are what the committing transaction
 * has yet to copy. */
static int block_awaited(const struct jbd2_handle *h, const struct jbd2_block *jb)
{
    return jb->tx && jb->tx != h->tx && !jb->forgotten && !jb->copied && !jb->frozen;
}

/** One try of `jbd2_access` for the block at `at`: 0, 1 when it needs a record
 * in `*spare`, 2 when it needs a block's memory in `*copy`, or an error. */
static int access_try(struct jbd2_handle *h, struct bbuf *b, uint32_t at, int fresh,
                      struct jbd2_block **spare, uint8_t **copy)
{
    struct jbd2 *j = h->j;
    struct jbd2_block *jb = block_find(b, at);

    if (j->error) {
        return j->error;
    }
    if (jb && block_joined(h, jb)) {
        return 0;
    }
    if (h->blocks == 0) {
        return -ENOSPC;
    }
    if (!jb) {
        if (!*spare) {
            return 1;
        }
        jb = *spare;
        *spare = 0;
        block_attach(j, jb, b, at);
    } else if (block_awaited(h, jb)) {
        if (!*copy) {
            return 2;
        }
        jb->frozen = *copy;
        *copy = 0;
        k_memcpy(jb->frozen, b->data + at, j->block_size);
    }
    block_join(h, jb, fresh);
    return 0;
}

int jbd2_access(struct jbd2_handle *h, struct bbuf *b, uint32_t at, uint32_t len, int fresh)
{
    struct jbd2 *j = h->j;
    struct jbd2_block *spare = 0;
    uint8_t *copy = 0;
    uint32_t flags, first = at & ~(j->block_size - 1u);
    int rc;

    if (len == 0 || at >= BCACHE_BLOCK_BYTES || len > j->block_size - (at - first)) {
        klog(KLOG_ERR, "jbd2", "handle: leave for %lu bytes at %lu, past one block",
             (unsigned long)len, (unsigned long)at);
        return -EINVAL;
    }
    for (;;) {
        flags = spin_lock_irqsave(&j->lock);
        rc = access_try(h, b, first, fresh, &spare, &copy);
        spin_unlock_irqrestore(&j->lock, flags);
        if (rc <= 0) {
            break;
        }
        if (rc == 1) {
            spare = kzalloc(sizeof(*spare));
        } else {
            copy = kmalloc(j->block_size);
        }
        if (rc == 1 ? !spare : !copy) {
            rc = -ENOMEM;
            break;
        }
    }
    kfree(spare);
    kfree(copy);
    if (rc == -ENOSPC) {
        handle_fault(h, "no room left for a block");
    }
    return rc;
}

/* The whole block is kept, whatever part of it changed: it is logged whole. An
 * aborted journal keeps it too, since the bytes have changed by now. The hold
 * of `b` is enough to read its record, which only a holder changes. A block
 * that no transaction has could never be let go, so it is not kept. */
void jbd2_dirty(struct jbd2_handle *h, struct bbuf *b, uint32_t at, uint32_t len)
{
    uint32_t first = at & ~(h->j->block_size - 1u);
    const struct jbd2_block *jb = block_find(b, first);

    (void)len;
    if (!jb || !block_joined(h, jb)) {
        handle_fault(h, "a block changed without leave");
        jbd2_abort(h->j, -EUCLEAN);
        bcache_journal_drop(b, first, h->j->block_size);
        return;
    }
    bcache_journal_hold(b, first, h->j->block_size);
}

/* ---- freed blocks ---- */

/** Note in the record `jb` that the transaction of `h` frees its block. What a
 * committing transaction has in it is still logged, and an older one's bytes,
 * not in their place yet, are waited for by this transaction's commit in their
 * stead: until that is on the medium a replay needs them from the log. Returns
 * `jb` when nothing needs the record, for `block_free`. */
static struct jbd2_block *block_forget(struct jbd2_handle *h, struct jbd2_block *jb)
{
    struct jbd2_tx *tx = h->tx;

    if (block_joined(h, jb)) {
        tx->nblocks--;
        tx->promised++;
        h->blocks++;
    }
    if (jb->tx && jb->tx != tx) {
        jb->next_tx = tx;
        jb->next_forgotten = 1;
        jb->next_fresh = 0;
        return 0;
    }
    if (!jb->tx) {
        block_file(jb, tx);
    }
    jb->forgotten = 1;
    jb->fresh = 0;
    if (jb->place_tx) {
        return 0;
    }
    block_unfile(jb);
    return jb;
}

/** Whether a replay could find an older copy of the block of `jb`, or of one
 * without a record, when the transaction of `h` frees it: always, but for a
 * block that this transaction made and no other has logged. The end of a
 * checkpoint leaves the copy in the log, so no record is no answer. */
static int block_needs_revoke(const struct jbd2_handle *h, const struct jbd2_block *jb)
{
    return !jb || !(jb->tx == h->tx && jb->fresh && !jb->forgotten);
}

/** `jbd2_forget` under `j->lock`, with `jb` the block's record or NULL. */
static int forget_locked(struct jbd2_handle *h, struct jbd2_block *jb, uint64_t blk)
{
    struct jbd2_tx *tx = h->tx;
    uint32_t revokes = tx->nrevokes;
    int rc = h->j->error;

    if (rc != 0) {
        return rc;
    }
    if (block_needs_revoke(h, jb)) {
        if (h->revokes == 0) {
            return -ENOSPC;
        }
        rc = jbd2_revoke_add(tx, blk);
        if (rc != 0) {
            return rc;
        }
        h->revokes -= tx->nrevokes - revokes;
        tx->promised_revokes -= tx->nrevokes - revokes;
    }
    if (jb) {
        jb = block_forget(h, jb);
        if (jb) {
            block_free(jb);
        }
    }
    return 0;
}

/** `jbd2_forget`, or with `taken` `jbd2_untake`. The hold ends a write of older
 * bytes under way, since a write holds its buffer, and `bcache_journal_drop`
 * calls off the later ones. A block the cache lacks has neither. */
static int block_leave(struct jbd2_handle *h, uint64_t blk, int taken)
{
    struct jbd2 *j = h->j;
    uint32_t shift = buffer_shift(j);
    uint32_t at = ((uint32_t)blk & ((1u << shift) - 1u)) * j->block_size;
    struct jbd2_block *jb;
    struct bbuf *b = 0;
    uint32_t flags;
    int rc = 0;

    if (bcache_cached(j->dev, blk >> shift)) {
        b = bcache_get(j->dev, blk >> shift);
    }
    flags = spin_lock_irqsave(&j->lock);
    jb = b ? block_find(b, at) : 0;
    if (!taken || (jb && block_joined(h, jb))) {
        rc = forget_locked(h, jb, blk);
    }
    spin_unlock_irqrestore(&j->lock, flags);
    if (b) {
        if (rc == 0) {
            bcache_journal_drop(b, at, j->block_size);
        }
        bcache_release(b);
    }
    if (rc == -ENOSPC) {
        handle_fault(h, "no room left for a revoke");
    }
    return rc;
}

int jbd2_forget(struct jbd2_handle *h, uint64_t blk)
{
    return block_leave(h, blk, 0);
}

int jbd2_untake(struct jbd2_handle *h, uint64_t blk)
{
    return block_leave(h, blk, 1);
}

/* ---- the data of files ---- */

/** The range of file `file` in `tx`, or NULL. */
static struct jbd2_data *data_find(struct jbd2_tx *tx, uint64_t file)
{
    struct jbd2_data *d = tx->by_file[(uint32_t)file & (JBD2_FILES - 1u)];

    while (d && d->file != file) {
        d = d->same;
    }
    return d;
}

/** List the record `d` in `tx` for file `file`. */
static void data_file(struct jbd2_tx *tx, struct jbd2_data *d, uint64_t file)
{
    struct jbd2_data **head = &tx->by_file[(uint32_t)file & (JBD2_FILES - 1u)];

    d->file = file;
    d->same = *head;
    *head = d;
    d->next = tx->data;
    tx->data = d;
}

/* Two ranges of a file become the one that has both: the commit then writes
 * what is dirty between them too. */
int jbd2_data_add(struct jbd2_handle *h, uint64_t file, uint64_t first, uint64_t last)
{
    struct jbd2 *j = h->j;
    struct jbd2_data *spare = 0, *d;
    uint32_t flags;
    int rc = 0;

    for (;;) {
        flags = spin_lock_irqsave(&j->lock);
        d = data_find(h->tx, file);
        if (d) {
            d->first = first < d->first ? first : d->first;
            d->last = last > d->last ? last : d->last;
        } else if (spare) {
            d = spare;
            spare = 0;
            d->first = first;
            d->last = last;
            data_file(h->tx, d, file);
        }
        spin_unlock_irqrestore(&j->lock, flags);
        if (d) {
            break;
        }
        spare = kzalloc(sizeof(*spare));
        if (!spare) {
            rc = -ENOMEM;
            break;
        }
    }
    kfree(spare);
    return rc;
}

int jbd2_data_due(struct jbd2 *j, uint64_t file, uint32_t *tid, uint64_t *closed_at)
{
    uint32_t flags = spin_lock_irqsave(&j->lock);
    struct jbd2_tx *tx = j->committing;
    int due = tx && tx->state <= JBD2_TX_DATA && data_find(tx, file) != 0;

    if (due) {
        *tid = tx->tid;
        *closed_at = tx->closed_at;
    }
    spin_unlock_irqrestore(&j->lock, flags);
    return due;
}

/** Give back the ranges of `tx`. */
static void data_free(struct jbd2_tx *tx)
{
    while (tx->data) {
        struct jbd2_data *d = tx->data;

        tx->data = d->next;
        kfree(d);
    }
    k_memset(tx->by_file, 0, sizeof(tx->by_file));
}

/* ---- for the commit ---- */

/** The end of the wait of `jbd2_tx_close`: the transaction has no handle. */
static int tx_quiet(void *arg)
{
    struct jbd2_tx *tx = arg;
    uint32_t flags = spin_lock_irqsave(&tx->j->lock);
    int quiet = tx->handles == 0;

    spin_unlock_irqrestore(&tx->j->lock, flags);
    return quiet;
}

/* An aborted journal's handles are waited for too: they end soon, since none
 * waits for anything while it is open. */
struct jbd2_tx *jbd2_tx_close(struct jbd2 *j)
{
    uint32_t flags = spin_lock_irqsave(&j->lock);
    struct jbd2_tx *tx = j->running;
    uint64_t cpus = 0;

    if (tx) {
        tx->state = JBD2_TX_CLOSING;
    }
    spin_unlock_irqrestore(&j->lock, flags);
    if (!tx) {
        return 0;
    }
    (void)wq_wait_event_nointr(&j->handles_wq, tx_quiet, tx);
    tx->closed_at = bcache_marks();
    flags = spin_lock_irqsave(&j->lock);
    tx->state = JBD2_TX_DATA;
    j->running = 0;
    j->committing = tx;
    wq_wake_all_deferred(&j->room_wq, &cpus);
    spin_unlock_irqrestore(&j->lock, flags);
    sched_kick_cpus(cpus);
    return tx;
}

/* The lock keeps changes out without a hold of the buffer: whoever changes it
 * has asked leave, under the lock, and has left a frozen copy if this had not
 * been here yet. */
void jbd2_tx_bytes(struct jbd2_block *jb, uint8_t *out)
{
    struct jbd2 *j = jb->tx->j;
    uint32_t flags = spin_lock_irqsave(&j->lock);

    k_memcpy(out, jb->frozen ? jb->frozen : jb->b->data + jb->at, j->block_size);
    jb->copied = 1;
    spin_unlock_irqrestore(&j->lock, flags);
}

/** End what `tx` has of its block `jb`, whose buffer the caller holds: `tx` is
 * committed, or with `lost` given up. Returns whether no younger transaction
 * has the block. The record is then given back, unless a checkpoint waits for
 * the block. */
static int block_end(struct jbd2_tx *tx, struct jbd2_block *jb, int lost)
{
    struct jbd2 *j = tx->j;
    uint32_t flags = spin_lock_irqsave(&j->lock);
    uint8_t *frozen = jb->frozen;
    int logged = !jb->forgotten && !lost;
    int alone;

    jb->frozen = 0;
    if (!lost) {
        block_unplace(jb); /* the log has a younger copy, or a revoke */
    }
    block_hand_on(jb);
    if (logged) {
        block_place(jb, tx);
    }
    alone = !jb->tx;
    if (alone && !jb->place_tx) {
        block_free(jb);
    }
    spin_unlock_irqrestore(&j->lock, flags);
    kfree(frozen);
    return alone;
}

/** The first block of `tx`, or with `places` of those its checkpoint waits for,
 * or NULL, and the number of its buffer in `*blk`. */
static struct jbd2_block *list_first(struct jbd2_tx *tx, int places, uint64_t *blk)
{
    uint32_t flags = spin_lock_irqsave(&tx->j->lock);
    struct jbd2_block *jb = places ? tx->places : tx->blocks;

    *blk = jb ? jb->b->blk : 0;
    spin_unlock_irqrestore(&tx->j->lock, flags);
    return jb;
}

/** `list_first` with the block's buffer, held, in `*b`, or NULL there when the
 * device is gone. A write that was under way when the journal stopped takes its
 * block off the list as it ends, and gives the record back, while this waits
 * for the buffer: so the list is looked at again with the buffer held, which
 * keeps every write out. */
static struct jbd2_block *block_first(struct jbd2_tx *tx, int places, struct bbuf **b)
{
    struct jbd2_block *jb;
    uint64_t blk, again;

    while ((jb = list_first(tx, places, &blk)) != 0) {
        *b = bcache_get(tx->j->dev, blk);
        if (list_first(tx, places, &again) == jb) {
            return jb;
        }
        if (*b) {
            bcache_release(*b);
        }
    }
    *b = 0;
    return 0;
}

/* A block whose buffer cannot be had stays on the checkpoint's list, so that
 * the log keeps it for a replay, and so does one that the log has otherwise
 * than its buffer (`kept`). */
void jbd2_tx_done(struct jbd2_tx *tx)
{
    struct jbd2 *j = tx->j;
    uint32_t bytes = j->block_size;
    struct jbd2_tx **link;
    struct jbd2_block *jb;
    struct bbuf *b;
    uint32_t flags;

    while ((jb = block_first(tx, 0, &b)) != 0) {
        uint32_t at = jb->at;
        int forgotten = jb->forgotten;

        if (block_end(tx, jb, 0) && !forgotten && b) {
            uint64_t version = jb->kept ? 0 : bcache_journal_let(b, at, bytes);

            flags = spin_lock_irqsave(&j->lock);
            jb->version = version;
            spin_unlock_irqrestore(&j->lock, flags);
        }
        if (b) {
            bcache_release(b);
        }
    }
    data_free(tx);
    jbd2_revoke_free(tx);
    flags = spin_lock_irqsave(&j->lock);
    tx->state = JBD2_TX_DONE;
    tx->next = 0;
    for (link = &j->placing; *link; link = &(*link)->next) {
    }
    *link = tx;
    if (j->committing == tx) {
        j->committing = 0;
    }
    spin_unlock_irqrestore(&j->lock, flags);
}

int jbd2_kept(struct jbd2 *j, uint64_t *blk)
{
    uint32_t flags = spin_lock_irqsave(&j->lock);
    const struct jbd2_block *jb = 0;
    const struct jbd2_tx *tx;

    for (tx = j->nkept ? j->placing : 0; tx && !jb; tx = tx->next) {
        for (jb = tx->places; jb && (!jb->kept || jb->tx); jb = jb->after) {
        }
    }
    if (jb) {
        *blk = jb->blk;
    }
    spin_unlock_irqrestore(&j->lock, flags);
    return jb != 0;
}

void jbd2_tx_placed(struct jbd2_block *jb)
{
    block_unplace(jb);
    if (!jb->tx) {
        block_free(jb);
    }
}

void jbd2_tx_drop(struct jbd2_tx *tx)
{
    struct jbd2 *j = tx->j;
    struct jbd2_block *jb;
    struct bbuf *b;
    uint32_t flags;
    int places;

    for (places = 0; places < 2; places++) {
        while ((jb = block_first(tx, places, &b)) != 0) {
            uint32_t at = jb->at;
            int alone;

            if (places) {
                flags = spin_lock_irqsave(&j->lock);
                alone = !jb->tx;
                jbd2_tx_placed(jb);
                spin_unlock_irqrestore(&j->lock, flags);
            } else {
                alone = block_end(tx, jb, 1);
            }
            if (b) {
                if (alone) {
                    bcache_journal_drop(b, at, j->block_size);
                }
                bcache_release(b);
            }
        }
    }
    data_free(tx);
    jbd2_revoke_free(tx);
    kfree(tx);
}
