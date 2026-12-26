/*
 * inotify.c: the inotify instances, their watches and their queues, as
 * inotify.h describes them.
 */

#include "inotify.h"

#include "anon.h"
#include "../irq.h"
#include "../fs/fd.h"
#include "../fs/file.h"
#include "../fs/name.h"
#include "../fs/vfs.h"
#include "../proc/process.h"
#include "../proc/sched.h"
#include "../proc/wait_queue.h"
#include "../mm/kheap.h"
#include "../mm/usercopy.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/spinlock.h"

#define IN_NONBLOCK 04000
#define IN_CLOEXEC  02000000

/* The type bits of a mode and the two kinds of device. */
#define S_IFMT  0170000u
#define S_IFCHR 0020000u
#define S_IFBLK 0060000u

#define POLLIN   0x001
#define FIONREAD 0x541B

int inotify_max_user_instances = 128;
int inotify_max_user_watches = 8192;
int inotify_max_queued_events = 16384;

/* A record as a read returns it: the watch descriptor, the mask, the cookie
 * and the length of the name, then the name, padded with NULs to a multiple
 * of the record's size. */
#define EVENT_HEAD 16u

/* The slots of each of the two tables a watch is found by, `by_file` and
 * `by_wd`: 2048, a chain of 49 at 100000 watches. */
#define WATCH_BITS  11
#define WATCH_SLOTS (1u << WATCH_BITS)

/* The watches, or the events, the last close frees between two chances it
 * gives another processor to take the locks it holds (`inotify_close`). */
#define CLOSE_BATCH 256u

struct inotify;

/*
 * A watch is on three lists, each doubly linked through the link that
 * points at it, so that it leaves each at once: the chain of its file's slot
 * in `by_file`, where the events look; the chain of its descriptor's slot in
 * `by_wd`, where inotify_rm_watch and a new descriptor look; and its
 * instance's own list, which its last close frees.
 */
struct watch {
    struct watch *fnext;
    struct watch **fprev;
    struct watch *wnext;
    struct watch **wprev;
    struct watch *inext;
    struct watch **iprev;
    struct inotify *owner;
    const struct vfs_mount *mnt; /* the base mount of the file system (vfs.h) */
    uint64_t ino;
    int32_t wd;
    uint32_t mask;
    int isdir;
};

/* A queued event, with `len` bytes of name after it. */
struct event {
    struct event *next;
    int32_t wd;
    uint32_t mask;
    uint32_t cookie;
    uint32_t len;
};

/* The events kept for a heap that has no room, and the bytes of the longest
 * name with its padding. An event is made under `watch_lock`, often with a
 * file's lock held, so its maker cannot wait for reclaim, as Linux's does
 * (GFP_KERNEL_ACCOUNT, fs/notify/inotify/inotify_fsnotify.c:96 of 6.18). */
#define EVENT_SPARES     64u
#define EVENT_NAME_BYTES ((VFS_NAME_MAX + EVENT_HEAD) & ~(EVENT_HEAD - 1u))

struct event_spare {
    struct event ev;
    char name[EVENT_NAME_BYTES];
};

struct inotify {
    struct anon_obj anon;
    struct inotify *next;  /* the list of every instance, for the limits */
    struct watch *watches; /* its own, the newest first */
    uint32_t nwatches;
    wait_queue_t wq;
    struct event *head;
    struct event *tail;
    uint32_t queued;
    uint32_t bytes; /* what a read of the whole queue returns */
    /* The IN_Q_OVERFLOW event, queued once at most, which needs no heap. */
    struct event overflow;
    int overflow_queued;
    int32_t next_wd; /* the watch descriptor tried next, from 1 */
    uint32_t uid;    /* the real uid of its maker, whose limits it counts in */
};

/*
 * The one lock of every watch and every queue: the chains, the lists, the
 * counts, `cookies`, and what an instance has queued. A call that changes a
 * name tells the watches under it. It is held for a chain or an event at a
 * time, with interrupts off, and an event is allocated and its readers are
 * woken under it, so that no close frees the instance meanwhile. Linux has a
 * mark's lock, a group's mutex and its `notification_lock` for the same
 * (fs/notify/mark.c:21-45); ours are few enough to share one.
 */
static struct spinlock watch_lock = SPINLOCK_INIT_NAMED("inotify");

/* The spare events: the first `spares_begun` have been used, and of those the
 * ones not queued are on the list `spares_free`. Under `watch_lock`. */
static struct event_spare spares[EVENT_SPARES];
static struct event *spares_free;
static uint32_t spares_begun;

int inotify_watches;
static struct watch *by_file[WATCH_SLOTS];
/* The events the watches of each chain of `by_file` ask for, together. It
 * changes under `watch_lock` and is read without it, each slot as one word
 * (`inotify_desc_wanted`). */
static volatile uint16_t file_wants[WATCH_SLOTS];
static struct watch *by_wd[WATCH_SLOTS];
static struct inotify *instances;
static uint32_t cookies;
static volatile uint32_t renumbers; /* `inotify_renumbers` */

