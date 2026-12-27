/* The walk sequence: one count of the changes that can change what a path
 * names, which a walk compares to learn whether it raced one, and the counts
 * beside it that tell a cached walk of its own path alone. */
#ifndef _WALKSEQ_H_
#define _WALKSEQ_H_

#include "../lib/kint.h"

/*
 * A change of what a path names is bracketed by `vfs_seq_begin` and
 * `vfs_seq_end`: the mounts' places, flags and views, a change of a name
 * (unlink, rmdir, rename and the name records they update), and a process's
 * root or working directory. The sequence moves at
 * each beginning and each end, and a count of the changes under way stays
 * above zero from the first beginning to the last end, so two changes that
 * overlap never look like none, as two that overlap could if a reader took
 * the sequence's parity for the sign of one under way. A reader takes the
 * sequence when no change is under way (`vfs_seq_read`) and judges later
 * that none has begun since (`vfs_seq_still`), as Linux's walk under RCU
 * reads `mount_lock` and `rename_lock` (fs/namei.c `path_init` and
 * `legitimize_path` in 6.12).
 *
 * The count is 64 bits, so that no value comes round again in a machine's
 * life, and moves under one spinlock, which is held only for that and is the
 * last in the lock order. A reader takes no lock and writes nothing: i686,
 * which reads the count in two halves, reads the high one again after the
 * low one.
 *
 * A thread's own changes are taken out of what it reads: it counts the
 * changes it has under way and the moves they made (`walk_tokens` and
 * `walk_moves` in process.h), its reads see no change under way while the
 * only ones are its own, and the sequence they give leaves out its own
 * moves. A walk of a thread inside its own change, as a creation that
 * stamps its node, is so still checked against every other change.
 *
 * A walk asks less, so that a change elsewhere does not send it round again:
 * whether a mount has changed, whether the root or the working directory it
 * began at has, and whether a name it came through has (`struct walk_seen`),
 * as Linux's reads `mount_lock`, `fs->seq` and the sequence of each dentry it
 * passes (fs/namei.c in 6.18). The last two have counts of their own (`struct
 * walk_count`), but for the names of a type that has none, FUSE's and
 * overlay's among them, which move one sequence together, WALK_OTHERS. Every
 * other change is WALK_PLACES and moves the places' sequence, so that a change
 * nobody has counted sends every walk round. A walk that raced a change on its
 * path so, or that cannot say what it has read, goes again and asks the one
 * sequence (`walk_seen_begin_all`).
 */

/** Begin a change of what a path names. Any context but an interrupt
 * handler; may nest, each with its own `vfs_seq_end`. */
void vfs_seq_begin(void);

/** End the change `vfs_seq_begin` began, on every exit path of it, and
 * wake the waiters of `vfs_seq_wait` when it was the last under way. The
 * end of the thread's last change runs the write-back a file system put off to
 * it (`fs_writeback` in process.h), and then may sleep. */
void vfs_seq_end(void);

/** With `by` 1 have the calling thread put off the write-back that a file
 * system makes it do past the dirty limit, for as long as it holds a file's
 * lock that others wait for, and with -1 end that, which then does what was put
 * off, unless the thread is inside another such hold or a change of what a path
 * names. Holds nest. The end may sleep, with the lock let go before. */
void writeback_put_off(int by);

/* The kinds of change, by the sequences it moves beside the one, each a bit: */
#define WALK_COUNTED 0   /* none: a count of its own tells the walks it concerns */
#define WALK_PLACES  0x1 /* the places': a mount, and any change not below */
#define WALK_RENAME  0x2 /* the renames', for a path made from a directory up */
#define WALK_OTHERS  0x4 /* the others': a name on a type whose names have no counts */
#define WALK_TABLES                                                 \
    0x9 /* the places' and the tables': an entry of /sys, a node of \
         * /dev or a name made under /dev */

/** `vfs_seq_begin` and `vfs_seq_end`, which are of WALK_PLACES, for a change
 * of `kind`, the same at both. WALK_COUNTED is a change that the count of a
 * name's chain (`dcache_change_begin`) or of a `fs_struct`
 * (`vfs_dirs_store`) tells of; WALK_RENAME and WALK_OTHERS may be joined. */
void vfs_seq_begin_as(int kind);
void vfs_seq_end_as(int kind);

