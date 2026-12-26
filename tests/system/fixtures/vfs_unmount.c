/**
 * vfs_unmount: the unmount functions of rach2/sys/fs/vfs.c, compiled whole
 * with substitutes for the calls they make, and checked in 49 checks, for
 * the vfs-unmount case of tests/run usbdisk.
 *
 * Preparation copies the functions into unmount.inc. The substitutes for the
 * file system, the block cache and the scheduler count what the path does,
 * so that a case can check which mounts it releases and that nothing is
 * written to a device that is gone. The model is a root, a mount at /mnt/a
 * whose device is gone, a mount at /mnt/a/b below it, and a spare. The cases
 * also check that a caller with a root of its own names the target from that
 * root, and that a target named as a directory, by a path that ends in one,
 * must reach a directory, the node of the one walk being the node checked.
 * The pages in memory of a mount's files are ended (`filemap_unmount`) only
 * for a mount that is no bind, once nothing holds it and its operations
 * have drained, and before its file system is synced, and a bind's unmount
 * leaves them to its base. The failure cases check that a failed sync, an
 * earlier failed write, and a writeback or a flush that fails after the
 * preparation each let the unmount complete, as Linux's does, with no
 * preparation or writeback after the failure, the preparation put back after
 * it, and the device's buffers dropped. The cases of a volume that copies in
 * another namespace kept check that the unmount ends it itself, once the
 * flusher has left it, and waits for another thread that is ending it or its
 * last copy. Those of a sync that waits for a server check that an unmount
 * that would end the file system gives up on it, and that one that a bind
 * outlives passes it by. The USB disk rows test the same path with a real
 * device.
 */
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VFS_FREE                 0
#define VFS_ACTIVE               2
#define VFS_UNMOUNTING           3
#define VFS_COVERED_PATH_MAX     256
#define BLOCK_GONE               1
#define BLOCK_WRITE_FAILED       2
#define KLOG_INFO                0
#define KLOG_WARN                1
#define k_strlen                 strlen
#define k_memcpy                 memcpy
/* This model's permanent entries, the root and two others; the kernel has
 * more, and the rows need the three slots after them for mounts. */
#define VFS_PERMANENT            3
/* The flags of an unmount's walk, as vfs.c and vfs.h define them. */
#define VFS_WALK_GONE            0x100
#define VFS_WALK_MOUNT           0x20
#define VFS_WALK_COVER           0x40
#define VFS_WALK_NOFOLLOW        0x4
#define VFS_UMOUNT_DIR           1
#define VFS_UMOUNT_NOFOLLOW      2
#define VFS_UMOUNT_FORCE         4
#define LOG_PATH_MAX             96
#define kmalloc                  malloc
#define kfree                    free
#define rcu_dereference(type, p) (p) /* one thread: a plain read (lib/rcu.h) */
#define rcu_read_lock()          ((void)0)
#define rcu_read_unlock()        ((void)0)
#define TICK_HZ                  250

/* The parts of the kernel's structures that the unmount path reads. */
struct block_device {
    int flags, backing_flags;
};
typedef struct block_device block_device_t;
struct vfs_mount;
struct walk_record;
struct fd_kept;
struct vfs_ops {
    int (*sync)(struct vfs_mount *);
    int (*prepare_unmount)(struct vfs_mount *);
    void (*umount_begin)(struct vfs_mount *);
    void (*abort_unmount)(struct vfs_mount *);
    void (*put)(struct vfs_mount *, void *);
    void (*unmount)(struct vfs_mount *);
};
struct vfs_type {
    struct vfs_ops *ops;
};
/* The counts of opens, which no case makes. */
struct vfs_visits {
    uint32_t opens, releases;
};
struct vfs_mount {
    struct block_device *dev;
    struct vfs_type *type;
    struct vfs_mount *parent;
    void *root, *covered;
    const char *covered_path, *source;
    int state, inprogress, draining, claim;
    uint32_t own_visits; /* of `inprogress`, the kernel's own */
    uint32_t refs, drain_since;
    int on_parent;                        /* it counts on its parent */
    int loose;                            /* it has left the view and does not keep its parent */
    struct vfs_mount *children, *sibling; /* those on it, for the cases of loose ones */
    struct vfs_mount *off_next, *off_from;
    void *off_node;
    int locked;      /* the caller may not take it off */
    int outwaited;   /* an unmount waits for its operations no more */
    uint32_t asking; /* of `inprogress`, the syncs that wait for a server */
    unsigned int shut;
    int hidden; /* 1 out of the caller's view, 2 out of every view */
    int goes;   /* a copy in another namespace that an unmount takes along */
    uint32_t seq, taken_by;
    struct vfs_mount *bind_of;
    void *bind_pin;
};
struct vfs_ref {
    struct vfs_mount *mnt;
    void *node;
};
struct vfs_stat {
    uint32_t mode;
};
#define VFS_IS_DIR(mode) (((mode) & 0170000u) == 0040000u)
struct fs_struct {
    struct vfs_mount *root_mnt;
    void *root_node;
};
struct process {
    struct fs_struct *fs;
    uint64_t wakeup_tick;
};
static struct vfs_mount records[6], *mounts[6];
static struct vfs_mount *root_record = &records[0]; /* the machine's root */
static struct block_device disks[6];
static int mount_slots = 6;
static int lookup_error, resolve_calls, syncs, prepares, flushes, invalidates;
static int puts_count, releases, claims, locks, waits, sync_error, failures;
static int writeback_error, flush_error, aborts, warnings, dirty_left;
static struct fs_struct caller_fs;
static struct process caller = {&caller_fs, 0};
static struct process *current_proc = &caller;
static const char *root_path; /* the path of the caller's root, when it has one */
static int root_holds, ref_releases;
static uint32_t node_mode; /* the mode the node a walk finds has */
static int getattrs;
static int file_node;   /* a node that is no mount's root */
static void *walk_node; /* the node a walk finds, or NULL for the mount's root */