/** The slot of `by_file` for a file of the base mount `mnt` whose number has
 * the word `fold` (`vfs_ino_fold`). */
static uint32_t fold_slot(const struct vfs_mount *mnt, uint32_t fold)
{
    uint32_t h = fold ^ (uint32_t)((uintptr_t)mnt >> 4);

    return (h * 0x9E3779B1u) >> (32 - WATCH_BITS);
}

/** The slot of `by_file` for the file `ino` of the base mount `mnt`. */
static uint32_t file_slot(const struct vfs_mount *mnt, uint64_t ino)
{
    return fold_slot(mnt, vfs_ino_fold(ino));
}

/** The slot of `by_wd` for the watch descriptor `wd` of `in`. */
static uint32_t wd_slot(const struct inotify *in, int32_t wd)
{
    uint32_t h = (uint32_t)wd ^ (uint32_t)((uintptr_t)in >> 4);

    return (h * 0x9E3779B1u) >> (32 - WATCH_BITS);
}

/** The watch of `in` whose descriptor is `wd`, or NULL. Under
 * `watch_lock`, as are all that find, link, free or tell a watch below. */
static struct watch *find_wd(const struct inotify *in, int32_t wd)
{
    struct watch *w;

    for (w = by_wd[wd_slot(in, wd)]; w; w = w->wnext) {
        if (w->owner == in && w->wd == wd) {
            return w;
        }
    }
    return NULL;
}

/** Store in `file_wants` what the chain of the file `ino` of the base mount
 * `mnt` asks for now, after a watch came to it, left it or changed its
 * mask. */
static void count_wants(const struct vfs_mount *mnt, uint64_t ino)
{
    uint32_t slot = file_slot(mnt, ino), wants = 0;
    const struct watch *w;

    for (w = by_file[slot]; w; w = w->fnext) {
        wants |= w->mask;
    }
    file_wants[slot] = (uint16_t)(wants & IN_ALL_EVENTS);
}

/** Put `w` at the head of its file's chain. */
static void file_link(struct watch *w)
{
    struct watch **head = &by_file[file_slot(w->mnt, w->ino)];

    w->fnext = *head;
    w->fprev = head;
    if (*head) {
        (*head)->fprev = &w->fnext;
    }
    *head = w;
}

/** Take `w` off its file's chain. */
static void file_unlink(struct watch *w)
{
    *w->fprev = w->fnext;
    if (w->fnext) {
        w->fnext->fprev = w->fprev;
    }
}

/** Put `w`, whose owner, file, descriptor and mask are set, at the head of
 * its file's chain, its descriptor's chain and its instance's list, and
 * count it. */
static void link_watch(struct watch *w)
{
    struct watch **head;

    file_link(w);
    head = &by_wd[wd_slot(w->owner, w->wd)];
    w->wnext = *head;
    w->wprev = head;
    if (*head) {
        (*head)->wprev = &w->wnext;
    }
    *head = w;
    head = &w->owner->watches;
    w->inext = *head;
    w->iprev = head;
    if (*head) {
        (*head)->iprev = &w->inext;
    }
    *head = w;
    w->owner->nwatches++;
    inotify_watches++;
    count_wants(w->mnt, w->ino);
    vfs_mount_watches(w->mnt, 1);
}

/** Take `w` off its chains and its instance's list, uncount it and free
 * it; the other watches stay where they are, so a walk that has read
 * `w`'s successor goes on. */
static void free_watch(struct watch *w)
{
    file_unlink(w);
    *w->wprev = w->wnext;
    if (w->wnext) {
        w->wnext->wprev = w->wprev;
    }
    *w->iprev = w->inext;
    if (w->inext) {
        w->inext->iprev = w->iprev;
    }
    w->owner->nwatches--;
    inotify_watches--;
    count_wants(w->mnt, w->ino);
    vfs_mount_watches(w->mnt, -1);
    kfree(w);
}

/** Memory for an event with `len` bytes of name: from the heap, or when that
 * has no room one of `spares`; NULL when those are all queued. Under
 * `watch_lock`. */
static struct event *event_new(uint32_t len)
{
    struct event *ev = kmalloc(sizeof(*ev) + len);

    if (!ev && len <= EVENT_NAME_BYTES) {
        ev = spares_free;
        if (ev) {
            spares_free = ev->next;
        } else if (spares_begun < EVENT_SPARES) {
            ev = &spares[spares_begun++].ev;
        }
    }
    return ev;
}

/** Give back the memory of `ev`, an event of `in` off the queue: to the heap,
 * or to `spares`; the overflow event stays where it is. Without
 * `watch_lock`. */
static void event_free(struct inotify *in, struct event *ev)
{
    uintptr_t at = (uintptr_t)ev;
    uint32_t flags;

    if (ev == &in->overflow) {
        return;
    }
    if (at < (uintptr_t)spares || at >= (uintptr_t)(spares + EVENT_SPARES)) {
        kfree(ev);
        return;
    }
    flags = spin_lock_irqsave(&watch_lock);
    ev->next = spares_free;
    spares_free = ev;
    spin_unlock_irqrestore(&watch_lock, flags);
}

