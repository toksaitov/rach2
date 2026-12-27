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
 * `j->lock` sleeps or calls the cache. A record joins its buffer's list and
 * leaves it with the buffer held and under `j->lock`, so that either is enough
 * to read the list.
 */
#ifndef _JBD2_H_
#define _JBD2_H_

#include "../block/block.h"
#include "../lib/kint.h"
#include "../lib/lockdep.h"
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
    int copied;     /* the commit of `tx` has its bytes (`jbd2_tx_bytes`) */
    int fresh;      /* made in `tx`, with no older copy of it in the journal */
    int forgotten;  /* freed in `tx`: neither logged nor put in its place */
    int next_fresh; /* the same two in `next_tx` */
    int next_forgotten;
    int kept; /* the log has it otherwise than its buffer (`image` of the ops) */
    /* The version of the bytes `place_tx` left, for `jbd2_wrote`, or 0 while a
     * younger transaction keeps them from their place. */
    uint64_t version;
    struct jbd2_block *next, *prev;    /* in `tx`'s list, or in `next_tx`'s once that is `tx` */
    struct jbd2_block *after, *before; /* in `place_tx`'s list */
};

/* A range of a file's data that is on the disk before the commit that names
 * its blocks (`jbd2_data_add`), one for each file. */
struct jbd2_data {
    struct jbd2_data *next;
    struct jbd2_data *same; /* the next in its list of `by_file` */
    uint64_t file;          /* the file's number, as the driver tags its blocks */
    uint64_t first, last;   /* its bytes, `last` counted */
};

/* The lists that find a file's range in a transaction, a power of two. */
#define JBD2_FILES 64u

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
    uint32_t promised_revokes; /* and revokes they may still make */
    struct jbd2_block *blocks; /* what it changed, those it freed among them */
    uint32_t nblocks;          /* the blocks it logs, without those it freed */
    struct jbd2_block *places; /* those not yet in their places since its commit */
    uint32_t nplaces;
    struct jbd2_data *data;
    struct jbd2_data *by_file[JBD2_FILES]; /* the same, by the file's number */
    uint64_t closed_at; /* the cache's count of marks once its last handle had ended */
    void *revokes;      /* jbd2_revoke.c's table */
    uint32_t nrevokes;
    uint32_t log_first; /* its first block in the journal */
    /* The journal's blocks it takes, or 0 until its commit has taken them from
     * `j->free`, in one hold of `j->lock`: a start keeps `jbd2_tx_cost` for it
     * until then. */
    uint32_t log_count;
    uint64_t born; /* the tick of its first handle */
};

/* What the journal asks of its file system. */
struct jbd2_ops {
    /** Put the bytes [`first`, `last`] of file `file` on the device, those of
     * mapped pages too, and wait for them, without the disk's flush. What went
     * dirty after the cache's mark `upto` (`bcache_marks`) no handle of the
     * transaction named, and it may be left, a new file's under the same number
     * above all. The commit calls it with no lock, and it takes none of a node.
     * 0, also when the disk refused some of them and the loss is the file's
     * alone (`image`); or -errno, which aborts the journal. */
    int (*data)(void *arg, uint64_t file, uint64_t first, uint64_t last, uint64_t upto);
    /** Why the file system refuses changes, a negative errno, or 0. The commit
     * asks once its transaction's last handle has ended and before anything is
     * written: a call that was refused in the middle of one has left half of
     * its change there, so the journal is aborted. What the file system says no
     * for, it sets before it refuses, and never takes back. With no lock; it
     * waits for nothing. */
    int (*stopped)(void *arg);
    /** Transaction `tid` is on the medium: blocks freed in it may be given out
     * again. Called in the order of the transactions, with no lock. */
    void (*committed)(void *arg, uint32_t tid);
    /** The journal was aborted with `error`: note it in memory, as the mount
     * writes nothing more. Must not sleep or wait for a write. */
    void (*aborted)(void *arg, int error);
    /** Have `data`, the bytes of block `blk` on their way into the log, name no
     * block whose data the disk refused. 1 when that changed them, 0 when not;
     * or -errno, which aborts the journal. The block in the cache still names
     * it, so a changed one stays from its place, and the log keeps its copy,
     * until the file system has logged it again (`jbd2_kept`). With no lock,
     * after `data` of every file; it waits for nothing. NULL for none. */
    int (*image)(void *arg, uint64_t blk, uint8_t *data);
};