/** The flags of the device under `d`. */
static unsigned block_flags(struct block_device *d)
{
    return d->backing_flags;
}
/** Count a warning the unmount logs; the text is not read. */
static void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)subsystem;
    (void)format;
    if (level == KLOG_WARN)
        warnings++;
}

/** Count a file system sync; `sync_error` is its result. */
static int sync_mount(struct vfs_mount *m)
{
    (void)m;
    syncs++;
    return sync_error;
}
/** Count a file system's preparation for unmount. */
static int prepare(struct vfs_mount *m)
{
    (void)m;
    prepares++;
    return 0;
}
/** Count a node released. */
static void put(struct vfs_mount *m, void *node)
{
    (void)m;
    (void)node;
    puts_count++;
}
/** Count a file system released. */
static void unmount_fs(struct vfs_mount *m)
{
    (void)m;
    releases++;
}
/** Count the preparation put back (`abort_unmount`). */
static void abort_prepare(struct vfs_mount *m)
{
    (void)m;
    aborts++;
}

/* The forced unmounts begun. */
static int begins;

/** Count a forced unmount's begin. */
static void begin_unmount(struct vfs_mount *m)
{
    (void)m;
    begins++;
}

static struct vfs_ops ops = {sync_mount, prepare, begin_unmount, abort_prepare, put, unmount_fs};
static struct vfs_type type = {&ops};
/* A type that waits for no server, whose end an unmount may wait for. */
static struct vfs_ops plain_ops = {sync_mount, prepare, NULL, abort_prepare, put, unmount_fs};
static struct vfs_type plain_type = {&plain_ops};

/* What the walk gives of a descriptor link, as vfs.c's. */
struct fd_walk {
    char *path;
    struct fd_kept *kept;
};
/**
 * The walk to `path`, which always reaches the mount at /mnt/a, at the node
 * in `walk_node` or at its root, and returns `lookup_error`. Each call is
 * counted, so that a case can check that no second walk follows an EIO.
 * The model has no proc descriptor links.
 */
static int resolve_fd_path(const struct vfs_ref *start, const char *path, int flags,
                           struct vfs_ref *ref, struct walk_record *record, struct fd_walk *fw)
{
    fw->kept = NULL;
    (void)start;
    (void)path;
    (void)flags;
    (void)record;
    resolve_calls++;
    ref->mnt = &records[3];
    ref->node = walk_node ? walk_node : records[3].root;
    return lookup_error;
}
/** The model keeps no descriptor copy. */
static void fd_unkeep(struct fd_kept *kept)
{
    (void)kept;
}
/** Count a reference released; one with no mount holds nothing. */
static void vfs_ref_release(struct vfs_ref *r)
{
    ref_releases += r->mnt != NULL;
}
/** The attributes of `node`: the mode in `node_mode`, a directory unless a
 * case sets another, or EIO when the device of `m` is gone. Counted. */
static int vfs_getattr(struct vfs_mount *m, void *node, struct vfs_stat *st)
{
    (void)node;
    getattrs++;
    if (m->dev->flags & BLOCK_GONE) {
        return -EIO;
    }
    st->mode = node_mode;
    return 0;
}
static uint32_t mount_count_add(uint32_t *count, int delta);
static void k_barrier(void);
/** Count an operation on `m`. */
static void mount_visit(struct vfs_mount *m)
{
    m->inprogress++;
}
/** Entering a mount always succeeds. */
static int vfs_enter(struct vfs_mount *m)
{
    mount_visit(m);
    return 0;
}
/** End an operation on `m`. */
static void vfs_leave(struct vfs_mount *m)
{
    m->inprogress--;
}
/** Give the caller's root in `r`, and count the hold on it. */
static int vfs_root_take(struct vfs_ref *r)
{
    r->mnt = caller_fs.root_mnt;
    r->node = caller_fs.root_node;
    root_holds++;
    return 0;
}
/** The path of the caller's root, `root_path`; the path asks for no other
 * node, and the fixture aborts if it does. */
static int vfs_node_path(struct vfs_mount *m, void *node, char *out, uint32_t cap)
{
    (void)m;
    if (node != caller_fs.root_node || strlen(root_path) + 1 > cap)
        abort();
    strcpy(out, root_path);
    return 0;
}
/** Give back a hold on `node` of `m`. */
static void node_put(struct vfs_mount *m, void *node)
{
    put(m, node);
}