/** Put `ev` at the tail of the queue of `in` and wake its readers. */
static void append(struct inotify *in, struct event *ev)
{
    ev->next = NULL;
    if (in->tail) {
        in->tail->next = ev;
    } else {
        in->head = ev;
    }
    in->tail = ev;
    in->queued++;
    in->bytes += EVENT_HEAD + ev->len;
    wq_wake(&in->wq, WQ_DATA);
}

/** Queue the IN_Q_OVERFLOW event of `in`, unless it is queued already. */
static void queue_overflow(struct inotify *in)
{
    if (in->overflow_queued) {
        return;
    }
    in->overflow.wd = -1;
    in->overflow.mask = IN_Q_OVERFLOW;
    in->overflow.cookie = 0;
    in->overflow.len = 0;
    in->overflow_queued = 1;
    append(in, &in->overflow);
}

/** Whether the strings `a` and `b` are equal. */
static int same_name(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/**
 * Queue an event on `in`. One the same as the last one queued and not yet
 * read is dropped, as Linux merges it, so a file written a thousand times
 * between two reads is one IN_MODIFY. A full queue, or a heap with no room once
 * the spare events are queued too, loses the event, and the reader is told by
 * one IN_Q_OVERFLOW.
 */
static void queue_event(struct inotify *in, int32_t wd, uint32_t mask, uint32_t cookie,
                        const char *name)
{
    uint32_t nlen = name ? (uint32_t)k_strlen(name) : 0;
    uint32_t len = name ? (nlen + EVENT_HEAD) & ~(EVENT_HEAD - 1u) : 0;
    struct event *last = in->tail;
    struct event *ev;

    if (last && last->wd == wd && last->mask == mask && last->cookie == cookie &&
        last->len == len && (len == 0 || same_name((const char *)(last + 1), name))) {
        return;
    }
    if ((int32_t)in->queued >= inotify_max_queued_events) {
        queue_overflow(in);
        return;
    }
    ev = event_new(len);
    if (!ev) {
        queue_overflow(in);
        return;
    }
    ev->wd = wd;
    ev->mask = mask;
    ev->cookie = cookie;
    ev->len = len;
    if (len) {
        k_memset(ev + 1, 0, len);
        k_memcpy(ev + 1, name, nlen);
    }
    append(in, ev);
}

/** Remove the watch `w`, telling its instance with IN_IGNORED. */
static void drop(struct watch *w)
{
    queue_event(w->owner, w->wd, IN_IGNORED, 0, NULL);
    free_watch(w);
}

/**
 * Queue the event `mask` for `w` when it asks for any of it, reporting the
 * events it asked for with IN_ISDIR as given, and end a one-shot watch
 * after its first. An event by a removed name, with IN_EXCL_UNLINK in `mask`,
 * is not for a watch that has that flag. Returns 1 when the watch went.
 */
static int deliver(struct watch *w, uint32_t mask, uint32_t cookie, const char *name)
{
    uint32_t want = mask & w->mask & IN_ALL_EVENTS;

    if (!want || (mask & w->mask & IN_EXCL_UNLINK)) {
        return 0;
    }
    queue_event(w->owner, w->wd, want | (mask & IN_ISDIR), cookie, name);
    if (w->mask & IN_ONESHOT) {
        drop(w);
        return 1;
    }
    return 0;
}

/** Tell the watches of the file `ino` of `mnt` of `mask`, with IN_ISDIR for a
 * directory's but in IN_MOVE_SELF, which Linux gives no such bit
 * (`inotify_handle_inode_event`). Under `watch_lock`. */
static void file_told(struct vfs_mount *mnt, uint64_t ino, uint32_t mask)
{
    const struct vfs_mount *base = vfs_mount_base(mnt);
    struct watch *w, *next;

    for (w = by_file[file_slot(base, ino)]; w; w = next) {
        next = w->fnext;
        if (w->mnt == base && w->ino == ino) {
            (void)deliver(w, mask | (w->isdir && !(mask & IN_MOVE_SELF) ? IN_ISDIR : 0u), 0, NULL);
        }
    }
}

void inotify_file(struct vfs_mount *mnt, uint64_t ino, uint32_t mask)
{
    uint32_t flags = spin_lock_irqsave(&watch_lock);

    file_told(mnt, ino, mask);
    spin_unlock_irqrestore(&watch_lock, flags);
}

/** `inotify_file` for a number that was read after `inotify_renumbers` gave
 * `seen`: 1, or 0 with nobody told when a file has taken another number since,
 * and the caller reads it again. */
static int file_told_since(struct vfs_mount *mnt, uint64_t ino, uint32_t mask, uint32_t seen)
{
    uint32_t flags = spin_lock_irqsave(&watch_lock);
    int still = seen == renumbers;

    if (still) {
        file_told(mnt, ino, mask);
    }
    spin_unlock_irqrestore(&watch_lock, flags);
    return still;
}

void inotify_node(struct vfs_mount *mnt, void *node, uint32_t mask)
{
    struct vfs_stat st;
    uint32_t seen;

    do {
        seen = inotify_renumbers();
        if (vfs_getattr(mnt, node, &st) != 0) {
            return;
        }
    } while (!file_told_since(mnt, st.ino, mask, seen));
}

uint32_t inotify_renumbers(void)
{
    return renumbers;
}

/** Take the watches of the file `ino` of the base mount `mnt` off their chain:
 * a list by `fnext`, the last of them first. Under `watch_lock`. */
static struct watch *file_take(const struct vfs_mount *mnt, uint64_t ino)
{
    struct watch *w, *next, *taken = NULL;

    for (w = by_file[file_slot(mnt, ino)]; w; w = next) {
        next = w->fnext;
        if (w->mnt == mnt && w->ino == ino) {
            file_unlink(w);
            w->fnext = taken;
            taken = w;
        }
    }
    count_wants(mnt, ino);
    return taken;
}

/** Give the watches `w` that `file_take` took from `mnt` the number `ino`, in
 * the order they had. Under `watch_lock`. */
static void file_give(const struct vfs_mount *mnt, struct watch *w, uint64_t ino)
{
    struct watch *next;

    for (; w; w = next) {
        next = w->fnext;
        w->ino = ino;
        file_link(w);
    }
    count_wants(mnt, ino);
}

/** The count moves first, so that who reads it after may read only the new
 * number, whose lock the caller holds, and who reads `file_wants` meanwhile
 * finds it moved. */
void inotify_renumber(struct vfs_mount *mnt, uint64_t was, uint64_t now, int swap)
{
    const struct vfs_mount *base = vfs_mount_base(mnt);
    struct watch *out, *back;
    uint32_t flags = spin_lock_irqsave(&watch_lock);

    renumbers++;
    if (inotify_mount_watched(base)) {
        out = file_take(base, was);
        back = swap ? file_take(base, now) : NULL;
        file_give(base, out, now);
        file_give(base, back, was);
    }
    spin_unlock_irqrestore(&watch_lock, flags);
}

void inotify_child(struct vfs_mount *mnt, uint64_t dir_ino, const char *name, uint32_t mask,
                   uint32_t cookie)
{
    const struct vfs_mount *base = vfs_mount_base(mnt);
    struct watch *w, *next;
    uint32_t flags = spin_lock_irqsave(&watch_lock);

    for (w = by_file[file_slot(base, dir_ino)]; w; w = next) {
        next = w->fnext;
        if (w->mnt == base && w->ino == dir_ino && w->isdir) {
            (void)deliver(w, mask, cookie, name);
        }
    }
    spin_unlock_irqrestore(&watch_lock, flags);
}

int inotify_mount_watched(const struct vfs_mount *mnt)
{
    return mnt && *(volatile const int *)&vfs_mount_base(mnt)->inotify_watched != 0;
}

/** The number of the file of a mount that `ofd` is open on: the one it had at
 * the open, or on a type where that is its place (`vfs_numbers_move`) the one
 * it has now. */
static uint64_t desc_ino(const struct open_file *ofd)
{
    struct vfs_stat st;

    return vfs_numbers_move(ofd->vmnt) && vfs_getattr(ofd->vmnt, ofd->vnode, &st) == 0 ? st.ino
                                                                                       : ofd->ino;
}

/** The mount of the file, the device node or the node of /dev, /proc or /sys
 * `ofd` is open on, or NULL. */
static struct vfs_mount *desc_mount(const struct open_file *ofd)
{
    return ofd->vmnt ? ofd->vmnt : ofd->dev_mnt ? ofd->dev_mnt : ofd->synth_mnt;
}

/** The node on `desc_mount`. */
static void *desc_node(const struct open_file *ofd)
{
    return ofd->vmnt ? ofd->vnode : ofd->dev_mnt ? ofd->dev_node : ofd->synth_node;
}

/** The record of the entry `ofd` was opened by, which follows its renames, or
 * NULL for none. */
static struct vfs_name *desc_name(const struct open_file *ofd)
{
    return ofd->name ? ofd->name : ofd->place;
}

/** What the watches of the directory that the file of `ofd`, on `mnt`, is in
 * now may ask for: every event while the directory's number is not known. A
 * directory, a device and a file of /proc or /sys without a record are looked
 * for at each event. Takes no lock. */
static uint32_t dir_wants(const struct open_file *ofd, const struct vfs_mount *mnt)
{
    const struct vfs_name *name = desc_name(ofd);
    uint32_t fold;

    if (!name) {
        return !ofd->vmnt || (ofd->watch_flags & OFD_WATCH_DIR) ? IN_ALL_EVENTS : 0u;
    }
    if (!vfs_name_dir_fold(name, mnt, &fold)) {
        return 0;
    }
    return fold ? file_wants[fold_slot(vfs_mount_base(mnt), fold)] : IN_ALL_EVENTS;
}

/**
 * The number of the node on `mnt` that `ofd`, which has no `vmnt`, is open on,
 * into `*ino`: 1, or 0 for one that is gone. It stays the node's while the
 * description holds it, so the first event asks for it and keeps it, and those
 * of each read and write after that read a word. Two that ask at once store the
 * same number. May sleep.
 */
static int node_ino(struct open_file *ofd, struct vfs_mount *mnt, uint64_t *ino)
{
    uint64_t now;

    if (!(ofd->watch_flags & OFD_WATCH_INO)) {
        if (vfs_node_ino(mnt, desc_node(ofd), &now) != 0) {
            return 0;
        }
        ofd->ino = now;
        k_barrier(); /* another thread's event reads the number by the flag */
        ofd->watch_flags |= OFD_WATCH_INO;
    }
    *ino = ofd->ino;
    return 1;
}

/** Whether `ofd` is open on a FIFO or a device: with no `vmnt`, on anything but
 * a directory or a file of /proc or /sys. */
static int desc_special(const struct open_file *ofd)
{
    const struct vfs_mount *mnt = ofd->synth_mnt;

    if (ofd->vmnt || (ofd->watch_flags & OFD_WATCH_DIR)) {
        return (ofd->watch_flags & OFD_WATCH_FIFO) != 0;
    }
    return ofd->dev_mnt || !mnt || (mnt->type != &vfs_procfs_type && mnt->type != &vfs_sysfs_type);
}

/** Whether the watches of the directory hear of the events `mask` of `ofd`: not
 * of the reads and writes of a FIFO or a device, which would tell who may read
 * the directory alone when its keys are struck, as Linux's `__fsnotify_parent`
 * leaves out a special file (fs/notify/fsnotify.c:273-281 of 6.18). */
static int dir_hears(const struct open_file *ofd, uint32_t mask)
{
    return !(mask & (IN_ACCESS | IN_MODIFY)) || !desc_special(ofd);
}

int inotify_desc_wanted(struct open_file *ofd, uint32_t mask)
{
    struct vfs_mount *mnt = desc_mount(ofd);
    uint32_t wants, seen;
    uint64_t ino;

    if (!inotify_mount_watched(mnt)) {
        return 0;
    }
    do {
        seen = inotify_renumbers();
        if (ofd->vmnt) {
            ino = desc_ino(ofd);
        } else if (!node_ino(ofd, mnt, &ino)) {
            return 0;
        }
        wants = file_wants[file_slot(vfs_mount_base(mnt), ino)];
    } while (seen != inotify_renumbers());
    if (dir_hears(ofd, mask)) {
        wants |= dir_wants(ofd, mnt);
    }
    return (wants & mask) != 0;
}

struct vfs_mount *inotify_desc_file(struct open_file *ofd, uint64_t *ino)
{
    struct vfs_mount *mnt = desc_mount(ofd);

    if (ofd->vmnt) {
        *ino = desc_ino(ofd);
        return mnt;
    }
    return inotify_mount_watched(mnt) && node_ino(ofd, mnt, ino) ? mnt : NULL;
}

void inotify_desc_dir(struct open_file *ofd, uint32_t mask)
{
    struct vfs_mount *mnt = desc_mount(ofd);
    struct vfs_name *name = desc_name(ofd);
    char leaf[VFS_NAME_MAX + 1];
    uint64_t dir_ino;
    int rc;

    if (!inotify_mount_watched(mnt) || !(dir_wants(ofd, mnt) & mask)) {
        return;
    }
    rc = name ? vfs_name_entry(name, mnt, &dir_ino, leaf)
              : vfs_dir_entry(mnt, desc_node(ofd), &dir_ino, leaf);
    if (rc == 0) {
        inotify_child(mnt, dir_ino, leaf,
                      mask | ((ofd->watch_flags & OFD_WATCH_DIR) ? IN_ISDIR : 0u), 0);
    }
}

/** Tell the own watches of the file of `ofd` of `mask`. */
static void desc_file_told(struct open_file *ofd, uint32_t mask)
{
    struct vfs_mount *mnt;
    uint64_t ino;
    uint32_t seen;

    do {
        seen = inotify_renumbers();
        mnt = inotify_desc_file(ofd, &ino);
        if (!inotify_mount_watched(mnt)) {
            return;
        }
    } while (!file_told_since(mnt, ino, mask, seen));
}

void inotify_desc_change(struct open_file *ofd, uint32_t mask)
{
    if (!ofd || !inotify_watches) {
        return;
    }
    inotify_desc_dir(ofd, mask);
    desc_file_told(ofd, mask);
}

void inotify_desc(struct open_file *ofd, uint32_t mask)
{
    const struct vfs_name *name;

    if (!ofd || !inotify_watches) {
        return;
    }
    name = desc_name(ofd);
    mask |= name && vfs_name_deleted(name) ? IN_EXCL_UNLINK : 0u;
    if (dir_hears(ofd, mask)) {
        inotify_desc_dir(ofd, mask);
    }
    desc_file_told(ofd, mask);
}

/** The count of the mount's watches is read first, since every end of a removed
 * file comes here. */
void inotify_gone(struct vfs_mount *mnt, uint64_t ino)
{
    const struct vfs_mount *base = vfs_mount_base(mnt);
    struct watch *w, *next;
    uint32_t flags;

    if (!inotify_mount_watched(base)) {
        return;
    }
    flags = spin_lock_irqsave(&watch_lock);
    for (w = by_file[file_slot(base, ino)]; w; w = next) {
        next = w->fnext;
        if (w->mnt == base && w->ino == ino && !deliver(w, IN_DELETE_SELF, 0, NULL)) {
            drop(w);
        }
    }
    spin_unlock_irqrestore(&watch_lock, flags);
}

/** The lock is let go of between two chains of `by_file`, so that interrupts
 * are off for no longer than one of them; no watch comes to a mount that is
 * being unmounted. */
void inotify_unmount(struct vfs_mount *mnt)
{
    struct watch *w, *next;
    uint32_t slot, flags;

    if (mnt->bind_of) {
        return;
    }
    for (slot = 0; slot < WATCH_SLOTS && inotify_mount_watched(mnt); slot++) {
        flags = spin_lock_irqsave(&watch_lock);
        for (w = by_file[slot]; w; w = next) {
            next = w->fnext;
            if (w->mnt == mnt) {
                queue_event(w->owner, w->wd, IN_UNMOUNT | (w->isdir ? IN_ISDIR : 0u), 0, NULL);
                drop(w);
            }
        }
        spin_unlock_irqrestore(&watch_lock, flags);
    }
}

uint32_t inotify_cookie(void)
{
    uint32_t flags = spin_lock_irqsave(&watch_lock);
    uint32_t cookie;

    cookies = cookies == 0xFFFFFFFFu ? 1u : cookies + 1u;
    cookie = cookies;
    spin_unlock_irqrestore(&watch_lock, flags);
    return cookie;
}

/** Whether the description of `e` is non-blocking. */
static int nonblocking(const fd_entry_t *e)
{
    return e->ofd && (e->ofd->status_flags & OFD_NONBLOCK);
}

/** The wait condition of a read: the instance `arg` has an event queued. */
static int readable(void *arg)
{
    return *(struct event *const volatile *)&((struct inotify *)arg)->head != NULL;
}

/** Take the first event of `in` off its queue into `*out`, if its record
 * fits in `room` bytes, with the record's head into `head`: 1 for an event,
 * whose name the caller copies and which it frees unless it is
 * `in->overflow`, 0 for an empty queue, or -EINVAL for a record that does
 * not fit. The look and the taking are one hold of the lock, as in Linux's
 * get_one_event (fs/notify/inotify/inotify_user.c:170-191 of 6.18). The
 * overflow event, whose head is all it has, may be queued again at once. */
static int take_event(struct inotify *in, uint32_t room, uint32_t head[4], struct event **out)
{
    uint32_t flags = spin_lock_irqsave(&watch_lock);
    struct event *ev = in->head;
    int rc = 0;

    if (ev && EVENT_HEAD + ev->len > room) {
        rc = -EINVAL;
    } else if (ev) {
        in->head = ev->next;
        if (!in->head) {
            in->tail = NULL;
        }
        in->queued--;
        in->bytes -= EVENT_HEAD + ev->len;
        head[0] = (uint32_t)ev->wd;
        head[1] = ev->mask;
        head[2] = ev->cookie;
        head[3] = ev->len;
        if (ev == &in->overflow) {
            in->overflow_queued = 0;
        }
        *out = ev;
        rc = 1;
    }
    spin_unlock_irqrestore(&watch_lock, flags);
    return rc;
}

/**
 * read(2) of an instance: as many whole records as fit in `count` bytes,
 * waiting for the first. A buffer too small for the first is EINVAL, as on
 * Linux. Each record is taken off the queue before its copy, which can sleep
 * in a page fault, so a second reader meanwhile reads the next; a record
 * whose copy fails is lost, and the read returns what was copied before it,
 * or -EFAULT. A read of an empty queue is -EAGAIN when the description is
 * non-blocking, and -EINTR when a signal ends its wait. A reader whose event
 * another took between the end of its wait and its look waits again, as
 * Linux's inotify_read does (fs/notify/inotify/inotify_user.c:249-299 of 6.18).
 */
static int32_t inotify_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    struct inotify *in = (struct inotify *)e->priv;
    struct event *ev = NULL;
    uint32_t head[4];
    uint32_t done = 0;

    for (;;) {
        int rc = take_event(in, count - done, head, &ev);
        int failed;

        if (rc <= 0 && done) {
            return (int32_t)done;
        }
        if (rc < 0) {
            return rc;
        }
        if (rc == 0) {
            if (nonblocking(e)) {
                return -EAGAIN;
            }
            if (wq_wait_event(&in->wq, readable, in) < 0) {
                return -EINTR;
            }
            continue;
        }
        failed = copy_to_user((void __user *)(buf + done), head, EVENT_HEAD) != 0 ||
                 (head[3] &&
                  copy_to_user((void __user *)(buf + done + EVENT_HEAD), ev + 1, head[3]) != 0);
        event_free(in, ev);
        if (failed) {
            return done ? (int32_t)done : -EFAULT;
        }
        done += EVENT_HEAD + head[3];
    }
}

