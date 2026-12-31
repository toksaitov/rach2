#ifndef _BCACHE_H_
#define _BCACHE_H_

#include "../block/block.h"
#include "../proc/wait_queue.h"

/*
 * bcache: the buffer cache under the mounted file systems.
 *
 * The operations are the ones in Lions' commentary: get a block and hold it,
 * release it, mark it dirty, write a device's dirty buffers, drop a device's
 * buffers at unmount. A block is eight sectors; the last block of a device
 * whose sector count is not a multiple of eight is read and written as the
 * sectors that exist.
 *
 * Writes: metadata is written through and data is written back. A file
 * system writes a metadata buffer with `bcache_write`, which reaches the
 * device before it returns, so the order in which a driver writes metadata
 * is the order in which it reaches the disk. Data goes through
 * `bcache_dirty` and reaches the disk at eviction, at `fsync`, at `sync`,
 * and through the kernel's flusher (`writeback.h`), which writes it back
 * once it has been dirty for `dirty_expire_centisecs` or the dirty buffers
 * pass the background threshold, as Linux's does. Eviction, the flusher and
 * a writer past the dirty limit write without the disk's flush; `fsync`,
 * `sync` and an unmount end with it. A dirty victim is written before its
 * buffer is reused. A write that fails, by either path, is recorded
 * against the device through `vfs_device_failed`: the mounts on it go
 * read-only, and the buffer stays dirty for a later sync to try again. Where
 * the file system asks for it (`bcache_refusals`), a write of a file's data
 * that fails twice is that file's loss alone, and all else goes on.
 *
 * A held buffer is busy: a second process that asks for it sleeps on the
 * buffer's queue and is woken at release, as Linux's `lock_buffer` sleeps.
 * One that finds it taken again when it wakes takes it in turn before those
 * who come later (bcache.c, The turns).
 * Any number of readers may instead share a cached one and read it in place
 * (`bcache_share`), where Linux's hold its page by a count; it is then busy
 * to whoever would change it.
 *
 * Locks: every call takes its own. A get that finds its block cached, or a
 * clean buffer to fill, a release, a share, an invalidation and the questions
 * `bcache_cached`, `bcache_state`, `bcache_copy_cached`, `bcache_ready`,
 * `bcache_busy`, `bcache_wait_unheld` and `bcache_wait_unheld_killable` take
 * the cache's spinlock for their bookkeeping. A dirty mark, a write, a sync, a
 * reserve, the writes of a shrink, the removal of a device, the release of a
 * dirty buffer that a removal or an invalidation marked to drop, and a get that
 * searches the cache for a victim, which it may write, take the cache's write
 * lock too, a mutex, which keeps the order the dirty marks give and which each
 * gives up around its requests and waits; a caller may hold buffers and its own
 * sleeping locks when it calls them. A get with interrupts off takes no mutex:
 * it fills a miss only from an empty or a clean buffer. A failed write is
 * recorded against the device's mounts (`vfs_device_failed`) with the write
 * side's lock held where the caller holds it. Deadlock is kept out by two
 * checked rules: a process holds at most `BCACHE_HOLD_MAX` buffers, and while
 * it holds any it may take only a higher block on the same device. A release or
 * a dirty mark by a process that does not hold the buffer is a defect too.
 * `bcache_get`, `bcache_release` and `bcache_dirty` panic on a violation, so a
 * file system that breaks a rule fails in the host test and not on a machine.
 */

/* Policy: the fewest buffers the cache makes room for, however small the
 * target the memory gives it: a file system holds up to BCACHE_HOLD_MAX at
 * once, a write of one takes one more under it, and a second process needs
 * the same. The most is half the caches' target, or what
 * `bcache_set_limit` says. */
#define BCACHE_MIN_BUFFERS   16
#define BCACHE_BLOCK_PLACES  3u
#define BCACHE_BLOCK_SECTORS (1u << BCACHE_BLOCK_PLACES)
#define BCACHE_BLOCK_BYTES   (BCACHE_BLOCK_SECTORS * BLOCK_SECTOR_SIZE)
#define BCACHE_HOLD_MAX      4
/* The least part of a buffer that is one file's (`bcache_data`), in sectors: a
 * cluster of FAT32 can be one, and so can what KRFFS has between two
 * headers. */
#define BCACHE_FILE_SECTORS  1u
/* A dirty buffer's place in its device's writeback: a `first` buffer reaches
 * the device before any `after` buffer of the device marked after it,
 * whichever path writes; 0 is no place. The marks clear with the write. */
#define BCACHE_ORDER_FIRST   1
#define BCACHE_ORDER_AFTER   2

struct dirty_list;
struct buffer_wait;

struct bbuf {
    struct bbuf *next;   /* the cache's list of buffers */
    struct bbuf *prev;   /* the buffer before it on that list, or NULL */
    struct bbuf *hnext;  /* the next buffer in its hash bucket */
    block_device_t *dev; /* NULL: the buffer is empty */
    uint64_t blk;        /* block index on dev, in blocks of 8 sectors, or of
                          * fewer after `bcache_set_block` */
    uint8_t *data;       /* BCACHE_BLOCK_BYTES, only the tail sectors valid
                          * on a short last block */
    uint32_t bytes;      /* valid bytes: a whole block, or the short tail */
    int dirty;
    /* The device has gone while this buffer was held: it is dropped at the
     * release rather than at the removal, because a buffer cannot be reused
     * under the process that holds it. */
    int discard;
    int holder;                 /* pid holding it, or -1 */
    int writing;                /* its holder only writes it out and stores
                                 * nothing in it (`bcache_share`) */
    volatile uint32_t readers;  /* those who read it in place (`bcache_share`),
                                 * marked for the last (bcache.c, `shared`) */
    uint64_t releases;          /* holds ended, under cache_spin; kept across reuse */
    uint32_t stamp;             /* the number of its last move to the end of the release order */
    int waiters;                /* processes waiting for the hold to end or for a turn,
                                 * woken or not */
    struct buffer_wait *turns;  /* the last on its queue of turns (bcache.c, The turns),
                                 * or NULL */
    int write_failed;           /* its last write failed: not a victim until one succeeds;
                                 * clear while clean */
    int order;                  /* BCACHE_ORDER_FIRST, BCACHE_ORDER_AFTER or 0 */
    uint64_t owner;             /* the one file this dirty block is written for,
                                 * or 0 for a shared block; clear while clean */
    int level;                  /* its height among its owner's pointer blocks:
                                 * 1 names data, 0 is no pointer block; clear
                                 * while clean (`bcache_dirty_pointer`) */
    int mixed;                  /* it has dirty data of several files, and `owner`
                                 * is 0: a sync of any of them writes it
                                 * (`bcache_dirty_part`); clear while clean */
    uint64_t dirtied;           /* the count of dirty marks when it last went
                                 * dirty; 0 while clean */
    uint64_t touched;           /* the count at its last dirty mark */
    int entry;                  /* a directory's entries, which no rule of the
                                 * classes waits for: only an order does
                                 * (`bcache_dirty_entry`); clear while clean */
    int only;                   /* one of them is a file's only name, which the
                                 * removal of another file's last one waits for
                                 * (`bcache_entry_only`); clear while clean */
    uint64_t nameless;          /* the mark at which a new directory block held
                                 * no name yet, while the device has had none of
                                 * the names put in since, or 0
                                 * (`bcache_entry_new`) */
    int version;                /* an earlier image of its block, kept for the
                                 * orders that wait for it: keyed to no index,
                                 * release order or list of all buffers */
    struct bbuf *older;         /* the next older image of its block not yet
                                 * written, or NULL */
    struct bbuf *newer;         /* for an image, the next newer one, or the
                                 * keyed buffer */
    uint64_t need;              /* the latest mark an order waits for in this
                                 * buffer's bytes, or 0 (`bcache_change`) */
    struct bcache_waits *waits; /* the orders it waits for, or NULL */
    int after_names;            /* the disk is flushed before it while the disk
                                 * alone has a directory's block written before
                                 * its last mark (`bcache_after_names`); clear
                                 * while clean */
    uint32_t seen;              /* the last look along a block's way that met
                                 * it (bcache.c, `way_level`) */
    uint32_t kept;              /* the sectors, a bit each from the lowest, that
                                 * the device's journal keeps from their places
                                 * (`bcache_journal_hold`) */
    uint32_t owed;              /* the sectors changed since they were written
                                 * that may go now, on a device with a journal
                                 * or after a mark of a part, none of them in
                                 * `kept`; 0 in a dirty buffer stands for all
                                 * it has */
    uint32_t checked;           /* the sectors whose content the file system has
                                 * found sound since they were read, for its
                                 * use; clear in a buffer just given a block.
                                 * The bits from 16 on are the file system's
                                 * alone, and say nothing without a sector's */
    void *journal;              /* the journal's record of its blocks, for
                                 * its use; while it is set the buffer keeps
                                 * its block */
    /* What the disk refuses of files' data (`bcache_refusals`), a bit for each
     * sector: the file whose data each part is, or 0; those of blocks new to
     * the file, which the disk has not had yet; those it refused, which no
     * write takes; those of them that `bcache_refused_untold` has yet to give;
     * and those of new blocks that it refused and has not had since. Then
     * whether its next write goes alone, since a run with it failed, the count
     * of refusals at its last, and its place among the device's. */
    uint32_t file[BCACHE_BLOCK_SECTORS / BCACHE_FILE_SECTORS];
    uint32_t unhad;
    uint32_t refused;
    uint32_t untold;
    uint32_t missing;
    int alone;
    uint64_t refusal;
    struct bbuf *refused_next;
    struct bbuf *refused_prev;
    wait_queue_t wq;        /* who waits for the hold to end */
    struct bbuf *hold_next; /* the next buffer its holder holds */
    struct bbuf *lru_prev;  /* the keyed buffers in release order, oldest first */
    struct bbuf *lru_next;
    struct bbuf *empty_next; /* the next buffer keyed to nothing */
    struct bbuf *dirty_prev; /* its dirty list, by class, latest first */
    struct bbuf *dirty_next;
    struct bbuf *dev_dirty_prev; /* its device's dirty buffers, latest first */
    struct bbuf *dev_dirty_next;
    /* its list in the index of what blocks that name others may wait for
     * (bcache.c, `kin_of`), latest first, or NULL */
    struct dirty_list *kin;
    struct bbuf *kin_prev;
    struct bbuf *kin_next;
};

