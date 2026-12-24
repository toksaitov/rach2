/*
 * jbd2.h: the journal of ext3 and ext4 at work, what Linux's jbd2 does for a
 * mounted volume: handles, transactions, their commit and their checkpoint.
 * The format on the disk and the replay are in jbd2_recover.h.
 *
 * A call that changes metadata opens a handle, which joins the running
 * transaction, asks leave for each range before it changes a byte, and closes
 * the handle. A transaction takes no more handles once its commit has begun,
 * and the next one runs beside it. The commit writes what the transaction
 * changed to the journal; from then on the cache may write those blocks to
 * their places (bcache.h, `bcache_journal_let`), and when all of a
 * transaction's are there its room in the journal is used again.
 *
 * The unit is a block of the volume, which may be a part of a buffer: a buffer
 * of 4 KiB holds four blocks of 1 KiB, one a file's data that may go to the
 * disk now and one metadata that may not. A range of a buffer is `at` and
 * `len`, in bytes, inside one block.
 *
 * jbd2_tx.c and jbd2_revoke.c write the running transaction, jbd2_commit.c and
 * jbd2_checkpoint.c the one that commits and those that wait for their blocks.
 *
 * Locks, from the outermost: a node's lock, the handle, the driver's locks of
 * groups and of the superblock, a held buffer, the cache's own, `j->lock`. The
 * wait for room in `jbd2_start` and every wait for a commit is made with no
 * handle, no lock of a group and no buffer: the commit waits for the handles
 * of its transaction. The commit takes no lock of a node. Nothing under
 * `j->lock` sleeps or calls the cache.
 */
#ifndef _JBD2_H_
#define _JBD2_H_

#include "../block/block.h"
#include "../lib/kint.h"
#include "../lib/spinlock.h"
#include "../proc/wait_queue.h"
#include "bcache.h"

struct jbd2;
struct jbd2_log;
struct jbd2_tx;

/*
 * One block of the volume that a transaction has changed. Its records hang on
 * the buffer (`bbuf.journal`), which stays in the cache while it has one. As
 * Linux's `journal_head` it is in at most three transactions: the one that
 * commits, the running one, and the oldest whose checkpoint waits for the block
 * to reach its place.
 */
struct jbd2_block {
    struct bbuf *b;
    struct jbd2_block *beside; /* the record of another block of the same buffer */
    uint64_t blk;              /* the block of the volume */
    uint32_t at;               /* its first byte in the buffer */
    struct jbd2_tx *tx;        /* the running or the committing transaction, or NULL */
    struct jbd2_tx *next_tx;   /* the running one, while `tx` commits, or NULL */
    struct jbd2_tx *place_tx;  /* the one whose checkpoint waits for it, or NULL */
    /* The bytes as `tx` leaves them, a block from the heap, made when a handle
     * of `next_tx` is given leave to change them before the commit has copied
     * them; or NULL, and the buffer has them. It goes to the journal alone. */
    uint8_t *frozen;
    int fresh;                         /* made in `tx`, so its old bytes are nobody's */
    int forgotten;                     /* freed in `tx`: neither logged nor put in its place */
    struct jbd2_block *next, *prev;    /* in `tx`'s list, or in `next_tx`'s once that is `tx` */
    struct jbd2_block *after, *before; /* in `place_tx`'s list */
};

/* A range of a file's data that is on the disk before the commit that names
 * its blocks (`jbd2_data_add`), one for each file. */
struct jbd2_data {
    struct jbd2_data *next;
    uint64_t file;        /* the file's number, as the driver tags its blocks */
    uint64_t first, last; /* its bytes, `last` counted */
};

/* The states of a transaction, in their order. */
#define JBD2_TX_RUNNING 0 /* handles join it */
#define JBD2_TX_CLOSING 1 /* no handle joins it; its commit waits for those it has */
#define JBD2_TX_DATA    2 /* its files' data goes to the disk */
#define JBD2_TX_LOGGING 3 /* its blocks go to the journal */
#define JBD2_TX_DONE    4 /* its commit block is on the medium */

/* A transaction. All but `tid` under `j->lock`. */
struct jbd2_tx {
    struct jbd2 *j;
    struct jbd2_tx *next;      /* the next younger one whose checkpoint is not done */
    uint32_t tid;              /* its ID, which wraps: compare by `jbd2_tid_before` */
    int state;                 /* JBD2_TX_ */
    uint32_t handles;          /* open handles */
    uint32_t promised;         /* blocks its open handles may still take */
    struct jbd2_block *blocks; /* what it changed */
    uint32_t nblocks;
    struct jbd2_block *places; /* those not yet in their places since its commit */
    uint32_t nplaces;
    struct jbd2_data *data;
    void *revokes; /* jbd2_revoke.c's table */
    uint32_t nrevokes;
    uint32_t log_first; /* its first block in the journal */
    uint32_t log_count; /* the journal's blocks it takes */
    uint64_t born;      /* the tick of its first handle */
};