/**
 * Tell every walk that a directory has moved to another parent: one move of the
 * sequence and of the renames', with no change left under way. A type whose
 * names change before the VFS's change begins (`names_after_call`), and whose
 * `lookup` of `..` does not wait for the VFS's lock of the directory, calls it
 * once the old name is gone and the new parent stored, before it gives the lock
 * its lookups take. A walk that finds the new parent then finds the sequence
 * moved too, and one that must stay below a directory (`walk_dotdot_ok`) does
 * not climb out of it, as Linux's `d_move` moves a dentry under `rename_lock`
 * (fs/dcache.c in 6.18). Any context but an interrupt handler, under a spinlock
 * too.
 */
void vfs_seq_dir_moved(void);

/**
 * The tables' sequence into `*seq`, before the tables of /sys and /dev are
 * read: 1, or 0 with a change of one under way. A name of them that the name
 * cache keeps (`lookup_name` in vfs.h) stands while no table has changed since
 * it was looked up, as Linux's kernfs compares a directory's `rev`
 * (fs/kernfs/dir.c `kernfs_dop_revalidate` in 6.18).
 */
int vfs_tables_read(uint64_t *seq);

/** Whether no table has changed since `vfs_tables_read` gave `seq`. */
int vfs_tables_still(uint64_t seq);

/*
 * A count of the changes of one thing a cached walk reads: it moves at the
 * beginning and at the end of each, and `active` is above zero while one is
 * under way, as `vfs_seq_begin` says of the one sequence. Its writers exclude
 * each other; a reader takes no lock. A count comes round again after 2^31
 * changes of one thing, which no walk lasts.
 */
struct walk_count {
    uint32_t moves;
    uint32_t active;
};

/** Begin a change counted by `c`, before anything it stores. */
void walk_count_begin(struct walk_count *c);

/** End a change counted by `c`, after all it stored. */
void walk_count_end(struct walk_count *c);

/** The count `c` into `*moves`, before what it counts is read: 1, or 0 with
 * a change under way. */
int walk_count_read(const struct walk_count *c, uint32_t *moves);

/** Whether no change of what `c` counts has begun since it read `moves`. */
int walk_count_still(const struct walk_count *c, uint32_t moves);

/* The names with counts that a walk may come through; one of more asks the one
 * sequence. */
#define WALK_SEEN_NAMES 40

/* What a walk asks whether all it has read still stands (`struct walk_seen`):
 * */
#define WALK_ASK_PATH 0 /* the counts of what it has read */
#define WALK_ASK_ALL  1 /* the one sequence */
#define WALK_ASK_NONE 2 /* nothing, with no thread, at boot */

/*
 * What a walk has read, for it to ask at its end whether all of it still
 * stands (`walk_seen_still`): the sequence of the places, the count of its
 * thread's `fs_struct`, for each name the chain of the name cache the name is
 * on and that chain's count then (`dcache_seen`), and for the names of a type
 * without counts the sequence of those (`walk_seen_others`). Each was read
 * before what it counts, so when all still stand, everything the walk read
 * held at one moment, that of the check. `seq` is the one sequence for the
 * stamp of the walk's answer, read just before the last check, so that nothing
 * on the path has changed since it; a walk that asks that sequence alone
 * (WALK_ASK_ALL) read it before anything else, and notes no name. The mode and
 * the owner of the last name's directory, Linux's nd->dir_mode and dir_vfsuid,
 * are for an open with O_CREAT (`vfs_resolve_cached`), 0 unless the directory
 * is sticky.
 */
struct walk_seen {
    uint64_t seq;
    uint64_t places;
    uint64_t renames;             /* the renames' sequence, or one that never stands */
    uint64_t others;              /* the others' sequence, once `others_read` */
    const struct walk_count *own; /* the `fs_struct`'s, or NULL for none */
    uint32_t own_moves;
    int ask; /* WALK_ASK_PATH, WALK_ASK_ALL or WALK_ASK_NONE */
    int others_read;
    int raced;          /* one of them was being changed when the walk came to it */
    int full;           /* the walk read what no count tells of, or too many names */
    int named;          /* no directory was being renamed at the last check */
    uint64_t names_now; /* the renames' sequence then, read before the check */
    uint32_t dir_mode;
    uint32_t dir_uid;
    uint32_t n;
    struct walk_seen_name {
        uint32_t chain;
        uint32_t moves;
    } names[WALK_SEEN_NAMES];
};