/** poll of an instance: POLLIN among `events` while an event is queued,
 * and its wait queue. The head of the queue is read as one word, without
 * the lock, and the instance stays while the call holds its descriptor. */
static short inotify_poll(fd_entry_t *e, short events, struct wait_queue **wq)
{
    struct inotify *in = (struct inotify *)e->priv;

    if (wq) {
        *wq = &in->wq;
    }
    return (short)((readable(in) ? POLLIN : 0) & events);
}

/** FIONREAD writes the bytes a read of the whole queue returns at `arg`,
 * and is 0 or -EFAULT; another request is -ENOTTY. */
static int32_t inotify_ioctl(fd_entry_t *e, uint32_t request, uintptr_t arg)
{
    uint32_t bytes = *(const volatile uint32_t *)&((struct inotify *)e->priv)->bytes;

    if (request != FIONREAD) {
        return -ENOTTY;
    }
    return copy_to_user((void __user *)arg, &bytes, sizeof(bytes)) == 0 ? 0 : -EFAULT;
}

/** Free up to CLOSE_BATCH watches of `in`, without events. Whether some are
 * left. */
static int free_watches(struct inotify *in)
{
    uint32_t flags = spin_lock_irqsave(&watch_lock);
    uint32_t done;
    int left;

    for (done = 0; in->watches && done < CLOSE_BATCH; done++) {
        free_watch(in->watches);
    }
    left = in->watches != NULL;
    spin_unlock_irqrestore(&watch_lock, flags);
    return left;
}