/* The journal of a mounted volume. */
struct jbd2 {
    block_device_t *dev;
    const struct jbd2_ops *ops;
    void *arg;
    struct jbd2_log *log; /* where its blocks lie (jbd2_recover.h) */
    uint32_t block_size;
    /* The most blocks of the log one transaction may take: the smaller of its
     * share of the journal and its share of the cache (`jbd2_tx_setup`). */
    uint32_t most;
    uint32_t first; /* the log's blocks are first to last - 1 */
    uint32_t last;
    uint32_t head; /* the next free block of the log */
    uint32_t tail; /* the oldest block in use */
    uint32_t free; /* the blocks from `head` to `tail` */
    struct spinlock lock;
    struct jbd2_tx *running;    /* or NULL until a handle opens */
    struct jbd2_tx *committing; /* or NULL */
    struct jbd2_tx *placing;    /* committed, their blocks not all in place, oldest first */
    uint32_t nkept;             /* of those blocks, what the log has otherwise than its buffer */
    uint32_t next_tid;
    uint32_t asked_tid; /* commit up to this one now */
    /* The free blocks a start waits for, or 0. The thread checkpoints up to it,
     * after a commit of the running transaction when that keeps the blocks from
     * their places, then clears it and wakes `room_wq`. */
    uint32_t asked_room;
    uint32_t done_tid;       /* committed up to this one */
    int error;               /* why it was aborted, a negative errno, or 0 */
    wait_queue_t handles_wq; /* the commit, for the last handle */
    wait_queue_t room_wq;    /* `jbd2_start`, for a new transaction or room */
    wait_queue_t commit_wq;  /* the journal's thread, for work */
    wait_queue_t done_wq;    /* who waits for a commit */
    void *commit;            /* jbd2_commit.c's own: its thread and pages set aside */
#ifdef RACH2_LOCKDEP
    struct lockdep_map dep; /* an open handle, for the lock checker */
#endif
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

/** Set `j->most` from the log's bounds and `share`, the buffers of the cache
 * the journal may keep: half of it, since the committing and the running
 * transaction each have theirs. And give the handles of `j` their class for
 * the lock checker, one for each depth of a device upon a file. For
 * `jbd2_open`, once `dev`, `block_size`, `first` and `last` are set. */
void jbd2_tx_setup(struct jbd2 *j, uint32_t share);

/** The most blocks of the log a transaction of `blocks` blocks and `revokes`
 * revokes takes, its descriptors and its commit block among them. */
uint32_t jbd2_tx_cost(const struct jbd2 *j, uint32_t blocks, uint32_t revokes);

/** Tell the lock checker that the caller is about to wait for a commit, which
 * waits for every handle of `j`. */
void jbd2_tx_may_wait(struct jbd2 *j);

/**
 * Open the handle `h` with room for `blocks` changed blocks and `revokes`
 * freed ones, in the running transaction or a new one. Sleeps while a commit
 * has closed the transaction, or while it or the journal has no room, which it
 * asks a commit and a checkpoint for. The caller has no handle on `j`, no lock
 * a handle's holder may wait for, and no buffer. 0; -ENOSPC for more than
 * `j->most` holds, which no wait ends; -ENOMEM; or `j->error`.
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
 * keeps the block from its place until the commit (`bcache_journal_hold`).
 * Without that leave, a defect of the caller, which is logged, the bytes go
 * nowhere and the journal is aborted. */
void jbd2_dirty(struct jbd2_handle *h, struct bbuf *b, uint32_t at, uint32_t len);

/**
 * Block `blk` of the volume, a metadata block, is freed in `h`: the running
 * transaction no longer logs it, writes of its older bytes to its place are
 * finished or called off before this returns, and with a copy of it in the
 * journal a revoke keeps the replay from it. When an older transaction's bytes
 * of the block are not in their place yet, that transaction stays in
 * `j->placing`, with its part of the log, until this one is committed, since a
 * replay before then needs them: the record stays in its list, and
 * `jbd2_tx_done` of this one takes it off. The caller holds no buffer. 0,
 * -ENOSPC with no room for a revoke, -ENOMEM with nothing changed, or
 * `j->error`.
 */
int jbd2_forget(struct jbd2_handle *h, uint64_t blk);

/** Block `blk`, which was taken in `h`, is given back in it: the running
 * transaction no longer logs it if it did. It needs no revoke and so no room,
 * which a transaction that closes has not: whoever freed the block last from a
 * file revoked its older copies, and that is committed, since no such block is
 * given out before. The caller holds no buffer. 0, or `j->error`. */
int jbd2_untake(struct jbd2_handle *h, uint64_t blk);

/** The bytes [`first`, `last`] of file `file` are to be on the disk before
 * `h`'s transaction commits, since it names blocks new to them. 0 or
 * -ENOMEM. */
int jbd2_data_add(struct jbd2_handle *h, uint64_t file, uint64_t first, uint64_t last);

/** Whether the transaction that commits, whose ID goes to `*tid`, may still
 * have to put data of file `file` on the disk (`jbd2_data_add`): then what was
 * dirty of it as that transaction closed, up to the cache's mark that goes to
 * `*closed_at`, must be written, since a stop after its commit brings the file
 * back with the blocks it names. What went dirty later it does not write. No
 * older transaction needs any, since its commit has written it. The caller has
 * seen to it that the running one names nothing of the file that a replay would
 * bring back, as when the file is an orphan in it or the caller's handle takes
 * the blocks out of it, and takes no more data for it. */
int jbd2_data_due(struct jbd2 *j, uint64_t file, uint32_t *tid, uint64_t *closed_at);

/* For the commit. */

/** Close the running transaction to new handles and wait until it has none:
 * it is then `j->committing`, in the state JBD2_TX_DATA. One that changed
 * nothing is returned too, since its ID may be waited for. NULL when no
 * transaction runs. */
struct jbd2_tx *jbd2_tx_close(struct jbd2 *j);

/** Copy the bytes of `jb` as its committing transaction leaves them into
 * `out`, a block long: its frozen copy, or the buffer's, with changes kept out
 * for the time of the copy. Once for each block, since a younger transaction
 * may change the buffer after it. */
void jbd2_tx_bytes(struct jbd2_block *jb, uint8_t *out);

/** The commit block of `tx` is on the medium: give its frozen copies back, let
 * the cache write its blocks (`bcache_journal_let`), hand those that a younger
 * transaction has changed again on to that one, and list the rest for the
 * checkpoint. `tx` leaves `j->committing` for the end of `j->placing`, and its
 * state is JBD2_TX_DONE. */
void jbd2_tx_done(struct jbd2_tx *tx);

/** Block `jb` is in its place as `place_tx` left it: take it off that
 * transaction's list, and give the record back unless a transaction has the
 * block. Under `j->lock`, by the holder of the buffer, for `jbd2_wrote`. */
void jbd2_tx_placed(struct jbd2_block *jb);

/** Give `tx` back, off every list of `j`: one whose blocks are all in their
 * places, or, once the journal is aborted, any, whose blocks then go nowhere.
 * It has no open handle, and every older one has been given back, since their
 * records name the younger one that has their blocks. */
void jbd2_tx_drop(struct jbd2_tx *tx);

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
    /* Its caller keeps the record itself for as long as the journal is open;
     * `jbd2_close` gives back what `jbd2_log_open` took. */
    struct jbd2_log *log;
    const struct jbd2_ops *ops;
    void *arg;
    uint32_t block_size;
    uint32_t sequence; /* the ID of the next transaction */
    uint32_t share;    /* the buffers of the cache this journal may keep */
    int sums;          /* the volume's metadata has checksums, and so the log gets
                        * them, version 3, as Linux's mount sets them */
};