/* The orders a dirty buffer waits for: each a block, by its buffer, as it
 * stood at a count of marks (`bcache_order_after`). */
struct bcache_wait {
    struct bbuf *t;      /* the block's buffer, kept by a count in its waiters,
                          * or NULL for an order met when the wait was made */
    block_device_t *dev; /* its key then, to tell a buffer used again */
    uint64_t blk;
    uint64_t owner; /* the owner whose part of the block it waits for, or 0
                     * for the whole block (`bcache_order_slot`) */
    uint64_t k;     /* the count of marks it waits for */
    uint64_t met;   /* the latest count of an order on the block that was met
                     * when it was made, or 0: nothing waits for it, but a
                     * flush goes by it as by `k` (`needs_unflushed`) */
};

struct bcache_waits {
    uint32_t n;
    uint32_t cap;
    struct bcache_wait w[1]; /* `cap` of them */
};

/**
 * Find or read block `blk` of `dev` and hold it.
 *
 * A miss on the block after the last one read from the device reads a run
 * of the blocks that follow with it. May sleep on the device, on a busy
 * buffer and on the write of a dirty victim, and panics when the caller
 * breaks a hold rule.
 *
 * A cache whose buffers others hold passes its limit by the one buffer, or,
 * when they are dirty or the heap is low, is waited for unless the caller's own
 * holds or locks forbid it.
 *
 * @return the buffer, held; NULL for a block past the device's end, a failed
 *         read, or a full cache with no buffer it may write: a journal keeps
 *         them, or a failed write bars theirs; and with interrupts off, where
 *         it cannot sleep, for one with no clean buffer that nobody holds.
 */
struct bbuf *bcache_get(block_device_t *dev, uint64_t blk);

/**
 * Find block `blk` of `dev`, or take a buffer for it zeroed without a read.
 *
 * For a block the caller will write whole, or wants zeros in: the device's
 * bytes would be thrown away, and on a stick the read costs what the write
 * does. A cached block is returned as it is. Held, or NULL on an unwritable
 * full cache.
 */
struct bbuf *bcache_get_blank(block_device_t *dev, uint64_t blk);

/** Get a held buffer as `bcache_get`, or `bcache_get_blank` with `blank`
 * set. In `*error`, 0, -ENOMEM when the cache has no buffer to give, or
 * -EIO for a failed read or a block outside the device. */
struct bbuf *bcache_get_status(block_device_t *dev, uint64_t blk, int blank, int *error);

/** Let a held buffer go and wake whoever waits for it; it becomes the most
 * recently released. A buffer of a device that went while it was held is
 * dropped. Panics when the caller does not hold it. */
void bcache_release(struct bbuf *b);

/**
 * Share `dev`'s cached block `blk` with other readers, to read its bytes in
 * place: the buffer, which `bcache_unshare` gives back, or NULL for a block
 * that is absent, discarded, held by a caller that may change it or waited
 * for by one, which `bcache_get` then serves. The bytes stay as they are
 * until then: a get of the block waits for its readers, as Linux's writer of
 * an rw_semaphore does, and the buffer is not reused. A write-out goes on
 * beside them, since it stores nothing in it, and does not keep them out: it
 * holds a block that waits for others until all of them are written and the
 * disk is flushed (`write_follower`), seconds for the block of a directory
 * that names a new large file, and a reader has no part in that order, as
 * Linux's `sb_bread` returns a buffer under write-back at once when it is up
 * to date. A share counts as a use for the
 * release order. Never sleeps. Until the caller gives it back it must not
 * sleep, take a buffer or wait for a lock whose holder may, since that holder
 * may be waiting for the readers.
 */
struct bbuf *bcache_share(block_device_t *dev, uint64_t blk);

/** Give back a share of `b`, which the caller must not touch again. The last
 * reader wakes whoever waits for the buffer. */
void bcache_unshare(struct bbuf *b);

/** Mark a held buffer for writeback. A place it already has stays. Panics
 * when the caller does not hold it. */
void bcache_dirty(struct bbuf *b);

/**
 * Mark a held buffer for writeback with a place in its device's order.
 *
 * A `BCACHE_ORDER_FIRST` buffer reaches the device before a
 * `BCACHE_ORDER_AFTER` buffer of the same device whose last mark came after
 * the first went dirty, whichever path writes: a sync writes the firsts
 * before the rest, in separate requests, and writes those an `after` waits
 * for before it; an eviction or the memory reclaim that chose an `after`
 * buffer writes every first of its device before it, or passes it over
 * while one of them is held, failed its write or waits itself
 * (`bcache_sync_last`). On a write-through disk a flush comes between, but
 * before an `after` that names no blocks only while a first of the device
 * was answered without the disk's flush since the last flush the cache
 * asked for began: a first written with the flush is on the medium when
 * answered. An `after` that `bcache_sync_last` names keeps its flush. The marks
 * clear with the write. When ext2 frees a file's blocks its pointer
 * blocks and inode are first and its bitmaps and descriptors after, so no
 * pointer on the disk names a block whose bit is clear, however the cache is
 * pressed while the free runs.
 */
void bcache_dirty_ordered(struct bbuf *b, int order);

/**
 * Mark a held buffer for writeback as a block of `owner` alone, chosen by
 * the file system, such as a file's inode: its data and pointer blocks. An
 * owner of 0 makes the block shared again. Either way it is no pointer
 * block (`bcache_dirty_pointer`) after the mark.
 *
 * The tag lasts until the buffer is written, and the last one given stands;
 * a later `bcache_dirty` or `bcache_dirty_ordered` leaves it and its place
 * stays. A tag gone stale, as on a block freed and used again, costs one
 * needless write by `bcache_sync_owned`, and a block a device writes last
 * (`bcache_sync_last`) may then be kept waiting for it, or not wait for it,
 * so a file system that uses the block again for something shared marks it
 * with 0. Panics when the caller does not hold the buffer.
 */