/** Take `in`, which has no watch left, off `instances`. */
static void unlist(struct inotify *in)
{
    struct inotify **ilink = &instances;
    uint32_t flags = spin_lock_irqsave(&watch_lock);

    while (*ilink && *ilink != in) {
        ilink = &(*ilink)->next;
    }
    if (*ilink) {
        *ilink = in->next;
    }
    spin_unlock_irqrestore(&watch_lock, flags);
}

/**
 * The last close: the instance's own watches go without events, then the
 * instance leaves the list, then its queue goes, which nothing adds to any
 * more, at the cost of what it has alone. After each CLOSE_BATCH watches or
 * events it lets a processor that waits have the locks (`sched_give_way`),
 * as Linux frees a group's marks under the group's own mutex
 * (fsnotify_clear_marks_by_group), which no other group waits for. Meanwhile
 * a watch not yet freed still takes events and may go by another call or by
 * an unmount, so each watch freed is the head of the list as it is then.
 */
static void inotify_close(fd_entry_t *e)
{
    struct inotify *in = (struct inotify *)e->priv;
    uint32_t done = 0;

    while (free_watches(in)) {
        sched_give_way();
    }
    unlist(in);
    while (in->head) {
        struct event *ev = in->head;

        in->head = ev->next;
        event_free(in, ev);
        if (++done % CLOSE_BATCH == 0) {
            sched_give_way();
        }
    }
    kfree(in);
    e->priv = NULL;
}