/* The lock of the mounts' tree, which is taken once at a time. */
static int tree_held;

/** Take the tree lock. */
static void vfs_tree_lock(void)
{
    if (tree_held++)
        abort();
}
/** Give the tree lock back. */
static void vfs_tree_unlock(void)
{
    if (--tree_held)
        abort();
}
/* No place of a mount waits for memory after a rename. */
static int vfs_places_owed;

/** A failure: no mount has a place to be told (`vfs_places_owed`). */
static struct vfs_mount *place_owed_take(void)
{
    abort();
}
/** A failure, as `place_owed_take`. */
static void vfs_places_follow(struct vfs_mount *base)
{
    (void)base;
    abort();
}
/** Every type here has pages of files. */
static int type_in_memory(const struct vfs_type *t)
{
    (void)t;
    return 0;
}
/** No bind keeps its root's directory by a pin. */
static void vfs_unpin(struct vfs_mount *m, void *token)
{
    (void)m;
    if (token)
        abort();
}
/** No unmount leaves a volume to be written after it. */
static struct vfs_mount *volume_to_write(uint32_t nr)
{
    (void)nr;
    return NULL;
}
/** Nothing writes such a volume (`volume_to_write`). */
static int mount_write(struct vfs_mount *m)
{
    (void)m;
    abort();
}
/** Count the namespace lock taken. */
static void vfs_ns_lock(struct vfs_mount *m)
{
    (void)m;
    locks++;
}
/** Count the namespace lock released. */
static void vfs_ns_unlock(struct vfs_mount *m)
{
    (void)m;
    locks--;
}
/* The tick, and for how many waits the operation on the volume stays. */
static uint64_t kernel_ticks;
static int op_stays;

/* A file that a process opens on the mount during a wait, 1 before that, and
 * closes, without the tree lock, right before the look for users. */
static int file_passes;

struct drain_wait;
static struct vfs_mount *waited_for(const struct drain_wait *w);
static int unmounts_wq;

/** A wait for the mount of the `struct drain_wait` at `arg`: without the tree
 * lock and not for nothing, or the fixture aborts. It is counted. On
 * `unmounts_wq` another thread ends that mount meanwhile, and lets its base go
 * when it is a bind and its parent when it is a loose mount there; on the other
 * queue the operations on it end, or while `op_stays` two seconds go by. */
static void wq_wait_event_nointr(int *q, int (*ready)(void *), void *arg)
{
    struct vfs_mount *m = waited_for(arg);

    if (tree_held || ready(arg))
        abort();
    waits++;
    if (q == &unmounts_wq) {
        m->state = VFS_FREE;
        if (m->bind_of)
            m->bind_of->refs--;
        m->bind_of = NULL;
        if (m->loose) {
            m->parent->children = NULL;
            m->parent->refs--;
        }
    } else if (op_stays) {
        kernel_ticks += 2 * TICK_HZ;
        op_stays--;
        if (file_passes == 1) {
            m->refs++;
            file_passes = 2;
        }
    } else {
        m->inprogress = 0;
        m->own_visits = 0;
    }
    if (!ready(arg))
        abort();
}
/** The block cache's writeback of `d`, which `writeback_error` fails. */
static int bcache_sync(struct block_device *d)
{
    (void)d;
    return writeback_error;
}
/** Count a device flush, which records a failure itself (`bcache_flush`);
 * `flush_error` is its result. */
static int bcache_flush(struct block_device *d)
{
    (void)d;
    flushes++;
    return flush_error;
}
/** Count the block cache of a device dropped, `dirty_left` dirty buffers
 * among its buffers, and clear its failed-write mark. */
static int bcache_drop(struct block_device *d)
{
    d->flags &= ~BLOCK_WRITE_FAILED;
    invalidates++;
    return dirty_left;
}
/** Free the mount record `m`, which shows no other mount's file system from
 * then on. */
static void mount_release(struct vfs_mount *m)
{
    m->state = 0;
    m->bind_of = NULL;
}

/** Drop the inotify watches on the files of `m`; there are none. */
static void inotify_unmount(struct vfs_mount *m)
{
    (void)m;
}

/** Drop the page cache's copies of the files of `m`; there are none. */
static void filecache_forget_mount(const struct vfs_mount *m)
{
    (void)m;
}

/** Forget the name cache's entries of `m`; the fixture keeps none. */
static void dcache_forget_mount(struct vfs_mount *m)
{
    (void)m;
}

/* The calls of `filemap_unmount`, the mount of the last, and whether each
 * came as it must: on a mount that is no bind, unmounting, drained, held by
 * nothing, with no namespace lock held and before any sync of this case. */
static int fm_unmounts, fm_misplaced;
static struct vfs_mount *fm_last;

/** Count the end of the pages in memory of the files of `m`, and whether
 * it came in its place in the unmount. */
static void filemap_unmount(struct vfs_mount *m)
{
    if (m->refs != 0 || m->bind_of || m->state != VFS_UNMOUNTING || m->inprogress != 0 ||
        locks != 0 || syncs != 0 || prepares != 0)
        fm_misplaced++;
    fm_unmounts++;
    fm_last = m;
}