/* What the journal asks of its file system. */
struct jbd2_ops {
    /** Put the bytes [`first`, `last`] of file `file` on the device, those of
     * mapped pages too, and wait for them, without the disk's flush. The commit
     * calls it with no lock, and it takes none of a node. 0 or -errno, which
     * aborts the journal. */
    int (*data)(void *arg, uint64_t file, uint64_t first, uint64_t last);
    /** Transaction `tid` is on the medium: blocks freed in it may be given out
     * again. Called in the order of the transactions, with no lock. */
    void (*committed)(void *arg, uint32_t tid);
    /** The journal was aborted with `error`: note it in memory, as the mount
     * writes nothing more. Must not sleep or wait for a write. */
    void (*aborted)(void *arg, int error);
};

/* The journal of a mounted volume. */
struct jbd2 {
    block_device_t *dev;
    const struct jbd2_ops *ops;
    void *arg;
    struct jbd2_log *log; /* where its blocks lie (jbd2_recover.h) */
    uint32_t block_size;
    uint32_t most;  /* the most blocks of one transaction: the smaller of its share of
                     * the journal and its share of the cache */
    uint32_t first; /* the log's blocks are first to last - 1 */
    uint32_t last;
    uint32_t head; /* the next free block of the log */
    uint32_t tail; /* the oldest block in use */
    uint32_t free; /* the blocks from `head` to `tail` */
    struct spinlock lock;
    struct jbd2_tx *running;    /* or NULL until a handle opens */
    struct jbd2_tx *committing; /* or NULL */
    struct jbd2_tx *placing;    /* committed, their blocks not all in place, oldest first */
    uint32_t next_tid;
    uint32_t asked_tid;      /* commit up to this one now */
    uint32_t done_tid;       /* committed up to this one */
    int error;               /* why it was aborted, a negative errno, or 0 */
    wait_queue_t handles_wq; /* the commit, for the last handle */
    wait_queue_t room_wq;    /* `jbd2_start`, for a new transaction or room */
    wait_queue_t commit_wq;  /* the journal's thread, for work */
    wait_queue_t done_wq;    /* who waits for a commit */
    void *commit;            /* jbd2_commit.c's own: its thread and pages set aside */
};

/* An open handle, on the stack of the call that opened it. */
struct jbd2_handle {
    struct jbd2 *j;
    struct jbd2_tx *tx;
    uint32_t blocks;  /* those it may still bring into `tx` */
    uint32_t revokes; /* and revoke */
    int sync;         /* its end asks for the commit */
};

/** Whether transaction `a` came before `b`, by IDs that wrap. */
#define jbd2_tid_before(a, b) ((int32_t)((a) - (b)) < 0)

/* ---- jbd2_tx.c: handles and leave ---- */

/**
 * Open the handle `h` with room for `blocks` changed blocks and `revokes`
 * freed ones, in the running transaction or a new one. Sleeps while a commit
 * has closed the transaction, or while it or the journal has no room, which it
 * asks a commit and a checkpoint for. The caller has no handle on `j`, no lock
 * a handle's holder may wait for, and no buffer. 0; -ENOSPC for more than
 * `j->most` holds, which no wait ends; or `j->error`.
 */
int jbd2_start(struct jbd2 *j, struct jbd2_handle *h, uint32_t blocks, uint32_t revokes);

/** Give `h` room for `blocks` more blocks and `revokes` more revokes, at once
 * and never by a wait: 0, 1 when its transaction has no room or closes, for a
 * caller that then ends the handle where the volume is whole, or `j->error`. */
int jbd2_extend(struct jbd2_handle *h, uint32_t blocks, uint32_t revokes);

/** Close `h`, and with `h->sync` ask for its transaction's commit without a
 * wait. The room it did not use goes back. The last handle of a closing
 * transaction wakes its commit. */
void jbd2_stop(struct jbd2_handle *h);

/**
 * Leave for `h` to change the bytes [`at`, `at` + `len`) of the held buffer
 * `b`, which lie in one block of the volume, asked before the first byte
 * changes. The block joins the handle's transaction, a revoke of it there is
 * cancelled, and its bytes as a committing transaction leaves them are frozen
 * first when the commit has yet to copy them. With `fresh` the block was made
 * in this handle and holds nobody's bytes. Never waits for a commit. 0;
 * -ENOSPC when the handle has no room left, a defect of its opener, which is
 * logged; -ENOMEM with nothing changed; or `j->error`.
 */
int jbd2_access(struct jbd2_handle *h, struct bbuf *b, uint32_t at, uint32_t len, int fresh);

/** The change `jbd2_access` gave leave for is made, `b` held since: the cache
 * keeps the block from its place until the commit (`bcache_journal_hold`). */
void jbd2_dirty(struct jbd2_handle *h, struct bbuf *b, uint32_t at, uint32_t len);