/** Begin `s` for a walk that asks of its own path (WALK_ASK_PATH) and whose
 * root and working directory `own` counts, before either is read, with no
 * name: 1; or 0 for a walk that must ask the one sequence, with a mount or one
 * of the two changing now or a change of the calling thread's own under way. */
int walk_seen_begin(struct walk_seen *s, const struct walk_count *own);

/** Begin `s` for a walk that asks the one sequence (WALK_ASK_ALL), or with no
 * thread nothing (WALK_ASK_NONE), before it reads anything: 1; or 0 with
 * another thread's change under way, for a caller that then waits until none
 * is, with the sequence into `s->seq` (`vfs_seq_wait`). */
int walk_seen_begin_all(struct walk_seen *s);

/** Note in `s` that the walk is about to read a name of a type whose names
 * have no counts: 1, or 0 with a change of such a name under way. */
int walk_seen_others(struct walk_seen *s);

/** Whether no mount, and neither directory of `s->own`, has changed since
 * `s` began: enough to follow a root or a mount the walk has read, but not
 * for its answer. */
int walk_seen_places_still(const struct walk_seen *s);

/** Whether a path made since `s` began, by climbing from a directory to the
 * root, is one the directory had then: no mount and no directory of the
 * thread has changed, and no name anywhere was renamed, since the names above
 * the directory are not in `s`; as Linux's `prepend_path` compares
 * `rename_lock` (fs/d_path.c in 6.12). */
int walk_seen_above_still(const struct walk_seen *s);

/** Whether nothing the walk `s` has read has changed since, the names among
 * them, with the sequence for its stamp into `s->seq`. */
int walk_seen_still(struct walk_seen *s);

/** Whether the walk `s` may take its next step: yes while the one sequence has
 * not moved since its last check, and else `walk_seen_still`. That sequence may
 * move only after a file system's own part of a change of a name, whose count
 * moves before it, so the walk's answer asks `walk_seen_still` itself. */
int walk_seen_calm(struct walk_seen *s);

/** Whether a walk that gave up did so beside a change of what it had read or
 * was about to read, so that another try may finish. */
int walk_seen_raced(struct walk_seen *s);

/** The sequence into `*seq`, less the calling thread's own moves: 1 when
 * no change but the caller's own is under way, 0 when another is, whose
 * reader may not take the sequence as a snapshot. */
int vfs_seq_read(uint64_t *seq);

/** Whether no change but the caller's own is under way and no other has
 * begun since `seq` was read with `vfs_seq_read` by the same thread. */
int vfs_seq_still(uint64_t seq);

/** `vfs_seq_still` and, when it holds, `vfs_seq_begin_as` of `kind`, as one
 * step under the sequence's lock, so that no other change comes between the
 * check and the beginning: 1 with the change begun, or 0 with nothing
 * begun. */
int vfs_seq_begin_if(uint64_t seq, int kind);

/** Sleep until no change but the caller's own is under way and read the
 * sequence into `*seq`, for a walk that may sleep, which holds no spinlock,
 * no namespace lock, no file lock, no change of its own and no count of a
 * mount's operations, any of which a change under way may wait for. May
 * sleep. */
void vfs_seq_wait(uint64_t *seq);

/** Whether the calling thread has begun a change it has not ended. */
int vfs_seq_mine(void);

/*
 * A walk that asks the one sequence, and a call that consumes its answer, go
 * again for any change of a name, on their path or not, so that one thread that
 * renames in a loop could send a mount beside it round without end. After
 * SEQ_TURNS such losses in a row, or when SEQ_PASSED changes have come and gone
 * with never none under way (`vfs_seq_wait`), the changes of names wait before
 * they begin, holding nothing, until the call that lost has ended or another
 * has lost as often, so that a change waits for one of them alone, and
 * SEQ_CROWD_MS at most; as a waiter of Linux's rw_semaphore keeps the new
 * takers out once it has waited its time (RWSEM_FLAG_HANDOFF,
 * kernel/locking/rwsem.c in 6.12).
 */
#define SEQ_TURNS    4
#define SEQ_PASSED   16
#define SEQ_CROWD_MS 20

/** Note that a walk of the calling thread, or its call that consumes one, has
 * gone again for the `times`th time in a row. */
void vfs_seq_lost(uint32_t times);

/** Let the changes of names go on, at the end of a system call of the calling
 * thread whose losses kept them back (`walk_crowd` in process.h), unless
 * another thread's do now. */