/* The calls of `devfs_window_release`, and those out of place: each comes once
 * the mount has given up its device, and before it leaves its slot. */
static int window_frees, window_misplaced;

/** Count the window `d` given back with its claim `claim`. */
static void devfs_window_release(struct block_device *d, int claim)
{
    const struct vfs_mount *m = &records[d - disks];

    if (m->state != VFS_UNMOUNTING || m->dev)
        window_misplaced++;
    claims += claim;
    window_frees++;
}

/** Whether the caller's mount namespace sees `m`. */
static int vfs_mount_seen(const struct vfs_mount *m)
{
    return m->hidden == 0;
}
/** Whether no mount namespace sees `m`. */
static int vfs_mount_unseen(const struct vfs_mount *m)
{
    return m->hidden == 2;
}
/** Take `m` from every view. */
static void vfs_mount_unsee(struct vfs_mount *m)
{
    m->hidden = 2;
}
/** The mount whose file system `m` shows. */
static struct vfs_mount *mount_base(struct vfs_mount *m)
{
    return m->bind_of ? m->bind_of : m;
}
/** The same for a reader. */
static const struct vfs_mount *vfs_mount_base(const struct vfs_mount *m)
{
    return m->bind_of ? m->bind_of : m;
}
/** The record in the slot `i`, or NULL. */
static struct vfs_mount *mount_slot(int i)
{
    return i < 0 || i >= mount_slots ? NULL : mounts[i];
}
/** The slot of `m`, or -1. */
static int vfs_mount_index(const struct vfs_mount *m)
{
    return m->state == VFS_FREE ? -1 : (int)(m - records);
}
/** No unmount here has to keep others off a copy, since one thread runs, and no
 * operation is on one. */
static struct vfs_mount *vfs_copies_shut(const struct vfs_mount *m)
{
    (void)m;
    return NULL;
}
/** Nothing was shut (`vfs_copies_shut`). */
static void vfs_copies_open(void)
{}

/** Whether something uses `m` beside the bind or the mount on it that the last
 * record is, which no view has. */
static int vfs_umount_busy(const struct vfs_mount *m, int spread)
{
    (void)spread;
    if (file_passes == 2) {
        records[m - records].refs--;
        file_passes = 0;
    }
    return m->refs > (uint32_t)(records[5].bind_of == m) + (m->children != NULL);
}

/* The mount marked as going. */
static struct vfs_mount *marked;

/** Mark `m` as going. */
static void vfs_umount_mark(struct vfs_mount *m)
{
    marked = m;
}

/* What comes to the volume the moment it has left the view: the flusher, a sync
 * that waits for a server, or another thread that ends the mount `ended`; or
 * none of them. */
static int flusher_comes, sync_comes;
static struct vfs_mount *ended;

/** Take the marked mount and its copies that go from view; none of them comes
 * off its parent before its own end. */
static struct vfs_mount *vfs_umount_take(void)
{
    int i;

    vfs_mount_unsee(marked);
    for (i = 0; i < mount_slots; i++) {
        if (records[i].goes && records[i].bind_of == marked)
            vfs_mount_unsee(&records[i]);
    }
    marked->inprogress += flusher_comes;
    marked->own_visits += (uint32_t)(flusher_comes && !op_stays);
    marked->inprogress += sync_comes;
    marked->own_visits += (uint32_t)sync_comes;
    marked->asking += (uint32_t)sync_comes;
    return NULL;
}

/** Begin a forced unmount as the type does. */
static void vfs_umount_begin(struct vfs_mount *m)
{
    m->type->ops->umount_begin(m);
}

/** Begin a change of what paths name, of which no walk here asks. */
static void vfs_seq_begin(void)
{}
/** End such a change. */
static void vfs_seq_end(void)
{}

/** Take `m`, the first of the mounts on its parent, off it; the unmount puts a
 * mount nowhere else. */
static void mount_attach(struct vfs_mount *m, struct vfs_mount *parent, void *covered)
{
    if (parent || covered || m->parent->children != m)
        abort();
    m->parent->children = m->sibling;
    m->parent = NULL;
    m->covered = NULL;
}

/** Put one of a mount's references, which vfs.c counts for each processor;
 * the fixture has one thread. Whether it was the last. */
static int vfs_mount_put(struct vfs_mount *m)
{
    return --m->refs == 0;
}

/** The references on `m`, a count of the model's record. */
static uint32_t vfs_mount_refs(const struct vfs_mount *m)
{
    return m->refs;
}

/** The sum of the opens or the releases of `m`: no case opens a file. */
static uint32_t lines_sum(const struct vfs_mount *m, size_t at)
{
    (void)m;
    (void)at;
    return 0;
}

/** Store `value` at `*p` and return what was there, as the kernel's full
 * barrier exchange does for one thread. */
static unsigned int arch_atomic_xchg(volatile unsigned int *p, unsigned int value)
{
    unsigned int old = *p;

    *p = value;
    return old;
}

/* The walk sequence, which an unmount moves, and the changes under way. */
static uint32_t tree_seq;
static uint32_t tree_changes;