void bcache_dirty_owned(struct bbuf *b, uint64_t owner);

/**
 * `bcache_dirty_owned` for the volume's blocks in the bytes [`at`, `at` +
 * `len`) of the held buffer `b`, whole sectors, which are data of the file
 * `owner`: what a file system whose blocks are smaller than a buffer calls for
 * them. A part marked while another part of the buffer is dirty for another
 * owner makes the buffer one of several files' (`mixed`), shared to the order
 * of the writes and written by a sync of any owner. On a device with a journal,
 * and in a buffer that was clean, only these sectors are to be written, so that
 * a neighbour which a transaction changed and then freed, or which the journal
 * wrote past the cache, does not go with them. The range is no longer
 * `checked`, since a file may put any bytes there. For the whole of the buffer
 * it is `bcache_dirty_owned`.
 */
void bcache_dirty_part(struct bbuf *b, uint32_t at, uint32_t len, uint64_t owner);

/**
 * Mark a held buffer for writeback as a pointer block of `owner`, as
 * `bcache_dirty_owned` does, at `level` in its tree: 1 for a block that
 * names data, 2 for one that names such blocks, and so on. An `owner` of 0
 * is the tree of the shared blocks, such as a directory's.
 *
 * Such a block reaches the device, by any path, only after every dirty
 * block of the same owner below its level that went dirty before its last
 * mark, unless that one is an `after` or of the class `bcache_sync_last`
 * names: a block's data before the pointer to it, and a pointer block
 * before the one above it. A pointer block of an owner other than 0 waits
 * in the same way for the shared blocks that are no pointer blocks, such as
 * the bitmap that took a block it names. The file system marks the children
 * and sets the bits first.
 * Eviction, the shrink, the reserve and a write after a failure treat it
 * as they treat a block written last. The level lasts until the write or a
 * later `bcache_dirty_owned`, which makes the block a leaf again. Panics
 * when the caller does not hold the buffer.
 */
void bcache_dirty_pointer(struct bbuf *b, uint64_t owner, int level);

/**
 * Mark a held buffer for writeback as a block of a directory's entries,
 * shared, as `bcache_dirty` does. No rule of the classes waits for such a
 * block (`bcache_dirty_ordered`, `bcache_dirty_pointer`,
 * `bcache_sync_last`): a block that must follow it says so with an order
 * (`bcache_order_after`). The mark lasts until the write, or until a
 * `bcache_dirty_owned` or `bcache_dirty_pointer` makes it a file's block.
 * Panics when the caller does not hold the buffer.
 */
void bcache_dirty_entry(struct bbuf *b);

/**
 * Note that `dev`'s block `blk`, which a directory has just taken, holds no
 * name in the cache or on the device, so that a name put in from now on is one
 * the device has never had, until the block is written. The note ends with
 * the first write of the block and with an image of it that holds a name
 * (`bcache_order_after`). A block the cache lacks gets none.
 */
void bcache_entry_new(block_device_t *dev, uint64_t blk);

/** End the note of `bcache_entry_new`: a change of another block is to wait
 * for a name just put in `blk`, which must reach the device for it. */
void bcache_entry_waited(block_device_t *dev, uint64_t blk);

/** Whether `blk` has the note of `bcache_entry_new`, a look without a hold,
 * so that a write may end it at any time after. */
int bcache_entry_noted(block_device_t *dev, uint64_t blk);

/**
 * Whether the device has had none of the names in the held buffer `b`
 * (`bcache_entry_new`), and no change waits for one: a removal of one then
 * takes nothing from the device. True until the caller releases `b`, since
 * no write of a held buffer starts. Panics when the caller does not hold `b`.
 */
int bcache_entry_unwritten(const struct bbuf *b);

/**
 * Note that `dev`'s directory block `blk` holds a name just put in that the
 * medium may not lack once another file's last name has gone from it
 * (`bcache_sync_only`): the only name of a file, or a directory's on the path
 * of one. The note ends with the write of the block. Returns whether the block
 * had the note already; a clean block and one the cache lacks get none.
 */
int bcache_entry_only(block_device_t *dev, uint64_t blk);

/**
 * Whether the medium of `dev` lacks a block with the note of
 * `bcache_entry_only` as it stood at the mark `upto` (`bcache_marks`), but for
 * the dirty block `but`, which the caller is about to write, or ~0 for none.
 * A directory's block the disk answered and has not flushed counts as one.
 */
int bcache_only_pending(block_device_t *dev, uint64_t upto, uint64_t but);

/**
 * Put on the medium the blocks `bcache_only_pending` asks for, each after what
 * it waits for, the inode of each name and the bytes that inode names: in one
 * pass of a sync, which flushes the disk once for each level of their order
 * and not once for each block, and with a flush at the end. No other dirty
 * block is written but as a neighbour in a run. 0, or -errno.
 */
int bcache_sync_only(block_device_t *dev, uint64_t upto, uint64_t but);

/**
 * Mark the held buffer `b` clean without a write: its block went dirty at
 * the count of marks `dirtied` (`bcache_dirtied`) as an `after`
 * (`bcache_dirty_ordered`), and every change made to it since has been
 * undone, so that it holds again what the device holds, as ext2's inode
 * bitmap does once each bit a free cleared there is set again by an
 * allocation that took the inode back. An `after` is a block nothing waits
 * for. A buffer that went dirty at another count, whose last write failed,
 * that is no `after`, or that carries or keeps orders, an image among them
 * (`bcache_order_after`), is left as it is.
 *
 * @return 1 when `b` is clean and in no place of the order, 0 when it was
 *         left. Panics when the caller does not hold `b`.
 */
int bcache_settle(struct bbuf *b, uint64_t dirtied);

/**
 * Orders: the writes of an operation that must reach the device one after
 * another, kept without a wait.
 *
 * An operation of a file system that would write block `blk` of `dev` to
 * the device before its next step, as ext2 writes a new inode before the
 * entry that names it, asks instead for an order: every change it makes
 * after this call to a buffer through `bcache_change`, until
 * `bcache_order_end`, reaches the device only after `blk` as it stands now,
 * by any path, a sync, an `fsync`, the flusher, an eviction or a shrink.
 * The buffer that changes keeps the order as a wait (`waits`), and the
 * buffer it waits for keeps the mark it needs (`need`). Should a change
 * that carries orders come to a buffer whose bytes another order waits
 * for, the cache keeps those bytes first in an image of the block
 * (`version`), which is written before the buffer and stands for it in the
 * waits, as soft updates roll a block back to what may reach the disk. A
 * later state of the block that waits for nothing more is written in the
 * place of those before it, since it holds what they hold. So no change
 * waits for what it is ordered after, and no two blocks wait for each other:
 * each wait points at bytes that were there before the change that made it,
 * and a buffer that carries a wait takes no new one in the same bytes.
 *
 * Only the blocks of the two kinds no rule of the classes waits for may
 * carry orders: a directory's entries (`bcache_dirty_entry`) and the blocks
 * the device writes last (`bcache_sync_last`), such as inode tables. The
 * caller holds no buffer, as for `bcache_sync`.
 *
 * An order on a block clean or gone from the cache, on the device already,
 * is kept as well, met: the changes after it wait for nothing, but keep a
 * wait on the block that `bcache_sync_waiting` finds.
 *
 * On a disk that keeps a cache, write-through (`BLOCK_WRITE_THROUGH`) or
 * with a flush, as a USB stick, a block that waits by orders, met or not,
 * or has an image not yet written, is written only after a flush of the
 * disk's cache, by any path; a write-through disk takes it only while it
 * answered a write without the flush since its last. What the block is
 * ordered after was perhaps written so, and only the flush puts it on the
 * medium first. A write of the block an order names that went dirty after
 * the order's count asks for no flush: the block as it stood then went to
 * the device in an earlier write. A later order on the same block, met or
 * not, takes the later count, in the caller's orders and in the waits of
 * the blocks it changes.
 *
 * @return 0 with the order kept; -ENOSPC when the caller
 *         keeps BCACHE_TOKENS orders already, and -ENOMEM, for a caller
 *         that then writes the block with `bcache_sync_block_ordered`.
 */