void vfs_seq_lost_end(void);

/** Wait, before a call that changes a name takes anything, while a walk that
 * lost too often keeps the changes back (`vfs_seq_lost`). May sleep. */
void vfs_seq_give_way(void);

/*
 * A walk's stamp: the sequence a walk's answer was checked at, and whether
 * it was, since a walk with no thread, at boot, is not. Every walk leaves
 * its stamp with the calling thread (`vfs_stamp_set`); a call that makes,
 * removes, renames or changes what the walk found takes the stamp after the
 * walk (`vfs_stamp_get`), and once it holds the locks of its change, before
 * the change, checks it (`vfs_stamp_still`, `vfs_stamp_begin`): a change of
 * what a path names that came while it slept, in the walk's locks or its
 * own, sends the whole call round again, both walks of a call of two
 * paths, the stamp being the first walk's. Linux's open checks its walk so
 * before it makes the file (`complete_walk` and `lookup_open`, fs/namei.c
 * in 6.12).
 *
 * A call that changes a name has in `path` what its walk read, and in `also`
 * what its second walk or lookup did: its stamp asks of those alone
 * (`walk_seen_still`), so that a change elsewhere does not send it round again.
 * It may miss a change of a name in a directory that nobody has held since the
 * walk ended, whose node may be another by then, with another count
 * (`dcache_seen`): the call then acts on what its walk found, as Linux's does.
 *
 * A call that changes what is mounted where finds under the tree lock whether
 * the mounts of its walks are still in view and its place still free, so of all
 * the changes elsewhere only a rename can leave it a path that is wrong: it
 * asks of the renames alone (`vfs_stamp_named`).
 */
struct vfs_stamp {
    uint64_t seq;
    int on;           /* 0: the walk was not checked, and neither is the stamp */
    int named;        /* whether no directory was being renamed when the walk ended */
    uint64_t renames; /* the renames' sequence then */
    struct walk_seen *path;
    struct walk_seen *also;
};

/** Make `st` the stamp of a walk at `seq`, checked when `on`. */
void vfs_stamp_init(struct vfs_stamp *st, uint64_t seq, int on);

/** Whether a path that the walk of `st` gave, or that was made since from a
 * node it gave, still has the names it had: no directory has been renamed since
 * the walk's last check. 0 when one was being renamed then. */
int vfs_stamp_named(const struct vfs_stamp *st);

/** Leave `seq` with the calling thread as its last walk's stamp, checked
 * when `on`. */
void vfs_stamp_set(uint64_t seq, int on);

/** Leave with the calling thread the stamp of the walk `s`, whose last check
 * held (`walk_seen_still`), with the renames' sequence then. */
void walk_seen_stamp(const struct walk_seen *s);

/** The calling thread's last walk's stamp, into `*st`. */
void vfs_stamp_get(struct vfs_stamp *st);

/** Whether nothing has changed what a path names since the stamp `st`, or with
 * `path` set what its own walks read: 1 for a stamp that is not checked. The
 * walk gate's WALK_GATE_RETRY counts each 0, which `vfs_stamp_failed` tells
 * the next walk of when the stamp asks the one sequence. */
int vfs_stamp_still(const struct vfs_stamp *st);

/** `vfs_stamp_still` for a look before the hand-off, which it leaves to count
 * the 0 and to tell the next walk. */
int vfs_stamp_holds(const struct vfs_stamp *st);

/* The answer of a step that consumes a walk's answer when the walk's stamp
 * no longer holds, for the system call to let go of all it took and run
 * again from its walk (`CALL_AGAIN` in syscall_fs.c): below every errno and
 * never a call's answer. */
#define VFS_AGAIN (-4095 - 2)

/**
 * Whether the stamp the calling thread consumes, which a call sets in
 * `walk_consume` (process.h) around a backend's open, still holds: 1 with
 * none set. A backend whose open selects its object again, by a name a
 * walk classified, and may sleep before its effects, as a device open
 * reserves a descriptor, checks it after that sleep and before the effects,
 * and answers VFS_AGAIN when it fails, so that no effect lands on a
 * replacement registered meanwhile (`devfs_open`).
 */
int vfs_consume_still(void);

/** `vfs_stamp_still` and the beginning of a change as one step
 * (`vfs_seq_begin_if`): 1 with the change begun, which the caller ends
 * with `vfs_seq_end`, or 0, counted as WALK_GATE_RETRY, with nothing
 * begun. The hand-off of a walk to the change it makes. */