/**
 * Block `blk` of the volume, a metadata block, is freed in `h`: the running
 * transaction no longer logs it, writes of its older bytes to its place are
 * finished or called off before this returns, and with a copy of it in the
 * journal a revoke keeps the replay from it. The caller holds no buffer. 0,
 * -ENOSPC with no room for a revoke, or `j->error`.
 */
int jbd2_forget(struct jbd2_handle *h, uint64_t blk);

/** The bytes [`first`, `last`] of file `file` are to be on the disk before
 * `h`'s transaction commits, since it names blocks new to them. 0 or
 * -ENOMEM. */
int jbd2_data_add(struct jbd2_handle *h, uint64_t file, uint64_t first, uint64_t last);

/* For the commit. */

/** Close the running transaction to new handles and wait until it has none:
 * it is then `j->committing`, or NULL is returned with nothing to commit. */
struct jbd2_tx *jbd2_tx_close(struct jbd2 *j);

/** Copy the bytes of `jb` as its committing transaction leaves them into
 * `out`, a block long: its frozen copy, or the buffer's, with changes kept out
 * for the time of the copy. */
void jbd2_tx_bytes(struct jbd2_block *jb, uint8_t *out);

/** The commit block of `tx` is on the medium: give its frozen copies back, let
 * the cache write its blocks (`bcache_journal_let`), hand those that a younger
 * transaction has changed again on to that one, and list the rest for the
 * checkpoint. */
void jbd2_tx_done(struct jbd2_tx *tx);

/* ---- jbd2_revoke.c ---- */

/** Note that `blk` is revoked in `tx`. 0 or -ENOMEM. */
int jbd2_revoke_add(struct jbd2_tx *tx, uint64_t blk);

/** `blk` is used again as metadata in `tx`: take its revoke back. Returns
 * whether it had one. */
int jbd2_revoke_cancel(struct jbd2_tx *tx, uint64_t blk);

/** Up to `cap` revoked blocks of `tx` into `out`, from the position `*at` on,
 * 0 for the first: how many, 0 at the end. */
uint32_t jbd2_revoke_list(const struct jbd2_tx *tx, uint32_t *at, uint64_t *out, uint32_t cap);

/** Give back the table of `tx`. */
void jbd2_revoke_free(struct jbd2_tx *tx);

/* ---- jbd2_commit.c ---- */

/** What `jbd2_open` is told of the journal, which a replay has left empty. */
struct jbd2_setup {
    block_device_t *dev;
    struct jbd2_log *log; /* the journal's from here on */
    const struct jbd2_ops *ops;
    void *arg;
    uint32_t block_size;
    uint32_t sequence; /* the ID of the next transaction */
    uint32_t share;    /* the buffers of the cache this journal may keep */
};

/** Begin the journal of a volume mounted for writing, with its thread and the
 * pages a commit needs, and name it to the cache (`bcache_journal`). Writes
 * nothing: the superblock's start is set by the first commit. 0 or -errno. */
int jbd2_open(const struct jbd2_setup *setup, struct jbd2 **out);

/** End it: the last commit, every block in its place, a flush, the journal
 * empty, a flush. No handle is open and none will be. The record goes in every
 * case. 0, or the error that left the journal to be replayed. */
int jbd2_close(struct jbd2 *j);

/** Ask for the commit of transaction `tid` and those before it, without a
 * wait. */
void jbd2_commit_ask(struct jbd2 *j, uint32_t tid);

/** Wait until transaction `tid` is on the medium, asking for its commit. The
 * caller has no handle, no buffer and no lock of a group. 0 or `j->error`. */
int jbd2_commit_wait(struct jbd2 *j, uint32_t tid);

/** Commit all that has changed and wait. 0 or `j->error`. */
int jbd2_sync(struct jbd2 *j);

/**
 * Abort the journal with the negative errno `error`: no handle opens, no byte
 * changes, nothing reaches the journal or a place in the volume any more, and
 * everybody who waits wakes with it. The first error stays. Waits for nothing,
 * so it may be called with a handle open and under the cache's locks; the
 * journal's thread writes the error into the journal's superblock.
 */
void jbd2_abort(struct jbd2 *j, int error);

/* ---- jbd2_checkpoint.c ---- */

/** Bring blocks of the oldest transactions to their places until the journal
 * has `room` free blocks: the writes, a flush, the new tail in the superblock,
 * its flush, and only then the room. For the journal's thread. 0, or the error
 * after which the tail stays and the journal is aborted. */
int jbd2_checkpoint(struct jbd2 *j, uint32_t room);

/** The cache wrote the sectors `sectors` of its block `blk` in their places,
 * as they stood at the mark `version`, with `rc` (`bcache_journal`). Under the
 * cache's write lock. */
void jbd2_wrote(void *arg, uint64_t blk, uint32_t sectors, uint64_t version, int rc);

#endif