int bcache_order_after(block_device_t *dev, uint64_t blk);
/**
 * `bcache_order_after` for the part of block `blk` that belongs to `owner`
 * alone, a block of the class `bcache_sync_last` names with a part for each
 * of its owners (`bcache_sync_slots`), such as an inode's slot in ext2's
 * inode table: the changes after it wait for `owner`'s part as it stands
 * now. A write of the whole block after now meets the order, and so does a
 * write of the block that carries that part as the cache holds it while
 * other parts go as the device holds them (`bcache_sync_slot`). An `owner`
 * of 0, a block with no parts, and a second order of the operation on the
 * same block for another owner order the whole block.
 *
 * A write of a block that keeps such a wait not met (`bcache_sync_block`,
 * `bcache_sync_block_ordered`) first writes the block it waits for so, for
 * that owner, and then writes the whole of it only when that cannot be done.
 *
 * @return as `bcache_order_after`.
 */
int bcache_order_slot(block_device_t *dev, uint64_t blk, uint64_t owner);

/** End the orders the caller's operation asked for (`bcache_order_after`):
 * its later changes wait for none of them. The waits already made stay. */
void bcache_order_end(void);

/**
 * Put on the medium each block of `dev` that the caller's operation keeps an
 * order on, with what it waits for before it, and end those orders: the later
 * changes of the operation then need none. For a caller that has no memory for
 * the waits of a change (`bcache_change`). It takes none from the heap. The
 * caller holds no buffer, as for `bcache_sync`.
 *
 * @return 0; or the -errno of a failed write or flush, with the orders kept.
 */
int bcache_order_meet(block_device_t *dev);

/**
 * Have the held, dirty `b` reach the medium after every change of a directory
 * that the device has: before a write of `b`, by any path, a disk that keeps a
 * cache is flushed while it has there a directory's block
 * (`bcache_dirty_entry`) that went dirty before `b`'s last mark. For a pointer
 * block that a file system clears once `bcache_sync_block_ordered` has put the
 * removal of the file's name on the device: such a block takes no order, since
 * the blocks that name it wait for it. This asks for no write of another block,
 * so no two blocks can wait for each other by it. It ends with the write of
 * `b`. Nothing for a clean buffer. Panics when the caller does not hold `b`.
 */
void bcache_after_names(struct bbuf *b);

/**
 * Make ready the held buffer `b`, of a block that carries orders, for a
 * change of its bytes by the caller, before the change: it waits from now
 * on for each order the caller's operation keeps on another block not yet
 * on the device, and its bytes as they stand go first into an image of the
 * block when an order waits for them and the change carries an order of
 * its own (`bcache_order_after`). A change with no order is not asked.
 *
 * @return 0, or -ENOMEM with nothing changed, for a caller that changes no
 *         byte then, lets `b` go, has its orders met (`bcache_order_meet`) and
 *         begins again.
 */
int bcache_change(struct bbuf *b);

/**
 * Write a held buffer through to the device now, in the caller's order: no
 * block it would wait for in a sync is written first. The whole buffer goes,
 * marked or not, but for a device with a journal, where the marked sectors do.
 *
 * @return 0 with the buffer clean; the write's -errno with it dirty and the
 *         failure recorded; or -EROFS without a write once a write on the
 *         device has failed, so that an operation in progress when the
 *         device failed stops at its next metadata write.
 */
int bcache_write(struct bbuf *b);

/** `bcache_write` for a caller whose own change is no file's data: data of
 * files beside it in the block that the disk refuses (`bcache_refusals`) is
 * those files' loss and not this write's failure. */
int bcache_write_beside(struct bbuf *b);

/**
 * `bcache_write` without the disk's flush: the buffer is clean when the
 * write is answered, but on a write-through disk it may still be in the
 * disk's own cache, and it is on the medium once the next `bcache_write`
 * or `block_flush` of the device has been answered. For writes with no
 * order among themselves that one later write must follow: a caller writes
 * all but the last this way.
 */
int bcache_write_unflushed(struct bbuf *b);

/**
 * Write the buffers of `dev` that were dirty when the call began, the
 * `first` ones in a pass of their own and then the rest, each pass in
 * ascending block order and in runs, and on a write-through disk end with a
 * flush. A block that must wait for others goes after them: an `after` after
 * the firsts it follows, and a block the device writes last
 * (`bcache_sync_last`) after the blocks it may name, whenever they were
 * dirtied. A buffer dirtied first after the call began is the next call's,
 * so that a steady writer does not keep the sync.
 *
 * A dirty buffer another process holds is waited for. The caller holds no
 * buffer of the device, and none that would forbid writing it; a caller
 * that does panics. A failed flush is recorded against the device as a
 * failed write is.
 *
 * @return 0, or the first failure's -errno with that buffer and the rest
 *         still dirty for the next call.
 */
int bcache_sync(block_device_t *dev);

/**
 * `bcache_sync` for the end of a volume's sync, after its file system's own,
 * which began at the mark `upto` (`bcache_marks`): on a device with a journal
 * (`bcache_journal`) the files' data that went dirty since is left to the
 * next, as Linux's `sync_filesystem` ends with the volume's own blocks
 * (`sync_blockdev`). A sync beside a program that makes files would write them
 * twice over. What the journal has in its care goes whenever it was dirtied.
 */
int bcache_sync_volume(block_device_t *dev, uint64_t upto);

/**
 * Flush `dev`'s own cache to the medium (`block_flush`), and record a
 * failure as a failed write is: the device marked failed, and its mounts made
 * read-only with the error recorded once for each file system's syncs to
 * report (`vfs_device_failed`), as Linux's `mapping_set_error` records a
 * failed write-back. Every flush a file system makes goes through it, so
 * that a failure its own operation meets reaches the descriptions that did
 * not make it. The caller holds no buffer of the device. 0 or -errno.
 */
int bcache_flush(block_device_t *dev);

/**
 * Name the blocks of `dev` that point at others, such as ext2's inode
 * tables, which a sync writes after every other: `last(arg, blk)` is 1 for
 * such a block, and NULL names none. `names(arg, blk, owner)` says whether
 * that block may point at the blocks tagged `owner` (`bcache_dirty_owned`):
 * 0 when it points at none; BCACHE_NAMES_NEW when it may point at one the
 * device has not been given; and BCACHE_NAMES_OLD when every one it points at
 * was written, so that the owner's dirty blocks, overwritten in place, need
 * not go first, but those written since the last flush still need one before
 * the block. NULL says BCACHE_NAMES_NEW to every owner.
 *
 * Such a block reaches the device, by any path, only after every dirty
 * block it may name as new: one of the device that is not of the class, not an
 * `after`, shared or of an owner it names, and dirty since before the
 * block's last mark. A write of the device that fails so keeps every such
 * block marked since off the device, and the `after` blocks that wait for
 * it. A sync writes what one waits for first, holding it so that nothing is
 * stored in it meanwhile; an eviction, shrink or reserve passes it over
 * until nothing is left to wait for, and once a write of the device has
 * failed writes none of them: not alone, not in a run, and not ahead of an
 * `after`, which stays dirty with it. On a write-through disk the flush
 * comes between, whichever call writes the block, and before an `after`
 * that names no blocks only while a first was answered without the flush
 * (`bcache_dirty_ordered`). A sync still retries them.
 * The callbacks run under the walks of the dirty buffers, under the cache's
 * write lock, and at a release under its spinlock, and must not sleep; the
 * caller clears them before `arg` goes, which waits for a walk that runs
 * them.
 */
#define BCACHE_NAMES_NEW 1
#define BCACHE_NAMES_OLD 2
void bcache_sync_last(block_device_t *dev, int (*last)(void *arg, uint64_t blk),
                      int (*names)(void *arg, uint64_t blk, uint64_t owner), void *arg);