/** Begin the journal of a volume mounted for writing, with its thread and the
 * pages a commit needs, and name it to the cache (`bcache_journal`). Writes
 * nothing: the superblock's start is set by the first commit, which also makes
 * a journal of version 1 one of version 2 and clears the error an earlier mount
 * left there, so the caller has put that into the volume's superblock before
 * the first handle opens. 0; -EOPNOTSUPP for blocks of more than 4 KiB;
 * -EUCLEAN for a journal that is not empty; or another -errno, and `setup->log`
 * is then still the caller's to close. */
int jbd2_open(const struct jbd2_setup *setup, struct jbd2 **out);

/** End it: the last commit, every block in its place, a flush, the journal
 * empty, a flush. No handle is open and none will be. The caller uses the
 * record no more. It goes in every case but one: when the scheduler went off
 * with the thread in its service, the thread may go on one day and reads it. 0,
 * or the error that left the journal to be replayed. */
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
 * A block that the log has otherwise than the cache (`image` of the ops) and no
 * running transaction has taken: 1 with its number in `*blk`, or 0 with none.
 * Its transaction keeps its part of the log until the file system has changed
 * the block in a handle or marked it so with its bytes as they are, and that
 * one's commit has logged it whole. A start that finds no room in the log for
 * such blocks alone aborts the journal.
 */
int jbd2_kept(struct jbd2 *j, uint64_t *blk);

/**
 * Make a turn of the journal's thread in the caller, who waits for one, where
 * no thread runs: at boot, before the first program, and once the scheduler is
 * off. Returns whether it did; otherwise the caller sleeps and the thread does
 * it. When the scheduler went off in the middle of a turn or of a handle nobody
 * can commit any more, and the journal is aborted. The caller has no handle, no
 * buffer and no lock of a group.
 */
int jbd2_turn_here(struct jbd2 *j);

/**
 * Abort the journal with the negative errno `error`: no handle opens, no byte
 * changes, no transaction commits, and everybody who waits wakes with it. The
 * first error stays. The cache writes nothing of the volume to its place any
 * more (`bcache_halt_writes`). Waits for nothing, so it may be called with a
 * handle open and by `jbd2_wrote`; the journal's thread writes the error into
 * the journal's superblock.
 */
void jbd2_abort(struct jbd2 *j, int error);

/* ---- jbd2_checkpoint.c ---- */

/** Bring blocks of the oldest transactions to their places until the journal
 * has `room` free blocks: the writes, a flush, the new tail in the superblock,
 * its flush, and only then the room. For the journal's thread. 0, or the error
 * after which the tail stays and the journal is aborted. */
int jbd2_checkpoint(struct jbd2 *j, uint32_t room);

/** Whether the oldest transaction with blocks out of their places waits for
 * those alone that the file system is to log again (`jbd2_kept`). */
int jbd2_held_up(struct jbd2 *j);

/** The cache wrote the sectors `sectors` of the buffer `b`, whose records are
 * in `b->journal`, in their places, as they stood at the mark `version`, with
 * `rc` (`bcache_journal`). Under the cache's write lock, by `b`'s holder. */
void jbd2_wrote(void *arg, struct bbuf *b, uint32_t sectors, uint64_t version, int rc);

#endif
