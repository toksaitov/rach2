/*
 * jbd2_commit.c: the commit of a journal's transactions, the thread that makes
 * it, and the journal's beginning, end and abort (jbd2.h).
 */

#include "jbd2_commit.h"
#include "crc32c.h"
#include "../klog.h"
#include "../lib/kdef.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../mm/kheap.h"
#include "../proc/process.h"
#include "../proc/sched.h"
#include "../rtc.h"
#include "../timer.h"

#define PAGE_BYTES 4096u

/* The most pages of blocks the log is sent at once: a run of 256 KiB. */
#define RUN_PAGES 64u

/* A transaction commits at the latest so long after its first handle, in
 * hundredths of a second, as Linux's (JBD2_DEFAULT_MAX_COMMIT_AGE). */
#define COMMIT_AGE 500u

/* The first tag of a descriptor is followed by the journal's UUID. */
#define UUID_BYTES 16u

/* The parts of the log at which the thread begins to empty it unasked and to
 * which it does, in quarters free, and the transactions that may wait for their
 * places before it does: their records take memory. */
#define EMPTY_BELOW   2u
#define EMPTY_TO      3u
#define EMPTY_WAITING 512u

/* ---- numbers on the disk ---- */

/** Store `v` at `p`, the first byte its highest. */
static void be32_put(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/** The 32-bit number at `p`. */
static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* ---- the log ---- */

/** Write `count` blocks at `from` to the log from its block `at` on, none past
 * the log's end, without a flush. After an abort only the superblock, block 0,
 * is still written. */
static int log_write(struct jbd2 *j, uint32_t at, uint32_t count, uint8_t *from)
{
    uint32_t sectors = j->block_size / BLOCK_SECTOR_SIZE, n;
    uint64_t phys;
    int rc;

    for (; count > 0; count -= n) {
        if (j->error && at != 0) {
            return j->error;
        }
        n = jbd2_log_block(j->log, at, &phys);
        if (n == 0) {
            return -EUCLEAN;
        }
        n = n < count ? n : count;
        rc = block_request_flags(j->dev, 1, phys * sectors, n * sectors, from, BLOCK_REQ_NOFLUSH);
        if (rc != 0) {
            return rc;
        }
        at += n;
        from += n * j->block_size;
    }
    return 0;
}

int jbd2_super_write(struct jbd2 *j, uint32_t sequence, uint32_t start)
{
    struct jbd2_commit *c = j->commit;

    c->super.sequence = sequence;
    c->super.start = start;
    jbd2_super_tail(c->raw, &c->super, sequence, start);
    return log_write(j, 0, 1, c->raw);
}

/* A transaction on its way into the log. */
struct logging {
    struct jbd2 *j;
    struct jbd2_commit *c;
    struct jbd2_tx *tx;
    uint32_t at;   /* the next block of the log it takes */
    uint32_t left; /* those it may still take */
    uint32_t sum;  /* JBD2_COMPAT_CHECKSUM's, over what is described so far */
};

/** Send the blocks that wait in the run. */
static int run_write(struct logging *l)
{
    struct jbd2_commit *c = l->c;
    uint32_t count = c->run_count;

    c->run_count = 0;
    c->runs++;
    return log_write(l->j, c->run_at, count, c->run);
}

/** The next block of the log: `*to` is its place in the run, which is sent
 * first when it is full or ends at the end of the log. */
static int run_next(struct logging *l, uint8_t **to)
{
    struct jbd2_commit *c = l->c;
    int rc;

    if (l->left == 0) {
        klog(KLOG_ERR, "jbd2", "commit: transaction %lu is longer than reckoned",
             (unsigned long)l->tx->tid);
        return -EUCLEAN;
    }
    if (c->run_count != 0 && (c->run_count == c->run_most || l->at != c->run_at + c->run_count)) {
        rc = run_write(l);
        if (rc != 0) {
            return rc;
        }
        sched_service_point();
    }
    if (c->run_count == 0) {
        c->run_at = l->at;
    }
    *to = c->run + c->run_count * l->j->block_size;
    c->run_count++;
    l->left--;
    l->at = l->at + 1 == l->j->last ? l->j->first : l->at + 1;
    return 0;
}

/* ---- the records of a transaction ---- */

/** The tags a descriptor holds beside a UUID and its checksum. */
static uint32_t tags_most(const struct jbd2 *j)
{
    const struct jbd2_super *s = &((const struct jbd2_commit *)j->commit)->super;

    return (j->block_size - JBD2_HEADER - UUID_BYTES - s->tail) / s->tag_bytes;
}

/** The bytes of a revoke. */
static uint32_t revoke_bytes(const struct jbd2_super *s)
{
    return s->incompat & JBD2_INCOMPAT_64BIT ? 8 : 4;
}

/** The revokes a block of them holds. */
static uint32_t revokes_most(const struct jbd2 *j)
{
    const struct jbd2_super *s = &((const struct jbd2_commit *)j->commit)->super;

    return (j->block_size - JBD2_R_HEADER - s->tail) / revoke_bytes(s);
}

/** Begin a record of the type `type` in `c->page`. */
static void record_begin(const struct logging *l, uint32_t type)
{
    k_memset(l->c->page, 0, l->j->block_size);
    be32_put(l->c->page, JBD2_MAGIC);
    be32_put(l->c->page + 4, type);
    be32_put(l->c->page + 8, l->tx->tid);
}

/** The checksum at the end of the descriptor or revoke block in `c->page`. */
static void record_sum(const struct logging *l)
{
    uint32_t size = l->j->block_size;

    if (l->c->super.tail != 0) {
        be32_put(l->c->page + size - 4, crc32c(l->c->super.seed, l->c->page, size));
    }
}

/** Store the tag of block `blk` at `p`: its copy `data`, as the log has it, and
 * the flags `flags`. */
static void tag_put(const struct logging *l, uint8_t *p, uint64_t blk, const uint8_t *data,
                    uint32_t flags)
{
    const struct jbd2_super *s = &l->c->super;
    uint8_t tid[4];
    uint32_t sum;

    be32_put(p, (uint32_t)blk);
    p[6] = 0;
    p[7] = (uint8_t)flags;
    if (s->incompat & JBD2_INCOMPAT_64BIT) {
        be32_put(p + 8, (uint32_t)(blk >> 32));
    }
    if (s->tail != 0) {
        be32_put(tid, l->tx->tid);
        sum = crc32c(crc32c(s->seed, tid, 4), data, l->j->block_size);
        if (s->incompat & JBD2_INCOMPAT_CSUM_V3) {
            be32_put(p + 12, sum);
        } else {
            p[4] = (uint8_t)(sum >> 8);
            p[5] = (uint8_t)sum;
        }
    }
}

/** Carry the older checksum over the descriptor in `c->page` and the `count`
 * blocks after it, whose own CRC from 0 is `part`. They went into the log
 * first, but come second in the sum: a CRC over two pieces is that of the first
 * with zeros in the second's place, with the second's added. */
static void sum_group(struct logging *l, uint32_t part, uint32_t count)
{
    static const uint8_t zeros[256];
    uint32_t bytes = count * l->j->block_size;

    l->sum = jbd2_crc_be(l->c->crc_table, l->sum, l->c->page, l->j->block_size);
    for (; bytes > 0; bytes -= sizeof(zeros)) {
        l->sum = jbd2_crc_be(l->c->crc_table, l->sum, zeros, sizeof(zeros));
    }
    l->sum ^= part;
}

/** Copy the bytes of `jb` for the log into `data`, as the file system has them
 * there (`image` of the ops), and note in the record when they differ from the
 * buffer's. 0 or -errno. */
static int log_bytes(struct jbd2 *j, struct jbd2_block *jb, uint8_t *data)
{
    uint32_t flags;
    int rc;

    jbd2_tx_bytes(jb, data);
    rc = j->ops->image ? j->ops->image(j->arg, jb->blk, data) : 0;
    if (jb->kept != (rc > 0)) {
        flags = spin_lock_irqsave(&j->lock);
        jb->kept = rc > 0;
        if (jb->place_tx) {
            j->nkept += jb->kept ? 1u : ~0u;
        }
        spin_unlock_irqrestore(&j->lock, flags);
    }
    return rc < 0 ? rc : 0;
}

/**
 * Log one descriptor and the blocks it names, from `*from` on, and move `*from`
 * to the first block after them. The descriptor is complete only when all of
 * them have been copied: it goes out with them if their run has not been sent
 * by then, and by itself otherwise. No order is needed among them, since a
 * flush comes before the commit block.
 */
static int log_group(struct logging *l, struct jbd2_block **from)
{
    struct jbd2 *j = l->j;
    struct jbd2_commit *c = l->c;
    uint32_t at = JBD2_HEADER, most = tags_most(j), place = l->at, count = 0, part = 0, flags;
    uint32_t runs;
    struct jbd2_block *jb = *from;
    uint8_t *head, *data, *last = 0;
    int rc = run_next(l, &head);

    if (rc != 0) {
        return rc;
    }
    runs = c->runs;
    k_memset(head, 0, j->block_size);
    record_begin(l, JBD2_DESCRIPTOR);
    for (; jb && count < most; jb = jb->next) {
        if (jb->forgotten) {
            continue;
        }
        if ((jb->blk >> 32) != 0 && !(c->super.incompat & JBD2_INCOMPAT_64BIT)) {
            return -EFBIG;
        }
        rc = run_next(l, &data);
        rc = rc != 0 ? rc : log_bytes(j, jb, data);
        if (rc != 0) {
            return rc;
        }
        flags = count == 0 ? 0 : JBD2_TAG_SAME_UUID;
        if (be32(data) == JBD2_MAGIC) {
            be32_put(data, 0);
            flags |= JBD2_TAG_ESCAPE;
        }
        last = c->page + at;
        tag_put(l, last, jb->blk, data, flags);
        at += c->super.tag_bytes;
        if (count == 0) {
            k_memcpy(c->page + at, c->raw + JBD2_S_UUID, UUID_BYTES);
            at += UUID_BYTES;
        }
        if (c->crc_table) {
            part = jbd2_crc_be(c->crc_table, part, data, j->block_size);
        }
        count++;
    }
    if (last) {
        last[7] |= JBD2_TAG_LAST;
    }
    record_sum(l);
    if (c->crc_table) {
        sum_group(l, part, count);
    }
    *from = jb;
    if (c->runs != runs) {
        return log_write(j, place, 1, c->page);
    }
    k_memcpy(head, c->page, j->block_size);
    return 0;
}

/** Log the blocks of the transaction with their descriptors. */
static int log_blocks(struct logging *l)
{
    struct jbd2_block *jb = l->tx->blocks;
    int rc = 0;

    while (rc == 0) {
        while (jb && jb->forgotten) {
            jb = jb->next;
        }
        if (!jb) {
            break;
        }
        rc = log_group(l, &jb);
    }
    return rc;
}

/** Log the block of revokes in `c->page`, whose bytes in use are `end`. */
static int revokes_put(struct logging *l, uint32_t end)
{
    uint8_t *to;
    int rc = run_next(l, &to);

    if (rc == 0) {
        be32_put(l->c->page + JBD2_R_COUNT, end);
        record_sum(l);
        k_memcpy(to, l->c->page, l->j->block_size);
    }
    return rc;
}

/** Log the revokes of the transaction. */
static int log_revokes(struct logging *l)
{
    uint32_t bytes = revoke_bytes(&l->c->super), at = 0, end = JBD2_R_HEADER, n, i;
    uint32_t full = JBD2_R_HEADER + revokes_most(l->j) * bytes;
    uint64_t blk[32];
    int rc = 0;

    while (rc == 0 && (n = jbd2_revoke_list(l->tx, &at, blk, 32)) != 0) {
        for (i = 0; rc == 0 && i < n; i++) {
            if (end == JBD2_R_HEADER) {
                record_begin(l, JBD2_REVOKE);
            }
            if (bytes == 8) {
                be32_put(l->c->page + end, (uint32_t)(blk[i] >> 32));
            }
            be32_put(l->c->page + end + bytes - 4, (uint32_t)blk[i]);
            end += bytes;
            if (end == full) {
                rc = revokes_put(l, end);
                end = JBD2_R_HEADER;
            }
        }
    }
    return rc == 0 && end != JBD2_R_HEADER ? revokes_put(l, end) : rc;
}

/** The commit block, which goes by itself, after a flush of all before it, and
 * is on the medium when this returns 0. Its time never falls, since a replay
 * takes a damaged commit that is older than the one before it for a
 * leftover. */
static int log_commit(struct logging *l)
{
    struct jbd2_commit *c = l->c;
    uint8_t *p = c->page;
    int64_t sec, nsec;
    int rc;

    if (l->left != 1) {
        klog(KLOG_ERR, "jbd2", "commit: transaction %lu is shorter than reckoned",
             (unsigned long)l->tx->tid);
        return -EUCLEAN;
    }
    rtc_realtime(&sec, &nsec);
    if (sec < c->seconds) {
        sec = c->seconds;
        nsec = 0;
    }
    c->seconds = sec;
    record_begin(l, JBD2_COMMIT);
    be32_put(p + JBD2_C_SEC, (uint32_t)((uint64_t)sec >> 32));
    be32_put(p + JBD2_C_SEC + 4, (uint32_t)sec);
    be32_put(p + JBD2_C_SEC + 8, (uint32_t)nsec);
    if (c->crc_table) {
        p[JBD2_C_CHKSUM_TYPE] = JBD2_CRC32_CHKSUM;
        p[JBD2_C_CHKSUM_SIZE] = 4;
        be32_put(p + JBD2_C_CHKSUM, l->sum);
    } else if (c->super.tail != 0) {
        be32_put(p + JBD2_C_CHKSUM, crc32c(c->super.seed, p, l->j->block_size));
    }
    rc = bcache_flush(l->j->dev);
    if (rc == 0) {
        rc = log_write(l->j, l->at, 1, p);
    }
    return rc == 0 ? bcache_flush(l->j->dev) : rc;
}

/* ---- the commit ---- */

/** Take the blocks of the log that `tx` needs, in one hold of the lock with
 * their count, by which a start stops keeping them for it. They are free: no
 * handle opened that would have left too few. The log may end at the last
 * number of 32 bits, so the head and the count are never added past its end. */
static int commit_room(struct jbd2 *j, struct jbd2_tx *tx)
{
    uint32_t tags = tags_most(j), revokes = revokes_most(j), count, left, flags;
    int rc = 0;

    count =
        tx->nblocks + (tx->nblocks + tags - 1) / tags + (tx->nrevokes + revokes - 1) / revokes + 1;
    flags = spin_lock_irqsave(&j->lock);
    if (count > j->free) {
        rc = -ENOSPC;
    } else {
        left = j->last - j->head;
        tx->log_first = j->head;
        tx->log_count = count;
        j->free -= count;
        j->head = count < left ? j->head + count : j->first + (count - left);
    }
    spin_unlock_irqrestore(&j->lock, flags);
    if (rc != 0) {
        klog(KLOG_ERR, "jbd2", "commit: transaction %lu needs %lu blocks of the log, %lu are free",
             (unsigned long)tx->tid, (unsigned long)count, (unsigned long)j->free);
    }
    return rc;
}

/** Put the data of the files that `tx` names on the device. */
static int commit_data(struct jbd2 *j, const struct jbd2_tx *tx)
{
    const struct jbd2_data *d;
    int rc = j->error;

    for (d = tx->data; d && rc == 0; d = d->next) {
        rc = j->ops->data(j->arg, d->file, d->first, d->last, tx->closed_at);
        rc = rc ? rc : j->error;
    }
    return rc;
}

/** Write the closed transaction `tx` to the log, with its commit block. */
static int commit_write(struct jbd2 *j, struct jbd2_tx *tx)
{
    struct jbd2_commit *c = j->commit;
    struct logging l;
    uint32_t flags;
    int rc = commit_room(j, tx);

    if (rc == 0) {
        rc = commit_data(j, tx);
    }
    if (rc != 0) {
        return rc;
    }
    flags = spin_lock_irqsave(&j->lock);
    tx->state = JBD2_TX_LOGGING;
    spin_unlock_irqrestore(&j->lock, flags);
    if (c->super.start == 0) {
        j->tail = tx->log_first;
        rc = jbd2_super_write(j, tx->tid, tx->log_first);
    }
    l.j = j;
    l.c = c;
    l.tx = tx;
    l.at = tx->log_first;
    l.left = tx->log_count;
    l.sum = ~0u;
    c->run_count = 0;
    if (rc == 0) {
        rc = log_revokes(&l);
    }
    if (rc == 0) {
        rc = log_blocks(&l);
    }
    if (rc == 0) {
        rc = run_write(&l);
    }
    return rc == 0 ? log_commit(&l) : rc;
}

/** Commit the running transaction, if any, unless the file system refuses
 * changes (`ops->stopped`). One that failed stays `j->committing` until the
 * journal is closed: its blocks go nowhere, but who reads them still finds
 * them. */
static void commit(struct jbd2 *j)
{
    struct jbd2_commit *c = j->commit;
    struct jbd2_tx *tx = jbd2_tx_close(j);
    uint32_t flags, tid;
    uint64_t cpus = 0;
    int rc;

    if (!tx) {
        return;
    }
    tid = tx->tid;
    rc = j->ops->stopped(j->arg);
    if (rc == 0) {
        rc = commit_write(j, tx);
    }
    if (rc != 0) {
        jbd2_abort(j, rc);
        return;
    }
    jbd2_tx_done(tx);
    c->waiting++;
    j->ops->committed(j->arg, tid);
    flags = spin_lock_irqsave(&j->lock);
    j->done_tid = tid;
    if (jbd2_tid_before(j->asked_tid, tid)) {
        j->asked_tid = tid;
    }
    wq_wake_all_deferred(&j->done_wq, &cpus);
    wq_wake_all_deferred(&j->room_wq, &cpus);
    spin_unlock_irqrestore(&j->lock, flags);
    sched_kick_cpus(cpus);
}

/* ---- the thread ---- */

/* What a turn does. */
enum duty {
    DUTY_NONE,
    DUTY_NOTE,   /* write the abort's error into the superblock */
    DUTY_COMMIT, /* commit the running transaction */
    DUTY_ROOM,   /* free the blocks of the log that a start waits for */
    DUTY_EMPTY   /* and those the next ones will */
};

/** The tick at which the running transaction is to commit, or 0, as after an
 * abort, when none does. Under `j->lock`. */
static uint64_t commit_due(const struct jbd2 *j)
{
    return j->running && !j->error ? j->running->born + tick_centisecs(COMMIT_AGE) : 0;
}

/** Whether the log is so full, or so many transactions wait for their places,
 * that the thread checkpoints unasked, which it tries once for each commit. */
static int log_heavy(const struct jbd2 *j, const struct jbd2_commit *c)
{
    return (j->free < (j->last - j->first) / 4 * EMPTY_BELOW || c->waiting > EMPTY_WAITING) &&
           j->placing && !(c->tried && c->tried_tid == j->done_tid);
}

/** Whether somebody waits for the commit of the running transaction, under
 * `j->lock`. */
static int asked_locked(const struct jbd2 *j)
{
    return j->running && !jbd2_tid_before(j->asked_tid, j->running->tid);
}

int jbd2_commit_asked(struct jbd2 *j)
{
    uint32_t flags = spin_lock_irqsave(&j->lock);
    int asked = asked_locked(j);

    spin_unlock_irqrestore(&j->lock, flags);
    return asked;
}

/** What the next turn does, under `j->lock`: nothing while one is made, or once
 * the journal is being closed, whose caller does the rest. */
static enum duty duty_next(const struct jbd2 *j)
{
    const struct jbd2_commit *c = j->commit;

    if (c->turning || c->stop) {
        return DUTY_NONE;
    }
    if (j->error) {
        return c->noted ? DUTY_NONE : DUTY_NOTE;
    }
    if (asked_locked(j) || (j->running && tick_count() >= commit_due(j))) {
        return DUTY_COMMIT;
    }
    if (j->asked_room != 0) {
        return DUTY_ROOM;
    }
    return log_heavy(j, c) ? DUTY_EMPTY : DUTY_NONE;
}

/** Write the error of the abort into the journal's superblock, whose tail
 * stays, so that the next mount and `e2fsck` find it. The abort has halted the
 * cache, which flushes nothing from then on, so the flush behind the note is
 * the disk's own. The disk may refuse this too. */
static void error_note(struct jbd2 *j)
{
    struct jbd2_commit *c = j->commit;
    int rc;

    c->noted = 1;
    be32_put(c->raw + JBD2_S_ERRNO, (uint32_t)j->error);
    rc = jbd2_super_write(j, c->super.sequence, c->super.start);
    if (rc == 0) {
        rc = block_flush(j->dev);
    }
    klog(KLOG_ERR, "jbd2", "aborted: error %d, %s", j->error,
         rc == 0 ? "noted in the journal" : "which the journal could not note");
}

/** Free the `room` blocks of the log a start has asked for. What a running
 * transaction keeps from its place needs that one's commit first. What the file
 * system is to log again needs a start itself, so a log that is full behind
 * that alone never has room. */
static void room_make(struct jbd2 *j)
{
    uint32_t room = j->asked_room, flags;
    uint64_t cpus = 0;

    if (jbd2_checkpoint(j, room) == 0 && j->free < room) {
        commit(j);
        if (j->error == 0 && jbd2_checkpoint(j, room) == 0 && j->free < room && jbd2_held_up(j)) {
            klog(KLOG_ERR, "jbd2", "checkpoint: the log is full behind blocks that name lost data");
            jbd2_abort(j, -EIO);
        }
    }
    flags = spin_lock_irqsave(&j->lock);
    if (j->asked_room == room) {
        j->asked_room = 0;
    }
    wq_wake_all_deferred(&j->room_wq, &cpus);
    spin_unlock_irqrestore(&j->lock, flags);
    sched_kick_cpus(cpus);
}

/** Checkpoint before anybody waits for it: a part of the log, or all of it when
 * the transactions are too many. */
static void log_empty(struct jbd2 *j)
{
    struct jbd2_commit *c = j->commit;
    uint32_t log = j->last - j->first;

    c->tried = 1;
    c->tried_tid = j->done_tid;
    (void)jbd2_checkpoint(j, c->waiting > EMPTY_WAITING ? log : log / 4 * EMPTY_TO);
}

/** Count the caller as a holder of a file's lock for the time it commits, or
 * with -1 no more. When it needs a buffer the cache then writes back no block
 * of another volume whose file is on this one (`file_locks`, process.h), since
 * that write would open a handle here and might wait for this very commit. */
static void commits_count(int by)
{
    if (current_proc) {
        current_proc->file_locks += by;
    }
}

/** Make one turn. Returns whether there was anything to do, or another process
 * makes one. */
static int turn(struct jbd2 *j)
{
    struct jbd2_commit *c = j->commit;
    uint32_t flags = spin_lock_irqsave(&j->lock);
    enum duty duty = duty_next(j);

    if (duty != DUTY_NONE) {
        c->turning = 1;
    }
    spin_unlock_irqrestore(&j->lock, flags);
    commits_count(1);
    switch (duty) {
    case DUTY_NOTE:
        error_note(j);
        break;
    case DUTY_COMMIT:
        commit(j);
        break;
    case DUTY_ROOM:
        room_make(j);
        break;
    case DUTY_EMPTY:
        log_empty(j);
        break;
    case DUTY_NONE:
    default:
        break;
    }
    commits_count(-1);
    if (duty == DUTY_NONE) {
        return 0;
    }
    flags = spin_lock_irqsave(&j->lock);
    c->turning = 0;
    spin_unlock_irqrestore(&j->lock, flags);
    return 1;
}

/* What the thread's sleep ends for: work, or another time to wake at. */
struct thread_wait {
    struct jbd2 *j;
    uint64_t due;
};

/** Whether the thread's sleep, a `struct thread_wait`, is over. */
static int thread_called(void *arg)
{
    const struct thread_wait *w = arg;
    const struct jbd2_commit *c = w->j->commit;
    uint32_t flags = spin_lock_irqsave(&w->j->lock);
    int called = c->stop || duty_next(w->j) != DUTY_NONE || commit_due(w->j) != w->due;

    spin_unlock_irqrestore(&w->j->lock, flags);
    return called;
}

/** Whether the thread is to leave the journal. */
static int thread_stopped(struct jbd2 *j)
{
    uint32_t flags = spin_lock_irqsave(&j->lock);
    int stop = ((const struct jbd2_commit *)j->commit)->stop;

    spin_unlock_irqrestore(&j->lock, flags);
    return stop;
}

/** The thread's service of one journal, until `jbd2_close`. It is marked as in
 * a call while it makes a turn, since a disk sleeps its caller only there. Once
 * `serving` is 0 the record may be gone. */
static void thread_serve(struct work *work)
{
    struct jbd2_commit *c =
        (struct jbd2_commit *)(void *)((uint8_t *)work - offsetof(struct jbd2_commit, work));
    struct thread_wait w;
    uint32_t flags;

    w.j = c->j;
    while (!thread_stopped(w.j)) {
        current_proc->in_syscall = 1;
        while (!thread_stopped(w.j) && turn(w.j)) {
            sched_service_point();
        }
        current_proc->in_syscall = 0;
        flags = spin_lock_irqsave(&w.j->lock);
        w.due = commit_due(w.j);
        current_proc->wakeup_tick = w.due;
        spin_unlock_irqrestore(&w.j->lock, flags);
        (void)wq_wait_event_idle(&w.j->commit_wq, thread_called, &w);
        current_proc->wakeup_tick = 0;
    }
    flags = spin_lock_irqsave(&w.j->lock);
    c->serving = 0;
    spin_unlock_irqrestore(&w.j->lock, flags);
}

/* The threads that serve no journal. */
static struct jbd2_thread *threads_free;
static struct spinlock threads_lock = SPINLOCK_INIT_NAMED("jbd2_threads");

/** A thread for one more journal, or NULL without memory. */
static struct jbd2_thread *thread_take(void)
{
    uint32_t flags = spin_lock_irqsave(&threads_lock);
    struct jbd2_thread *t = threads_free;

    if (t) {
        threads_free = t->next;
    }
    spin_unlock_irqrestore(&threads_lock, flags);
    if (t) {
        return t;
    }
    t = kzalloc(sizeof(*t));
    if (t) {
        t->queue = workq_create("jbd2", WORKQ_ORDERED);
    }
    if (t && !t->queue) {
        kfree(t);
        t = 0;
    }
    return t;
}

/** Keep the thread `t`, whose journal is closed, for another. */
static void thread_give(struct jbd2_thread *t)
{
    uint32_t flags = spin_lock_irqsave(&threads_lock);

    t->next = threads_free;
    threads_free = t;
    spin_unlock_irqrestore(&threads_lock, flags);
}

/* With the scheduler off, a process that stands in the middle of the thread's
 * turn or has a handle open never goes on, so nothing can be committed any more
 * and the log stays as it is for a replay. */
int jbd2_turn_here(struct jbd2 *j)
{
    const struct jbd2_commit *c = j->commit;
    uint32_t flags;
    int stuck;

    if (work_threads_run()) {
        return 0;
    }
    flags = spin_lock_irqsave(&j->lock);
    stuck = !j->error && !sched_is_enabled() &&
            (c->turning || (j->running && j->running->handles != 0));
    spin_unlock_irqrestore(&j->lock, flags);
    if (stuck) {
        jbd2_abort(j, -EIO);
        return 1;
    }
    return turn(j);
}

/* ---- commits asked for ---- */

/* A commit asked for already needs no second wake. An ID that no transaction
 * has yet would have each one commit at its first handle. */
void jbd2_commit_ask(struct jbd2 *j, uint32_t tid)
{
    uint32_t flags = spin_lock_irqsave(&j->lock);
    uint64_t cpus = 0;

    if (jbd2_tid_before(j->asked_tid, tid) && jbd2_tid_before(tid, j->next_tid)) {
        j->asked_tid = tid;
        wq_wake_all_deferred(&j->commit_wq, &cpus);
    }
    spin_unlock_irqrestore(&j->lock, flags);
    sched_kick_cpus(cpus);
}

/* What `jbd2_commit_wait` waits for. */
struct commit_wait {
    struct jbd2 *j;
    uint32_t tid;
};

/** Whether the wait `arg` is over: 1 once the transaction is on the medium, or
 * was never begun, and -1 when it never will be. */
static int commit_over(void *arg)
{
    const struct commit_wait *w = arg;
    uint32_t flags = spin_lock_irqsave(&w->j->lock);
    int over = !jbd2_tid_before(w->j->done_tid, w->tid) || !jbd2_tid_before(w->tid, w->j->next_tid)
                   ? 1
                   : -(w->j->error != 0);

    spin_unlock_irqrestore(&w->j->lock, flags);
    return over;
}

int jbd2_commit_wait(struct jbd2 *j, uint32_t tid)
{
    struct commit_wait w;
    int over;

    w.j = j;
    w.tid = tid;
    jbd2_tx_may_wait(j);
    jbd2_commit_ask(j, tid);
    while ((over = commit_over(&w)) == 0) {
        if (!jbd2_turn_here(j)) {
            (void)wq_wait_event_nointr(&j->done_wq, commit_over, &w);
        }
    }
    return over > 0 ? 0 : j->error;
}

/* An aborted journal is an error for a sync also when every transaction was
 * committed before: one of its blocks may not have reached its place. */
int jbd2_sync(struct jbd2 *j)
{
    uint32_t flags = spin_lock_irqsave(&j->lock);
    const struct jbd2_tx *tx = j->running ? j->running : j->committing;
    uint32_t tid = tx ? tx->tid : j->done_tid;
    int rc;

    spin_unlock_irqrestore(&j->lock, flags);
    rc = jbd2_commit_wait(j, tid);
    return rc ? rc : j->error;
}

/* The commit's own wait, for the last handle, goes on: only a handle's end is
 * what it waits for. */
void jbd2_abort(struct jbd2 *j, int error)
{
    uint32_t flags = spin_lock_irqsave(&j->lock);
    uint64_t cpus = 0;
    int first = j->error == 0;

    if (first) {
        j->error = error;
        j->asked_room = 0;
        wq_wake_all_deferred(&j->room_wq, &cpus);
        wq_wake_all_deferred(&j->commit_wq, &cpus);
        wq_wake_all_deferred(&j->done_wq, &cpus);
    }
    spin_unlock_irqrestore(&j->lock, flags);
    sched_kick_cpus(cpus);
    if (first) {
        bcache_halt_writes(j->dev);
        j->ops->aborted(j->arg, error);
    }
}

/* ---- the beginning and the end ---- */

/** Set the features of the superblock in `c->raw` that this journal is written
 * with: version 2, revokes, block numbers of 64 bits for a volume that has
 * them, and with `sums` a checksum in every block. They go to the disk with the
 * first commit, whose superblock says too that the log is no longer empty. */
static void super_upgrade(struct jbd2 *j, int sums)
{
    struct jbd2_commit *c = j->commit;
    uint32_t compat, incompat;

    if (c->super.version == 1) {
        k_memset(c->raw + JBD2_S_COMPAT, 0, j->block_size - JBD2_S_COMPAT);
        be32_put(c->raw + 4, JBD2_SUPER_V2);
        be32_put(c->raw + JBD2_S_NR_USERS, 1);
    }
    compat = be32(c->raw + JBD2_S_COMPAT);
    incompat = be32(c->raw + JBD2_S_INCOMPAT) | JBD2_INCOMPAT_REVOKE;
    if ((j->dev->sector_count >> 32) >= j->block_size / BLOCK_SECTOR_SIZE) {
        incompat |= JBD2_INCOMPAT_64BIT;
    }
    if (sums) {
        compat &= ~JBD2_COMPAT_CHECKSUM;
        incompat = (incompat & ~JBD2_INCOMPAT_CSUM_V2) | JBD2_INCOMPAT_CSUM_V3;
        c->raw[JBD2_S_CHECKSUM_TY] = JBD2_CRC32C_CHKSUM;
        c->super.tail = 4;
    }
    be32_put(c->raw + JBD2_S_COMPAT, compat);
    be32_put(c->raw + JBD2_S_INCOMPAT, incompat);
    be32_put(c->raw + JBD2_S_ERRNO, 0);
}

/** Read the journal's superblock and take its bounds and features. */
static int super_open(struct jbd2 *j, const struct jbd2_setup *setup)
{
    struct jbd2_commit *c = j->commit;
    uint32_t sectors = j->block_size / BLOCK_SECTOR_SIZE;
    const char *why = "a journal of no blocks";
    uint64_t phys;
    int rc = -EUCLEAN;

    if (jbd2_log_block(j->log, 0, &phys) != 0) {
        why = "a journal superblock that cannot be read";
        rc = block_request(j->dev, 0, phys * sectors, sectors, c->raw);
    }
    if (rc == 0) {
        rc = jbd2_super_read(c->raw, j->block_size, j->log->blocks, &c->super, &why);
    }
    if (rc == 0 && c->super.start != 0) {
        why = "a journal that was not replayed";
        rc = -EUCLEAN;
    }
    if (rc == 0) {
        super_upgrade(j, setup->sums);
        jbd2_super_tail(c->raw, &c->super, setup->sequence, 0);
        rc = jbd2_super_read(c->raw, j->block_size, j->log->blocks, &c->super, &why);
    }
    if (rc != 0) {
        klog(KLOG_ERR, "jbd2", "open: refused: %s (%d)", why, rc);
        return rc;
    }
    if (c->super.compat & JBD2_COMPAT_CHECKSUM) {
        c->crc_table = kmalloc(256 * sizeof(uint32_t));
        if (!c->crc_table) {
            return -ENOMEM;
        }
        jbd2_crc_be_fill(c->crc_table);
    }
    j->first = j->head = j->tail = c->super.first;
    j->last = c->super.last;
    j->free = j->last - j->first;
    return 0;
}

/** Set aside the pages a commit fills. The run is as long as the heap has pages
 * in a row for, and one page does. */
static int pages_take(struct jbd2 *j)
{
    struct jbd2_commit *c = j->commit;

    c->raw = kalloc_pages(1, NULL);
    c->page = kalloc_pages(1, NULL);
    c->run_pages = RUN_PAGES;
    while (!c->run && c->run_pages > 1) {
        c->run = kalloc_pages_try(c->run_pages, NULL);
        if (!c->run) {
            c->run_pages /= 2;
        }
    }
    if (!c->run) {
        c->run = kalloc_pages(1, NULL);
    }
    c->run_most = c->run_pages * (PAGE_BYTES / j->block_size);
    return c->raw && c->page && c->run ? 0 : -ENOMEM;
}

/** Give back the record of `j` and what it has, but for its log. */
static void journal_free(struct jbd2 *j)
{
    struct jbd2_commit *c = j->commit;

    if (c->raw) {
        kfree_pages(c->raw, 1);
    }
    if (c->page) {
        kfree_pages(c->page, 1);
    }
    if (c->run) {
        kfree_pages(c->run, c->run_pages);
    }
    if (c->thread) {
        thread_give(c->thread);
    }
    kfree(c->crc_table);
    kfree(c);
    kfree(j);
}

int jbd2_open(const struct jbd2_setup *setup, struct jbd2 **out)
{
    struct jbd2 *j;
    struct jbd2_commit *c;
    int rc;

    *out = 0;
    if (setup->block_size != 1024 && setup->block_size != 2048 && setup->block_size != 4096) {
        return -EOPNOTSUPP;
    }
    j = kzalloc(sizeof(*j));
    c = kzalloc(sizeof(*c));
    if (!j || !c) {
        kfree(j);
        kfree(c);
        return -ENOMEM;
    }
    j->commit = c;
    c->j = j;
    j->dev = setup->dev;
    j->ops = setup->ops;
    j->arg = setup->arg;
    j->log = setup->log;
    j->block_size = setup->block_size;
    j->next_tid = setup->sequence;
    j->asked_tid = j->done_tid = setup->sequence - 1;
    spin_lock_init(&j->lock, "jbd2");
    wait_queue_init(&j->handles_wq);
    wait_queue_init(&j->room_wq);
    wait_queue_init(&j->commit_wq);
    wait_queue_init(&j->done_wq);
    work_init(&c->work, thread_serve);
    rc = pages_take(j);
    if (rc == 0) {
        rc = super_open(j, setup);
    }
    if (rc == 0) {
        jbd2_tx_setup(j, setup->share);
        c->thread = thread_take();
        rc = c->thread ? bcache_journal(j->dev, jbd2_wrote, j) : -ENOMEM;
    }
    if (rc != 0) {
        journal_free(j);
        return rc;
    }
    c->serving = 1;
    (void)work_queue(c->thread->queue, &c->work);
    *out = j;
    return 0;
}

/** Give back every transaction of `j`, the oldest first. What an abort left in
 * them goes nowhere. */
static void journal_drop(struct jbd2 *j)
{
    struct jbd2_tx *tx;

    while ((tx = j->placing) != 0) {
        j->placing = tx->next;
        jbd2_tx_drop(tx);
    }
    if (j->committing) {
        jbd2_tx_drop(j->committing);
    }
    if (j->running) {
        jbd2_tx_drop(j->running);
    }
    j->committing = j->running = 0;
}

/** End the thread's service of `j`. Returns 0 when it stands in the middle of a
 * turn that nobody can end, since the scheduler is off. */
static int thread_end(struct jbd2 *j)
{
    struct jbd2_commit *c = j->commit;
    uint32_t flags = spin_lock_irqsave(&j->lock);
    uint64_t cpus = 0;
    int alone, waited;

    c->stop = 1;
    wq_wake_all_deferred(&j->commit_wq, &cpus);
    spin_unlock_irqrestore(&j->lock, flags);
    sched_kick_cpus(cpus);
    waited = work_cancel_wait(&c->work);
    flags = spin_lock_irqsave(&j->lock);
    if (waited) {
        c->serving = 0; /* no thread took it up */
    }
    alone = !c->turning;
    spin_unlock_irqrestore(&j->lock, flags);
    return alone;
}

int jbd2_close(struct jbd2 *j)
{
    struct jbd2_commit *c = j->commit;
    uint32_t flags;
    int rc, serving;

    if (!thread_end(j)) {
        jbd2_abort(j, -EIO);
        return -EIO; /* the thread may go on one day, so the record stays */
    }
    jbd2_tx_may_wait(j);
    commits_count(1);
    if (!j->error) {
        commit(j);
    }
    if (!j->error && jbd2_checkpoint(j, j->last - j->first) == 0 && j->placing) {
        klog(KLOG_ERR, "jbd2", "close: transaction %lu has blocks that cannot be placed",
             (unsigned long)j->placing->tid);
        jbd2_abort(j, -EIO);
    }
    if (j->error && !c->noted) {
        error_note(j);
    }
    rc = j->error;
    journal_drop(j);
    commits_count(-1);
    (void)bcache_journal(j->dev, 0, 0);
    jbd2_log_close(j->log);
    flags = spin_lock_irqsave(&j->lock);
    serving = c->serving;
    spin_unlock_irqrestore(&j->lock, flags);
    if (!serving) { /* or it stays for the same reason */
        journal_free(j);
    }
    return rc;
}