/**
 * Bound the owners each block `bcache_sync_last` names for `dev` may name:
 * `owners(arg, blk, &first, &count)`, with that call's `arg`, sets the
 * owners from `first` on, `count` of them, among which lies every owner but
 * 0 that `names` may answer 1 for with `blk`, and returns 1, or returns 0
 * when it cannot say. A look for what such a block waits for then reads the
 * dirty blocks of those owners alone, and of no other, where without the
 * bound it reads every owner's: a sync of a tree of thousands of files so
 * reads each dirty block a few times and not once for every table block.
 * It runs where `names` runs and must not sleep. `bcache_sync_last` clears
 * it, so a caller sets it after that call.
 */
void bcache_sync_owners(block_device_t *dev,
                        int (*owners)(void *arg, uint64_t blk, uint64_t *first, uint64_t *count));
/**
 * Give each owner of a block `bcache_sync_last` names for `dev` a part of
 * its own, `bytes` long, the owners `bcache_sync_owners` gives one after
 * another from the block's first byte, as the inodes of a table block are:
 * what `bcache_order_slot` and `bcache_sync_slot` need. 0, as
 * `bcache_sync_last` leaves it, gives none. `bytes` divides the device's
 * block in the cache and is at least BCACHE_SLOT_LEAST.
 */
#define BCACHE_SLOT_LEAST 128
void bcache_sync_slots(block_device_t *dev, uint32_t bytes);
/**
 * Put on the device `owner`'s part of block `blk` of `dev` as the cache
 * holds it, a block `bcache_sync_last` names whose owners have parts
 * (`bcache_sync_slots`), without the blocks the other owners of `blk` may
 * name that the device lacks: the block is written with each part of an
 * owner but `owner` that `names` says may name a block the device has not
 * been given (BCACHE_NAMES_NEW) as the device holds it, read back for the
 * purpose, and every other part as the cache holds it. Before that the
 * call writes, each after what it waits for, the orders the block keeps,
 * the shared blocks dirty since before its last mark, and `owner`'s and the
 * other owners' blocks that the parts written as the cache holds them may
 * name (`bcache_sync_last`), and on a disk that keeps a cache flushes it
 * when one of them was answered without the flush. The block stays dirty
 * and keeps its place and orders: what waits for it still waits for its
 * whole write, but for an order on a part written so (`bcache_order_slot`).
 * A block with no part left as the device holds it and nothing more to
 * wait for is written whole, as `bcache_sync_block` writes it. The write
 * goes without the flush; the caller flushes.
 *
 * So an `fsync` of a small file whose inode shares its table block with
 * that of a file being copied puts its inode on the device without the
 * copy's data, which the copy's inode as the cache holds it names.
 *
 * @return 0, also for a block that is clean or gone from the cache; 1 when
 *         the block cannot be written so, for a block with an older image
 *         not yet written, no parts, or a failed read, and the caller writes
 *         it whole; or the first failure's -errno with its buffer still dirty.
 */
int bcache_sync_slot(block_device_t *dev, uint64_t blk, uint64_t owner);

/**
 * Write `owner`'s dirty buffers on `dev` and no others, as `bcache_sync` does
 * in its passes and rules, in runs that hold only that owner's blocks, and
 * without the flush that ends a sync: dirty neighbours stay dirty and the
 * caller flushes. A run of `first` buffers keeps its flush, and a block of
 * the `after` class goes after the device's firsts it follows, whoever
 * owns them. An `owner` of 0 writes every dirty buffer of the device.
 *
 * @return 0, or the first failure's -errno with that buffer and the rest
 *         still dirty for the next call.
 */
int bcache_sync_owned(block_device_t *dev, uint64_t owner);

/** `bcache_sync_owned` without the buffers that went dirty after the mark
 * `upto` (`bcache_marks`). */
int bcache_sync_owned_upto(block_device_t *dev, uint64_t owner, uint64_t upto);

/**
 * File `owner` of `dev`, a device with a journal, is removed, and no commit
 * waits for its data: write none of what went dirty of it (`bcache_data`) after
 * the mark `since` (`bcache_marks`), 0 for all, as Linux drops the pages of an
 * inode it evicts (`truncate_inode_pages_final`). A buffer with nothing else to
 * write is
 * emptied, so that a later reader of the block gets the disk's bytes. One that
 * is held stays as it is, since its write is under way, and so does one whose
 * dirty parts are several files' (`mixed`), which a write of the others takes
 * along. Nobody reads or writes the file any more, and its blocks go to no
 * other before this returns. The caller holds no buffer.
 */
void bcache_drop_owned(block_device_t *dev, uint64_t owner, uint64_t since);

/**
 * File `owner` of `dev`, a device with a journal, gives up the `count` sectors
 * from `sector` on, which were blocks of its data, and no commit waits for
 * them: `bcache_drop_owned` for what the cache has dirty of that data there, as
 * Linux drops the pages behind a new end (`truncate_pagecache`). What other
 * sectors of a buffer have dirty goes to the disk as before, and the buffer of
 * several files' dirty data stays whole. The file's map names the sectors no
 * more, so nobody reads them through it, and a sector that another file has
 * got since is that file's and stays. The caller holds no buffer.
 */
void bcache_drop_range(block_device_t *dev, uint64_t owner, uint64_t sector, uint64_t count,
                       uint64_t since);

/**
 * Write one shared block of `dev` if it is in the cache and dirty, alone and
 * without the flush that ends a sync, and with the flush for a `first`. A
 * block of the `after` class goes after the device's firsts it follows,
 * whoever dirtied them, which a file's sync needs before a shared bitmap or
 * descriptor, and a block the device writes last after the blocks it may
 * name (`bcache_sync_last`), with the flush between on a write-through
 * disk, which an `after` needs only as `bcache_dirty_ordered` says. What
 * the block waits for goes without the flush, a `first` too, and one flush
 * serves each level of it: before a flush, every block on the way that
 * needs none is written. A holder of the block is waited for, and the
 * caller's holds are bound as for `bcache_sync`.
 *
 * @return 0, also for a block that is clean or gone from the cache, or the
 *         first failure's -errno with its buffer still dirty.
 */
int bcache_sync_block(block_device_t *dev, uint64_t blk);

/**
 * `bcache_sync_block` that leaves `blk` itself in the disk's own cache,
 * a `first` too, for a caller that needs the block on the device and not
 * yet on the medium. What `blk` waits for is on the medium before it, as in
 * any write, by a flush for each level of its way that needs one. What the
 * caller writes next may reach the medium before `blk` through a loss of
 * power unless it waits for it, by `bcache_order_after` after this call or
 * by a flush. `fsync`, `sync` and an unmount flush what this left in the
 * cache.
 *
 * @return as `bcache_sync_block`.
 */
int bcache_sync_block_ordered(block_device_t *dev, uint64_t blk);

/**
 * Write, as `bcache_sync_block` writes each, the dirty blocks of `dev` that
 * wait by an order for block `blk` (`bcache_order_after`), so that a block
 * just written takes with it to the device what was ordered after it: an
 * inode table's block the entries that name its new inodes, including
 * entries whose order was met before they changed. The blocks are gathered
 * and written in rounds of at most BCACHE_WAITING, until a round finds
 * fewer. Blocks that went dirty after the call began are left for later.
 *
 * @return 0, or the first failure's -errno with its buffer still dirty.
 */
#define BCACHE_WAITING 64
int bcache_sync_waiting(block_device_t *dev, uint64_t blk);

/**
 * Clear the way for `bcache_sync_block` of the same block, for a caller that
 * must check something in the same step as that call takes the block: it
 * writes what the block waits for, one write a call.
 *
 * @return 0 when the block is clean or waits for nothing, which the call may
 *         have found after a wait for a holder of the block or of one it
 *         waited for: what the caller checked before may have changed, and
 *         `bcache_sync_block` looks again for what the block waits for, with
 *         the block held until its write ends; 1 after a write, so that the
 *         caller checks again and calls this again; or the -errno of a failed
 *         write.
 */
int bcache_sync_block_ready(block_device_t *dev, uint64_t blk);

/**
 * Write dirty victims until the next `n` misses for blocks of `dev` can have
 * a buffer without a write, so that a caller about to take `n` buffers under
 * a short lock does not wait on the disk there. Call it with no file lock
 * held; it sleeps.
 *
 * Best effort: nothing is pinned, another process may take or dirty the
 * buffers afterwards, and a failed write, a buffer that may not be written
 * now, or a request above the cache's limit ends it early.
 *
 * @return how many buffers were ready at the last look, at most `n`.
 */