static const struct file_ops inotify_ops = {inotify_read,  NULL, inotify_poll, inotify_ioctl,
                                            inotify_close, NULL, NULL,         FILE_OPS_ASYNC};

int inotify_is(int fd)
{
    fd_entry_t *e = current_proc ? fd_get(current_proc->fds, fd) : NULL;

    return e && e->ops == &inotify_ops;
}

/** The watches of the instances of `uid`. Under `watch_lock`. */
static uint32_t user_watches(uint32_t uid)
{
    struct inotify *in;
    uint32_t n = 0;

    for (in = instances; in; in = in->next) {
        if (in->uid == uid) {
            n += in->nwatches;
        }
    }
    return n;
}

/** The next watch descriptor of `in`: counting up from 1, as Linux does,
 * past any still in use when the count comes round. */
static int32_t next_wd(struct inotify *in)
{
    int32_t wd;

    do {
        wd = in->next_wd;
        in->next_wd = wd == 0x7FFFFFFF ? 1 : wd + 1;
    } while (find_wd(in, wd));
    return wd;
}

/** Add `made`, whose file, kind and mask are set, to the instance `in`, or
 * change the watch `in` has of that file already, by the rules of
 * `inotify_watch`. The watch's descriptor, with `*used` set when `made` was
 * linked, -EEXIST or -ENOSPC. Under `watch_lock`. */
