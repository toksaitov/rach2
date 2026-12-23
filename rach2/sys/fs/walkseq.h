/* The walk sequence: one count of the changes that can change what a path
 * names, which a walk compares to learn whether it raced one, and the counts
 * beside it that tell a walk without the big lock of its own path alone. */
#ifndef _WALKSEQ_H_
#define _WALKSEQ_H_

#include "../lib/kint.h"

/*
 * A change of what a path names is bracketed by `vfs_seq_begin` and
 * `vfs_seq_end`: the mounts' places, flags and views, a change of a name
 * (unlink, rmdir, rename and the name records they update), a process's
 * root or working directory, and a KRFFS relocation. The sequence moves at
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
 * A walk without the big lock asks less, so that a change elsewhere does not
 * send it to the lock: whether a mount has changed, whether the root or the
 * working directory it began at has, and whether a name it came through has
 * (`struct walk_seen`), as Linux's reads `mount_lock`, `fs->seq` and the
 * sequence of each dentry it passes (fs/namei.c in 6.18). The last two have
 * counts of their own (`struct walk_count`), and move this sequence as
 * WALK_COUNTED or WALK_RENAME; every other change is WALK_PLACES and moves
 * the places' sequence too, so that a change nobody has counted sends every
 * such walk to the lock.
 */

/** Begin a change of what a path names. Any context but an interrupt
 * handler; may nest, each with its own `vfs_seq_end`. */
void vfs_seq_begin(void);

/** End the change `vfs_seq_begin` began, on every exit path of it, and
 * wake the waiters of `vfs_seq_wait` when it was the last under way. The
 * end of the thread's last change runs the write-back a file system put off
 * to it (`fs_writeback` in process.h), with the big lock let go, and then
 * may sleep. */
void vfs_seq_end(void);

/* The kinds of change, by what it moves beside the one sequence: */
#define WALK_PLACES 0 /* the places' sequence: a mount, and any change not below */
#define WALK_COUNTED                                                 \
    1 /* nothing: a count of its own tells the walks it concerns     \
       * (`dcache_change_begin`, `vfs_dirs_change`), or none without \
       * the big lock reads what it changes */
#define WALK_RENAME                                              \
    2 /* the renames' sequence, for a path made from a directory \
       * up (`walk_seen_above_still`), and otherwise as WALK_COUNTED */
#define WALK_TABLES                                              \
    3 /* the places' sequence and the tables': an entry of /sys, \
       * a node of /dev or a name made under /dev */

/** `vfs_seq_begin` and `vfs_seq_end`, which are of WALK_PLACES, for a change
 * of `kind`, the same at both. */
void vfs_seq_begin_as(int kind);
void vfs_seq_end_as(int kind);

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
 * A count of the changes of one thing a walk without the big lock reads: it
 * moves at the beginning and at the end of each, and `active` is above zero
 * while one is under way, as `vfs_seq_begin` says of the one sequence. Its
 * writers exclude each other; a reader takes no lock. A count comes round
 * again after 2^31 changes of one thing, which no walk lasts.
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

/* The names a walk without the big lock may come through; one of more goes to
 * the lock. */
#define WALK_SEEN_NAMES 40

/*
 * What a walk without the big lock has read, for it to ask at its end
 * whether all of it still stands (`walk_seen_still`): the sequence of the
 * places, the count of its thread's `fs_struct`, and for each name the
 * chain of the name cache the name is on and that chain's count then
 * (`dcache_seen`). Each was read before what it counts, so when all still
 * stand, everything the walk read held at one moment, that of the check.
 * `seq` is the one sequence for the stamp of the walk's answer, read just
 * before the last check, so that nothing on the path has changed since it.
 */
struct walk_seen {
    uint64_t seq;
    uint64_t places;
    uint64_t renames;             /* the renames' sequence, or one that never stands */
    const struct walk_count *own; /* the `fs_struct`'s, or NULL for none */
    uint32_t own_moves;
    int raced; /* one of them was being changed when the walk came to it */
    uint32_t n;
    struct walk_seen_name {
        uint32_t chain;
        uint32_t moves;
    } names[WALK_SEEN_NAMES];
};

/** Begin `s` for a walk whose root and working directory `own` counts,
 * before either is read, with no name: 1; or 0 for a walk that must go to
 * the lock, with a mount or one of the two changing now or a change of the
 * calling thread's own under way. */
int walk_seen_begin(struct walk_seen *s, const struct walk_count *own);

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
 * A walk under the big lock, and a call that consumes its answer, go again
 * for any change of a name that came while they slept, on their path or not.
 * The changes made without the big lock (`name_change_unlocked` and its like
 * in syscall_fs.c) do not wait for a holder of it, so one thread that renames
 * in a loop could send a mount beside it round for a third of a second. After
 * SEQ_TURNS such losses in a row the changes take the big lock too for
 * SEQ_CROWD_MS, and then only a sleep of the walk lets one in; as a waiter of
 * Linux's rw_semaphore keeps the new takers out once it has waited its time
 * (RWSEM_FLAG_HANDOFF, kernel/locking/rwsem.c in 6.12).
 */
#define SEQ_TURNS    4
#define SEQ_CROWD_MS 20

/** Note that a walk, or a call that consumes one, has gone again for the
 * `times`th time in a row. Any context. */