uint32_t bcache_reserve(block_device_t *dev, uint32_t n);

/** Whether `dev`'s block `blk` is in the cache, so that a `bcache_get` of it
 * reads nothing unless it is taken for another block first. */
int bcache_cached(block_device_t *dev, uint64_t blk);
/** Drop `dev`'s buffer of block `blk` when it is clean and nobody holds
 * it, as an O_DIRECT read or write leaves no copy of a file's data in
 * memory (`vfs_ops.uncache`); a dirty or held one stays, and one a journal has
 * a part of. */
void bcache_forget(block_device_t *dev, uint64_t blk);

/** Whether `dev`'s block `blk` is in the cache: 0 when it is not, 1 when it
 * is, and 2 when it is and the device lacks bytes of it, dirty or kept by a
 * journal, for cachestat(2). */
int bcache_state(block_device_t *dev, uint64_t blk);

/**
 * The place in its device's writeback of `dev`'s block `blk`
 * (`bcache_dirty_ordered`): BCACHE_ORDER_FIRST, BCACHE_ORDER_AFTER or 0 for a
 * dirty block, and -1 for a clean one or one the cache lacks. A write may
 * clean the block at any time, so the answer is exact only for a caller that
 * alone dirties the block, under a lock of its own, and then only for a
 * dirty block it read as clean or a place it set.
 */
int bcache_order(block_device_t *dev, uint64_t blk);

/**
 * The count of marks at which `dev`'s block `blk` last went dirty, or 0 when
 * it is clean, absent or its last write failed. A write cleans the block,
 * and its next mark gives a greater count, so a caller that alone dirties
 * the block, under a lock of its own, learns from a count that has not
 * changed that the block was not written between its two looks.
 */
uint64_t bcache_dirtied(block_device_t *dev, uint64_t blk);

/**
 * Whether the medium of `dev` lacks a directory's block (`bcache_dirty_entry`)
 * as it stood at the mark `upto` (`bcache_marks`): the mark at which the one
 * dirty longest went dirty, or 0 when the medium has them all. A name in
 * place at a mark below the answer, or at `upto` or before for an answer of
 * 0, is so on the medium. `*blk` is that block, for `bcache_sync_block`, or
 * ~0 when every one is written and the disk's cache may hold it still, for
 * `bcache_flush`; a disk with more unflushed writes than the cache lists
 * answers the mark 1.
 */
uint64_t bcache_entry_pending(block_device_t *dev, uint64_t upto, uint64_t *blk);

/** Copy a resident buffer's bytes [offset, offset + count) into `out`
 * without a disk read, a wait or a hold. Return 1, or 0 for an absent,
 * discarded or busy buffer or a range outside its valid bytes. The state check
 * and the copy are one step under the cache's spinlock. */
int bcache_copy_cached(block_device_t *dev, uint64_t blk, uint32_t offset, void *out,
                       uint32_t count);

/** Whether `dev`'s block `blk` is in the cache and held, by a write, a fill
 * or a caller, or another's turn has come to it, so that a `bcache_get` of it
 * would sleep until that ends, the length of a disk request when that is a
 * write or a fill. */
int bcache_busy(block_device_t *dev, uint64_t blk);

/** Whether a get of `dev`'s block `blk` would find it in the cache and wait
 * for nobody, `bcache_cached` and not `bcache_busy` in one look. */
int bcache_ready(block_device_t *dev, uint64_t blk);

/**
 * Sleep until the hold another process has on `dev`'s block `blk`, or its turn
 * there, ends; not at all when nobody has the block or the cache lacks it.
 * Nothing is read. For a caller about to take a lock under which it would
 * otherwise wait on the holder's disk request. The caller holds no buffer, and
 * may find the block held again by the time it looks: one that tries again
 * bounds its tries, and then waits in a get, which has its turn.
 */
void bcache_wait_unheld(block_device_t *dev, uint64_t blk);

/** `bcache_wait_unheld` whose wait SIGKILL ends, pending for the calling
 * thread or its process, as Linux's killable waits end: 0 once the hold has
 * ended, or -EINTR with SIGKILL pending after the wait, or before it while
 * another has the block. */
int bcache_wait_unheld_killable(block_device_t *dev, uint64_t blk);

/** `bcache_sync` without the disk's flush: every write is answered and has
 * reached the device, in the same order, and on a write-through disk the
 * writes may still be in its own cache until the caller's next
 * `block_flush`, a `bcache_sync` or a `bcache_write`. */
int bcache_sync_unflushed(block_device_t *dev);

/**
 * Write the dirty blocks of `dev`, a device with a journal, among the `n`
 * numbers at `blk`, which rise, each once: what each has to go to its place,
 * without the disk's flush, several writes at once and neighbours in one. A
 * block that another process holds is waited for; a clean one, or one the cache
 * lacks, is passed over. The caller holds no buffer of the device.
 *
 * @return 0 with every write answered; -EROFS, with nothing written, on a
 *         device a write of which has failed; or the first failure's -errno.
 */
int bcache_write_blocks(block_device_t *dev, const uint64_t *blk, uint32_t n);

/*
 * A file's data that the disk refuses. A disk that is well may fail a request:
 * a transfer to a stick goes wrong once, or a loop device's file finds no room.
 * A file system that names whose data it marks (`bcache_data`) and asks for it
 * (`bcache_refusals`) then loses that data and no more. The buffers of a
 * request that failed go again, each alone, and what fails there too is
 * refused: no write takes it any more, and its buffer keeps its block, so that
 * a reader finds the bytes. The writer or the sync that met it goes on.
 *
 * The file system then tells each file its error (`bcache_refused_untold`), has
 * the volume name no new block of a file without its data (`bcache_missing`),
 * since the disk has another file's old bytes there, and gives the data up
 * (`bcache_refused_end`). A write of the same bytes before that clears them of
 * the refusal and is tried like any other.
 *
 * On a device without a journal nothing waits for refused data. A block that
 * names some goes to the disk as a copy without those names and stays dirty, so
 * that it goes again, whole once the data has been written or as the file
 * system leaves it.
 *
 * A failed write of anything else, a failed flush, and any failure on a device
 * that is gone, halted, under repair or marked failed are the volume's as
 * before (`vfs_device_failed`). So is a refusal once a quarter of the cache
 * holds such data.
 */

/** Say whose data the bytes [`at`, `at` + `len`) of the held buffer `b` are,
 * whole sectors of blocks marked or about to be written through: the file
 * `file`, the same number for all its data on the device, or 0 for none.
 * `fresh` says that the blocks are new to the file or read as zeros so far, so
 * that the disk has other bytes there. A later mark by `bcache_dirty_owned` or
 * `bcache_dirty_part` for an owner keeps what was said, and any other ends
 * it. */
void bcache_data(struct bbuf *b, uint32_t at, uint32_t len, uint32_t file, int fresh);

/**
 * Have a request of `dev` that fails with files' data be that data's loss
 * alone. `refusal` is called with `arg` at each such failure and answers
 * whether to go on so, or 0 to have it be the volume's failure; it is called
 * once more when the data of a buffer is refused for good, so that what it
 * starts finds that data, and on a device without a journal 0 has it go again
 * (`bcache_refused_again`). `names`, for a device without a
 * journal, takes out of `data`, the bytes of block `blk` of the cache and of
 * pointer level `level`, 0 for a block written last, the names of blocks whose
 * data is missing (`bcache_missing`, for 64 blocks at most): 1 when that
 * changed them, or 0. Both run under the cache's write lock with buffers held,
 * and must not sleep. A NULL `refusal` ends it and forgets what was refused. 0,
 * or -ENOMEM with nothing changed.
 */
int bcache_refusals(block_device_t *dev, int (*refusal)(void *arg),
                    int (*names)(void *arg, uint64_t blk, int level, uint8_t *data), void *arg);

/** How many buffers of `dev` have data refused, or missing since a refusal
 * (`bcache_missing`), with the count of refusals so far in `*upto` unless
 * NULL. */