int vfs_stamp_begin(const struct vfs_stamp *st);

/** `vfs_stamp_begin` of a change of `kind`, which `vfs_seq_end_as` ends. */
int vfs_stamp_begin_as(const struct vfs_stamp *st, int kind);

/** Whether the calling thread's last stamp to be asked no longer held, which
 * this clears: its next walk is then a full one, which waits until no change is
 * under way (`vfs_seq_wait`), since a cached one would give a stamp that cannot
 * hold while a change elsewhere lasts, and the call would begin again and
 * again. */
int vfs_stamp_failed(void);

/* The events of the walk gate (`walk_gate`), of which a cached walk
 * (`vfs_resolve_cached`) reaches the second, the third and the last, and a full
 * walk the rest: an attempt begins, with its start taken; a cached walk has
 * taken its start and sequence and not yet walked; it gave up; the walk has
 * looked a name up and not yet used the answer; it found that something it had
 * read has changed and starts again; a call that changes what its walk found
 * has its walk's answer and has not yet taken the locks of its change; such a
 * call found the sequence moved once it had them and starts again; a walk
 * sleeps until no change is under way; ext2 is about to load an inode that no
 * node in memory has, with no node's lock held and its record not yet published
 * (`node_for`); the block cache is about to read a block from its device
 * (`fill_victim`), which a test only counts, since the reader may hold a
 * directory's lock; an open that creates has found its name missing and is
 * about to look for a link there to create through (`open_link_target`); a
 * change reaches the type, which a test only counts: a creation, a removal, a
 * rename, a truncation, a change of attributes, or the publication of a mount
 * or a bind; the walk is about to take a `..`; it has read a symbolic link's
 * absolute target and not yet moved to the root; it has reached its end and not
 * yet made its last check (`walk_end`); and a cached walk has followed a
 * symbolic link and not yet taken the next name (`walk_follow`). */
#define WALK_GATE_FULL     0
#define WALK_GATE_UNLOCKED 1
#define WALK_GATE_MISS     2
#define WALK_GATE_LOOKUP   3
#define WALK_GATE_RESTART  4
#define WALK_GATE_HANDOFF  5
#define WALK_GATE_RETRY    6
#define WALK_GATE_WAIT     7
#define WALK_GATE_LOAD     8
#define WALK_GATE_READ     9
#define WALK_GATE_LINK     10
#define WALK_GATE_EFFECT   11
#define WALK_GATE_DOTDOT   12
#define WALK_GATE_FOLLOW   13
#define WALK_GATE_DONE     14
#define WALK_GATE_CACHED   15
#define WALK_GATE_EVENTS   16

/**
 * Count `event` for the thread the walk gate is armed for, and stop it at
 * the event the gate names, the first time, until the gate is released or
 * a signal comes: a test's way to change the tree at a known point of a
 * walk, through /sys/kernel/debug/vfs/walk_gate (`walk_gate_init`), which
 * root alone may open. Anyone else, and an unarmed gate, returns at once.
 * May sleep, and is called with no spinlock held.
 */
void walk_gate(int event);

/** Whether the walk gate is armed for the calling thread, so that
 * `walk_gate` may sleep. */
int walk_gate_armed(void);

/* The thread the walk gate is armed for, or 0; walkseq.c changes it. */
extern int walk_gate_pid;

/* Whether the walk gate is armed for any thread, which a walk asks at each
 * name before `walk_gate_armed`. */
#define walk_gate_set() (*(volatile const int *)&walk_gate_pid != 0)

/** Whether the walk gate's `fault` is armed for the calling thread, which this
 * disarms: the next hand-back of a type that takes the rest of a path, at its
 * mount's root, is then taken as one that used up nothing, the fault of a type
 * that `walk_rest_back` answers with -EIO. */
int walk_gate_fault(void);

/** Whether the walk gate's `ioerr` is armed for the calling thread, which
 * this disarms: the block cache then takes its next read from the device
 * as one that failed (`fill_victim`), so that a test sees a walk whose
 * lookup's read fails. */
int walk_gate_ioerr(void);

/** Register /sys/kernel/debug/vfs/walk_gate, once debugfs is up. */
void walk_gate_init(void);

#endif /* _WALKSEQ_H_ */