void vfs_seq_lost(uint32_t times);

/** Whether a change of a name must take the big lock now, for the sake of a
 * walk that lost too often (`vfs_seq_lost`). Takes no lock. */
int vfs_seq_crowded(void);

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
 * A call that changes a name without the big lock has in `path` what its walk
 * read, and in `also` what its second walk or lookup did: its stamp asks of
 * those alone (`walk_seen_still`), so that a change elsewhere does not send
 * it round again.
 */
struct vfs_stamp {
    uint64_t seq;
    int on; /* 0: the walk was not checked, and neither is the stamp */
    struct walk_seen *path;
    struct walk_seen *also;
};

/** Make `st` the stamp of a full walk at `seq`, checked when `on`. */
void vfs_stamp_init(struct vfs_stamp *st, uint64_t seq, int on);

/** Leave `seq` with the calling thread as its last walk's stamp, checked
 * when `on`. */
void vfs_stamp_set(uint64_t seq, int on);

/** The calling thread's last walk's stamp, into `*st`. */
void vfs_stamp_get(struct vfs_stamp *st);

/** Whether nothing has changed what a path names since the stamp `st`, or
 * with `path` set what its own walks read: 1 for a stamp that is not checked.
 * The walk gate's WALK_GATE_RETRY counts each 0, which `vfs_stamp_failed`
 * tells the next walk of when the stamp is of a full walk. */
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
 * this clears: its next walk then takes the big lock, which waits until no
 * change is under way (`vfs_seq_wait`), since one without the lock would
 * give a stamp that cannot hold while a change elsewhere lasts, and the call
 * would begin again and again. */
int vfs_stamp_failed(void);

/* The events of the walk gate (`walk_gate`): the full walk under the big
 * lock begins, with its start and root taken; a walk without the big lock
 * has taken its start and sequence and not yet walked; a walk without the
 * big lock gave up for the full walk; the full walk has looked a name up
 * and not yet used the answer; the full walk is about to take the namespace
 * lock of a mount it moves onto; the full walk found the sequence moved and
 * starts again; a call that changes what its walk found has its walk's
 * answer and has not yet taken the locks of its change; such a call found
 * the sequence moved once it had them and starts again; a walk sleeps until
 * no change is under way; ext2 is about to load an inode that no node in
 * memory has, with no node's lock held and its record not yet published
 * (`node_for`); the block cache is about to read a block from its device
 * (`fill_victim`), which a test only counts, since the reader may hold a
 * directory's lock; a call has let go of its walk's namespace lock and
 * still uses the answer its walk keeps (`vfs_walk_unlock`); an open that
 * creates has found its name missing and is about to look for a link there
 * to create through (`open_link_target`); a change reaches the type,
 * which a test only counts: a creation, a removal, a rename, a truncation,
 * a change of attributes, or the publication of a mount or a bind; the
 * full walk is about to take a `..`; the full walk has read a symbolic
 * link's target and not yet moved to it; the full walk has reached its end
 * and not yet made its last check (`walk_done`); and a walk without the big
 * lock has followed a symbolic link and not yet taken the next name
 * (`cached_link`). */
#define WALK_GATE_FULL     0
#define WALK_GATE_UNLOCKED 1
#define WALK_GATE_MISS     2
#define WALK_GATE_LOOKUP   3
#define WALK_GATE_NSLOCK   4
#define WALK_GATE_RESTART  5
#define WALK_GATE_HANDOFF  6
#define WALK_GATE_RETRY    7
#define WALK_GATE_WAIT     8
#define WALK_GATE_LOAD     9
#define WALK_GATE_READ     10
#define WALK_GATE_KEPT     11
#define WALK_GATE_LINK     12
#define WALK_GATE_EFFECT   13
#define WALK_GATE_DOTDOT   14
#define WALK_GATE_FOLLOW   15
#define WALK_GATE_DONE     16
#define WALK_GATE_CACHED   17
#define WALK_GATE_EVENTS   18

/**
 * Count `event` for the thread the walk gate is armed for, and stop it at
 * the event the gate names, the first time, until the gate is released or
 * a signal comes: a test's way to change the tree at a known point of a
 * walk, through /sys/kernel/debug/vfs/walk_gate (`walk_gate_init`), which
 * root alone may open. Anyone else, and an unarmed gate, returns at once.
 * May sleep; with the big lock held or not, and no spinlock.
 */
void walk_gate(int event);

/** Whether the walk gate is armed for the calling thread, so that
 * `walk_gate` may sleep. */
int walk_gate_armed(void);

/** Whether the walk gate's `fault` is armed for the calling thread, which
 * this disarms: the next hand-back of a type that takes the rest of a path,
 * at its mount's root, is then taken as one that used up nothing, the fault
 * of a type that `resolve_full` answers with -EIO. */
int walk_gate_fault(void);

/** Whether the walk gate's `ioerr` is armed for the calling thread, which
 * this disarms: the block cache then takes its next read from the device
 * as one that failed (`fill_victim`), so that a test sees a walk whose
 * lookup's read fails. */
int walk_gate_ioerr(void);

/** Register /sys/kernel/debug/vfs/walk_gate, once debugfs is up. */
void walk_gate_init(void);

#endif /* _WALKSEQ_H_ */