uint32_t bcache_refused(const block_device_t *dev, uint64_t *upto);

/** A file of `dev` with data refused since it was last given here, or 0: each
 * refusal is given once, for the file's next `fsync` to report. */
uint32_t bcache_refused_untold(block_device_t *dev);

/** The file of `dev` with the lowest number above `after` that has refused
 * data, or 0. */
uint32_t bcache_refused_file(block_device_t *dev, uint32_t after);

/**
 * The first stretch, among the `*count` sectors of `dev` from `*lba` on, of
 * data of `file`, or of any file for 0, that the disk refused and has had
 * neither before nor since, in blocks new to the file. With `refused` set only
 * what no write is to try again. 1 with the stretch in `*lba` and `*count`, or
 * 0 with none.
 */
int bcache_missing(block_device_t *dev, uint32_t file, int refused, uint64_t *lba, uint64_t *count);

/** Give up the data of `file` on `dev` that was refused up to the count of
 * refusals `upto` (`bcache_refused`) and is refused still: the disk keeps what
 * it has there. The caller has seen to it that the volume names none of it that
 * is missing. */
void bcache_refused_end(block_device_t *dev, uint32_t file, uint64_t upto);

/** The volume on `dev` has failed otherwise than by a write of the cache, which
 * sees to this itself. Without a journal the data the disk refused is dirty
 * again, for the next sync to try with the rest, since the disk may have
 * refused everything for a while. With one nothing changes: no write
 * follows. */
void bcache_refused_again(block_device_t *dev);

/*
 * A device with a journal (jbd2.h). A block that a transaction has changed goes
 * to its place only after that transaction's commit, by whichever path the
 * cache writes: a sync, a run of neighbours, an eviction, a shrink, reclaim.
 * The unit is the sector, since a buffer may hold blocks of 1 KiB of which some
 * may go and some may not. A buffer has two sets of sectors: those in `kept`
 * are left out of every write, and those in `owed` are to be written. It is
 * dirty while it has any of the second, so that one whose changes are all kept
 * is not counted, looked at or waited for by the flusher or a sync, which could
 * do nothing for it; the journal's commit is what they wait for. It keeps its
 * block in the cache meanwhile, and so does one with a record in `journal`.
 *
 * What the journal hands over it asks back by the version of the bytes, the
 * count of marks at their last change (`bcache_marks`): a write that ends late
 * names an older version, and says nothing of the bytes there now.
 *
 * The orders of the cache (`bcache_dirty_ordered`, `bcache_order_after`) are
 * not kept on such a device: they ask for nothing there, since a commit is
 * whole or absent. A write through the cache (`bcache_write`) writes what is in
 * `owed`, and answers -EBUSY when all that has changed is kept. No write takes
 * a sector that is in neither set: the buffer may have old bytes there, since
 * the journal writes the blocks of its log past the cache.
 *
 * Every call but `bcache_journal` names a range [`at`, `at` + `len`) of whole
 * sectors.
 */

/**
 * Name the journal of `dev`: from now on `wrote` is called with `arg` after
 * each write of a buffer of the device to its place, with the buffer, which the
 * writer still holds, the sectors written, the version they had when the write
 * began and 0 or the write's -errno. It runs under the cache's write lock and
 * must not sleep. Buffers dirty already are written as before. NULL ends
 * it, once no sector of the device is kept and no buffer has a record: what is
 * kept still goes nowhere, and is logged. 0, or -EBUSY for a device that has a
 * journal, or an image of a block not yet written (`bcache_change`).
 */
int bcache_journal(block_device_t *dev,
                   void (*wrote)(void *arg, struct bbuf *b, uint32_t sectors, uint64_t version,
                                 int rc),
                   void *arg);

/** Keep a range of the held buffer `b`, just changed in a transaction, from its
 * place until `bcache_journal_let`. The buffer is neither evicted nor given
 * back meanwhile. The writes of older bytes there are over, since a write holds
 * the buffer. */
void bcache_journal_hold(struct bbuf *b, uint32_t at, uint32_t len);

/** The commit of a range of `b` is on the medium, and no younger transaction
 * has changed it: mark it dirty and let any path write it. The version it has
 * from now on, above 0, which a later `wrote` names. The caller has kept `b` by
 * its record in `journal`, and holds it. */
uint64_t bcache_journal_let(struct bbuf *b, uint32_t at, uint32_t len);

/** A range of the held buffer `b` belongs to a block that was freed: its bytes
 * go nowhere, not in place either, though the rest of the buffer may. It may be
 * kept, dirty, both in parts, or neither. Its content is no longer
 * `checked`. */
void bcache_journal_drop(struct bbuf *b, uint32_t at, uint32_t len);

/**
 * The buffers each journal may keep now, the frozen copies of its blocks
 * counted: half of the cache for all of them together, in equal parts, and a
 * quarter for one alone, so that a second takes nothing from it. It shrinks
 * when a third comes, so a journal reads it again for each transaction.
 */
uint32_t bcache_journal_share(void);

/**
 * Whether the cache has room for a journal on `dev` whose largest call changes
 * `largest` blocks, asked before `bcache_journal`: 0 with its share in
 * `*share`, or -ENOSPC when the share it or a journal there already would have
 * is under BCACHE_JOURNAL_CALLS times the largest call, for a mount that is
 * then read-only. Two transactions have the share, each room for two calls.
 */
#define BCACHE_JOURNAL_CALLS 4u
int bcache_journal_room(block_device_t *dev, uint32_t largest, uint32_t *share);

/** Panic when a sector of the `count` from `lba` on is one that the journal of
 * `dev` keeps from its place: asked by the block layer before each write and
 * discard in the kernels the tests boot, whoever sends it. */
void bcache_journal_check(block_device_t *dev, uint64_t lba, uint64_t count);

/**
 * Drop `dev`'s buffers at unmount and clear its failed-write mark. -EBUSY,
 * with nothing dropped, when a first walk of the buffers finds one of `dev`'s
 * held, dirty or in a journal's transaction, or while a write of an older image
 * of one is out; 0 otherwise. Both walks let the cache's lock go between
 * batches, so a buffer of `dev` taken behind the first walk may be held or
 * dirty when the second reaches it: a held one is dropped at its release, and a
 * dirty one is left for its write. With 0 the device's blocks in the cache are
 * BCACHE_BLOCK_BYTES long again. The caller has stopped every use of `dev`, so
 * that neither comes but by a race.
 */
int bcache_invalidate(block_device_t *dev);

/**
 * Drop every buffer of `dev` at the end of an unmount, whatever its state,
 * and clear the device's failed-write and halt marks: a write on its way is
 * waited for, since the device may be mounted again at once and the older
 * bytes would land on what that mount's replay wrote, a dirty buffer's write
 * is given up, a held one is dropped at its release, and the rest at once,
 * as Linux's `kill_block_super` goes on past a failed `sync_blockdev` and
 * `invalidate_bdev` passes over a busy page (fs/super.c:1722). The count of
 * dirty buffers given up. The device is not marked failed or gone, so it
 * can be mounted again, and its blocks in the cache are BCACHE_BLOCK_BYTES
 * long again. The caller has stopped every use of `dev` and
 * written what could be written; a buffer still dirty is one whose write
 * failed, or one held back behind it by the cache's order.
 */
int bcache_drop(block_device_t *dev);

/**
 * Have the cache keep `dev` in blocks of `bytes` bytes, 1024, 2048 or
 * BCACHE_BLOCK_BYTES, until its buffers are dropped (`bcache_drop`,
 * `bcache_invalidate`): every `blk` counts such blocks then, and a buffer has
 * as many bytes, though it takes a page of memory still. A file system without
 * a journal asks for its volume's own block at the mount, before it writes, as
 * Linux's `sb_set_blocksize` drops the device's buffers and sets their size
 * (block/bdev.c): the cache orders writes by the buffer, and of two blocks in
 * one buffer each may have to come before the other. 0; -EINVAL for another
 * size; or -EBUSY, as `bcache_invalidate` gives it. The caller has stopped
 * every use of `dev`.
 */