/** Note a change of what a path names. */
static void vfs_mounts_changed(void)
{
    tree_seq++;
}

/* A walk's stamp, as walkseq.h has it. */
struct vfs_stamp {
    uint64_t seq;
    int on;
};

/** The last walk's stamp, which the fixture's walks leave unchecked. */
static void vfs_stamp_get(struct vfs_stamp *st)
{
    st->seq = tree_seq;
    st->on = 0;
}

/** Whether nothing has changed since `st`; a stamp that is not checked
 * holds. */
static int vfs_stamp_still(const struct vfs_stamp *st)
{
    return !st->on || (tree_changes == 0 && st->seq == tree_seq);
}

/** Whether the walk of `st` still leads to `m`. */
static int mount_still(const struct vfs_stamp *st, const struct vfs_mount *m)
{
    return m->state == VFS_ACTIVE || vfs_stamp_still(st);
}

/** No walk here is lost to a change. */
static void walk_lost(int *lost)
{
    (void)lost;
    abort();
}

/* The count of unmounts draining. */
static uint32_t unmounts_draining;

/* The unmounts that wait for a mount's operations, and their queue. */
static uint32_t drain_waiters[2];
static int drain_wq;

/** The place of the waits for `m` in `drain_waiters`: one for all here. */
static uint32_t drain_slot(const struct vfs_mount *m)
{
    (void)m;
    return 1;
}

/** The operations in flight on `m`, a count of the model's record. */
static uint32_t vfs_mount_visits(const struct vfs_mount *m)
{
    return (uint32_t)m->inprogress;
}

/** Add `delta` to the count at `count`; the fixture has one thread. */
static uint32_t mount_count_add(uint32_t *count, int delta)
{
    return *count += (uint32_t)delta;
}

/** The kernel's barrier; the fixture has one thread. */
static void k_barrier(void)
{}

/** Wake the waiters on `q`; the fixture has none. */
static void wq_wake_all(int *q)
{
    (void)q;
}

/* The number of the last unmount, and the mounts with `outwaited` set. */
static uint32_t unmount_number;
static uint32_t mounts_outwaited;

static int unmount_mount(struct vfs_mount *m, uint32_t nr);
static int reap_pass(void);

/** The lazy unmounts' last step: one pass, which waits for nobody. The other
 * thread of a case has begun by the first to end `ended`, and before a volume
 * it has ended the copy of it. */
static void reap_after_walks(void)
{
    if (ended == &records[4]) {
        mount_release(&records[5]);
        records[4].refs = 0;
    }
    if (ended)
        ended->state = VFS_UNMOUNTING;
    ended = NULL;
    (void)reap_pass();
}

#include "unmount.inc"

/** The mount that `w` waits for: marked as draining, unless its unmount has
 * ended the wait for operations or another thread carries it out. */
static struct vfs_mount *waited_for(const struct drain_wait *w)
{
    struct vfs_mount *m = mount_slot(w->slot);

    if (m != w->on || (!m->draining && !vfs_mount_unseen(m)))
        abort();
    return m;
}

/**
 * Reset the model: the root, /mnt/a whose device is gone and which a walk
 * cannot read past (EIO), its live child /mnt/a/b, a spare record for deeper
 * trees, and every count at 0.
 */
static void setup(void)
{
    int i;
    memset(records, 0, sizeof(records));
    memset(disks, 0, sizeof(disks));
    for (i = 0; i < 6; i++) {
        mounts[i] = &records[i];
        records[i].dev = &disks[i];
        records[i].type = &type;
        records[i].root = &records[i];
        records[i].parent = i ? &records[0] : NULL;
        records[i].on_parent = i != 0;
        records[i].covered = i ? &records[0] : NULL;
        records[i].covered_path = "/unused";
        records[i].state = VFS_ACTIVE;
        records[i].claim = 1;
        records[i].seq = (uint32_t)i + 1;
    }
    records[3].parent = &records[0];
    records[3].covered_path = "/mnt/a";
    records[3].refs = 1;
    records[4].parent = &records[3];
    records[4].covered_path = "/mnt/a/b";
    disks[3].flags = BLOCK_GONE;
    records[0].refs = 1;
    lookup_error = -EIO;
    resolve_calls = syncs = prepares = flushes = invalidates = 0;
    puts_count = releases = claims = locks = waits = sync_error = 0;
    writeback_error = flush_error = aborts = warnings = dirty_left = 0;
    memset(&caller_fs, 0, sizeof(caller_fs));
    root_path = NULL;
    root_holds = ref_releases = 0;
    node_mode = 0040755;
    getattrs = 0;
    walk_node = NULL;
    fm_unmounts = fm_misplaced = 0;
    fm_last = NULL;
    window_frees = window_misplaced = 0;
    begins = 0;
    flusher_comes = sync_comes = 0;
    op_stays = 0;
    mounts_outwaited = 0;
    file_passes = 0;
    kernel_ticks = 1; /* an unmount's drain begins there */
    ended = NULL;
}

/** Count a failed case, `name`, and report it. */
static void check(int condition, const char *name)
{
    if (!condition) {
        fprintf(stderr, "vfs-unmount: failed: %s\n", name);
        failures++;
    }
}