static int32_t add_watch(struct inotify *in, struct watch *made, uint32_t mask, int *used)
{
    struct watch *w;

    for (w = by_file[file_slot(made->mnt, made->ino)]; w; w = w->fnext) {
        if (w->owner == in && w->mnt == made->mnt && w->ino == made->ino) {
            if (mask & IN_MASK_CREATE) {
                return -EEXIST;
            }
            w->mask = (mask & IN_MASK_ADD) ? w->mask | made->mask : made->mask;
            count_wants(w->mnt, w->ino);
            return w->wd;
        }
    }
    if ((int32_t)user_watches(in->uid) >= inotify_max_user_watches) {
        return -ENOSPC;
    }
    made->owner = in;
    made->wd = next_wd(in);
    link_watch(made);
    *used = 1;
    return made->wd;
}

int32_t inotify_watch(int fd, struct vfs_mount *mnt, uint64_t ino, int isdir, uint32_t mask,
                      uint32_t seen)
{
    fd_entry_t *e = fd_get(current_proc->fds, fd);
    struct watch *w;
    uint32_t flags;
    int32_t rc;
    int used = 0;

    if (!e || e->ops != &inotify_ops) {
        return -EINVAL;
    }
    w = kzalloc(sizeof(*w));
    if (!w) {
        return -ENOMEM;
    }
    w->mnt = vfs_mount_base(mnt);
    w->ino = ino;
    w->isdir = isdir;
    w->mask = mask & (IN_ALL_EVENTS | IN_ONESHOT | IN_EXCL_UNLINK);
    flags = spin_lock_irqsave(&watch_lock);
    rc = seen == renumbers ? add_watch((struct inotify *)e->priv, w, mask, &used) : -EAGAIN;
    spin_unlock_irqrestore(&watch_lock, flags);
    if (!used) {
        kfree(w);
    }
    return rc;
}