int bcache_set_block(block_device_t *dev, uint32_t bytes);

/**
 * A file system on `dev` halted after an error: choose none of the device's
 * blocks for a write from now on (BLOCK_WRITES_HALTED). A sync answers -EIO,
 * and an eviction, a shrink and the flusher pass the dirty blocks over, which
 * stay dirty until the unmount drops them (`bcache_drop`). A write chosen
 * before the halt may still reach the device, whether the disk has it or it
 * waits for a request: all that must come before it is there, so the medium is
 * as after a halt a moment later. Waits for nothing, and may be called under
 * the cache's write lock, as by a journal that a failed write aborts
 * (`bcache_journal`).
 */
void bcache_halt_writes(block_device_t *dev);

/** Enter or leave metadata recovery under the mount lock. A write error
 * during recovery, including reclaim in a cache miss, halts the device
 * before another buffer is chosen for a write. Leaving recovery keeps the
 * halt. */
void bcache_recovering(block_device_t *dev, int active);

/**
 * The device has gone: record it as failed, which takes its mounts
 * read-only, mark it gone, and deal with every buffer that names it.
 *
 * A buffer nobody holds is dropped at once, a dirty one too, since it has
 * nowhere left to be written and an unmount waits for the dirty ones to
 * go. One a process holds is marked to be dropped at its release, because
 * the holder is asleep in a request that is about to fail and its buffer
 * must not be handed to anyone else in the meantime. One with a journal's
 * record is dropped at the first release after the record has gone.
 */
void bcache_device_gone(block_device_t *dev);

/** How many of `dev`'s buffers are held, older images that a write has among
 * them, also once `dev` has gone: while it is not 0 the record of `dev` may
 * serve no other device. Each is counted as a walk of the buffers reaches it,
 * and those a write has at the walk's end: the walk lets the cache's lock go
 * between batches, so one taken behind it for anything but a write is not
 * counted, and one let go once counted is. */
int bcache_device_holds(block_device_t *dev);

/**
 * Give back up to `want` buffers, each a frame: empty ones, then clean
 * ones oldest first, then, with `can_write`, dirty ones written back where
 * the caller may write them, and the images a dirty one waits for, each
 * given back once written, which sleeps and takes the write lock. A
 * buffer a process holds or waits for is left alone. Returns how many
 * went; `*written` is increased by the writebacks.
 */
uint32_t bcache_shrink(uint32_t want, int can_write, uint32_t *written);

/**
 * `bcache_shrink` that looks at no more than about `scan` buffers, those it
 * leaves included, and writes no more than `want` back: reclaim's batch.
 * Each batch goes on in the release order from where the one before it stopped,
 * so that one behind a run of buffers that cannot go is reached; with
 * `can_write` it writes dirty ones back only once it, or the batches since the
 * last that freed a clean one, have looked at them all. Adds the buffers it
 * looked at to `*scanned`, and sets `*same` to whether it looked at every one,
 * so that a second batch at once would only look at the same. Once the batches
 * have met 32 dirty buffers one after another, the flusher is asked to write
 * every dirty one (`bcache_set_flusher`), as Linux's reclaim wakes its flushers
 * when all it took off a list was dirty (shrink_inactive_list, mm/vmscan.c).
 */
uint32_t bcache_scan(uint32_t want, uint32_t scan, int can_write, uint32_t *written,
                     uint32_t *scanned, int *same);

/** A count that moves whenever a buffer may have become one a shrink can
 * give back: one made, let go by its holder or written clean. */
uint64_t bcache_changes(void);

/** Buffers the cache holds now. */
uint32_t bcache_resident(void);

/** The buffers a short kernel heap may take back: those past half the most
 * the cache makes, with clean ones left beside the dirty. */
uint32_t bcache_heap_spare(void);

/** The most buffers the cache makes now, for /proc/disk. */
uint32_t bcache_capacity(void);

/** The buckets of the cache's index by device and block, for /proc/disk. */
uint32_t bcache_buckets(void);

/**
 * Where the dirty buffers stand against Linux's thresholds, taken of the
 * cache's limit, the most memory dirty data can hold here, as Linux takes
 * them of the memory its page cache can grow into: 0 below the background
 * threshold (`dirty_background_ratio` per cent, or `dirty_background_bytes`
 * when set), 1 at or past it, where the flusher writes back, and 2 at or
 * past the dirty limit (`vm_dirty_ratio` per cent, or `vm_dirty_bytes`),
 * where a writer writes back itself (`balance_dirty_pages`). A background
 * threshold not below the limit is half the limit, as in Linux's
 * `domain_dirty_limits`.
 */
int bcache_dirty_level(void);

/** The dirty buffers now. */
uint32_t bcache_dirty_count(void);

/* /proc/sys/vm's dirty_background_ratio, dirty_background_bytes,
 * dirty_ratio and dirty_bytes: percents from 0 to 100 and byte counts, of
 * which the bytes count when not 0. */
extern int dirty_background_ratio;
extern unsigned long dirty_background_bytes;
extern int vm_dirty_ratio;
extern unsigned long vm_dirty_bytes;

/** Name the call that wakes the flusher when a dirty mark makes the first
 * dirty buffer of a clean cache or leaves the dirty buffers at or past the
 * background threshold, and as `want` the one that has it write every dirty
 * buffer, when reclaim's batches have met nothing else (`bcache_scan`), or,
 * with `own`, those of the loop devices alone, whose buffers reclaim does not
 * write; NULL names none. The first runs under the cache's write lock, the
 * second under no lock of the cache's, and neither may sleep. */
void bcache_set_flusher(void (*kick)(void), void (*want)(int own));

/** Name the check the cache makes before it reads a block from its device,
 * in the thread that waits for the read: a nonzero answer takes the read as
 * one that failed, for a test's injected error (`walk_gate_ioerr`); NULL
 * names none. The check may sleep and must take no lock of the cache's. */
void bcache_set_read_check(int (*check)(void));

/** The count of dirty marks so far, which grows by one at each; a buffer
 * gone dirty after a reading of it was marked later than it. */
uint64_t bcache_marks(void);

/**
 * Write the buffers of `dev` that went dirty at or before the mark count
 * `since` (`bcache_marks`), in the passes, runs and order of `bcache_sync`,
 * without the disk's flush: the write-back of the flusher and of a writer
 * past the dirty limit. A block one of them waits for is written first,
 * however young. 0 for `since` writes nothing, and a count not reached yet
 * every buffer dirty when the call began. A device whose write has failed
 * is left to `bcache_sync`, and so is, on a device with a flusher of its own
 * (writeback.h), a block that another process holds. Holds as `bcache_sync`.
 *
 * @return 0, or the first failure's -errno with that buffer and the rest
 *         still dirty.
 */
int bcache_writeback(block_device_t *dev, uint64_t since);

/**
 * Hold back a writer of `dev` past the dirty limit (`bcache_dirty_level`). On a
 * disk it writes back every buffer of the device (`bcache_writeback`). On a
 * device with a flusher of its own (writeback.h) one writer at a time writes,
 * until the cache is under the limit, and the others wait for that write to
 * end: many that each wrote the whole device would stand in turn at each
 * other's buffers. Linux too lets a writer go once the dirty pages are under
 * the threshold (`balance_dirty_pages`, mm/page-writeback.c). A writer inside a
 * loop device's transfer is held back only while `dev` itself has the
 * background threshold's worth of dirty buffers. In a process; holds as
 * `bcache_sync`.
 *
 * @return as `bcache_writeback`.
 */
int bcache_balance(block_device_t *dev);

/** Fix the most buffers the cache makes, for a test; 0 restores the rule. */
void bcache_set_limit(uint32_t n);

/** Gets served from the cache, for /proc/disk. */
uint64_t bcache_stat_hits(void);

/** Blocks read from a device into the cache, for /proc/disk. */
uint64_t bcache_stat_fills(void);

/** Waits for a busy buffer, for /proc/disk. */
uint64_t bcache_stat_waits(void);

/** The buffers the cache's walks of its lists have read, which is what its
 * bookkeeping costs, for /proc/disk. */
uint64_t bcache_stat_visits(void);

#endif