/** The cases of a busy and a live child below a mount whose device has
 * gone, and of that mount's own unmount after them. */
static void child_cases(void)
{
    setup();
    records[4].refs = 1;
    check(vfs_do_umount("/mnt/a/b", 0) == -EBUSY, "child description remains busy");
    check(records[4].state == VFS_ACTIVE && !syncs && !claims && !fm_unmounts,
          "busy child stays intact, its files' pages untouched");
    records[4].refs = 0;
    records[4].inprogress = 1;
    check(vfs_do_umount("/mnt/a/b", 0) == 0, "live child below removed parent unmounts");
    check(records[3].refs == 0 && !records[4].state && claims == 1 && puts_count == 2 &&
              releases == 1 && invalidates == 1 && !locks && waits == 1,
          "child releases its claim, nodes and parent after draining");
    check(syncs == 1 && prepares == 1 && flushes == 1 && resolve_calls == 2,
          "live child flushes without another ancestor lookup");
    check(fm_unmounts == 1 && fm_last == &records[4] && !fm_misplaced,
          "live child ends its files' pages once nothing holds it, before its sync");
    check(window_frees == 1 && !window_misplaced,
          "live child gives its window back once its device is free, before it leaves its slot");
    lookup_error = 0;
    check(vfs_do_umount("/mnt/a", 0) == 0 && records[0].refs == 0 && claims == 2 && syncs == 1 &&
              flushes == 1,
          "removed parent releases without writes");
}

/** An operation that stays longer than an unmount waits for one of a program:
 * a program's keeps the mount, and the kernel's own is waited for. */
static void lasting_cases(void)
{
    setup();
    records[4].inprogress = 1;
    op_stays = 1;
    check(vfs_do_umount("/mnt/a/b", 0) == -EBUSY && records[4].state == VFS_ACTIVE && !syncs &&
              !claims && waits == 1 && !locks,
          "an operation of a program that lasts two seconds keeps the mount as it is");
    waits = 0;
    op_stays = 2;
    records[4].own_visits = 1;
    check(vfs_do_umount("/mnt/a/b", 0) == 0 && !records[4].state && syncs == 1 && waits == 3 &&
              !locks,
          "one of the kernel's own that lasts four seconds is waited for");
}

/** Unmount `m`, found in the hold of the tree lock that the unmount gives
 * back, with nothing reaped after it. */
static int unmount_one(struct vfs_mount *m)
{
    vfs_tree_lock();
    return unmount_mount(m, 1);
}

/** The cases of a bind's unmount, held and not. */
static void bind_cases(void)
{
    setup();
    records[5].bind_of = &records[4];
    records[5].covered_path = "/mnt/bind";
    records[4].refs = 1;
    records[5].refs = 1;
    check(unmount_one(&records[5]) == -EBUSY && records[5].state == VFS_ACTIVE &&
              records[4].refs == 1 && !fm_unmounts,
          "a held bind stays mounted, its base's files' pages untouched");
    records[5].refs = 0;
    check(vfs_do_umount("/mnt/a/b", VFS_UMOUNT_FORCE) == 0 && records[4].state == VFS_ACTIVE &&
              records[4].hidden == 2 && begins == 1 && !syncs && !fm_unmounts && !waits,
          "a base with a bind leaves the view, and its file system stays for the bind");
    check(unmount_one(&records[5]) == 0 && !records[5].state && records[4].refs == 0 &&
              records[4].state == VFS_ACTIVE && !fm_unmounts && !syncs,
          "a bind's unmount lets its base go and leaves the base's files' pages to the base");
}

/** Make the last record a copy of the live child in another namespace, which an
 * unmount of the child takes along. */
static void setup_copy(void)
{
    setup();
    records[5].bind_of = &records[4];
    records[5].covered_path = "/mnt/a/b";
    records[5].hidden = 1;
    records[5].goes = 1;
    records[4].refs = 1;
}

/** The cases of a volume that a program's operation outlasts the unmount of,
 * and whose end is that of the operation. */
static void outlast_cases(void)
{
    setup_copy();
    flusher_comes = op_stays = 1;
    check(vfs_do_umount("/mnt/a/b", 0) == 0 && records[4].state == VFS_ACTIVE && !syncs &&
              waits == 1 && records[4].inprogress == 1 && records[4].outwaited &&
              mounts_outwaited == 1,
          "an unmount leaves after a second a volume that a program's operation is still on");
    records[4].inprogress = 0;
    reap_after_walks();
    check(!records[4].state && syncs == 1 && !mounts_outwaited,
          "and the volume is written and ended once that operation has left it");
}

/** The cases of a volume that a copy kept, whose unmount returns once it is
 * written and ended, whoever is on it by then. */