/** inotify_rm_watch(2) of an instance and a watch descriptor: 0, -EBADF
 * for a descriptor that is not open, or -EINVAL for one that is no instance
 * or for a watch it does not have. The look and the removal are one hold of
 * `watch_lock`. */
long sys_inotify_rm_watch(struct isr_params *params)
{
    fd_entry_t *e = fd_get(current_proc->fds, (int)SC_ARG(params, 0));
    struct watch *w;
    uint32_t flags;

    if (!e) {
        return -EBADF;
    }
    if (e->ops != &inotify_ops) {
        return -EINVAL;
    }
    flags = spin_lock_irqsave(&watch_lock);
    w = find_wd((struct inotify *)e->priv, (int32_t)SC_ARG(params, 1));
    if (w) {
        drop(w);
    }
    spin_unlock_irqrestore(&watch_lock, flags);
    return w ? 0 : -EINVAL;
}

/** Put the new instance `in` on `instances`: 0, or -EMFILE when its user
 * has as many as `inotify_max_user_instances` allows. The count and the
 * place are one hold of `watch_lock`, so that two makers at once do not
 * both take the last one, as Linux's inc_ucount counts in one atomic step
 * (fs/notify/inotify/inotify_user.c:668-675 of 6.18). */
static int32_t enlist(struct inotify *in)
{
    uint32_t flags = spin_lock_irqsave(&watch_lock);
    const struct inotify *other;
    uint32_t mine = 0;
    int32_t rc = -EMFILE;

    for (other = instances; other; other = other->next) {
        mine += other->uid == in->uid;
    }
    if ((int32_t)mine < inotify_max_user_instances) {
        in->next = instances;
        instances = in;
        rc = 0;
    }
    spin_unlock_irqrestore(&watch_lock, flags);
    return rc;
}

/** A new instance with the flags `flags`, and a descriptor of the caller's
 * on it: the descriptor, -EINVAL for another flag, -ENOMEM, -EMFILE past the
 * user's instances, or `fd_alloc`'s error. */
static int32_t inotify_open(uint32_t flags)
{
    struct inotify *in;
    fd_entry_t *e;
    int32_t rc;
    int fd;

    if (flags & ~(uint32_t)(IN_NONBLOCK | IN_CLOEXEC)) {
        return -EINVAL;
    }
    in = kzalloc(sizeof(*in));
    if (!in) {
        return -ENOMEM;
    }
    in->anon.name = "inotify";
    wait_queue_init(&in->wq);
    in->next_wd = 1;
    in->uid = current_proc->cred->ruid;
    rc = enlist(in);
    if (rc != 0) {
        kfree(in);
        return rc;
    }
    fd = fd_alloc(current_proc->fds);
    if (fd < 0) {
        unlist(in);
        kfree(in);
        return fd;
    }
    e = fd_slot(current_proc->fds, fd);
    e->type = FD_TYPE_ANON;
    e->ops = &inotify_ops;
    e->priv = in;
    e->flags = FD_FLAG_READ | ((flags & IN_CLOEXEC) ? FD_FLAG_CLOEXEC : 0u);
    if (flags & IN_NONBLOCK) {
        e->ofd->status_flags |= OFD_NONBLOCK;
    }
    fd_install(current_proc->fds, fd);
    return fd;
}

long sys_inotify_init1(struct isr_params *params)
{
    return inotify_open((uint32_t)SC_ARG(params, 0));
}

/** inotify_init has no arguments, and the register of a first argument,
 * which i386 code keeps its global offset table in, comes back as it
 * went. */
long sys_inotify_init(struct isr_params *params)
{
    (void)params;
    return inotify_open(0);
}