static void volume_cases(void)
{
    setup_copy();
    check(vfs_do_umount("/mnt/a/b", 0) == 0 && !records[4].state && !records[5].state &&
              syncs == 1 && claims == 1 && !waits,
          "an unmount ends the copy and then the volume");
    setup_copy();
    flusher_comes = 1;
    check(vfs_do_umount("/mnt/a/b", 0) == 0 && !records[4].state && syncs == 1 && waits == 1 &&
              !records[4].inprogress,
          "an unmount waits for the flusher that came since, and ends the volume itself");
    setup_copy();
    ended = &records[4];
    check(vfs_do_umount("/mnt/a/b", 0) == 0 && !records[4].state && !syncs && waits == 1,
          "an unmount waits for another thread that ends the volume, and writes nothing itself");
    setup_copy();
    ended = &records[5];
    check(vfs_do_umount("/mnt/a/b", 0) == 0 && !records[4].state && !records[5].state &&
              syncs == 1 && waits == 1,
          "an unmount waits for another thread that ends the last copy, then ends the volume");
    setup_copy();
    records[4].refs = 2;
    check(vfs_do_umount("/mnt/a/b", 0) == -EBUSY && records[4].state == VFS_ACTIVE && !waits,
          "a volume that a file keeps refuses the unmount");
}

/** The live child is the file system of a server, and a sync on it waits for an
 * answer; with `bind` the last record shows it too, in view. */
static void setup_asking(int bind)
{
    setup();
    records[4].inprogress = 1;
    records[4].own_visits = records[4].asking = 1;
    if (bind) {
        records[5].bind_of = &records[4];
        records[5].covered_path = "/mnt/bind";
        records[4].refs = 1;
    }
}

/** The cases of an unmount beside a sync that waits for a server. */
static void asking_cases(void)
{
    setup_asking(0);
    op_stays = 1;
    check(vfs_do_umount("/mnt/a/b", 0) == -EBUSY && records[4].state == VFS_ACTIVE &&
              !records[4].hidden && !syncs && waits == 1,
          "a sync that waits for a server keeps after two seconds the only mount");
    setup_asking(0);
    op_stays = file_passes = 1;
    check(vfs_do_umount("/mnt/a/b", 0) == -EBUSY && records[4].state == VFS_ACTIVE &&
              !records[4].refs && !file_passes && !syncs && !releases,
          "also when a file that kept the file system closes as the unmount decides");
    setup_asking(1);
    check(vfs_do_umount("/mnt/a/b", 0) == 0 && records[4].state == VFS_ACTIVE &&
              records[4].hidden == 2 && !syncs && !waits,
          "an unmount passes by such a sync when a bind keeps the file system");
    op_stays = 1;
    check(unmount_one(&records[5]) == -EBUSY && records[5].state == VFS_ACTIVE &&
              !records[5].hidden && waits == 1,
          "the last bind's unmount waits for it, and gives up after two seconds");
    setup_copy();
    sync_comes = op_stays = 1;
    check(vfs_do_umount("/mnt/a/b", 0) == 0 && !records[4].state && syncs == 1 && waits == 2,
          "a sync that comes once the volume has left the view is waited for to its end");
    setup_asking(1);
    records[4].inprogress = 2;
    op_stays = 1;
    check(vfs_do_umount("/mnt/a/b", 0) == -EBUSY && !records[4].hidden && waits == 1,
          "a program's operation beside such a sync keeps the mount");
}

/** Make the last record a mount that has left the view on the live child, in
 * use by a file. */
static void setup_loose(void)
{
    setup();
    records[5].type = &plain_type;
    records[5].parent = &records[4];
    records[5].covered = &file_node;
    records[5].hidden = 2;
    records[5].loose = 1;
    records[5].refs = 1;
    records[4].children = &records[5];
    records[4].refs = 1;
}

/** The cases of a volume with a mount on it that has left the view, which does
 * not keep it. */
static void loose_cases(void)
{
    setup_loose();
    check(vfs_do_umount("/mnt/a/b", 0) == 0 && !records[4].state && syncs == 1 && claims == 1 &&
              !waits,
          "an unmount ends a volume whose only mount has left the view");
    check(records[5].state == VFS_ACTIVE && !records[5].parent && !records[5].covered &&
              !records[5].on_parent && records[5].refs == 1 && !records[5].inprogress &&
              puts_count == 3,
          "that mount stays with its file, on nothing, and its directory is let go of");
    setup_loose();
    records[5].state = VFS_UNMOUNTING;
    check(vfs_do_umount("/mnt/a/b", 0) == 0 && !records[4].state && !records[5].state &&
              syncs == 1 && waits == 1,
          "an unmount waits for another thread that ends such a mount, then ends the volume");
    setup_loose();
    records[5].loose = 0;
    check(vfs_do_umount("/mnt/a/b", 0) == 0 && records[4].state == VFS_ACTIVE &&
              records[4].hidden == 2 && records[5].parent == &records[4] && !syncs && !waits,
          "a mount that a pivot hid on the volume keeps it, out of view");
}

/** The cases of an unmount whose sync failed, or whose device's earlier
 * write did, which completes, as Linux's does, with no preparation or
 * writeback after the failure, the device's buffers dropped and one
 * warning. */
static void failure_cases(void)
{
    setup();
    sync_error = -EIO;
    dirty_left = 2;
    check(vfs_do_umount("/mnt/a/b", 0) == 0 && records[3].refs == 0 && claims == 1 &&
              !records[4].state && !locks && releases == 1,
          "a failed sync does not keep the mount");
    check(syncs == 1 && !prepares && flushes == 1 && !aborts && invalidates == 1 && warnings == 1,
          "a failed sync skips the preparation and the writeback, flushes and drops the buffers");
    setup();
    disks[4].flags = BLOCK_WRITE_FAILED;
    check(vfs_do_umount("/mnt/a/b", 0) == 0 && !records[4].state && syncs == 1 && !prepares &&
              flushes == 1 && invalidates == 1 && warnings == 1 && !disks[4].flags,
          "a device whose earlier write failed is unmounted without the preparation");
}

/** The cases of an unmount whose writeback or flush fails after the
 * preparation, which the type puts back before the unmount completes, and of
 * one whose writes all succeed, which logs nothing. */
static void prepared_failure_cases(void)
{
    setup();
    writeback_error = -EIO;
    check(vfs_do_umount("/mnt/a/b", 0) == 0 && !records[4].state && prepares == 1 && aborts == 1 &&
              flushes == 1 && invalidates == 1 && warnings == 1,
          "a writeback failed after the preparation puts it back and unmounts");
    setup();
    flush_error = -EIO;
    check(vfs_do_umount("/mnt/a/b", 0) == 0 && !records[4].state && prepares == 1 && aborts == 1 &&
              invalidates == 1 && warnings == 1,
          "a flush failed after the preparation puts it back and unmounts");
    setup();
    check(vfs_do_umount("/mnt/a/b", 0) == 0 && !aborts && !warnings,
          "an unmount that writes everything logs no warning");
}

/** Run the cases; 0 when all pass, 1 otherwise. */
int main(void)
{
    child_cases();
    lasting_cases();
    setup();
    disks[4].backing_flags = BLOCK_GONE;
    check(vfs_do_umount("/mnt/a/b", 0) == 0 && !syncs && !prepares && !flushes,
          "removed child backing receives no writes");
    failure_cases();
    prepared_failure_cases();
    setup();
    lookup_error = -ENOENT;
    check(vfs_do_umount("/mnt/a/b", 0) == -ENOENT, "ordinary lookup error is retained");
    setup();
    disks[3].flags = 0;
    check(vfs_do_umount("/mnt/a/b", 0) == -EIO, "present ancestor cannot use recovery lookup");
    setup();
    check(vfs_do_umount("/mnt/a/b/file", 0) == -EIO, "target must match the whole recorded name");
    records[5].parent = &records[3];
    records[5].covered_path = records[4].covered_path;
    check(vfs_do_umount("/mnt/a/b", 0) == -EIO, "ambiguous recorded names are refused");
    setup();
    records[5].parent = &records[4];
    records[5].covered_path = "/mnt/a/b/c";
    records[4].refs = 1;
    check(vfs_do_umount("/mnt/a/b/c", 0) == 0 && !records[4].refs,
          "removed grandparent permits deepest mount to unmount");
    setup();
    caller_fs.root_mnt = &records[0];
    caller_fs.root_node = &caller_fs;
    root_path = "/mnt";
    check(vfs_do_umount("/a/b", 0) == 0 && !records[4].state && root_holds == 1 &&
              ref_releases == 1,
          "a target named from the caller's root is found below it");
    setup();
    caller_fs.root_mnt = &records[0];
    caller_fs.root_node = &caller_fs;
    root_path = "/elsewhere";
    check(vfs_do_umount("/a/b", 0) == -EIO && records[4].state == VFS_ACTIVE,
          "a target outside the caller's root matches nothing");
    setup();
    caller_fs.root_mnt = &records[0];
    caller_fs.root_node = &caller_fs;
    root_path = "/";
    check(vfs_do_umount("/mnt/a/b", 0) == 0 && !records[4].state && !unmounts_draining,
          "a target named from a root of path / is found by its recorded name");
    setup();
    records[5].parent = &records[3];
    records[5].covered_path = records[4].covered_path;
    records[5].hidden = 1;
    check(vfs_do_umount("/mnt/a/b", 0) == 0 && !records[4].state && records[5].state == VFS_ACTIVE,
          "another namespace's copy of the same name is not a second candidate");
    setup();
    lookup_error = 0;
    disks[3].flags = 0;
    walk_node = &file_node;
    node_mode = 0100644;
    check(vfs_do_umount("/mnt/a/f", 1) == -ENOTDIR && records[3].state == VFS_ACTIVE &&
              resolve_calls == 1 && getattrs == 1 && ref_releases == 1,
          "a target named as a directory that reaches a file is ENOTDIR from the one walk");
    setup();
    lookup_error = 0;
    records[3].refs = 0;
    check(vfs_do_umount("/mnt/a", 1) == 0 && !records[3].state && resolve_calls == 1 &&
              getattrs == 0,
          "a target named as a directory that reaches a removed device's mount point unmounts it");
    setup();
    check(vfs_do_umount("/mnt/a/b", 1) == 0 && !records[4].state && !getattrs,
          "a target named as a directory below a removed device unmounts by its recorded name");
    bind_cases();
    outlast_cases();
    volume_cases();
    asking_cases();
    loose_cases();
    if (failures)
        return 1;
    puts("vfs-unmount: result: 49 checks passed");
    return 0;
}
