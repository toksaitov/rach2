/*
 * The file system arm of the system call layer: descriptors, paths and the
 * credential model, open, read and write, the stat family, links, mounts
 * and directories. Its handlers are entered in the table by
 * `arch_syscall_init` (arch/i686/systab.c, arch/x86_64/systab.c); what it
 * shares with the other arms is in syscall_internal.h.
 */
#include "network/wireless/wiphy.h"
#include "arch/uabi.h"
#include "../kernel.h"
#include "mm/kheap.h"
#include "klog.h"
#include "syscall.h"
#include "power.h"
#include "serial.h"
#include "panic.h"
#include "display/blank.h"
#include "kio.h"
#include "kbd.h"
#include "input.h"
#include "mouse.h"
#include "evdev.h"
#include "proc/process.h"
#include "proc/sched.h"
#include "proc/tgroup.h"
#include "proc/ns.h"
#include "proc/filecap.h"
#include "fs/permission.h"
#include "fs/overlay/overlay.h"
#include "proc/elf.h"
#include "proc/uimage.h"
#include "proc/wait_queue.h"
#include "lib/krandom.h"
#include "lib/kerrno.h"
#include "lib/ksignal.h"
#include "lib/kirq.h"
#include "arch/arch.h"
#include "fs/fd.h"
#include "fs/debugfs.h"
#include "fs/file.h"
#include "proc/smp.h"
#include "dmabuf/dmabuf.h"
#include "fs/lock.h"
#include "fs/pathbuf.h"
#include "fs/dcache.h"
#include "ipc/pipe.h"
#include "ipc/mqueue.h"
#include "io/poll.h"
#include "io/epoll.h"
#include "tty/tty.h"
#include "tty/pty.h"
#include "rtc.h"
#include "block/loop.h"
#include "fs/krffs.h"
#include "fs/krffsmount.h"
#include "fs/fat32.h"
#include "fs/exfat.h"
#include "fs/ext2.h"
#include "fs/devfs.h"
#include "fs/kmsg.h"
#include "fs/fuse/device.h"
#include "fs/devtree.h"
#include "fs/synthfs.h"
#include "fs/sysfs.h"
#include "fs/vfs.h"
#include "fs/vfs_tree.h"
#include "fs/name.h"
#include "fs/walkseq.h"
#include "block/usbdisk.h"
#include "fs/nsfs.h"
#include "fs/procfs.h"
#include "fs/tmpfs.h"
#include "mm/paging.h"
#include "mm/pressure.h"
#include "mm/pagecache.h"
#include "mm/heap.h"
#include "mm/usercopy.h"
#include "mm/vm.h"
#include "lib/kuser.h"
#include "lib/kstring.h"
#include "display/backlight.h"
#include "rfkill.h"
#include "display/fb.h"
#include "speaker.h"
#include "audio/audio.h"
#include "audio/asound.h"
#include "network/socket/socket.h"
#include "network/socket/netlink.h"
#include "network/socket/packet.h"
#include "network/socket/raw.h"
#include "network/ethernet/ethernet.h"
#include "network/netif.h"
#include "network/driver/netdev.h"
#include "network/driver/tap.h"
#include "network/udp/udp.h"
#include "network/tcp/tcp.h"
#include "network/ip/ip.h"
#include "network/ip/icmp.h"
#include "network/net.h"
#include "io/inotify.h"
#include "ipc/unix.h"
#include "mm/filecache.h"
#include "mm/filemap.h"
#include "mm/mm.h"
#include "mm/swapfile.h"
#include "proc/coredump.h"
#include "timer.h"
#include "syscall_internal.h"

/**
 * A record from the heap of the synthetic directory an FD_TYPE_SYNTH_DIR
 * descriptor is open on, or NULL when the heap has no room. The kind, a
 * 32-bit pid and the tid do not fit in the descriptor's `priv` pointer, so
 * `priv` points at the record (struct synth_dir, synthfs.h), which the
 * release of the description's last reference frees (`fd_release_objects`).
 */
static struct synth_dir *synth_dir_alloc(int kind, int pid, int tid)
{
    struct synth_dir *sd = kzalloc(sizeof(*sd));

    if (sd) {
        sd->kind = kind;
        sd->pid = pid;
        sd->tid = tid;
        sd->used = 1;
    }
    return sd;
}

/**
 * Fill `vp` with the classified path of the synthetic directory whose record
 * is `sd`, or with VNODE_ENOENT when `sd` is NULL. A directory of /proc/sys
 * has its entry in the record's `pid`, and a directory of /sys its node and
 * device in `pid` and `tid`; `vp` has them in `sysent` and `syskey`.
 */
static void synth_dir_vpath(const struct synth_dir *sd, struct vpath *vp)
{
    k_memset(vp, 0, sizeof(*vp));
    vp->kind = sd ? sd->kind : VNODE_ENOENT;
    vp->pid = sd ? sd->pid : 0;
    if (sd) {
        vp->view = sd->view;
    }
    vp->tid = sd ? sd->tid : 0;
    if (vp->kind == VNODE_PROC_SYS_DIR) {
        vp->sysent = vp->pid;
        vp->pid = 0;
    }
    if (vp->kind == VNODE_SYS_DIR) {
        vp->sysent = vp->pid;
        vp->syskey = vp->tid;
        vp->pid = 0;
        vp->tid = 0;
    }
}

/* A copy of a descriptor that a mount operation keeps (`fd_keep`), on the
 * list `fd_kept_list`, under `fd_kept_lock`, which `fd_node_holders` reads. */
struct fd_kept {
    struct fd_kept *next;
    fd_entry_t e;
};

static struct fd_kept *fd_kept_list;
static struct spinlock fd_kept_lock = SPINLOCK_INIT;

/** Whether a copy `fd_keep` kept holds `node` of the KRFFS root. */
static int fd_kept_holds(const krffs_node_t *node)
{
    uint32_t flags = spin_lock_irqsave(&fd_kept_lock);
    const struct fd_kept *k;
    int held = 0;

    for (k = fd_kept_list; k && !held; k = k->next) {
        held = fd_root_node(&k->e) == node;
    }
    spin_unlock_irqrestore(&fd_kept_lock, flags);
    return held;
}

/**
 * How many descriptors other than `except` hold `node` as their backing file.
 *
 * A scan of every process's descriptor table, and deliberately not a counter on
 * the node. A counter would have to be incremented in `fork`'s table copy, in
 * `dup`, in `dup2`, and in every future path that copies an `fd_entry_t`, and
 * one missed increment is a use-after-free that no test would show. The tables
 * are the count, so there is nothing to keep in step.
 *
 * The tables are a few pointer compares per live process, of kernel memory;
 * the scan never touches the page-cache window, and the node's own mode is
 * the one read of it (`krffs_node_head`); a mode that cannot be read counts
 * as one holder more, so that a read the disk fails frees nothing. A
 * descriptor in flight on an AF_UNIX socket, a file
 * mapping, an address space that runs the file as its program, a copy a mount
 * operation keeps (`fd_keep`) and a bind whose root it is hold the
 * node as a descriptor does; any number of them counts as one holder more,
 * since every caller asks only whether there is a holder. The ends of a FIFO
 * hold it too, by their descriptions, whose descriptors name a pipe and no
 * node: every description of the FIFO counts, `except`'s only when a
 * descriptor besides it keeps it, since the FIFO's pipe is found by the
 * node's address, which a new node must not take while an end is open.
 */
static int fd_node_holders(const krffs_node_t *node, const fd_entry_t *except)
{
    krffs_node_t head;
    const fd_entry_t *gone;
    int held = 0;
    process_t *pr;
    fd_table_t *fds;
    uint32_t list, flags;
    int i;

    if (!node) {
        return 0;
    }
    list = tasklist_read_lock();
    proc_for_each(pr)
    {
        fds = fd_table_lock_of(pr, &flags);
        if (!fds) {
            continue;
        }
        for (i = 0; i < fds->cap; i++) {
            const fd_entry_t *e = fd_table_entry(fds, i);

            if (e != except && fd_root_node(e) == node) {
                held++;
            }
        }
        for (i = 0; (gone = fd_gone_entry(fds, i)) != NULL; i++) {
            if (gone != except && fd_root_node(gone) == node) {
                held++;
            }
        }
        fd_table_unlock(fds, flags);
    }
    tasklist_read_unlock(list);
    if (unix_inflight_holds(node) || filemap_holds(node) || mm_exe_holds(vfs_root_mount(), node) ||
        fd_kept_holds(node) || vfs_bind_holds(node)) {
        held++;
    }
    if (krffs_node_head(node, &head) != 0) {
        held++; /* a node whose type cannot be read is not freed */
    } else if (krffs_mode_type(head.mode) == KRFFS_S_IFIFO) {
        held += fd_ofd_holders(vfs_root_mount(), node, except ? except->ofd : NULL);
    }
    return held;
}

/**
 * Free `node`, an orphan of the KRFFS root whose last holder is `e`, after
 * dropping the record locks of the description of `e` when `e` has its last
 * reference. A lock of the root is keyed by its node's place
 * (`fd_lock_key`), and a node the allocator makes there later must meet none
 * of them; the description's own end drops them only after this, when
 * `fd_free` lets its last reference go. The caller holds the root's
 * namespace lock (`fd_release_lock`).
 */
static void fd_free_orphan(const fd_entry_t *e, krffs_node_t *node)
{
    if (e->ofd && e->ofd->refcount == 1 && lock_any()) {
        lock_ofd_gone(e->ofd);
    }
    krffs_remove_reserved_node(krffs_fs, node);
}

/**
 * Free the node of a FIFO of the KRFFS root that lost its name while open,
 * when `e`, an end of it or the reservation of an open of it that did not
 * finish, is the last to hold it: the release of a file's last descriptor
 * frees its orphan, and a FIFO's ends are its descriptors, opened through the
 * root or a bind of it. The caller holds the root's namespace lock.
 */
static void fd_fifo_orphan(const fd_entry_t *e)
{
    krffs_node_t *fifo;
    krffs_node_t head;

    if (!e->ofd || !e->ofd->vmnt || !krffs_fs || !mnt_is_root(vfs_mount_base(e->ofd->vmnt))) {
        return;
    }
    fifo = e->ofd->vnode;
    if (fifo && fifo != krffs_fs->node && krffs_node_head(fifo, &head) == 0 &&
        head.type == KRFFS_RESERVED_NODE && krffs_mode_type(head.mode) == KRFFS_S_IFIFO &&
        head.name[0] == '\0' && fd_node_holders(fifo, e) == 0) {
        fd_free_orphan(e, fifo);
    }
}

int fd_orphanable(const fd_entry_t *e)
{
    struct vfs_mount *root = vfs_root_mount();

    if (!krffs_fs) {
        return 0;
    }
    if (e->type == FD_TYPE_FILE) {
        return fd_root_node(e) != NULL;
    }
    return (e->type == FD_TYPE_PIPE || e->type == FD_TYPE_NONE) && e->ofd && e->ofd->vmnt &&
           vfs_mount_base(e->ofd->vmnt) == root && mnt_is_root(root);
}

/**
 * The unlink and the rename of a file hold that lock while they count its
 * holders and take its name, and every allocation on the root holds it, so
 * under it the release's count of the holders and its reclaim of the node,
 * which marks the node's extent free and may sleep reading a neighbouring
 * header, come with no count and no allocation between them. A holder that the
 * count finds in a list of its own, a file mapping or a descriptor in flight,
 * takes the lock before it leaves that list, as the address space that runs the
 * file does (`fs_exe_lock`): until then a release of the file's other holders
 * counts it. The release takes the lock again, which its holder may do.
 */
struct vfs_mount *fd_release_lock(const fd_entry_t *e)
{
    struct vfs_mount *root = vfs_root_mount();

    if (!fd_orphanable(e)) {
        return NULL;
    }
    vfs_ns_lock(root);
    return root;
}

/**
 * Free the node of the KRFFS root that `e` holds, when the node lost its name
 * and `e` is its last holder: a file, or a FIFO whose end or reservation of
 * an open `e` is (`fd_fifo_orphan`). The count of the holders and the reclaim
 * run under the root's namespace lock (`fd_release_lock`). A descriptor in a
 * table stays there, and so among the holders, until the release that calls
 * this ends; a holder kept in a list of its own leaves the list under the
 * same lock, which it took first.
 */
static void fd_release_orphan(fd_entry_t *e)
{
    struct vfs_mount *locked = fd_release_lock(e);
    krffs_node_t *node;
    krffs_node_t head;

    if (!locked) {
        return;
    }
    if (e->type == FD_TYPE_FILE) {
        node = fd_root_node(e);
        if (krffs_node_head(node, &head) == 0 && head.name[0] == '\0' &&
            fd_node_holders(node, e) == 0) {
            fd_free_orphan(e, node);
            e->node = NULL;
            if (e->ofd) {
                e->ofd->vnode = NULL;
            }
        }
    } else {
        fd_fifo_orphan(e);
    }
    vfs_ns_unlock(locked);
}

int fs_node_is_held(const krffs_node_t *node)
{
    return fd_node_holders(node, NULL) > 0;
}

void fs_bind_root_gone(krffs_node_t *node)
{
    struct vfs_mount *root = vfs_root_mount();
    krffs_node_t head;

    if (!krffs_fs || !node || node == krffs_fs->node) {
        return;
    }
    vfs_ns_lock(root);
    if (krffs_node_head(node, &head) == 0 && head.type == KRFFS_RESERVED_NODE &&
        head.name[0] == '\0' && fd_node_holders(node, NULL) == 0) {
        krffs_remove_reserved_node(krffs_fs, node);
    }
    vfs_ns_unlock(root);
}

void fs_node_moved(const krffs_node_t *from, krffs_node_t *to)
{
    if (!from || from == to) {
        return;
    }
    vfs_repoint(vfs_root_mount(), from, to);
}

/**
 * Whether a lock on a file of `mnt` is found by the file's node, on a type
 * whose inode number does not stay with the file: KRFFS, the boot root or a
 * mounted volume, whose node is the file's place, which a growing write can
 * move and `vfs_repoint` moves every holder of; and FAT32 and exFAT, whose
 * node is one record per file while it is held, which a rename updates in
 * place, where the inode number is the file's directory entry.
 */
static int mnt_locks_by_node(const struct vfs_mount *mnt)
{
    return mnt->type == &vfs_krffs_type || mnt->type == &vfs_krffs_volume_type ||
           mnt->type == &vfs_vfat_type || mnt->type == &vfs_exfat_type;
}

/**
 * The key the locks of what `e` is open on are found by (lock.h), for a file
 * of a mounted type, a FIFO among them, its mount and a number that names
 * the file; and for any other descriptor the object it is open on, a pipe, a
 * socket, a device or a terminal, with no mount, so that two opens of one
 * object share their locks as two opens of a file do.
 *
 * A file of KRFFS, FAT32 or exFAT is named by its node as the description
 * has it now, which is the file itself while a description has it; a write
 * that moves a KRFFS node moves the locks with it (`lock_repoint`). Its
 * inode number would not do: the KRFFS root numbers a file by its directory
 * and the hash of its name, which a rename changes and two names can share,
 * a KRFFS volume by the node's offset, which a move changes, and FAT32 and
 * exFAT by the file's directory entry, which a rename changes. A file of
 * another type is named by the inode number its description recorded at
 * the open, which stays with the file.
 */
static void fd_lock_key(const fd_entry_t *e, struct lock_key *key)
{
    key->mnt = NULL;
    key->shown = 0;
    if (e->ofd && e->ofd->vmnt) {
        key->mnt = vfs_mount_base(e->ofd->vmnt);
        key->ino =
            mnt_locks_by_node(e->ofd->vmnt) ? (uint64_t)(uintptr_t)e->ofd->vnode : e->ofd->ino;
        key->shown = e->ofd->ino;
    } else if (e->dev) {
        key->ino = (uintptr_t)e->dev;
    } else if (e->priv) {
        key->ino = (uintptr_t)e->priv;
    } else if (e->sock) {
        key->ino = (uintptr_t)e->sock;
    } else {
        key->ino = (uint64_t)e->type;
    }
}

/** Whether the key of what `e` is open on is its node (`fd_lock_key`),
 * which a KRFFS write moves under the big lock (`vfs_repoint`), so that the
 * key is made under it. */
static int fd_locks_by_node(const fd_entry_t *e)
{
    return e->ofd && e->ofd->vmnt && mnt_locks_by_node(e->ofd->vmnt);
}

/**
 * The flush of a close of the descriptor `e`, a file of a mount whose type
 * has one, FUSE's FLUSH among them, as Linux's `filp_flush` has every close
 * do before the record locks go (`vfs_flush`), with the closing table as
 * the owner of the locks. Under the big lock on a type whose changes need it
 * (`writes_unlocked`). 0, or the error close(2) returns, the descriptor closed
 * all the same.
 */
static int fd_close_flush(const fd_entry_t *e)
{
    int big = !bkl_held() && !vfs_mount_base(e->ofd->vmnt)->type->writes_unlocked, rc;

    if (big) {
        bkl_enter();
    }
    rc = vfs_flush(e->ofd->vmnt, e->ofd->fhandle, current_proc->fds);
    if (big) {
        bkl_exit();
    }
    return rc;
}

/** Whether a close of `e` has a flush to make (`fd_close_flush`). */
static int fd_flushes(const fd_entry_t *e)
{
    return e->type == FD_TYPE_FILE && e->ofd && e->ofd->vmnt &&
           vfs_mount_base(e->ofd->vmnt)->type->ops->flush != NULL;
}

/**
 * Flush what `e` is open on (`fd_close_flush`) and drop the record locks of
 * the calling thread's descriptor table on it, when `e` is one of the
 * table's descriptors, as POSIX has every close do; the table owns them for
 * every thread and process that shares it
 * (`lock.h`), so a close by any of them drops them all. The copy of an entry
 * a file mapping or a message in flight keeps drops neither record locks
 * nor queue notifications. With `installed` set, the caller has claimed
 * a descriptor of its table. Otherwise `fd_in_table` checks the entry.
 * A queue descriptor close cancels the caller's
 * registration even on a duplicated description. No locks go on the close of
 * an O_PATH descriptor, which Linux does not count as a close of the file.
 * The record lock check ends when none exists. Linux's locks_remove_posix looks
 * at the file's list first (fs/locks.c:2617-2631); the list has its own
 * lock, and the big lock is taken only for a file keyed by its node
 * (`fd_locks_by_node`), which a KRFFS write moves under it. A caller that
 * runs beside a lock command of another sharer marks the descriptor
 * closing under the table's lock first, which the command reads after it
 * sets its lock (`fd_lock_still_open`). 0, or the flush's error.
 */
static int fd_close_locks(const fd_entry_t *e, int installed)
{
    struct lock_key key;
    int big, locks = lock_any(), flushes = fd_flushes(e), rc = 0;

    if ((!locks && !flushes && e->ops != &mq_ops) || !e->ofd || (e->flags & FD_FLAG_PATH) ||
        !current_proc || (!installed && !fd_in_table(current_proc->fds, e)))
        return 0;
    if (flushes) {
        rc = fd_close_flush(e);
    }
    if (e->ops == &mq_ops) {
        mq_flush(e);
    }
    if (!locks)
        return rc;
    big = fd_locks_by_node(e);
    if (big) {
        bkl_enter();
    }
    fd_lock_key(e, &key);
    lock_close(&key);
    if (big) {
        bkl_exit();
    }
    return rc;
}

/**
 * Release what the descriptor `e` holds besides its slot and the table's
 * record locks: a node of the KRFFS root that lost its name and has `e` as
 * its last holder, the record of a synthetic directory, the classified path
 * an O_PATH descriptor of a /dev or /proc leaf keeps, the descriptor's
 * socket reference, and an object with operations (a pipe, a terminal, a
 * pty, the framebuffer), and then the descriptor's reference to its
 * description. Every release of a descriptor comes here, most by
 * `fd_release_backing`, so none can miss a kind of backing; the caller then
 * clears the slot with `fd_free_after`, or drops the copy it released, and
 * no longer reads `e->ofd`. May sleep.
 *
 * The record, the path and an object with operations belong to the open
 * file description, which dup, dup2 and fork share by its reference count,
 * so each is released once, when the description's last descriptor closes.
 * Which descriptor is the last is decided in one atomic step on the count
 * (`fd_ofd_unref_unless_last`), since two descriptors of one description
 * may close at once in two tables, one of them without the big lock; the
 * last takes the description's epoll registrations off the queues of what
 * it names (`epoll_release_file`), before the socket's reference goes,
 * releases the objects and then ends the description. The
 * framebuffer's close drops one open description's ownership reference
 * (display/fbdev.c). The socket reference is counted for each descriptor
 * (`socket_ref` on dup and fork) and is dropped every time, the last after
 * the wait SO_LINGER asks for (`socket_close`). No descriptor
 * is both an object with operations and a socket.
 *
 * An orphan, a reserved node no path names, is freed by its last holder,
 * under the root's namespace lock (`fd_release_orphan`). This runs while
 * the closing slot is still populated, which is what the count's `except` is
 * for: the closing descriptor is skipped where it is, so every other release
 * counts it until its own has the lock.
 *
 * Returns the description when `e` was its last descriptor, for the caller to
 * end by `fd_ofd_unref`, or NULL.
 */
static struct open_file *fd_release_held(fd_entry_t *e)
{
    int last;

    fd_release_orphan(e);
    last = e->ofd && !fd_ofd_unref_unless_last(e->ofd);
    if (last) {
        epoll_release_file(e->ofd);
    }
    if (e->type == FD_TYPE_SOCKET && e->sock) {
        socket_close(e->sock);
    }
    if (!last) {
        return NULL;
    }
    if ((e->type == FD_TYPE_SYNTH_DIR || e->type == FD_TYPE_SYNTH_PATH) && e->priv) {
        procfs_owner_drop(e->type == FD_TYPE_SYNTH_DIR ? &((struct synth_dir *)e->priv)->own
                                                       : &((struct synth_path *)e->priv)->own);
        kfree(e->priv);
        e->priv = NULL;
    }
    if (e->ops && e->ops->close) {
        e->ops->close(e);
    }
    return e->ofd;
}

/** Release what `e` holds (`fd_release_held`) and end its description when
 * it was the last descriptor. The caller no longer reads `e->ofd`. May
 * sleep. */
static void fd_release_objects(fd_entry_t *e)
{
    fd_ofd_unref(fd_release_held(e));
}

static const struct vfs_mount *file_type_mount(const fd_entry_t *e);

/**
 * Whether the last release of `e` runs without the big lock: that of a socket
 * of the network, whose references are taken under the lock of a table that
 * has it or by a holder of one (`socket_ref`); of an object
 * marked unlocked (`file_ops_unlocked`) but an end of a FIFO of the KRFFS root,
 * which may be an orphan's last holder; of one whose `close` alone is
 * (FILE_OPS_ENDS_UNLOCKED), and of one with none, as /dev/null; of the
 * console and the mouse, which release nothing; of a file or
 * directory of a type that sets `ends_unlocked`; and of a synthetic directory
 * or node, whose record frees itself. The end of the description judges what
 * it holds itself (`fd_ofd_unref`). It takes no lock.
 */
static int fd_ends_unlocked(const fd_entry_t *e)
{
    const struct vfs_mount *m = file_type_mount(e);

    if (e->node || (e->type == FD_TYPE_PIPE && fd_orphanable(e))) {
        return 0;
    }
    if (e->type == FD_TYPE_SOCKET) {
        return fd_net_unlocked(e);
    }
    if (e->ops) {
        return !e->ops->close || (e->ops->flags & FILE_OPS_ENDS_UNLOCKED) || file_ops_unlocked(e);
    }
    return e->type == FD_TYPE_CONSOLE || e->type == FD_TYPE_MOUSE || e->type == FD_TYPE_SYNTH_DIR ||
           e->type == FD_TYPE_SYNTH_PATH || (m && vfs_mount_base(m)->type->ends_unlocked);
}

/** The big lock is taken as `fd_teardown` takes it: a description that
 * another descriptor has is let go in one atomic step, and the last one of
 * what `fd_ends_unlocked` admits ends without it. */
void fd_peek_drop(struct fd_entry *copy)
{
    int big;

    if (copy->ofd && copy->type != FD_TYPE_SOCKET && !fd_orphanable(copy) &&
        fd_ofd_unref_unless_last(copy->ofd)) {
        return;
    }
    big = !bkl_held() && !fd_ends_unlocked(copy);
    if (big) {
        bkl_enter();
    }
    fd_release_objects(copy);
    if (big) {
        bkl_exit();
    }
}

void fd_release_backing(fd_entry_t *e)
{
    if (e) {
        (void)fd_close_locks(e, 0);
        fd_peek_drop(e);
    }
}

/**
 * A description of the file at `ref` for an address space to keep its
 * program by (`mm_exe_open`): one that opens nothing, as `path_install` makes
 * for O_PATH, with a hold of its own on the node and a reference on the
 * mount, so a volume is not unmounted while a program on it runs, as on
 * Linux; and on a type that keeps a node only while it is open, mounted
 * KRFFS, a pin, so a rename or an unlink leaves the file to it. On the KRFFS
 * root the address space counts as a holder of the node (`fd_node_holders`),
 * and a relocation moves the description's node (`fd_ofd_repoint`). Its
 * inode number is the file's, as an open gives it, which /proc/PID/maps
 * prints for the program's segments. NULL when the heap has no room or the
 * pin fails.
 */
struct open_file *fs_exe_open(const struct vfs_ref *ref)
{
    struct open_file *ofd = fd_ofd_new();
    struct vfs_stat st;

    if (!ofd) {
        return NULL;
    }
    if (!mnt_is_root(ref->mnt) && vfs_pin(ref->mnt, ref->node, &ofd->pin) != 0) {
        fd_ofd_unref(ofd);
        return NULL;
    }
    vfs_ref_hold(ref);
    ofd->vmnt = ref->mnt;
    ofd->vnode = ref->node;
    if (!mnt_is_root(ref->mnt)) {
        ofd->ino = vfs_getattr(ref->mnt, ref->node, &st) == 0 ? st.ino : 0;
    } else {
        ofd->ino = krffs_ino_of(ref->node);
    }
    vfs_desc_open(ref->mnt);
    return ofd;
}

/**
 * Take the lock the release of `ofd`, the description of an address space's
 * program's file, needs, before the address space leaves the list
 * `mm_exe_holds` reads: for a file of the KRFFS root the root's namespace
 * lock, which the unlink and the rename of a file hold while they count its
 * holders and take its name, and which the allocation of an extent holds.
 * Under it no count of the file's holders runs between the address space's
 * leaving and the release, and no allocation takes the extent of a file the
 * release frees while its reclaim sleeps in the page cache. The mount
 * locked, or NULL for a file of another type, whose release needs no lock.
 * The big lock comes with it, which that root's nodes are counted under. May
 * sleep, and so is taken with no namespace lock held.
 */
struct vfs_mount *fs_exe_lock(const struct open_file *ofd)
{
    if (vfs_mount_base(ofd->vmnt) != vfs_root_mount() || ofd->vmnt->type != &vfs_krffs_type) {
        return NULL;
    }
    bkl_enter();
    vfs_ns_lock(vfs_root_mount());
    return vfs_root_mount();
}

/**
 * Let go of `ofd`, the description an address space kept its program's file
 * by, once that address space is off the list `mm_exe_holds` reads, with
 * `locked` held as `fs_exe_lock` returned it: a file of the KRFFS root that
 * lost its name is freed when nothing else holds it, as the release of a
 * file's last descriptor frees one (`fd_release_orphan`, which takes the
 * lock again), at the node the file is at now; then the lock goes, and the
 * description's last reference closes it, before the big lock goes too. May
 * sleep.
 */
void fs_exe_close(struct open_file *ofd, struct vfs_mount *locked)
{
    fd_entry_t e;

    if (locked) {
        k_memset(&e, 0, sizeof(e));
        e.type = FD_TYPE_FILE;
        e.flags = FD_FLAG_PATH;
        e.ofd = ofd;
        if (ofd->vnode != krffs_fs->node) {
            e.node = ofd->vnode;
        }
        fd_release_orphan(&e);
        vfs_ns_unlock(locked);
    }
    fd_ofd_unref(ofd);
    if (locked) {
        bkl_exit();
    }
}

/** Whether the operations of `entry` work at its description's offset
 * (FILE_OPS_POSITIONED): 1 or 0. */
static int ops_positioned(const fd_entry_t *entry)
{
    return entry->ops && (entry->ops->flags & FILE_OPS_POSITIONED) != 0;
}

/** Whether pread64 can read `entry` at an offset, or it is a stream that
 * pread64 refuses with -ESPIPE: a pipe, a socket, a terminal or
 * pseudoterminal, the mouse, a device other than a raw window, the log,
 * /dev/null, /dev/zero and /dev/full or one whose operations are
 * FILE_OPS_POSITIONED, and an anonymous object with no
 * `llseek`. 1 or 0. Asked once, for FD_MODE_PREAD (`fd_mode`). */
static int pio_seekable_of(fd_entry_t *entry)
{
    if (entry->type == FD_TYPE_DEVICE) {
        return devfs_fd_is_raw(entry) || devfs_fd_log_size(entry, NULL) ||
               devfs_lseek_zero(entry) || ops_positioned(entry);
    }
    if (entry->type == FD_TYPE_ANON) {
        return entry->ops && entry->ops->llseek;
    }
    return entry->type == FD_TYPE_FILE || entry->type == FD_TYPE_DIR ||
           entry->type == FD_TYPE_SYNTH_DIR || entry->type == FD_TYPE_PROC ||
           entry->type == FD_TYPE_FRAMEBUFFER;
}

/**
 * Whether an ops-backed read or write of `entry` holds its description for
 * its length, as lseek holds it to move the offset. A raw disk window's
 * transfer uses `raw_offset`; a /proc file's the offset, a byte of its text
 * or an address of /proc/PID/mem; and a log device's the offset, a byte of
 * the kernel log's ring or of the screen log's text
 * (`devfs_fd_moves_offset`); and the framebuffer's the offset, a byte of
 * its pixels; and one whose operations are FILE_OPS_POSITIONED the
 * offset. Each may sleep before it sets the offset past
 * what it moved, in a disk request, or in a fault on the caller's buffer or
 * in bringing in a page of a process; a debugfs file's, whose operations
 * are its registrant's, may too. A seek through a descriptor that
 * shares the description must wait for it or be lost, and a second transfer
 * must wait to start from where the first leaves the offset. Linux holds
 * such a file's position lock across read, write and lseek alike. pread64
 * and pwrite64 hold nothing, since they work on a copy (`pio_view`).
 * Asked once, for FD_MODE_POS_HELD (`fd_mode`).
 */
static int ops_offset_moves(const fd_entry_t *entry)
{
    return devfs_fd_moves_offset((fd_entry_t *)(uintptr_t)entry) || entry->type == FD_TYPE_PROC ||
           entry->type == FD_TYPE_FRAMEBUFFER || entry->type == FD_TYPE_FILE ||
           ops_positioned(entry);
}

/**
 * The FD_MODE_* bits of `e` (fd.h), decided now from its type, object,
 * device row and mounts, which stay as the open set them while it is open,
 * as Linux's do_dentry_open sets f_mode and FMODE_STREAM, and
 * FMODE_UNSIGNED_OFFSET is set by the open of /dev/mem and /proc/PID/mem:
 * whether pread64 takes it (`pio_seekable_of`); whether a read or write
 * checks its end at an offset, which a stream and a directory do not; which
 * offset, a raw window's own or the description's; whether that offset is
 * unsigned; whether an ops-backed transfer holds the description
 * (`ops_offset_moves`); and whether a read, and a write, runs without the
 * big lock: an object `file_ops_unlocked` admits and a socket of the network
 * (`fd_net_unlocked`), a file or directory `file_vfs_unlocked` admits and an
 * object whose table sets FILE_OPS_READS_UNLOCKED for a read, and a file
 * `file_vfs_writes_unlocked` admits and an object whose table sets
 * FILE_OPS_WRITES_UNLOCKED for a write.
 */
static uint32_t fd_mode_of(fd_entry_t *e)
{
    uint32_t mode = FD_MODE_SET;
    int unlocked = file_ops_unlocked(e) || fd_net_unlocked(e);

    if (pio_seekable_of(e)) {
        mode |= FD_MODE_PREAD;
        if (e->ofd && e->type != FD_TYPE_DIR && e->type != FD_TYPE_SYNTH_DIR) {
            mode |= FD_MODE_POS;
        }
    }
    if (devfs_fd_is_raw(e)) {
        mode |= FD_MODE_RAW_POS;
    }
    if (procfs_is_mem(e) || devfs_fd_is_mem(e)) {
        mode |= FD_MODE_UNSIGNED;
    }
    if (ops_offset_moves(e)) {
        mode |= FD_MODE_POS_HELD;
    }
    if (unlocked || file_vfs_unlocked(e) || (e->ops && (e->ops->flags & FILE_OPS_READS_UNLOCKED))) {
        mode |= FD_MODE_READ_FREE;
    }
    if (unlocked || file_vfs_writes_unlocked(e) ||
        (e->ops && (e->ops->flags & FILE_OPS_WRITES_UNLOCKED))) {
        mode |= FD_MODE_WRITE_FREE;
    }
    return mode;
}

/**
 * The FD_MODE_* bits of `e`, decided by the first call that asks
 * (`fd_mode_of`) and kept in the entry for the rest. Two sharers of a table
 * that ask at once each store the same word, so the store takes no lock; a
 * copy of the entry made before it decides again.
 */
static uint32_t fd_mode(const fd_entry_t *e)
{
    uint32_t mode = e->mode;

    if (!(mode & FD_MODE_SET)) {
        mode = fd_mode_of((fd_entry_t *)(uintptr_t)e);
        ((fd_entry_t *)(uintptr_t)e)->mode = mode;
    }
    return mode;
}

/** Whether pread64 can read `entry` at an offset, or it is a stream that
 * pread64 refuses with -ESPIPE (`pio_seekable_of`): FD_MODE_PREAD. 1 or 0. */
static int pio_seekable(fd_entry_t *entry)
{
    return (fd_mode(entry) & FD_MODE_PREAD) != 0;
}

/**
 * Whether a transfer of `count` bytes at `pos` of `entry` would end past
 * 2^63-1, which Linux's rw_verify_area refuses with EINVAL: 1 or 0. `count`
 * is the request before its cut at USER_RW_MAX. /proc/PID/mem and /dev/mem
 * take unsigned offsets, as Linux's FMODE_UNSIGNED_OFFSET makes them, and
 * are never refused; a NULL `entry` is a directory, whose offsets are
 * signed.
 */
static int rw_end_past(fd_entry_t *entry, uint64_t pos, uint64_t count)
{
    const uint64_t max = 0x7FFFFFFFFFFFFFFFull;

    if (entry && (fd_mode(entry) & FD_MODE_UNSIGNED)) {
        return 0;
    }
    return pos > max || count > max - pos;
}

/**
 * Check a read or write of `count` bytes, the request before its cut, at
 * the offset of the description `entry` is open on: -EINVAL when its end
 * would pass 2^63-1 (`rw_end_past`), as Linux's ksys_read and ksys_write
 * check every file that is not a stream through rw_verify_area, or 0. Only
 * a descriptor with FD_MODE_POS has an offset to check: a stream, what
 * pread64 refuses, has none, and a directory's is its listing's cursor,
 * whose read is -EISDIR. A raw window moves an offset of its own,
 * `raw_offset` (FD_MODE_RAW_POS). A NULL `entry` passes.
 * The callers ask before the transfer, for Linux's order of errors, and the
 * transfer asks again under the description's lock, since a sharer's seek
 * can move the offset while the buffer is faulted in (`file_read`).
 */
static int32_t rw_offset_end(fd_entry_t *entry, size_t count)
{
    const uint64_t max = 0x7FFFFFFFFFFFFFFFull;
    uint32_t mode;
    uint64_t pos;

    if (!entry) {
        return 0;
    }
    mode = fd_mode(entry);
    if (!(mode & FD_MODE_POS) || (mode & FD_MODE_UNSIGNED)) {
        return 0;
    }
    pos = (mode & FD_MODE_RAW_POS) ? entry->ofd->raw_offset : entry->ofd->offset;
    return pos > max || (uint64_t)count > max - pos ? -EINVAL : 0;
}

/** The description an ops-backed read or write of `entry` holds for its
 * length (FD_MODE_POS_HELD, `ops_offset_moves`), or NULL. */
static struct open_file *ops_offset_held(fd_entry_t *entry)
{
    return (fd_mode(entry) & FD_MODE_POS_HELD) ? entry->ofd : NULL;
}

/** Dispatch an ops-backed write, holding the description of one whose write
 * uses its offset (`ops_offset_held`); -EBADF for a descriptor not open for
 * writing, and -EINVAL for an object without a write, such as an epoll set,
 * as Linux's vfs_write tests FMODE_CAN_WRITE after FMODE_WRITE, or for an
 * end of `asked` bytes, the request before its cut, past 2^63-1 at the
 * offset the held description has under its lock (`rw_offset_end`), which a
 * sharer's seek may have moved since the caller's check. */
static int32_t write_ops(fd_entry_t *entry, const char __user *buf, uint32_t count, size_t asked)
{
    struct open_file *held = ops_offset_held(entry);
    int32_t rc;

    if (!(entry->flags & FD_FLAG_WRITE)) {
        return -EBADF;
    }
    if (held) {
        fd_ofd_lock(held);
        if (rw_offset_end(entry, asked) != 0) {
            fd_ofd_unlock(held);
            return -EINVAL;
        }
    }
    rc = entry->ops->write ? entry->ops->write(entry, buf, count) : -EINVAL;
    if (held) {
        fd_ofd_unlock(held);
    }
    return rc;
}

static int write_kill_setid(struct open_file *ofd);
static void attr_told_desc(struct open_file *ofd, uint32_t mask, int self);

/** Take the big lock unless the caller holds it: 1 when taken, for
 * `big_give`, as a write of a file `file_vfs_writes_unlocked` admits takes
 * it for the steps that still need it. */
static int big_take(void)
{
    if (bkl_held()) {
        return 0;
    }
    bkl_enter();
    return 1;
}

/** Give back the big lock `big_take` took when `taken` says it did. */
static void big_give(int taken)
{
    if (taken) {
        bkl_exit();
    }
}

/** Whether the file or directory that the description `ofd` is open on, which
 * may be NULL, needs the big lock: that of a KRFFS, whose node moves under it,
 * so that `ofd->vnode` too is read with it held. */
static int ofd_big(const struct open_file *ofd)
{
    return ofd && ofd->vmnt && !vfs_attrs_unlocked(ofd->vmnt);
}

/** Report the events `mask` of the description `ofd` to inotify, only when a
 * watch may want one of them (`inotify_desc_wanted`), under inotify's own lock:
 * a file's number and directory the description has, and a device's node is
 * asked for its own (`vfs_getattr_any`). */
static void desc_told(struct open_file *ofd, uint32_t mask)
{
    if (inotify_desc_wanted(ofd, mask)) {
        inotify_desc(ofd, mask);
    }
}

/**
 * Whether the caller's RLIMIT_FSIZE refuses a truncate(2) that sets the size
 * of the file of `ofd` to `end` bytes: `vfs_newsize_ok` of the file's size,
 * which refuses growth past the limit alone. The caller holds the lock that
 * covers a change of the file's size (`file_lock`, or `size_ns_lock` on a
 * type that takes neither it nor the description's namespace lock), so that
 * the size read here is the size changed. A size that cannot be read is
 * that error.
 */
static int32_t fsize_growth_refused(const struct open_file *ofd, uint64_t end)
{
    unsigned long limit = current_proc->rlim[RLIM_FSIZE].cur;
    struct vfs_stat st;
    int32_t rc;

    if (limit == RLIM_INFINITY || end <= limit) {
        return 0;
    }
    rc = vfs_getattr(ofd->vmnt, ofd->vnode, &st);
    if (rc != 0) {
        return rc;
    }
    return vfs_newsize_ok(st.size, end);
}

/** The part of `count` bytes written at `pos` that the caller's
 * RLIMIT_FSIZE lets the file take: `count`, less, or 0 from the limit on. */
static uint32_t fsize_fit(uint64_t pos, uint32_t count)
{
    unsigned long limit = current_proc->rlim[RLIM_FSIZE].cur;

    if (limit == RLIM_INFINITY) {
        return count;
    }
    if (pos >= limit) {
        return 0;
    }
    return (uint64_t)count > limit - pos ? (uint32_t)(limit - pos) : count;
}

/**
 * Whether a change of a file on `mnt` takes the file's lock
 * (`vfs_node_lock`) of its own: on a type that locks each file
 * (`file_locked`), and on one that gives a file's write lock without
 * (`lock_write`), an overlay, FAT32 and exFAT, where it is the mount's
 * namespace lock, which no description's lock takes with it since the reads go
 * without. FUSE has neither: a write to a server that does not answer keeps
 * back no other file's.
 */
static int file_locks_changes(const struct vfs_mount *mnt)
{
    return vfs_file_locked(mnt) || vfs_mount_base(mnt)->type->ops->lock_write;
}

/**
 * Take the locks of the file the description `ofd` is open on for a write
 * or a change of its size, on a type whose changes take them
 * (`file_locks_changes`), into `file`:
 * its write lock (`vfs_write_lock`), held to the end of the call, and then
 * its node lock (`vfs_node_lock`), which a write lets go around a fault on
 * its buffer (`file_write_pieces`). 1 when taken, which `file_unlock` gives
 * back, and 0 on any other type, whose description lock and namespace lock
 * cover the change. The caller holds the description's lock, which comes
 * first, and no node lock of a regular file.
 */
static int file_lock(const struct open_file *ofd, struct vfs_ref *file)
{
    file->mnt = ofd->vmnt;
    file->node = ofd->vnode;
    if (!file_locks_changes(ofd->vmnt)) {
        return 0;
    }
    vfs_write_lock(file);
    vfs_node_lock(file);
    return 1;
}

/** Give back the locks `file_lock` took when `own` says it did. */
static void file_unlock(const struct vfs_ref *file, int own)
{
    if (own) {
        vfs_node_unlock(file);
        vfs_write_unlock(file);
    }
}

/**
 * Take the namespace lock of the mount of `ofd` for a change of the file's
 * size on a type that neither takes it with the description's lock
 * (`ns_serialised`) nor locks the file (`file_lock`), such as an mqueue. Held
 * from before the size is read for the RLIMIT_FSIZE check to after the change,
 * it keeps another truncation from moving the size between the two, as Linux
 * holds the inode's lock across both (fs/open.c:63 in 6.12). 1 when taken,
 * which `size_ns_unlock` gives back, and 0 on any other type. The caller holds
 * the description's lock, which comes first.
 */
static int size_ns_lock(const struct open_file *ofd)
{
    if (ofd->vmnt->type->ns_serialised || file_locks_changes(ofd->vmnt)) {
        return 0;
    }
    vfs_ns_lock(ofd->vmnt);
    return 1;
}

/** Give back the lock `size_ns_lock` took when `held` says it did. */
static void size_ns_unlock(const struct open_file *ofd, int held)
{
    if (held) {
        vfs_ns_unlock(ofd->vmnt);
    }
}

/* The file lock and per-operation append choice of one write or vector. */
/**
 * Whether O_DIRECT through `ofd` goes to the device: the description has
 * it and its file is on a type whose O_DIRECT reads and writes the medium
 * (VFS_DIRECT_SECTOR), so that a read goes around the file page cache, a
 * write ends with the file's data on the medium, and neither leaves a copy
 * in the buffer cache (`vfs_uncache`). On tmpfs O_DIRECT changes nothing, as
 * on Linux, whose tmpfs keeps its files in the page cache whatever the
 * flag says.
 */
static int direct_to_device(const struct open_file *ofd)
{
    return ofd->vmnt && (ofd->status_flags & OFD_DIRECT) &&
           vfs_mount_base(ofd->vmnt)->type->direct_io == VFS_DIRECT_SECTOR;
}

/**
 * Whether an O_DIRECT read or write through `ofd` of `count` bytes at `pos`
 * of its file, from or into the caller's address `addr`, breaks the
 * alignment the device asks (`direct_to_device`): each of the three a
 * multiple of the sector, as Linux's `iomap_dio_bio_iter` answers -EINVAL
 * for an offset or a length off the logical block and a buffer off the
 * device's DMA alignment, a sector on most devices. A count of 0 is never
 * misaligned. 1 or 0.
 */
static int direct_misaligned(const struct open_file *ofd, uintptr_t addr, uint32_t count,
                             uint64_t pos)
{
    if (count == 0 || !direct_to_device(ofd)) {
        return 0;
    }
    return ((addr | (uintptr_t)count) & (BLOCK_SECTOR_SIZE - 1u)) != 0 ||
           (pos & (BLOCK_SECTOR_SIZE - 1u)) != 0;
}

/**
 * Whether an O_DIRECT read through `ofd` at `pos` into the `count` elements
 * of `iov`, which break the device's alignment (`direct_misaligned`,
 * `direct_iov_misaligned`), is refused, with its answer in `*answer`: 0 at
 * or past the end of the file, as Linux's `iomap_dio_rw` returns there
 * before it looks at the alignment, or getattr's error; else -EINVAL, but
 * for a read the type checks only where it meets the medium
 * (`vfs_data_at`), as Linux's ext2 zeroes a hole without the check
 * (`iomap_dio_hole_iter`) and asks it of the rest of the read from the
 * first block it maps (`iomap_dio_bio_iter`): such a read goes on when it
 * meets no block before the end of the file, or meets the first at a
 * sector with the rest of the vector, each address and length, and its
 * end, on sectors too. An empty element counts for nothing. 1 or 0.
 */
static int direct_read_refused(const struct open_file *ofd, const struct kernel_iovec *iov,
                               int count, uint64_t pos, int32_t *answer)
{
    const uint64_t mask = BLOCK_SECTOR_SIZE - 1u;
    struct vfs_stat st;
    uint64_t want = 0, end, data, skip;
    int32_t rc = vfs_getattr(ofd->vmnt, ofd->vnode, &st);
    int i;

    if (rc != 0 || pos >= st.size) {
        *answer = rc;
        return 1;
    }
    for (i = 0; i < count; i++) {
        want += iov[i].iov_len;
    }
    end = want < st.size - pos ? pos + want : st.size;
    *answer = -EINVAL;
    data = vfs_data_at(ofd->vmnt, ofd->fhandle, pos, end);
    if (data >= end) {
        return 0;
    }
    if (((data | (pos + want)) & mask) != 0) {
        return 1;
    }
    skip = data - pos;
    for (i = 0; i < count; i++) {
        uint64_t len = iov[i].iov_len;

        if (skip >= len) {
            skip -= len;
            continue;
        }
        if ((((uint64_t)iov[i].iov_base + skip) | (len - skip)) & mask) {
            return 1;
        }
        skip = 0;
    }
    return 0;
}

/**
 * Whether a vector of `count` elements `iov` for an O_DIRECT read or write
 * through `ofd` has an element whose address or length breaks the device's
 * alignment (`direct_misaligned`), which Linux's `iov_iter_alignment`
 * finds before any element moves; an empty element counts for nothing, as
 * there. The offset is checked at each element. 1 or 0.
 */
static int direct_iov_misaligned(const struct open_file *ofd, const struct kernel_iovec *iov,
                                 int count)
{
    int i;

    for (i = 0; i < count; i++) {
        if (direct_misaligned(ofd, iov[i].iov_base, (uint32_t)iov[i].iov_len, 0)) {
            return 1;
        }
    }
    return 0;
}

struct file_write_state {
    struct vfs_ref file;
    int own;    /* nonzero when the type's file lock is held */
    int append; /* end-of-file placement without changing O_APPEND */
    /* The bytes [lo, hi) of the file the call wrote, for the uncache of an
     * O_DIRECT write (`write_synced`); lo above hi before the first. */
    uint64_t lo, hi;
};

/* The most bytes one piece of a write to a file whose pages mappings hold
 * copies from the caller (`file_write_piece`). */
#define WRITE_SNAPSHOT_BYTES 4096u

/* The kernel copy a write to a file whose pages mappings hold is made from
 * (`file_write_piece`): a heap buffer of WRITE_SNAPSHOT_BYTES, made at the
 * first such piece, or `small` when the heap has no room; and what the
 * last piece did. */
struct write_snap {
    uint8_t *buf;  /* NULL until the first piece that needs a copy */
    uint32_t size; /* the bytes `buf` holds */
    /* The last piece was copied and the file system wrote all it was given,
     * so the next piece follows at once. */
    int next;
    uint8_t small[256];
};

/**
 * One piece of a write, `len` bytes of the caller's memory at `from` to `pos`.
 * When mappings hold pages of the file (`filemap_disk_mapped`), asked under the
 * file's lock, which keeps a no true until it is let go, since a page joins a
 * file's pages only under that lock, at most the size of `snap`'s buffer is
 * copied into it, up to the first page of the caller's that is not there, as
 * ext2 copies a piece; the file is written from that copy and the same bytes
 * put into the file's pages (`filemap_disk_written`), so that every byte the
 * file system accepts is in the pages before the lock goes, with no read and no
 * failure path, and no write-back of a page can put older bytes over the write.
 * Otherwise the file system copies from the caller itself. `snap` says what the
 * piece did. Returns the bytes written, 0 when the caller's first page was not
 * there, or the write's error.
 */
static int32_t file_write_piece(const struct open_file *ofd, uintptr_t from, uint32_t len,
                                uint64_t pos, struct write_snap *snap)
{
    uint32_t take;
    int32_t n;

    snap->next = 0;
    if (!filemap_disk_mapped(ofd->vmnt, ofd->ino)) {
        return vfs_write(ofd->vmnt, ofd->fhandle, (const char *)from, len, pos);
    }
    if (!snap->buf) {
        snap->buf = kmalloc(WRITE_SNAPSHOT_BYTES);
        snap->size = snap->buf ? WRITE_SNAPSHOT_BYTES : (uint32_t)sizeof(snap->small);
        snap->buf = snap->buf ? snap->buf : snap->small;
    }
    take = len < snap->size ? len : snap->size;
    take -= (uint32_t)copy_from_buffer(snap->buf, (const void *)from, take, BUFFER_NOFAULT);
    if (take == 0) {
        return 0;
    }
    n = vfs_write(ofd->vmnt, ofd->fhandle, snap->buf, take, pos);
    if (n > 0) {
        filemap_disk_written(ofd->vmnt, ofd->ino, pos, snap->buf, (uint32_t)n);
    }
    snap->next = n > 0 && (uint32_t)n == take;
    return n;
}

/**
 * The writes of `file_write`: `count` bytes of `buf` from `*pos`, which
 * moves past each piece written. Before each piece the file's lock is asked
 * whether mappings hold pages of the file (`file_write_piece`), since a
 * fault while the lock was let go may have brought one in: when they do,
 * the piece is written from a kernel copy of the caller's bytes, which the
 * pages take too, in pieces of at most WRITE_SNAPSHOT_BYTES, a heap
 * buffer's or a smaller stack buffer's when the heap has no room. Returns
 * the bytes written, or the first write's error when none were.
 *
 * On a type whose changes take the file's locks (`file_locks_changes`),
 * `state` names the file whose locks the caller holds (`file_lock`), with `own`
 * clear on another type. The file system
 * brings no page of `buf` in (BUFFER_NOFAULT) and answers a short count at the
 * first that is not there, 0 bytes when that is the first, since a fault under
 * the node's lock could wait for another file's node lock. The write then goes
 * on from there until every byte has moved or the type answers an error, as
 * Linux's generic_perform_write faults the buffer in and goes on under the
 * inode's lock (mm/filemap.c in 6.12), with the node's lock let go while the
 * rest is brought in. The file's write lock stays held throughout, so no other
 * write, truncation or fallocate of the file comes between two pieces, and the
 * end an append found stays the end. A rest that cannot be brought in ends the
 * write with the bytes moved, or -EFAULT for none, and a SIGKILL with them, or
 * -EINTR, as Linux's loop stops on `fatal_signal_pending`.
 */
static int32_t file_write_pieces(fd_entry_t *entry, struct file_write_state *state,
                                 const char __user *buf, uint32_t count, uint64_t *pos)
{
    struct open_file *ofd = entry->ofd;
    uintptr_t from = (__force uintptr_t)buf;
    struct write_snap snap;
    uint32_t done = 0;
    int32_t n;

    snap.buf = NULL;
    for (;;) {
        n = file_write_piece(ofd, from + done, count - done, *pos, &snap);
        if (n > 0) {
            done += (uint32_t)n;
            *pos += (uint64_t)n;
        }
        if (n < 0 || done == count) {
            break;
        }
        if (snap.next) {
            continue;
        }
        if (!state->own) {
            break;
        }
        if (current_proc->sig_pending & KSIG_BIT(SIGKILL)) {
            n = -EINTR;
            break;
        }
        vfs_node_unlock(&state->file);
        n = vm_prefault_range(from + done, count - done, 0) ? 0 : -EFAULT;
        vfs_node_lock(&state->file);
        if (n == 0) {
            n = write_kill_setid(entry->ofd);
        }
        if (n != 0) {
            break;
        }
    }
    if (snap.buf && snap.buf != snap.small) {
        kfree(snap.buf);
    }
    return done > 0 ? (int32_t)done : n;
}

/**
 * Whether `mnt` shows the halted KRFFS root (`krffs_root_halted`), the root
 * itself or a bind of it: a file system turned read-only, whose changes of
 * attributes and W_OK are -EROFS before any permission check, as Linux
 * answers for a read-only file system.
 */
static int halted_root_mount(struct vfs_mount *mnt)
{
    return mnt_is_root(vfs_mount_base(mnt)) && krffs_root_halted();
}

/**
 * Write with the description and the locks in `state` already held. Its
 * `own` says the type uses a file lock; `append` is the operation's final
 * end-placement choice, independent of the shared O_APPEND flag. The caller
 * has faulted in the buffer; a later fault lets the file's node lock go and
 * takes it again, with its write lock held, through file_write_pieces.
 * Return bytes or a negative errno,
 * the getattr's error among them when the end of an append cannot be read,
 * and -EINVAL for an O_DIRECT write the device cannot take as it is
 * (`direct_misaligned`). The bytes written widen the range in `state`.
 * A caller without privilege clears the file's set-id bits before a byte
 * is written, as Linux's file_remove_privs does, and a clear that fails is
 * the write's error with nothing written (`write_kill_setid`).
 *
 * On a type whose changes do not take the file's lock
 * (`file_locks_changes`) the description's lock orders
 * only the writes through that description, so an append there, and a
 * write to a file shared mappings hold, takes the mount's namespace lock
 * (`vfs_node_lock`) from before the size is read to after the bytes are
 * written: another open's append then waits and finds the new end. A caller
 * that SIGKILL kept from the lock writes nothing (-EINTR), since the end it
 * read could be another's by the time its bytes come there. The type's own
 * write takes the same lock again, which its holder may.
 */
static int32_t file_write_locked(fd_entry_t *entry, const char __user *buf, uint32_t count,
                                 const uint64_t *at, struct file_write_state *state)
{
    struct open_file *ofd = entry->ofd;
    int append = state->append;
    int held = !state->own && (append || filemap_disk_mapped(ofd->vmnt, ofd->ino));
    uint64_t pos, start;
    int32_t written;

    if (held && vfs_node_lock_killable(&state->file) != 0) {
        return -EINTR;
    }
    pos = at ? *at : ofd->offset;
    if (append) {
        struct vfs_stat vst;
        int rc = vfs_getattr(ofd->vmnt, ofd->vnode, &vst);

        if (rc != 0) {
            written = rc;
            goto out;
        }
        pos = vst.size;
    }
    if (count > 0 && vfs_fsize_refused(pos + 1) != 0) {
        written = -EFBIG;
        goto out;
    }
    count = fsize_fit(pos, count);
    if (direct_misaligned(ofd, (__force uintptr_t)buf, count, pos)) {
        written = -EINVAL;
        goto out;
    }
    start = pos;
    written = count != 0 ? write_kill_setid(ofd) : 0;
    if (written == 0) {
        written = file_write_pieces(entry, state, buf, count, &pos);
    }
    if (written > 0) {
        state->lo = start < state->lo ? start : state->lo;
        state->hi = start + (uint64_t)written > state->hi ? start + (uint64_t)written : state->hi;
    }
out:
    if (held) {
        vfs_node_unlock(&state->file);
    }
    if (written > 0 && !at) {
        ofd->offset = pos;
    }
    return written;
}

static long sync_entry(fd_entry_t *e,
                       int (*sync_op)(struct vfs_mount *mnt, void *handle, uint32_t *seen));

/**
 * The end of a write of `written` bytes, or of its -errno, through `entry`:
 * on a description opened with O_SYNC the file synced as fsync syncs it,
 * and with O_DSYNC as fdatasync does, as Linux's `generic_write_sync`
 * (include/linux/fs.h), which syncs the range written where this syncs the
 * file. An O_DIRECT write to the device (`direct_to_device`) is synced as
 * O_DSYNC asks, so that its data is on the medium when the call returns,
 * as Linux's direct write puts it there, and the cache then lets go of the
 * range `state` recorded (`vfs_uncache`). The caller holds no lock of the
 * write's. Returns `written`, or the sync's -errno.
 */
static long write_synced(fd_entry_t *entry, long written, const struct file_write_state *state)
{
    struct open_file *ofd = entry->ofd;
    uint32_t st = ofd ? ofd->status_flags : 0u;
    int direct = ofd && direct_to_device(ofd);
    long rc;

    if (written <= 0 || (!(st & OFD_DSYNC) && !direct)) {
        return written;
    }
    rc = sync_entry(entry, (st & OFD_SYNC) == OFD_SYNC ? vfs_fsync : vfs_fdatasync);
    if (rc >= 0 && direct && state->lo < state->hi) {
        vfs_uncache(ofd->vmnt, ofd->fhandle, state->lo, state->hi - state->lo);
    }
    return rc < 0 ? rc : written;
}

/**
 * Write `count` bytes of user buffer `buf` to the file of a mounted type or
 * of the KRFFS root that `entry` is open on: at the description's offset,
 * which moves past what was written, or at `*at` for pwrite64, which leaves
 * it where it was. At the description's offset the end of `asked` bytes,
 * the request before its cut at USER_RW_MAX, is checked again under the
 * description's lock (`rw_offset_end`), since a sharer may have moved the
 * offset while the buffer was faulted in, as Linux checks it under the
 * position lock; `asked` is unused with `at`.
 *
 * Returns the bytes written, or a negative errno: -EBADF for a descriptor
 * not open for writing or not on a file of a mount, -EFAULT, -EBUSY, -EFBIG,
 * -EINVAL for that end past 2^63-1, or the file system's error. Takes the
 * description's lock, then the file's (`vfs_node_lock`): always on a type
 * whose changes take it (`file_locks_changes`), and on another, where it is
 * the mount's namespace lock, for an O_APPEND write and for a file shared
 * mappings hold; each from before the size O_APPEND reads to after the
 * write. May sleep.
 *
 * With O_APPEND every write lands at the current end of the file, whatever
 * the offset says and whatever `at` asks for, as Linux's pwrite does. The
 * file system reads the user buffer directly, so its pages are range-checked
 * and faulted in first, and where the file's lock is always taken brought in
 * again with the file's node lock let go and its write lock held when one
 * goes, before or after bytes have moved, and the write goes on
 * (`file_write_pieces`). A file
 * that backs a loop device is reached through that device and nowhere else,
 * since the file system mounted on it may not have its image change
 * underneath, and is -EBUSY: that is asked before the description is locked
 * and again under the lock, since an attachment can publish itself while
 * this call waits for the lock. A nonempty write clears the applicable
 * set-id bits before storing data (`write_kill_setid`). A write to a file
 * whose pages shared mappings hold uses a kernel copy of the caller's
 * bytes, which the pages take under the file's lock, held from before the
 * write, so that no write-back of the pages comes between the two
 * (`file_write_piece`). Under
 * RLIMIT_FSIZE a write that would pass the limit writes what fits, and one
 * that starts at it fails (`vfs_fsize_refused`).
 *
 * A file `file_vfs_writes_unlocked` admits is written without the big lock,
 * under the description's lock and the file's, as Linux's
 * generic_file_write_iter writes under the inode's lock alone
 * (mm/filemap.c:4191-4206 in 6.12): the type takes the big lock where it
 * still needs it, and this call takes it for the signal and the set-id
 * change, and inotify's report.
 * On an O_SYNC or O_DSYNC description the write ends with the file's sync
 * (`write_synced`), with every lock of the write let go.
 */
static int32_t file_write(fd_entry_t *entry, const char __user *buf, uint32_t count,
                          const uint64_t *at, size_t asked)
{
    struct open_file *ofd = entry->ofd;
    struct file_write_state state;
    int32_t written;

    if (!(entry->flags & FD_FLAG_WRITE)) {
        return -EBADF;
    }
    if (!ofd || !ofd->vmnt) {
        return -EBADF;
    }
    if (!user_buffer_ok((__force uintptr_t)buf, count, 0)) {
        return -EFAULT;
    }
    if (loop_backs(ofd->vmnt, ofd->vnode)) {
        return -EBUSY;
    }
    fd_ofd_lock(ofd);
    if (!at && rw_offset_end(entry, asked) != 0) {
        fd_ofd_unlock(ofd);
        return -EINVAL;
    }
    state.own = file_lock(ofd, &state.file);
    state.append = (ofd->status_flags & OFD_APPEND) != 0;
    state.lo = ~(uint64_t)0;
    state.hi = 0;
    if (loop_backs(ofd->vmnt, ofd->vnode)) {
        file_unlock(&state.file, state.own);
        fd_ofd_unlock(ofd);
        return -EBUSY;
    }
    written = file_write_locked(entry, buf, count, at, &state);
    file_unlock(&state.file, state.own);
    fd_ofd_unlock(ofd);
    if (written > 0) {
        desc_told(ofd, IN_MODIFY);
    }
    return (int32_t)write_synced(entry, written, &state);
}

/**
 * Write the `count` elements of the imported vector `iov` to the console
 * through the console descriptor `entry`, for writev(2), and a vector of
 * one for `write_entry`.
 *
 * The bytes go through the terminal's output processing (OPOST and ONLCR,
 * so a bare newline becomes CR LF on the screen and on the serial line), a
 * piece at a time (`tty_write_user`). A fault on the user buffer ends the
 * write with the bytes already written, or -EFAULT when there are none.
 * While output is stopped, by VSTOP under IXON or by TCOOFF, the write
 * waits for it to restart, or returns the bytes written, or -EAGAIN when
 * none, on a nonblocking description, as Linux's n_tty_write. A hangup of
 * the description, at the end of the session's leader or by vhangup(2),
 * before the call or during it, ends it with the bytes written or -EIO, but
 * on a description of the console's own (`tty_console`). The write holds
 * the console's write lock (`tty_write_lock`) across the whole vector, as
 * Linux's tty_write holds atomic_write_lock over its iterator: another
 * writer waits for it, or takes -EAGAIN when nonblocking, and a termios
 * change that waits for output lands between writes. Before each 2 KiB
 * chunk of the vector, under the lock, the write checks TOSTOP as Linux's
 * n_tty_write does. If set for a background group of the console's
 * session, SIGTTOU goes to the group, and the write returns any bytes
 * already written or -EINTR. A process blocking or ignoring SIGTTOU
 * writes freely, and an orphaned group gets -EIO when no bytes were
 * written (`tty_job_check`).
 */
static int32_t console_writev(fd_entry_t *entry, const struct kernel_iovec *iov, int count)
{
    int nonblock = entry->ofd && (entry->ofd->status_flags & OFD_NONBLOCK);
    const uint32_t *opened =
        entry->ofd && !entry->ofd->tty_console ? &entry->ofd->tty_hangups : NULL;
    int32_t rc, total = 0;
    int i;

    if (!(entry->flags & FD_FLAG_WRITE)) {
        return -EBADF;
    }
    if (fd_tty_hung(entry)) {
        return -EIO;
    }
    rc = tty_write_lock(&console_tty, nonblock, opened);
    if (rc != 0) {
        return rc;
    }
    if (console_tty.ldisc.tio.c_lflag & TOSTOP) {
        rc = tty_job_check(&console_tty, SIGTTOU);
        if (rc != 0) {
            tty_write_unlock(&console_tty);
            return rc;
        }
    }
    for (i = 0; i < count; i++) {
        uint32_t offset = 0;

        while (offset < iov[i].iov_len) {
            uint32_t used = (uint32_t)total % TTY_WRITE_CHUNK;
            uint32_t chunk = TTY_WRITE_CHUNK - used;
            uint32_t left = (uint32_t)iov[i].iov_len - offset;

            if (total > 0 && used == 0 && (console_tty.ldisc.tio.c_lflag & TOSTOP)) {
                rc = tty_job_check(&console_tty, SIGTTOU);
                if (rc != 0) {
                    goto out;
                }
            }
            if (chunk > left) {
                chunk = left;
            }
            rc = tty_write_user(&console_tty, (const char __user *)(iov[i].iov_base + offset),
                                chunk, nonblock, opened);
            if (rc > 0) {
                total += rc;
            }
            if (rc < (int32_t)chunk) {
                goto out;
            }
            offset += chunk;
        }
    }
out:
    tty_write_unlock(&console_tty);
    return total > 0 ? total : rc;
}

/** Write `count` bytes of `buf` to the console through `entry`: a vector of
 * one element (`console_writev`). */
static int32_t console_write(fd_entry_t *entry, const char __user *buf, uint32_t count)
{
    struct kernel_iovec one;

    one.iov_base = (__force uintptr_t)buf;
    one.iov_len = count;
    return console_writev(entry, &one, 1);
}

/** Check a scalar I/O request before its count is cut at USER_RW_MAX.
 * Return -EFAULT for a range outside user memory and the current kernel
 * caller's window, then -EINVAL for a count negative as the kernel's
 * ssize_t, or 0. This is Linux's access_ok and rw_verify_area order;
 * neither check touches the buffer. */
static int32_t rw_buffer_range(uintptr_t addr, size_t count)
{
    if (!user_span_ok(addr, count) && !proc_window_covers(current_proc, addr, count)) {
        return -EFAULT;
    }
    return (long)count < 0 ? -EINVAL : 0;
}

/** Check the descriptor's write access before its buffer or vector.
 * Return -EBADF for a missing descriptor, O_PATH, no write access or an
 * unsupported kind, -EINVAL for an object without a write method, or 0.
 * A socket's send checks its protocol after this, as Linux's does. */
static int32_t write_allowed(const fd_entry_t *entry)
{
    if (!entry || (entry->flags & FD_FLAG_PATH)) {
        return -EBADF;
    }
    if (entry->ops) {
        if (!(entry->flags & FD_FLAG_WRITE)) {
            return -EBADF;
        }
        return entry->ops->write ? 0 : -EINVAL;
    }
    if (entry->type == FD_TYPE_SOCKET) {
        return entry->sock ? 0 : -EBADF;
    }
    if (entry->type == FD_TYPE_CONSOLE) {
        return (entry->flags & FD_FLAG_WRITE) ? 0 : -EBADF;
    }
    if (entry->type == FD_TYPE_FILE) {
        return (entry->flags & FD_FLAG_WRITE) && entry->ofd && entry->ofd->vmnt ? 0 : -EBADF;
    }
    return -EBADF;
}

/**
 * Write up to `requested` bytes of user buffer `buf` to descriptor
 * `entry`, the caller's lookup, which may be NULL.
 *
 * The shared body of write(2) and of each element of writev(2). Returns the
 * bytes written or a negative errno: -EBADF for a descriptor that is not
 * open, not open for writing, or of a kind with no write, and -EINVAL for
 * one open for writing whose object has no write method (`write_ops`).
 * After those checks, rw_buffer_range checks the original range and count,
 * and rw_offset_end the end at the description's offset, -EINVAL past
 * 2^63-1, before USER_RW_MAX limits the transfer.
 *
 * It dispatches by backing kind. An object with operations (a pipe, a terminal,
 * a pty, a device) writes through them once `write_ops` has checked that the
 * descriptor was opened for writing, as Linux does. A stream socket's send
 * copies from the user buffer itself and sleeps for room in its ring unless the
 * description is non-blocking, and its EPIPE posts SIGPIPE (`stream_writev`). A
 * UDP socket sends to the peer it connected to, -EDESTADDRREQ without one, and
 * a datagram past 65535 bytes is -EMSGSIZE; a raw, packet or netlink socket
 * sends as `socket_writev` says. A file of a mount or of the KRFFS root is
 * `file_write`'s. The framebuffer has operations of its own (display/fbdev.c),
 * and the console is `console_write`'s.
 */
static int32_t write_entry(fd_entry_t *entry, const char __user *buf, size_t requested)
{
    struct kernel_iovec one;
    uint32_t count;
    int32_t rc;

    if (!current_proc) {
        return -ESRCH;
    }

    rc = write_allowed(entry);
    if (rc != 0) {
        return rc;
    }
    rc = rw_buffer_range((__force uintptr_t)buf, requested);
    if (rc == 0) {
        rc = rw_offset_end(entry, requested);
    }
    if (rc != 0) {
        return rc;
    }
    count = USER_RW_LEN(requested);

    if (entry->ops) {
        return write_ops(entry, buf, count, requested);
    }

    if (entry->type == FD_TYPE_SOCKET) {
        if (!entry->sock) {
            return -EBADF;
        }
        one.iov_base = (__force uintptr_t)buf;
        one.iov_len = count;
        return socket_writev(entry, &one, 1);
    }

    if (entry->type == FD_TYPE_CONSOLE) {
        return console_write(entry, buf, count);
    }

    if (entry->type == FD_TYPE_FILE) {
        return file_write(entry, buf, count, NULL, requested);
    }

    return -EBADF;
}

/**
 * Whether descriptor `entry`, NULL for one that is not open, takes a write,
 * asked without writing, for a writev(2) of no bytes, which Linux answers with
 * 0 once the file is known to be open for writing and to have a write
 * (`vfs_writev`), never calling the write itself: /dev/full and an unconnected
 * datagram socket return 0 there. Returns 0, or -EBADF for a descriptor that is
 * not open, is an O_PATH one, is not open for writing, or is of a kind with no
 * write, and -EINVAL for one open for writing whose object has no write method,
 * as an epoll set has none, which Linux tests after the mode (FMODE_CAN_WRITE):
 * the refusals `write_entry` gives before it writes.
 */
static int32_t write_check(const fd_entry_t *entry)
{
    return current_proc ? write_allowed(entry) : -ESRCH;
}

static int size_guarded(struct vfs_mount *mnt, void *node);
static int ofd_append_only(const struct open_file *ofd);
static int fd_change_lock(int fd);
static int fd_leaves_first(const fd_entry_t *e);
static int rw_call_lock(const fd_entry_t *e, uint32_t free);

/**
 * Clear set-id bits according to `write_kill_setid` once the file system has
 * taken the length, so that a refused one, a sealed memfd's among them, changes
 * neither the mode nor the change time, as in Linux's shmem_setattr and
 * notify_change; a clear that fails is the answer, the length set. Ask whether
 * the file backs a loop device before taking the description's lock and again
 * under it, since an attachment can publish itself while the call waits. Shared
 * mappings lose pages past the new end (`filemap_file_truncated`), under the
 * file's lock on a type whose changes take it (`file_lock`), so that no
 * write-back of a mapped page past the new end comes between the two and no
 * fault brings one in again. A length that grows the file past the caller's
 * RLIMIT_FSIZE is -EFBIG with SIGXFSZ, judged under the same locks
 * (`fsize_growth_refused`), or under the namespace lock on another type
 * (`size_ns_lock`); a shrink is never refused. 0 or a negative errno.
 */
static long ftruncate_fd(int fd, long long length)
{
    fd_entry_t *entry;
    struct vfs_ref file;
    int own, ns;
    int rc, kill = 0;

    if (!current_proc) {
        return -ESRCH;
    }
    if (length < 0) {
        return -EINVAL;
    }
    entry = fd_get(current_proc->fds, fd);
    if (!entry || (entry->flags & FD_FLAG_PATH)) {
        return -EBADF;
    }
    if (!(entry->flags & FD_FLAG_WRITE) ||
        (entry->type != FD_TYPE_FILE && !mq_fd_ref(entry, NULL))) {
        return -EINVAL;
    }
    if (!entry->ofd || !entry->ofd->vmnt) {
        return -EBADF;
    }
    if (size_guarded(entry->ofd->vmnt, entry->ofd->vnode)) {
        return -EPERM;
    }
    if (loop_backs(entry->ofd->vmnt, entry->ofd->vnode)) {
        return -EBUSY;
    }
    fd_ofd_lock(entry->ofd);
    own = file_lock(entry->ofd, &file);
    if (loop_backs(entry->ofd->vmnt, entry->ofd->vnode)) {
        file_unlock(&file, own);
        fd_ofd_unlock(entry->ofd);
        return -EBUSY;
    }
    ns = size_ns_lock(entry->ofd);
    rc = fsize_growth_refused(entry->ofd, (uint64_t)length);
    if (rc == 0) {
        rc = vfs_truncate(entry->ofd->vmnt, entry->ofd->fhandle, (uint64_t)length, 1);
    }
    if (rc == 0) {
        kill = write_kill_setid(entry->ofd);
    }
    size_ns_unlock(entry->ofd, ns);
    if (rc == 0 && own) {
        filemap_file_truncated(entry->ofd->vmnt, entry->ofd->ino, (uint64_t)length);
    }
    file_unlock(&file, own);
    fd_ofd_unlock(entry->ofd);
    if (rc == 0) {
        if (!own) {
            filemap_file_truncated(entry->ofd->vmnt, entry->ofd->ino, (uint64_t)length);
        }
        desc_told(entry->ofd, IN_MODIFY);
    }
    return rc != 0 ? rc : kill;
}

/**
 * Truncate the file of descriptor `fd` to `length` bytes, for ftruncate(2)
 * and ftruncate64(2): `ftruncate_fd`, under the big lock unless the
 * descriptor names a file `file_vfs_writes_unlocked` admits, which is
 * truncated under its description's lock and its own, as Linux's
 * do_ftruncate truncates under the inode's lock (fs/open.c:63-65 in 6.12),
 * the type taking the big lock where it still needs it. Returns as
 * `ftruncate_fd` does.
 */
long ksys_ftruncate(int fd, long long length)
{
    int big = fd_change_lock(fd);
    long rc = ftruncate_fd(fd, length);

    big_give(big);
    return rc;
}

/** ftruncate(2) takes fd and length, the length a signed register's worth,
 * so of 32 bits on i686, whose ftruncate64 is in arch/i686/sys_ia32.c; it
 * returns as `ksys_ftruncate` does. */
long sys_ftruncate(isr_params_t *params)
{
    return ksys_ftruncate((int)SC_ARG(params, 0), SC_SIGNED(params, 1));
}

/** write(2) takes fd, buf and the raw count, which write_entry checks
 * before cutting it at Linux's MAX_RW_COUNT; the bytes written, or -errno.
 * The descriptor is looked up once, as Linux's ksys_write looks it up with
 * fdget_pos, and the call holds the big lock unless its mode says its
 * writes run without it (FD_MODE_WRITE_FREE, `rw_call_lock`). */
long sys_write(isr_params_t *params)
{
    fd_entry_t *e = current_proc ? fd_get(current_proc->fds, (int)SC_ARG(params, 0)) : NULL;
    int big = rw_call_lock(e, FD_MODE_WRITE_FREE);
    long rc = write_entry(e, (const char __user *)SC_ARG(params, 1), SC_ARG(params, 2));

    file_ops_unlock(big);
    return rc;
}

/** Element `i` of the vector of struct iovec at `uvec`, in the caller's
 * layout, as Linux's iovec_from_user reads it: two 32-bit words for an i386
 * call on the x86-64 kernel (`in_compat_syscall`), whose length is then never
 * past 0xFFFFFFFF. 0, or -EFAULT. */
int iov_fetch(struct kernel_iovec *iov, uintptr_t uvec, uint32_t i)
{
    if (in_compat_syscall()) {
        uint32_t w[2];

        if (copy_from_user(w, (const void __user *)(uvec + (uintptr_t)i * sizeof(w)), sizeof(w)) !=
            0) {
            return -EFAULT;
        }
        iov->iov_base = w[0];
        iov->iov_len = w[1];
        return 0;
    }
    return copy_from_user(iov, (const void __user *)(uvec + (uintptr_t)i * sizeof(*iov)),
                          sizeof(*iov)) != 0
               ? -EFAULT
               : 0;
}

/**
 * Check the `count` elements of the vector at `uvec` as Linux's
 * __import_iovec does, and return their total, cut at MAX_RW_COUNT
 * (USER_RW_MAX), or -errno. Every length is checked first: one negative as
 * the caller's ssize_t, which for an i386 call (`in_compat_syscall`) is one
 * past 0x7FFFFFFF, is -EINVAL. Then each range must end in user space
 * (`user_span_ok`), its whole length for a vector of several elements and
 * its length cut to USER_RW_MAX for one alone, as Linux's import_ubuf cuts
 * first, or the answer is -EFAULT; the element that crosses USER_RW_MAX is
 * cut there and those after it to 0. With `prefault` 0 or 1 each element's
 * cut bytes must also be readable, or writable, and are faulted in
 * (`user_buffer_ok`), or the answer is -EFAULT, so that a transfer that
 * cannot be undone meets a bad buffer before a byte moves; -1 skips this.
 * With `iov` not NULL, it holds `count` elements and gets them, cut. An
 * unreadable vector is -EFAULT. It may sleep.
 */
long iov_import(struct kernel_iovec *iov, uintptr_t uvec, int count, int prefault)
{
    struct kernel_iovec one;
    uint32_t total = 0;
    int pass, i;

    for (pass = 0; pass < 2; pass++) {
        for (i = 0; i < count; i++) {
            struct kernel_iovec *e = iov ? &iov[i] : &one;
            unsigned long len;

            if ((pass == 0 || !iov) && iov_fetch(e, uvec, (uint32_t)i) != 0) {
                return -EFAULT;
            }
            if ((long)e->iov_len < 0 || (in_compat_syscall() && e->iov_len > 0x7FFFFFFFu)) {
                return -EINVAL;
            }
            if (pass == 0) {
                continue;
            }
            len = count == 1 ? USER_RW_LEN(e->iov_len) : e->iov_len;
            if (!user_span_ok(e->iov_base, len)) {
                return -EFAULT;
            }
            if (len > USER_RW_MAX - total) {
                len = USER_RW_MAX - total;
            }
            if (prefault >= 0 && len > 0 && !user_buffer_ok(e->iov_base, len, prefault)) {
                return -EFAULT;
            }
            e->iov_len = len;
            total += (uint32_t)len;
        }
    }
    return (long)total;
}

/** The bytes of a vector of `count` bytes that a tmpfs file sealed against
 * growth lets in, into `*room`, before any element is written: the whole
 * 2 MiB chunks before its end once the vector would pass it
 * (`tmpfs_grow_room`), as Linux writes a vector as one stream in such
 * chunks. `pos` is its start unless `append` asks for the end. The caller
 * holds the mount's namespace lock or takes the vector element by element.
 * Return 0, -EPERM when no byte fits, or getattr's error. Other file types
 * have no seals, and `*room` is `count` for them. */
static int32_t iov_seal_grow(const struct open_file *ofd, uint64_t pos, uint32_t count, int append,
                             uint32_t *room)
{
    struct vfs_stat st;
    int rc;

    *room = count;
    if (!count || ofd->vmnt->type != &vfs_tmpfs_type ||
        !(tmpfs_seals(ofd->vnode) & TMPFS_SEAL_GROW)) {
        return 0;
    }
    rc = vfs_getattr(ofd->vmnt, ofd->vnode, &st);
    if (rc != 0) {
        return rc;
    }
    if (append) {
        pos = st.size;
    }
    *room = tmpfs_grow_room(pos, count, st.size);
    return *room == 0 ? -EPERM : 0;
}

/**
 * Write the `iovcnt` elements of the vector at `iov_user`, which
 * `iov_import` checked, to `entry`, one at a time by `write_entry`, and return
 * the bytes written. A short write ends the call, as writev does. A fault
 * or a failed write ends the call too: with the error when nothing was
 * written yet, and otherwise with the bytes before it, as a short write
 * does, since a caller that retried after the error would write those bytes
 * again. No more than `cap` bytes are written, the total `iov_import` gave
 * or less, which ends the call as a short write does.
 */
static int32_t writev_elements(fd_entry_t *entry, uintptr_t iov_user, int iovcnt, uint32_t cap)
{
    struct kernel_iovec iov;
    int32_t total = 0;
    int i;

    for (i = 0; i < iovcnt && (uint32_t)total < cap; i++) {
        uint32_t len;
        int32_t r;

        if (iov_fetch(&iov, iov_user, (uint32_t)i) != 0) {
            return (total > 0) ? total : -EFAULT;
        }
        if (iov.iov_len == 0) {
            continue;
        }
        len = iov.iov_len < cap - (uint32_t)total ? (uint32_t)iov.iov_len : cap - (uint32_t)total;
        if (!user_access_ok(iov.iov_base, len)) {
            return (total > 0) ? total : -EFAULT;
        }
        r = write_entry(entry, (const char __user *)iov.iov_base, len);
        if (r < 0) {
            return (total > 0) ? total : r;
        }
        total += r;
        if ((uint32_t)r < iov.iov_len) {
            break;
        }
    }

    return total;
}

/**
 * Whether the vector of `count` elements at `iov_user`, for a readv,
 * writev, preadv or pwritev through the held descriptor `entry` at `pos`
 * (-1 for its offset), breaks the alignment O_DIRECT asks of a block node
 * (`devfs_fd_direct_misaligned`), which Linux checks over the whole vector
 * before a byte moves (block/fops.c: `blkdev_dio_invalid`), after it cuts
 * the vector at the device's end (`blkdev_read_iter`,
 * `blkdev_write_iter`). A transfer at or past the end, of a device whose
 * size cannot be read, or with an element that cannot be fetched is left to
 * the transfer, which answers it. 1 or 0.
 */
static int block_vec_misaligned(fd_entry_t *entry, uintptr_t iov_user, int count, long long pos)
{
    struct kernel_iovec iov;
    uint64_t at, size, left;
    int i;

    if (!entry || !entry->ofd || !(entry->ofd->status_flags & OFD_DIRECT) ||
        !devfs_fd_raw_size(entry, &size)) {
        return 0;
    }
    at = pos == -1 ? entry->ofd->raw_offset : (uint64_t)pos;
    if (at >= size) {
        return 0;
    }
    left = size - at;
    if (devfs_fd_direct_misaligned(entry, 0, BLOCK_SECTOR_SIZE, at)) {
        return 1;
    }
    for (i = 0; i < count && left > 0; i++) {
        uint32_t len;

        if (iov_fetch(&iov, iov_user, (uint32_t)i) != 0) {
            return 0;
        }
        len = (uint64_t)iov.iov_len < left ? (uint32_t)iov.iov_len : (uint32_t)left;
        if (devfs_fd_direct_misaligned(entry, iov.iov_base, len, 0)) {
            return 1;
        }
        left -= len;
    }
    return 0;
}

/** Whether a held descriptor is a file of a mount, whose vectors go
 * through `iov_file_write` under one lock. */
static int iov_mount_file(const fd_entry_t *entry)
{
    return entry && entry->type == FD_TYPE_FILE && !entry->ops && entry->ofd && entry->ofd->vmnt;
}

/** Whether a held descriptor selects the mounted-file vector append path. */
static int iov_append_file(const fd_entry_t *entry)
{
    return iov_mount_file(entry) && (entry->ofd->status_flags & OFD_APPEND);
}

/** Write a copied user vector under the file's lock, as defined below. */
static long iov_file_write(fd_entry_t *entry, uintptr_t addr, int count, long long pos, int append);

/** Read a copied user vector under the description's lock, as defined
 * below. */
static long iov_file_read(fd_entry_t *entry, uintptr_t addr, int count, long long pos);

/** Cut an imported vector to the prefix the caller can reach, as defined
 * below. */
static uint32_t iov_prefix(struct kernel_iovec *iov, int count, int into);

/** Import the vector once and write it whole to a terminal, the console
 * (`console_writev`) or a pty slave (`pty_slave_writev`), under its write lock,
 * to a pty master, under the pair's lock (`pty_master_writev`), or to a pipe
 * end as one write (`pipe_writev`), a Unix socket as one send (`unix_writev`),
 * a socket of the network in one hold of it, a stream's bytes in order and any
 * other's as one message (`socket_writev`), a tap as one frame (`tap_writev`),
 * /dev/kmsg as one record (`kmsg_writev`), or /dev/fuse as one reply
 * (`fuse_device_writev`). `entry` is held and open for writing, and `count` is
 * in range. Return the bytes written or an import, allocation or write
 * error. */
static long writev_whole(fd_entry_t *entry, uintptr_t addr, int count)
{
    struct kernel_iovec local[8], *iov = local;
    long rc;

    if (count > (int)(sizeof(local) / sizeof(local[0]))) {
        iov = kmalloc((size_t)count * sizeof(*iov));
        if (!iov) {
            return -ENOMEM;
        }
    }
    rc = iov_import(iov, addr, count, -1);
    if (rc > 0 && tap_is(entry)) {
        rc = tap_writev(entry, iov, count, (uint32_t)rc);
    } else if (rc > 0 && fuse_device_is(entry)) {
        rc = fuse_device_writev(entry, iov, count, (uint32_t)rc);
    } else if (rc > 0) {
        if (entry->type == FD_TYPE_SOCKET) {
            rc = socket_writev(entry, iov, count);
        } else if (entry->type == FD_TYPE_CONSOLE) {
            rc = console_writev(entry, iov, count);
        } else if (pty_slave_tty(entry)) {
            rc = pty_slave_writev(entry, iov, count);
        } else if (entry->type == FD_TYPE_PTM) {
            rc = pty_master_writev(entry, iov, count);
        } else if (entry->type == FD_TYPE_UNIX) {
            rc = unix_writev(entry, iov, count, (uint32_t)rc);
        } else if (kmsg_is(entry)) {
            rc = kmsg_writev(iov, count);
        } else {
            rc = pipe_writev(entry, iov, count);
        }
    }
    if (iov != local) {
        kfree(iov);
    }
    return rc;
}

/**
 * writev(2) takes the descriptor `entry`, NULL for one that is not open, the
 * vector and its count. A file of a mount is written under its description's
 * lock, held across the vector and the check of the vector's end at the offset,
 * as Linux holds f_pos_lock, and a vector that would grow a sealed tmpfs file
 * is cut to the whole 2 MiB chunks before its end (`iov_file_write`). A
 * terminal, the console or a pty slave, and a pty master import the vector once
 * and hold their write lock across it, as Linux's tty_write holds
 * atomic_write_lock over its iterator, and a pipe end takes it as one write, as
 * Linux's `pipe_write` takes it; /dev/kmsg makes one record of it; a socket of
 * any kind sends the vector as one send, as Linux's sock_write_iter does, and
 * /dev/fuse takes it as one reply, as Linux's fuse_dev_write does
 * (`writev_whole`). Otherwise elements are written in order
 * (`writev_elements`). The vector is checked whole first (`iov_import`), and
 * its total cut at MAX_RW_COUNT. The descriptor is checked before the count and
 * the vector, as Linux tests FMODE_WRITE first, and a vector of no bytes then
 * returns 0 without a write (`write_check`). Returns the bytes written, or a
 * negative errno: -EBADF or -EINVAL for a descriptor `write_check` refuses,
 * -EINVAL for a count below 0 or past IOV_MAX_LOCAL, a negative length or a
 * total whose end at the description's offset passes 2^63-1 (`rw_offset_end`),
 * -EFAULT for a vector or a range outside user space, -EPERM for a vector of
 * which the seal lets no byte in, or a transfer error when no byte was written.
 * A buffer fault after a positive transfer returns the bytes written before the
 * fault.
 */
static long writev(fd_entry_t *entry, uintptr_t iov_user, int iovcnt)
{
    long wanted;
    int32_t rc;

    rc = write_check(entry);
    if (rc != 0) {
        return rc;
    }
    if (iovcnt < 0 || iovcnt > IOV_MAX_LOCAL) {
        return -EINVAL;
    }
    if (entry && (entry->type == FD_TYPE_PTM || entry->type == FD_TYPE_UNIX || pipe_is(entry) ||
                  tap_is(entry) || fuse_device_is(entry) || entry->type == FD_TYPE_CONSOLE ||
                  pty_slave_tty(entry) || kmsg_is(entry) ||
                  (entry->type == FD_TYPE_SOCKET && entry->sock && !entry->ops))) {
        return writev_whole(entry, iov_user, iovcnt);
    }
    if (iov_mount_file(entry)) {
        return iov_file_write(entry, iov_user, iovcnt, -1,
                              (entry->ofd->status_flags & OFD_APPEND) != 0);
    }
    wanted = iov_import(NULL, iov_user, iovcnt, -1);
    if (wanted <= 0) {
        return wanted;
    }
    rc = rw_offset_end(entry, (size_t)wanted);
    if (rc != 0) {
        return rc;
    }
    if (block_vec_misaligned(entry, iov_user, iovcnt, -1)) {
        return -EINVAL;
    }
    return writev_elements(entry, iov_user, iovcnt, (uint32_t)wanted);
}

/** writev(2): the descriptor, vector and count in the caller's registers,
 * under the big lock where a write(2) of the descriptor takes it
 * (`rw_call_lock`), as Linux's vfs_writev takes no lock that vfs_write does
 * not. The descriptor is looked up once, so that a dup2 by another sharer of
 * the table cannot put a file that needs the lock in its place after that
 * choice. */
long sys_writev(isr_params_t *params)
{
    fd_entry_t *e = current_proc ? fd_get(current_proc->fds, (int)SC_ARG(params, 0)) : NULL;
    int big = rw_call_lock(e, FD_MODE_WRITE_FREE);
    long rc = writev(e, SC_ARG(params, 1), (int)SC_ARG(params, 2));

    file_ops_unlock(big);
    return rc;
}

/* Linux open flags */
#define O_APPEND 02000 /* every write lands at end-of-file */

#define O_CREAT 0100

#define O_EXCL 0200

#define O_TRUNC 01000

#define O_NONBLOCK 04000 /* a would-block operation returns -EAGAIN */

#define O_DIRECTORY 0200000 /* the target must be a directory (else -ENOTDIR) */

#define O_NOFOLLOW 0400000 /* a symbolic link at the end answers -ELOOP */

#define O_CLOEXEC 02000000 /* close-on-exec: the fd is dropped across execve */

#define O_PATH 010000000 /* a descriptor that names a file and opens nothing */

#define O_ACCMODE 3 /* the access mode's two bits */

#define O_DIRECT 040000 /* reads and writes go around the file's cache */

/* Linux's __O_TMPFILE, which O_TMPFILE pairs with O_DIRECTORY: a file with
 * no name in the directory the path names. */
#define O_TMPFILE_BIT 020000000

/* Special dir fd for the openat family: resolve relative to the current dir. */
#define AT_FDCWD (-100)

#define AT_SYMLINK_NOFOLLOW 0x100

#define AT_SYMLINK_FOLLOW 0x400 /* linkat: follow a symlink source */

#define AT_EMPTY_PATH 0x1000 /* *at: operate on the dirfd itself */

#define AT_EACCESS 0x200 /* faccessat2: judge by the effective ids */

#define AT_NO_AUTOMOUNT 0x800 /* fstatat: accepted and meaningless here */

/* The file type bits of a mode, as st_mode has them. */
#define S_IFMT   0170000
#define S_IFSOCK 0140000
#define S_IFREG  0100000
#define S_IFBLK  0060000
#define S_IFDIR  0040000
#define S_IFCHR  0020000
#define S_IFIFO  0010000

/**
 * Put `base` and a slash in front of the relative path of `len` bytes in
 * `buf`, in place: the join of a directory and a name below it.
 *
 * `base` is "/" or "/a/b" with no trailing slash, and not inside `buf`; the
 * root puts the slash alone in front. Returns the new length, or
 * -ENAMETOOLONG when the whole does not fit `size`.
 */
static int path_prepend(char *buf, uint32_t size, uint32_t len, const char *base)
{
    uint32_t blen = (uint32_t)k_strlen(base);

    if (blen <= 1) {
        blen = 0;
    }
    if (blen + 1 + len + 1 > size) {
        return -ENAMETOOLONG;
    }
    k_memmove(buf + blen + 1, buf, len + 1);
    k_memcpy(buf, base, blen);
    buf[blen] = '/';
    return (int)(blen + 1 + len);
}

/**
 * Whether the working directory `at`, which the caller holds, has been removed
 * while it was one: its node has no name left, which a type reports as a link
 * count of 0.
 */
static int cwd_removed(const struct vfs_ref *at)
{
    struct vfs_stat st;

    return at->mnt && at->node && vfs_getattr(at->mnt, at->node, &st) == 0 && st.nlink == 0;
}

/**
 * Take a name off the removed working directory's path, the first `blen`
 * bytes of `path`, for each `..` the relative path after it begins with.
 *
 * The walk of the joined path would fail at the removed directory's name,
 * where Linux climbs from the directory to the parent it had, so `cd ..`
 * leaves a directory removed under the shell. The parent is the one the
 * path names, which is the one it had unless a directory above was renamed.
 */
static void removed_cwd_parents(char *path, uint32_t blen)
{
    const char *rest = path + blen + 1;
    uint32_t keep = blen;

    while (rest[0] == '.' && rest[1] == '.' && (rest[2] == '/' || rest[2] == '\0')) {
        while (keep > 0 && path[keep - 1] != '/') {
            keep--;
        }
        if (keep > 0) {
            keep--;
        }
        rest += 2;
        while (*rest == '/') {
            rest++;
        }
    }
    if (rest != path + blen + 1) {
        path[keep] = '/';
        k_memmove(path + keep + 1, rest, k_strlen(rest) + 1);
    }
}

/**
 * Collapse `.` and `..` in an absolute path that a physical walk has just
 * resolved, for the working directory's string: after the walk succeeded,
 * every `..` names the parent the walk climbed to. `path` must start with
 * '/'; the output never grows, so the rewrite is in place.
 */
static void collapse_dots(char *path)
{
    int out = 1;
    const char *p = path + 1;

    while (*p) {
        const char *comp;
        int clen, i;

        while (*p == '/') {
            p++;
        }
        if (!*p) {
            break;
        }
        comp = p;
        p += k_part_len(p);
        clen = (int)(p - comp);
        if (clen == 1 && comp[0] == '.') {
            continue;
        }
        if (clen == 2 && comp[0] == '.' && comp[1] == '.') {
            while (out > 1 && path[out - 1] != '/') {
                out--;
            }
            if (out > 1) {
                out--;
            }
            continue;
        }
        if (out > 1) {
            path[out++] = '/';
        }
        for (i = 0; i < clen; i++) {
            path[out++] = comp[i];
        }
    }
    path[out] = '\0';
}

int canonicalize_abs(char *path)
{
    int out = 1;
    const char *p = path + 1;

    while (*p) {
        const char *comp;
        int clen;

        while (*p == '/') {
            p++;
        }
        if (!*p) {
            break;
        }
        comp = p;
        p += k_part_len(p);
        clen = (int)(p - comp);

        if (clen == 1 && comp[0] == '.') {
            continue;
        }
        if (out > 1) {
            path[out++] = '/';
        }
        if (path + out != comp) {
            k_memmove(path + out, comp, (uint32_t)clen);
        }
        out += clen;
    }
    path[out] = '\0';
    return out;
}

/**
 * A NULL node is the root directory, or a file of another type, and needs no
 * check. Two shapes of node are live: an orphan, which no path names and which
 * nothing frees while the descriptor holds it; and a named node, which must
 * still resolve back to itself. Anything else, a node no longer reserved or a
 * name that resolves elsewhere or is too long to build, is a descriptor whose
 * file went away by a route that did not count the holders.
 *
 * The check does not tell a freed node from another file the allocator later
 * placed at the same address. The lifetime rule makes that case impossible for
 * every regular-file descriptor: no address a descriptor has is handed out
 * while it has it. A directory is checked the same way, though `rmdir` fails on
 * one a description has: one that fails the check was removed by a route that
 * did not look for its descriptors. A read that fails at any step, the
 * header's, the path's or the walk back, is -EIO, never taken for a file
 * that went away.
 */
int fd_node_check(fd_entry_t *entry)
{
    char path[256];
    krffs_node_t *node = entry->node;
    krffs_node_t head;
    int rc;

    if (node == NULL) {
        return 0;
    }
    if (krffs_node_head(node, &head) != 0) {
        return -EIO;
    }
    if (head.type != KRFFS_RESERVED_NODE) {
        return -EBADF;
    }
    if (head.name[0] == '\0') {
        return 0;
    }
    rc = krffs_node_path(node, path, sizeof(path));
    if (rc != 0) {
        return rc == -EIO ? -EIO : -EBADF;
    }
    if (krffs_resolve_err(path, &rc) != node) {
        return rc == -EIO ? -EIO : -EBADF;
    }
    return 0;
}

/** Whether `path` is `root`, a path of `rl` bytes, or a path below it. */
static int path_under(const char *path, const char *root, uint32_t rl)
{
    uint32_t i;

    if (rl <= 1) {
        return 1;
    }
    for (i = 0; i < rl; i++) {
        if (path[i] != root[i]) {
            return 0;
        }
    }
    return path[rl] == '/' || path[rl] == '\0';
}

/** Take the path `root` of a process's root off the front of `path`, which
 * becomes "/" for the root itself: 0, or -ENOENT for a place outside it. */
static int32_t path_cut_root(char *path, const char *root)
{
    uint32_t rl = (uint32_t)k_strlen(root);

    if (!path_under(path, root, rl)) {
        return -ENOENT;
    }
    if (rl > 1) {
        k_memmove(path, path + rl, k_strlen(path + rl) + 1);
        if (path[0] == '\0') {
            path[0] = '/';
            path[1] = '\0';
        }
    }
    return 0;
}

/**
 * The path of the calling process's root from the root of the mount table,
 * into `root`, a path page: "/" for a process chroot has given no root of
 * its own.
 *
 * The root is held while its path is rebuilt from its volume, which may
 * sleep: a thread that shares the directories (CLONE_FS) may chroot meanwhile
 * and let the old root go, and a pivot_root of another process may move it.
 * Returns 0; -EBUSY for a root on a mount being unmounted; or the error
 * `vfs_node_path` gives for the root. Needs no big lock.
 */
static int32_t root_global(char *root)
{
    struct vfs_ref r;
    int32_t rc;

    if (!current_proc || !current_proc->fs->root_mnt) {
        root[0] = '/';
        root[1] = '\0';
        return 0;
    }
    rc = vfs_root_take(&r);
    if (rc == 0) {
        rc = vfs_node_path_unlocked(r.mnt, r.node, root, VFS_PATH_MAX);
        vfs_ref_release(&r);
    }
    return rc;
}

/**
 * Make `path`, a path from the root of the mount table, the path the calling
 * process has for the same place from the root chroot gave it: the root's
 * own path (`root_global`) comes off the front, and the root itself is "/".
 * A process with no root of its own keeps `path` as it is. Returns 0;
 * -ENOENT for a place outside the process's root, which no path of the
 * process reaches; -ENOMEM; or `root_global`'s error.
 */
static int32_t path_in_root(char *path)
{
    char *root;
    int32_t rc;

    if (!current_proc || !current_proc->fs->root_mnt) {
        return 0;
    }
    root = path_buf_get();
    if (!root) {
        return -ENOMEM;
    }
    rc = root_global(root);
    if (rc == 0) {
        rc = path_cut_root(path, root);
    }
    path_buf_put(root);
    return rc;
}

/** `path_in_root`, but for a place outside the process's root, when
 * `outside` is not NULL, `path` stays as it is and `*outside` is set. */
static int32_t path_in_root_at(char *path, int *outside)
{
    int32_t rc = path_in_root(path);

    if (rc == -ENOENT && outside) {
        *outside = 1;
        rc = 0;
    }
    return rc;
}

/**
 * Whether the canonical path `path` is "/" and names the root of the mount
 * table, which it does for a process chroot has not given a root of its
 * own; the stat calls report that directory without a walk.
 */
static int names_tree_root(const char *path)
{
    return path[0] == '/' && path[1] == '\0' && (!current_proc || !current_proc->fs->root_mnt);
}

/**
 * Whether the working directory's path `cwd` is outside the process's root:
 * it then begins with two slashes and is its path from the root of the mount
 * table, as fchdir to a descriptor opened before a chroot or a pivot_root
 * leaves it (`sys_fchdir`). A path the walk takes with two slashes starts at
 * the root of the mount table.
 */
static int cwd_outside(const char *cwd)
{
    return cwd[0] == '/' && cwd[1] == '/';
}

/** Rebuild a synthetic directory's path on its held mount. */
static int fd_synth_dir_path(fd_entry_t *entry, char *out, uint32_t cap, int *outside)
{
    struct synth_dir *sd = (struct synth_dir *)entry->priv;

    int pid, tid, r;

    if (!sd) {
        return -EBADF;
    }
    if (sd->view.pidns_ino && entry->ofd && entry->ofd->synth_mnt) {
        struct vfs_mount *mnt = entry->ofd->synth_mnt;
        const char *place = rcu_dereference(const char, mnt->covered_path);
        uint32_t prefix = (uint32_t)k_strlen(place);

        if (prefix + 2 >= cap) {
            return -ENAMETOOLONG;
        }
        k_memcpy(out, place, prefix);
        out[prefix] = '/';
        r = procfs_dir_relative(sd, mnt, out + prefix + 1, (int)(cap - prefix - 1));
        if (r < 0) {
            return r;
        }
        if (r == 1 && out[prefix + 1] == '.')
            out[prefix] = '\0';
        return path_in_root_at(out, outside);
    }
    if (procfs_dir_coords(sd, &pid, &tid) != 0)
        return -ENOENT;
    if (entry->ofd && entry->ofd->opened) {
        if (pid != sd->pid || tid != sd->tid) {
            return -ENOENT;
        }
        r = fd_opened_path(entry->ofd, out, cap);
        if (r != 0) {
            return r;
        }
    } else {
        synth_dir_path(sd->kind, pid, tid, out, (int)cap);
    }
    return path_in_root_at(out, outside);
}

/**
 * `vfs_node_path` of the directory `node` of `mnt`, for a caller that may wait
 * (`vfs_seq_wait`): a type finds no name of a directory that is being renamed
 * or moved between the change's two halves, so an -ENOENT stands only when
 * nothing has changed what a path names while the type looked, and is asked
 * for again otherwise, as Linux's `prepend_path` begins again when
 * `rename_lock` has moved (fs/d_path.c in 6.12).
 */
static int dir_node_path(struct vfs_mount *mnt, void *node, char *out, uint32_t cap)
{
    uint64_t seq;
    int known = vfs_seq_read(&seq);
    int rc = vfs_node_path_unlocked(mnt, node, out, cap);

    while (rc == -ENOENT && !(known && vfs_seq_still(seq)) && !vfs_seq_mine() &&
           !vfs_ns_held_by_caller()) {
        vfs_seq_wait(&seq);
        known = 1;
        rc = vfs_node_path_unlocked(mnt, node, out, cap);
    }
    return rc;
}

/** The path of the directory `node` of the KRFFS boot root into `out` of `cap`
 * bytes, for `fd_dir_path`, whose errors it returns. The caller holds the big
 * lock, under which the node moves and its volume is read. */
static int boot_dir_path(krffs_node_t *node, char *out, uint32_t cap)
{
    krffs_node_t head;

    if (krffs_node_head(node, &head) != 0) {
        return -EIO;
    }
    if (head.type != KRFFS_RESERVED_NODE) {
        return -EBADF;
    }
    if (krffs_node_path(node, out, cap) != 0) {
        return -ENAMETOOLONG;
    }
    return krffs_resolve(out) == node ? 0 : -EBADF;
}

/**
 * The absolute path of the directory a descriptor is open on, into `out` of
 * `cap` bytes: what its `*at` calls resolve relative names against, and what
 * `fchdir` makes the working directory.
 *
 * A synthetic directory's path is rebuilt from its kind and pid. A directory of
 * a mounted type is named by the type, so the descriptor follows a rename of
 * it, behind the path of the directory the mount covers; a type without a
 * `path` operation keeps the path the directory was opened by. A directory of
 * the KRFFS boot root is named by its node (`entry->node`, NULL for the root
 * itself), which must still resolve back to itself: KRFFS nodes are not
 * counted, and though `rmdir` fails on a directory a description has, the test
 * does not rest on that. The big lock is taken for that directory alone. A path
 * from the root of the mount table becomes the one the calling process has from
 * its own root (`path_in_root`). A directory outside that root keeps its path
 * from the root of the mount table, with `*outside` set, when `outside` is not
 * NULL. Returns 0, -ENOTDIR for a descriptor on anything but a directory,
 * -EBADF for a boot-root directory that no longer resolves to its node, -EIO
 * for one whose header cannot be read, -ENOENT for one outside the process's
 * root without `outside` or one ext2 or tmpfs removed, or -ENAMETOOLONG.
 */
static int fd_dir_path(fd_entry_t *entry, char *out, uint32_t cap, int *outside)
{
    int r, big;

    if (entry->type == FD_TYPE_SYNTH_DIR) {
        return fd_synth_dir_path(entry, out, cap, outside);
    }
    if (entry->type != FD_TYPE_DIR) {
        return -ENOTDIR;
    }
    if (!entry->node && entry->ofd && entry->ofd->vmnt && !mnt_is_root(entry->ofd->vmnt)) {
        struct vfs_mount *vm = entry->ofd->vmnt;

        if (vm->type->ops->path) {
            big = ofd_big(entry->ofd) ? big_take() : 0;
            r = dir_node_path(vm, entry->ofd->vnode, out, cap);
            big_give(big);
            return r != 0 ? r : path_in_root_at(out, outside);
        }
        return fd_opened_path(entry->ofd, out, cap) == 0 ? 0 : -ENAMETOOLONG;
    }
    if (entry->node) {
        big = big_take(); /* before the node is read, which moves under it */
        r = boot_dir_path(entry->node, out, cap);
        big_give(big);
        return r != 0 ? r : path_in_root_at(out, outside);
    }
    out[0] = '/';
    out[1] = '\0';
    return path_in_root_at(out, outside);
}

/* How a path as written names a directory by its end, which its canonical
 * copy no longer shows (`path_names_dir`). */
#define PATH_END_SLASH  1 /* a slash after a name, "d/" */
#define PATH_END_DOT    2 /* a last component ".", "d/." */
#define PATH_END_DOTDOT 3 /* a last component "..", "d/.." */

/**
 * How the path `raw` of `len` bytes names a directory by its end: by a
 * slash after its last name, PATH_END_SLASH, or by a last component of "."
 * or "..", with or without slashes after it, PATH_END_DOT or
 * PATH_END_DOTDOT; 0 when it does not. Its last name is then a directory the
 * walk reaches through a symbolic link, as Linux's does, where a call that
 * does not follow a final link would stop at the link itself. The path "/"
 * is PATH_END_SLASH.
 */
static int path_names_dir(const char *raw, int len)
{
    int end = len;
    int start;

    if (len > 0 && raw[len - 1] != '/' && raw[len - 1] != '.') {
        return 0;
    }
    while (end > 0 && raw[end - 1] == '/') {
        end--;
    }
    start = end;
    while (start > 0 && raw[start - 1] != '/') {
        start--;
    }
    if (end - start == 1 && raw[start] == '.') {
        return PATH_END_DOT;
    }
    if (end - start == 2 && raw[start] == '.' && raw[start + 1] == '.') {
        return PATH_END_DOTDOT;
    }
    return end < len ? PATH_END_SLASH : 0;
}

/**
 * Put back the last "." of a path that named a directory by it, which the
 * canonical `path` of `len` bytes has dropped (`path_names_dir`), and return
 * the new length. The walk then looks "." up in the directory before it, as
 * Linux's walk does, which takes search permission there and answers
 * -ENOTDIR for a name that is not a directory, and a walk to the parent
 * returns "." as the last name, which the calls that make or remove a name
 * answer for. The bytes the canonical path dropped leave room for the two
 * put back.
 */
static int path_put_dot(char *path, int len)
{
    if (len > 1) {
        path[len++] = '/';
    }
    path[len++] = '.';
    path[len] = '\0';
    return len;
}

/** Take off the absolute path `path` the last "." `path_put_dot` put back,
 * when `end` says it named a directory by one, for a call that keeps the
 * path as a name. */
static void path_drop_dot(char *path, int end)
{
    uint32_t len = (uint32_t)k_strlen(path);

    if (end == PATH_END_DOT && len >= 2) {
        path[len > 2 ? len - 2 : 1] = '\0';
    }
}

/** Have the canonical path `path`, `len` bytes in a page of `size`, begin with
 * the slashes by which a walk starts at the root of the mount table, since it
 * is in a directory outside the process's root (`cwd_outside`): the new length,
 * or -ENAMETOOLONG. */
static int path_put_outside(char *path, uint32_t size, int len)
{
    if ((uint32_t)len + 4 > size) {
        return -ENAMETOOLONG;
    }
    k_memmove(path + 2, path, (uint32_t)len + 1);
    path[1] = '/';
    return len + 2;
}

/**
 * The path of the directory the descriptor `entry` is open on into the path
 * page `path`, as `fd_dir_path` gives it with `outside`, and the directory as
 * the start that the page `page`, which may be `path`, keeps for a walk
 * (`path_buf_set_dir`): both under the big lock for a directory of a KRFFS,
 * whose node a page once has it follows. 0, or `fd_dir_path`'s error.
 */
static int fd_dir_start(fd_entry_t *entry, char *page, char *path, int *outside)
{
    int big = ofd_big(entry->ofd) ? big_take() : 0;
    int r = fd_dir_path(entry, path, VFS_PATH_MAX, outside);

    if (r == 0 && entry->type == FD_TYPE_SYNTH_DIR && entry->ofd) {
        path_buf_set_dir(page, entry->ofd->synth_mnt, entry->ofd->synth_node, path);
    } else if (r == 0 && entry->ofd && entry->ofd->vmnt) {
        path_buf_set_dir(page, entry->ofd->vmnt, entry->ofd->vnode, path);
    }
    big_give(big);
    return r;
}

/**
 * Join the relative path in `pathbuf`, `len` bytes in a page of `size`, to
 * the directory the descriptor `dirfd` is open on, for `copy_path_at`: the
 * new length, or a negative errno, -EBADF for a descriptor that is not
 * open, -ENOMEM with no path page, or `fd_dir_path`'s or `path_prepend`'s.
 * `*outside` says whether the directory is outside the process's root. The
 * page keeps the directory as the walk's start (`fd_dir_start`).
 */
static int join_fd_dir(char *pathbuf, uint32_t size, int len, int dirfd, int *outside)
{
    fd_entry_t *entry = fd_get(current_proc->fds, dirfd);
    char *dirpath;
    int r;

    if (!entry) {
        return -EBADF;
    }
    dirpath = path_buf_get();
    if (!dirpath) {
        return -ENOMEM;
    }
    r = fd_dir_start(entry, pathbuf, dirpath, outside);
    if (r == 0) {
        r = path_prepend(pathbuf, size, (uint32_t)len, dirpath);
    }
    path_buf_put(dirpath);
    return r;
}

/** Join the relative path of `len` bytes at `pathbuf` to the working directory,
 * as it is at one moment (`vfs_cwd_hold`), which is kept in the page as the
 * walk's start (`path_buf_set_cwd`), with `*outside` set when it is outside the
 * process's root. The joined length, or a negative errno. May sleep. */
static int join_cwd(char *pathbuf, uint32_t size, int len, int *outside)
{
    char *cwd = path_buf_get();
    struct vfs_ref at;
    int r, removed;

    if (!cwd) {
        return -ENOMEM;
    }
    vfs_cwd_hold(cwd, &at);
    removed = pathbuf[0] == '.' && pathbuf[1] == '.' && cwd_removed(&at);
    if (!removed) {
        path_buf_set_cwd(pathbuf, &at, cwd);
    }
    *outside = cwd_outside(cwd);
    r = path_prepend(pathbuf, size, (uint32_t)len, cwd);
    if (r >= 0 && removed) {
        removed_cwd_parents(pathbuf, (uint32_t)(r - len - 1));
    }
    if (at.mnt) {
        vfs_desc_close(at.mnt, at.node, NULL);
    }
    path_buf_put(cwd);
    return r;
}

/** The part of `copy_path_at` after the copy: the `len` bytes of the path at
 * `pathbuf` made absolute, canonical and joined as that function says. */
static int join_path_at(char *pathbuf, uint32_t size, int dirfd, int len, int *dir)
{
    int r = 0, outside = 0;

    if (len == 0) {
        return -ENOENT;
    }
    if (dir) {
        *dir = path_names_dir(pathbuf, len);
    }
    if (pathbuf[0] != '/' && dirfd == AT_FDCWD) {
        r = join_cwd(pathbuf, size, len, &outside);
    } else if (pathbuf[0] != '/') {
        r = join_fd_dir(pathbuf, size, len, dirfd, &outside);
    }
    if (r < 0) {
        return r;
    }
    len = canonicalize_abs(pathbuf);
    if (outside) {
        len = path_put_outside(pathbuf, size, len);
    }
    return (dir && *dir == PATH_END_DOT && len >= 0) ? path_put_dot(pathbuf, len) : len;
}

/**
 * Copy a user path into `pathbuf` as an absolute, canonical path, a
 * relative one joined to the directory `dirfd` is open on, or to the working
 * directory for `AT_FDCWD`, and say in `*dir`, when `dir` is not NULL, how
 * the path as written named a directory by its end (`path_names_dir`), which
 * the canonical path no longer shows, or 0; a last "." is then put back
 * (`path_put_dot`).
 *
 * The directory a relative path names is kept in the path page as the
 * walk's start (`path_buf_set_dir`), as Linux walks from the descriptor's
 * own mount and directory or the working directory's (fs/namei.c
 * `path_init` in 6.12), so that a mount made since over the directory or
 * over one above it is not entered, and another namespace's directory is
 * walked in its own tree; the joined path is the name the calls report.
 * `size` is at most `VFS_PATH_MAX`: the path the caller gives may be that
 * long with its terminator, and so may the joined one. Returns the
 * length, or a negative errno: -EFAULT for a pointer outside the caller's
 * memory, -ENOENT for the empty path, which names no file (a call that takes
 * AT_EMPTY_PATH looks for it before copying), -ENAMETOOLONG for either path
 * longer than the buffer, and for a relative path only, since an absolute
 * one does not read `dirfd`, -EBADF for a descriptor that is not open,
 * -ENOTDIR for one that is not a directory, -ENOMEM when the heap has no
 * path page, or another error of `fd_dir_path`.
 *
 * A removed working directory is not kept for a path that begins with `..`,
 * whose parents are taken off its path instead (`removed_cwd_parents`),
 * since a removed directory has no `..` to look up.
 *
 * A relative path joined to a directory outside the process's root, which
 * a descriptor opened before a chroot or a pivot_root may be on, and so the
 * working directory an fchdir to one gives, begins with three slashes,
 * and still with two once `path_name` takes the first off: the walk starts
 * a path that begins with two at the root of the mount table, as Linux
 * walks from such a descriptor, and a symbolic link's absolute target and
 * `..` at the root still go by the process's root (fs/vfs.c). A path the
 * caller wrote never begins so, since the canonical path has one slash.
 */
static int copy_path_at(char *pathbuf, uint32_t size, int dirfd, const char __user *upath, int *dir)
{
    int len = strncpy_from_user(pathbuf, upath, size);

    return len < 0 ? len : join_path_at(pathbuf, size, dirfd, len, dir);
}

/**
 * The path a caller named, in a path page, as `path_from_user_dir` makes it,
 * from `raw`, the text `user_text` copied from the caller once: the text is
 * joined to its directory as that directory is now, so that a call that
 * walks its path again under the big lock after a walk without it reads
 * the caller's memory once and still starts where a relative path now
 * starts. 0 with the page in `*out`, or a negative errno with nothing taken.
 */
static int path_from_text_dir(int dirfd, const char *raw, char **out, int *dir)
{
    char *buf = path_buf_get();
    uint32_t len = (uint32_t)k_strlen(raw);
    int rc;

    if (!buf) {
        return -ENOMEM;
    }
    k_memcpy(buf, raw, len + 1);
    rc = join_path_at(buf, VFS_PATH_MAX, dirfd, (int)len, dir);
    if (rc < 0) {
        path_buf_put(buf);
        return rc;
    }
    *out = buf;
    return 0;
}

/**
 * Copy the user's path `upath` once into a path page, `*raw`, for a call
 * that walks it without the big lock first and under it when that fails:
 * 0 with the page, or NULL for a NULL path, which the caller gives back
 * with `path_buf_put`; or -EFAULT, -ENAMETOOLONG or -ENOMEM with nothing
 * taken, as `copy_path_at` answers them.
 */
static int user_text(const char __user *upath, char **raw)
{
    char *buf;
    int len;

    *raw = NULL;
    if (!upath) {
        return 0;
    }
    buf = path_buf_get();
    if (!buf) {
        return -ENOMEM;
    }
    len = strncpy_from_user(buf, upath, VFS_PATH_MAX);
    if (len < 0) {
        path_buf_put(buf);
        return len;
    }
    *raw = buf;
    return 0;
}

/**
 * The path a caller named, in a path page: absolute, canonical, and joined to
 * the directory `dirfd` is open on when it is relative, or to the working
 * directory for `AT_FDCWD`; with `dir` not NULL, how it named a directory by
 * its end, and with a last "." put back, as `copy_path_at` says.
 *
 * Returns 0 with the page in `*out`, which the caller gives back with
 * `path_buf_put`, or a negative errno with nothing taken: -ENOMEM when the
 * heap has no page, or `copy_path_at`'s.
 */
static int path_from_user_dir(int dirfd, const char __user *upath, char **out, int *dir)
{
    char *buf = path_buf_get();
    int len;

    if (!buf) {
        return -ENOMEM;
    }
    len = copy_path_at(buf, VFS_PATH_MAX, dirfd, upath, dir);
    if (len < 0) {
        path_buf_put(buf);
        return len;
    }
    *out = buf;
    return 0;
}

/* The answer of a call's first try, one walk without the big lock, when the
 * call must run again by its second, which takes the lock where it needs it
 * (`vfs_names_lock`), with nothing done that a caller sees: below every errno,
 * whose least is -MAX_ERRNO (Linux's include/linux/err.h:18), and every
 * descriptor, since `open_unlocked` returns a descriptor on success and
 * Linux's do_sys_openat2 returns the one it installs (fs/open.c:1419-1430). */
#define CALL_LOCKED (-4095 - 1)

/* The answer of a step of a call that changes what its walk found, once it
 * holds the locks of its change, when a change of what a path names came
 * while it slept (`walk_handoff`): the call lets go of all it took and runs
 * again from its walk, both walks of a call of two paths. Below every errno
 * and CALL_LOCKED, and never a call's answer. */
#define CALL_AGAIN VFS_AGAIN

/* The answer of an open of a name kept alone (`open_below_begin`) that needs
 * the whole path, with nothing done. Below those two. */
#define CALL_WHOLE (VFS_AGAIN - 1)

/**
 * Check, for a call that holds the locks of its change and has not yet made
 * it, that nothing has changed what a path names since its walk, whose stamp
 * `st` it took after the walk (`vfs_stamp_get`), none when NULL: 0, or
 * CALL_AGAIN, for the call to run again from its walk. The walk gate's
 * WALK_GATE_RETRY counts the CALL_AGAIN. As Linux's open checks its walk
 * with the parent's lock held before it creates (`lookup_open`, fs/namei.c
 * in 6.12), and goes further: a mount, a rename or a chroot that came while
 * the call slept on its locks sends it round, so that it never acts on a
 * place its path no longer names.
 */
static int walk_handoff(const struct vfs_stamp *st)
{
    return !st || vfs_stamp_still(st) ? 0 : CALL_AGAIN;
}

/** Take the stamp of the walk just made into `st`, for a call that changes
 * what the walk found on `mnt` and has not yet taken the locks of its
 * change, and stop at the walk gate's WALK_GATE_HANDOFF, unless the walk
 * keeps the mount's namespace lock (`ns_serialised`), which a test's change
 * may need. */
static void walk_taken(struct vfs_stamp *st, const struct vfs_mount *mnt)
{
    vfs_stamp_get(st);
    if (!mnt->type->ns_serialised) {
        walk_gate(WALK_GATE_HANDOFF);
    }
}

/* A path for a call without the big lock (`path_from_text_unlocked`): its
 * walk's `seen`, begun before anything was taken (`vfs_walk_begin`), and for a
 * relative name the directory it starts at and the offset of the name in the
 * path, 0 for an absolute path. */
struct unlocked_path {
    struct walk_seen seen;
    struct vfs_ref start; /* the working directory, entered and held, or NULLs */
    /* A descriptor's directory, which the descriptor holds until the call
     * ends, or NULLs, and that descriptor's description; the path is then "/"
     * and the name alone (`unlocked_path_text`). */
    struct vfs_ref at;
    const struct open_file *below;
    uint32_t rel;
    /* The caller's text to walk, with no canonical path made of it
     * (`walk_text_begin`), or NULL. */
    const char *walk;
    /* The page has the path of `at` in front of the name: that of a directory
     * of /proc, /sys or /dev, or of the one the page keeps. */
    int whole;
    /* The rules of an openat2's walk of it (`openat2_begin`), or NULL. */
    struct unlocked_rules *rules;
};

/* The rules an openat2 without the big lock walks by, whose walk makes the path
 * of what it finds (`resolve_by_rules`). */
struct unlocked_rules {
    struct vfs_scope scope;
    struct vfs_scoped end; /* its `real` is the page of the open's path */
    char *cwd;             /* the working directory's path, when that is the anchor, or NULL */
};

/** Begin `up` for a path with no directory to start at yet: `vfs_walk_begin`'s
 * answer. */
static int unlocked_path_begin(struct unlocked_path *up)
{
    up->start.mnt = up->at.mnt = NULL;
    up->start.node = up->at.node = NULL;
    up->below = NULL;
    up->rel = 0;
    up->walk = NULL;
    up->whole = 0;
    up->rules = NULL;
    return vfs_walk_begin(&up->seen);
}

/**
 * The directory the descriptor `dirfd` is open on, as the start of a walk
 * without the big lock of the relative path `raw`, into `*up`, held by the
 * descriptor, which `fd_get` keeps to the end of the call: 1; or 0 for the
 * walk under the big lock, which has the answer for a descriptor on anything
 * else, for a directory of the KRFFS root, for one of /proc, /sys or /dev that
 * `raw` names itself, and for a path that begins with "..", since a walk
 * without that lock climbs only where it came down, as it does to a directory
 * of those three (`walk_from_table` in vfs.c).
 */
static int unlocked_dir(int dirfd, const char *raw, struct unlocked_path *up)
{
    const fd_entry_t *e = fd_get(current_proc->fds, dirfd);

    if (e && e->type == FD_TYPE_SYNTH_DIR && e->ofd && e->ofd->synth_mnt) {
        up->at.mnt = e->ofd->synth_mnt;
        up->at.node = e->ofd->synth_node;
        up->whole = 1;
        return !vfs_path_names_start(raw);
    }
    if (raw[0] == '.' && raw[1] == '.') {
        return 0;
    }
    if (!e || e->type != FD_TYPE_DIR || e->node || !e->ofd || !e->ofd->vmnt || !e->ofd->vnode) {
        return 0;
    }
    up->at.mnt = e->ofd->vmnt;
    up->at.node = e->ofd->vnode;
    up->below = e->ofd;
    return 1;
}

/** Put the path of the directory of /proc, /sys or /dev that `up` starts at and
 * `dirfd` is open on in front of the name of `len` bytes in the page `buf`, as
 * `join_fd_dir` does, and the name's offset in `up->rel`: the new length,
 * `path_prepend`'s errno, or CALL_LOCKED for a directory that has none or is
 * outside the process's root. */
static int path_join_table(int dirfd, char *buf, uint32_t len, struct unlocked_path *up)
{
    fd_entry_t *e = fd_get(current_proc->fds, dirfd);
    char *dir = path_buf_get();
    int rc = CALL_LOCKED;

    if (e && dir && fd_dir_path(e, dir, VFS_PATH_MAX, NULL) == 0) {
        up->rel = (uint32_t)k_strlen(dir) + (dir[1] != '\0');
        rc = path_prepend(buf, VFS_PATH_MAX, len, dir);
    }
    path_buf_put(dir);
    return rc;
}

/**
 * Put the start of the relative path of `len` bytes in the page `buf` in front
 * of it, for `path_from_text_unlocked`: the working directory's path, or "/"
 * for a descriptor's directory, or the path of one of /proc, /sys or /dev, with
 * the directory and the offset of the name into `*up`. The new length,
 * `path_prepend`'s errno, or CALL_LOCKED.
 */
static int path_join_unlocked(int dirfd, char *buf, uint32_t len, struct unlocked_path *up)
{
    char *cwd;
    int rc = CALL_LOCKED;

    if (dirfd != AT_FDCWD) {
        up->rel = 1;
        return !unlocked_dir(dirfd, buf, up) ? CALL_LOCKED
               : up->whole                   ? path_join_table(dirfd, buf, len, up)
                                             : path_prepend(buf, VFS_PATH_MAX, len, "/");
    }
    cwd = buf[0] == '.' && buf[1] == '.' ? NULL : path_buf_get();
    if (cwd && vfs_cwd_take(cwd, &up->start) == 0 && !cwd_outside(cwd)) {
        up->rel = cwd[1] != '\0' ? (uint32_t)k_strlen(cwd) + 1 : 1;
        rc = path_prepend(buf, VFS_PATH_MAX, len, cwd);
    }
    path_buf_put(cwd);
    return rc;
}

/**
 * The path a caller named, as `path_from_text_dir` makes it from the text
 * `raw` copied once from the caller (`user_text`), for a call without the big
 * lock: an absolute path, or one relative to the working directory, whose path
 * and pair are read together under its `fs_struct`'s lock (`vfs_cwd_take`)
 * once the walk has begun (`unlocked_path_begin`), into `*up`, or one relative
 * to a descriptor's directory (`unlocked_dir`), whose own path is not made:
 * the walk starts at the directory, as Linux's `path_init` starts at the
 * descriptor's `f_path` (fs/namei.c in 6.12), and few callers need the text
 * (`unlocked_path_text`); that of a directory of /proc, /sys or /dev is made,
 * from its class. 0 with the page in `*out`; a negative errno of
 * `copy_path_at`'s; or CALL_LOCKED with nothing taken, for a walk that must
 * take the big lock, a relative path that begins with "..", which a removed
 * directory answers, but for one below a directory of those three, one that
 * names a descriptor's directory itself, whose removal the walk under the big
 * lock finds, a descriptor `unlocked_dir` leaves, or a working directory
 * outside the process's root or on a type a walk without the big lock does not
 * stand on.
 */
static int path_from_text_unlocked(int dirfd, const char *raw, char **out, int *dir,
                                   struct unlocked_path *up)
{
    char *buf = path_buf_get();
    int len;

    if (!buf) {
        return -ENOMEM;
    }
    len = unlocked_path_begin(up) ? (int)k_strlen(raw) : CALL_LOCKED;
    if (len > 0) {
        k_memcpy(buf, raw, (uint32_t)len + 1);
        if (dir) {
            *dir = path_names_dir(buf, len);
        }
        if (buf[0] != '/') {
            len = path_join_unlocked(dirfd, buf, (uint32_t)len, up);
        }
    }
    if (len > 0) {
        len = canonicalize_abs(buf);
        if (up->at.mnt && len == 1) {
            len = CALL_LOCKED;
        } else if (dir && *dir == PATH_END_DOT) {
            len = path_put_dot(buf, len);
        }
    }
    if (len <= 0) {
        vfs_cached_release(&up->start);
        path_buf_put(buf);
        return len == 0 ? -ENOENT : len;
    }
    *out = buf;
    return 0;
}

/**
 * Put the path of the descriptor's directory that `up` starts at in front of
 * the name in the page `path`, as `join_fd_dir` does under the big lock, for a
 * call that keeps the path as a name after its walk: 0, at once for a path
 * that starts elsewhere, and after the check for one that is whole already; or
 * CALL_LOCKED for a directory whose path cannot be had so or is outside the
 * process's root, for a joined path too long for the page, and when a name was
 * renamed or anything the walk has read has changed since it began, so that the
 * text is one the walk could have taken.
 */
static int32_t unlocked_path_text(char *path, struct unlocked_path *up)
{
    char *dir, *root;
    int32_t rc = CALL_LOCKED;

    if (!up->at.mnt) {
        return 0;
    }
    if (up->whole) {
        return walk_seen_above_still(&up->seen) && walk_seen_still(&up->seen) ? 0 : CALL_LOCKED;
    }
    dir = path_buf_get();
    root = path_buf_get();
    if (dir && root && vfs_node_path_unlocked(up->at.mnt, up->at.node, dir, VFS_PATH_MAX) == 0 &&
        vfs_root_path_unlocked(root, VFS_PATH_MAX) == 0 && path_cut_root(dir, root) == 0) {
        uint32_t len = (uint32_t)k_strlen(path + 1);

        k_memmove(path, path + 1, len + 1);
        if (path_prepend(path, VFS_PATH_MAX, len, dir) > 0 && walk_seen_above_still(&up->seen) &&
            walk_seen_still(&up->seen)) {
            rc = 0;
        }
    }
    path_buf_put(root);
    path_buf_put(dir);
    return rc;
}

/**
 * Begin `up` for a walk of `raw`, the path as the caller wrote it
 * (`user_text`), for a call that needs no path but for its walk: the walk
 * passes over the slashes and takes the "." and ".." itself, as Linux's
 * `link_path_walk` takes them from the text of `getname`, so no canonical copy
 * is made, and a relative name starts at the working directory, which the walk
 * reads, or at the descriptor's. How the path names a directory by its end
 * goes into `*dir` (`path_names_dir`). 0; -ENOENT for an empty path; or
 * CALL_LOCKED where `path_from_text_unlocked` gives it.
 */
static int walk_text_begin(int dirfd, const char *raw, int *dir, struct unlocked_path *up)
{
    if (!unlocked_path_begin(up)) {
        return CALL_LOCKED;
    }
    if (raw[0] == '\0') {
        return -ENOENT;
    }
    if (raw[0] == '/') {
        /* A walk takes two slashes for the root of the mount table. */
        while (raw[1] == '/') {
            raw++;
        }
    } else if (dirfd == AT_FDCWD) {
        if (raw[0] == '.' && raw[1] == '.') {
            return CALL_LOCKED;
        }
    } else if (!unlocked_dir(dirfd, raw, up) || vfs_path_names_start(raw)) {
        return CALL_LOCKED;
    }
    *dir = path_names_dir(raw, (int)k_strlen(raw));
    up->walk = raw;
    return 0;
}

/** Give back what `path_from_text_unlocked` took, for a call that goes no
 * further without the big lock. */
static void unlocked_path_drop(char *path, struct unlocked_path *up)
{
    vfs_cached_release(&up->start);
    path_buf_put(path);
}

/** Where the walk of `path`, which `path_from_text_unlocked` made with `*up`,
 * or with `path` NULL of the text `walk_text_begin` left there, starts, NULL
 * for the caller's root or its working directory, with the text it walks in
 * `*walk`. */
static const struct vfs_ref *unlocked_path_from(const char *path, const struct unlocked_path *up,
                                                const char **walk)
{
    const struct vfs_ref *from = up->at.mnt ? &up->at : up->start.mnt ? &up->start : NULL;

    *walk = !path                                ? up->walk
            : !from                              ? path
            : up->rel < (uint32_t)k_strlen(path) ? path + up->rel
                                                 : ".";
    return from;
}

/** Give back the start of the walk of `up`, which answered `rc`: that answer,
 * after the walk gate's WALK_GATE_MISS for a miss. */
static int resolve_unlocked_end(struct unlocked_path *up, int rc)
{
    vfs_cached_release(&up->start);
    if (rc == VFS_CACHED_MISS) {
        walk_gate(WALK_GATE_MISS);
    }
    return rc;
}

/**
 * The walk of the text of `up` under an openat2's rules
 * (`vfs_resolve_cached_scoped`), for `resolve_unlocked`: with 0 the page of the
 * open's path has the path of what the walk found, or of the directory of a
 * missing name, from the caller's root, or for an anchor that is a descriptor's
 * directory from there, for `unlocked_path_text`. The anchor itself is a miss,
 * whose removal the walk under the big lock finds, and so is a link of /proc to
 * a descriptor's or a namespace's object, which that walk judges
 * (`openat2_magic`).
 */
static int resolve_by_rules(struct unlocked_path *up, int flags, struct vfs_ref *out,
                            struct vfs_name **entry)
{
    struct unlocked_rules *r = up->rules;
    const struct vfs_ref *anchor = &r->scope.anchor;
    char *real = r->end.real;
    const struct vpath *vp;
    int len, rc;

    r->end.entry = entry;
    rc = vfs_resolve_cached_scoped(&r->scope, &up->seen, up->walk, flags, out, &r->end);
    if (rc != 0) {
        return rc;
    }
    vp = vfs_synth_vpath(out->mnt, out->node);
    len = (int)k_strlen(real);
    if ((out->mnt == anchor->mnt && out->node == anchor->node && !(r->end.leaf && *r->end.leaf)) ||
        (vp && (vp->kind == VNODE_PROC_FD_LINK || vp->kind == VNODE_PROC_NS_LINK))) {
        len = 0;
    }
    if (!r->end.anchored) {
        up->at.mnt = NULL;
        up->at.node = NULL;
        up->below = NULL;
    } else if (r->cwd && len > 0) {
        k_memmove(real, real + 1, (uint32_t)len);
        len = path_prepend(real, VFS_PATH_MAX, (uint32_t)len - 1, r->cwd);
        len = len > 0 ? canonicalize_abs(real) : len;
    }
    if (len > 0) {
        return 0;
    }
    if (entry) {
        vfs_name_put(*entry);
        *entry = NULL;
    }
    vfs_cached_release(out);
    return VFS_CACHED_MISS;
}

/**
 * `vfs_resolve_cached` of `path`, which `path_from_text_unlocked` made with
 * `*up`, or with `path` NULL of the text `walk_text_begin` left there: an
 * absolute path from the caller's root, and a relative one's name from the
 * descriptor's directory or from the working directory's pair, which
 * this gives back. Its answer, or
 * VFS_CACHED_MISS with nothing held when anything the walk read has changed
 * since it began, a mount, a name it came through, or the root or working
 * directory by a thread that shares the caller's record. An openat2's path is
 * walked by its rules (`resolve_by_rules`). The walk gate's
 * WALK_GATE_UNLOCKED comes before the walk and WALK_GATE_MISS after a miss.
 */
static int resolve_unlocked(const char *path, struct unlocked_path *up, int flags,
                            struct vfs_ref *out, struct vfs_name **entry)
{
    const char *walk;
    const struct vfs_ref *from = unlocked_path_from(path, up, &walk);
    int rc;

    walk_gate(WALK_GATE_UNLOCKED);
    rc = up->rules ? resolve_by_rules(up, flags, out, entry)
                   : vfs_resolve_cached(from, &up->seen, walk, flags, out, entry);
    return resolve_unlocked_end(up, rc);
}

/** Whether the path `raw` of a call, or NULL, goes from its descriptor by a
 * name, and not by ".", ".." and slashes alone, which a directory of a process
 * that has gone still answers, as on Linux. */
static int text_is_below(const char *raw)
{
    if (!raw || raw[0] == '/') {
        return 0;
    }
    while (*raw == '/' || (*raw == '.' && (raw[1] == '/' || raw[1] == '\0')) ||
           (*raw == '.' && raw[1] == '.' && (raw[2] == '/' || raw[2] == '\0'))) {
        raw += *raw == '.' && raw[1] == '.' ? 2 : 1;
    }
    return *raw != '\0';
}

/**
 * The answer `rc` of a call that has read or opened a node by a path that is a
 * name `below` the descriptor `dirfd`, or not; or -ENOENT for one that found
 * the node when the descriptor is the directory of a process that has gone
 * since. The directory keeps its process, as Linux's inode does, but a node
 * found below it has the process's number, which is no other's while that one
 * is there. Asked once the call has its answer.
 */
static int32_t below_stands(int dirfd, int below, int32_t rc)
{
    const fd_entry_t *e =
        rc >= 0 && below && dirfd != AT_FDCWD ? fd_get(current_proc->fds, dirfd) : NULL;
    const struct synth_owner *own;
    struct vfs_ref at;

    if (!e || e->type != FD_TYPE_SYNTH_DIR || !e->ofd || !e->ofd->synth_mnt) {
        return rc;
    }
    at.mnt = e->ofd->synth_mnt;
    at.node = e->ofd->synth_node;
    own = vfs_proc_dir_owner(&at);
    return own && procfs_held_pid(own) < 0 ? -ENOENT : rc;
}

/**
 * `resolve_unlocked`, of the text `walk_text_begin` left in `*up`, for a call
 * that reads the file's attributes, or a link's target, alone
 * (`vfs_resolve_attrs`): one walk also for a path on a KRFFS or to /proc, /sys
 * or /dev. Its answer comes with the big lock held and 1 in `*big`, and with
 * the lock `vfs_attrs_unlock` gives back, or without either, as for a node of
 * /proc, /sys or /dev, whose use takes what locks it needs. What it found goes
 * back with `attrs_release` after that.
 */
static int resolve_attrs(struct unlocked_path *up, int flags, struct vfs_ref *out, int *big)
{
    const char *walk;
    const struct vfs_ref *from = unlocked_path_from(NULL, up, &walk);
    int rc;

    walk_gate(WALK_GATE_UNLOCKED);
    rc = vfs_resolve_attrs(from, &up->seen, walk, flags, out, big);
    return resolve_unlocked_end(up, rc);
}

/** Give back `ref`, which `resolve_attrs` found with `big` as it left it, and
 * the big lock with it when it came with that. May sleep. */
static void attrs_release(struct vfs_ref *ref, int big)
{
    if (big) {
        vfs_ref_release(ref);
        bkl_exit();
    } else {
        vfs_cached_release(ref);
    }
}

/* How often a call that changes a name looks for its directory by a walk that
 * waits for nothing, beside changes on its own path: one that sleeps, as a
 * mount's may, is waited for by the call's second try. */
#define NAME_TRIES 8

/* The last name of a path and its directory, which `name_walk` found without
 * the big lock and `name_walk_end` gives back. */
struct name_walk {
    struct vfs_ref dir;          /* held, its mount entered */
    char leaf[VFS_NAME_MAX + 1]; /* the name, not "." or ".." */
    int end;                     /* how the path names a directory (`path_names_dir`) */
    struct unlocked_path up;     /* the walk's, with what it read */
    struct vfs_stamp st;         /* of `up.seen`, for `walk_handoff` */
    char *text;                  /* the whole path in a path page, or NULL */
};

/** Whether `leaf`, the last name a walk to its parent gave, is "." or "..",
 * which a path names only as a directory, and no call makes or removes. */
static int leaf_is_dot(const char *leaf)
{
    return leaf[0] == '.' && (leaf[1] == '\0' || (leaf[1] == '.' && leaf[2] == '\0'));
}

/* The last name of a path that `name_cut` took off, for `name_put_back`. */
struct name_cut {
    char *at;    /* where in the path it begins */
    char was[2]; /* the bytes that "." and its NUL took */
};

/** Cut the last name of `path` off into `leaf`, of VFS_NAME_MAX + 1 bytes, and
 * leave "." there in place of it and of the slashes after it, so that a walk
 * of `path` ends in the name's directory, once it has checked that it is one
 * and may be searched: 1; or 0 with `path` as it was when it ends in "." or
 * ".." or in no name of a length a directory can hold. */
static int name_cut(char *path, char *leaf, struct name_cut *cut)
{
    char *last, *end = path + k_strlen(path);
    uint32_t len;

    while (end > path && end[-1] == '/') {
        end--;
    }
    for (last = end; last > path && last[-1] != '/'; last--) {
    }
    len = (uint32_t)(end - last);
    if (len == 0 || len > VFS_NAME_MAX) {
        return 0;
    }
    k_memcpy(leaf, last, len);
    leaf[len] = '\0';
    if (leaf_is_dot(leaf)) {
        return 0;
    }
    cut->at = last;
    cut->was[0] = last[0];
    cut->was[1] = last[1];
    last[0] = '.';
    last[1] = '\0';
    return 1;
}

/** Make the path that `name_cut` cut whole again. */
static void name_put_back(const struct name_cut *cut)
{
    cut->at[0] = cut->was[0];
    cut->at[1] = cut->was[1];
}

/**
 * One try of `name_walk`: the walk of the caller's own text
 * (`walk_text_begin`), or with `text` of the path made as for any call without
 * the big lock (`path_from_text_unlocked`), without its last name
 * (`name_cut`). 0, a negative errno, or CALL_LOCKED with nothing taken.
 */
static int name_walk_try(int dirfd, char *raw, int text, struct name_walk *w)
{
    struct name_cut cut;
    char *path = NULL;
    int rc = text ? path_from_text_unlocked(dirfd, raw, &path, &w->end, &w->up)
                  : walk_text_begin(dirfd, raw, &w->end, &w->up);

    w->text = NULL;
    if (rc != 0) {
        return rc;
    }
    if (!name_cut(path ? path : raw, w->leaf, &cut)) {
        unlocked_path_drop(path, &w->up);
        return CALL_LOCKED;
    }
    rc = resolve_unlocked(path, &w->up, text ? VFS_WALK_LOCK : 0, &w->dir, NULL);
    name_put_back(&cut);
    if (rc == 0 && text) {
        rc = unlocked_path_text(path, &w->up);
        if (rc == 0) {
            w->text = path;
        } else {
            vfs_cached_release(&w->dir);
        }
    }
    if (!w->text) {
        path_buf_put(path);
    }
    vfs_stamp_init(&w->st, w->up.seen.seq, 1);
    w->st.path = &w->up.seen;
    return rc == VFS_CACHED_MISS ? CALL_LOCKED : rc;
}

/**
 * Walk to the directory of the last name of `raw`, a path copied once from the
 * caller (`user_text`) and relative to `dirfd`, for a call that changes that
 * name, without the big lock, as Linux's `filename_parentat` walks there under
 * RCU first (fs/namei.c in 6.12): 0 with what it found in `*w`, for
 * `name_walk_end`. `raw` is as it was again when this returns. The directory is
 * on a type whose changes need no big lock. With `text` the whole path comes
 * too. A negative errno, the walk's -ENOENT among them; CALL_AGAIN when a
 * change on its own path came meanwhile (`walk_seen_raced`), for another walk;
 * or CALL_LOCKED for a path the walk does not finish without the big lock, a
 * last name of "." or "..", a KRFFS, and /proc, /sys and /dev, each of which
 * is the second try's.
 */
static int name_walk(int dirfd, char *raw, int text, struct name_walk *w)
{
    int rc = name_walk_try(dirfd, raw, text, w);

    return rc == CALL_LOCKED && walk_seen_raced(&w->up.seen) ? CALL_AGAIN : rc;
}

/** Give back what `name_walk` left in `w`. May sleep. */
static void name_walk_end(struct name_walk *w)
{
    path_buf_put(w->text);
    vfs_cached_release(&w->dir);
}

/** Whether a change of a file of `mnt`, of its attributes, its size or a name
 * there, runs under the type's own locks without the big lock
 * (`writes_unlocked`). */
static int mnt_writes_unlocked(const struct vfs_mount *mnt)
{
    return vfs_mount_base(mnt)->type->writes_unlocked;
}

/* What a call does to the name `leaf` of the held directory `parent`, which its
 * walk of stamp `st` found and `end` says how the path ended: one body for both
 * of the call's tries. `path` is the whole path, which a directory of /dev,
 * /proc or /sys alone asks for, and NULL after the first. 0, a negative errno,
 * or CALL_AGAIN with nothing changed (`walk_handoff`). */
typedef int32_t (*name_change_t)(const struct vfs_ref *parent, const char *leaf, const char *path,
                                 int end, const void *arg, const struct vfs_stamp *st);

/** The call `change` on the last name of `raw`, whose walk takes no big lock,
 * walking again while changes on its path come between its walk and its locks:
 * its answer, or CALL_LOCKED with nothing changed, for the second try. */
static int32_t name_change_unlocked(int dirfd, char *raw, name_change_t change, const void *arg)
{
    struct name_walk w;
    int32_t rc = CALL_AGAIN;
    int tries;

    for (tries = 0; rc == CALL_AGAIN && tries < NAME_TRIES; tries++) {
        rc = name_walk(dirfd, raw, 0, &w);
        if (rc == 0) {
            walk_gate(WALK_GATE_HANDOFF);
            rc = change(&w.dir, w.leaf, NULL, w.end, arg, &w.st);
            name_walk_end(&w);
        }
    }
    return rc == CALL_AGAIN ? CALL_LOCKED : rc;
}

/**
 * A call that changes the last name of the user's path `upath`, relative to
 * `dirfd`: the path is copied once, `change` is tried on what one walk without
 * the big lock finds, and what that leaves goes to `locked`, the second try,
 * which walks to the directory itself, with the path as `path_from_text_dir`
 * makes it, and has the big lock only while a KRFFS is mounted
 * (`vfs_names_lock`). The answer of either, or a negative errno of the path.
 */
static int32_t name_change_from_user(int dirfd, const char __user *upath, name_change_t change,
                                     int32_t (*locked)(const char *path, int end, const void *arg),
                                     const void *arg)
{
    char *raw = NULL, *path;
    int32_t rc = upath ? user_text(upath, &raw) : -EFAULT;
    int end, how;

    if (rc != 0) {
        return rc;
    }
    rc = CALL_LOCKED;
    if (!bkl_held()) {
        vfs_seq_give_way();
        rc = name_change_unlocked(dirfd, raw, change, arg);
    }
    if (rc == CALL_LOCKED) {
        how = vfs_names_lock();
        rc = path_from_text_dir(dirfd, raw, &path, &end);
        if (rc == 0) {
            rc = locked(path, end, arg);
            path_buf_put(path);
        }
        vfs_names_unlock(how);
    }
    path_buf_put(raw);
    return rc;
}

/* The file a path names, which `file_walk` found without the big lock and
 * `vfs_cached_release` of `ref` gives back. */
struct file_walk {
    struct vfs_ref ref;      /* held, its mount entered */
    struct unlocked_path up; /* the walk's, with what it read */
    struct vfs_stamp st;     /* of `up.seen`, for `walk_handoff` */
    int dir;                 /* how the path names a directory (`path_names_dir`) */
};

/**
 * One walk to the file that `raw`, a path copied once from the caller
 * (`user_text`) and relative to `dirfd`, names, without the big lock, for a
 * call that changes the file itself or asks for its file system's state: a last
 * symbolic link is followed with `follow`, and by a path that names a directory
 * by its end, which must reach one. `flags` is 0 or VFS_WALK_LOCK, which
 * `vfs_resolve_cached` explains, and VFS_WALK_TABLES for a caller that takes a
 * node of /proc, /sys or /dev. 0 with what it found in `*w`; a negative errno;
 * CALL_AGAIN when a change on its own path came meanwhile (`walk_seen_raced`),
 * for another try; or CALL_LOCKED for a path the walk does not finish without
 * the big lock: one to a KRFFS, to a node of those three without that flag, or
 * to one by a path that names a directory, whose attributes may need the lock.
 */
static int32_t file_walk(int dirfd, const char *raw, int follow, int flags, struct file_walk *w)
{
    struct vfs_stat st;
    int32_t rc;

    w->dir = 0;
    rc = walk_text_begin(dirfd, raw, &w->dir, &w->up);
    if (rc != 0) {
        return rc;
    }
    rc = resolve_unlocked(NULL, &w->up, flags | (follow || w->dir ? 0 : VFS_WALK_NOFOLLOW), &w->ref,
                          NULL);
    if (rc != 0) {
        return rc != VFS_CACHED_MISS ? rc : walk_seen_raced(&w->up.seen) ? CALL_AGAIN : CALL_LOCKED;
    }
    if (w->dir && vfs_synth_vpath(w->ref.mnt, w->ref.node)) {
        vfs_cached_release(&w->ref);
        return CALL_LOCKED;
    }
    if (w->dir) {
        rc = vfs_getattr(w->ref.mnt, w->ref.node, &st);
        rc = rc != 0 ? rc : (st.mode & S_IFMT) == S_IFDIR ? 0 : -ENOTDIR;
        if (rc != 0) {
            vfs_cached_release(&w->ref);
            return rc;
        }
    }
    vfs_stamp_init(&w->st, w->up.seen.seq, 1);
    w->st.path = &w->up.seen;
    return 0;
}

/** `path_from_user_dir` for a caller that does not ask how the path ends. */
static int path_from_user(int dirfd, const char __user *upath, char **out)
{
    return path_from_user_dir(dirfd, upath, out, NULL);
}

int copy_path_cwd(char *pathbuf, uint32_t size, const char __user *upath, int *end)
{
    return copy_path_at(pathbuf, size, AT_FDCWD, upath, end);
}

int copy_path_exec_at(char *pathbuf, uint32_t size, int dirfd, const char __user *upath, int *end)
{
    return copy_path_at(pathbuf, size, dirfd, upath, end);
}

int canonicalize_named(char *path, int *end)
{
    int len;

    *end = path_names_dir(path, (int)k_strlen(path));
    len = canonicalize_abs(path);
    return *end == PATH_END_DOT ? path_put_dot(path, len) : len;
}

/** The absolute path `abs` without its leading slash, as the cores take it. */
static const char *path_name(const char *abs)
{
    return abs[0] == '/' ? abs + 1 : abs;
}

/** Whether the string `s` begins with `prefix`. */
static int path_starts(const char *s, const char *prefix)
{
    while (*prefix != '\0' && *s == *prefix) {
        s++;
        prefix++;
    }
    return *prefix == '\0';
}

/** Whether a part of `name`, a path without its leading slash, may be a link of
 * /proc or /dev to a process's object (`path_object_link`): a path below either
 * but /dev/shm, which has none. */
static int name_has_objects(const char *name)
{
    return path_starts(name, "proc/") ||
           (path_starts(name, "dev/") && !path_starts(name, "dev/shm/"));
}

/**
 * The length of the first part of the absolute path `path` that names a
 * link the walk follows to its object, /proc/PID/fd/N, cwd or root, or
 * /dev/fd/N, with more of the path after it, and in `vp` the link; 0 when
 * the path has none. Under /dev, only a descriptor alias or a name in
 * the descriptor directory can be such a link.
 */
static uint32_t path_object_link(char *path, struct vpath *vp)
{
    uint32_t at = 1;
    int dev = path_starts(path + 1, "dev/");

    if (dev) {
        at = sizeof("/dev/") - 1u;
        while (path[at] == '/') {
            at++;
        }
    } else if (!path_starts(path + 1, "proc/")) {
        return 0;
    }
    for (;;) {
        uint32_t next;
        char was;

        while (path[at] != '\0' && path[at] != '/') {
            at++;
        }
        for (next = at; path[next] == '/'; next++) {
        }
        if (path[next] == '\0') {
            return 0;
        }
        was = path[at];
        path[at] = '\0';
        synth_classify(path, vp);
        path[at] = was;
        if (vp->kind == VNODE_PROC_FD_LINK || vp->kind == VNODE_PROC_CWD ||
            vp->kind == VNODE_PROC_ROOT) {
            return at;
        }
        if (dev && vp->kind != VNODE_PROC_FD_DIR) {
            return 0;
        }
        at = next;
    }
}

/**
 * Replace in `path`, an absolute path in a path page, each link the walk
 * followed to its object (`path_object_link`) with the object's path when
 * the walk was made, and collapse the dots after it, as the physical walk
 * from the object went. A directory the caller has open is named as its
 * `*at` calls name it (`fd_dir_path`), which follows a rename on a type that
 * can name its directories; any other object by the link's text. A path a
 * description or a working directory records then names the object, and not
 * a descriptor of the process that walked it, which may be closed or reused.
 * A link whose text is no absolute path, a process gone, and a result too
 * long for the page leave the rest of `path` as it is. The readers of the
 * objects' paths take the big lock for a node of a KRFFS alone.
 */
static void path_expand_links(char *path)
{
    struct vpath vp;
    char *text = NULL;
    uint32_t at;
    int n, links;

    for (links = 0; links < VFS_LINK_MAX; links++) {
        const fd_table_t *fds;
        process_t *p;
        int pid;

        at = path_object_link(path, &vp);
        if (at == 0) {
            break;
        }
        if (!text && !(text = path_buf_get())) {
            break;
        }
        pid = procfs_resolve_id(&vp);
        p = pid < 0 ? NULL : get_process_ref((uint32_t)pid);
        if (proc_pid_gone(p)) {
            proc_ref_put(p);
            break;
        }
        fds = p->fds; /* only compared with the caller's own */
        proc_ref_put(p);
        if (vp.kind == VNODE_PROC_FD_LINK) {
            fd_entry_t *own =
                fds == current_proc->fds ? fd_get(current_proc->fds, vp.procfd) : NULL;

            if (own && (own->type == FD_TYPE_DIR || own->type == FD_TYPE_SYNTH_DIR)) {
                n = fd_dir_path(own, text, VFS_PATH_MAX, NULL) == 0 ? (int)k_strlen(text) : -1;
            } else {
                n = procfs_readlink_fd(pid, vp.procfd, text, VFS_PATH_MAX);
            }
        } else {
            n = procfs_readlink_dir(pid, vp.kind == VNODE_PROC_ROOT, text, VFS_PATH_MAX - 1);
        }
        if (n <= 0 || text[0] != '/' || (uint32_t)n + k_strlen(path + at) + 1 > VFS_PATH_MAX) {
            break;
        }
        k_memmove(path + n, path + at, k_strlen(path + at) + 1);
        k_memcpy(path, text, (uint32_t)n);
        collapse_dots(path);
    }
    path_buf_put(text);
}

/**
 * The path that a description opened by `name`, a path with its leading '/'
 * stripped, records: with the links of /proc it went through replaced by the
 * paths of their objects (`path_expand_links`) and without the last "." that
 * `path_put_dot` put back. Its `*lenp` bytes are in `name`, or in a path page
 * left in `*page`, which the caller gives back, NULL for none.
 */
static const char *recorded_text(const char *name, uint32_t *lenp, char **page)
{
    char *full = NULL;
    uint32_t len = (uint32_t)k_strlen(name);

    if (name_has_objects(name) && len + 2 <= VFS_PATH_MAX && (full = path_buf_get()) != NULL) {
        full[0] = '/';
        k_memcpy(full + 1, name, len + 1);
        path_expand_links(full);
        name = full + 1;
        len = (uint32_t)k_strlen(name);
    }

    if (len > 0 && name[len - 1] == '.' && (len == 1 || name[len - 2] == '/')) {
        len = len > 1 ? len - 2 : 0;
    }
    *lenp = len;
    *page = full;
    return name;
}

/** Record `name` (`recorded_text`) in `ofd`, for /proc/PID/fd to show and for a
 * directory of a type without `path` to resolve names against, in a copy from
 * the heap that replaces the one `ofd` had, and none when the heap has no
 * room. */
static void ofd_record_path(struct open_file *ofd, const char *name)
{
    char *page;
    uint32_t len;
    const char *text = recorded_text(name, &len, &page);

    fd_opened_set(ofd, NULL, text, len);
    path_buf_put(page);
}

/** The path `ofd` was opened by, as `ofd_record_path` takes one, in a path page
 * that goes into `*page` for the caller to give back; "" for none. */
static const char *opened_name(const struct open_file *ofd, char **page)
{
    *page = path_buf_get();
    return *page && fd_opened_path(ofd, *page, VFS_PATH_MAX) == 0 ? path_name(*page) : "";
}

static int32_t synth_open_dir(const struct vpath *vp, int flags, const struct synth_owner *own);
static int synth_kind_is_dir(int kind);
static uint32_t synth_pid_dir_mode(const struct vpath *vp);

/** Whether `m` is one of the permanent mounts (VFS_PERMANENT), the system's
 * /dev, /proc and /sys among them. */
static int mount_permanent_at(const struct vfs_mount *m)
{
    int i;

    for (i = 0; i < VFS_PERMANENT; i++) {
        if (vfs_mount_at(i) == m) {
            return 1;
        }
    }
    return 0;
}

/** Whether an open of `vp` with `flags` follows a /proc magic link, a
 * descriptor's or a namespace's, to its object, which keeps its own mount
 * and name. */
static int synth_follows_link(const struct vpath *vp, int flags)
{
    return (vp->kind == VNODE_PROC_FD_LINK || vp->kind == VNODE_PROC_NS_LINK) &&
           !(flags & O_NOFOLLOW);
}

/** Keep the mount of a synthetic open for later descriptor-link checks.
 * `ref` remains held by the caller. A followed magic link keeps its
 * object's mount instead; namespace objects have no file-system mount. */
static void synth_mount_record(int fd, const struct vfs_ref *ref, const struct vpath *vp, int flags)
{
    struct open_file *ofd;
    struct vfs_ref root;

    if (fd < 0 || synth_follows_link(vp, flags)) {
        return;
    }
    ofd = fd_slot(current_proc->fds, fd)->ofd;
    if (!ofd || ofd->vmnt || ofd->synth_mnt) {
        return;
    }
    root.mnt = ref->mnt;
    root.node = ref->node;
    vfs_ref_hold(&root);
    vfs_desc_open(root.mnt);
    ofd->synth_node = root.node;
    k_barrier(); /* another thread may read the link of the descriptor */
    ofd->synth_mnt = root.mnt;
}

/** Give the description of `fd`, a directory that a followed /proc/PID/fd
 * link opened anew, the name `path` of the descriptor it reopens, as Linux's
 * reopen keeps the source's mount and dentry. A NULL `path`, or no room in
 * the heap, leaves the path the directory's kind gives. */
static void synth_dir_name(int fd, const char *path)
{
    fd_entry_t *e = fd >= 0 ? fd_slot(current_proc->fds, fd) : NULL;

    if (!e || e->type != FD_TYPE_SYNTH_DIR || !e->ofd || !path) {
        return;
    }
    fd_opened_set(e->ofd, NULL, path + 1, (uint32_t)k_strlen(path + 1));
}

/**
 * Record `name`, a path as `ofd_record_path` takes it, in the description of
 * `fd`, a descriptor the open of a synthetic node made, when it is an O_PATH
 * descriptor of a file, or open on a directory that the walk reached through
 * a mount other than the system's /dev, /proc and /sys (`permanent` 0): a
 * bind of one of them or a proc mounted elsewhere, as in a sandbox. Its link
 * in /proc/PID/fd then names it where the caller reached it, which
 * bubblewrap reads back to find the mount it made in mountinfo, a name
 * relative to it stays below that mount (`fd_dir_path`), and a mount on it
 * through the link goes there (`mount_fd_path`), as runc hides a container's
 * /proc/interrupts. A directory of the system's own keeps the path its kind
 * gives.
 *
 * The path is kept from the root of the mount table, as a synthetic
 * directory's own path is, so that a chroot after the open does not move it:
 * `name` from the process's root gets the root's path in front, and one that
 * begins with a slash, from the root of the mount table as `copy_path_at`
 * makes a path outside the root, loses that slash. A path that cannot be
 * made so leaves the directory the path its kind gives. The whole path is
 * made before it is recorded, since another thread may read the link of the
 * descriptor meanwhile. The description is the open's own and has no name yet,
 * so that none goes while it is read.
 *
 * An open of `vp` that followed a /proc/PID/fd link records nothing: the
 * descriptor names the directory where its source reached it, as Linux's
 * reopen keeps the source's mount and dentry, and an O_PATH open shares the
 * source's description, whose name is the source's too. runc compares the
 * two names when it opens a mount point again after a mount.
 */
static void synth_path_record(int fd, const struct vpath *vp, int flags, int permanent,
                              const char *name)
{
    fd_entry_t *e = fd >= 0 ? fd_slot(current_proc->fds, fd) : NULL;
    char *root = NULL, *page;
    const char *text;
    uint32_t len, rl;
    int made = 1;

    if (!e || !e->ofd || synth_follows_link(vp, flags) ||
        (e->type != FD_TYPE_SYNTH_PATH && (permanent || e->type != FD_TYPE_SYNTH_DIR))) {
        return;
    }
    text = recorded_text(name[0] == '/' ? name + 1 : name, &len, &page);
    if (name[0] != '/' && current_proc->fs->root_mnt) {
        root = path_buf_get();
        made = root && procfs_root_path(root) == 0;
        rl = made ? (uint32_t)k_strlen(root) : 0;
        if (rl > 1) {
            made = rl + (len > 0 ? len + 1 : 0) < VFS_PATH_MAX;
        }
        if (made && rl > 1) {
            if (len > 0) {
                root[rl] = '/';
                k_memcpy(root + rl + 1, text, len);
                rl += len + 1;
            }
            text = root + 1;
            len = rl - 1;
        }
    }
    if (made) {
        fd_opened_set(e->ofd, NULL, text, len);
    } else {
        fd_opened_drop(e->ofd);
    }
    path_buf_put(root);
    path_buf_put(page);
}

/* The file open_by_handle_at must open: the file system's base mount, which
 * the call holds, and the inode's number and generation. */
struct handle_want {
    const struct vfs_mount *base;
    uint64_t ino;
    uint32_t gen;
};

static int32_t handle_is(const struct vfs_ref *ref, const struct handle_want *want);
static int32_t handle_check(struct vfs_ref *ref, const struct handle_want *want);
static int32_t open_path(const char *name, int flags, const struct handle_want *want);
static int32_t proc_fd_open_path(const struct vpath *vp, int flags);

static int32_t open_named(const char *name, int flags, uint32_t mode, int end, int reserved);
static int32_t open_tmpfile_unlocked(int dirfd, const char *raw, int flags, uint32_t mode, int end);

int cred_privileged(void)
{
    return proc_privileged(current_proc);
}

/** Non-zero when `gid` is in the caller's supplementary list. */
static int cred_in_suppl(uint32_t gid)
{
    uint32_t i;

    for (i = 0; i < current_proc->cred->ngroups; i++) {
        if (current_proc->cred->groups[i] == gid) {
            return 1;
        }
    }
    return 0;
}

/** Non-zero when `gid` is the caller's file-system gid or in its
 * supplementary list: the set a file owner may chgrp to, and the group the
 * access check matches. */
static int cred_in_group(uint32_t gid)
{
    return gid == current_fsgid() || cred_in_suppl(gid);
}

/** Bits Linux's chown removes from a non-directory before storing IDs. */
static uint32_t chown_setid_bits(uint32_t mode, uint32_t uid, uint32_t gid)
{
    uint32_t clear = mode & 04000u;

    if ((mode & S_IFMT) == S_IFDIR) {
        return 0;
    }
    if ((mode & 02000u) &&
        ((mode & 0010u) || (!cred_in_group(gid) && !inode_capable(uid, gid, CAP_FSETID)))) {
        clear |= 02000u;
    }
    return clear;
}

/** Bits a write or a truncate removes, as Linux's file_remove_privs. */
static uint32_t write_setid_bits(uint32_t mode, uint32_t uid, uint32_t gid)
{
    if ((mode & S_IFMT) != S_IFREG ||
        (!current_proc->cred->userns && cap_holds(current_proc, CAP_FSETID))) {
        return 0;
    }
    return chown_setid_bits(mode, uid, gid);
}

/**
 * Clear the set-id bits and remove the file capabilities before changing a
 * held file's data or size; CAP_FSETID keeps the former alone. The caller
 * holds the file's write and node locks where its type has them, and the big
 * lock on a type that does not set `writes_unlocked`. Returns 0, or the error
 * of reading or storing either.
 */
static int write_kill_setid(struct open_file *ofd)
{
    struct vfs_mount *mnt = ofd->vmnt;
    struct vfs_stat st;
    uint32_t clear;
    int rc;

    rc = filecap_kill(mnt, ofd->vnode);
    if (rc != 0 || (!current_proc->cred->userns && cap_holds(current_proc, CAP_FSETID))) {
        return rc;
    }
    rc = vfs_getattr(mnt, ofd->vnode, &st);
    if (rc != 0) {
        return rc;
    }
    clear = write_setid_bits(st.mode, st.uid, st.gid);
    if (!clear) {
        return 0;
    }
    if (mnt_is_root(vfs_mount_base(mnt))) {
        krffs_node_t *node = ofd->vnode;
        krffs_node_t head;

        if (vfs_mount_rdonly(mnt) || krffs_root_halted()) {
            rc = -EROFS;
        } else if (krffs_node_head(node, &head) != 0 ||
                   krffs_node_set_mode(node, (uint16_t)(head.mode & ~clear)) != 0) {
            rc = krffs_root_halted() ? -EROFS : -EIO;
        } else {
            krffs_stamp(node, KRFFS_STAMP_ATTR);
            attr_told_desc(ofd, IN_ATTRIB, 1);
        }
    } else {
        st.mode &= ~clear;
        rc = vfs_setattr(mnt, ofd->vnode, VFS_SET_MODE, &st);
        if (rc == 0) {
            attr_told_desc(ofd, IN_ATTRIB, 0);
        }
    }
    return rc;
}

/**
 * The nine-bit permission check over explicit metadata: 0 when `mode`
 * grants the caller the `want` bits (CRED_R, CRED_W, CRED_X), else -EACCES.
 * One identity class is chosen and judged alone, the classic rule. The owner
 * is judged by the owner bits, else a group match (primary or supplementary)
 * by the group bits, else the other bits. DAC capabilities may override
 * the result for an inode whose IDs are mapped. The ids are the
 * file-system ones (`cred_fsuid`, `cred_fsgid`), which are the effective
 * ones unless setfsuid or setfsgid set them apart. `use_real` judges by the
 * real ids instead, for access(2), the one call that asks who the process
 * really is, not who it is acting as.
 */
static int32_t cred_access_bits(uint32_t owner, uint32_t group, uint32_t mode, int want,
                                int use_real)
{
    return inode_may_access(owner, group, mode, (uint32_t)want, use_real) ? 0 : -EACCES;
}

int mnt_is_root(const struct vfs_mount *mnt)
{
    return mnt && mnt->type == &vfs_krffs_type && mnt == vfs_root_mount();
}

/** Find the current boot-root node of a file holder through any bind alias. */
krffs_node_t *fd_root_node(const fd_entry_t *e)
{
    const struct open_file *ofd = e->ofd;

    if (e->type != FD_TYPE_FILE) {
        return NULL;
    }
    if (ofd && ofd->vmnt && vfs_mount_base(ofd->vmnt) == vfs_root_mount() &&
        ofd->vmnt->type == &vfs_krffs_type) {
        return ofd->vnode != krffs_fs->node ? ofd->vnode : NULL;
    }
    return e->node;
}

/** Whether a file of mode `fmode` is a device, FIFO or socket, which W_OK
 * on a read-only file system still allows, as Linux's sb_permission. */
static int special_file(uint32_t fmode)
{
    uint32_t type = fmode & 0170000u;

    return type == 0010000u || type == 0140000u || type == 0020000u || type == 0060000u;
}

/** Whether inode_permission refuses a write before checking the inode. */
static int inode_read_only(struct vfs_mount *mnt, uint32_t mode, int want)
{
    return (want & CRED_W) && !special_file(mode) && mnt &&
           (vfs_sb_rdonly(mnt) || halted_root_mount(mnt));
}

int32_t cred_access_attrs(const struct vfs_ref *r, const struct vfs_stat *st, int want,
                          int use_real)
{
    if (inode_read_only(r->mnt, st->mode, want))
        return -EROFS;
    if ((want & CRED_W) && st->flags_known && (st->flags & VFS_FL_IMMUTABLE)) {
        return -EPERM; /* before the mode, as Linux's inode_permission */
    }
    if ((want & CRED_X) && (st->mode & 0170000u) != 0040000u && !(st->mode & 0111u)) {
        return -EACCES;
    }
    if (r->mnt->type == &vfs_procfs_type) {
        const struct synth_owner *own = vfs_proc_dir_owner(r);
        if (own)
            return proc_held_dir_permission(vfs_synth_vpath(r->mnt, r->node), own, want, use_real);
    }
    return vfs_may_access(r->mnt, r->node, st, want, use_real);
}

int32_t cred_access_ref(const struct vfs_ref *r, int want, int use_real)
{
    struct vfs_stat st;
    int rc = vfs_getattr(r->mnt, r->node, &st);

    return rc == 0 ? cred_access_attrs(r, &st, want, use_real) : rc;
}

/** Whether the inode flags of `node` on `mnt` forbid a change of its size,
 * immutable or append-only, as Linux's do_truncate answers -EPERM; never for
 * a node of the KRFFS root, which keeps no such flags. */
static int size_guarded(struct vfs_mount *mnt, void *node)
{
    struct vfs_stat st;

    return !mnt_is_root(mnt) && vfs_getattr(mnt, node, &st) == 0 && st.flags_known &&
           (st.flags & (VFS_FL_IMMUTABLE | VFS_FL_APPEND)) != 0;
}

/** Whether the file of the description `ofd` is append-only (chattr +a),
 * as Linux's IS_APPEND answers; never for one off a mount or on the KRFFS
 * root, which keep no such flag. */
static int ofd_append_only(const struct open_file *ofd)
{
    struct vfs_stat st;

    return ofd && ofd->vmnt && ofd->vnode && !mnt_is_root(ofd->vmnt) &&
           vfs_getattr(ofd->vmnt, ofd->vnode, &st) == 0 && st.flags_known &&
           (st.flags & VFS_FL_APPEND) != 0;
}

int32_t cred_access_node(const krffs_node_t *node, int want, int use_real)
{
    krffs_node_t head;
    uint32_t mode;

    if (krffs_node_head(node, &head) != 0) {
        return -EIO;
    }
    if (inode_read_only(vfs_root_mount(),
                        node == krffs_fs->node ? S_IFDIR : krffs_mode_type(head.mode), want))
        return -EROFS;
    mode = (node == krffs_fs->node) ? 0755u : (uint32_t)(head.mode & 0777u);
    if ((want & CRED_X) && !KRFFS_IS_DIR(head.mode) && node != krffs_fs->node && !(mode & 0111u)) {
        return -EACCES;
    }
    if (node == krffs_fs->node || KRFFS_IS_DIR(head.mode)) {
        mode |= S_IFDIR;
    }
    return cred_access_bits(head.uid, head.gid, mode, want, use_real);
}

/**
 * The sticky rule on removing or renaming `victim` out of directory `dir`.
 *
 * With the directory's sticky bit set, write permission on it is no longer
 * enough: only the entry's owner, the directory's owner, or a privileged caller
 * may take an entry out. That is what makes a shared 1777 directory usable, and
 * `-EPERM` is the errno POSIX names for it, not `EACCES`.
 *
 * The SVR4 relaxation that also permits it when the caller can write the file
 * is not POSIX and is not adopted here: it would let a mode a victim chose for
 * their own file decide who may delete it.
 *
 * The root is non-sticky by node identity, not by reading its mode, the
 * same fixed-mode rule `cred_access_node` uses, so `KRFFS_MODE_DIRTY` never
 * enters a permission answer.
 */
static int32_t cred_sticky_ok(const krffs_node_t *dir, const krffs_node_t *victim)
{
    krffs_node_t d;
    krffs_node_t v;

    if (!dir || dir == krffs_fs->node) {
        return 0;
    }
    if (krffs_node_head(dir, &d) != 0) {
        return -EIO;
    }
    if (!(d.mode & KRFFS_MODE_STICKY) || current_fsuid() == d.uid) {
        return 0;
    }
    if (victim) {
        if (krffs_node_head(victim, &v) != 0) {
            return -EIO;
        }
        if (current_fsuid() == v.uid || inode_capable(v.uid, v.gid, CAP_FOWNER)) {
            return 0;
        }
    }
    return -EPERM;
}

static int open_special(struct vfs_ref *ref, int fd, int flags, struct vfs_name *name,
                        int32_t *result);
static int open_mounted_node(struct vfs_ref *ref, int flags);
static int open_root_node(struct vfs_ref *ref, int flags);
static int32_t open_install(struct vfs_ref *ref, int fd, const char *name, int flags,
                            const struct vfs_stamp *st);
static int32_t held_file_ref(const struct open_file *held, struct vfs_ref *ref);

/**
 * Open again the file or directory of a mounted type, or of the KRFFS root,
 * that the description `src` is open on, as an open(2) of it by name with
 * `flags` would, and with the same checks, but found by its node, so that a
 * file that has lost its name opens too. The caller holds `src`. As open(2)
 * does, the descriptor is reserved first, so that no truncation is done for
 * an open that then finds no slot; the node is read from `src` under the
 * mount's namespace lock, where a relocation of the KRFFS root moves it; and
 * a FIFO, a socket or a device file is opened as `open_special` opens one,
 * for a description made by O_PATH. The description is a new one. Returns
 * the new descriptor, or a negative errno: -ENOENT for a mount being
 * unmounted, or the open's.
 */
static int32_t proc_fd_reopen(const struct open_file *src, int flags)
{
    struct vfs_mount *mnt = src->vmnt;
    struct vfs_ref ref;
    char *page;
    int32_t rc;
    int fd = fd_alloc(current_proc->fds);

    if (fd < 0) {
        return fd;
    }
    rc = held_file_ref(src, &ref);
    if (rc != 0) {
        fd_free(current_proc->fds, fd);
        return rc;
    }
    if (open_special(&ref, fd, flags, src->name, &rc)) {
        return rc;
    }
    rc = mnt_is_root(mnt) ? open_root_node(&ref, flags) : open_mounted_node(&ref, flags);
    if (rc != 0) {
        vfs_walk_unlock(mnt);
        fd_free(current_proc->fds, fd);
        return rc;
    }
    fd_slot(current_proc->fds, fd)->ofd->name = vfs_name_ref(src->name);
    rc = open_install(&ref, fd, opened_name(src, &page), flags, NULL);
    path_buf_put(page);
    vfs_walk_unlock(mnt);
    return rc;
}

/**
 * Fill `dst`, a slot the caller reserved, with a copy of the open
 * descriptor `src`, which the caller's call holds: the same open file
 * description, with a reference, which takes the place of any the
 * reservation made, the object behind it with its vtable, a socket's
 * reference, and `src`'s flags with FD_CLOEXEC as `cloexec` says and none
 * of its closing state. The caller then publishes `dst` (`fd_install`), or
 * puts it in a slot (`fd_dup_swap`).
 */
static void dup_fill(fd_entry_t *dst, const fd_entry_t *src, int cloexec)
{
    fd_ofd_unref(dst->ofd);
    dst->type = src->type;
    dst->node = src->node;
    dst->sock = src->sock;
    dst->ops = src->ops;
    dst->priv = src->priv;
    dst->dev = src->dev;
    dst->ofd = src->ofd;
    fd_ofd_ref(dst->ofd);
    dst->flags = (src->flags & ~(uint32_t)(FD_FLAG_CLOEXEC | FD_FLAG_CLOSING | FD_FLAG_RELEASING)) |
                 (cloexec ? FD_FLAG_CLOEXEC : 0u);
    if (src->type == FD_TYPE_SOCKET && src->sock) {
        socket_ref(src->sock);
    }
}

/** Whether a duplicate of `src` needs the big lock: that of a file of the
 * KRFFS root, whose holders it counts. */
static int dup_big(const fd_entry_t *src)
{
    return src->node != NULL;
}

/* `proc_fd_share`'s flag for an O_PATH descriptor, above every O_ flag. */
#define PROC_FD_SHARE_PATH 0x40000000

/**
 * A new descriptor that shares the description of the descriptor the
 * /proc/PID/fd/N link `vp` names, as dup(2) shares it, close-on-exec where
 * `flags` has O_CLOEXEC, and an O_PATH descriptor where it has
 * PROC_FD_SHARE_PATH. The caller holds the copy `src`, so the description is
 * the one the caller was judged for, whatever its owner does meanwhile.
 * Returns the descriptor or a negative errno.
 */
static int32_t proc_fd_share(const fd_entry_t *src, int flags)
{
    fd_entry_t *dst;
    int fd = fd_alloc_from(current_proc->fds, 0);

    if (fd < 0) {
        return fd;
    }
    dst = fd_slot(current_proc->fds, fd);
    dup_fill(dst, src, (flags & O_CLOEXEC) != 0);
    if (flags & PROC_FD_SHARE_PATH) {
        dst->flags = FD_FLAG_PATH | (dst->flags & FD_FLAG_CLOEXEC);
    }
    fd_install(current_proc->fds, fd);
    return fd;
}

/**
 * A copy of the descriptor the /proc/PID/fd/N link `vp` names, into `*src`,
 * for a caller the ptrace read check allows, as Linux follows the link
 * (`procfs_fd_hold`); the caller gives it back with `fd_peek_drop`. 0,
 * -ENOENT for no such process or descriptor, or -EACCES.
 */
static int32_t proc_fd_entry(const struct vpath *vp, fd_entry_t *src)
{
    return procfs_fd_hold(procfs_resolve_id(vp), vp->procfd, 0, src);
}

int fd_peek_hold(const struct process *p, int fd, struct fd_entry *out)
{
    return fd_peek(p, fd, out, FD_PEEK_REF);
}

struct fd_kept *fd_keep(const struct process *p, int fd, struct fd_entry **entry, int *err)
{
    struct fd_kept *k;
    fd_entry_t copy;

    if (fd_peek_hold(p, fd, &copy) != 0) {
        *err = -EBADF;
        return NULL;
    }
    k = fd_keep_copy(&copy, entry);
    if (!k) {
        *err = -ENOMEM;
    }
    return k;
}

struct fd_kept *fd_keep_copy(struct fd_entry *copy, struct fd_entry **entry)
{
    struct fd_kept *k = kmalloc(sizeof(*k));
    uint32_t flags;

    if (!k) {
        fd_peek_drop(copy);
        return NULL;
    }
    k->e = *copy;
    flags = spin_lock_irqsave(&fd_kept_lock);
    k->next = fd_kept_list;
    fd_kept_list = k;
    spin_unlock_irqrestore(&fd_kept_lock, flags);
    *entry = &k->e;
    return k;
}

void *fd_kept_node(const struct fd_kept *kept, const struct vfs_mount *mnt, void *node)
{
    const struct open_file *ofd = kept ? kept->e.ofd : NULL;

    return ofd && ofd->vmnt == mnt && ofd->vnode ? ofd->vnode : node;
}

/**
 * The copy leaves the list under the root's namespace lock, as every holder
 * that `fd_node_holders` finds in a list of its own does, and the orphan's
 * check runs under the same hold; the rest of the release, which may close
 * the description, runs after it. Such a file alone needs the big lock here.
 */
void fd_unkeep(struct fd_kept *kept)
{
    struct vfs_mount *locked;
    struct fd_kept **link;
    uint32_t flags;
    int big;

    if (!kept) {
        return;
    }
    big = fd_orphanable(&kept->e) ? big_take() : 0;
    locked = fd_release_lock(&kept->e);
    flags = spin_lock_irqsave(&fd_kept_lock);
    for (link = &fd_kept_list; *link != kept; link = &(*link)->next) {
    }
    *link = kept->next;
    spin_unlock_irqrestore(&fd_kept_lock, flags);
    fd_release_orphan(&kept->e);
    if (locked) {
        vfs_ns_unlock(locked);
    }
    big_give(big);
    fd_peek_drop(&kept->e);
    kfree(kept);
}

/** Check a descriptor target against NO_XDEV's mount, or allow no rule.
 * The description's mount is stable while nothing sleeps; anonymous
 * objects have no file-system mount and cannot stay on the link's. */
static int proc_fd_xdev(const fd_entry_t *entry, const struct vfs_mount *mnt)
{
    const struct open_file *ofd = entry->ofd;

    return mnt && (!ofd || (ofd->vmnt      ? ofd->vmnt
                            : ofd->dev_mnt ? ofd->dev_mnt
                                           : ofd->synth_mnt) != mnt)
               ? -EXDEV
               : 0;
}

/**
 * The mount the descriptor `e` was opened through, NULL for none: a file's
 * or a named FIFO's (`vmnt`), the KRFFS root for a file of the root opened
 * by no mount record, the device node's for a device opened through one
 * (`dev_mnt`), and a synthetic node's (`synth_mnt`). A change of attributes
 * through the descriptor is judged by its flags, as Linux's
 * `mnt_want_write_file` judges `f_path.mnt`.
 */
static struct vfs_mount *fd_mount(const fd_entry_t *e)
{
    const struct open_file *ofd = e->ofd;

    if (ofd && ofd->vmnt) {
        return ofd->vmnt;
    }
    if ((e->type == FD_TYPE_FILE && e->node) || e->type == FD_TYPE_DIR) {
        return vfs_root_mount();
    }
    return !ofd ? NULL : ofd->dev_mnt ? ofd->dev_mnt : ofd->synth_mnt;
}

/**
 * Whether a change of attributes through `mnt` is -EROFS before any other
 * check, as Linux's `mnt_want_write` refuses it (`vfs_mount_rdonly`), the
 * halted KRFFS root among them; never for NULL, no mount.
 */
static int attr_read_only(struct vfs_mount *mnt)
{
    return mnt && (halted_root_mount(mnt) || vfs_mount_rdonly(mnt));
}

/** Store in the file `ref` those attributes of `st` that `what` selects
 * (`vfs_setattr`), as a writer of the mount: one that a remount has made
 * read-only since the call began is -EROFS here too, and none becomes so
 * before the store is made (`fd_mount_write_begin`). The caller holds the
 * file's lock and has made the call's checks. 0 or a negative errno. */
static int32_t attr_store(const struct vfs_ref *ref, int what, const struct vfs_stat *st)
{
    int32_t rc = fd_mount_write_begin(ref->mnt);

    if (rc == 0) {
        rc = vfs_setattr(ref->mnt, ref->node, what, st);
        fd_mount_write_end(ref->mnt);
    }
    return rc;
}

static int open_want(int flags);

/**
 * Open again, as `open_special` opens a device node, the device node `keep`
 * of a mounted file system that a device's description names (`dev_node`):
 * its own mode, owner and group are checked and the device's open runs
 * again. The caller holds the node and its mount (`proc_fd_reopen_device`).
 * Returns the new descriptor, -ENOENT for a mount being unmounted, or the
 * check's or the open's negative errno.
 */
static int32_t proc_fd_reopen_node(const struct vfs_ref *keep, struct vfs_name *name, int flags)
{
    struct vfs_mount *mnt = keep->mnt;
    struct vfs_ref ref;
    int32_t rc;
    int fd = fd_alloc(current_proc->fds);

    if (fd < 0) {
        return fd;
    }
    if (vfs_enter_held(mnt) != 0) {
        fd_free(current_proc->fds, fd);
        return -ENOENT;
    }
    if (mnt->type->ns_serialised) {
        vfs_ns_lock(mnt);
    }
    ref = *keep;
    vfs_ref_hold(&ref);
    if (open_special(&ref, fd, flags, name, &rc)) {
        return rc;
    }
    vfs_walk_unlock(mnt);
    vfs_ref_release(&ref);
    fd_free(current_proc->fds, fd);
    return -ENXIO;
}

/**
 * Open again the device that the descriptor `src` is open on, as an open(2)
 * of the node it was opened through would, as Linux follows the descriptor's
 * path: the access `flags` ask for is checked against that node's mode, owner
 * and group, whatever access `src` has, and the device's own open runs again,
 * so that the description is a new one and a DRM device gives a new file. A
 * device opened through a device node of tmpfs or ext2 is opened through the
 * node its description names (`proc_fd_reopen_node`), and one opened in /dev
 * through its entry there. The node and its mount are held here, before
 * anything sleeps, and not the description: another thread may close the
 * descriptor meanwhile, and the device's close runs only at the close of a
 * description's last descriptor (`fd_release_objects`), which a reference
 * held here would turn into a release that closes nothing. Returns the new
 * descriptor, -ENXIO when the device is gone, or the check's or the open's
 * negative errno.
 */
static int32_t proc_fd_reopen_device(fd_entry_t *src, int flags)
{
    uint32_t mode = devfs_fd_mode(src), uid, gid;
    uint32_t rdev = devfs_rdev(src);
    int block = (mode & 0170000u) == 0060000u;
    struct open_file *ofd = src->ofd;
    struct vfs_ref keep;
    int32_t rc;

    if (ofd && ofd->dev_mnt) {
        keep.mnt = ofd->dev_mnt;
        keep.node = ofd->dev_node;
        vfs_ref_hold(&keep);
        vfs_desc_open(keep.mnt);
        rc = proc_fd_reopen_node(&keep, ofd->name, flags);
        vfs_desc_close(keep.mnt, keep.node, NULL);
        return rc;
    }
    if (!devfs_name_of(block, rdev, NULL)) {
        return -ENXIO;
    }
    if (ofd && ofd->synth_mnt) {
        keep.mnt = ofd->synth_mnt;
        keep.node = ofd->synth_node;
        rc = cred_access_ref(&keep, open_want(flags), 0);
    } else {
        devfs_fd_owner(src, &uid, &gid);
        rc = cred_access_bits(uid, gid, mode & 0777u, open_want(flags), 0);
    }
    return rc != 0 ? rc : devfs_open_number(block, rdev, flags);
}

static int fd_names_file(const fd_entry_t *e);
static int32_t proc_fd_open_from(fd_entry_t *src, int flags);
static int32_t synth_path_reopen(const fd_entry_t *src, int flags);

/**
 * `proc_fd_open` of `src`, an end of a pipe that pipe(2) made, which the
 * caller holds: a new descriptor of a new end of the pipe (`pipe_reopen`).
 * Returns the descriptor, or a negative errno: -ENOTDIR for O_DIRECTORY,
 * -EMFILE or -ENOMEM from the table, or -EINVAL for the access mode 3.
 */
static int32_t proc_fd_pipe(const fd_entry_t *src, int flags)
{
    int fd;
    int32_t rc;

    if (flags & O_DIRECTORY) {
        return -ENOTDIR;
    }
    fd = fd_alloc(current_proc->fds);
    if (fd < 0) {
        return fd;
    }
    rc = pipe_reopen(fd_slot(current_proc->fds, fd), src, flags);
    if (rc != 0) {
        fd_free(current_proc->fds, fd);
        return rc;
    }
    fd_install(current_proc->fds, fd);
    return fd;
}

static int synth_open_big(const struct vpath *vp);

/** Whether an open of what the descriptor `src` is open on needs the big lock:
 * a file of a KRFFS (`ofd_big`), a device, whose open may, and a file of /proc,
 * /sys or /dev that an O_PATH descriptor names, as an open of its path does. */
static int fd_open_big(const fd_entry_t *src)
{
    if (src->type == FD_TYPE_SYNTH_PATH && src->priv) {
        return synth_open_big(&((const struct synth_path *)src->priv)->vp);
    }
    return src->node != NULL || src->type == FD_TYPE_DEVICE || ofd_big(src->ofd);
}

/**
 * open(2) of /proc/PID/fd/N, which /dev/fd/N, /dev/stdin, /dev/stdout and
 * /dev/stderr are for the caller, following the link to what the descriptor is
 * open on, as Linux does. A file or directory is opened again
 * (`proc_fd_reopen`), with its description held across the sleeps of that
 * open, since another thread may close the descriptor meanwhile, and so are
 * a device of /dev (`proc_fd_reopen_device`) and a file of /proc, /sys or
 * /dev that an O_PATH descriptor names (`synth_path_reopen`). An end of a
 * pipe that pipe(2) made gives a new end of the pipe for the access asked
 * (`pipe_reopen`), as Linux opens the pipe's inode, so that the read end
 * opens for writing too, as glibc's freopen of a stream on a pipe does.
 * Anything else, a FIFO's end, a socket or a terminal, has the descriptor's
 * own description shared with the new one (`proc_fd_share`), when the
 * descriptor has the access asked for. An O_DIRECTORY open of what is not a
 * directory is ENOTDIR. The big lock is taken for what needs it alone
 * (`fd_open_big`). Returns the new descriptor, or a negative errno: an error of
 * `proc_fd_entry`, -EACCES, -ENOTDIR, or the open's.
 */
static int32_t proc_fd_open(const struct vpath *vp, int flags)
{
    fd_entry_t src;
    int32_t rc;
    int big;

    rc = proc_fd_entry(vp, &src);
    if (rc != 0) {
        return rc;
    }
    big = fd_open_big(&src) ? big_take() : 0;
    rc = proc_fd_open_from(&src, flags);
    big_give(big);
    fd_peek_drop(&src);
    return rc;
}

/** `proc_fd_open` of the copy `src` of the descriptor `vp` names. */
static int32_t proc_fd_open_from(fd_entry_t *src, int flags)
{
    unsigned acc = (unsigned)flags & 3u;
    struct open_file *held;
    int32_t rc;

    rc = proc_fd_xdev(src, current_proc->walk_replay_mnt);
    if (rc != 0) {
        return rc;
    }
    if (fd_names_file(src)) {
        held = src->ofd;
        fd_ofd_ref(held);
        rc = proc_fd_reopen(held, flags);
        fd_ofd_unref(held);
        return rc;
    }
    if (src->type == FD_TYPE_SYNTH_DIR && src->ofd && src->ofd->synth_mnt) {
        struct vfs_ref ref;
        const struct synth_owner *own;

        ref.mnt = src->ofd->synth_mnt;
        ref.node = src->ofd->synth_node;
        own = vfs_proc_dir_owner(&ref);
        if (own) {
            const struct vpath *dir = vfs_synth_vpath(ref.mnt, ref.node);
            rc = synth_open_dir(dir, flags, own);
            synth_mount_record(rc, &ref, dir, flags);
            synth_dir_name(rc, fd_opened_whole(src->ofd));
            return rc;
        }
    }
    if (src->type == FD_TYPE_DEVICE && src->dev) {
        return proc_fd_reopen_device(src, flags);
    }
    if (src->type == FD_TYPE_SYNTH_PATH && src->priv && src->ofd && src->ofd->synth_mnt) {
        return synth_path_reopen(src, flags);
    }
    if (pipe_anonymous(src)) {
        return proc_fd_pipe(src, flags);
    }
    if ((src->flags & FD_FLAG_PATH) || (acc != 1 && !(src->flags & FD_FLAG_READ)) ||
        (acc != 0 && !(src->flags & FD_FLAG_WRITE))) {
        return -EACCES;
    }
    if ((flags & O_DIRECTORY) && src->type != FD_TYPE_SYNTH_DIR) {
        return -ENOTDIR;
    }
    return proc_fd_share(src, flags);
}

/** Whether the description of the descriptor `e` is open on a file or a
 * directory of a mounted type. */
static int fd_names_file(const fd_entry_t *e)
{
    return e->ofd && e->ofd->vmnt &&
           (e->type == FD_TYPE_FILE || e->type == FD_TYPE_DIR || mq_fd_ref(e, NULL));
}

/** The file of the description `held`, which the caller holds, into `ref` as a
 * walk that found it leaves it: held, its mount entered, and with the mount's
 * namespace lock on a type that sets `ns_serialised`. 0, or -ENOENT for a mount
 * being unmounted. */
static int32_t held_file_ref(const struct open_file *held, struct vfs_ref *ref)
{
    struct vfs_mount *mnt = held->vmnt;

    if (vfs_enter_held(mnt) != 0) {
        return -ENOENT;
    }
    if (mnt->type->ns_serialised) {
        vfs_ns_lock(mnt);
    }
    ref->mnt = mnt;
    ref->node = held->vnode;
    vfs_ref_hold(ref);
    return 0;
}

/** `proc_fd_file` once its descriptor's copy is taken: the same, for the file
 * of `src`, a copy that `fd_peek_hold` or `proc_fd_entry` held and that this
 * drops. */
static int32_t fd_copy_file(fd_entry_t *src, struct vfs_ref *ref, struct open_file **held)
{
    int32_t rc;

    if (!fd_names_file(src)) {
        fd_peek_drop(src);
        return -EACCES;
    }
    *held = src->ofd;
    fd_ofd_ref(*held);
    fd_peek_drop(src);
    rc = held_file_ref(*held, ref);
    if (rc != 0) {
        fd_ofd_unref(*held);
        *held = NULL;
    }
    return rc;
}

int32_t proc_fd_file(const struct vpath *vp, struct vfs_ref *ref, struct open_file **held)
{
    fd_entry_t src;
    int32_t rc = proc_fd_entry(vp, &src);

    return rc == 0 ? fd_copy_file(&src, ref, held) : rc;
}

/** The access an open with `flags` asks for: CRED_R, CRED_W or both, as
 * its access mode says. */
static int open_want(int flags)
{
    switch (flags & 3) {
    case 1:
        return CRED_W;
    case 2:
        return CRED_R | CRED_W;
    default:
        return CRED_R;
    }
}

/** Open the file of /proc at `vp` that is root's alone, checked for the
 * access `want` as a file of `mode` that root owns: /proc/disk for reading
 * as 0400, whatever `flags` ask, and /proc/acpi/call as 0600. */
static int32_t synth_open_root(const struct vpath *vp, int flags, uint32_t mode, int want)
{
    int32_t rc = cred_access_bits(0, 0, mode, want, 0);

    return rc != 0 ? rc : procfs_open(vp, flags);
}

/**
 * Open with `flags` the node of /dev, /proc or /sys that a path classified
 * as `vp`, and return the descriptor or a negative errno. Nothing is created
 * there, and no name falls through to KRFFS: a name the class does not know
 * is -ENOENT.
 *
 * A device of /dev binds its file operations (`devfs_open`) after the
 * nine-bit check against the mode its entry reports, every entry owned by
 * root: the 0666 devices open for anyone, and the raw boot-partition window,
 * 0600, for root alone. /dev/pts/N is the slave end of pty N, checked
 * against the pty's owner, group and mode in the step that finds the pair, so
 * that one user cannot open another's terminal; `pty_open_slave` takes the
 * descriptor itself and fails on a pair not allocated or locked.
 *
 * A file of /proc or /sys snapshots its text at the open (`procfs_open`),
 * but for oom_score_adj and mem, which reach the process at each read.
 * /proc/disk opens for root alone: it has the drive's serial number, and an
 * image that has the file also has an unprivileged account. A directory gets
 * a synthetic directory descriptor (`synth_open_dir`), /proc/PID/fd/N
 * follows its link (`proc_fd_open`), /proc/PID/fdinfo/N opens for a caller
 * that may read the process, and a namespace link opens its namespace
 * (`procfs_open_ns`).
 */
/** Open the ptmx of the instance `pts` of devpts, once the caller's access
 * to its node is judged: the master's descriptor, the refusal of the device
 * policy for 5:2, or `pty_open_master`'s error. */
static int32_t ptmx_open(int pts, int flags)
{
    static const unsigned access[4] = {DEVFS_ACC_READ, DEVFS_ACC_WRITE,
                                       DEVFS_ACC_READ | DEVFS_ACC_WRITE,
                                       DEVFS_ACC_READ | DEVFS_ACC_WRITE};
    int rc = devfs_check(0, 5, 2, access[flags & 3]);

    return rc != 0 ? rc : pty_open_master(pts, flags);
}

/** Open the node `vp` of a devpts: a slave, whose own node judges the caller in
 * the step that finds the pair (`pty_open_slave`), or the ptmx of an instance
 * that is mounted. */
static int32_t synth_open_pts(const struct vpath *vp, int flags)
{
    struct pts_node pt;
    int want = open_want(flags);

    if (!vp->view.pts || vp->pts_index != PTS_PTMX(vp->view.pts)) {
        return pty_open_slave(vp->pts_index, flags, want);
    }
    if (pts_node_read(vp->pts_index, &pt) &&
        cred_access_bits(pt.uid, pt.gid, pt.mode & 0777u, want, 0) != 0) {
        return -EACCES;
    }
    return ptmx_open(vp->view.pts, flags);
}

/** Open the directory `vp` made under /dev, which is read by its mode and
 * owner, once `synth_open_dir` has no other refusal, as Linux's `may_open`
 * answers -EISDIR before -EACCES. -ENOENT for one that is gone. */
static int32_t synth_open_made(const struct vpath *vp, int flags)
{
    struct devtree_attr a;
    int32_t rc = 0;

    if (devtree_attr(vp->syskey, &a) != 0 || (a.mode & S_IFMT) != S_IFDIR) {
        return -ENOENT;
    }
    if (!(flags & (O_PATH | O_CREAT)) && open_want(flags) == CRED_R) {
        rc = cred_access_bits(a.uid, a.gid, a.mode, CRED_R, 0);
    }
    return rc != 0 ? rc : synth_open_dir(vp, flags, NULL);
}

/** Open the synthetic node at `ref`, using `vp` for its kind and device
 * name. Device nodes authorize the open on the mount the walk reached.
 * Returns a descriptor or a negative errno. */
static int32_t synth_open(const struct vfs_ref *ref, const struct vpath *vp, int flags)
{
    int may;

    if (synth_kind_is_dir(vp->kind)) {
        return synth_open_dir(vp, flags, NULL);
    }
    switch (vp->kind) {
    case VNODE_DEV: {
        int32_t rc = cred_access_ref(ref, open_want(flags), 0);

        if (rc == 0 && vp->view.pts) {
            return ptmx_open(vp->view.pts, flags);
        }
        return rc != 0 ? rc : devfs_open(vp->name, flags);
    }
    case VNODE_PTS:
        return flags & O_DIRECTORY ? -ENOTDIR : synth_open_pts(vp, flags);
    case VNODE_PROC_FILE:
    case VNODE_PROC_CMDLINE:
    case VNODE_PROC_NET_DEV:
    case VNODE_PROC_UPTIME:
    case VNODE_PROC_STAT_SYS:
    case VNODE_PROC_MEMINFO:
    case VNODE_PROC_CPUINFO:
    case VNODE_PROC_LOADAVG:
    case VNODE_PROC_DISKSTATS:
    case VNODE_PROC_VERSION:
    case VNODE_PROC_PARTITIONS:
    case VNODE_PROC_VMSTAT:
    case VNODE_PROC_SLABINFO:
    case VNODE_PROC_SWAPS:
    case VNODE_PROC_LOCKS:
    case VNODE_PROC_SYS_FILE:
    case VNODE_PROC_MOUNTS:
    case VNODE_PROC_LOOP:
    case VNODE_PROC_AUDIO:
    case VNODE_PROC_USB:
    case VNODE_PROC_FILESYSTEMS:
    case VNODE_PROC_DEVICES:
    case VNODE_PROC_IRQ_FILE:
    case VNODE_PROC_INTERRUPTS:
    case VNODE_PROC_CONSOLE:
    case VNODE_PROC_NET_ROUTE:
    case VNODE_PROC_NET_ARP:
    case VNODE_PROC_NET_TCP:
    case VNODE_PROC_NET_FILE:
    case VNODE_PROC_SYSVIPC:
    case VNODE_PROC_FS_LOCKWAIT:
    case VNODE_PROC_ASOUND:
    case VNODE_PROC_BUS_INPUT:
    case VNODE_SYS_FILE:
        return procfs_open(vp, flags);
    case VNODE_PROC_DISK:
        return synth_open_root(vp, flags, 0400u, CRED_R);
    case VNODE_PROC_ACPI_CALL:
        return synth_open_root(vp, flags, 0600u, open_want(flags));
    case VNODE_DEV_MADE:
        return synth_open_made(vp, flags);
    case VNODE_ENOTDIR:
        return -ENOTDIR;
    case VNODE_PROC_FD_LINK:
        return proc_fd_open(vp, flags);
    case VNODE_PROC_FDINFO:
        may = procfs_may_read(procfs_resolve_pid(vp->pid, vp->view.pidns_ino));
        if (procfs_resolve_id(vp) < 0) { /* asked last: a process reaped since is gone */
            return -ENOENT;
        }
        return may ? procfs_open(vp, flags) : -EACCES;
    case VNODE_PROC_NS_LINK:
        if (current_proc->walk_replay_mnt) {
            return -EXDEV;
        }
        return procfs_resolve_id(vp) < 0 ? -ENOENT
                                         : procfs_open_ns(procfs_resolve_id(vp), vp->procfd, flags);
    default:
        return procfs_ino_global(vp->kind) ? procfs_open(vp, flags) : -ENOENT;
    }
}

/** Check an open with `flags` of the synthetic directory at `vp`, of
 * process `pid`, against an ns directory's mode, 0511, and the owner stat
 * reports (`procfs_pid_owner`), as Linux's generic_permission answers a
 * read: 0 for another directory or an O_PATH open, which reads nothing, or
 * for a caller the mode lets read it; -EACCES for a caller other than its
 * owner and root, or -ENOENT for a process that is gone. */
static int32_t proc_ns_dir_read(const struct vpath *vp, int pid, int flags)
{
    uint32_t mode = synth_pid_dir_mode(vp), uid, gid;

    if (vp->kind != VNODE_PROC_NS_DIR || (flags & O_PATH)) {
        return 0;
    }
    if (procfs_pid_owner(pid, mode, &uid, &gid) != 0) {
        return -ENOENT;
    }
    return cred_access_bits(uid, gid, mode, CRED_R, 0);
}

/**
 * The permission check of the `want` bits, CRED_R for an open or CRED_X for
 * a chdir, over the directory of kind `kind` of the process `pid`: 0, or a
 * negative errno. /proc/PID/fd is judged as Linux's `proc_fd_permission`
 * judges it: by its mode, 0500, and its owner (`procfs_pid_owner`), with a
 * thread of the caller's own process always let in. A walk judges the owner
 * the lookup gives it now, and fchdir the one `own`, the record of a
 * descriptor open on the directory, keeps from its last lookup
 * (`procfs_owner_keep`), as Linux judges the inode's owner, which only a
 * lookup sets (fs/proc/fd.c:331-345); with no record, a process that has
 * ended is -ENOENT. /proc/PID/fdinfo, mode 0555, takes Linux's ptrace check
 * as well (`procfs_may_read`), -EACCES, and -ESRCH once the process has
 * ended, as Linux's `proc_fdinfo_permission` answers. Any other kind is 0.
 * With `use_real` both checks go by the real ids, as access(2)'s do.
 */
static int32_t proc_fd_dir_access(int kind, int pid, int want, const struct synth_owner *own,
                                  int use_real)
{
    if (own && kind == VNODE_PROC_FDINFO_DIR) {
        if (pid < 0)
            return -ESRCH;
        if (!procfs_may_read_as(pid, use_real))
            return procfs_held_pid(own) < 0 ? -ESRCH : -EACCES;
        return cred_access_bits(own->uid, own->gid, S_IFDIR | 0555, want, use_real);
    }
    if (!own || kind != VNODE_PROC_FD_DIR) {
        int rc = procfs_fd_dir_access(kind, pid, want, use_real);

        return rc == -ENOENT && kind == VNODE_PROC_FDINFO_DIR ? -ESRCH : rc;
    }
    if (procfs_same_group(pid)) {
        return 0;
    }
    return cred_access_bits(own->uid, own->gid, S_IFDIR | 0500, want, use_real);
}

/** hidepid= is judged first, as Linux's `proc_pid_permission` judges it:
 * -EPERM in a directory it hides the insides of, -ENOENT in one it hides. */
int proc_held_dir_permission(const struct vpath *vp, const struct synth_owner *own, int want,
                             int real)
{
    int pid = procfs_held_pid(own);

    if (pid >= 0 && procfs_hides(&vp->view, pid, PROC_HIDE_NOACCESS, real)) {
        return vp->view.hidepid == PROC_HIDE_NOACCESS ? -EPERM : -ENOENT;
    }
    if ((vp->kind == VNODE_PROC_PID && !vp->tid) || vp->kind == VNODE_PROC_TASK_DIR) {
        if (pid < 0)
            return -ESRCH;
    }
    if (vp->kind == VNODE_PROC_FD_DIR || vp->kind == VNODE_PROC_FDINFO_DIR)
        return proc_fd_dir_access(vp->kind, pid, want, own, real);
    return cred_access_bits(own->uid, own->gid, synth_pid_dir_mode(vp), want, real);
}

/** Whether a device directory or message directory still exists at open. */
static int synth_dir_present(const struct vpath *vp)
{
    if ((vp->kind == VNODE_SYS_DIR || vp->kind == VNODE_SYS_LINK) && SYSFS_KEYED(vp->sysent)) {
        return sysfs_device_exists(vp->sysent, vp->syskey);
    }
    if (vp->kind == VNODE_DEV_SUBDIR) {
        return devfs_subdir_present(vp->devdir);
    }
    if (vp->kind == VNODE_PROC_IRQ_DIR && vp->pid >= 0) {
        return procfs_irq_exists(vp->pid);
    }
    return 1;
}

/** Allocate a directory record with the coordinates its listing uses. */
static struct synth_dir *synth_directory_record(const struct vpath *vp,
                                                const struct synth_owner *own, int pid)
{
    if (vp->kind == VNODE_SYS_DIR || vp->kind == VNODE_SYS_LINK) {
        return synth_dir_alloc(VNODE_SYS_DIR, vp->sysent, vp->syskey);
    } else if (vp->kind == VNODE_PROC_IRQ_DIR || vp->kind == VNODE_PROC_ASOUND_DIR ||
               vp->kind == VNODE_PROC_BUS_DIR) {
        return synth_dir_alloc(vp->kind, vp->pid, 0);
    } else if (vp->kind == VNODE_DEV_SUBDIR) {
        return synth_dir_alloc(VNODE_DEV_SUBDIR, vp->devdir, 0);
    } else if (vp->kind == VNODE_DEV_MADE) {
        return synth_dir_alloc(VNODE_DEV_MADE, vp->syskey, 0);
    } else {
        return synth_dir_alloc(vp->kind,
                               vp->kind == VNODE_PROC_SYS_DIR ? vp->sysent
                               : own                          ? vp->pid
                                     : (int)procfs_pid_number((uint32_t)pid, vp->view.pidns_ino),
                               vp->tid);
    }
}

/**
 * Open a synthetic directory (/dev, /proc, /proc/<pid> and its fd, fdinfo
 * and ns, a thread's under /proc/<pid>/task, a directory of /proc/sys or of
 * /sys) for reading, and return the descriptor or a negative errno. The
 * descriptor keeps a record of its own (`synth_dir_alloc`), freed at the
 * last close, with the process's pid and, for a thread's directory, the
 * thread's id, as the proc mount's PID namespace numbers them, which is how its
 * listing, its /proc/PID/fd link and the names relative to it read them, so
 * they stay the thread's; and for an fd, fdinfo or task directory the owner
 * a lookup last gave it (`procfs_owner_keep`).
 *
 * The directory exists, so flags that contradict that fail. O_CREAT with
 * O_EXCL is -EEXIST whatever the access mode, since the usual form of an
 * exclusive create also asks for write access; then write access, or
 * O_CREAT, which asks for a file, is -EISDIR. /proc/PID/fd is read by its
 * mode and owner, and /proc/PID/fdinfo by those who may trace the process
 * (`proc_fd_dir_access`), -EACCES for any other caller. /proc/PID/ns, a
 * thread's among them, is read by its mode and owner (`proc_ns_dir_read`).
 * O_PATH in `flags`, which reads nothing, skips these checks, as Linux's
 * `do_o_path` opens with no permission check. A process, or a device of
 * /sys, that is gone is -ENOENT, as is a directory of /dev that is absent
 * (`devfs_subdir_present`), and a record the heap has no room for is
 * -ENFILE. A directory made under /dev is one the caller found there.
 */
static int32_t synth_open_dir(const struct vpath *vp, int flags, const struct synth_owner *own)
{
    fd_entry_t *e;
    int fd;
    int pid = 0, id = 0;
    struct synth_dir *sd;

    if (!own && synth_dir_of_proc(vp->kind)) {
        id = procfs_resolve_id(vp);
        if (id < 0) {
            return -ENOENT;
        }
        pid = procfs_resolve_pid(vp->pid, vp->view.pidns_ino);
    }
    if ((flags & O_CREAT) && (flags & O_EXCL)) {
        return -EEXIST;
    }
    if ((flags & 3) != 0 || (flags & O_CREAT)) {
        return -EISDIR;
    }
    fd = (flags & O_PATH) ? 0
         : own            ? proc_held_dir_permission(vp, own, CRED_R, 0)
                          : proc_fd_dir_access(vp->kind, id, CRED_R, NULL, 0);
    if (fd != 0) {
        return fd;
    }
    fd = own ? 0 : proc_ns_dir_read(vp, id, flags);
    if (fd != 0) {
        return fd;
    }
    if (!synth_dir_present(vp)) {
        return -ENOENT;
    }
    sd = synth_directory_record(vp, own, pid);
    if (!sd) {
        return -ENFILE;
    }
    sd->view = vp->view;
    if (own)
        procfs_owner_copy(&sd->own, own);
    else
        procfs_owner_keep(&sd->own, vp);
    fd = !sd->own.kept && synth_dir_of_proc(vp->kind) && !synth_self_link(vp)
             ? -ENOENT /* the process ended after the look above */
             : fd_alloc(current_proc->fds);
    if (fd < 0) {
        procfs_owner_drop(&sd->own);
        kfree(sd);
        return fd;
    }
    e = fd_slot(current_proc->fds, fd);
    e->type = FD_TYPE_SYNTH_DIR;
    e->node = NULL;
    e->sock = NULL;
    e->ops = NULL;
    e->priv = sd;
    e->ofd->offset = 0;
    e->ofd->status_flags |= OFD_OPEN_STATUS(flags); /* none for O_PATH's open */
    e->flags = (flags & O_PATH) ? FD_FLAG_PATH : FD_FLAG_READ;
    if (flags & O_CLOEXEC) {
        e->flags |= FD_FLAG_CLOEXEC;
    }
    fd_install(current_proc->fds, fd);
    return fd;
}

/**
 * Stamp the KRFFS node `node`, new in the directory `parent`, with the
 * creating process's identity: owner and group from the file-system ids,
 * the effective ones unless setfsuid or setfsgid set them apart, as the V7
 * creation rule gives a file to whoever its creator acts as, and the
 * permission bits of `mode` with the file-creation mask applied, the type
 * bits kept. A setgid parent gives its group instead, and its setgid bit to
 * a new directory, as Linux's `inode_init_owner` does. 0, or -EIO when a
 * header cannot be read or a store fails.
 */
static int krffs_stamp_new_node(krffs_node_t *node, const krffs_node_t *parent, uint32_t mode)
{
    uint32_t perm = mode & 07777u & ~current_proc->fs->umask;
    uint32_t gid = current_fsgid();
    krffs_node_t n;
    krffs_node_t p;

    if (krffs_node_head(node, &n) != 0 || krffs_node_head(parent, &p) != 0) {
        return -EIO;
    }
    if (p.mode & 02000u) {
        gid = p.gid;
        if ((n.mode & 0170000u) == 0040000u) {
            perm |= 02000u;
        }
    }
    if (krffs_node_set_owner(node, current_fsuid(), gid, KRFFS_SET_UID | KRFFS_SET_GID) != 0 ||
        krffs_node_set_mode(node, (uint16_t)((n.mode & ~07777u) | perm)) != 0) {
        return -EIO;
    }
    return 0;
}

/**
 * Whether `name` is the literal `lit`, byte for byte.
 */
static int name_is(const char *name, const char *lit)
{
    while (*name != '\0' && *name == *lit) {
        name++;
        lit++;
    }
    return *name == *lit;
}

/**
 * The framebuffer descriptor, for an open of the name "fb" with the open's
 * `flags`, or a negative errno: -EBUSY unless the caller owns the
 * framebuffer or descends from its owner, and -ENOMEM. One process at a
 * time owns it, by its thread group id, which
 * the descriptor's operations (display/fbdev.c), the console read and the
 * last close compare too, so any of its threads may use it. The open takes
 * the display at mode 13h for a new owner (`fb_take`), unblanking it first;
 * a second open by the same owner keeps its mode. The console's
 * backlight would stay off under the picture. O_CLOEXEC and the status
 * flags (`OFD_OPEN_STATUS`) are kept; the access mode is not, since the
 * descriptor reads and writes.
 */
static int32_t open_framebuffer(int flags)
{
    fd_entry_t *entry;
    int fd;
    int32_t rc;

    fd = fd_alloc(current_proc->fds);
    if (fd < 0) {
        return fd;
    }
    entry = fd_slot(current_proc->fds, fd);
    rc = fb_take(entry);
    if (rc != 0) {
        fd_free(current_proc->fds, fd);
        return rc;
    }

    entry = fd_slot(current_proc->fds, fd);
    entry->type = FD_TYPE_FRAMEBUFFER;
    entry->node = NULL;
    entry->ops = &fb_file_ops;
    entry->ofd->offset = 0;
    entry->ofd->status_flags = OFD_OPEN_STATUS(flags);
    entry->flags = FD_FLAG_READ | FD_FLAG_WRITE | ((flags & O_CLOEXEC) ? FD_FLAG_CLOEXEC : 0u);

    fd_install(current_proc->fds, fd);
    return fd;
}

/**
 * The mouse descriptor, read-only, for an open of the name "mouse" with the
 * open's `flags`, with the packets queued before the open dropped; -ENODEV
 * when no mouse of any kind was found. O_CLOEXEC and the status flags
 * (`OFD_OPEN_STATUS`) are kept.
 */
static int32_t open_mouse(int flags)
{
    fd_entry_t *entry;
    int fd;

    if (!input_mouse_present()) {
        return -ENODEV;
    }

    fd = fd_alloc(current_proc->fds);
    if (fd < 0) {
        return fd;
    }

    entry = fd_slot(current_proc->fds, fd);
    entry->type = FD_TYPE_MOUSE;
    entry->node = NULL;
    entry->ofd->offset = 0;
    entry->ofd->status_flags = OFD_OPEN_STATUS(flags);
    entry->flags = FD_FLAG_READ | ((flags & O_CLOEXEC) ? FD_FLAG_CLOEXEC : 0u);

    mouse_clear_packets();

    fd_install(current_proc->fds, fd);
    return fd;
}

/**
 * Whether `name` is the legacy device name `lit`: 1 for the name alone, 2
 * for the name followed by the last "." or ".." a path that names a
 * directory by its end keeps (`path_put_dot`), 0 for any other name.
 */
static int device_name(const char *name, const char *lit)
{
    while (*lit != '\0' && *name == *lit) {
        name++;
        lit++;
    }
    if (*lit != '\0') {
        return 0;
    }
    if (*name == '\0') {
        return 1;
    }
    return (name_is(name, "/.") || name_is(name, "/..")) ? 2 : 0;
}

/**
 * The open of a legacy device name, "fb" or "mouse", which `do_open` makes
 * before any walk: 1 with the descriptor or the errno in `*result` when
 * `name` is one of the two, 0 when it is not. Neither device is a
 * directory, so the name with a last "." or "..", and O_DIRECTORY, which a
 * trailing slash sets (`open_named`), are -ENOTDIR, before the display or
 * the mouse is touched, which are opened under the big lock. O_CLOEXEC and the
 * status flags are kept, and the other flags ignored.
 */
static int open_device_name(const char *name, int flags, int *result)
{
    int fb = device_name(name, "fb");
    int mouse = device_name(name, "mouse");
    int big;

    if (fb == 0 && mouse == 0) {
        return 0;
    }
    if (fb == 2 || mouse == 2 || (flags & O_DIRECTORY)) {
        *result = -ENOTDIR;
    } else {
        big = big_take();
        *result = fb ? open_framebuffer(flags) : open_mouse(flags);
        big_give(big);
    }
    return 1;
}

/**
 * Write into `through` the absolute path a retry of `open_link_target` walks
 * for the link at `name`, whose target `target` is `tlen` bytes: the target,
 * after the link's directory for a relative one, whose node `dir` the walk
 * to the link found and the page keeps as the retry's start
 * (`path_buf_set_dir`), so that the retry goes on from where that walk
 * stood. `tlen`, or ENAMETOOLONG.
 */
static int link_through(const char *name, const struct vfs_ref *dir, const char *target,
                        uint32_t tlen, char *through, uint32_t through_size)
{
    uint32_t dlen = (uint32_t)k_strlen(name), cut;
    char was;

    if (target[0] == '/') {
        k_memcpy(through, target, tlen + 1);
        path_buf_set_dir(through, NULL, NULL, NULL);
        return (int)tlen;
    }
    while (dlen > 0 && name[dlen - 1] != '/') {
        dlen--;
    }
    if (1 + dlen + tlen + 1 > through_size) {
        return -ENAMETOOLONG;
    }
    k_memmove(through + 1, name, dlen);
    through[0] = '/';
    k_memcpy(through + 1 + dlen, target, tlen + 1);
    /* the directory's path alone, "/" for the start's own */
    cut = dlen > 0 ? dlen : 1;
    was = through[cut];
    through[cut] = '\0';
    path_buf_set_dir(through, dir->mnt, dir->node, through);
    through[cut] = was;
    return (int)tlen;
}

/**
 * The target of a symbolic link at `name` whose own target is missing, for
 * O_CREAT to create: as on Linux, the target is what is created. `name` is
 * a path as `do_open` takes it, without its first slash. Returns 1 with the
 * target's absolute path in `through`, the link's directory in front of a
 * relative one, for the retry to take from `through + 1`; 0 when `name`
 * names nothing, for the open to create it, or "." or "..", or a name that
 * is not a link, the open's own answer standing; or a negative errno: the
 * error of the walk to the link's directory or of its lookup there, which
 * the open returns as it is, ELOOP once `followed` passes the resolver's
 * bound of forty links, ENOENT for an empty target, which names nothing,
 * as the resolver answers, ENOMEM or ENAMETOOLONG. `name` may be
 * `through + 1`, from the link before. The open checks the stamp of its
 * first walk before it makes the file (`do_open`), so a change of what a
 * path names between the walks here and the creation sends the whole open
 * round again.
 *
 * One walk finds the link's directory and the link is looked up in it,
 * and a relative target is walked from that directory, which `through`
 * keeps as the retry's start (`path_buf_set_dir`), as Linux's open goes on
 * from the link's parent (`step_into`, fs/namei.c in 6.12): the retry does
 * not walk the directory's path again, which a rename or a mount since the
 * walk could have sent elsewhere. An absolute target keeps no start.
 */
static int open_link_target(const char *name, char *through, uint32_t through_size, int *followed)
{
    struct vfs_ref dir, linkref;
    struct vfs_stat lst;
    char leaf[VFS_NAME_MAX + 1];
    char *target;
    int tlen;
    int is_link;

    walk_gate(WALK_GATE_LINK);
    tlen = vfs_resolve(0, name, VFS_WALK_PARENT | VFS_WALK_NOFOLLOW, &dir, leaf, sizeof(leaf));
    if (tlen != 0) {
        return tlen;
    }
    tlen = leaf_is_dot(leaf) ? -ENOENT : vfs_resolve(&dir, leaf, VFS_WALK_NOFOLLOW, &linkref, 0, 0);
    if (tlen != 0) {
        vfs_ref_release(&dir);
        return tlen == -ENOENT ? 0 : tlen;
    }
    is_link = !vfs_synth_vpath(linkref.mnt, linkref.node) && linkref.mnt->type->ops->readlink &&
              vfs_getattr(linkref.mnt, linkref.node, &lst) == 0 &&
              (lst.mode & 0170000u) == 0120000u;
    if (!is_link) {
        vfs_ref_release(&linkref);
        vfs_ref_release(&dir);
        return 0;
    }
    target = path_buf_get();
    if (!target) {
        vfs_ref_release(&linkref);
        vfs_ref_release(&dir);
        return -ENOMEM;
    }
    tlen = linkref.mnt->type->ops->readlink(linkref.mnt, linkref.node, target, VFS_PATH_MAX);
    vfs_ref_release(&linkref);
    if (tlen == 0) {
        tlen = -ENOENT;
    } else if (tlen >= VFS_PATH_MAX) {
        tlen = -ENAMETOOLONG;
    } else if (tlen > 0) {
        target[tlen] = '\0'; /* `readlink` gives the text without one */
    }
    if (tlen >= 0 && ++*followed > VFS_LINK_MAX) {
        tlen = -ELOOP;
    }
    if (tlen >= 0) {
        tlen = link_through(name, &dir, target, (uint32_t)tlen, through, through_size);
    }
    vfs_ref_release(&dir);
    path_buf_put(target);
    return tlen < 0 ? tlen : 1;
}

/**
 * The permission bits of `mode` a creation in a directory of `mnt` hands its
 * type: less the umask, unless the file system applies it itself, where the
 * directory has no default ACL (`sb_posixacl`), as Linux's
 * `mode_strip_umask` leaves it to `posix_acl_create`.
 */
static uint32_t mode_strip_umask(struct vfs_mount *mnt, uint32_t mode)
{
    return vfs_mount_base(mnt)->sb_posixacl ? mode & 07777u
                                            : mode & 07777u & ~current_proc->fs->umask;
}

/**
 * Make `leaf` in the held directory `parent`, whose namespace lock the
 * caller holds: a regular file for a `mode` with no type bits or S_IFREG's,
 * and a FIFO, a socket or a device node with the number `rdev` for theirs.
 * The permission bits are masked by the umask (`mode_strip_umask`) and the
 * owner is the caller; the KRFFS root, through any mount of it, a bind or a
 * mount namespace's copy among them, takes both from the stamp after the
 * node is made, since its type ignores the mode it is given, both inside
 * one change of what paths name (`vfs_seq_begin`), so that no walk takes
 * the node before it has them. `flags` are the open's that makes a regular
 * file and opens it next, or NULL for mknod(2). Returns 0 with the new node
 * held in `*made`, or the type's errno.
 */
static int node_make(const struct vfs_ref *parent, const char *leaf, uint32_t mode, uint32_t rdev,
                     const int *flags, void **made)
{
    uint32_t type = mode & S_IFMT;
    int root = mnt_is_root(vfs_mount_base(parent->mnt));
    uint32_t perm = root ? (mode & 07777u) : mode_strip_umask(parent->mnt, mode);
    int rc;

    if (root) {
        vfs_seq_begin();
    }
    if ((type == 0 || type == S_IFREG) && flags) {
        rc = vfs_create_open(parent->mnt, parent->node, leaf, perm, *flags, made);
    } else if (type == 0 || type == S_IFREG) {
        rc = vfs_create(parent->mnt, parent->node, leaf, perm, made);
    } else {
        rc = vfs_mknod(parent->mnt, parent->node, leaf, type | perm, rdev, made);
    }
    if (rc == 0 && root) {
        rc = krffs_stamp_new_node((krffs_node_t *)*made, (krffs_node_t *)parent->node, mode);
    }
    if (root) {
        vfs_seq_end();
    }
    return rc;
}

/* What `dir_recheck` checks again under a directory's lock. */
#define RECHECK_WRITE 1 /* write and search permission on the directory */
#define RECHECK_MOUNT 2 /* a mount on the name is -EBUSY */
#define RECHECK_NEW   4 /* a nameless mount of the name is -EEXIST, for a new name */

/**
 * Check again, under the lock of the directory `parent` (`vfs_node_lock`),
 * what a caller checked of it and of its name `leaf` before it took the
 * lock, the checks `what` names, so that a chmod or a mount that ran while
 * the caller slept is seen. A type that sets `file_locked`, whose walk held
 * nothing, has them all checked; on another, whose namespace lock this is,
 * the write permission, which a chmod changes without moving the walk
 * sequence, and the mounts only on the first, since a mount moves the
 * sequence the caller's hand-off checks. `st` is the stamp of the call's
 * first walk: when it no longer holds, a KRFFS relocation may have moved
 * `parent`'s node since, and nothing is judged, for the caller's
 * `walk_handoff` to send the call round again. 0 or the first refusal.
 */
static int32_t dir_recheck(const struct vfs_ref *parent, const char *leaf, int what,
                           const struct vfs_stamp *st)
{
    int locked = vfs_file_locked(parent->mnt);
    int32_t rc = 0;

    if (st && !vfs_stamp_holds(st)) {
        return 0;
    }
    if ((what & RECHECK_WRITE) && mnt_is_root(vfs_mount_base(parent->mnt))) {
        rc = cred_access_node((krffs_node_t *)parent->node, CRED_W | CRED_X, 0);
    } else if (what & RECHECK_WRITE) {
        rc = cred_access_ref(parent, CRED_W | CRED_X, 0);
    }
    if (!locked) {
        return rc;
    }
    if (rc == 0 && (what & RECHECK_MOUNT) && vfs_leaf_mount(parent->mnt, parent->node, leaf)) {
        rc = -EBUSY;
    }
    if (rc == 0 && (what & RECHECK_NEW) && vfs_leaf_named(parent->mnt, parent->node, leaf)) {
        rc = -EEXIST;
    }
    return rc;
}

/**
 * Take the lock of the directory `parent` for a change to its name `leaf`
 * (`vfs_node_lock`) and check again under it what `what` names
 * (`dir_recheck`), against the call's first stamp `st`. Returns 0 or the
 * refusal; the lock is held either way, and the caller gives it back with
 * `vfs_node_unlock`.
 */
static int32_t dir_lock(const struct vfs_ref *parent, const char *leaf, int what,
                        const struct vfs_stamp *st)
{
    vfs_node_lock(parent);
    return dir_recheck(parent, leaf, what, st);
}

/**
 * Whether `name` is in directory `dir` of `mnt`: 1 or 0, or a negative errno
 * for a lookup that failed another way. The node a lookup takes goes back.
 * The name is looked up through the name cache (`dcache_lookup`), as Linux's
 * walk to a new name looks in the dcache first (`lookup_one_qstr_excl`,
 * fs/namei.c): a type changes a directory's names under the directory's
 * lock and forgets each name it changes, so the cache answers as the type
 * would at some moment of the call, and a name made after it is the type's
 * own -EEXIST at the creation. The cache is keyed by the base mount
 * (`vfs_mount_base`), the one every change forgets names under, so a bind
 * or a namespace's copy reads the same entries.
 */
static int name_present(struct vfs_mount *mnt, void *dir, const char *name)
{
    struct vfs_mount *base = mnt->bind_of ? mnt->bind_of : mnt;
    void *found;
    int rc = dcache_lookup(base, dir, name, &found);

    if (rc == -ENOENT) {
        return 0;
    }
    if (rc != 0) {
        return rc;
    }
    if (base->type->ops->put) {
        base->type->ops->put(base, found);
    }
    return 1;
}

/**
 * Make the file `w->leaf` in the directory `w->dir` that a walk of stamp
 * `w->st` found, of the permission bits `mode`, for an open with `flags`: the
 * body of `open_create` and of an open without the big lock. The directory's
 * write bit is checked, and again under its lock, where the type sets
 * `file_locked` (`dir_lock`), and the node is made there by `node_make`; a type
 * that sets `ns_serialised` has its lock from the walk. 0 with the node held in
 * `*made` and, with `entry` not NULL, its name's record in `*entry`; 1 when
 * another creator held the lock first and O_EXCL is clear; CALL_AGAIN when what
 * the walk found changed before the lock was taken (`walk_handoff`); or a
 * negative errno: -EROFS under /dev or /proc or on a read-only mount, the
 * permission's, or the type's.
 */
static int create_in(const struct name_walk *w, int flags, uint32_t mode, void **made,
                     struct vfs_name **entry)
{
    const struct vfs_ref *parent = &w->dir;
    int held = parent->mnt->type->ns_serialised;
    int rc;

    if (vfs_synth_vpath(parent->mnt, parent->node)) {
        return -EROFS; /* nothing is created under /dev or /proc */
    }
    if (mnt_is_root(parent->mnt)) {
        rc = (int)cred_access_node((krffs_node_t *)parent->node, CRED_W, 0);
    } else if (vfs_mount_rdonly(parent->mnt)) {
        rc = -EROFS;
    } else {
        rc = (int)cred_access_ref(parent, CRED_W, 0);
    }
    if (rc != 0) {
        return rc;
    }
    if (!held) {
        rc = dir_lock(parent, w->leaf, RECHECK_WRITE, &w->st);
    }
    if (rc == 0) {
        rc = walk_handoff(&w->st);
    }
    if (rc == 0) {
        rc = node_make(parent, w->leaf, mode, 0, &flags, made);
    }
    if (rc == 0 && entry && !mnt_is_root(parent->mnt)) {
        rc = vfs_name_capture(parent, w->leaf, entry);
        if (rc != 0) {
            struct vfs_ref child;

            child.mnt = parent->mnt;
            child.node = *made;
            vfs_ref_put(&child);
            rc = -ENOMEM;
        }
    }
    if (!held) {
        vfs_node_unlock(parent);
    }
    return rc == -EEXIST && !(flags & O_EXCL) ? 1 : rc;
}

/**
 * The missing-file half of O_CREAT: hold the parent of `name` and make the
 * file there (`create_in`). Returns 0 with `ref` on the new node, held by its
 * creation, and the parent node's hold given back; 1 when another creator held
 * the lock first and O_EXCL is clear, so the caller opens what it made;
 * CALL_AGAIN when what the walk found changed before the lock was taken, the
 * walk being the caller's own of stamp `first` when that is not NULL, for the
 * caller to walk again; or a negative errno.
 *
 * The walk takes the namespace lock only on a type that sets `ns_serialised`,
 * and there success keeps it through the registration of the open handle; on
 * another type `create_in` takes the lock of the change alone and gives it
 * back at once.
 */
static int open_create(const char *name, int flags, uint32_t mode, struct vfs_ref *ref,
                       struct vfs_name **entry, const struct vfs_stamp *first)
{
    struct name_walk w;
    void *made = NULL;
    int rc;

    rc = vfs_resolve(0, name, VFS_WALK_PARENT | VFS_WALK_LOCK, &w.dir, w.leaf, sizeof(w.leaf));
    if (rc != 0) {
        return rc;
    }
    vfs_stamp_get(&w.st);
    if (first) {
        w.st = *first;
    }
    if (!w.dir.mnt->type->ns_serialised) {
        walk_gate(WALK_GATE_HANDOFF);
    }
    rc = create_in(&w, flags, mode, &made, entry);
    if (rc != 0) {
        vfs_walk_unlock(w.dir.mnt);
        vfs_ref_release(&w.dir);
        return rc;
    }
    ref->mnt = w.dir.mnt;
    ref->node = made;
    if (w.dir.mnt->type->ops->put) {
        w.dir.mnt->type->ops->put(w.dir.mnt, w.dir.node);
    }
    return 0;
}

/**
 * The FIFO half of `open_special`: the descriptor `fd` the open reserved, whose
 * description holds the file and its mount, as a regular file's does, made an
 * end of the file's pipe. The walk's lock goes before `fifo_attach`, which may
 * wait for the other end, with the slot still a reservation, which no lookup
 * finds until it is published. Returns the descriptor or a negative errno,
 * with `ref` released and the reservation installed or freed either way.
 */
static int32_t open_fifo(struct vfs_ref *ref, int fd, uint64_t ino, int flags,
                         struct vfs_name *name)
{
    struct vfs_mount *mnt = ref->mnt;
    fd_entry_t *e = fd_slot(current_proc->fds, fd);
    int32_t rc;

    rc = vfs_open_node(mnt, ref->node, flags, &e->ofd->fhandle);
    if (rc != 0) {
        vfs_walk_unlock(mnt);
        vfs_ref_release(ref);
        fd_free(current_proc->fds, fd);
        return rc;
    }
    e->ofd->vmnt = mnt;
    vfs_wb_err_sample(mnt, &e->ofd->wb_seen, &e->ofd->sb_seen);
    e->ofd->vnode = ref->node;
    e->ofd->ino = ino;
    e->ofd->ino_seen = vfs_ino_err_sample(mnt, ino);
    e->ofd->name = vfs_name_ref(name);
    vfs_desc_open(mnt);
    vfs_walk_unlock(mnt);
    vfs_leave(mnt);
    rc = fifo_attach(e, vfs_mount_base(mnt), ino, flags);
    if (rc != 0) {
        fd_release_orphan(e);
        fd_free(current_proc->fds, fd);
        return rc;
    }
    fd_install(current_proc->fds, fd);
    return fd;
}

/**
 * The device half of `open_special`: the /dev device a device node's number
 * and kind name, opened as an open of its /dev path opens it, without the
 * permission check the node's own mode has already made. A pseudo-terminal
 * slave is major 136 and its index in the system's devpts. A number no
 * device present has is ENXIO. A ptmx, 5:2, whose entry `entry` is, opens a
 * pair of the devpts mounted at `pts` in its directory, if one is.
 */
static int32_t open_device(int block, uint32_t rdev, int flags, const struct vfs_name *entry)
{
    uint32_t major = (rdev >> 8) & 0xFFFu;
    uint32_t minor = (rdev & 0xFFu) | ((rdev >> 12) & 0xFFF00u);

    if (!block && major == 136) {
        return minor < PTY_KERNEL_INDEX ? pty_open_slave((int)minor, flags, 0) : -ENXIO;
    }
    if (!block && major == 5 && minor == 2 && entry) {
        struct vfs_ref dir;
        int pts;

        vfs_name_dir(entry, &dir);
        pts = vfs_pts_beside(&dir);
        vfs_desc_close(dir.mnt, dir.node, NULL);
        if (pts != 0) {
            int32_t rc = ptmx_open(pts, flags);

            pts_drop(pts);
            return rc;
        }
    }
    return devfs_open_number(block, rdev, flags);
}

/**
 * The device half of `open_special` for the device node at `ref`, whose
 * checks have passed: the device opened (`open_device`) into the lowest free
 * descriptor, as `fd`, the open's reservation, is freed first, with the node
 * kept by the new description (`dev_node`). Until then the node is kept by a
 * description of its own, since the device's open may sleep. Only tmpfs and
 * ext2 make device nodes, and the hold of either keeps a node with no name
 * until its last put. The device is opened under the big lock, which most still
 * need. Returns the descriptor or a negative errno, with `ref` and the walk's
 * lock released either way.
 */
static int32_t open_device_node(struct vfs_ref *ref, int fd, int block, uint32_t rdev, int flags,
                                struct vfs_name *name)
{
    struct vfs_mount *mnt = ref->mnt;
    struct open_file *keep = fd_ofd_new(), *to;
    int32_t rc;
    int big;

    if (!keep) {
        vfs_walk_unlock(mnt);
        vfs_ref_release(ref);
        fd_free(current_proc->fds, fd);
        return -ENOMEM;
    }
    keep->dev_mnt = mnt;
    keep->dev_node = ref->node;
    vfs_desc_open(mnt);
    vfs_walk_unlock(mnt);
    vfs_leave(mnt);
    fd_free(current_proc->fds, fd);
    big = big_take();
    rc = open_device(block, rdev, flags, name);
    big_give(big);
    to = rc >= 0 ? fd_slot(current_proc->fds, rc)->ofd : NULL;
    if (to && !to->dev_mnt) {
        to->dev_mnt = keep->dev_mnt;
        to->dev_node = keep->dev_node;
        keep->dev_mnt = NULL;
        keep->dev_node = NULL;
        if (!to->name) {
            to->name = vfs_name_ref(name);
        }
    }
    fd_ofd_unref(keep);
    return rc;
}

/**
 * The refusals of `open_special` for the node at `ref`, of the file type
 * `type` (S_IFIFO, S_IFSOCK, S_IFCHR or S_IFBLK), opened with `flags`, in
 * open's order: -EEXIST for O_CREAT|O_EXCL, -ENOTDIR for O_DIRECTORY, the
 * permission the access mode asks for, -EACCES for a device node on a mount
 * with MS_NODEV, then -EINVAL for O_DIRECT on a FIFO or a character device,
 * which Linux's do_dentry_open refuses for a file without direct I/O.
 * Returns 0 when none applies. The caller holds the walk's lock.
 */
static int32_t open_special_refused(struct vfs_ref *ref, uint32_t type, int flags)
{
    unsigned acc = (unsigned)flags & 3u;
    int want = acc == 0 ? CRED_R : (acc == 1 ? CRED_W : (CRED_R | CRED_W));
    int32_t rc;

    if ((flags & O_CREAT) && (flags & O_EXCL)) {
        return -EEXIST;
    }
    if (flags & O_DIRECTORY) {
        return -ENOTDIR;
    }
    if (mnt_is_root(ref->mnt)) {
        rc = cred_access_node((krffs_node_t *)ref->node, want, 0);
    } else {
        rc = cred_access_ref(ref, want, 0);
    }
    if (rc == 0 && (type == S_IFCHR || type == S_IFBLK) && (ref->mnt->flags & VFS_MS_NODEV)) {
        rc = -EACCES;
    }
    if (rc == 0 && (flags & O_DIRECT) && (type == S_IFIFO || type == S_IFCHR)) {
        rc = -EINVAL;
    }
    return rc;
}

/** The device program's judgement of an open with `flags` of the device
 * node of number `rdev`, a block device's when `block`: EPERM for a number
 * it refuses, whether or not a device has it, since Linux's inode_permission
 * asks the device cgroup before the device's own open. 0 or -EPERM. */
static int32_t open_device_allowed(int block, uint32_t rdev, int flags)
{
    static const unsigned access[4] = {DEVFS_ACC_READ, DEVFS_ACC_WRITE,
                                       DEVFS_ACC_READ | DEVFS_ACC_WRITE,
                                       DEVFS_ACC_READ | DEVFS_ACC_WRITE};
    uint32_t major = (rdev >> 8) & 0xFFFu;
    uint32_t minor = (rdev & 0xFFu) | ((rdev >> 12) & 0xFFF00u);

    return devfs_check(block, major, minor, access[flags & 3]);
}

/**
 * Open the file of a namespace that `ref` holds on a mount of nsfs, which a
 * bind of /proc/PID/ns/KIND made, as an open of that link opens it: a
 * descriptor of its own on the namespace (`nsfs_open`), with the walk's lock
 * let go, `ref` released and the reservation `fd` given back. EEXIST for
 * O_CREAT|O_EXCL, ENOTDIR for O_DIRECTORY, and EACCES for an open for
 * writing, as for the link (`procfs_open_ns`).
 */
static int32_t open_nsfs(struct vfs_ref *ref, int fd, int flags)
{
    struct ns_common *c = nsfs_node_ns(ref->node);
    int32_t rc;

    vfs_walk_unlock(ref->mnt);
    ns_get(c);
    vfs_ref_release(ref);
    fd_free(current_proc->fds, fd);
    if ((flags & O_CREAT) && (flags & O_EXCL)) {
        rc = -EEXIST;
    } else if (flags & O_DIRECTORY) {
        rc = -ENOTDIR;
    } else if (flags & 3) {
        rc = -EACCES;
    } else {
        rc = nsfs_open(c, (uint32_t)flags);
    }
    ns_put(c);
    return rc;
}

/**
 * Open the FIFO, the socket file or the device node at `ref`, which name no
 * bytes of their own: 1 with the descriptor or the errno in `*result`, `ref`
 * and the walk's lock released, and the descriptor `fd` the open reserved
 * taken, by a FIFO, or freed, since a device's open takes a descriptor of
 * its own; 0, with all three as they were, for any other node, which the
 * ordinary open takes, and for a node of a mounted type whose attributes
 * cannot be read, so that the ordinary open reports the error. `name`, the
 * node's entry or NULL, is held again by the description of a FIFO or of a
 * device opened through a node of tmpfs or ext2, so that a bind through
 * /proc/PID/fd/N can name the node (`procfs_fd_ref`).
 *
 * The checks are open's, in its order: O_CREAT|O_EXCL is EEXIST,
 * O_DIRECTORY is ENOTDIR, then the permission the access mode asks for; a
 * device node on a mount with MS_NODEV is EACCES, as on Linux, and a number
 * the device program refuses EPERM (`open_device_allowed`). O_TRUNC is
 * ignored, and a read-only mount does not refuse an open for writing, since
 * nothing is written to the file. A socket file is ENXIO, as it is on Linux,
 * whose sockets are reached by connect(2).
 *
 * A FIFO's pipe is found by the file's mount and a number that names the
 * file alone for as long as an end is open: a mounted type's inode number,
 * and on the KRFFS root the node's address, since the root numbers a file
 * by its directory and its name, which a rename changes and two names can
 * share. The mount is the base (`vfs_mount_base`), and a bind of the root
 * keys a FIFO by its node as well, so every alias of the file reaches one
 * pipe. The node stays where it is, a FIFO having no bytes to move, and
 * keeps its place, nameless after an unlink, while an end holds it
 * (`fd_node_holders`).
 */
static int open_special(struct vfs_ref *ref, int fd, int flags, struct vfs_name *name,
                        int32_t *result)
{
    struct vfs_mount *mnt = ref->mnt;
    uint32_t type, rdev = 0;
    uint64_t ino;
    int32_t rc;

    if (vfs_mount_base(mnt)->type == &vfs_nsfs_type) {
        *result = open_nsfs(ref, fd, flags);
        return 1;
    }
    if (mnt_is_root(vfs_mount_base(mnt))) {
        krffs_node_t *node = ref->node;

        krffs_node_t head;

        if (node == krffs_fs->node || krffs_node_head(node, &head) != 0) {
            return 0;
        }
        type = krffs_mode_type(head.mode);
        ino = (uint64_t)(uintptr_t)node;
    } else {
        struct vfs_stat st;

        if (vfs_getattr(mnt, ref->node, &st) != 0) {
            return 0;
        }
        type = st.mode & S_IFMT;
        rdev = st.rdev;
        ino = st.ino;
    }
    if (type != S_IFIFO && type != S_IFSOCK && type != S_IFCHR && type != S_IFBLK) {
        return 0;
    }
    rc = open_special_refused(ref, type, flags);
    if (rc == 0 && (type == S_IFCHR || type == S_IFBLK)) {
        rc = open_device_allowed(type == S_IFBLK, rdev, flags);
    }
    if (rc == 0 && type == S_IFIFO) {
        *result = open_fifo(ref, fd, ino, flags, name);
        return 1;
    }
    if (rc == 0 && type != S_IFSOCK) {
        *result = open_device_node(ref, fd, type == S_IFBLK, rdev, flags, name);
        return 1;
    }
    vfs_walk_unlock(mnt);
    vfs_ref_release(ref);
    fd_free(current_proc->fds, fd);
    *result = rc == 0 ? -ENXIO : rc;
    return 1;
}

/**
 * Check an open of `ref` with `flags` from its attributes `st`, in the
 * order open(2) keeps: EEXIST for
 * O_CREAT|O_EXCL; ELOOP for a symbolic link itself, which the walk stops at
 * under O_NOFOLLOW; EISDIR for a directory opened for writing, with O_TRUNC
 * or with O_CREAT, which asks for a file, as on Linux; ENOTDIR for
 * O_DIRECTORY on anything else. Then come EROFS for a write-side request on a
 * read-only file system or for O_TRUNC on a read-only mount; the inode
 * permission the access mode and O_TRUNC ask for; EPERM for an append-only
 * write without O_APPEND or with O_TRUNC; and EBUSY for O_TRUNC of a
 * file that backs a loop device. Returns 0 or a negative errno. The caller
 * holds `ref`. The truncation is `open_install`'s, through the open handle.
 */
static int open_mounted_check(const struct vfs_ref *ref, const struct vfs_stat *st, int flags)
{
    int rc;
    unsigned acc = (unsigned)flags & 3u;
    int want = acc == 0 ? CRED_R : (acc == 1 ? CRED_W : (CRED_R | CRED_W));
    uint32_t type = st->mode & S_IFMT;

    if ((flags & O_CREAT) && (flags & O_EXCL)) {
        return -EEXIST;
    }
    if (type == 0120000u) {
        return -ELOOP;
    }
    if (type == S_IFDIR && (acc != 0 || (flags & (O_TRUNC | O_CREAT)))) {
        return -EISDIR;
    }
    if (type != S_IFDIR && (flags & O_DIRECTORY)) {
        return -ENOTDIR;
    }
    if (flags & O_TRUNC) {
        if (vfs_mount_rdonly(ref->mnt)) {
            return -EROFS;
        }
        want |= CRED_W;
    }
    rc = (int)cred_access_attrs(ref, st, want, 0);
    if (rc != 0) {
        return rc;
    }
    if (st->flags_known && (st->flags & VFS_FL_APPEND) &&
        ((acc != 0 && !(flags & O_APPEND)) || (flags & O_TRUNC))) {
        return -EPERM;
    }
    if ((flags & O_TRUNC) && loop_backs(ref->mnt, ref->node)) {
        return -EBUSY;
    }
    return 0;
}

/** Check an existing node for the full open, releasing `ref` on error. */
static int open_mounted_node(struct vfs_ref *ref, int flags)
{
    struct vfs_stat st;
    int rc = vfs_getattr(ref->mnt, ref->node, &st);

    if (rc == 0) {
        rc = open_mounted_check(ref, &st, flags);
    }
    if (rc != 0) {
        vfs_ref_release(ref);
    }
    return rc;
}

/**
 * The same checks on a node of the KRFFS root: EEXIST for O_CREAT|O_EXCL;
 * EISDIR for the root or a directory opened for writing, with O_TRUNC or
 * with O_CREAT, which asks for a file; ENOTDIR for O_DIRECTORY on anything
 * else; then the permission the access mode asks for, O_TRUNC asking for
 * write. The truncation is done by `open_install` after it reserves write
 * access, so a running program gives -ETXTBSY. Returns 0, or a negative
 * errno with the reference released.
 */
static int open_root_node(struct vfs_ref *ref, int flags)
{
    krffs_node_t *node = ref->node;
    int is_dir = krffs_node_is_dir(node);
    unsigned acc = (unsigned)flags & 3u;
    int want;
    int32_t crc;

    if (is_dir < 0) {
        vfs_ref_release(ref);
        return -EIO;
    }
    if ((flags & O_CREAT) && (flags & O_EXCL)) {
        vfs_ref_release(ref);
        return -EEXIST;
    }
    if (is_dir && (acc != 0 || (flags & (O_TRUNC | O_CREAT)))) {
        vfs_ref_release(ref);
        return -EISDIR;
    }
    if (!is_dir && (flags & O_DIRECTORY)) {
        vfs_ref_release(ref);
        return -ENOTDIR;
    }
    if (acc == 0) {
        want = CRED_R;
    } else if (acc == 1) {
        want = CRED_W;
    } else {
        want = CRED_R | CRED_W;
    }
    if (flags & O_TRUNC) {
        want |= CRED_W;
    }
    crc =
        (flags & O_TRUNC) && vfs_mount_rdonly(ref->mnt) ? -EROFS : cred_access_node(node, want, 0);
    if (crc != 0) {
        vfs_ref_release(ref);
        return crc;
    }
    return 0;
}

/**
 * O_TRUNC of the description `ofd`, open on the mount `mnt`: the file cut to
 * nothing under its lock, then the set-id bits cleared for a caller without
 * privilege, which a refused truncation leaves alone, and the pages of its
 * shared mappings let go. 0, the file system's error, the clear's, or
 * CALL_AGAIN with nothing cut when what the walk of stamp `st` found
 * changed before the lock was taken (`walk_handoff`), but never once the
 * open itself has cut the file (`vfs_open_cut`), since another walk could
 * cut a second one. May sleep, and takes `ofd` because the descriptor table
 * may move meanwhile.
 */
static int open_truncate(struct open_file *ofd, struct vfs_mount *mnt, const struct vfs_stamp *st)
{
    struct vfs_ref file;
    int own = file_lock(ofd, &file);
    int rc, kill = 0;

    rc = st && !vfs_open_cut(mnt, ofd->fhandle) ? walk_handoff(st) : 0;
    if (rc != 0) {
        file_unlock(&file, own);
        return rc;
    }
    rc = vfs_truncate(mnt, ofd->fhandle, 0, 1);
    if (rc == 0) {
        kill = write_kill_setid(ofd);
    }
    if (rc == 0 && own) {
        filemap_file_truncated(mnt, ofd->ino, 0);
    }
    file_unlock(&file, own);
    return rc != 0 ? rc : kill;
}

/**
 * Whether an open with `flags` of a file of the type bits `mode` on the
 * mount `mnt` is refused for its O_DIRECT, as Linux refuses a file without
 * FMODE_CAN_ODIRECT with -EINVAL: on a type that takes none, and on any
 * type for a file that is not regular, but for a directory of a type whose
 * O_DIRECT goes to the device, whose directories Linux opens with it, as
 * ext2's address space has `direct_IO`. O_PATH drops O_DIRECT. 1 or 0.
 */
static int open_direct_refused(struct vfs_mount *mnt, uint32_t mode, int flags)
{
    int how = vfs_mount_base(mnt)->type->direct_io;

    if ((flags & (O_DIRECT | O_PATH)) != O_DIRECT) {
        return 0;
    }
    if ((mode & S_IFMT) == S_IFREG) {
        return how == VFS_DIRECT_NONE;
    }
    return !((mode & S_IFMT) == S_IFDIR && how == VFS_DIRECT_SECTOR);
}

/**
 * Give the description `ofd` of the file `ref` names its inode number, and
 * `*type` whether the file is a directory, for `open_install`; a file of a
 * mounted file system also has the path `name` recorded. Returns 0, or what
 * the file system's getattr answers, or -EIO for a header of the KRFFS root
 * that cannot be read.
 */
static int open_install_kind(const struct vfs_ref *ref, struct open_file *ofd, const char *name,
                             fd_type_t *type)
{
    krffs_node_t head;

    if (!mnt_is_root(ref->mnt)) {
        struct vfs_stat vst;
        int rc = vfs_getattr(ref->mnt, ref->node, &vst);

        if (rc != 0) {
            return rc;
        }
        *type = (vst.mode & 0170000u) == 0040000u ? FD_TYPE_DIR : FD_TYPE_FILE;
        ofd->ino = vst.ino;
        ofd_record_path(ofd, name);
        return 0;
    }
    if (ref->node == krffs_fs->node) {
        *type = FD_TYPE_DIR;
        ofd->ino = 1;
        return 0;
    }
    if (krffs_node_head(ref->node, &head) != 0) {
        return -EIO;
    }
    *type = KRFFS_IS_DIR(head.mode) ? FD_TYPE_DIR : FD_TYPE_FILE;
    ofd->ino = krffs_node_ino(&head);
    return 0;
}

/** Record the upper inode if the open copied an overlay file up. */
static void open_copy_up_ino(const struct vfs_ref *ref, struct open_file *ofd)
{
    struct vfs_stat st;

    if (overlay_upper(ref->mnt, ofd->fhandle) && vfs_getattr(ref->mnt, ref->node, &st) == 0) {
        ofd->ino = st.ino;
    }
}

/** Give `entry`, whose description is open on a file of debugfs, the file's
 * own operations (`debugfs_bind`), under the big lock, which its registrant may
 * need. 0 or a negative errno. */
static int32_t open_bind(fd_entry_t *entry, int flags)
{
    int big = big_take();
    int32_t rc = debugfs_bind(entry->ofd->vnode, entry, flags);

    big_give(big);
    return rc;
}

/** End what `open_bind` opened in `entry`, for an open that fails after it. */
static void open_unbind(fd_entry_t *entry)
{
    int big;

    if (entry->ops && entry->ops->close) {
        big = big_take();
        entry->ops->close(entry);
        big_give(big);
    }
}

/**
 * The descriptor for an opened node, in the slot `fd` the open reserved,
 * with `name`, the path without its leading slash, recorded for a node of a
 * mounted type (`ofd_record_path`): a directory opens as a FD_TYPE_DIR (its
 * node is the directory whose children getdents lists); a regular file as
 * FD_TYPE_FILE. A path that resolved to the root (e.g. "x/..") is the root
 * directory, stored with a NULL node like a literal "/" open. A node of
 * another type keeps `node` NULL: the description's own fields name it, and
 * the KRFFS-only paths (the holder rule, the set-id clear) have nothing to
 * do with it. Returns the fd or a negative errno, with the reference given
 * to the description or, on an error, released and the reservation freed.
 *
 * The description takes the resolution's hold and one reference on the
 * mount, which its last close gives back (`vfs_desc_close`). It is
 * registered before an O_TRUNC of a mounted type's file, so that a
 * relocation while the truncation waits updates its node; a failed
 * truncation frees the description and its open handle, and one that
 * succeeds clears the set-id bits for a caller without privilege. The
 * access mode is the low two bits of `flags`, read apart from the bits above
 * them. O_DIRECT on a file its type cannot take it for is -EINVAL
 * (`open_direct_refused`), after the write access a running program
 * refuses and before the file system's open, as Linux refuses it after
 * `get_write_access` in `do_dentry_open`. O_APPEND, O_NONBLOCK, O_SYNC,
 * O_DSYNC and O_DIRECT are status flags of the
 * description, which dup and fork share, and O_CLOEXEC, which opendir and
 * fopen's "e" mode rely on, marks the descriptor. A file of debugfs gets
 * the operations its registrant gave it (`open_bind`), which read, write
 * and ioctl call in place of the file system's, and whose open may refuse
 * or sleep.
 *
 * The entry is published last (`fd_install`): until then the slot is a
 * reservation, which no other thread's lookup, close or dup2 can take while
 * the file system's open, the truncation or a debugfs file's open sleeps
 * with the description in use. With `st`, the stamp of the walk that found
 * the file, the truncation is CALL_AGAIN with nothing cut when what the walk
 * found changed before the file's lock was taken (`open_truncate`), and the
 * description is freed as on any failure, for the caller to walk again.
 */
static int32_t open_install(struct vfs_ref *ref, int fd, const char *name, int flags,
                            const struct vfs_stamp *st)
{
    fd_entry_t *entry = fd_slot(current_proc->fds, fd);
    krffs_node_t *node = ref->node;
    fd_type_t type;
    int acc = flags & 3;
    int rc;

    rc = open_install_kind(ref, entry->ofd, name, &type);
    entry->ofd->offset = 0;
    if (rc == 0 && (acc == 1 || acc == 2 || (flags & O_TRUNC))) {
        rc = fd_ofd_access(entry->ofd, ref, 1);
    }
    if (rc == 0 && open_direct_refused(ref->mnt, type == FD_TYPE_DIR ? S_IFDIR : S_IFREG, flags)) {
        rc = -EINVAL;
    }
    if (rc == 0) {
        rc = vfs_open_node(ref->mnt, node, flags, &entry->ofd->fhandle);
    }
    if (rc != 0) {
        fd_free(current_proc->fds, fd);
        vfs_ref_release(ref);
        return rc;
    }
    open_copy_up_ino(ref, entry->ofd);
    entry->ofd->vmnt = ref->mnt;
    vfs_wb_err_sample(ref->mnt, &entry->ofd->wb_seen, &entry->ofd->sb_seen);
    entry->ofd->ino_seen = vfs_ino_err_sample(ref->mnt, entry->ofd->ino);
    entry->ofd->vnode = node;
    vfs_desc_open(ref->mnt);
    vfs_leave(ref->mnt);
    entry->flags = fd_open_rights((unsigned)acc);
    if (entry->ofd) {
        entry->ofd->status_flags |= OFD_OPEN_STATUS(flags) | ((uint32_t)flags & OFD_DIRECT);
    }
    if (flags & O_CLOEXEC) {
        entry->flags |= FD_FLAG_CLOEXEC;
    }
    if (type == FD_TYPE_FILE && vfs_mount_base(entry->ofd->vmnt)->type == &vfs_debugfs_type) {
        rc = open_bind(entry, flags);
        if (rc != 0) {
            fd_free(current_proc->fds, fd);
            return rc;
        }
    }
    if (flags & O_TRUNC) {
        rc = open_truncate(entry->ofd, ref->mnt, st);
        if (rc != 0) {
            open_unbind(entry);
            fd_free(current_proc->fds, fd);
            return rc;
        }
    }

    if (acc == 0 || acc == 3) {
        fd_ofd_access_drop(entry->ofd);
    }
    entry->node = mnt_is_root(entry->ofd->vmnt) && entry->ofd->vnode != krffs_fs->node
                      ? (krffs_node_t *)entry->ofd->vnode
                      : NULL;
    if (type == FD_TYPE_FILE && vfs_mount_base(ref->mnt)->type == &vfs_mqueue_type) {
        mq_bind(entry, (unsigned)acc, entry->flags & FD_FLAG_CLOEXEC);
    } else {
        entry->type = type;
    }
    fd_install(current_proc->fds, fd);
    return fd;
}

static int synth_is_block(const struct vpath *vp);
static int synth_is_link(const struct vpath *vp);

/**
 * The open of the synthetic node `vp` a resolution arrived at, for
 * `do_open`. The /proc links, /proc/self and the descriptor links, are links
 * too, and give a mounted type's two answers: ELOOP under O_NOFOLLOW and
 * EEXIST under O_CREAT|O_EXCL. O_DIRECT is -EINVAL for anything but a block
 * device, as Linux refuses it for a file without FMODE_CAN_ODIRECT; a disk
 * takes it and reads and writes as without it. /dev/ptmx opens a pair of the
 * devpts mounted at /dev/pts beside it. Anything else opens as its kind
 * opens.
 */
static int32_t open_synth_node(const struct vfs_ref *ref, const struct vpath *vp, int flags)
{
    struct vpath ptmx;
    int32_t rc;
    int beside = 0;

    if (synth_is_link(vp) && (flags & O_NOFOLLOW)) {
        return -ELOOP;
    }
    if (synth_is_link(vp) && (flags & O_CREAT) && (flags & O_EXCL)) {
        return -EEXIST;
    }
    if ((flags & (O_DIRECT | O_PATH)) == O_DIRECT && !synth_is_link(vp) && !synth_is_block(vp)) {
        return -EINVAL;
    }
    if (vfs_proc_dir_owner(ref))
        return synth_open_dir(vp, flags, vfs_proc_dir_owner(ref));
    if (vp->kind == VNODE_DEV && path_starts(vp->name, "ptmx") && vp->name[4] == '\0') {
        struct vfs_ref dir;

        dir.mnt = ref->mnt;
        dir.node = ref->mnt->root;
        ptmx = *vp;
        beside = dir.node == ref->node ? 0 : vfs_pts_beside(&dir);
        ptmx.view.pts = beside;
        vp = &ptmx;
    }
    rc = synth_open(ref, vp, flags);
    pts_drop(beside);
    return rc;
}

static int32_t access_synth_ref(const struct vfs_ref *ref, const struct vpath *vp,
                                const struct synth_owner *own, int mode, int dir, int flags);

/**
 * The error for a write open of a file of /proc or /sys through a read-only
 * mount, or zero to proceed. Inode permission precedes a per-mount restriction
 * unless truncation needs mount write access first. A directory goes to
 * `synth_open_dir`. A descriptor link uses its target mount.
 */
static int synth_read_only(const struct vfs_ref *ref, int flags)
{
    const struct vpath *vp = vfs_synth_vpath(ref->mnt, ref->node);
    const struct vfs_type *type = vfs_mount_base(ref->mnt)->type;
    struct vfs_stat st;

    if (!vp || (type != &vfs_procfs_type && type != &vfs_sysfs_type) ||
        !vfs_mount_rdonly(ref->mnt) || (!(flags & 3) && !(flags & O_TRUNC)) ||
        vp->kind == VNODE_PROC_FD_LINK || vp->kind == VNODE_PROC_NS_LINK ||
        vfs_getattr(ref->mnt, ref->node, &st) != 0 || (st.mode & S_IFMT) != S_IFREG)
        return 0;
    if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL))
        return -EEXIST;
    if (flags & O_DIRECTORY)
        return -ENOTDIR;
    if ((flags & O_TRUNC) || vfs_sb_rdonly(ref->mnt))
        return -EROFS;
    return access_synth_ref(ref, vp, NULL, open_want(flags), 0, AT_EACCESS);
}

/**
 * Open anew, with `flags`, the synthetic file that the O_PATH descriptor
 * `src` names, as Linux's open of /proc/PID/fd/N opens its source's dentry
 * again: the file's mode and owner are judged as an open of its path judges
 * them (`access_synth_ref`), on the mount the descriptor was opened through,
 * which the new description keeps. runc reads /proc/self/setgroups so,
 * through the O_PATH descriptor libpathrs opened. A descriptor that
 * O_NOFOLLOW left on a /proc link, /proc/self or a descriptor's, names the
 * link itself, which is not followed again: -ENOTDIR under O_DIRECTORY and
 * -ELOOP otherwise, as Linux's do_open and may_open refuse a symbolic link.
 * A descriptor or a negative errno.
 */
static int32_t synth_path_reopen(const fd_entry_t *src, int flags)
{
    const struct synth_path *sp = (const struct synth_path *)src->priv;
    struct vpath vp = sp->vp;
    struct vfs_ref ref;
    int32_t rc;

    if (synth_is_link(&vp)) {
        return (flags & O_DIRECTORY) ? -ENOTDIR : -ELOOP;
    }
    ref.mnt = src->ofd->synth_mnt;
    ref.node = src->ofd->synth_node;
    rc = synth_read_only(&ref, flags);
    if (rc == 0) {
        rc = access_synth_ref(&ref, &vp, NULL, open_want(flags), 0, AT_EACCESS);
    }
    if (rc == 0) {
        rc = open_synth_node(&ref, &vp, flags);
    }
    synth_mount_record(rc, &ref, &vp, flags);
    return rc;
}

/**
 * Whether an open with O_CREAT and without O_EXCL may open the existing file
 * `ref`, found in a directory of mode `dir_mode` and owner `dir_uid`, as
 * Linux's may_create_in_sticky (fs/namei.c:1248-1291): 0, or -EACCES for a file
 * in a sticky directory that others may write, owned by neither the caller nor
 * the directory's owner. A regular file is judged so only under
 * fs.protected_regular and a FIFO under fs.protected_fifos, and at level 2 of
 * its sysctl one in a directory its group may write is refused too; any other
 * kind is judged whatever the sysctls say, as Linux judges it. Root is refused
 * as well: the rule keeps a privileged program from writing to a file another
 * user made in its place. The caller holds `ref`.
 */
static int32_t may_create_in_sticky(const struct vfs_ref *ref, uint32_t dir_mode, uint32_t dir_uid)
{
    struct vfs_stat st;
    uint32_t type;
    int level = 1;
    int32_t rc;

    if (!(dir_mode & 01000u)) {
        return 0;
    }
    rc = vfs_getattr(ref->mnt, ref->node, &st);
    if (rc != 0) {
        return rc;
    }
    type = st.mode & S_IFMT;
    if (type == S_IFREG) {
        level = vfs_protected_regular;
    } else if (type == S_IFIFO) {
        level = vfs_protected_fifos;
    }
    if (level == 0 || st.uid == dir_uid || st.uid == current_fsuid()) {
        return 0;
    }
    if ((dir_mode & 0002u) || (level >= 2 && (dir_mode & 0020u))) {
        return -EACCES;
    }
    return 0;
}

/* What `open_found` answers for a node it opened for `open_install`: below
 * every errno, every descriptor, CALL_LOCKED and CALL_AGAIN. */
#define OPEN_GO (-4095 - 3)

/**
 * The part of `do_open` for the node `ref` its walk found, with the final
 * mount's walk lock held, `dir` the attributes of its directory and `entry`
 * its name record: OPEN_GO with `ref` opened for `open_install`, the lock
 * still held, or the open's answer, with the lock let go and `ref` released
 * or opened as a synthetic node, a device node or a socket file opens,
 * which take their own descriptors, `*fd` -1 then for a reservation used or
 * given back. A synthetic node's open checks the stamp of the open's walk,
 * which the caller leaves in `walk_consume` (process.h), first, and its
 * backend checks it again after its own preparation and before its effects
 * (`vfs_consume_still`, `devfs_open`), as a device node's does: CALL_AGAIN
 * when what a path names changed meanwhile, for the open to run again from
 * its walk. The big lock is taken for a synthetic node whose open needs it
 * (`synth_open_big`), and the caller holds it for a node of a KRFFS.
 */
static int open_found(struct vfs_ref *ref, const struct vfs_stat *dir, int flags,
                      struct vfs_name *entry, int *fd, const char *name)
{
    const struct vfs_stamp *st = current_proc->walk_consume;
    const struct vpath *vp = vfs_synth_vpath(ref->mnt, ref->node);
    struct vfs_mount *locked = ref->mnt;
    int32_t rc;

    if (vp) {
        struct vpath vpc = *vp;
        int ro = synth_read_only(ref, flags);
        int permanent = mount_permanent_at(ref->mnt), big;

        vfs_walk_unlock(ref->mnt);
        fd_free(current_proc->fds, *fd);
        *fd = -1;
        big = synth_open_big(&vpc) ? big_take() : 0;
        rc = ro ? ro : walk_handoff(st);
        rc = rc == 0 ? open_synth_node(ref, &vpc, flags) : rc;
        synth_mount_record(rc, ref, &vpc, flags);
        vfs_ref_release(ref);
        synth_path_record(rc, &vpc, flags, permanent, name);
        big_give(big);
        return rc;
    }
    rc = (flags & (O_CREAT | O_EXCL)) == O_CREAT ? may_create_in_sticky(ref, dir->mode, dir->uid)
                                                 : 0;
    if (rc != 0) {
        vfs_walk_unlock(ref->mnt);
        vfs_ref_release(ref);
        return rc;
    }
    if (open_special(ref, *fd, flags, entry, &rc)) {
        *fd = -1;
        return rc;
    }
    rc = mnt_is_root(ref->mnt) ? open_root_node(ref, flags) : open_mounted_node(ref, flags);
    if (rc != 0) {
        vfs_walk_unlock(locked);
        return rc;
    }
    return OPEN_GO;
}

/**
 * The open of a path, `do_open`'s for any open but O_PATH's and a legacy
 * device name's.
 *
 * `name` is a kernel-space path with any leading '/' already stripped; `flags`
 * are the Linux open flags and `mode` the permission bits to stamp on a file
 * created by O_CREAT (ignored otherwise). Resolves the path on any mounted
 * type and installs a descriptor. Returns the fd or -errno. Opening "/"
 * opens the root directory for getdents64. A symbolic link at the end is
 * followed, and one whose target is missing is what O_CREAT creates, as on
 * Linux, the target's path built in a path page of its own; O_NOFOLLOW
 * answers ELOOP for the link, and O_CREAT|O_EXCL EEXIST. On a type that sets
 * `ns_serialised`, resolution through open-handle registration holds the
 * final mount's namespace lock, which is what keeps a writer from moving the
 * file between the lookup and the registration.
 *
 * A file the open creates is empty, so O_TRUNC does nothing to it, and
 * its description is marked OFD_WATCH_MADE, so that inotify reports no
 * truncation of it (`open_done`). An existing file opened with O_CREAT and
 * without O_EXCL meets fs.protected_regular and fs.protected_fifos
 * (`may_create_in_sticky`) before the checks of its kind, as on Linux.
 *
 * The descriptor is reserved before the path is resolved, as Linux reserves
 * it, so that no other thread sharing the table can take the last one while
 * the resolution sleeps and leave a created or truncated file behind an
 * EMFILE. `reserved` is -1 to take a slot here, or the pending slot a
 * cached absolute walk already took. A synthetic node, a device node and
 * a socket file give the reservation back, since their opens take their own
 * descriptors and create and truncate nothing; every error gives it back too.
 *
 * A creation, and the truncation of a file that exists, check under their
 * locks that nothing has changed what a path names since the walk
 * (`walk_handoff`), and when something has, the open lets go of all it
 * took, a reserved descriptor and an opened description among them, and
 * runs again from the walk of the path as given, with a fresh count of
 * links, so that it never makes or cuts a file in a place its path no
 * longer names. The stamp of the walk of the path as given is `first`,
 * which `walk_consume` points at from that walk until the open ends or runs
 * again; the walks of the links it follows keep it.
 *
 * `want`, NULL but for open_by_handle_at, is the file the open must reach:
 * the node its walk holds is checked against it under the walk's lock
 * (`handle_check`), before any open, truncation or wait of its kind.
 */
static int32_t open_file(const char *name, int flags, uint32_t mode, const struct handle_want *want,
                         int reserved)
{
    const void *keeps = vfs_walk_keeps_mark();
    struct vfs_ref ref;
    struct vfs_stat dir;
    struct vfs_stamp st, first;
    struct vfs_name *entry = NULL;
    struct vfs_mount *locked;
    const char *named = name;
    int flags_in = flags;
    char *through = NULL;
    int followed = 0;
    int fd;
    int rc;

    fd = reserved >= 0 ? reserved : fd_alloc(current_proc->fds);
    if (fd < 0) {
        return fd;
    }
again:
    vfs_walk_keeps_back(keeps);
    rc = vfs_resolve_entry(name,
                           VFS_WALK_LOCK |
                               (((flags & O_NOFOLLOW) || ((flags & O_CREAT) && (flags & O_EXCL)))
                                    ? VFS_WALK_NOFOLLOW
                                    : 0),
                           &ref, NULL, &entry, &dir);
    vfs_stamp_get(&st);
    if (!current_proc->walk_consume) {
        first = st;
        current_proc->walk_consume = &first;
    }
    if (rc == 0 && (flags & O_TRUNC) && !ref.mnt->type->ns_serialised) {
        walk_gate(WALK_GATE_HANDOFF);
    }
    if (rc == -ENOENT && (flags & O_CREAT)) {
        if (!through) {
            through = path_buf_get();
            if (!through) {
                rc = -ENOMEM;
                goto out;
            }
        }
        rc = open_link_target(name, through, VFS_PATH_MAX, &followed);
        if (rc < 0) {
            goto out;
        }
        if (rc > 0) {
            name = through + 1;
            goto again;
        }
        rc = open_create(name, flags, mode & 07777u, &ref, &entry, &first);
        if (rc == CALL_AGAIN) {
            name = named;
            followed = 0;
            current_proc->walk_consume = NULL;
            goto again;
        }
        if (rc > 0) {
            goto again;
        }
        if (rc != 0) {
            goto out;
        }
        flags &= ~O_TRUNC;
        fd_slot(current_proc->fds, fd)->ofd->watch_flags = OFD_WATCH_MADE;
    } else if (rc != 0 || (rc = handle_check(&ref, want)) != 0 ||
               (rc = open_found(&ref, &dir, flags, entry, &fd, name)) != OPEN_GO) {
        goto checked;
    }
    locked = ref.mnt;
    fd_slot(current_proc->fds, fd)->ofd->name = entry;
    entry = NULL;
    rc = open_install(&ref, fd, name, flags, &first);
    fd = -1;
    vfs_walk_unlock(locked);
checked:
    if (rc == CALL_AGAIN) {
        fd = fd_alloc(current_proc->fds);
        if (fd < 0) {
            rc = fd;
            goto out;
        }
        vfs_name_put(entry); /* of a device's node or a synthetic one */
        entry = NULL;
        name = named;
        flags = flags_in;
        followed = 0;
        current_proc->walk_consume = NULL;
        goto again;
    }
out:
    current_proc->walk_consume = NULL;
    vfs_name_put(entry);
    if (fd >= 0) {
        fd_free(current_proc->fds, fd);
    }
    path_buf_put(through);
    return rc;
}

/**
 * Open core shared by open and openat: O_PATH goes to `open_path`, which
 * names the file and opens nothing, a legacy device name, "fb" or "mouse",
 * to `open_device_name`, except for open_by_handle_at's `want`, and any
 * other path to `open_file`. Returns the fd or -errno.
 */
static int32_t do_open(const char *name, int flags, uint32_t mode, const struct handle_want *want)
{
    int rc;

    if (flags & O_PATH) {
        return open_path(name, flags, want);
    }
    if (!want && open_device_name(name, flags, &rc)) {
        return rc;
    }
    return open_file(name, flags, mode, want, -1);
}

#define MS_REMOUNT     32
#define MS_BIND        0x00001000u
#define MS_MOVE        0x00002000u
#define MS_STRICTATIME 0x01000000u
/* The mark in the upper half of the flags that Linux's calls before 2.4 took,
 * which it still drops. */
#define MS_MGC_VAL     0xC0ED0000u
#define MS_MGC_MSK     0xFFFF0000u

/* The room for each string of mount(2), with its NUL: a page, as Linux
 * copies them (`copy_mount_string` and `copy_mount_options`). */
#define MOUNT_TEXT_MAX 4096u

/** The mount flags `flags` as the VFS takes them: MS_STRICTATIME, which
 *  Linux takes as the absence of MS_RELATIME and MS_NOATIME, taken off with
 *  both of them. */
static uint32_t atime_flags(uint32_t flags)
{
    if (flags & MS_STRICTATIME) {
        return flags & ~(MS_STRICTATIME | VFS_MS_RELATIME | VFS_MS_NOATIME);
    }
    return flags & VFS_MS_NOATIME ? flags & ~VFS_MS_RELATIME : flags | VFS_MS_RELATIME;
}

/** `path_from_user_dir` from the working directory, for the calls that change
 * what is mounted where. */
static int32_t mount_path(uintptr_t upath, char **out, int *dir)
{
    return path_from_user_dir(AT_FDCWD, (const char __user *)upath, out, dir);
}

#define MS_REC 0x00004000u

/* The changes of propagation, which mount(2) takes one at a time and with no
 * flag but MS_REC and MS_SILENT. */
#define MS_PROPAGATION (VFS_MS_SHARED | VFS_MS_PRIVATE | VFS_MS_SLAVE | VFS_MS_UNBINDABLE)

/** Whether the file system type `type` is `name`. */
static int type_is(const char *type, const char *name)
{
    while (*type && *type == *name) {
        type++;
        name++;
    }
    return *type == *name;
}

/** Whether the type name `type` is `name` or `name` with a subtype after a
 * dot, as "fuse.sshfs" is FUSE's. */
static int type_family(const char *type, const char *name)
{
    while (*name && *type == *name) {
        type++;
        name++;
    }
    return !*name && (*type == '\0' || *type == '.');
}

/**
 * Whether the caller may mount or unmount a file system of type `type`
 * (NULL for an unmount or a change of propagation): privileged, or
 * privileged over its mount namespace, where the types a user namespace
 * may mount on Linux are proc, sysfs, tmpfs, mqueue, devpts and FUSE, with
 * or without a subtype, whose mount checks that the device was opened in
 * the same user namespace (fs/fuse/mount.c); proc only with privilege over
 * the PID namespace it shows and sysfs over the network namespace, as on
 * Linux, so that hidepid= of the system's /proc is not undone by a mount of
 * another.
 */
int mount_privileged(const char *type)
{
    struct mntns *ns = proc_mntns(current_proc);

    if (cred_privileged()) {
        return 1;
    }
    if (ns == &init_mntns || !ns_owner_privileged(current_proc, &ns->c)) {
        return 0;
    }
    if (type && type_is(type, "proc")) {
        return ns_owner_privileged(current_proc, &proc_pidns(current_proc)->c);
    }
    if (type && type_is(type, "sysfs")) {
        return ns_owner_privileged(current_proc, &proc_netns(current_proc)->c);
    }
    return !type || type_is(type, "tmpfs") || type_is(type, "mqueue") || type_is(type, "devpts") ||
           type_family(type, "fuse");
}

/**
 * mount(2) with MS_REMOUNT: the mount whose root `path` names takes the
 * flags `flags`; -EINVAL for a path that is no mount's root. With `bind`,
 * for MS_BIND, that mount alone (`vfs_remount_bind`); without, the file
 * system it shows, through every mount that shows it, with the options of
 * `data` (`vfs_remount`). A mount made read-only must have no descriptor
 * open for writing through what the change makes read-only, -EBUSY, as on
 * Linux. A caller without privilege, which `sys_mount` let through as
 * privileged over its mount namespace, may change only one mount, with
 * MS_BIND, and may not clear VFS_MS_LOCKED there, -EPERM, which
 * `vfs_remount_bind` judges again after its wait for another remount.
 * With `keep_atime`, for a call that named no atime flag, the mount keeps
 * its noatime, nodiratime and relatime, as Linux's `path_mount` keeps them
 * for a remount. When what a path names changed before the remount held
 * its lock, the call walks again.
 */
static int32_t remount_at(const char *path, uint32_t flags, int bind, const char *data,
                          int keep_atime)
{
    struct vfs_ref ref;
    struct vfs_mount *m;
    struct vfs_stamp st;
    struct fd_kept *kept;
    int privileged = cred_privileged();
    int rc;

again:
    rc = vfs_resolve_fd(path, VFS_WALK_MOUNT, &ref, NULL, &kept);
    if (rc < 0) {
        return rc;
    }
    vfs_stamp_get(&st);
    m = ref.mnt;
    if (keep_atime) {
        uint32_t atime = VFS_MS_NOATIME | VFS_MS_NODIRATIME | VFS_MS_RELATIME;

        flags = (flags & ~atime) | (vfs_mount_flags(m) & atime);
    }
    if (ref.node != m->root || !vfs_mount_seen(m)) {
        rc = -EINVAL;
    } else if (!privileged && (!bind || (vfs_mount_flags(m) & VFS_MS_LOCKED & ~flags))) {
        rc = -EPERM;
    } else {
        rc = bind ? vfs_remount_bind(m, flags, privileged, &st)
                  : vfs_remount_walked(m, flags, data, &st);
    }
    vfs_ref_release(&ref);
    fd_unkeep(kept);
    if (rc == 1) {
        goto again;
    }
    return rc;
}

/** Copy a string of mount(2) from the user's `from` into `out`, of
 * MOUNT_TEXT_MAX bytes, or `none` for a NULL one: 0, -EFAULT, or
 * `strncpy_from_user`'s error for one that does not fit. */
static int32_t mount_text(char *out, uintptr_t from, const char *none)
{
    int32_t n = 0;

    if (from) {
        n = strncpy_from_user(out, (const char __user *)from, MOUNT_TEXT_MAX);
    } else {
        k_strncpy(out, none, MOUNT_TEXT_MAX);
    }
    return n < 0 ? n : 0;
}

/** mount(2) with MS_REMOUNT: the target's path and, without MS_BIND, the
 * data, copied from the caller for `remount_at`. MS_REC is dropped, as
 * Linux's `path_mount` drops it from a remount, which containerd gives with
 * the remount that makes a recursive bind read-only. The remount of a file
 * system runs under the big lock, as its type's does. */
static int32_t remount_call(const isr_params_t *params, uint32_t flags)
{
    char *data = kmalloc(MOUNT_TEXT_MAX);
    char *tpath = NULL;
    int32_t n;

    if (!data) {
        return -ENOMEM;
    }
    n = flags & MS_BIND ? 0 : mount_text(data, SC_ARG(params, 4), "");
    if (n == 0) {
        n = mount_path(SC_ARG(params, 1), &tpath, NULL);
    }
    if (n == 0) {
        int big = flags & MS_BIND ? 0 : big_take();

        n = remount_at(
            tpath, atime_flags(flags & ~(uint32_t)(MS_REMOUNT | MS_BIND | MS_REC)),
            (flags & MS_BIND) != 0, data,
            !(flags & (VFS_MS_NOATIME | VFS_MS_NODIRATIME | VFS_MS_RELATIME | MS_STRICTATIME)));
        big_give(big);
        path_buf_put(tpath);
    }
    kfree(data);
    return n;
}

/** mount(2) with MS_BIND or MS_MOVE: the source is a path, as the target is.
 * A bind with MS_REC shows the mounts below it too (`vfs_do_bind`), and a
 * move always takes them (`vfs_do_move`). 0 or a negative errno. */
static int32_t place_call(const isr_params_t *params, uint32_t flags)
{
    struct vfs_place from, to;
    char *spath, *tpath;
    int rc;

    if (!SC_ARG(params, 0)) {
        return -EINVAL;
    }
    rc = mount_path(SC_ARG(params, 1), &tpath, NULL);
    if (rc != 0) {
        return rc;
    }
    rc = mount_path(SC_ARG(params, 0), &spath, NULL);
    if (rc == 0) {
        from.path = spath;
        to.path = tpath;
        from.fd = to.fd = -1;
        from.nofollow = to.nofollow = 0;
        rc = flags & MS_BIND ? vfs_do_bind(spath, tpath, (flags & MS_REC) != 0)
                             : vfs_do_move(&from, &to);
        path_buf_put(spath);
    }
    path_buf_put(tpath);
    return rc;
}

/** mount(2) with a change of propagation in `flags`: the mount whose root
 * the target names, and with MS_REC those below it, share, receive or keep
 * to themselves what is mounted on them from now on
 * (`vfs_mount_propagation`). -EINVAL for a target that is no mount's root,
 * and for flags that name more than one change or anything else. */
static int32_t propagation_call(const isr_params_t *params, uint32_t flags)
{
    uint32_t type = flags & ~(MS_REC | VFS_MS_SILENT);
    struct fd_kept *kept;
    struct vfs_ref ref;
    char *tpath;
    int rc;

    if ((type & ~MS_PROPAGATION) || (type & (type - 1u))) {
        return -EINVAL;
    }
    rc = mount_path(SC_ARG(params, 1), &tpath, NULL);
    if (rc != 0) {
        return rc;
    }
    rc = vfs_resolve_fd(tpath, VFS_WALK_MOUNT, &ref, NULL, &kept);
    if (rc >= 0) {
        rc = ref.node != ref.mnt->root
                 ? -EINVAL
                 : vfs_mount_propagation(ref.mnt, type, (flags & MS_REC) != 0);
        vfs_ref_release(&ref);
        fd_unkeep(kept);
    }
    path_buf_put(tpath);
    return rc;
}

/** mount(2) with none of the flags that act on a mount already made: a new
 * one (`vfs_do_mount`). A NULL source is "none", as Linux shows it, and a
 * NULL type -EINVAL. 0 or a negative errno. */
static int32_t mount_call(const isr_params_t *params, uint32_t flags)
{
    char *source = kmalloc(3u * MOUNT_TEXT_MAX), *type, *data, *tpath = NULL;
    int32_t n;

    if (!source) {
        return -ENOMEM;
    }
    type = source + MOUNT_TEXT_MAX;
    data = type + MOUNT_TEXT_MAX;
    n = mount_text(source, SC_ARG(params, 0), "none");
    n = n != 0 ? n : mount_text(type, SC_ARG(params, 2), "");
    n = n != 0 ? n : mount_text(data, SC_ARG(params, 4), "");
    if (n == 0) {
        n = mount_path(SC_ARG(params, 1), &tpath, NULL);
    }
    if (n == 0) {
        n = !SC_ARG(params, 2)        ? -EINVAL
            : !mount_privileged(type) ? -EPERM
                                      : vfs_do_mount(source, tpath, type, atime_flags(flags), data);
        path_buf_put(tpath);
    }
    kfree(source);
    return n;
}

/**
 * mount(2) takes source, target, type, flags and data, and returns 0 or a
 * negative errno.
 *
 * The caller must have privilege, or privilege over its mount namespace for
 * a bind, a move or a change of propagation, for proc, sysfs, tmpfs, mqueue,
 * devpts and FUSE (`mount_privileged`), and for a remount of a bind's flags
 * that only its namespace sees and that clears none of read-only, nosuid,
 * nodev and noexec (`remount_at`), or the call is -EPERM; a remount of a file
 * system needs the privilege itself, as on Linux, where those four flags of
 * a mount a user namespace was given cannot be cleared there. The strings
 * are copied here, the target made an absolute canonical path, a relative
 * one joined to the working directory as every call that takes a path joins
 * it; every other refusal is the VFS's. The flags choose one action, in
 * Linux's order (`path_mount`, fs/namespace.c): MS_REMOUNT, for which the
 * source and the type are not read and the data goes to the file system
 * (`remount_call`); MS_BIND, for which the type and the data are not read
 * (`place_call`); a change of propagation (`propagation_call`); MS_MOVE; and
 * a new mount (`mount_call`).
 *
 * The call runs without the big lock, under the lock of the tree of mounts
 * (`vfs_tree_lock`); a type that needs the big lock has it for its part.
 */
long sys_mount(isr_params_t *params)
{
    uint32_t flags = (uint32_t)SC_ARG(params, 3);

    if (!current_proc) {
        return -ESRCH;
    }
    if ((flags & MS_MGC_MSK) == MS_MGC_VAL) {
        flags &= ~MS_MGC_MSK;
    }
    if ((flags & MS_REMOUNT) && !(flags & MS_BIND) ? !cred_privileged() : !mount_privileged(NULL)) {
        return -EPERM;
    }
    if (!SC_ARG(params, 1)) {
        return -EFAULT;
    }
    if (flags & MS_REMOUNT) {
        return remount_call(params, flags);
    }
    if (flags & MS_BIND) {
        return place_call(params, flags);
    }
    if (flags & MS_PROPAGATION) {
        return propagation_call(params, flags);
    }
    return flags & MS_MOVE ? place_call(params, flags) : mount_call(params, flags);
}

/**
 * Take `root`, a directory's path from the root of the mount table, off the
 * front of `path`, another such path, which leaves the path the same place
 * has from that directory: "/" for the directory itself. 0, or -ENOENT when
 * `path` is not at or below `root`.
 */
static int32_t path_strip(char *path, const char *root)
{
    uint32_t rl = (uint32_t)k_strlen(root);

    if (!path_under(path, root, rl)) {
        return -ENOENT;
    }
    if (rl > 1) {
        k_memmove(path, path + rl, k_strlen(path + rl) + 1);
        if (path[0] == '\0') {
            path[0] = '/';
            path[1] = '\0';
        }
    }
    return 0;
}

/* umount2(2)'s flags. */
#define MNT_FORCE       1u
#define MNT_DETACH      2u
#define UMOUNT_NOFOLLOW 8u

/**
 * umount2(2) takes target and flags, and returns 0 or a negative errno. The
 * caller must have privilege, or privilege over its mount namespace
 * (`mount_privileged`), or the call is -EPERM. MNT_DETACH takes the mount
 * and those below it from the caller's view at once, however busy, and
 * unmounts them once nothing holds them (`vfs_do_detach`); MNT_FORCE has
 * the file system end its requests in flight first (`vfs_umount_begin`);
 * and UMOUNT_NOFOLLOW does not follow a symbolic link at the target's end,
 * so that an unmount of a place others may write to takes only what is
 * there. MNT_EXPIRE and any other flag is -EINVAL.
 *
 * A target that names a directory by its end must reach one, which the walk
 * that finds the mount checks (`vfs_do_umount`), so a file named with a
 * trailing slash is -ENOTDIR, as on Linux, where a file named without one is
 * not a mount point, -EINVAL. The last "." put back comes off the target
 * first: a walk that meets a removed device answers -EIO, which
 * `vfs_do_umount` recovers from by the recorded target, and a recorded
 * target has none. The call runs without the big lock, but for the writes of a
 * volume.
 */
long sys_umount2(isr_params_t *params)
{
    unsigned long flags = SC_ARG(params, 1);
    char *tpath;
    int end, how;
    int n;

    if (!current_proc) {
        return -ESRCH;
    }
    if (!mount_privileged(NULL)) {
        return -EPERM;
    }
    if ((flags & ~(unsigned long)(MNT_FORCE | MNT_DETACH | UMOUNT_NOFOLLOW)) != 0) {
        return -EINVAL;
    }
    if (!SC_ARG(params, 0)) {
        return -EFAULT;
    }
    n = mount_path(SC_ARG(params, 0), &tpath, &end);
    if (n != 0) {
        return n;
    }
    path_drop_dot(tpath, end);
    how = (end ? VFS_UMOUNT_DIR : 0) | (flags & MNT_FORCE ? VFS_UMOUNT_FORCE : 0) |
          (!end && (flags & UMOUNT_NOFOLLOW) ? VFS_UMOUNT_NOFOLLOW : 0);
    n = flags & MNT_DETACH ? vfs_do_detach(tpath, how) : vfs_do_umount(tpath, how);
    path_buf_put(tpath);
    return n;
}

/**
 * Move the root in `fs`, the caller's or that of a process that shares its
 * mount namespace, from the old root `old` to `nref`, after pivot_root: its
 * working directory's path, which is a path from its root, becomes the same
 * place's path from the new root, or the path from the root of the mount table
 * an outside one keeps (`cwd_outside`); a working directory at the old root
 * goes to the new one, as on Linux. `buf` is a path page. The path and the root
 * are stored together, and only in the record they were read from: a process
 * that changed either meanwhile keeps what it has, and `pivot_next` finds it
 * again while its root is the old one.
 */
static void pivot_one(struct fs_struct *fs, const struct vfs_ref *nref, const struct pivot_old *old,
                      char *buf)
{
    uint32_t ol = old->path[1] == '\0' ? 0u : (uint32_t)k_strlen(old->path);
    struct vfs_dirs_new to = {NULL, NULL, NULL, NULL, NULL};
    struct vfs_ref root;
    uint32_t since = fs_dirs_read(fs, buf, &root);
    uint32_t cl = (uint32_t)k_strlen(buf);
    int home = buf[0] == '/' && buf[1] == '\0', at;

    if (!vfs_pivot_at(old, &root)) {
        return;
    }
    if (cwd_outside(buf)) {
        k_memmove(buf, buf + 1, cl);
    } else if (ol + cl + 1 <= VFS_PATH_MAX) {
        k_memmove(buf + ol, buf, cl + 1);
        k_memcpy(buf, old->path, ol);
    } else {
        home = 1;
    }
    rcu_read_lock(); /* a move gives the mount another string */
    at = home ? 0 : path_strip(buf, rcu_dereference(const char, nref->mnt->covered_path));
    rcu_read_unlock();
    if (at != 0) {
        cl = (uint32_t)k_strlen(buf);
        home = cl + 2 > VFS_PATH_MAX;
        if (!home) {
            k_memmove(buf + 1, buf, cl + 1);
        }
    }
    to.path = home ? "/" : buf;
    to.cwd = home ? nref : NULL;
    to.root = nref;
    to.since = &since;
    if (vfs_dirs_store(fs, &to, NULL) == -ENOMEM) {
        to.path = "/";
        to.cwd = nref;
        (void)vfs_dirs_store(fs, &to, NULL);
    }
}

/** The directories of the first process of the mount namespace `ns` whose root
 * is still the old root (`vfs_pivot_at`), held (`proc_fs_hold`); or NULL when
 * none is. The search starts again after each move, since a move may sleep and
 * the list change meanwhile. */
static struct fs_struct *pivot_next(const struct mntns *ns, const struct pivot_old *old)
{
    uint32_t flags = tasklist_read_lock();
    struct fs_struct *fs = NULL;
    struct vfs_ref at;
    process_t *q;

    proc_for_each(q)
    {
        if (q->state != PROC_UNUSED && q->state != PROC_ZOMBIE && proc_in_mntns(q, ns) &&
            proc_dir_of(q, 1, &at) == 0 && vfs_pivot_at(old, &at) &&
            (fs = proc_fs_hold(q)) != NULL) {
            break;
        }
    }
    tasklist_read_unlock(flags);
    return fs;
}

/**
 * pivot_root(2) takes new_root and put_old: the root of a mount becomes the
 * caller's root, and the old root is shown at put_old, a directory at or
 * below new_root (`vfs_pivot_mounts`). Every process of the caller's mount
 * namespace whose root was the old root has the new one after, the caller
 * among them, and its working directory keeps its place (`pivot_one`),
 * inside the one change of what paths name that the mounts' part began. The
 * caller needs privilege over its mount namespace (`mount_privileged`), or
 * the call is -EPERM.
 *
 * With put_old naming new_root itself, as bubblewrap, runc and LXC call it
 * with ".", ".", the old root is not shown anywhere: on Linux it is stacked
 * over the new one, and the caller lets go of it by a descriptor opened on
 * it before, fchdir, and umount2 of "." with MNT_DETACH. Returns 0, -EFAULT,
 * -EPERM, -ENOMEM, or the errors of `vfs_pivot_mounts`.
 */
long sys_pivot_root(isr_params_t *params)
{
    const struct mntns *ns;
    struct vfs_ref nref;
    struct pivot_old old;
    char *npath, *opath, *buf;
    struct fs_struct *fs;
    int32_t rc;

    if (!current_proc) {
        return -ESRCH;
    }
    if (!mount_privileged(NULL)) {
        return -EPERM;
    }
    if (!SC_ARG(params, 0) || !SC_ARG(params, 1)) {
        return -EFAULT;
    }
    ns = proc_mntns(current_proc);
    rc = mount_path(SC_ARG(params, 0), &npath, NULL);
    if (rc != 0) {
        return rc;
    }
    rc = mount_path(SC_ARG(params, 1), &opath, NULL);
    if (rc != 0) {
        path_buf_put(npath);
        return rc;
    }
    old.path = path_buf_get();
    buf = path_buf_get();
    rc = old.path && buf ? vfs_pivot_mounts(npath, opath, &nref, &old) : -ENOMEM;
    if (rc == 0) {
        while ((fs = pivot_next(ns, &old)) != NULL) {
            pivot_one(fs, &nref, &old, buf);
            proc_fs_unhold(fs);
        }
        vfs_ref_release(&nref);
        vfs_pivot_done(&old);
    }
    path_buf_put(buf);
    path_buf_put(old.path);
    path_buf_put(opath);
    path_buf_put(npath);
    return rc;
}

/**
 * Who may remove the name `leaf` from the directory `parent` of a type other
 * than the KRFFS root, which has its own copy of the rule beside its node
 * fields (`cred_sticky_ok`): from a sticky directory the entry's owner, the
 * directory's owner, or a privileged caller, and from any other whoever may
 * write it, which the caller has just checked under the directory's lock
 * (`dir_recheck`). A name the directory does not have passes, since no one
 * owns it. Returns 0, -EPERM, or the type's error.
 */
static int cred_remove_ref(const struct vfs_ref *parent, const char *leaf)
{
    struct vfs_stat pst, est;
    void *node;
    int rc = vfs_getattr(parent->mnt, parent->node, &pst);

    if (rc != 0 || !(pst.mode & 01000u) || pst.uid == current_fsuid()) {
        return rc;
    }
    rc = parent->mnt->type->ops->lookup(parent->mnt, parent->node, leaf, &node);
    if (rc != 0) {
        return rc == -ENOENT ? 0 : rc;
    }
    rc = vfs_getattr(parent->mnt, node, &est);
    if (parent->mnt->type->ops->put) {
        parent->mnt->type->ops->put(parent->mnt, node);
    }
    if (rc != 0) {
        return rc;
    }
    return est.uid == current_fsuid() || inode_capable(est.uid, est.gid, CAP_FOWNER) ? 0 : -EPERM;
}

/** Whether the entry `leaf` of the directory `parent`, the last component of
 * the path `name`, is the file of inode number `ino`: looked up there, or by
 * the path where the type has no such lookup, as /dev has none. */
static int entry_is(const struct vfs_ref *parent, const char *leaf, const char *name, uint64_t ino)
{
    const struct vfs_ops *ops = parent->mnt->type->ops;
    struct vfs_ref found;
    struct vfs_stat st;
    int is;

    if (!ops->lookup) {
        if (vfs_resolve(0, name, VFS_WALK_NOFOLLOW, &found, NULL, 0) != 0) {
            return 0;
        }
        is = found.mnt == parent->mnt && vfs_getattr_any(found.mnt, found.node, &st) == 0 &&
             st.ino == ino;
        vfs_ref_release(&found);
        return is;
    }
    if (ops->lookup(parent->mnt, parent->node, leaf, &found.node) != 0) {
        return 0;
    }
    is = vfs_getattr_any(parent->mnt, found.node, &st) == 0 && st.ino == ino;
    if (ops->put) {
        ops->put(parent->mnt, found.node);
    }
    return is;
}

/**
 * Find, for inotify, the directory the path `name` is in and its last
 * component, when that component names the file `ino` of `mnt`: copy the
 * component to `leaf`, of VFS_NAME_MAX + 1 bytes, and the directory's inode
 * number to `*dir_ino`, and return 0; -1 otherwise. A name whose last
 * component is a link the call followed finds nothing, where Linux would
 * report to the target's directory.
 */
static int named_parent(const char *name, const struct vfs_mount *mnt, uint64_t ino, char *leaf,
                        uint64_t *dir_ino)
{
    struct vfs_ref parent;
    struct vfs_stat dir;
    int rc = -1;

    if (vfs_resolve(0, name, VFS_WALK_PARENT, &parent, leaf, VFS_NAME_MAX + 1) != 0) {
        return -1;
    }
    if (parent.mnt == mnt && leaf[0] != '\0' && !leaf_is_dot(leaf) &&
        vfs_getattr_any(parent.mnt, parent.node, &dir) == 0 && entry_is(&parent, leaf, name, ino)) {
        *dir_ino = dir.ino;
        rc = 0;
    }
    vfs_ref_release(&parent);
    return rc;
}

/**
 * Record in `ofd`, for inotify, the directory the file opened is in and its
 * name there: those of the entry the open's walk recorded (`vfs_name_entry`),
 * so that a file opened through a symbolic link reports to the directory it is
 * in, as Linux's dentry has its parent; a directory's from the name cache or
 * its tmpfs (`vfs_dir_entry`), whatever name it was opened by; or for any other
 * description those of the open's `name`, or with NULL those of the path the
 * description has recorded, when they are the file opened (`named_parent`). The
 * big lock is taken only on a type that needs it. The name is stored last,
 * since a descriptor already published may be used by another thread, whose
 * report reads it with no lock (`desc_told`, `attr_told_desc`).
 */
static void open_record_parent(struct open_file *ofd, const char *name)
{
    char *page = NULL, *copy;
    char leaf[VFS_NAME_MAX + 1];
    struct vfs_mount *mnt;
    uint64_t dir_ino = 0, ino;
    uint32_t len;
    int rc, big;

    mnt = inotify_desc_file(ofd, &ino);
    if (!mnt) {
        return;
    }
    rc = ofd->name                            ? vfs_name_entry(ofd->name, mnt, &dir_ino, leaf)
         : (ofd->watch_flags & OFD_WATCH_DIR) ? vfs_dir_entry(mnt, ofd->vnode, &dir_ino, leaf)
                                              : -1;
    if (rc < 0 && !ofd->name) {
        name = name ? name : opened_name(ofd, &page);
        big = ofd->vmnt && !vfs_attrs_unlocked(mnt) ? big_take() : 0;
        rc = named_parent(name, mnt, ino, leaf, &dir_ino);
        big_give(big);
        path_buf_put(page);
    }
    if (rc != 0) {
        return;
    }
    len = (uint32_t)k_strlen(leaf);
    copy = kmalloc(len + 1);
    if (copy) {
        k_memcpy(copy, leaf, len + 1);
        ofd->parent_ino = dir_ino;
        k_barrier();
        ofd->leaf = copy;
    }
}

/**
 * Tell inotify of the change `mask` to the attributes of the file (`mnt`,
 * `node`), which the path `name` named: the watches of its directory hear of
 * it under its last component, as Linux's `fsnotify_parent` tells them, and
 * with `self` the file's own watches as well, for a change that did not
 * pass through `vfs_setattr`, which tells those. Nothing while there is no
 * watch, or for a mask of no event. The caller holds a reference to the
 * node and none of the walk's locks; on a type that moves its files
 * (`ns_serialised`) the attributes are read under the namespace lock from
 * the node the walk's keep has now (`vfs_ref_now`), since a relocation
 * meanwhile may have given the walk's place to another file.
 */
static void attr_told(const char *name, struct vfs_mount *mnt, void *node, uint32_t mask, int self)
{
    char leaf[VFS_NAME_MAX + 1];
    struct vfs_stat st;
    struct vfs_ref now;
    uint64_t dir_ino;
    char *cwd = NULL;
    int rc;

    if (!inotify_watches || mask == 0) {
        return;
    }
    now.mnt = mnt;
    now.node = node;
    if (mnt->type->ns_serialised) {
        vfs_ns_lock(mnt);
        vfs_ref_now(&now);
    }
    rc = vfs_getattr(mnt, now.node, &st);
    if (mnt->type->ns_serialised) {
        vfs_ns_unlock(mnt);
    }
    if (rc != 0) {
        return;
    }
    if (self) {
        inotify_file(mnt, st.ino, mask);
    }
    if (!name) {
        cwd = path_buf_get();
        if (!cwd)
            return;
        proc_cwd_read(current_proc, cwd);
        name = cwd;
    }
    if (named_parent(name, mnt, st.ino, leaf, &dir_ino) == 0) {
        inotify_child(mnt, dir_ino, leaf, mask | ((st.mode & S_IFMT) == S_IFDIR ? IN_ISDIR : 0u),
                      0);
    }
    path_buf_put(cwd);
}

/**
 * `attr_told` for a change made through the description `ofd`: its
 * directory's watches hear of it when its open recorded the directory and
 * name (`open_record_parent`), and with `self` its own watches as well. Takes
 * inotify's lock alone.
 */
static void attr_told_desc(struct open_file *ofd, uint32_t mask, int self)
{
    if (!inotify_watches || mask == 0 || !ofd || !ofd->vmnt) {
        return;
    }
    if (self) {
        inotify_file(ofd->vmnt, ofd->ino, mask);
    }
    if (ofd->leaf) {
        inotify_child(ofd->vmnt, ofd->parent_ino, ofd->leaf,
                      mask | ((ofd->watch_flags & OFD_WATCH_DIR) ? IN_ISDIR : 0u), 0);
    }
}

/**
 * `attr_told`, the file's own watches left out, for a change of the file that
 * `w` found by the path `raw`, relative to `dirfd`: its directory is walked to
 * without the big lock (`name_walk`), and by a second try for a path that walk
 * does not finish. Nothing is walked while no watch is on the file's file
 * system, or for a path that ends in ".", which names no entry.
 */
static void attr_told_walked(int dirfd, char *raw, const struct file_walk *w, uint32_t mask)
{
    struct name_walk at;
    struct vfs_stat st, dir;
    char *path;
    int32_t rc = CALL_AGAIN;
    int tries, end, how;

    if (mask == 0 || w->dir == PATH_END_DOT || !inotify_mount_watched(w->ref.mnt) ||
        vfs_getattr(w->ref.mnt, w->ref.node, &st) != 0) {
        return;
    }
    for (tries = 0; rc == CALL_AGAIN && tries < NAME_TRIES; tries++) {
        rc = name_walk(dirfd, raw, 0, &at);
    }
    if (rc == 0) {
        if (at.dir.mnt == w->ref.mnt && vfs_getattr(at.dir.mnt, at.dir.node, &dir) == 0 &&
            entry_is(&at.dir, at.leaf, NULL, st.ino)) {
            inotify_child(at.dir.mnt, dir.ino, at.leaf,
                          mask | ((st.mode & S_IFMT) == S_IFDIR ? IN_ISDIR : 0u), 0);
        }
        name_walk_end(&at);
    } else if (rc == CALL_AGAIN || rc == CALL_LOCKED) {
        how = vfs_names_lock();
        if (path_from_text_dir(dirfd, raw, &path, &end) == 0) {
            attr_told(path_name(path), w->ref.mnt, w->ref.node, mask, 0);
            path_buf_put(path);
        }
        vfs_names_unlock(how);
    }
}

/* What a call does to the attributes of the file `ref`, which its walk of stamp
 * `st` found: one body for each call, whose argument is `arg` and which
 * followed a last symbolic link with `follow`. 0 with inotify's events of the
 * change in `*events`, a negative errno, or CALL_AGAIN with nothing changed
 * (`walk_handoff`). */
typedef int32_t (*attr_change_t)(const struct vfs_ref *ref, int follow, const void *arg,
                                 uint32_t *events, const struct vfs_stamp *st);

/* The second try of the same call, by the canonical path `path`, `dir` saying
 * how the path named a directory: 0 or a negative errno. */
typedef int32_t (*attr_locked_t)(const char *path, int dir, int follow, const void *arg);

/**
 * The call `change` on the file that `raw`, relative to `dirfd`, names, whose
 * walk takes no big lock (`file_walk`), walking again while changes on its path
 * come between its walk and its lock. The change runs under the file's own
 * lock, as Linux's `notify_change` runs under the inode's `i_rwsem`
 * (fs/attr.c). Its answer, or CALL_LOCKED with nothing changed, for the second
 * try.
 */
static int32_t attr_change_unlocked(int dirfd, char *raw, int follow, attr_change_t change,
                                    const void *arg)
{
    struct file_walk w;
    uint32_t events = 0;
    int32_t rc = CALL_AGAIN;
    int tries;

    for (tries = 0; rc == CALL_AGAIN && tries < NAME_TRIES; tries++) {
        rc = file_walk(dirfd, raw, follow, 0, &w);
        if (rc == 0) {
            walk_gate(WALK_GATE_HANDOFF);
            rc = change(&w.ref, follow, arg, &events, &w.st);
            if (rc == 0) {
                attr_told_walked(dirfd, raw, &w, events);
            }
            vfs_cached_release(&w.ref);
        }
    }
    return rc == CALL_AGAIN ? CALL_LOCKED : rc;
}

/**
 * A call that changes the attributes of the file at the user's path `upath`,
 * relative to `dirfd`: the path is copied once, `change` is tried on what one
 * walk without the big lock finds, and what that leaves goes to `locked`, the
 * second try (`vfs_names_lock`), which walks the canonical path itself, `dir`
 * saying how it named a directory. The answer of either, or a negative errno
 * of the path, -EFAULT for a NULL one.
 */
static int32_t attr_change_from_user(int dirfd, const char __user *upath, int follow,
                                     attr_change_t change, attr_locked_t locked, const void *arg)
{
    char *raw = NULL, *path;
    int32_t rc = upath ? user_text(upath, &raw) : -EFAULT;
    int dir, how;

    if (rc != 0) {
        return rc;
    }
    rc = bkl_held() ? CALL_LOCKED : attr_change_unlocked(dirfd, raw, follow, change, arg);
    if (rc == CALL_LOCKED) {
        how = vfs_names_lock();
        rc = path_from_text_dir(dirfd, raw, &path, &dir);
        if (rc == 0) {
            rc = locked(path, dir, follow, arg);
            path_buf_put(path);
        }
        vfs_names_unlock(how);
    }
    path_buf_put(raw);
    return rc;
}

/** Whether the open flags `flags` ask for a file with no name (O_TMPFILE),
 * which O_PATH drops. */
static int open_is_tmpfile(int flags)
{
    return (flags & (O_TMPFILE_BIT | O_PATH)) == O_TMPFILE_BIT;
}

/** `open_done` for a device, the descriptor `e`, which its open keeps the
 * node of (`inotify_desc_file`): its description reports the open, and its
 * last close, by which udev learns that a disk it watches was written. */
static void open_done_device(const fd_entry_t *e, const char *name)
{
    struct open_file *ofd = e->ofd;

    if (!ofd->dev_mnt && !ofd->synth_mnt) {
        return;
    }
    ofd->watch_flags = OFD_WATCH_OPEN | ((e->flags & FD_FLAG_WRITE) ? OFD_WATCH_WRITE : 0u);
    if (inotify_mount_watched(ofd->dev_mnt ? ofd->dev_mnt : ofd->synth_mnt)) {
        open_record_parent(ofd, name);
        inotify_desc(ofd, IN_OPEN);
    }
}

/**
 * What the open that made the descriptor `fd` from `name`, leading '/'
 * stripped, tells the shared mappings of the file, which lose the pages an
 * O_TRUNC truncation freed, and inotify: the open, after that truncation of
 * a file the open did not create.
 *
 * The description records whether it was opened for writing, which its
 * close reports, and, while a watch exists, its directory and name
 * (`open_record_parent`), so that the directory's watches hear of what is
 * done through it.
 */
static void open_done(int fd, const char *name, int flags)
{
    fd_entry_t *e = fd_get(current_proc->fds, fd);
    struct open_file *ofd = e ? e->ofd : NULL;
    int truncated;

    if (!ofd || (e->flags & FD_FLAG_PATH)) {
        return;
    }
    if (!ofd->vmnt) {
        open_done_device(e, name);
        return;
    }
    truncated = (flags & O_TRUNC) && !(ofd->watch_flags & OFD_WATCH_MADE) &&
                (e->flags & FD_FLAG_WRITE) && e->type == FD_TYPE_FILE;
    ofd->watch_flags = OFD_WATCH_OPEN | ((e->flags & FD_FLAG_WRITE) ? OFD_WATCH_WRITE : 0u) |
                       (e->type == FD_TYPE_DIR ? OFD_WATCH_DIR : 0u);
    if (truncated && !file_locks_changes(ofd->vmnt)) {
        filemap_file_truncated(ofd->vmnt, ofd->ino, 0); /* else under the file's lock */
    }
    if (!inotify_mount_watched(ofd->vmnt)) {
        return;
    }
    open_record_parent(ofd, name);
    if (truncated) {
        inotify_desc(ofd, IN_MODIFY);
    }
    inotify_desc(ofd, IN_OPEN);
}

/* Flags excluded from the ordinary cached file open. O_PATH has its own
 * cached installation (`open_cached_path`). */
#define OPEN_LOCKED_FLAGS (O_PATH | O_TMPFILE_BIT | O_DIRECT)

/**
 * Make the description of an open that `open_unlocked` checked, of the file
 * `ref` with the attributes `st`, in the slot `fd` it reserved, as
 * `open_install` makes one for an existing node of a mounted type: it takes
 * the hold, the record `entry` and a reference on the mount. The path `name` is
 * recorded unless it is NULL, for a description that has its own already.
 * `open_install_unlocked` publishes it. 0, or a negative errno with everything
 * given back.
 */
static int32_t open_make_unlocked(struct vfs_ref *ref, struct vfs_name *entry, int fd,
                                  const char *name, int flags, const struct vfs_stat *st)
{
    fd_entry_t *e = fd_slot(current_proc->fds, fd);
    unsigned acc = (unsigned)flags & O_ACCMODE;
    int rc = 0;

    e->ofd->name = entry;
    e->ofd->ino = st->ino;
    e->ofd->offset = 0;
    if (acc != 0) {
        rc = fd_ofd_access(e->ofd, ref, 1);
    }
    if (rc == 0) {
        if (name) {
            ofd_record_path(e->ofd, name);
        }
        rc = vfs_open_node(ref->mnt, ref->node, flags, &e->ofd->fhandle);
    }
    if (rc != 0) {
        fd_free(current_proc->fds, fd);
        vfs_ref_release(ref);
        return rc;
    }
    open_copy_up_ino(ref, e->ofd);
    e->ofd->vmnt = ref->mnt;
    vfs_wb_err_sample(ref->mnt, &e->ofd->wb_seen, &e->ofd->sb_seen);
    e->ofd->ino_seen = vfs_ino_err_sample(ref->mnt, e->ofd->ino);
    e->ofd->vnode = ref->node;
    vfs_desc_open(ref->mnt);
    vfs_leave(ref->mnt);
    e->flags = fd_open_rights(acc) | ((flags & O_CLOEXEC) ? FD_FLAG_CLOEXEC : 0);
    e->ofd->status_flags |= OFD_OPEN_STATUS(flags);
    e->node = NULL;
    e->type = (st->mode & S_IFMT) == S_IFDIR ? FD_TYPE_DIR : FD_TYPE_FILE;
    return 0;
}

/**
 * Publish the descriptor `fd`, whose description `open_make_unlocked` made with
 * `name` and `flags`. For O_TRUNC the file is cut first, by the stamp of the
 * walk that noted `seen`, NULL for a file the open made, which has nothing to
 * cut (`open_truncate`). What `open_done` does for such an open, the
 * description's watch flags, its directory while a watch is on the file's file
 * system (`open_record_parent`) and inotify's reports of the cut and of the
 * open (`desc_told`), is done before the entry is published, as Linux's
 * `vfs_open` reports the open before `fd_install` (fs/open.c): once published,
 * another thread may close the descriptor and open another file in its slot.
 * The big lock is taken only for the cut of a disk's file that is mapped. The
 * descriptor, or a negative errno with everything given back, CALL_AGAIN among
 * them with nothing cut.
 */
static int32_t open_install_unlocked(int fd, const char *name, int flags, struct walk_seen *seen)
{
    fd_entry_t *e = fd_slot(current_proc->fds, fd);
    int cut = seen && (flags & O_TRUNC);

    if (cut) {
        struct vfs_stamp walk;
        int rc;

        vfs_stamp_init(&walk, seen->seq, 1);
        walk.path = seen;
        walk_gate(WALK_GATE_HANDOFF);
        rc = open_truncate(e->ofd, e->ofd->vmnt, &walk);
        if (rc != 0) {
            fd_free(current_proc->fds, fd);
            return rc;
        }
    }
    e->ofd->watch_flags = OFD_WATCH_OPEN | ((e->flags & FD_FLAG_WRITE) ? OFD_WATCH_WRITE : 0u) |
                          (e->type == FD_TYPE_DIR ? OFD_WATCH_DIR : 0u);
    if (inotify_mount_watched(e->ofd->vmnt)) {
        open_record_parent(e->ofd, name);
        if (cut) {
            desc_told(e->ofd, IN_MODIFY);
        }
        desc_told(e->ofd, IN_OPEN);
    }
    fd_install(current_proc->fds, fd);
    return fd;
}

/** Whether an open of a regular file of `type` gives its descriptor operations
 * of its own, which the full open binds (`open_install`, `open_special`): a
 * message queue's, a debugfs file's and a namespace's. */
static int type_binds_opens(const struct vfs_type *type)
{
    return type == &vfs_mqueue_type || type == &vfs_debugfs_type || type == &vfs_nsfs_type;
}

/**
 * Check the existing node `ref` for a cached open and return its attributes
 * in `st`. The full open handles special nodes, files that bind their opens
 * (`type_binds_opens`), writes on other types, O_CREAT without a recorded
 * entry, and O_TRUNC without write access. Return CALL_LOCKED for those, or
 * the usual open checks' result, before which O_CREAT is judged by the
 * directory that the walk noted in `seen`
 * (`may_create_in_sticky`). The caller holds `ref` and `entry`.
 */
static int open_cached_check(const struct vfs_ref *ref, const struct vfs_name *entry, int flags,
                             const struct walk_seen *seen, struct vfs_stat *st)
{
    const struct vfs_type *type = vfs_mount_base(ref->mnt)->type;
    unsigned acc = (unsigned)flags & O_ACCMODE;
    int create = (flags & O_CREAT) != 0;
    int rc;

    if (!type->reads_unlocked || (acc != 0 && !type->writes_unlocked) ||
        ((flags & O_TRUNC) && acc == 0) || vfs_getattr(ref->mnt, ref->node, st) != 0 ||
        ((st->mode & S_IFMT) != S_IFREG &&
         ((st->mode & S_IFMT) != S_IFDIR || acc != 0 || create)) ||
        ((st->mode & S_IFMT) == S_IFREG && type_binds_opens(type)) || (create && !entry)) {
        return CALL_LOCKED;
    }
    rc = create ? may_create_in_sticky(ref, seen->dir_mode, seen->dir_uid) : 0;
    return rc != 0 ? rc : open_mounted_check(ref, st, flags);
}

/** Whether an open of `name`, a path without its leading slash, is left to the
 * second try whatever the walk finds: a legacy device's name, and a path whose
 * links `ofd_record_path` replaces. */
static int name_opens_locked(const char *name)
{
    return device_name(name, "fb") || device_name(name, "mouse") || name_has_objects(name);
}

/** Whether an open of the name `name` goes to its second try before any walk:
 * those of `name_opens_locked` but for a name of /dev or /proc, whose node the
 * first walk finds (`open_cached_table`). */
static int name_walks_locked(const char *name)
{
    return name_opens_locked(name) && !path_starts(name, "dev/") && !path_starts(name, "proc/");
}

/** Whether `raw` is names with one slash between each two, none of them "." or
 * "..", so that it is canonical as it stands. */
static int text_is_plain(const char *raw)
{
    for (;;) {
        const char *part = raw;

        while (*raw != '/' && *raw != '\0') {
            raw++;
        }
        if (raw == part ||
            (part[0] == '.' && (raw - part == 1 || (raw - part == 2 && part[1] == '.')))) {
            return 0;
        }
        if (*raw == '\0') {
            return 1;
        }
        raw++;
    }
}

/** Begin `up` for a walk of `path`, an absolute canonical path, from the
 * directory it is relative to when it is a page that keeps one
 * (`path_buf_set_dir`): 1; or 0 with nothing taken for a page that names that
 * directory itself or keeps a mount alone, which the call's second try takes.
 */
static int unlocked_page_begin(const char *path, struct unlocked_path *up)
{
    const char *rest = path;
    int how;

    if (!unlocked_path_begin(up)) {
        return 0;
    }
    how = path_buf_start(path, &up->at, &rest);
    up->whole = how != 0;
    up->rel = (uint32_t)(rest - path);
    return how == 0 || (how > 0 && !vfs_path_names_start(rest));
}

/**
 * Begin `up` for an open of `raw` below the descriptor `dirfd` that makes no
 * path but keeps the name alone, below the path of the descriptor
 * (`fd_opened_set`): Linux makes none either. 1; or 0 with nothing taken for
 * an open that needs the whole path: one whose name is not canonical, may be a
 * legacy device's or is below a /proc, /dev or /sys, whose opens go by path,
 * and one below a descriptor that has no path or too many below one another.
 */
static int open_below_begin(int dirfd, const char *raw, struct unlocked_path *up)
{
    const fd_entry_t *e = dirfd == AT_FDCWD ? NULL : fd_get(current_proc->fds, dirfd);
    int end;

    if (!e || e->type != FD_TYPE_DIR || !text_is_plain(raw) || name_opens_locked(raw) ||
        path_starts(raw, "sys/") || walk_text_begin(dirfd, raw, &end, up) != 0) {
        return 0;
    }
    return up->below->opened && up->below->opened->depth < OPEN_TEXT_DEPTH;
}

/**
 * Record in the description `ofd` the path of its cached open, whose walk
 * from `up` ended on the mount `mnt`, or leave in `path` the name for the
 * install to record. With `path` NULL the description keeps the name below its
 * descriptor's (`open_below_begin`); otherwise `path` is made the whole one
 * (`unlocked_path_text`) and judged for what the name alone could not say
 * (`name_opens_locked`). 0, or CALL_LOCKED, as for a name alone on a type that
 * resolves names against the path a directory was opened by (`fd_dir_path`).
 */
static int32_t open_name_unlocked(struct open_file *ofd, const struct vfs_mount *mnt, char *path,
                                  struct unlocked_path *up)
{
    int32_t rc;

    if (!path) {
        if (mnt_is_root(mnt) || !mnt->type->ops->path) {
            return CALL_LOCKED;
        }
        fd_opened_set(ofd, up->below, up->walk, (uint32_t)k_strlen(up->walk));
        return 0;
    }
    rc = unlocked_path_text(path, up);
    return rc == 0 && up->at.mnt && name_opens_locked(path_name(path)) ? CALL_LOCKED : rc;
}

/**
 * Whether the open of the synthetic node `vp` runs under the big lock: that of
 * a device but one that keeps nothing or has locks of its own
 * (`devfs_opens_unlocked`), and of a file that `procfs_open_big` names. No
 * other file of /proc or /sys does, for writing too, whose open asks who the
 * caller is and makes a record of its own; nor a link of a descriptor, whose
 * open takes the lock for what the descriptor is open on (`fd_open_big`), nor
 * of a namespace, which is held by a count.
 */
static int synth_open_big(const struct vpath *vp)
{
    if (vp->kind == VNODE_DEV) {
        return !devfs_opens_unlocked(vp->name);
    }
    return !synth_kind_is_dir(vp->kind) && procfs_open_big(vp);
}

/**
 * Open the node of /proc, /sys or /dev in `ref`, which a walk without the big
 * lock found by `path`, as `open_file` opens one it finds (`open_found`), under
 * the big lock where the node needs it (`synth_open_big`). `ref` is let go of.
 * The descriptor, which the call holds once it is made (`fd_alloc`), so that
 * what is recorded in it stays; or a negative errno; or CALL_LOCKED with
 * nothing done when a name the walk noted in `seen` has changed since, which
 * the open's second try answers.
 */
static int32_t open_cached_table(struct vfs_ref *ref, char *path, int flags, struct walk_seen *seen)
{
    struct vpath vp = *vfs_synth_vpath(ref->mnt, ref->node);
    const char *name = path_name(path);
    struct vfs_stamp first;
    int permanent = mount_permanent_at(ref->mnt), big = synth_open_big(&vp);
    int32_t rc;

    vfs_stamp_init(&first, seen->seq, 1);
    first.path = seen;
    if (big) {
        bkl_enter();
    }
    current_proc->walk_consume = &first;
    rc = synth_read_only(ref, flags);
    if (rc == 0) {
        rc = vfs_stamp_still(&first) ? open_synth_node(ref, &vp, flags) : CALL_LOCKED;
    }
    current_proc->walk_consume = NULL;
    synth_mount_record(rc, ref, &vp, flags);
    vfs_cached_release(ref);
    synth_path_record(rc, &vp, flags, permanent, name);
    if (rc >= 0) {
        open_done(rc, name, flags);
    }
    if (big) {
        bkl_exit();
    }
    return rc == CALL_AGAIN ? CALL_LOCKED : rc;
}

/**
 * Resolve and check the cached path `path` with its pending descriptor `fd`.
 * Install it on success, or free it on error. A walk that must fall back
 * leaves the reservation in `*reserved` when that is supplied, for the second
 * try of the absolute open, which has none to take when a file O_TRUNC was to
 * cut has lost its name since the walk. `want`, NULL but for open_by_handle_at,
 * is the file the walk must reach (`handle_is`), which is asked before anything
 * is opened.
 */
static int32_t open_cached_file(int fd, char *path, struct unlocked_path *up, int flags,
                                const struct handle_want *want, int *reserved)
{
    struct vfs_name *entry = NULL;
    struct vfs_stat st;
    struct vfs_ref ref;
    int create = (flags & O_CREAT) != 0;
    int32_t rc;

    rc = resolve_unlocked(path, up,
                          VFS_WALK_LOCK | VFS_WALK_TABLES |
                              ((flags & O_NOFOLLOW) ? VFS_WALK_NOFOLLOW : 0) |
                              (create ? VFS_WALK_CREATE : 0),
                          &ref, &entry);
    if (rc == 0 && (rc = handle_is(&ref, want)) != 0) {
        vfs_name_put(entry);
        vfs_cached_release(&ref);
    } else if (rc == 0 && vfs_synth_vpath(ref.mnt, ref.node)) {
        vfs_name_put(entry); /* no description of such a node keeps one */
        rc = path ? unlocked_path_text(path, up) : CALL_WHOLE;
        if (rc == 0) {
            fd_free(current_proc->fds, fd);
            return open_cached_table(&ref, path, flags, &up->seen);
        }
        vfs_cached_release(&ref);
    } else if (rc == 0) {
        rc = !up->at.mnt && name_opens_locked(path_name(path))
                 ? CALL_LOCKED
                 : open_cached_check(&ref, entry, flags, &up->seen, &st);
        if (rc == 0) {
            rc = open_name_unlocked(fd_slot(current_proc->fds, fd)->ofd, ref.mnt, path, up);
        }
        if (rc == 0) {
            const char *name = path ? path_name(path) : NULL;

            rc = open_make_unlocked(&ref, entry, fd, name, flags, &st);
            rc = rc == 0 ? open_install_unlocked(fd, name, flags, &up->seen) : rc;
            return rc == CALL_AGAIN ? CALL_LOCKED : rc;
        }
        vfs_name_put(entry);
        vfs_ref_release(&ref);
    } else if (rc == VFS_CACHED_MISS || (create && rc == -ENOENT)) {
        rc = CALL_LOCKED;
    }
    if (rc == CALL_LOCKED && reserved) {
        *reserved = fd;
    } else {
        fd_free(current_proc->fds, fd);
    }
    return rc;
}

/**
 * Publish a naming descriptor in the reserved slot `fd`. The description
 * takes the walk's node hold and name record, and its own mount reference.
 * The caller has checked the node type and taken any pin it needs, and with
 * `name` NULL recorded the path.
 */
static int32_t path_publish(struct vfs_ref *ref, struct vfs_name *name_entry, const char *name,
                            int flags, int fd, int is_dir)
{
    fd_entry_t *entry = fd_slot(current_proc->fds, fd);
    krffs_node_t *node = ref->node;

    entry->type = is_dir ? FD_TYPE_DIR : FD_TYPE_FILE;
    entry->node = (mnt_is_root(ref->mnt) && node != krffs_fs->node) ? node : NULL;
    if (name && !mnt_is_root(ref->mnt)) {
        ofd_record_path(entry->ofd, name);
    }
    entry->ofd->name = name_entry;
    entry->ofd->vmnt = ref->mnt;
    entry->ofd->vnode = ref->node;
    entry->ofd->fhandle = NULL;
    vfs_desc_open(ref->mnt);
    vfs_leave(ref->mnt);
    entry->flags = FD_FLAG_PATH | ((flags & O_CLOEXEC) ? FD_FLAG_CLOEXEC : 0);
    fd_install(current_proc->fds, fd);
    return fd;
}

static int32_t synth_path_install(struct vfs_ref *ref, const struct vpath *vp, const char *name,
                                  int flags);

/** The end of an O_PATH open whose first walk found `ref`, a node of /proc,
 * /sys or /dev, or one that the open's second try must take: a descriptor, a
 * negative errno, CALL_LOCKED with `ref` let go of, or CALL_WHOLE for a node
 * found by a name alone (`open_below_begin`). */
static int32_t open_cached_path_table(struct vfs_ref *ref, char *path, struct unlocked_path *up,
                                      int flags)
{
    const struct vpath *vp = vfs_synth_vpath(ref->mnt, ref->node);
    int32_t rc = vp && path ? unlocked_path_text(path, up) : vp ? CALL_WHOLE : CALL_LOCKED;

    if (rc != 0) {
        vfs_cached_release(ref);
        return rc;
    }
    return synth_path_install(ref, vp, path_name(path), flags);
}

/**
 * Resolve an O_PATH name without the big lock. A directory needs no name
 * record or namespace lock, and may finish on a type whose walk alone reads
 * attributes without the big lock. Other files need the entry the walk
 * records. Neither opens the node or takes a file access right. Leave a node
 * that needs a pin, one of a KRFFS, and a path whose links `ofd_record_path`
 * replaces to the open's second try. `want` is as in `open_cached_file`.
 */
static int32_t open_cached_path(char *path, struct unlocked_path *up, int flags,
                                const struct handle_want *want)
{
    struct vfs_name *entry = NULL;
    struct vfs_ref ref;
    struct vfs_stat st;
    const struct vfs_type *type;
    int directory = (flags & O_DIRECTORY) != 0;
    int walk = (flags & O_NOFOLLOW) ? VFS_WALK_NOFOLLOW : 0;
    int is_dir, rc, fd;

    if (!fd_can_alloc(current_proc->fds)) {
        vfs_cached_release(&up->start);
        return -EMFILE;
    }
    rc = resolve_unlocked(path, up, walk | VFS_WALK_TABLES | (directory ? 0 : VFS_WALK_LOCK), &ref,
                          directory ? NULL : &entry);
    if (rc != 0) {
        return rc == VFS_CACHED_MISS ? CALL_LOCKED : rc;
    }
    rc = handle_is(&ref, want);
    if (rc != 0) {
        vfs_name_put(entry);
        vfs_cached_release(&ref);
        return rc;
    }
    if (vfs_synth_vpath(ref.mnt, ref.node) || (!up->at.mnt && name_opens_locked(path_name(path)))) {
        vfs_name_put(entry); /* no description of such a node keeps one */
        return open_cached_path_table(&ref, path, up, flags);
    }
    type = vfs_mount_base(ref.mnt)->type;
    rc = CALL_LOCKED;
    if (!type->ops->pin) {
        if (type->ops->walk_attrs) {
            type->ops->walk_attrs(ref.node, &st);
            rc = 0;
        } else if (type->reads_unlocked && vfs_getattr(ref.mnt, ref.node, &st) == 0) {
            rc = 0;
        }
    }
    if (rc == 0) {
        is_dir = (st.mode & S_IFMT) == S_IFDIR;
        rc = directory && !is_dir ? -ENOTDIR : fd_alloc(current_proc->fds);
        if (rc >= 0) {
            fd = rc;
            rc = open_name_unlocked(fd_slot(current_proc->fds, fd)->ofd, ref.mnt, path, up);
            if (rc == 0) {
                return path_publish(&ref, entry, path ? path_name(path) : NULL, flags, fd, is_dir);
            }
            fd_free(current_proc->fds, fd);
        }
    }
    vfs_name_put(entry);
    vfs_cached_release(&ref);
    return rc;
}

/**
 * `open_from_user` for a caller without the big lock: an open of an existing
 * regular file or a read-only open of an existing directory on a type that sets
 * `reads_unlocked`, whose path the name cache finishes (`vfs_resolve_cached`),
 * absolute or relative to the working or a descriptor's directory
 * (`path_from_text_unlocked`, `open_below_begin`), as Linux's `path_openat`
 * walks under RCU first and again with references when that fails
 * (fs/namei.c:4055-4057, `do_filp_open`). The checks are those
 * `open_mounted_node` makes for such an open: ENOTDIR for O_DIRECTORY on a file
 * and the inode permission for the access mode and append flag. Writes require
 * `writes_unlocked` and reserve write access under `ofd_lock`, and O_TRUNC
 * requires files with locks of their own. An O_CREAT cache miss goes through
 * the full open. The descriptor is reserved before the walk, as `do_open`
 * reserves it. The descriptor or a negative errno; or CALL_LOCKED for every
 * other open, which the second try, `open_named`, makes. When an absolute path
 * already reserved a descriptor, CALL_LOCKED leaves it in `*reserved` for that
 * walk to use. inotify's report of the open is `open_install_unlocked`'s. An
 * absolute `raw` is already canonical with its ending in `end`, and may be a
 * page that keeps the directory it is relative to. O_PATH takes the same walk
 * with no file open (`open_cached_path`). With `whole` 0 a name below a
 * descriptor may be kept alone, which is CALL_WHOLE with nothing done for a
 * node of /proc, /sys or /dev, whose description keeps a whole path. `want` is
 * the file open_by_handle_at must reach (`handle_is`), and NULL for any other
 * open.
 */
static int32_t open_unlocked_by(int dirfd, char *raw, int flags, int end, int whole,
                                const struct handle_want *want, int *reserved)
{
    char *path = raw;
    char *joined = NULL;
    int create;
    int fd;
    struct unlocked_path up;
    int32_t rc;

    if (flags & O_PATH) {
        flags &= O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    }
    create = (flags & O_CREAT) != 0;
    if (!(flags & O_PATH) && ((flags & OPEN_LOCKED_FLAGS) || (flags & O_ACCMODE) == O_ACCMODE ||
                              (create && (flags & O_EXCL)))) {
        return CALL_LOCKED;
    }
    if (raw[0] == '/') {
        if (!unlocked_page_begin(raw, &up)) {
            return CALL_LOCKED;
        }
    } else if (!whole && open_below_begin(dirfd, raw, &up)) {
        path = NULL;
        end = 0;
    } else {
        rc = path_from_text_unlocked(dirfd, raw, &joined, &end, &up);
        if (rc != 0) {
            return rc;
        }
        path = joined;
    }
    if (end && create) {
        unlocked_path_drop(joined, &up);
        return CALL_LOCKED;
    }
    if (end) {
        flags = (flags | O_DIRECTORY) & ~O_NOFOLLOW;
    }
    if (!up.at.mnt && name_walks_locked(path_name(path))) {
        unlocked_path_drop(joined, &up);
        return CALL_LOCKED;
    }
    if (flags & O_PATH) {
        rc = open_cached_path(path, &up, flags, want);
        path_buf_put(joined);
        return rc;
    }
    fd = fd_alloc(current_proc->fds);
    if (fd < 0) {
        unlocked_path_drop(joined, &up);
        return fd;
    }
    rc = open_cached_file(fd, path, &up, flags, want, raw[0] == '/' ? reserved : NULL);
    path_buf_put(joined);
    return rc;
}

/** `open_unlocked_by` with the name alone where that is enough, and else with
 * the whole path. */
static int32_t open_unlocked(int dirfd, char *raw, int flags, int end, int *reserved)
{
    int32_t rc = open_unlocked_by(dirfd, raw, flags, end, 0, NULL, reserved);

    return rc == CALL_WHOLE ? open_unlocked_by(dirfd, raw, flags, end, 1, NULL, reserved) : rc;
}

/**
 * Make and open the file that `w` names, which is not there, with the flags
 * and the mode of the open, in the slot `*fd`, which this reserves when it is
 * -1: the descriptor, a negative errno, or CALL_AGAIN or CALL_LOCKED with
 * nothing made. A name that exists is -EEXIST for O_EXCL and otherwise the
 * full open's, which follows it, checks it and opens it. The new file's mount
 * is the walk's, whose hold on it `w` gives up.
 */
static int32_t open_new_in(struct name_walk *w, int *fd, int flags, uint32_t mode)
{
    struct vfs_name *entry = NULL;
    struct vfs_ref file;
    struct vfs_stat st;
    int32_t rc;

    if (w->end || name_opens_locked(path_name(w->text)) ||
        type_binds_opens(vfs_mount_base(w->dir.mnt)->type) ||
        vfs_leaf_named(w->dir.mnt, w->dir.node, w->leaf)) {
        return CALL_LOCKED;
    }
    rc = name_present(w->dir.mnt, w->dir.node, w->leaf);
    if (rc != 0) {
        return rc == 1 && (flags & O_EXCL) ? -EEXIST : CALL_LOCKED;
    }
    if (*fd < 0) {
        *fd = fd_alloc(current_proc->fds);
        if (*fd < 0) {
            return *fd;
        }
    }
    walk_gate(WALK_GATE_HANDOFF);
    rc = create_in(w, flags, mode & 07777u, &file.node, &entry);
    if (rc != 0) {
        return rc == 1 ? CALL_LOCKED : rc;
    }
    file.mnt = w->dir.mnt;
    vfs_ref_put(&w->dir);
    rc = vfs_getattr(file.mnt, file.node, &st);
    if (rc != 0) {
        vfs_name_put(entry);
        vfs_cached_release(&file);
        return rc;
    }
    rc = open_make_unlocked(&file, entry, *fd, path_name(w->text), flags & ~O_TRUNC, &st);
    rc = rc == 0 ? open_install_unlocked(*fd, path_name(w->text), flags, NULL) : rc;
    *fd = -1;
    return rc;
}

/**
 * An open without the big lock that makes its file, for what `open_unlocked`
 * leaves of an open with O_CREAT: on a type whose files have locks of their
 * own, in a directory the name cache finds (`name_walk`). `*reserved` is the
 * slot that `open_unlocked` left, or -1; it stays reserved with CALL_LOCKED,
 * which every other open answers with nothing made. The descriptor is reserved
 * before the file is made, so that an open that can get none makes nothing.
 * The descriptor or a negative errno. Linux makes the file the same way, under
 * the directory's lock alone (`lookup_open`, fs/namei.c in 6.12).
 */
static int32_t open_new_unlocked(int dirfd, char *raw, int flags, uint32_t mode, int *reserved)
{
    struct name_walk w;
    int fd = *reserved, tries;
    int32_t rc = CALL_AGAIN;

    if (!(flags & O_CREAT) || (flags & (O_PATH | O_TMPFILE_BIT | O_DIRECT)) ||
        (flags & O_ACCMODE) == O_ACCMODE) {
        return CALL_LOCKED;
    }
    for (tries = 0; rc == CALL_AGAIN && tries < NAME_TRIES; tries++) {
        rc = name_walk(dirfd, raw, 1, &w);
        if (rc == 0) {
            rc = open_new_in(&w, &fd, flags, mode);
            name_walk_end(&w);
        } else if (rc != CALL_AGAIN) {
            rc = CALL_LOCKED;
        }
    }
    rc = rc == CALL_AGAIN ? CALL_LOCKED : rc;
    if (fd >= 0 && (rc != CALL_LOCKED || *reserved < 0)) {
        fd_free(current_proc->fds, fd);
    }
    return rc;
}

static int32_t close_fd(int fd);

/** `below_stands` of the answer `fd` of an open, a descriptor or an error, with
 * the descriptor closed when it does not stand. A file that the path reached by
 * a link of the process stands, since the open may have made or cut it. */
static int32_t open_stands(int dirfd, int below, int32_t fd)
{
    const fd_entry_t *e = fd >= 0 && below ? fd_get(current_proc->fds, fd) : NULL;
    int32_t rc = e && e->ofd && !e->ofd->vmnt ? below_stands(dirfd, below, fd) : fd;

    if (fd >= 0 && rc < 0) {
        (void)close_fd(fd);
    }
    return rc;
}

/**
 * open(2) and openat(2) after their arguments: the path `upath`, a relative
 * one resolved from `dirfd`, opened by `open_named` with the Linux open
 * `flags` and the permission bits `mode` of a file O_CREAT makes.
 *
 * O_CREAT with O_DIRECTORY asks for a file and for a directory at once, and
 * is -EINVAL before the path is read, as Linux answers it since 6.4; an
 * older Linux made a regular file. O_PATH, which drops O_CREAT, takes the
 * pair, as Linux's open and openat do. O_TMPFILE without O_DIRECTORY, or
 * with the access mode O_RDONLY, which could never write the file, is
 * -EINVAL there too, as Linux's `build_open_flags` answers it; O_PATH drops
 * it. An O_TMPFILE open tells inotify of itself (`open_tmpfile`).
 *
 * A caller without the big lock tries `open_unlocked` first, then for a file
 * to be made `open_new_unlocked`, or `open_tmpfile_unlocked` for one with no
 * name, and leaves what they do not finish to a second try, `open_named`, which
 * holds the big lock only while a KRFFS is mounted (`vfs_names_lock`).
 * All use the same copy of the caller's text (`user_text`). An absolute path
 * is canonicalized in that page with its directory ending saved. A relative
 * path is joined at each attempt so its walk starts from the directory the
 * attempt took. An open of an absolute path that goes to its second try after
 * reserving a descriptor hands it on.
 */
static int32_t open_from_user(int dirfd, const char __user *upath, int flags, uint32_t mode)
{
    char *path;
    int end = 0, first, how, absolute, below, reserved = -1;
    int32_t rc;

    if ((flags & (O_CREAT | O_DIRECTORY | O_PATH)) == (O_CREAT | O_DIRECTORY)) {
        return -EINVAL;
    }
    if ((flags & (O_TMPFILE_BIT | O_PATH)) == O_TMPFILE_BIT &&
        (!(flags & O_DIRECTORY) || (flags & O_ACCMODE) == 0)) {
        return -EINVAL;
    }
    if (!upath) {
        return -EFAULT;
    }
    rc = user_text(upath, &path);
    if (rc != 0) {
        return rc;
    }
    absolute = path[0] == '/';
    below = text_is_below(path);
    if (absolute) {
        (void)canonicalize_named(path, &end);
    }
    first = !bkl_held();
    rc = first ? open_unlocked(dirfd, path, flags, end, &reserved) : CALL_LOCKED;
    if (rc == CALL_LOCKED && first && open_is_tmpfile(flags)) {
        rc = open_tmpfile_unlocked(dirfd, path, flags, mode, end);
    } else if (rc == CALL_LOCKED && first && !end) {
        if (flags & O_CREAT) {
            vfs_seq_give_way();
        }
        rc = open_new_unlocked(dirfd, path, flags, mode, &reserved);
    }
    if (rc != CALL_LOCKED) {
        path_buf_put(path);
        return open_stands(dirfd, below, rc);
    }
    how = vfs_names_lock();
    rc = absolute ? 0 : join_path_at(path, VFS_PATH_MAX, dirfd, (int)k_strlen(path), &end);
    if (rc >= 0) {
        rc = open_named(path_name(path), flags, mode, end, reserved);
        if (rc >= 0 && !open_is_tmpfile(flags)) {
            open_done(rc, path_name(path), flags);
        }
    }
    path_buf_put(path);
    vfs_names_unlock(how);
    return open_stands(dirfd, below, rc);
}

/** open(2) takes path, flags and the O_CREAT mode; the descriptor, or -errno
 * (`open_from_user`). */
long sys_open(isr_params_t *params)
{
    if (!current_proc) {
        return -EFAULT;
    }
    return open_from_user(AT_FDCWD, (const char __user *)SC_ARG(params, 0), (int)SC_ARG(params, 1),
                          (uint32_t)SC_ARG(params, 2));
}

/**
 * openat takes dirfd, path, flags and the O_CREAT mode; the descriptor, or
 * -errno (`open_from_user`). musl's openat() issues it; its open() and
 * <stdio.h> use open(2), whose number i386 and x86-64 both have. An absolute
 * path is taken as-is, a relative path resolves against the cwd (AT_FDCWD)
 * or against the directory the dirfd refers to (see copy_path_at).
 */
long sys_openat(isr_params_t *params)
{
    if (!current_proc) {
        return -EFAULT;
    }
    return open_from_user((int)SC_ARG(params, 0), (const char __user *)SC_ARG(params, 1),
                          (int)SC_ARG(params, 2), (uint32_t)SC_ARG(params, 3));
}

/* openat2(2)'s struct open_how, 24 bytes in both ABIs, and the flags it
 * checks that open(2) passes over. */
struct open_how {
    uint64_t flags;
    uint64_t mode;
    uint64_t resolve;
};

#define OPEN_HOW_SIZE_VER0   24u
#define O_LARGEFILE          0100000
/* Every flag open(2) has, O_ACCMODE's two bits through __O_TMPFILE, and
 * Linux 6.12's FMODE_NONOTIFY, which openat2 drops unseen. */
#define OPENAT2_FLAGS        037777703ull
#define OPENAT2_NONOTIFY     01000000000ull
#define OPENAT2_PATH_FLAGS   (O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
#define OPENAT2_RESOLVE      0x3Full
#define OPENAT2_RESOLVE_ROOT (VFS_RESOLVE_BENEATH | VFS_RESOLVE_IN_ROOT)

int32_t struct_from_user(void *out, uint32_t known, uintptr_t from, unsigned long usize)
{
    uint8_t tail[64];
    unsigned long at;

    if (usize < known) {
        return -EINVAL;
    }
    if (usize > PAGE_SIZE) {
        return -E2BIG;
    }
    for (at = known; at < usize;) {
        unsigned long n = usize - at < sizeof(tail) ? usize - at : sizeof(tail);
        unsigned long i;

        if (copy_from_user(tail, (const void __user *)(from + at), n) != 0) {
            return -EFAULT;
        }
        for (i = 0; i < n; i++) {
            if (tail[i] != 0) {
                return -E2BIG;
            }
        }
        at += n;
    }
    return copy_from_user(out, (const void __user *)from, known) != 0 ? -EFAULT : 0;
}

/**
 * Check `how` as Linux's `build_open_flags` checks openat2's arguments, in
 * its order, and return the open flags, or -EINVAL: for a flag open(2) does
 * not have, a RESOLVE_ flag Linux does not have, BENEATH with IN_ROOT, a
 * mode with a bit above 07777 or with neither O_CREAT nor O_TMPFILE, O_CREAT
 * with O_DIRECTORY, O_TMPFILE without O_DIRECTORY or write access, and
 * O_PATH with a flag but O_DIRECTORY, O_NOFOLLOW and O_CLOEXEC; -EAGAIN for
 * RESOLVE_CACHED with O_CREAT, O_TRUNC or O_TMPFILE, which would write.
 * Where Linux's 64-bit kernel adds O_LARGEFILE to an open but O_PATH's, so
 * does the x86-64 kernel's, for a 32-bit program too.
 */
static int32_t open_how_flags(const struct open_how *how)
{
    uint64_t flags = how->flags & ~OPENAT2_NONOTIFY;

#ifdef __x86_64__
    if (!(flags & O_PATH)) {
        flags |= O_LARGEFILE;
    }
#endif
    if ((flags & ~OPENAT2_FLAGS) || (how->resolve & ~OPENAT2_RESOLVE) ||
        (how->resolve & OPENAT2_RESOLVE_ROOT) == OPENAT2_RESOLVE_ROOT) {
        return -EINVAL;
    }
    if ((flags & (O_CREAT | O_TMPFILE_BIT)) ? (how->mode & ~07777ull) != 0 : how->mode != 0) {
        return -EINVAL;
    }
    if ((flags & (O_DIRECTORY | O_CREAT)) == (O_DIRECTORY | O_CREAT)) {
        return -EINVAL;
    }
    if ((flags & O_TMPFILE_BIT) && (!(flags & O_DIRECTORY) || (flags & O_ACCMODE) == 0)) {
        return -EINVAL;
    }
    if ((flags & O_PATH) && (flags & ~(uint64_t)OPENAT2_PATH_FLAGS)) {
        return -EINVAL;
    }
    if ((how->resolve & VFS_RESOLVE_CACHED) && (flags & (O_TRUNC | O_CREAT | O_TMPFILE_BIT))) {
        return -EAGAIN;
    }
    return (int32_t)flags;
}

/** Put the working directory's path in the path page `out`, and the directory
 * as the start of the walk of that path (`path_buf_set_cwd`), both as they are
 * at one moment. May sleep. */
static void cwd_page(char *out)
{
    struct vfs_ref at;

    vfs_cwd_hold(out, &at);
    path_buf_set_cwd(out, &at, out);
    if (at.mnt) {
        vfs_desc_close(at.mnt, at.node, NULL);
    }
}

/**
 * The directory an openat2 path is walked from, into `out`: that of the
 * descriptor `dirfd`, or the working directory for AT_FDCWD, with
 * `*outside` set when it is outside the caller's root, as `copy_path_at`
 * joins a relative name to it. 0, -EBADF, -ENOTDIR, or `fd_dir_path`'s
 * errors.
 */
static int32_t openat2_dir(int dirfd, char *out, int *outside)
{
    fd_entry_t *entry;
    int len;
    int r;

    *outside = 0;
    if (dirfd == AT_FDCWD) {
        cwd_page(out);
        *outside = cwd_outside(out);
    } else {
        entry = fd_get(current_proc->fds, dirfd);
        if (!entry) {
            return -EBADF;
        }
        r = fd_dir_start(entry, out, out, outside);
        if (r != 0) {
            return r;
        }
    }
    len = canonicalize_abs(out);
    if (*outside) {
        if ((uint32_t)len + 3 > VFS_PATH_MAX) {
            return -ENAMETOOLONG;
        }
        k_memmove(out + 2, out, (uint32_t)len + 1);
        out[1] = '/';
    }
    return 0;
}

int32_t mount_place_from_user(int dirfd, const char __user *upath, int how, struct vfs_place *at,
                              char **page)
{
    int outside, rc = 0;
    char first = '\0';

    at->path = NULL;
    at->fd = dirfd;
    at->nofollow = (how & PLACE_NOFOLLOW) != 0;
    *page = NULL;
    if (copy_from_user(&first, upath, 1) != 0) {
        return -EFAULT;
    }
    if (first || !(how & PLACE_EMPTY)) {
        rc = path_from_user_dir(dirfd, upath, page, NULL);
    } else if (dirfd == AT_FDCWD) {
        *page = path_buf_get();
        rc = *page ? openat2_dir(dirfd, *page, &outside) : -ENOMEM;
        if (rc != 0) {
            path_buf_put(*page);
            *page = NULL;
        }
    }
    at->path = *page;
    return rc;
}

/** `mount_place_open` of what its first try leaves: a path, or the object of a
 * descriptor. */
static int32_t place_open_locked(const struct vfs_place *at, int flags)
{
    struct vpath vp;

    if (at->path) {
        return open_path(path_name(at->path), flags, NULL);
    }
    if (fd_get(current_proc->fds, at->fd) == NULL) {
        return -EBADF;
    }
    k_memset(&vp, 0, sizeof(vp));
    vp.kind = VNODE_PROC_FD_LINK;
    vp.pid = SYNTH_PID_SELF;
    vp.procfd = at->fd;
    return proc_fd_open_path(&vp, flags);
}

int32_t mount_place_open(const struct vfs_place *at, char *page, int flags)
{
    int32_t rc = CALL_LOCKED;
    int how;

    flags |= O_PATH | (at->nofollow ? O_NOFOLLOW : 0);
    if (page && page[1] != '/' && !bkl_held()) {
        rc = open_unlocked(AT_FDCWD, page, flags, 0, NULL);
    }
    if (rc == CALL_LOCKED) {
        how = vfs_names_lock();
        rc = place_open_locked(at, flags);
        vfs_names_unlock(how);
    }
    return rc;
}

/**
 * Finish the path `real`, `len` bytes, that an openat2's walk reached: the
 * missing name `leaf` the open may create after it when `missing` is set,
 * and "//" before it when the walk began `outside` the caller's root, as
 * `copy_path_at` marks such a path. 0, or -ENAMETOOLONG.
 */
static int32_t openat2_real(char *real, uint32_t len, int missing, const char *leaf, int outside)
{
    uint32_t ll = (uint32_t)k_strlen(leaf);

    if (real[0] == '\0') {
        return -ENAMETOOLONG;
    }
    if (missing) {
        if (len + 1 + ll + 1 > VFS_PATH_MAX) {
            return -ENAMETOOLONG;
        }
        if (len > 1) {
            real[len++] = '/';
        }
        k_memcpy(real + len, leaf, ll + 1);
        len += ll;
    }
    if (outside && len + 3 > VFS_PATH_MAX) {
        return -ENAMETOOLONG;
    }
    if (outside) {
        k_memmove(real + 2, real, len + 1);
        real[1] = '/';
    }
    return 0;
}

/**
 * Resolve the directory an openat2 path `name` under `resolve` starts at,
 * as the anchor of `scope`, with its real path into the path page
 * `anchor`: the directory `dirfd` names for a relative path or under
 * IN_ROOT, `*outside` set as `openat2_dir` sets it, and the caller's root
 * for any other absolute path. An absolute path under BENEATH is -EXDEV
 * before `dirfd` is read, as Linux's path_init answers it.
 * 0 with the anchor held, or an error.
 */
static int32_t openat2_anchor(int dirfd, const char *name, uint32_t resolve,
                              struct vfs_scope *scope, char *anchor, int *outside)
{
    char *dir;
    int32_t rc;

    if (name[0] == '/' && (resolve & VFS_RESOLVE_BENEATH)) {
        return -EXDEV;
    }
    dir = path_buf_get();
    rc = dir ? 0 : -ENOMEM;
    if (rc == 0 && (name[0] != '/' || (resolve & OPENAT2_RESOLVE_ROOT))) {
        rc = openat2_dir(dirfd, dir, outside);
    } else if (rc == 0) {
        dir[0] = '/';
        dir[1] = '\0';
    }
    if (rc == 0) {
        rc = vfs_resolve_real(path_name(dir), 0, &scope->anchor, anchor);
    }
    path_buf_put(dir);
    if (rc == 0 && anchor[0] == '\0') {
        vfs_ref_release(&scope->anchor);
        rc = -ENAMETOOLONG;
    }
    if (rc != 0) {
        return rc;
    }
    scope->resolve = resolve;
    scope->anchor_real = anchor;
    scope->anchor_len = anchor[1] == '\0' ? 0 : (uint32_t)k_strlen(anchor);
    return 0;
}

/** Apply openat2's rules to a final magic link before the open follows it.
 * `vp` is NULL for an ordinary node; `mnt` is the link's held mount.
 * Return 0 or the link restriction's error. */
static int openat2_magic(const struct vpath *vp, struct vfs_mount *mnt, uint32_t resolve)
{
    fd_entry_t src;
    int rc;

    if (!vp || (vp->kind != VNODE_PROC_FD_LINK && vp->kind != VNODE_PROC_NS_LINK)) {
        return 0;
    }
    if (resolve & (VFS_RESOLVE_NO_SYMLINKS | VFS_RESOLVE_NO_MAGICLINKS)) {
        return -ELOOP;
    }
    if (resolve & OPENAT2_RESOLVE_ROOT) {
        return -EXDEV;
    }
    if (!(resolve & VFS_RESOLVE_NO_XDEV)) {
        return 0;
    }
    if (vp->kind == VNODE_PROC_NS_LINK) {
        return -EXDEV;
    }
    rc = proc_fd_entry(vp, &src);
    if (rc == 0) {
        rc = proc_fd_xdev(&src, mnt);
        fd_peek_drop(&src);
    }
    return rc;
}

/* What the checked walk keeps for the ordinary open's replay. */
struct openat2_checked {
    struct vfs_ref xdev;    /* held mount root under NO_XDEV, otherwise NULL */
    struct vfs_found found; /* what the walk found, its entry held */
};

/**
 * The walk of an openat2 path `name` under `resolve` (`vfs_resolve_scoped`),
 * from the directory `dirfd` names: the path it reaches, from the caller's
 * root, into `real`, with the node it reached, or the parent of the last
 * name the open may create, kept in the page as the start of the replay's
 * walk (`path_buf_set_dir`), and what it found there in `checked->found`,
 * which the replay gives the open (`vfs_replay`). `walk` has the walk's
 * VFS_WALK_ flags. A link of /proc to an object at the end of the path,
 * /proc/PID/fd/N or a namespace's, which the system call layer follows
 * itself, is judged here as the walk judges one on the way. Under NO_XDEV
 * keep the mount's root in `checked->xdev`, to put after the replay.
 * Returns 0, or the walk's error.
 */
static int32_t openat2_walk(int dirfd, const char *name, uint32_t resolve, int walk, char *real,
                            struct openat2_checked *checked)
{
    char leaf[VFS_NAME_MAX + 1];
    struct vfs_scope scope;
    struct vfs_ref ref;
    char *anchor = path_buf_get();
    const struct vpath *vp;
    int outside = 0, missing;
    int32_t rc;

    rc = anchor ? openat2_anchor(dirfd, name, resolve, &scope, anchor, &outside) : -ENOMEM;
    if (rc != 0) {
        path_buf_put(anchor);
        return rc;
    }
    rc = vfs_resolve_scoped(&scope, name, walk, &ref, leaf, real, &checked->found);
    vfs_ref_release(&scope.anchor);
    path_buf_put(anchor);
    if (rc < 0) {
        return rc;
    }
    vp = rc == 0 && !(walk & VFS_WALK_NOFOLLOW) ? vfs_synth_vpath(ref.mnt, ref.node) : NULL;
    missing = rc == VFS_MISSING;
    if (rc == 0) {
        rc = openat2_magic(vp, ref.mnt, resolve);
    }
    if (rc >= 0 && (resolve & VFS_RESOLVE_NO_XDEV)) {
        checked->xdev.mnt = ref.mnt;
        checked->xdev.node = ref.mnt->root;
        vfs_ref_hold(&checked->xdev);
        vfs_desc_open(checked->xdev.mnt);
    }
    path_buf_set_dir(real, ref.mnt, ref.node, real);
    if (walk & VFS_WALK_LOCK) {
        vfs_walk_unlock(ref.mnt);
    }
    vfs_ref_release(&ref);
    if (rc < 0) {
        return rc;
    }
    return openat2_real(real, (uint32_t)k_strlen(real), missing, leaf, outside);
}

/** Release what a checked walk kept for its replay: the mount and root
 * under NO_XDEV, and the entry it found, if any. */
static void openat2_checked_put(struct openat2_checked *checked)
{
    if (checked->xdev.mnt) {
        vfs_desc_close(checked->xdev.mnt, checked->xdev.node, NULL);
    }
    vfs_name_put(checked->found.entry);
}

/* The checked walks of one openat2 whose replays each meet a link at the
 * last name, which a change of that name since its walk put there, before
 * the call answers -EAGAIN. */
#define OPENAT2_TRIES 4

/**
 * Open `name` from `dirfd` with the checked open flags `flags` and `how`'s
 * mode and RESOLVE_ flags, `end` as `path_names_dir` gives it, using the
 * path page `real`: walk it under its restrictions, then open what the walk
 * reached as a replay, which goes on from the node the walk found and so
 * meets no change elsewhere, a rename or a mount among them. Only a link
 * put at the last name since the walk sends the call round again, up to
 * OPENAT2_TRIES walks in all; every other -EAGAIN, the walk's under CACHED
 * or the open's own, is the answer. Returns the descriptor or an error.
 */
static long openat2_named(int dirfd, const char *name, const struct open_how *how, int flags,
                          int end, char *real)
{
    uint32_t resolve = (uint32_t)how->resolve;
    int walk = (flags & O_NOFOLLOW) || (flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)
                   ? VFS_WALK_NOFOLLOW
                   : 0;
    int tries;
    long rc;

    walk = end ? 0 : walk;
    if ((flags & O_CREAT) && !(flags & O_PATH)) {
        walk |= VFS_WALK_CREATE;
    }
    for (tries = 1;; tries++) {
        struct openat2_checked checked;
        int retry;

        checked.xdev.mnt = NULL;
        checked.xdev.node = NULL;
        checked.found.entry = NULL;
        rc = openat2_walk(dirfd, name, resolve, walk, real, &checked);
        if (rc != 0) {
            openat2_checked_put(&checked);
            return rc;
        }
        if (end == PATH_END_DOT && k_strlen(real) + 3 <= VFS_PATH_MAX) {
            path_put_dot(real, (int)k_strlen(real));
        }
        vfs_replay(!(resolve &
                     (VFS_RESOLVE_NO_SYMLINKS | VFS_RESOLVE_NO_MAGICLINKS | OPENAT2_RESOLVE_ROOT)),
                   checked.xdev.mnt, &checked.found);
        rc = open_named(path_name(real), flags, (uint32_t)how->mode, end, -1);
        retry = vfs_replay_end();
        openat2_checked_put(&checked);
        if (!retry || rc != -EAGAIN || tries == OPENAT2_TRIES) {
            break;
        }
    }
    if (rc >= 0 && !open_is_tmpfile(flags)) {
        open_done((int)rc, path_name(real), flags);
    }
    return rc;
}

/**
 * Begin `up` for a walk of the openat2 path `name` under `resolve`, without the
 * big lock, with its rules in `r`: the anchor is the directory of the
 * descriptor `dirfd` or the working directory for a relative path and under
 * IN_ROOT, and none for any other absolute path. The walk's path goes into the
 * path page `real`. 0, for a caller that then puts `r->cwd`; -EXDEV for an
 * absolute path under BENEATH; or CALL_LOCKED with nothing taken for an anchor
 * or a path that the walk under the lock takes, as `path_from_text_unlocked`
 * leaves it one.
 */
static int32_t openat2_begin(int dirfd, const char *name, uint32_t resolve, char *real,
                             struct unlocked_rules *r, struct unlocked_path *up)
{
    int scoped = (resolve & OPENAT2_RESOLVE_ROOT) != 0;

    k_memset(r, 0, sizeof(*r));
    r->scope.resolve = resolve;
    r->scope.anchor_real = "";
    r->end.real = real;
    if (name[0] == '/' && (resolve & VFS_RESOLVE_BENEATH)) {
        return -EXDEV;
    }
    if (!unlocked_path_begin(up) || (!scoped && name[0] == '.' && name[1] == '.')) {
        return CALL_LOCKED;
    }
    if (name[0] == '/' && !scoped) {
        /* from the caller's root */
    } else if (dirfd != AT_FDCWD) {
        if (!unlocked_dir(dirfd, "", up)) {
            return CALL_LOCKED;
        }
        r->scope.anchor = up->at;
    } else {
        r->cwd = path_buf_get();
        if (!r->cwd || vfs_cwd_take(r->cwd, &up->start) != 0 || cwd_outside(r->cwd)) {
            unlocked_path_drop(r->cwd, up);
            return CALL_LOCKED;
        }
        r->scope.anchor = up->start;
    }
    up->walk = name;
    up->rules = r;
    return 0;
}

/**
 * The open of `openat2_unlocked` that makes its file, for a path whose last
 * name was not there: as `open_new_unlocked` does, in the directory that the
 * walk by the rules finds, in one attempt. The descriptor, a negative errno, or
 * CALL_LOCKED with nothing made.
 */
static int32_t openat2_new_unlocked(int dirfd, const char *name, const struct open_how *how,
                                    int flags, char *real)
{
    int nofollow = (flags & (O_NOFOLLOW | O_EXCL)) ? VFS_WALK_NOFOLLOW : 0;
    struct unlocked_rules r;
    struct name_walk w;
    uint32_t len;
    int fd = -1;
    int32_t rc = openat2_begin(dirfd, name, (uint32_t)how->resolve, real, &r, &w.up);

    if (rc != 0) {
        return rc;
    }
    r.end.leaf = w.leaf;
    rc = resolve_unlocked(real, &w.up, VFS_WALK_LOCK | VFS_WALK_CREATE | nofollow, &w.dir, NULL);
    path_buf_put(r.cwd);
    if (rc != 0) {
        return rc == VFS_CACHED_MISS ? CALL_LOCKED : rc;
    }
    rc = w.leaf[0] != '\0'  ? unlocked_path_text(real, &w.up)
         : (flags & O_EXCL) ? -EEXIST
                            : CALL_LOCKED;
    len = (uint32_t)canonicalize_abs(real);
    if (rc == 0 && len + 1 + k_strlen(w.leaf) + 1 > VFS_PATH_MAX) {
        rc = CALL_LOCKED;
    }
    if (rc == 0) {
        real[len] = '/';
        k_memcpy(real + len + (len > 1), w.leaf, k_strlen(w.leaf) + 1);
        w.end = 0;
        w.text = real;
        vfs_stamp_init(&w.st, w.up.seen.seq, 1);
        w.st.path = &w.up.seen;
        rc = open_new_in(&w, &fd, flags, (uint32_t)how->mode);
        if (fd >= 0) {
            fd_free(current_proc->fds, fd);
        }
    }
    vfs_cached_release(&w.dir);
    return rc == CALL_AGAIN ? CALL_LOCKED : rc;
}

/**
 * `openat2_named` for a caller without the big lock: one walk under the rules
 * that never takes it, and then the open of what the walk found, as an openat
 * opens it (`open_cached_file`, `open_cached_path`), so that nothing is walked
 * again; for a file to be made, one more walk to its directory. The descriptor;
 * a negative errno, the rules' among them; or CALL_LOCKED with nothing done for
 * what an openat leaves to its second try too, and for O_TMPFILE.
 */
static int32_t openat2_unlocked(int dirfd, const char *name, const struct open_how *how, int flags,
                                int end, char *real)
{
    int create = (flags & O_CREAT) != 0, fd;
    struct unlocked_rules r;
    struct unlocked_path up;
    int32_t rc;

    if (!(flags & O_PATH) &&
        ((flags & OPEN_LOCKED_FLAGS) || (flags & O_ACCMODE) == O_ACCMODE || (end && create))) {
        return CALL_LOCKED;
    }
    if (create && (flags & O_EXCL)) {
        return openat2_new_unlocked(dirfd, name, how, flags, real);
    }
    if (end) {
        flags = (flags | O_DIRECTORY) & ~O_NOFOLLOW;
    }
    rc = openat2_begin(dirfd, name, (uint32_t)how->resolve, real, &r, &up);
    if (rc != 0) {
        return rc;
    }
    if (flags & O_PATH) {
        rc = open_cached_path(real, &up, flags, NULL);
    } else if ((fd = fd_alloc(current_proc->fds)) < 0) {
        vfs_cached_release(&up.start);
        rc = fd;
    } else {
        rc = open_cached_file(fd, real, &up, flags, NULL, NULL);
    }
    path_buf_put(r.cwd);
    return rc == CALL_LOCKED && create ? openat2_new_unlocked(dirfd, name, how, flags, real) : rc;
}

/**
 * openat2(2): dirfd, path, the caller's struct open_how and its size.
 *
 * The arguments are checked as Linux checks them (`open_how_read`,
 * `open_how_flags`) before the path is read. With no RESOLVE_ flag the
 * open is openat(2)'s. With one, the path is walked under its restrictions
 * first (`openat2_walk`), which answer every refusal, and the open then
 * takes the path that walk reached, which has no `..` and no link in it but
 * a link of /proc to an object the walk allowed, as a replay
 * (`vfs_replay`) that goes on from the node the walk found, so the open
 * never reaches a file the checked walk did not. A change of what a path
 * names during the walk sends the walk round again, as it sends every walk
 * (`vfs_resolve_scoped`), and a change after it, a rename or a mount
 * elsewhere, leaves the replay alone, so that the call finishes while
 * renames go on; Linux answers -EAGAIN to a rename or a mount that races a
 * scoped `..`. The replay answers -EAGAIN when it meets a link, which only
 * a change of the last name puts there, and the call then walks again,
 * OPENAT2_TRIES times in all, before it gives the caller -EAGAIN. Under
 * CACHED a name the name cache lacks is -EAGAIN, which the call answers
 * without walking again, as Linux's cached lookup does. That checked walk and
 * its replay are the call's second try, for what one walk without the big lock
 * leaves (`openat2_unlocked`), which opens what it finds and needs no replay;
 * they hold that lock only while a KRFFS is mounted (`vfs_names_lock`).
 */
long sys_openat2(isr_params_t *params)
{
    struct open_how how;
    const char __user *upath = (const char __user *)SC_ARG(params, 1);
    int dirfd = (int)SC_ARG(params, 0);
    char *name;
    char *real;
    int flags, end = 0;
    int len;
    int how_held;
    long rc;

    if (!current_proc) {
        return -EFAULT;
    }
    rc = struct_from_user(&how, OPEN_HOW_SIZE_VER0, SC_ARG(params, 2),
                          (unsigned long)SC_ARG(params, 3));
    if (rc == 0) {
        rc = open_how_flags(&how);
    }
    if (rc < 0) {
        return rc;
    }
    flags = (int)rc;
    if (how.resolve == 0) {
        return open_from_user(dirfd, upath, flags, (uint32_t)how.mode);
    }
    name = path_buf_get();
    real = path_buf_get();
    len = !name || !real ? -ENOMEM : upath ? strncpy_from_user(name, upath, VFS_PATH_MAX) : -EFAULT;
    rc = len < 0 ? len : len == 0 ? -ENOENT : !fd_can_alloc(current_proc->fds) ? -EMFILE : 0;
    if (rc == 0) {
        end = path_names_dir(name, len);
        rc = bkl_held() ? CALL_LOCKED : openat2_unlocked(dirfd, name, &how, flags, end, real);
    }
    if (rc == CALL_LOCKED) {
        how_held = vfs_names_lock();
        rc = openat2_named(dirfd, name, &how, flags, end, real);
        vfs_names_unlock(how_held);
    }
    path_buf_put(name);
    path_buf_put(real);
    return rc;
}

/**
 * The console has no operations and needs no lock but its terminal's (tty.h),
 * and the mouse none but its queue's (`mouse_read_user`). A socket of the
 * network has none either, and its calls and its release ask `fd_net_unlocked`;
 * a description that names a file is released by a file system, but an end of a
 * FIFO, which names the FIFO's file, moves bytes in its pipe alone; and an
 * operation that moves the description's offset (`ops_offset_moves`) is one of
 * a framebuffer, a log device or a disk, whose data the big lock still guards.
 * The mount of a device node or of a synthetic node is not looked at: no
 * operation of the object touches it, the end of the description judges it and
 * the file (`fd_ofd_unref`), and `open_device_node` may add it once the
 * descriptor is published, so that FD_MODE_READ_FREE and FD_MODE_WRITE_FREE
 * (`fd_mode_of`) must not depend on it. Linux's read_zero and write_null take
 * no lock whatever the file system of their node (drivers/char/mem.c).
 */
int file_ops_unlocked(const fd_entry_t *e)
{
    if (e && (e->type == FD_TYPE_CONSOLE || e->type == FD_TYPE_MOUSE)) {
        return 1;
    }
    if (!e || !e->ops || !(e->ops->flags & FILE_OPS_UNLOCKED) || e->type == FD_TYPE_SOCKET ||
        ops_offset_moves(e)) {
        return 0;
    }
    return !e->ofd || !e->ofd->vmnt || e->type == FD_TYPE_PIPE;
}

int file_seek_unlocked(const fd_entry_t *e)
{
    return file_ops_unlocked(e) && e->ops && e->ops->llseek;
}

/** A stream of the network answers from the word its last change stored, and
 * any other socket of it from words of its own (`socket_poll`), and the
 * console under its terminal's lock (`tty_poll`). Anything else with no poll of
 * its own, a file or a directory above all, is always ready (`poll_fd`), and
 * the answer reads nothing but the entry. */
int file_poll_unlocked(const fd_entry_t *e)
{
    if (!e) {
        return 0;
    }
    if (e->ops && e->ops->poll) {
        return (e->ops->flags & FILE_OPS_POLL_UNLOCKED) || file_ops_unlocked(e);
    }
    if (e->type == FD_TYPE_SOCKET) {
        return fd_net_unlocked(e);
    }
    return 1;
}

/**
 * An ioctl touches the held device, not its retained inode or offset.
 * Its FILE_OPS_UNLOCKED dispatcher takes any lock its request needs,
 * as Linux's unlocked_ioctl does even for a file-system device node. The
 * console's requests do the same.
 */
int file_ioctl_unlocked(const fd_entry_t *e)
{
    return e && (e->type == FD_TYPE_CONSOLE || (e->ops && (e->ops->flags & FILE_OPS_UNLOCKED)));
}

/** The mount of the regular file or directory of a mounted type that
 * descriptor `e` names itself, not as a device or a synthetic node opened
 * through one; or NULL. */
static const struct vfs_mount *file_type_mount(const fd_entry_t *e)
{
    const struct open_file *ofd = e ? e->ofd : NULL;

    if (!ofd || e->ops || (e->type != FD_TYPE_FILE && e->type != FD_TYPE_DIR) || ofd->dev_mnt ||
        ofd->synth_mnt) {
        return NULL;
    }
    return ofd->vmnt;
}

/**
 * Whether descriptor `e` names a regular file or a directory of a type that
 * sets `reads_unlocked`, as ext2 does, whose reads, listings and attributes
 * then run without the big lock: the type's operations take it where they
 * need it, as Linux reads such a file under its inode's lock alone.
 */
int file_vfs_unlocked(const fd_entry_t *e)
{
    const struct vfs_mount *m = file_type_mount(e);

    return m && vfs_mount_base(m)->type->reads_unlocked;
}

/** Whether descriptor `e` names a regular file or a directory whose
 * attributes need no lock (`vfs_attrs_unlocked`): one `file_vfs_unlocked`
 * admits, and one of a tmpfs, a memfd among them. */
static int file_attrs_unlocked(const fd_entry_t *e)
{
    const struct vfs_mount *m = file_type_mount(e);

    return m && vfs_attrs_unlocked(m);
}

/** Whether an fstat of `e` needs no big lock as that of a directory of /proc or
 * /sys or of an O_PATH descriptor of a node there: a stat of the node takes
 * none, and the record the open made stays as it is. */
static int synth_fstat_unlocked(const fd_entry_t *e)
{
    return e->priv && (e->type == FD_TYPE_SYNTH_DIR || e->type == FD_TYPE_SYNTH_PATH);
}

/**
 * Whether an fstat of `e` runs without the big lock: that of a file or a
 * directory `file_attrs_unlocked` admits and of an object `file_ops_unlocked`
 * does, and of a descriptor whose attributes are words of what it holds, which
 * stay as its making set them or have a lock of their own: a socket, a file of
 * /proc or /sys (`procfs_fd_stat_unlocked`), a directory or a path of one
 * (`synth_fstat_unlocked`) and a device (`devfs_fd_stat_unlocked`). The id of
 * the mount a file of /proc or /dev is on is that of
 * the mount its description holds (`fstat_fill`). Linux's fstat reads the inode
 * of any file under no lock (fs/stat.c, vfs_fstat).
 */
static int fstat_unlocked(const fd_entry_t *e)
{
    if (e->type == FD_TYPE_DEVICE) {
        return devfs_fd_stat_unlocked(e);
    }
    return file_attrs_unlocked(e) || file_ops_unlocked(e) || e->type == FD_TYPE_SOCKET ||
           e->type == FD_TYPE_UNIX || procfs_fd_stat_unlocked(e) || synth_fstat_unlocked(e);
}

/** The big lock for a read of `e`: none for a file `file_vfs_unlocked`
 * admits, and `file_ops_lock`'s answer otherwise. */
static int file_read_lock(const fd_entry_t *e)
{
    return file_vfs_unlocked(e) ? 0 : file_ops_lock(e);
}

/**
 * The big lock for a read or a write of `e`, held for the call: none when
 * the FD_MODE_* bit `free`, FD_MODE_READ_FREE or FD_MODE_WRITE_FREE, is set
 * in its mode (`fd_mode`) or there is no descriptor, whose call fails
 * without a lock, and taken otherwise. Returns whether it was taken, for
 * `file_ops_unlock`.
 */
static int rw_call_lock(const fd_entry_t *e, uint32_t free)
{
    if (!e || (fd_mode(e) & free)) {
        return 0;
    }
    bkl_enter();
    return 1;
}

int file_ops_lock(const fd_entry_t *e)
{
    if (file_ops_unlocked(e)) {
        return 0;
    }
    bkl_enter();
    return 1;
}

void file_ops_unlock(int taken)
{
    if (taken) {
        bkl_exit();
    }
}

/**
 * The lookup holds the descriptor for the length of the call in a shared
 * table (`fd_get`), so another sharer's close leaves the slot as it is
 * until the call ends, and the call's own lookups find the same object or,
 * once the close has marked it, none.
 */
int fd_call_lock(int fd)
{
    return file_ops_lock(current_proc ? fd_get(current_proc->fds, fd) : NULL);
}

int file_vfs_writes_unlocked(const fd_entry_t *e)
{
    return file_vfs_unlocked(e) && e->type == FD_TYPE_FILE &&
           vfs_mount_base(e->ofd->vmnt)->type->writes_unlocked;
}

/** The big lock for a truncation, fallocate or sync of descriptor `fd`,
 * held for the call (`fd_get`): none for a file `file_vfs_writes_unlocked`
 * admits, and taken for any other unless the caller holds it, since those
 * calls reach every type's operations. Returns whether it was taken, for
 * `big_give`. */
static int fd_change_lock(int fd)
{
    fd_entry_t *e = current_proc ? fd_get(current_proc->fds, fd) : NULL;

    return file_vfs_writes_unlocked(e) ? 0 : big_take();
}

/** Whether a close may empty the slot of `e` before it releases `e`, from a
 * copy: its release needs no big lock, and it is no holder of an orphan,
 * whose last one the releases find by the slots still filled
 * (`fd_release_orphan`). It takes no lock. */
static int fd_leaves_first(const fd_entry_t *e)
{
    return fd_ends_unlocked(e) && !fd_orphanable(e);
}

/**
 * Release `e`, an entry of descriptor `fd` of `table` that the caller has
 * marked closing and releasing (`fd_close_claim`, `fd_holds_claim`,
 * `fd_gone_claim`), with every backing it holds but the record locks, which
 * the close or dup2 that ends it drops itself, and free its slot, or the
 * entry alone when a dup2 has put another in its place (`fd_free_after`).
 * The release may sleep, in a file system's release of the description's
 * last reference among other places: while it does, a lookup, a copy of
 * the table and another release all pass the entry by, a dup onto the slot
 * leaves the entry to it, and none of them can take a reference to a
 * description that is going.
 *
 * A descriptor whose description another one still has, as after a fork,
 * gives up its reference and its slot under no more than the table's lock,
 * as Linux's `fput` of a file others hold is one atomic step
 * (fs/file_table.c), except a socket, whose references are counted by
 * descriptor, and one that may hold an orphan (`fd_orphanable`).
 *
 * The release of a last one runs under the big lock, which the objects of
 * every type not marked unlocked still need. One that `fd_ends_unlocked`
 * admits is released without it, as Linux's last `fput` releases a file
 * (`fd_release_objects`), and its description's end takes the big lock
 * where it needs it (`fd_ofd_unref`). Without the big lock the slot is
 * cleared before the description ends, as Linux takes a file out of
 * the table before its `fput`, since a walk of the table under its lock
 * reads the description of every entry (`fd_node_holders`).
 */
static void fd_teardown(fd_table_t *table, int fd, fd_entry_t *e)
{
    struct open_file *last;

    if (e->ofd && e->type != FD_TYPE_SOCKET && !fd_orphanable(e) && fd_free_shared(table, fd, e)) {
        return;
    }
    if (fd_ends_unlocked(e)) {
        last = fd_release_held(e);
        fd_free_after(table, fd, e);
        fd_ofd_unref(last);
        return;
    }
    bkl_enter();
    fd_release_objects(e);
    fd_free_after(table, fd, e);
    bkl_exit();
}

void fd_end(fd_table_t *table, int fd, fd_entry_t *e)
{
    (void)fd_close_locks(e, 0);
    fd_teardown(table, fd, e);
}

/**
 * Close descriptor `fd` of the caller's table. The table's record locks on the
 * file go as soon as the descriptor is claimed, as Linux drops them at every
 * close. Then the entry is released and its slot freed (`fd_teardown`), or,
 * while a call of another thread sharing the table holds it, marked closing,
 * so that the call ends with what it had and the slot is released as that call
 * ends (`fd_holds_release`), which drops no locks: that may be the call of
 * another process sharing the table, or a call of the caller's own that ends
 * after it took a lock again. Linux keeps the file for such a call through the
 * reference `fdget` takes. The choice is made under the table's lock
 * (`fd_close_claim`), so of two closes of one descriptor one answers EBADF.
 * The locks go after the claim, as Linux's close takes the file out of the
 * table before `filp_close` drops its locks (fs/file.c:654-665), so that a
 * lock command of another sharer either finds the descriptor closing after it
 * sets its lock or has set it before the close looks (`fd_lock_still_open`).
 * An entry that `fd_leaves_first` admits leaves its slot with the claim
 * (`fd_close_take`) and is released from a copy, so that the close takes the
 * table's lock once. An epoll_wait holds only its set's descriptor, since a
 * registration polls through its own copy of the descriptor it was made of
 * (io/epoll.c), as Linux's epoll takes no reference to what it watches. Runs
 * without the big lock but where a step needs it. 0, -EBADF, or the error of
 * the file's flush, with the descriptor closed all the same, as Linux's close
 * returns `filp_flush`'s.
 */
static int32_t close_fd(int fd)
{
    fd_table_t *table = current_proc->fds;
    fd_entry_t *e, taken;
    int rc = fd_close_take(table, fd, fd_leaves_first, &taken, &e), flushed = 0;

    if (rc >= 0) {
        flushed = fd_close_locks(e, 1);
    }
    if (rc == 2) {
        fd_release_objects(e);
    } else if (rc == 1) {
        fd_teardown(table, fd, e);
    }
    return rc < 0 ? rc : flushed;
}

/**
 * Release the entries dup2 replaced that the calling thread keeps and no
 * other call does (`fd_gone_claim`), each with every backing it held
 * (`fd_teardown`); may sleep.
 */
static void fd_gone_release(void)
{
    fd_table_t *table;
    fd_entry_t *e;
    int fd;

    while ((fd = fd_gone_claim(&table, &e)) >= 0) {
        fd_teardown(table, fd, e);
    }
}

/**
 * An entry whose release another thread has begun (FD_FLAG_RELEASING) is
 * left to it: two threads whose calls end while one of them sleeps in a
 * release would otherwise both find the entry closing and held by nobody,
 * and release it twice. `fd_holds_claim` lets go of the holds in order,
 * under the table's lock, and marks each slot it gives back for release.
 */
void fd_holds_release(void)
{
    fd_entry_t *e;
    int fd = 0;

    while ((fd = fd_holds_claim(fd, &e)) >= 0) {
        fd_teardown(current_proc->fds, fd, e);
        fd++;
    }
    fd_gone_release();
}

#define CLOSE_RANGE_UNSHARE 0x2u
#define CLOSE_RANGE_CLOEXEC 0x4u

/**
 * close_range takes first, last and flags. Closes each open descriptor from
 * `first` to `last`, or with CLOSE_RANGE_CLOEXEC marks each close-on-exec
 * instead; CLOSE_RANGE_UNSHARE first gives a caller that shares its table a
 * copy of its own. A number past the table is no descriptor. 0, or -EINVAL for
 * a flag it does not take or `first` past `last`, or -ENOMEM.
 */
long sys_close_range(isr_params_t *params)
{
    uint32_t first = (uint32_t)SC_ARG(params, 0);
    uint32_t last = (uint32_t)SC_ARG(params, 1);
    uint32_t flags = (uint32_t)SC_ARG(params, 2);
    uint32_t fd;

    if ((flags & ~(CLOSE_RANGE_UNSHARE | CLOSE_RANGE_CLOEXEC)) != 0 || first > last) {
        return -EINVAL;
    }
    if ((flags & CLOSE_RANGE_UNSHARE) && proc_files_unshare() != 0) {
        return -ENOMEM;
    }
    for (fd = first; fd <= last && fd < (uint32_t)fd_table_cap(current_proc->fds); fd++) {
        fd_entry_t *e = fd_get(current_proc->fds, (int)fd);

        if (e && (flags & CLOSE_RANGE_CLOEXEC)) {
            fd_set_flags(current_proc->fds, e, 0, FD_FLAG_CLOEXEC);
        } else if (e) {
            (void)close_fd((int)fd);
        }
    }
    return 0;
}

/** close(2) takes fd. Returns 0, -EBADF, or the error of the file's flush,
 * the descriptor closed all the same (`close_fd`). Closing 0, 1 or 2 is
 * legal; a shell or daemon closes one and opens again onto the freed
 * (lowest) number to redirect it. */
long sys_close(isr_params_t *params)
{
    if (!current_proc) {
        return -ESRCH;
    }
    return close_fd((int)SC_ARG(params, 0));
}

/**
 * Flush what the descriptor `e`, which the caller holds and has checked, is
 * open on, by `sync_op`, as `sync_fd` says: a file or directory of a mount
 * through its type, with the pages shared mappings of the file hold written
 * back first, and anything else by writing back the whole cache. Returns 0,
 * -EIO, the type's error, a write-back error of the file system recorded since
 * the description's last sync looked, which `sync_op` reports once to each
 * description (`vfs_fsync`), or a failed write-back of the file's mapped pages
 * recorded in the file's own error sequence since the description last looked
 * (`vfs_ino_err_check`), whose cursor moves past it whatever the answer, so
 * that a later pass that wrote the pages does not erase it and the description
 * is not told it twice. The type's EIO comes before the mapped pages' error
 * only when that error is the EROFS a mount that a failed write or a halt
 * turned read-only gives them, as Linux reports a failed writeback; any other
 * error of the pages, such as an ENOSPC of a page written into a hole, comes
 * first.
 */
static long sync_entry(fd_entry_t *e,
                       int (*sync_op)(struct vfs_mount *mnt, void *handle, uint32_t *seen))
{
    if (e->ofd && e->ofd->vmnt) {
        int32_t mapped, rc, kept;

        mapped = filemap_sync_file(e->ofd);
        rc = sync_op(e->ofd->vmnt, e->ofd->fhandle, &e->ofd->wb_seen);
        kept = vfs_ino_err_check(e->ofd->vmnt, e->ofd->ino, &e->ofd->ino_seen);
        if (mapped == 0) {
            mapped = rc != 0 ? rc : kept;
        } else if (mapped == -EROFS && rc == -EIO) {
            mapped = rc; /* the file's EIO over the mapping's EROFS, as Linux */
        }
        return mapped;
    }
    return pc_sync_wait() != 0 ? -EIO : 0;
}

/**
 * The body of fsync(2) and fdatasync(2), whose argument is fd.
 *
 * Any open descriptor but an O_PATH one is accepted, whatever its type. A
 * descriptor of a file or directory of a mount, the KRFFS root among them,
 * writes back the pages shared mappings of the file hold
 * (`filemap_sync_file`) and goes to the type by `sync_op`. Any other writes
 * back every dirty page of the disk-backed window (`pc_sync_wait`):
 * the whole cache and not one file's pages, which does more than the call
 * asks. When KRFFS is the RAM module the cache is empty, so that flush does
 * nothing and the call only checks the descriptor. Returns 0, -EBADF for a
 * bad descriptor, -EIO when a write-back fails, or the type's error. Dropbear
 * writes its host key with the open/write/fsync/rename idiom and treats an
 * fsync error as fatal, so the error must reach the program.
 *
 * The call holds the big lock unless the descriptor names a file
 * `file_vfs_writes_unlocked` admits, whose type syncs it with no lock of the
 * file's, as Linux's ext2_fsync takes no inode lock (fs/ext2/file.c:153-163
 * in 6.12), and takes the big lock where it still needs it.
 */
static long sync_fd(isr_params_t *params,
                    int (*sync_op)(struct vfs_mount *mnt, void *handle, uint32_t *seen))
{
    fd_entry_t *e;
    long rc;
    int big;

    if (!current_proc) {
        return -ESRCH;
    }
    big = fd_change_lock((int)SC_ARG(params, 0));
    e = fd_get(current_proc->fds, (int)SC_ARG(params, 0));
    rc = !e || (e->flags & FD_FLAG_PATH) ? -EBADF : sync_entry(e, sync_op);
    big_give(big);
    return rc;
}

/** Flush a file and its attributes to stable storage (fsync(2)), by the
 * type's fsync (`vfs_fsync`). Returns as `sync_fd` does. */
long sys_fsync(isr_params_t *params)
{
    return sync_fd(params, vfs_fsync);
}

/** Flush a file's data to stable storage (fdatasync(2)), by the type's
 * fdatasync (`vfs_fdatasync`). Returns as `sync_fd` does. */
long sys_fdatasync(isr_params_t *params)
{
    return sync_fd(params, vfs_fdatasync);
}

/* The release count is read before each pass, so that a pin let go while
 * the pass slept in a write ends the wait at once; the pass's own writes
 * count no release, since it marks no pin of its own. A failed write is kept
 * across the passes, since a later pass may write the page and answer 0. */
int pc_sync_wait(void)
{
    int rc, failed = 0;
    uint32_t seen;

    for (;;) {
        seen = pc_releases();
        rc = pc_sync();
        failed |= rc & PC_SYNC_FAILED;
        if (!(rc & PC_SYNC_BUSY)) {
            return failed;
        }
        pc_wait_release(seen);
    }
}

/** The body of sync(2), and of syncfs(2) of a file of `asked`: what
 * `vfs_sync_all` answers for that mount, 0 for NULL. */
static int sync_all(const struct vfs_mount *asked)
{
    int rc;

    filemap_sync_all();
    rc = vfs_sync_all(asked);
    (void)pc_sync_wait();
    return rc;
}

/**
 * Flush all buffered file-system writes to stable storage (sync(2)).
 *
 * Takes no argument. The pages shared mappings hold are written back
 * (`filemap_sync_all`), every active mount's `sync` runs and the buffer
 * cache writes its dirty buffers (`vfs_sync_all`), then every dirty page of
 * the disk-backed window goes back via `pc_sync_wait`, which waits for the
 * writes in flight (and does nothing when KRFFS is the RAM module). A mount
 * whose unmount writes is waited for, and written here if it stays. Like
 * Linux's sync(2), it returns 0 even if a write-back failed; a page whose
 * write failed stays dirty for a later call, a failed flush of the disk's
 * cache is made again by the next sync, and a mount whose device failed a
 * write is read-only from then on.
 */
long sys_sync(isr_params_t *params)
{
    (void)params;
    (void)sync_all(NULL);
    return 0;
}

/**
 * Flush the file system a descriptor is on (syncfs).
 *
 * Its argument is fd. The kernel keeps no list of a mount's own dirty buffers,
 * so this writes back everything, as sync(2) does; GNU `sync -f` and
 * BusyBox's `sync -f` call it. A descriptor of a file of a mount then
 * answers a write-back error its file system recorded since the
 * description's last syncfs looked, once, as Linux's syncfs reports the
 * superblock's `s_wb_err` (fs/sync.c:166, `vfs_syncfs_error`), or the error
 * of the file system's own sync on one with no device, a FUSE daemon's say;
 * any other answers 0. -EBADF for a descriptor that is not open or was
 * opened with O_PATH, as on Linux.
 */
long sys_syncfs(isr_params_t *params)
{
    struct vfs_mount *mnt;
    fd_entry_t *e;
    int rc, seen;

    if (!current_proc) {
        return -ESRCH;
    }
    e = fd_get(current_proc->fds, (int)SC_ARG(params, 0));
    if (!e || (e->flags & FD_FLAG_PATH)) {
        return -EBADF;
    }
    mnt = e->ofd ? e->ofd->vmnt : NULL;
    rc = sync_all(mnt);
    seen = mnt ? vfs_syncfs_error(mnt, &e->ofd->sb_seen) : 0;
    return rc ? rc : seen;
}

/** The description by which the file page cache reads and keeps the file of
 * `ofd`, and which has the readahead of its reads: that of the file behind an
 * overlay's (`overlay_behind`), as Linux's `ovl_read_iter` reads through its
 * backing file, and `ofd` itself on any other type. */
static struct open_file *file_cached(struct open_file *ofd)
{
    const struct fd_entry *behind = ofd->vmnt ? overlay_behind(ofd->vmnt, ofd->fhandle) : NULL;

    return behind ? behind->ofd : ofd;
}

/* The advice of posix_fadvise(2), as x86 numbers it. */
#define POSIX_FADV_NORMAL_     0u
#define POSIX_FADV_RANDOM_     1u
#define POSIX_FADV_SEQUENTIAL_ 2u
#define POSIX_FADV_WILLNEED_   3u
#define POSIX_FADV_DONTNEED_   4u
#define POSIX_FADV_NOREUSE_    5u

long ksys_readahead(int fd, uint64_t offset, uint64_t count)
{
    fd_entry_t *e;

    if (!current_proc) {
        return -ESRCH;
    }
    e = fd_get(current_proc->fds, fd);
    if (!e || (e->flags & FD_FLAG_PATH) || !(e->flags & FD_FLAG_READ)) {
        return -EBADF;
    }
    if (e->type != FD_TYPE_FILE) {
        return -EINVAL;
    }
    return ksys_fadvise64(fd, (long long)offset, (long long)count, POSIX_FADV_WILLNEED_);
}

/**
 * readahead(2) as x86-64 has it: the descriptor, the offset and the count,
 * one register each. i386's form, which splits the offset, is in
 * arch/i686/sys_ia32.c.
 */
long sys_readahead(isr_params_t *params)
{
    return ksys_readahead((int)SC_ARG(params, 0), (uint64_t)SC_ARG(params, 1),
                          (uint64_t)SC_ARG(params, 2));
}

/**
 * The advice a description keeps sets its readahead (`ofd->ra`), as Linux's
 * `generic_fadvise` sets `f_ra.ra_pages` and FMODE_RANDOM (mm/fadvise.c:
 * 76-98): POSIX_FADV_NORMAL the default window and no RANDOM, RANDOM a read
 * of what is asked alone, and SEQUENTIAL twice the default window and no
 * RANDOM. WILLNEED queues the range's reads and DONTNEED drops its pages
 * from the file page cache (`filecache_willneed`, `filecache_dontneed`);
 * NOREUSE changes nothing, as on Linux, whose flag only its page ageing
 * reads. A file of an overlay passes its advice to the file behind it
 * (`file_cached`), as Linux's `ovl_fadvise` does.
 */
long ksys_fadvise64(int fd, long long offset, long long len, uint32_t advice)
{
    fd_entry_t *e;
    struct open_file *ofd;

    if (!current_proc) {
        return -ESRCH;
    }
    e = fd_get(current_proc->fds, fd);
    if (!e || (e->flags & FD_FLAG_PATH)) {
        return -EBADF;
    }
    if (e->type == FD_TYPE_PIPE) {
        return -ESPIPE;
    }
    if (len < 0 || advice > POSIX_FADV_NOREUSE_) {
        return -EINVAL;
    }
    ofd = e->ofd ? file_cached(e->ofd) : NULL;
    if (!ofd) {
        return 0;
    }
    switch (advice) {
    case POSIX_FADV_NORMAL_:
        ofd->ra.ra_pages = 0;
        ofd->ra.random = 0;
        break;
    case POSIX_FADV_RANDOM_:
        ofd->ra.random = 1;
        break;
    case POSIX_FADV_SEQUENTIAL_:
        ofd->ra.ra_pages = 2u * FILE_RA_PAGES;
        ofd->ra.random = 0;
        break;
    case POSIX_FADV_WILLNEED_:
        filecache_willneed(ofd, (uint64_t)offset, (uint64_t)len);
        break;
    case POSIX_FADV_DONTNEED_:
        filecache_dontneed(ofd, (uint64_t)offset, (uint64_t)len);
        break;
    default:
        break;
    }
    return 0;
}

/**
 * fadvise64(2) as a 64-bit architecture has it: the descriptor, the offset,
 * the length and the advice, one register each. i386's two forms, which
 * split the offset and the length, are in arch/i686/sys_ia32.c.
 */
long sys_fadvise64(isr_params_t *params)
{
    return ksys_fadvise64((int)SC_ARG(params, 0), SC_SIGNED(params, 1), SC_SIGNED(params, 2),
                          (uint32_t)SC_ARG(params, 3));
}

/* The requests of chattr(1) and lsattr(1): _IOR and _IOW of 'f', and _IOR
   of 'v', each of a long, whose size is in the number: 0x80046601 on i686
   and 0x80086601 on x86-64. The argument is an int all the same, as Linux
   reads it. */
#define FS_IOC_LONG       ((uint32_t)sizeof(long) << 16)
#define FS_IOC_GETFLAGS   (0x80006601u | FS_IOC_LONG)
#define FS_IOC_SETFLAGS   (0x40006602u | FS_IOC_LONG)
#define FS_IOC_GETVERSION (0x80007601u | FS_IOC_LONG)

int32_t fs_flags_ioctl(fd_entry_t *entry, uint32_t request, uintptr_t arg, int *handled)
{
    struct vfs_stat st;
    uint32_t want;
    int rc;

    *handled = 0;
    if ((request != FS_IOC_GETFLAGS && request != FS_IOC_SETFLAGS &&
         request != FS_IOC_GETVERSION) ||
        (entry->type != FD_TYPE_FILE && entry->type != FD_TYPE_DIR) || !entry->ofd ||
        !entry->ofd->vmnt || mnt_is_root(entry->ofd->vmnt)) {
        return 0;
    }
    rc = vfs_getattr(entry->ofd->vmnt, entry->ofd->vnode, &st);
    if (rc != 0 || !st.flags_known || (request == FS_IOC_GETVERSION && !st.generation_known)) {
        return 0;
    }
    *handled = 1;
    if (request != FS_IOC_SETFLAGS) {
        want = request == FS_IOC_GETFLAGS ? st.flags : st.generation;
        return copy_to_user((void __user *)arg, &want, sizeof(want)) ? -EFAULT : 0;
    }
    if (copy_from_user(&want, (const void __user *)arg, sizeof(want)) != 0) {
        return -EFAULT;
    }
    if (!proc_capable(current_proc, CAP_FOWNER) && current_fsuid() != st.uid) {
        return -EPERM;
    }
    if (((want ^ st.flags) & (VFS_FL_IMMUTABLE | VFS_FL_APPEND)) &&
        !proc_capable(current_proc, CAP_LINUX_IMMUTABLE)) {
        return -EPERM;
    }
    st.flags = want;
    return vfs_setattr(entry->ofd->vmnt, entry->ofd->vnode, VFS_SET_FLAGS, &st);
}

/* The requests of cp --reflink and of other programs that share a file's
   extents: _IOW of 0x94, 9, an int, and 13, struct file_clone_range, whose
   first member is the source descriptor as a 64-bit integer. */
#define FICLONE      0x40049409u
#define FICLONERANGE 0x4020940Du

static int32_t copy_regular(fd_entry_t *e);

/** What stands for the file system of what `e` is open on, as Linux's
 * superblock does in the clone checks: a file's or a directory's mount's
 * base, and otherwise its operations, which two pipes share. */
static const void *clone_fs(const fd_entry_t *e)
{
    if ((e->type == FD_TYPE_FILE || e->type == FD_TYPE_DIR) && !e->ops && e->ofd && e->ofd->vmnt) {
        return vfs_mount_base(e->ofd->vmnt);
    }
    return e->ops;
}

int fs_clone_request(uint32_t request)
{
    return request == FICLONE || request == FICLONERANGE;
}

int fs_ioctl_none(const fd_entry_t *entry, uint32_t request)
{
    int plain = entry->type == FD_TYPE_PROC || entry->type == FD_TYPE_SYNTH_DIR ||
                (!entry->ops && (entry->type == FD_TYPE_FILE || entry->type == FD_TYPE_DIR));

    return plain && request != FS_IOC_GETFLAGS && request != FS_IOC_SETFLAGS &&
           request != FS_IOC_GETVERSION && !fs_clone_request(request);
}

int32_t fs_clone_ioctl(fd_entry_t *entry, uint32_t request, uintptr_t arg, int *handled)
{
    fd_entry_t *src;
    long long srcfd;
    int32_t rc;

    *handled = request == FICLONE || request == FICLONERANGE;
    if (!*handled) {
        return 0;
    }
    if (request == FICLONE) {
        srcfd = (int)arg;
    } else if (copy_from_user(&srcfd, (const void __user *)arg, sizeof(srcfd)) != 0) {
        return -EFAULT;
    }
    src = srcfd < 0 || srcfd > 0x7FFFFFFF ? NULL : fd_get(current_proc->fds, (int)srcfd);
    if (!src) {
        return -EBADF;
    }
    if (clone_fs(src) != clone_fs(entry)) {
        return -EXDEV;
    }
    rc = copy_regular(src);
    if (rc == 0) {
        rc = copy_regular(entry);
    }
    if (rc != 0) {
        return rc;
    }
    if (!(src->flags & FD_FLAG_READ) || !(entry->flags & FD_FLAG_WRITE) ||
        (entry->ofd->status_flags & OFD_APPEND)) {
        return -EBADF;
    }
    return -EOPNOTSUPP;
}

#define XATTR_FOLLOW 0 /* a path, a final symbolic link followed */
#define XATTR_LINK   1 /* a path, the link itself */
#define XATTR_FD     2 /* a descriptor */

/* Private user-copy state for one attribute call. */
struct xattr_args {
    struct vfs_xattr attr;
    char name[256];    /* Linux's full name limit, with its NUL */
    void __user *user; /* the caller's value or list buffer */
};

/** The node of the file description of `e`, a held copy of a descriptor, for an
 * attribute call; the copy's hold keeps the node too. The caller decides
 * whether an O_PATH descriptor is accepted. Returns 1 for a description with no
 * node, or the result of entering its mount, which the caller leaves. */
static int xattr_fd_ref(const fd_entry_t *e, struct vfs_ref *ref)
{
    const struct open_file *ofd = e->ofd;
    int rc;

    if (!ofd)
        return 1;
    ref->mnt = ofd->vmnt ? ofd->vmnt : ofd->synth_mnt;
    if (!ref->mnt || (!ofd->vmnt && ref->mnt->type != &vfs_devfs_type))
        return 1;
    rc = vfs_enter_held(ref->mnt);
    if (rc == 0)
        ref->node = ofd->vmnt ? ofd->vnode : ofd->synth_node;
    return rc;
}

/** Copy a call's arguments into the kernel before its path is walked, as
 * Linux's `path_setxattrat` and `path_getxattrat` do (fs/xattr.c in 6.18):
 * SET's flags, the name, SET's value, and where the others' answer goes, whose
 * buffer `xattr_room` makes. The caller zeroes `a`, sets its operation, and
 * frees attr.value on every return. Empty SET values still have a non-NULL
 * kernel buffer. */
static int xattr_args(isr_params_t *params, struct xattr_args *a)
{
    struct vfs_xattr *arg = &a->attr;
    uintptr_t size;
    int rc;

    if (arg->op == VFS_XATTR_SET) {
        arg->flags = (int)SC_ARG(params, 4);
        if (arg->flags & ~3)
            return -EINVAL;
    }
    if (arg->op != VFS_XATTR_LIST) {
        rc = strncpy_from_user(a->name, (const char __user *)SC_ARG(params, 1), sizeof(a->name));
        if (rc < 0)
            return rc == -ENAMETOOLONG ? -ERANGE : rc;
        if (!rc)
            return -ERANGE;
        arg->name = a->name;
    }
    if (arg->op == VFS_XATTR_REMOVE)
        return 0;
    a->user = (void __user *)(arg->op == VFS_XATTR_LIST ? SC_ARG(params, 1) : SC_ARG(params, 2));
    size = arg->op == VFS_XATTR_LIST ? SC_ARG(params, 2) : SC_ARG(params, 3);
    if (size > 65536 && arg->op == VFS_XATTR_SET)
        return -E2BIG;
    arg->size = size > 65536 ? 65536 : (uint32_t)size;
    if (arg->op != VFS_XATTR_SET)
        return 0;
    arg->value = kmalloc(arg->size ? arg->size : 1);
    if (!arg->value)
        return -ENOMEM;
    return arg->size && copy_from_user(arg->value, a->user, arg->size) ? -EFAULT : 0;
}

/** Make the kernel's buffer for the answer of a GET or a LIST, once however
 * often the call walks: 0 or -ENOMEM. */
static int xattr_room(struct xattr_args *a)
{
    if (!a->attr.value)
        a->attr.value = kmalloc(a->attr.size ? a->attr.size : 1);
    return a->attr.value ? 0 : -ENOMEM;
}

/** Whether the attribute name `name` begins with `prefix`. */
static int xattr_prefix(const char *name, const char *prefix)
{
    while (*prefix && *name == *prefix) {
        name++;
        prefix++;
    }
    return *prefix == '\0';
}

/**
 * Check access to an attribute, for a change under the inode lock, as Linux's
 * xattr_permission and the capability module's cap_inode_setxattr and
 * cap_inode_removexattr do. The security namespace is read by anyone, and
 * changed only by a privileged caller, CAP_SYS_ADMIN's, or for a file's
 * capabilities CAP_SETFCAP's in the first user namespace, which must give
 * them in Linux's form (`filecap_check`), as is the trusted
 * namespace, which is read by such a caller alone and is -ENODATA to any
 * other; the system namespace is left to the type. Only regular files and
 * directories take user values, and a sticky directory permits its owner or
 * a privileged caller to change them; a user value and a name of no
 * namespace need the file's read or write permission.
 */
static int xattr_access(const struct vfs_ref *ref, const struct vfs_xattr *arg)
{
    int write = arg->op >= VFS_XATTR_SET;
    struct vfs_stat st;
    int rc;

    if (arg->op == VFS_XATTR_LIST || xattr_prefix(arg->name, "system."))
        return 0;
    if (write && filecap_named(arg->name)) {
        if (current_proc->cred->userns || !cap_holds(current_proc, CAP_SETFCAP))
            return -EPERM;
        return arg->op == VFS_XATTR_SET ? filecap_check(arg->value, arg->size) : 0;
    }
    if (xattr_prefix(arg->name, "security."))
        return write && !cred_privileged() ? -EPERM : 0;
    if (xattr_prefix(arg->name, "trusted."))
        return cred_privileged() ? 0 : write ? -EPERM : -ENODATA;
    if (xattr_prefix(arg->name, "user.")) {
        rc = vfs_getattr(ref->mnt, ref->node, &st);
        if (rc)
            return rc;
        if ((st.mode & 0170000u) != 0100000u && (st.mode & 0170000u) != 0040000u)
            return write ? -EPERM : -ENODATA;
        if (write && (st.mode & 01000u) && (st.mode & 0170000u) == 0040000u &&
            current_fsuid() != st.uid && !proc_capable(current_proc, CAP_FOWNER))
            return -EPERM;
    }
    return cred_access_ref(ref, write ? CRED_W : CRED_R, 0);
}

/** The answer of an attribute call on an object that keeps none: an empty LIST,
 * and -EOPNOTSUPP for any other. */
static int xattr_none(const struct xattr_args *a)
{
    return a->attr.op == VFS_XATTR_LIST ? 0 : -EOPNOTSUPP;
}

/**
 * SET or REMOVE of the attribute `arg` of the held file `ref`, which the walk
 * of stamp `st` found: as a writer of the mount (`fd_mount_write_begin`), so
 * that no remount makes it read-only meanwhile, and under the file's own lock,
 * where the walk's stamp and the access are checked, as Linux's
 * `filename_setxattr` takes `mnt_want_write` and `vfs_setxattr` the inode's
 * lock. 0, a negative errno, or CALL_AGAIN with nothing changed
 * (`walk_handoff`).
 */
static int xattr_change(const struct vfs_ref *ref, const struct vfs_stamp *st,
                        struct vfs_xattr *arg)
{
    int rc = fd_mount_write_begin(ref->mnt);

    if (rc != 0)
        return rc;
    vfs_node_lock(ref);
    rc = walk_handoff(st);
    if (rc == 0)
        rc = xattr_access(ref, arg);
    if (rc == 0)
        rc = vfs_xattr(ref->mnt, ref->node, arg);
    vfs_node_unlock(ref);
    fd_mount_write_end(ref->mnt);
    return rc;
}

/**
 * The attribute call `a` on the held node `ref`, which a walk of stamp `st`
 * found, or a descriptor with a stamp of nothing. A GET and a LIST take no lock
 * of the file, as Linux's `vfs_getxattr` and `vfs_listxattr` take none: its
 * type keeps what they read (`vfs_xattr`). The call's answer, or CALL_AGAIN as
 * `xattr_change` gives it.
 */
static int xattr_on(const struct vfs_ref *ref, const struct vfs_stamp *st, struct xattr_args *a)
{
    struct vfs_xattr *arg = &a->attr;
    int rc;

    if (!ref->mnt->type->ops->xattr)
        return xattr_none(a);
    if (arg->op >= VFS_XATTR_SET)
        return xattr_change(ref, st, arg);
    rc = xattr_room(a);
    if (rc == 0)
        rc = xattr_access(ref, arg);
    if (rc == 0)
        rc = vfs_xattr(ref->mnt, ref->node, arg);
    return rc > 0 && arg->size && copy_to_user(a->user, arg->value, (uint32_t)rc) ? -EFAULT : rc;
}

/** `xattr_on` of the object the descriptor `e` is open on, a copy that holds it
 * (`fd_peek_hold`) and is given back here. */
static int xattr_on_fd(fd_entry_t *e, const struct vfs_stamp *st, struct xattr_args *a)
{
    struct vfs_ref ref = {NULL, NULL};
    int rc = xattr_fd_ref(e, &ref);

    if (rc == 0) {
        rc = xattr_on(&ref, st, a);
        vfs_leave(ref.mnt);
    } else if (rc == 1) {
        rc = xattr_none(a);
    }
    fd_peek_drop(e);
    return rc;
}

/** `xattr_on` of what a walk of stamp `st` found in `ref`, which keeps its
 * hold. A link of /proc/PID/fd, followed as `how` says, leads to its open file,
 * a device udev opened with O_PATH among them. */
static int xattr_found(const struct vfs_ref *ref, int how, const struct vfs_stamp *st,
                       struct xattr_args *a)
{
    const struct vpath *vp = how == XATTR_FOLLOW ? vfs_synth_vpath(ref->mnt, ref->node) : NULL;
    fd_entry_t src;
    int rc;

    if (!vp || vp->kind != VNODE_PROC_FD_LINK)
        return xattr_on(ref, st, a);
    rc = proc_fd_entry(vp, &src);
    return rc != 0 ? rc : xattr_on_fd(&src, st, a);
}

/** The attribute call `a` on the file at `raw`, copied once from the caller,
 * whose walk takes no big lock (`file_walk`), walking again while changes on
 * its path come between its walk and its change: its answer, or CALL_LOCKED
 * with nothing done, for `xattr_locked`. */
static int xattr_unlocked(const char *raw, int how, struct xattr_args *a)
{
    struct file_walk w;
    int rc = CALL_AGAIN, tries;

    for (tries = 0; rc == CALL_AGAIN && tries < NAME_TRIES; tries++) {
        rc = file_walk(AT_FDCWD, raw, how == XATTR_FOLLOW, VFS_WALK_TABLES, &w);
        if (rc == 0) {
            if (a->attr.op >= VFS_XATTR_SET)
                walk_gate(WALK_GATE_HANDOFF);
            rc = xattr_found(&w.ref, how, &w.st, a);
            vfs_cached_release(&w.ref);
        }
    }
    return rc == CALL_AGAIN ? CALL_LOCKED : rc;
}

/** `xattr_unlocked` for a path it leaves, which this walks in the ordinary way,
 * under the big lock while a KRFFS is mounted (`vfs_names_lock`). */
static int xattr_locked(const char *raw, int how, struct xattr_args *a)
{
    const void *keeps = vfs_walk_keeps_mark();
    int held = vfs_names_lock();
    struct vfs_stamp st;
    struct vfs_ref ref;
    char *path;
    int dir, rc;

    do {
        vfs_walk_keeps_back(keeps);
        rc = path_from_text_dir(AT_FDCWD, raw, &path, &dir);
        if (rc != 0)
            break;
        rc = resolve_named(path_name(path), how == XATTR_LINK ? VFS_WALK_NOFOLLOW : 0, dir, &ref);
        path_buf_put(path);
        if (rc == 0) {
            vfs_stamp_init(&st, 0, 0);
            if (a->attr.op >= VFS_XATTR_SET)
                walk_taken(&st, ref.mnt);
            rc = xattr_found(&ref, how, &st, a);
            vfs_ref_release(&ref);
        }
    } while (rc == CALL_AGAIN);
    vfs_names_unlock(held);
    return rc;
}

/**
 * An attribute call: `op` on the file its path names, or its descriptor, by
 * `how`. The arguments are copied first, then the path is walked without the
 * big lock, which only a path to a KRFFS needs; the rest runs under the locks
 * of `xattr_change` and of the type. The answer of the operation, or a negative
 * errno of the arguments or the path.
 */
static int32_t xattr_call(isr_params_t *params, int how, int op)
{
    struct vfs_stamp none;
    struct xattr_args a;
    fd_entry_t src;
    char *raw;
    int rc;

    if (!current_proc)
        return -ESRCH;
    k_memset(&a, 0, sizeof(a));
    a.attr.op = op;
    rc = xattr_args(params, &a);
    if (rc == 0 && how == XATTR_FD) {
        vfs_stamp_init(&none, 0, 0);
        if (fd_peek_hold(current_proc, (int)SC_ARG(params, 0), &src) != 0) {
            rc = -EBADF;
        } else if (src.flags & FD_FLAG_PATH) {
            fd_peek_drop(&src);
            rc = -EBADF;
        } else {
            rc = xattr_on_fd(&src, &none, &a);
        }
    } else if (rc == 0) {
        rc = user_text((const char __user *)SC_ARG(params, 0), &raw);
        if (rc == 0) {
            rc = raw ? CALL_LOCKED : -EFAULT;
            if (raw && !bkl_held())
                rc = xattr_unlocked(raw, how, &a);
            if (rc == CALL_LOCKED)
                rc = xattr_locked(raw, how, &a);
            path_buf_put(raw);
        }
    }
    kfree(a.attr.value);
    return rc;
}

/** Linux's setxattr, dispatched through the VFS attribute operation. */
long sys_setxattr(isr_params_t *params)
{
    return xattr_call(params, XATTR_FOLLOW, VFS_XATTR_SET);
}

/** Linux's lsetxattr, dispatched through the VFS attribute operation. */
long sys_lsetxattr(isr_params_t *params)
{
    return xattr_call(params, XATTR_LINK, VFS_XATTR_SET);
}

/** Linux's fsetxattr, dispatched through the VFS attribute operation. */
long sys_fsetxattr(isr_params_t *params)
{
    return xattr_call(params, XATTR_FD, VFS_XATTR_SET);
}

/** Linux's getxattr, dispatched through the VFS attribute operation. */
long sys_getxattr(isr_params_t *params)
{
    return xattr_call(params, XATTR_FOLLOW, VFS_XATTR_GET);
}

/** Linux's lgetxattr, dispatched through the VFS attribute operation. */
long sys_lgetxattr(isr_params_t *params)
{
    return xattr_call(params, XATTR_LINK, VFS_XATTR_GET);
}

/** Linux's fgetxattr, dispatched through the VFS attribute operation. */
long sys_fgetxattr(isr_params_t *params)
{
    return xattr_call(params, XATTR_FD, VFS_XATTR_GET);
}

/** Linux's listxattr, dispatched through the VFS attribute operation. */
long sys_listxattr(isr_params_t *params)
{
    return xattr_call(params, XATTR_FOLLOW, VFS_XATTR_LIST);
}

/** Linux's llistxattr, dispatched through the VFS attribute operation. */
long sys_llistxattr(isr_params_t *params)
{
    return xattr_call(params, XATTR_LINK, VFS_XATTR_LIST);
}

/** Linux's flistxattr, dispatched through the VFS attribute operation. */
long sys_flistxattr(isr_params_t *params)
{
    return xattr_call(params, XATTR_FD, VFS_XATTR_LIST);
}

/** Linux's removexattr, dispatched through the VFS attribute operation. */
long sys_removexattr(isr_params_t *params)
{
    return xattr_call(params, XATTR_FOLLOW, VFS_XATTR_REMOVE);
}

/** Linux's lremovexattr, dispatched through the VFS attribute operation. */
long sys_lremovexattr(isr_params_t *params)
{
    return xattr_call(params, XATTR_LINK, VFS_XATTR_REMOVE);
}

/** Linux's fremovexattr, dispatched through the VFS attribute operation. */
long sys_fremovexattr(isr_params_t *params)
{
    return xattr_call(params, XATTR_FD, VFS_XATTR_REMOVE);
}

/**
 * Add a seek displacement to a file offset without overflowing.
 *
 * The sum of an offset and a displacement can leave the range of the type
 * for offsets a caller may legally ask about, and signed overflow has no
 * value in C to check afterwards, so the bound is tested first and the
 * arithmetic done unsigned.
 *
 * @return 0, `-EINVAL` when the result would be negative, or
 * `-EOVERFLOW` when it would pass the largest offset a file can have.
 */
static int seek_add(uint64_t base, long long off, long long *out)
{
    const uint64_t max = 0x7FFFFFFFFFFFFFFFull;

    if (base > max) {
        return -EOVERFLOW;
    }
    if (off >= 0) {
        if ((uint64_t)off > max - base) {
            return -EOVERFLOW;
        }
        *out = (long long)(base + (uint64_t)off);
        return 0;
    }
    {
        uint64_t back = (uint64_t)(-(off + 1)) + 1;

        if (back > base) {
            return -EINVAL;
        }
        *out = (long long)(base - back);
    }
    return 0;
}

/** Seek the raw disk window `entry` is open on, under the description's
 * lock, so after any transfer using its offset completes. Returns the new
 * offset, or -ENXIO for a descriptor that is no raw window, -EOVERFLOW for
 * an offset past `limit`, the largest lseek(2) returns, or the error of
 * `raw_seek_resolve`. */
static long raw_lseek(fd_entry_t *entry, long long offset, int whence, uint64_t limit)
{
    uint64_t resolved, raw_size;
    int32_t rc;

    fd_ofd_lock(entry->ofd);
    if (!devfs_fd_raw_size(entry, &raw_size)) {
        fd_ofd_unlock(entry->ofd);
        return -ENXIO;
    }
    rc = raw_seek_resolve(entry->ofd->raw_offset, raw_size, (long long)offset, whence, &resolved);
    if (rc == 0 && resolved > limit) {
        rc = -EOVERFLOW;
    }
    if (rc == 0) {
        entry->ofd->raw_offset = resolved;
    }
    fd_ofd_unlock(entry->ofd);
    return rc != 0 ? rc : (long)resolved;
}

/** Whether `entry` is a directory or a /proc file, which `seek_listing`
 * seeks. */
static int seeks_listing(const fd_entry_t *entry)
{
    return entry->type == FD_TYPE_DIR || entry->type == FD_TYPE_SYNTH_DIR ||
           entry->type == FD_TYPE_PROC;
}

/**
 * Whether `target` is a place in the listing of the directory of a file
 * system that `entry` is open on: 0, the description's own cursor, or a
 * cursor the type's `readdir` gives after one of its entries, which
 * getdents64 reports as that entry's d_off. The listing is read from its
 * start to find it, since a cursor is the type's own and a type need not
 * read from a place it did not give. Returns 0, -EINVAL for any other place,
 * or the error reading the listing gave.
 */
static int dir_cursor_valid(fd_entry_t *entry, uint32_t target)
{
    struct vfs_dirent de;
    uint32_t cursor = 0;
    int got;

    if (target == 0 || target == entry->ofd->offset) {
        return 0;
    }
    while (cursor != target) {
        got = vfs_readdir(entry->ofd->vmnt, entry->ofd->fhandle, &cursor, &de);
        if (got <= 0) {
            return got < 0 ? got : -EINVAL;
        }
    }
    return 0;
}

/**
 * SEEK_DATA and SEEK_HOLE, `whence` 3 and 4, from `off` in a file of `size`
 * bytes, into `*at`, as Linux answers them for a file system that keeps no
 * map of its holes: the whole file is data, and its one hole is its end.
 * SEEK_DATA lands at `off` and SEEK_HOLE at the end; an `off` below 0 or at
 * or past the end is -ENXIO. Returns 0 or -ENXIO.
 */
static int seek_data_hole(uint64_t size, long long off, int whence, long long *at)
{
    if (off < 0 || (uint64_t)off >= size) {
        return -ENXIO;
    }
    *at = whence == 3 ? off : (long long)size;
    return 0;
}

/**
 * SEEK_END, SEEK_DATA or SEEK_HOLE, `whence` 2 through 4, by `off` in the
 * directory `entry` is open on, whose type's cursor is a byte
 * (`dir_seeks_bytes`), from the size its getattr gives, into `*at`. The
 * caller holds the description's lock. Returns 0, or the error of the
 * getattr or of `seek_add` or `seek_data_hole`.
 */
static int dir_seek_size(fd_entry_t *entry, long long off, int whence, long long *at)
{
    struct vfs_stat st;
    int rc = vfs_getattr(entry->ofd->vmnt, entry->ofd->vnode, &st);

    if (rc != 0) {
        return rc;
    }
    return whence == 2 ? seek_add(st.size, off, at) : seek_data_hole(st.size, off, whence, at);
}

/**
 * Mark the call's result `value`, a /proc/PID/mem position, as a result when
 * it equals -EINTR, so that the dispatcher returns it and restarts nothing,
 * as Linux, whose -EINTR is never a restart code, returns it.
 */
static void mem_result(long long value)
{
    if (value == -EINTR) {
        current_proc->restart_kind = RESTART_NONE;
    }
}

/**
 * lseek(2) and _llseek(2) on /proc/PID/mem, whose offset is an address:
 * SEEK_SET takes any offset and SEEK_CUR adds to it modulo 2^64, as Linux's
 * mem_lseek stores either in its unsigned f_pos (fs/proc/base.c), and a read
 * past the machine's addresses is then -EIO (`procfs_mem_access`). Another
 * `whence` is -EINVAL. The offset is stored under the description's lock
 * and returned in `*out`. A call whose result is 64 bits, `limit` 2^63-1,
 * returns any position, as Linux's mem_lseek forces its result to count as
 * a success; a smaller `limit`, i686's lseek, returns a position whose
 * signed value fits in 32 bits, negative ones too, and for any other the
 * position is stored and the call is -EOVERFLOW, as Linux's ksys_lseek
 * answers after the seek. A position equal to -EINTR is a result, which the
 * dispatcher must not restart (`mem_result`).
 */
static int seek_mem(fd_entry_t *entry, long long off, int whence, uint64_t limit, long long *out)
{
    uint64_t at;
    long long pos;
    int rc = 0;

    if (!entry->ofd) {
        return -EBADF;
    }
    if (whence != 0 && whence != 1) {
        return -EINVAL;
    }
    fd_ofd_lock(entry->ofd);
    at = (uint64_t)off + (whence == 1 ? entry->ofd->offset : 0);
    entry->ofd->offset = at;
    pos = (long long)at;
    if (limit < 0x7FFFFFFFFFFFFFFFull && (pos > (long long)limit || pos < -(long long)limit - 1)) {
        rc = -EOVERFLOW;
    } else {
        *out = pos;
        mem_result(pos);
    }
    fd_ofd_unlock(entry->ofd);
    return rc;
}

/**
 * lseek(2) and _llseek(2) on a directory or a /proc file: the offset
 * `whence` and `off` give, stored in the description under its lock and
 * returned in `*out`, or a negative errno with the offset unchanged. A read
 * or a write of a /proc file holds the same lock (`ops_offset_held`), so a
 * seek waits for one that sleeps.
 *
 * SEEK_SET and SEEK_CUR move the offset; SEEK_END is -EINVAL, as Linux's /proc
 * files and tmpfs directories answer, since neither has a size to seek from,
 * except on a directory of a type whose cursor is a byte (`dir_seek_size`). A
 * /proc file's offset is a byte of its text, the snapshot its open took or the
 * text a read of oom_score_adj makes, through 0xFFFFFFFF; /proc/PID/mem
 * seeks as `seek_mem` says.
 * A directory's offset is the cursor of its listing, which
 * getdents64 reports after each entry as the entry's d_off: a directory of /dev
 * or /proc takes the index of any entry through 0x7FFFFFFF; one of ext2,
 * whose cursor is a byte (`dir_seeks_bytes`), any place through the volume's
 * largest file offset (`max_bytes`), as Linux's `generic_file_llseek` gives
 * an ext2 directory through `s_maxbytes`, which its `readdir` moves to the
 * next record that starts there or after; and one of another file system
 * the places `dir_cursor_valid` finds, so rewinddir, and seekdir to a place
 * telldir gave, move it, and no such type's `readdir` is given a place it did
 * not give. Any other place is -EINVAL, and one past `limit`, the largest
 * offset the call can return, -EOVERFLOW. A directory removed by a route
 * that did not look for its descriptors is -EBADF, and one whose header
 * cannot be read -EIO (`fd_node_check`).
 */
static int seek_listing(fd_entry_t *entry, long long off, int whence, uint64_t limit,
                        long long *out)
{
    uint64_t most = entry->type == FD_TYPE_SYNTH_DIR ? 0x7FFFFFFFull : 0xFFFFFFFFull;
    long long at = off;
    int bytes, rc = 0;

    if (procfs_is_mem(entry)) {
        return seek_mem(entry, off, whence, limit, out);
    }
    if (!entry->ofd || (entry->type == FD_TYPE_DIR && !entry->ofd->vmnt)) {
        return -EBADF;
    }
    if (entry->type == FD_TYPE_DIR) {
        rc = fd_node_check(entry);
        if (rc != 0) {
            return rc;
        }
    }
    bytes = entry->type == FD_TYPE_DIR && entry->ofd->vmnt->type->dir_seeks_bytes;
    if (bytes) {
        most = vfs_mount_base(entry->ofd->vmnt)->max_bytes;
    }
    fd_ofd_lock(entry->ofd);
    if (whence == 1) {
        rc = seek_add(entry->ofd->offset, off, &at);
    } else if (bytes && whence >= 2 && whence <= 4) {
        rc = dir_seek_size(entry, off, whence, &at);
    } else if (whence != 0) {
        rc = -EINVAL;
    }
    if (rc == 0 && (at < 0 || (uint64_t)at > most)) {
        rc = -EINVAL;
    }
    if (rc == 0 && entry->type == FD_TYPE_DIR && !bytes) {
        rc = dir_cursor_valid(entry, (uint32_t)at);
    }
    if (rc == 0 && (uint64_t)at > limit) {
        rc = -EOVERFLOW;
    }
    if (rc == 0) {
        entry->ofd->offset = (uint64_t)at;
        *out = at;
    }
    fd_ofd_unlock(entry->ofd);
    return rc;
}

/**
 * lseek(2) and _llseek(2) on `/dev/bootlog`, whose offset counts from the
 * oldest byte the kernel log's ring holds: the offset `whence` and `off`
 * give, returned in `*out` and, when `store` is set, stored in the
 * description, or a negative errno with the offset unchanged. The whole
 * seek holds the description's lock, which the log's read holds across its
 * copy, so a seek through a descriptor that shares the description waits
 * for a read in progress and moves on from where the read left the offset.
 *
 * SEEK_SET, SEEK_CUR and SEEK_END take the sum by `seek_add`, so a
 * displacement cannot overflow it. A place before 0 or past 0xFFFFFFFF, the
 * last the log's offset has, is -EINVAL, a sum past what `seek_add` holds
 * among them, and one past `limit`, the largest offset the call can return,
 * -EOVERFLOW. A caller with nowhere to return the offset asks with `store`
 * clear and fails the call itself.
 */
static int seek_bootlog(fd_entry_t *entry, long long off, int whence, uint64_t limit, int store,
                        long long *out)
{
    uint32_t size = 0;
    long long at = off;
    int rc = 0;

    fd_ofd_lock(entry->ofd);
    (void)devfs_fd_log_size(entry, &size);
    if (whence == 1) {
        rc = seek_add(entry->ofd->offset, off, &at);
    } else if (whence == 2) {
        rc = seek_add((uint64_t)size, off, &at);
    } else if (whence != 0) {
        rc = -EINVAL;
    }
    if (rc == -EOVERFLOW || (rc == 0 && (at < 0 || at > (long long)0xFFFFFFFFu))) {
        rc = -EINVAL;
    }
    if (rc == 0 && (uint64_t)at > limit) {
        rc = -EOVERFLOW;
    }
    if (rc == 0 && store) {
        entry->ofd->offset = (uint64_t)at;
    }
    fd_ofd_unlock(entry->ofd);
    *out = at;
    return rc;
}

/**
 * lseek(2) and _llseek(2) on /fb, whose offset is a byte of the pixels of
 * the mode in force, counted from the top left one: the offset `whence` and
 * `off` give, stored in the description under its lock, which a write(2)
 * holds, and returned in `*out`, or a negative errno with the offset
 * unchanged. SEEK_END counts from the mode's size (`fb_size`), 0 in text
 * mode. A place before 0 is -EINVAL, and one past `limit`, the largest
 * offset the call can return, -EOVERFLOW; a place past the end is kept, as
 * on a file, and a write there is refused.
 */
static int seek_framebuffer(fd_entry_t *entry, long long off, int whence, uint64_t limit,
                            long long *out)
{
    long long at = off;
    int rc = 0;

    fd_ofd_lock(entry->ofd);
    if (whence == 1) {
        rc = seek_add(entry->ofd->offset, off, &at);
    } else if (whence == 2) {
        rc = seek_add((uint64_t)fb_size(), off, &at);
    } else if (whence != 0) {
        rc = -EINVAL;
    }
    if (rc == 0 && at < 0) {
        rc = -EINVAL;
    }
    if (rc == 0 && (uint64_t)at > limit) {
        rc = -EOVERFLOW;
    }
    if (rc == 0) {
        entry->ofd->offset = (uint64_t)at;
        *out = at;
    }
    fd_ofd_unlock(entry->ofd);
    return rc;
}

/** Seek one of devfs's windows, logs or zero-position devices. */
static long device_lseek(fd_entry_t *entry, long long offset, int whence, uint64_t limit)
{
    int seek_rc;
    long long at;
    if (devfs_fd_is_raw(entry)) {
        return raw_lseek(entry, offset, whence, limit);
    }
    if (devfs_fd_log_size(entry, NULL)) {
        seek_rc = seek_bootlog(entry, offset, whence, limit, 1, &at);
        return seek_rc != 0 ? seek_rc : (long)at;
    }
    if (devfs_lseek_zero(entry)) {
        entry->ofd->offset = 0;
        return 0;
    }
    return -ESPIPE;
}

/** Whether a file seek needs getattr. On ext2 and a tmpfs, a memfd's among
 * them, SEEK_SET and SEEK_CUR use only the description's position, and
 * getattr can fail only for a gone device. Other file types keep their own
 * checks. */
static int seek_needs_attrs(const struct open_file *ofd, int whence)
{
    return (whence != 0 && whence != 1) || !ofd->vmnt ||
           (ofd->vmnt->type != &vfs_ext2_type && ofd->vmnt->type != &vfs_tmpfs_type) ||
           vfs_mount_gone(ofd->vmnt);
}

/**
 * lseek(2): move the offset of the descriptor in argument 0 by the offset
 * in argument 1, a signed register's worth, and the whence in argument 2;
 * the new offset, or a negative errno with the offset unchanged.
 *
 * A file of the KRFFS root or of a mounted type takes SEEK_SET, SEEK_CUR
 * and SEEK_END, the last from the size its getattr gives, and SEEK_DATA and
 * SEEK_HOLE (`seek_data_hole`); any other whence, and a place before 0, is
 * -EINVAL. The description's lock covers the position and any size read,
 * so a seek through a shared description waits for a transfer that holds
 * it. The caller has looked up and held `entry`. A raw disk window,
 * /dev/mem and a loop device seek by `raw_lseek`, /dev/bootlog by
 * `seek_bootlog`, /fb by `seek_framebuffer`,
 * and a directory or a /proc file by `seek_listing`. /dev/null, /dev/zero
 * and /dev/full take any seek
 * and land at 0. Any other descriptor, among them a pipe, a socket, a
 * terminal, the mouse and any other device, is -ESPIPE, as POSIX has it for
 * what cannot seek; one opened with O_PATH is -EBADF.
 *
 * The result is a register's worth: on i686 a place at 2 GiB or past it is
 * -EOVERFLOW, which _llseek reaches, and on x86-64 the offset is 64 bits.
 *
 * The call runs without the big lock, which `sys_lseek` takes for what
 * `seek_unlocked` leaves.
 */
static long lseek_call(isr_params_t *params, fd_entry_t *entry)
{
    long long offset = SC_SIGNED(params, 1);
    uint64_t limit = SC_SIGNED_MAX(params);
    int whence = (int)SC_ARG(params, 2);
    uint64_t file_size = 0;
    int seek_rc;
    long long at;

    if (!entry || (entry->flags & FD_FLAG_PATH)) {
        return -EBADF;
    }
    if (entry->ops && entry->ops->llseek) {
        at = entry->ops->llseek(entry, offset, whence);
        if (at < 0)
            return (long)at;
        if ((uint64_t)at > limit)
            return -EOVERFLOW;
        entry->ofd->offset = (uint64_t)at;
        return (long)at;
    }
    if (entry->type == FD_TYPE_PIPE) {
        return -ESPIPE; /* a pipe is not seekable (POSIX) */
    }
    if (entry->type == FD_TYPE_DEVICE) {
        return device_lseek(entry, offset, whence, limit);
    }
    if (entry->type == FD_TYPE_CONSOLE || entry->type == FD_TYPE_MOUSE) {
        return -ESPIPE;
    }
    if (entry->type == FD_TYPE_FRAMEBUFFER && entry->ofd) {
        seek_rc = seek_framebuffer(entry, offset, whence, limit, &at);
        return seek_rc != 0 ? seek_rc : (long)at;
    }
    if (seeks_listing(entry)) {
        seek_rc = seek_listing(entry, offset, whence, limit, &at);
        return seek_rc != 0 ? seek_rc : (long)at;
    }
    if (entry->type != FD_TYPE_FILE) {
        return -ESPIPE;
    }

    if (!entry->ofd || !entry->ofd->vmnt) {
        return -EBADF;
    }
    fd_ofd_lock(entry->ofd);
    if (seek_needs_attrs(entry->ofd, whence)) {
        struct vfs_stat vst;
        int rc = vfs_getattr(entry->ofd->vmnt, entry->ofd->vnode, &vst);

        if (rc != 0) {
            fd_ofd_unlock(entry->ofd);
            return rc;
        }
        file_size = vst.size;
    }

    switch (whence) {
    case 0: /* SEEK_SET */
        at = offset;
        seek_rc = 0;
        break;
    case 1: /* SEEK_CUR */
        seek_rc = seek_add(entry->ofd->offset, offset, &at);
        break;
    case 2: /* SEEK_END */
        seek_rc = seek_add(file_size, offset, &at);
        break;
    case 3: /* SEEK_DATA */
    case 4: /* SEEK_HOLE */
        seek_rc = seek_data_hole(file_size, offset, whence, &at);
        break;
    default:
        at = -1;
        seek_rc = 0;
        break;
    }
    if (seek_rc != 0) {
        fd_ofd_unlock(entry->ofd);
        return (int32_t)seek_rc;
    }

    if (at < 0) {
        fd_ofd_unlock(entry->ofd);
        return -EINVAL;
    }
    if ((uint64_t)at > limit) {
        fd_ofd_unlock(entry->ofd);
        return -EOVERFLOW;
    }

    entry->ofd->offset = (uint64_t)at;
    fd_ofd_unlock(entry->ofd);
    return (long)at;
}

/**
 * Whether a seek of descriptor `e` by `whence` runs without the big lock,
 * as Linux's llseek takes none but the file's own
 * (`generic_file_llseek_size`, fs/read_write.c:159-185): an object whose
 * `llseek` is marked to run without it (`file_seek_unlocked`); a file whose
 * attributes the seek does not need (`seek_needs_attrs`) or whose size, all
 * that a seek from its end, to its data or to a hole asks, is read as fstat
 * reads it (`file_attrs_unlocked`), the description's lock over its offset;
 * a directory that `file_vfs_unlocked` admits, whose listing its type reads
 * under the directory's lock; a file or a directory of /proc, /sys or /dev,
 * whose seek changes the offset alone, under the description's lock
 * (`seek_listing`); a device whose every seek is to 0; and any descriptor the
 * call refuses without looking at its object, an O_PATH one, a pipe, a socket
 * or a terminal among them. Another device, the framebuffer and every other
 * seek of a file or a directory take it.
 */
static int seek_unlocked(fd_entry_t *e, int whence)
{
    if (!e || (e->flags & FD_FLAG_PATH)) {
        return 1;
    }
    if (e->ops && e->ops->llseek) {
        return file_seek_unlocked(e);
    }
    if (e->type == FD_TYPE_FILE) {
        return (e->ofd && !seek_needs_attrs(e->ofd, whence)) || file_attrs_unlocked(e);
    }
    if (e->type == FD_TYPE_DIR) {
        return file_vfs_unlocked(e);
    }
    if (e->type == FD_TYPE_DEVICE) {
        return devfs_lseek_zero(e);
    }
    return e->type != FD_TYPE_FRAMEBUFFER;
}

/** lseek(2): `lseek_call`, under the big lock for a descriptor that
 * `seek_unlocked` does not admit. The same held entry determines the lock
 * and receives the seek. */
long sys_lseek(isr_params_t *params)
{
    fd_entry_t *entry;
    long rc;

    if (!current_proc) {
        return -ESRCH;
    }
    entry = fd_get(current_proc->fds, (int)SC_ARG(params, 0));
    if (bkl_held() || seek_unlocked(entry, (int)SC_ARG(params, 2))) {
        return lseek_call(params, entry);
    }
    bkl_enter();
    rc = lseek_call(params, entry);
    bkl_exit();
    return rc;
}

/**
 * The ICMP raw socket stores its protocol and is not one, so the two are told
 * apart here and not by the socket's type.
 */
int sock_is_query(const struct socket *sock)
{
    return sock->type == SOCK_RAW && sock->protocol == 0;
}

/**
 * Read up to `count` bytes into `buf` through the read method of the object
 * behind `entry`, holding the description for the length of the read when
 * the read uses its offset (`ops_offset_held`). Returns the method's
 * answer, -EBADF for a descriptor not open for reading, or -EINVAL for an
 * object with no read method, as Linux's vfs_read tests FMODE_CAN_READ
 * after FMODE_READ, or for an end of `asked` bytes, the request before its
 * cut, past 2^63-1 at the offset the held description has under its lock
 * (`rw_offset_end`), which a sharer's seek may have moved since the
 * caller's check. May sleep.
 */
static int32_t read_ops(fd_entry_t *entry, char __user *buf, uint32_t count, size_t asked)
{
    struct open_file *held = ops_offset_held(entry);
    int32_t rc;

    if (!(entry->flags & FD_FLAG_READ)) {
        return -EBADF;
    }
    if (held) {
        fd_ofd_lock(held);
        if (rw_offset_end(entry, asked) != 0) {
            fd_ofd_unlock(held);
            return -EINVAL;
        }
    }
    rc = entry->ops->read ? entry->ops->read(entry, buf, count) : -EINVAL;
    if (held) {
        fd_ofd_unlock(held);
    }
    return rc;
}

/** Whether a read of the file of `ofd` must take its next page from the
 * pages in memory of the file's shared mappings: whether a shared mapping
 * through a descriptor open for writing has mapped the file
 * (`filemap_disk_stores`), which another thread may have done while the
 * read slept on an earlier page. */
static int file_read_cut(const struct open_file *ofd)
{
    return filemap_disk_stores(ofd->vmnt, ofd->ino);
}

/**
 * Read up to `count` bytes, and at most a page, of the file of `ofd` at `pos`
 * into the user's `buf` by way of a kernel page, or of a smaller buffer on the
 * stack when the heap has no room: the type then copies into memory that
 * cannot go, and the copy to the user takes its faults with none of the type's
 * locks held. The bytes read, which end before the first the caller cannot
 * write, 0 at the end, -EFAULT when that is the first, or the type's error.
 */
static int32_t file_read_copied(struct open_file *ofd, char __user *buf, uint32_t count,
                                uint64_t pos)
{
    char small[256];
    char *page = kmalloc(PAGE_SIZE);
    char *from = page ? page : small;
    uint32_t room = page ? PAGE_SIZE : (uint32_t)sizeof(small), left;
    int32_t r = vfs_read(ofd->vmnt, ofd->fhandle, from, count < room ? count : room, pos);

    if (r > 0) {
        left = (uint32_t)copy_to_user_left(buf, from, (uint32_t)r);
        r = left < (uint32_t)r ? r - (int32_t)left : -EFAULT;
    }
    kfree(page);
    return r;
}

/**
 * Read up to `count` bytes of the file of `ofd` at `pos` into the user's `buf`
 * through the file page cache (`filecache_file_read`), which may know it by the
 * file behind it (`file_cached`), or the file system, which
 * a caller without the big lock reaches with it but on a type whose read needs
 * none (`reads_unlocked`). An O_DIRECT read of a type whose O_DIRECT goes to
 * the device (`direct_to_device`) goes around the file page cache to the file
 * system. Before each page after the first the read stops when `file_read_cut`
 * says the page must come from a mapping's page in memory; the file system's
 * read of an ext2 file, the one type a shared mapping keeps pages in memory of,
 * goes a page at a time for that. A type that answers -EFAULT found pages of
 * `buf` absent at each of its copies, though they can be had: another thread's
 * fork, mmap or madvise takes them between the fault and the copy, any number
 * of times. The piece is then read by way of a kernel page
 * (`file_read_copied`), whose copy says whether `buf` can be written. The bytes
 * read, 0 at the end, or the type's error.
 */
static int32_t file_read_plain(struct open_file *ofd, char __user *buf, uint32_t count,
                               uint64_t pos)
{
    struct open_file *cached = file_cached(ofd);
    struct filecache_cut cut;
    uint32_t done = 0, piece;
    int32_t r = 0;
    int big, paged;

    cut.ask = file_read_cut;
    cut.of = ofd;
    if (!direct_to_device(ofd) && filecache_file_read(cached, buf, count, pos, &r, &cut)) {
        return r;
    }
    big = !ofd->vmnt->type->reads_unlocked && !bkl_held();
    paged = vfs_mount_base(cached->vmnt)->type == &vfs_ext2_type;
    if (big) {
        bkl_enter();
    }
    do {
        piece = count - done;
        if (paged && piece > PAGE_SIZE - (uint32_t)((pos + done) % PAGE_SIZE)) {
            piece = PAGE_SIZE - (uint32_t)((pos + done) % PAGE_SIZE);
        }
        if (done > 0 && file_read_cut(ofd)) {
            break;
        }
        r = vfs_read(ofd->vmnt, ofd->fhandle, (char __force *)buf + done, piece, pos + done);
        if (r == -EFAULT) {
            r = file_read_copied(ofd, buf + done, piece, pos + done);
            piece = r > 0 ? (uint32_t)r : piece;
        }
        if (r <= 0) {
            break;
        }
        done += (uint32_t)r;
    } while ((uint32_t)r == piece && done < count);
    if (big) {
        bkl_exit();
    }
    return done > 0 ? (int32_t)done : r;
}

/**
 * Read up to `count` bytes of the file of `ofd` at `pos` into the user's `buf`,
 * with the description's lock held, each page from where its newest bytes are
 * when the read reaches it, as Linux's filemap_read looks each folio up in the
 * file's pages (mm/filemap.c:2649-2700). While no shared mapping through a
 * descriptor open for writing has mapped the file (`file_read_cut`), its pages
 * in memory, if any, equal the file, and `file_read_plain` reads it, asking
 * again before each page, since such a mapping made while the read slept on the
 * disk may have stored into a later page. From the first page where one has,
 * the read goes a page at a time, up to the size the file has then: each page
 * comes from the mappings' page in memory when there is one
 * (`filemap_read_resident`), so that the read sees their stores, those an
 * earlier buffer of the same readv made among them, and any other from
 * `file_read_plain`, whose bytes are the page's when it was chosen, since a
 * mapping that brings the page in while that read sleeps can hold only stores
 * made after it. An O_DIRECT read the device cannot take as it is
 * (`direct_misaligned`) is `direct_read_refused`'s answer when it refuses; one
 * it can take leaves no copy of the bytes read in the cache (`vfs_uncache`).
 * The bytes read, which stop at the first page that fails after some were read,
 * 0 at the end, or the type's error.
 */
static int32_t file_read_locked(struct open_file *ofd, char __user *buf, uint32_t count,
                                uint64_t pos)
{
    struct vfs_stat st;
    uint32_t done = 0, piece;
    int32_t r = 0;
    int paged = 0;

    if (count == 0) {
        return file_read_plain(ofd, buf, count, pos);
    }
    if (direct_misaligned(ofd, (__force uintptr_t)buf, count, pos)) {
        struct kernel_iovec one[1];

        one[0].iov_base = (__force uintptr_t)buf;
        one[0].iov_len = count;
        if (direct_read_refused(ofd, one, 1, pos, &r)) {
            return r;
        }
    }
    while (done < count) {
        if (!paged && file_read_cut(ofd)) {
            r = vfs_getattr(ofd->vmnt, ofd->vnode, &st);
            if (r != 0 || pos + done >= st.size) {
                break;
            }
            if (count - done > st.size - (pos + done)) {
                count = done + (uint32_t)(st.size - (pos + done));
            }
            paged = 1;
        }
        piece = count - done;
        if (paged) {
            if (piece > PAGE_SIZE - (uint32_t)((pos + done) % PAGE_SIZE)) {
                piece = PAGE_SIZE - (uint32_t)((pos + done) % PAGE_SIZE);
            }
            r = filemap_read_resident(ofd, pos + done, buf + done, piece);
            if (r == 0) {
                r = file_read_plain(ofd, buf + done, piece, pos + done);
            }
        } else {
            r = file_read_plain(ofd, buf + done, piece, pos + done);
        }
        if (r <= 0) {
            break;
        }
        done += (uint32_t)r;
        if ((uint32_t)r < piece && (paged || !file_read_cut(ofd))) {
            break;
        }
    }
    if (done > 0 && direct_to_device(ofd)) {
        vfs_uncache(ofd->vmnt, ofd->fhandle, pos, done);
    }
    return done > 0 ? (int32_t)done : r;
}

/**
 * The answer of a read of the file of `ofd` at `at` whose first byte the
 * caller cannot write, with the description's lock held: 0 when the type
 * has no byte at `at`, -EFAULT when it has one, or the type's error. The
 * type is asked by a read of one byte into a kernel buffer, since what a
 * read returns is not always the size getattr gives: an mqueue file's size
 * is its queue's bytes and its read the status line. Linux's filemap_read
 * returns 0 at the end before its copy, and simple_read_from_buffer, which
 * an mqueue read is (ipc/mqueue.c:655-656 in 6.12), returns 0 at the end
 * of its text and -EFAULT for a copy that fails short of it
 * (fs/libfs.c:1104-1110).
 */
static int32_t file_read_unwritable(struct open_file *ofd, uint64_t at)
{
    char byte;
    int32_t r = vfs_read(ofd->vmnt, ofd->fhandle, &byte, 1, at);

    return r > 0 ? -EFAULT : r;
}

/** Try a short buffered read from the page cache. Return 1 with the
 * description locked and `*got` set when the cache served the read or the
 * request's end overflowed. On 0 no bytes were copied, and the caller may
 * fault in the buffer before it locks the description again. */
static int file_try_read_hit(fd_entry_t *entry, char __user *buf, uint32_t count,
                             const uint64_t *at, size_t asked, int32_t *got)
{
    struct open_file *ofd = entry->ofd;

    if (count == 0 || count > PAGE_SIZE || !file_vfs_unlocked(entry) || bkl_held() ||
        direct_to_device(ofd)) {
        return 0;
    }
    fd_ofd_lock(ofd);
    if (!at && rw_offset_end(entry, asked) != 0) {
        *got = -EINVAL;
        return 1;
    }
    if (!file_read_cut(ofd) &&
        filecache_read_hit(file_cached(ofd), buf, count, at ? *at : ofd->offset, got)) {
        return 1;
    }
    fd_ofd_unlock(ofd);
    return 0;
}

/**
 * Read up to `count` bytes into user buffer `buf` from the file of a mounted
 * type or of the KRFFS root that `entry` is open on: at the description's
 * offset, which moves past what was read, or at `*at` for pread64, which
 * leaves it where it was. The buffer is brought in for writing first and
 * cut before its first page that cannot be written (`iov_prefix`), so that
 * the read ends there with the bytes before it, as Linux's copy stops at
 * its first fault. At the description's offset the end of `asked` bytes,
 * the request before its cut at USER_RW_MAX, is checked again under the
 * description's lock (`rw_offset_end`), since a sharer may have moved the
 * offset while the buffer was faulted in, as Linux checks it under the
 * position lock; `asked` is unused with `at`. Returns the bytes read, 0 at
 * the end of the file, or a negative errno: -EBADF for a descriptor not open
 * for reading or on no file, -EINVAL for that end past 2^63-1, -EFAULT for
 * a first byte the caller cannot write where the file has a byte to read
 * (`file_read_unwritable`), or the type's error. A read of a byte or more
 * reports IN_ACCESS to inotify. The pages mappings of the file hold are
 * read from memory (`file_read_locked`).
 *
 * A regular ext2 file is read through the file page cache
 * (`filecache_file_read`), which keeps each page it reads. A buffered read
 * served by one ready cached page faults the user buffer in at the copy,
 * as Linux's filemap_read does. Reads that may reach a file system's raw
 * copy check the buffer before taking file locks, so its pages are
 * range-checked and faulted in first. The description is held across the
 * operation: with dup or fork sharing the offset, a second reader sleeps
 * rather than reading the same bytes while the first is in a request, and a
 * KRFFS relocation cannot move the handle while it is in use.
 *
 * A file `file_vfs_unlocked` admits is read without the big lock, which the
 * read takes only for a report to inotify that a watch may want (`desc_told`):
 * Linux's filemap_read finds the file's own folios from its inode and takes no
 * lock beyond theirs (mm/filemap.c:2614-2700). Every return after the
 * description's lock leaves by one path, which lets go of that lock, as Linux's
 * ksys_read releases the position on every answer of vfs_read
 * (fs/read_write.c:701-714).
 */
static int32_t file_read(fd_entry_t *entry, char __user *buf, uint32_t count, const uint64_t *at,
                         size_t asked)
{
    struct open_file *ofd = entry->ofd;
    struct kernel_iovec one[1];
    int32_t bytes_read;
    uint32_t room;

    if (!(entry->flags & FD_FLAG_READ)) {
        return -EBADF;
    }
    if (!ofd || !ofd->vmnt) {
        return -EBADF;
    }
    if (!file_try_read_hit(entry, buf, count, at, asked, &bytes_read)) {
        one[0].iov_base = (__force uintptr_t)buf;
        one[0].iov_len = count;
        room = iov_prefix(one, 1, 1);
        fd_ofd_lock(ofd);
        if (!at && rw_offset_end(entry, asked) != 0) {
            bytes_read = -EINVAL;
        } else if (room == 0 && count > 0) {
            bytes_read = file_read_unwritable(ofd, at ? *at : ofd->offset);
        } else {
            bytes_read = file_read_locked(ofd, buf, room, at ? *at : ofd->offset);
        }
    }
    if (bytes_read > 0 && !at) {
        ofd->offset += (uint64_t)bytes_read;
    }
    fd_ofd_unlock(ofd);
    if (bytes_read > 0) {
        desc_told(ofd, IN_ACCESS);
    }
    return bytes_read;
}

/**
 * Read the socket of the network behind `entry` into the `count` elements
 * of the copied vector `iov`, for read(2) and readv(2), by the socket's
 * type, as Linux's sock_read_iter gives the vector to the socket's recvmsg
 * (net/socket.c:1110-1130 in 6.12): a datagram or raw socket one datagram
 * (`readv_dgram`), anything else its bytes (`stream_readv`), without
 * waiting under O_NONBLOCK, a status flag of the description. The wait, the
 * end of input and -EAGAIN come before the copy, so a buffer that cannot be
 * written, NULL among them, is found by the copy, as Linux's tcp_recvmsg
 * returns 0 at the end of input before it copies (net/ipv4/tcp.c:2683-2692).
 * Returns the bytes read, or -errno: -EOPNOTSUPP for the query socket, and
 * the receive's errors.
 */
static int32_t socket_readv(fd_entry_t *entry, const struct kernel_iovec *iov, int count)
{
    int32_t n;

    if (sock_is_query(entry->sock)) {
        return -EOPNOTSUPP;
    }
    if (entry->sock->type == SOCK_STREAM) {
        return stream_readv(entry, iov, (uint32_t)count, 0);
    }
    socket_lock(entry->sock);
    n = readv_dgram(entry, iov, count, 0, 0, 0, 0);
    socket_unlock(entry->sock);
    return n;
}

/** Read up to `count` bytes of the socket of `entry` into the user's `buf`,
 * for `read_entry`: a vector of one (`socket_readv`). */
static int32_t socket_read(fd_entry_t *entry, char __user *buf, uint32_t count)
{
    struct kernel_iovec one[1];

    if (!entry->sock) {
        return -EFAULT;
    }
    one[0].iov_base = (__force uintptr_t)buf;
    one[0].iov_len = count;
    return socket_readv(entry, one, 1);
}

/**
 * Read up to `count` bytes of the console into the user's `buf`, for
 * `read_entry`, whose descriptor `entry` is the console's; -EBADF when it is
 * not open for reading.
 *
 * A console read returns one line, or one burst of raw bytes of at most
 * N_TTY_READ_CHUNK, and the caller loops for more raw bytes. A line longer
 * than N_TTY_READ_CHUNK is copied a chunk at a time (`tty_read_rest`). It
 * waits in the line discipline of `console_tty` until a cooked line or VMIN
 * raw bytes arrive, unless O_NONBLOCK makes it -EAGAIN, and a pending signal
 * ends the wait with -EINTR. While a reader waits, or once a session owns the
 * console, the keyboard interrupt cooks keystrokes into `console_tty` and
 * not into the kernel shell, so the discipline echoes and edits them and
 * turns ^C into SIGINT; `stdin_waiting_proc`, set for the length of the
 * read, keeps the shell's scrollback keys off. A game that owns the
 * framebuffer reads its keys here too, after it has put the keyboard in
 * K_RAW or K_MEDIUMRAW and the terminal in raw mode (kd.h).
 *
 * A read makes no terminal a controlling one, as on Linux, where only an
 * open and TIOCSCTTY do; init's console session claims the console with
 * TIOCSCTTY after setsid, as getty does. A member of a background group is
 * sent SIGTTIN and the read is -EINTR, to be tried again in the foreground,
 * or -EIO when SIGTTIN is blocked or ignored or the group is orphaned
 * (`tty_job_check`), as POSIX has it. The check comes before
 * `stdin_waiting_proc` is set, so no return leaves it set.
 *
 * A hangup of the description, or for one of the console's own
 * (`tty_console`) a hangup after the read began, ends the read with 0, or
 * with the bytes already copied when it comes during a copy to the user
 * (`tty_read`, `tty_read_rest`), so that the read takes none of the next
 * session's input.
 */
static int32_t console_read(fd_entry_t *entry, char __user *buf, uint32_t count)
{
    unsigned char kbuf[N_TTY_READ_CHUNK];
    uint32_t want, done;
    uint32_t opened =
        entry->ofd && !entry->ofd->tty_console ? entry->ofd->tty_hangups : console_tty.vhangups;
    int n;

    if (!(entry->flags & FD_FLAG_READ)) {
        return -EBADF;
    }
    if (fd_tty_hung(entry)) {
        return 0;
    }

    want = count;
    if (want > sizeof(kbuf)) {
        want = sizeof(kbuf);
    }

    n = tty_job_check(&console_tty, SIGTTIN);
    if (n != 0) {
        return n;
    }
    stdin_waiting_proc = current_proc;
    n = tty_read(&console_tty, kbuf, (int)want,
                 entry->ofd && (entry->ofd->status_flags & OFD_NONBLOCK), opened);
    stdin_waiting_proc = NULL;
    if (n < 0) {
        return n;
    }
    done = 0;
    while (n > 0) {
        if (copy_to_user(buf + done, kbuf, (uint32_t)n) != 0) {
            return -EFAULT;
        }
        done += (uint32_t)n;
        want = count - done;
        if (want > sizeof(kbuf)) {
            want = sizeof(kbuf);
        }
        n = tty_read_rest(&console_tty, kbuf, (int)want, opened);
    }
    return (int32_t)done;
}

/**
 * Whether `entry` may be read, as Linux's vfs_read and vfs_readv test
 * FMODE_READ and then FMODE_CAN_READ before anything else: 0, -EBADF for no
 * descriptor, one opened with O_PATH or one not open for reading, or
 * -EINVAL for an object with no read method, an epoll set among them. A
 * directory passes; its read is -EISDIR, as Linux's generic_read_dir.
 */
static int32_t read_allowed(const fd_entry_t *entry)
{
    if (!entry || (entry->flags & FD_FLAG_PATH)) {
        return -EBADF;
    }
    if (entry->type == FD_TYPE_DIR || entry->type == FD_TYPE_SYNTH_DIR) {
        return 0;
    }
    if (!(entry->flags & FD_FLAG_READ)) {
        return -EBADF;
    }
    if (entry->ops && !entry->ops->read) {
        return -EINVAL;
    }
    return 0;
}

/**
 * Read up to `requested` bytes of descriptor `entry`, the caller's lookup,
 * which may be NULL, into the user's `buf`, for read(2) and readv(2); the
 * bytes read, 0 at the end, or a negative errno:
 * `read_allowed`'s, then -EFAULT for the original requested range past the
 * top of user memory, then -EINVAL for a count negative as the kernel's
 * ssize_t or for an end at the description's offset past 2^63-1
 * (`rw_offset_end`), then -EISDIR for a directory, as Linux's vfs_read
 * orders them. A NULL or bad buffer is -EFAULT only once the object's read
 * finds it in its copy, after its end of input, its wait and -EAGAIN, as
 * Linux's vfs_read checks only access_ok, which NULL passes
 * (fs/read_write.c:557 in 6.12): a file of a mount judges it after its end
 * (`file_read`), and an object with a read method, a pipe among them, and a
 * socket in their copies; only the console and the mouse, which have no
 * read method, refuse NULL first. The transfer is capped at
 * USER_RW_MAX after the original range and count have passed. A
 * read of zero bytes returns 0 once those checks have passed, and `buf`
 * may then be NULL, as POSIX allows; from an anonymous descriptor with a
 * read method it goes to that method, since an eventfd and a timerfd read
 * whole eight-byte counts and fail a shorter read, zero bytes among them,
 * with EINVAL, as Linux's do. readv(2) of nothing returns before this, as
 * Linux's does.
 *
 * The read goes by what is behind the descriptor. An object with a vtable,
 * a pipe, a pty, a device or a /proc file among them, reads through it
 * (`read_ops`). A socket's read is `socket_read`'s, the console's
 * `console_read`'s, and that of a file of the KRFFS root or of a mounted
 * type `file_read`'s.
 *
 * A mouse read returns the whole `struct mouse_packet`s waiting that fit in
 * `count`, without waiting, and 0 when `count` is less than one packet. A
 * directory, of a mount or of the synthetic trees, is -EISDIR whatever the
 * count, as Linux's generic_read_dir answers, and a descriptor of any other
 * kind -EBADF.
 */
static int32_t read_entry(fd_entry_t *entry, char __user *buf, size_t requested)
{
    uint32_t count;
    int32_t rc;

    if (!current_proc) {
        return -EFAULT;
    }

    rc = read_allowed(entry);
    if (rc != 0) {
        return rc;
    }
    rc = rw_buffer_range((__force uintptr_t)buf, requested);
    if (rc == 0) {
        rc = rw_offset_end(entry, requested);
    }
    if (rc != 0) {
        return rc;
    }
    count = USER_RW_LEN(requested);
    if (entry->type == FD_TYPE_DIR || entry->type == FD_TYPE_SYNTH_DIR) {
        return -EISDIR;
    }

    if (count == 0) {
        /* An eventfd's or a timerfd's read refuses a count under 8. */
        return entry->type == FD_TYPE_ANON && entry->ops ? read_ops(entry, buf, 0, 0) : 0;
    }
    if (entry->type == FD_TYPE_FILE && !entry->ops) {
        return file_read(entry, buf, count, NULL, requested);
    }
    if (entry->ops) {
        return read_ops(entry, buf, count, requested);
    }
    if (entry->type == FD_TYPE_SOCKET) {
        return socket_read(entry, buf, count);
    }
    if (!buf) {
        return -EFAULT;
    }
    if (entry->type == FD_TYPE_CONSOLE) {
        return console_read(entry, buf, count);
    }

    if (entry->type == FD_TYPE_MOUSE) {
        return mouse_read_user(buf, count);
    }

    return -EBADF;
}

/**
 * Whether a read(2) of `requested` bytes of `e` at `buf` finds a TCP socket
 * empty and does not wait, by O_NONBLOCK: the answer is -EAGAIN. Takes no
 * lock. What `read_entry` judges before a socket's bytes, the access, the
 * range and a count of 0, answers no, for that call to settle.
 */
static int read_finds_empty(const fd_entry_t *e, uintptr_t buf, size_t requested)
{
    return e && e->type == FD_TYPE_SOCKET && e->sock && SOCKET_EMPTY(e->sock) && e->ofd &&
           (e->ofd->status_flags & OFD_NONBLOCK) && requested != 0 && read_allowed(e) == 0 &&
           rw_buffer_range(buf, requested) == 0;
}

/**
 * read(2): read up to the count in argument 2 of the descriptor in argument
 * 0 into the user's buffer in argument 1 (`read_entry`); the bytes read, 0
 * at the end, or a negative errno. The descriptor and the whole requested
 * range are checked before a count past USER_RW_MAX is cut there, as on
 * Linux. On i686 a count negative as ssize_t is EINVAL after the range
 * check; a compat call on x86-64 has the kernel's 64-bit ssize_t instead.
 * The descriptor is looked up once, as Linux's ksys_read looks it up with
 * fdget_pos, and the call holds the big lock unless its mode says its
 * reads run without it (FD_MODE_READ_FREE, `rw_call_lock`): an object whose
 * type runs without it or a file whose type reads without it. A read that
 * finds a TCP socket empty needs no lock either (`read_finds_empty`).
 */
long sys_read(isr_params_t *params)
{
    fd_entry_t *e = current_proc ? fd_get(current_proc->fds, (int)SC_ARG(params, 0)) : NULL;
    int big;
    long rc;

    if (read_finds_empty(e, SC_ARG(params, 1), SC_ARG(params, 2))) {
        return -EAGAIN;
    }
    big = rw_call_lock(e, FD_MODE_READ_FREE);
    rc = read_entry(e, (char __user *)SC_ARG(params, 1), SC_ARG(params, 2));
    file_ops_unlock(big);
    return rc;
}

/**
 * Read up to `count` bytes of descriptor `fd`, whose entry is `entry`, into
 * `buf`, only as far as that can be done without waiting: the second and
 * later buffers of a readv(2) of a device or a /proc file, whose bytes
 * may arrive over time. Returns the bytes read, 0 when none are waiting or
 * `entry` is NULL, or a negative errno: -EFAULT for a buffer the caller
 * cannot write, or the read's own.
 *
 * Readiness is asked of the object behind the descriptor: its vtable
 * answers `poll`. No other process can take the bytes of a device that is read
 * under the big lock between the question and the read: the call holds that
 * lock, the switch an interrupt asks for waits for the system call's exit, and
 * an interrupt only adds bytes. A file of /proc or /sys never waits for bytes.
 * An object read without the big lock, an eventfd or an input device, can lose
 * its bytes to another reader there, and a blocking read then waits for the
 * next, as Linux's do_loop_readv_writev, which asks nothing, waits in every
 * later element. Any other descriptor is read by `read_entry`.
 *
 * A terminal answers 0 whatever it has. Its read returns one line, and a
 * second line in the next buffer would answer a question the reader did not
 * ask.
 */
static int32_t read_ready(fd_entry_t *entry, char __user *buf, uint32_t count)
{
    if (!entry) {
        return 0;
    }
    if (fd_tty(entry)) {
        return 0;
    }
    if (entry->ops) {
        struct wait_queue *wq = 0;

        if (!entry->ops->poll || !entry->ops->read) {
            return 0;
        }
        if (!(entry->ops->poll(entry, POLLIN, &wq) & POLLIN)) {
            return 0;
        }

        return read_ops(entry, buf, count, count);
    }

    return read_entry(entry, buf, count);
}

/**
 * Copy the `n` bytes of a datagram at `message` into the buffers of the
 * copied vector `iov` of `iovcnt` elements, in order: the bytes copied, or
 * -EFAULT when any copy fails, as Linux's copy of a datagram into an
 * iov_iter fails whole (include/net/udp.h:381-385).
 */
int32_t dgram_spread(const struct kernel_iovec *iov, int iovcnt, const uint8_t *message, uint32_t n)
{
    uint32_t offset = 0;
    int i;

    for (i = 0; i < iovcnt && offset < n; i++) {
        uint32_t chunk = n - offset;

        if (chunk > iov[i].iov_len) {
            chunk = (uint32_t)iov[i].iov_len;
        }
        if (chunk > 0 &&
            copy_to_user((void __user *)iov[i].iov_base, message + offset, chunk) != 0) {
            return -EFAULT;
        }
        offset += chunk;
    }
    return (int32_t)offset;
}

/* The bytes of an answer `netlink_readv` copies on its stack; a larger copy is
 * made in a block of the heap. */
#define NETLINK_READ_STACK 1024

/**
 * `readv_dgram` on the netlink socket `sock`, which has an answer queued: the
 * answer is copied into a kernel buffer and consumed under one hold of
 * `net_lock`, and only then spread across the buffers, since a user copy may
 * sleep and let another reader run. Only as much as the buffers take is copied,
 * into NETLINK_READ_STACK bytes on the kernel stack or a block of the heap,
 * without which the call is -ENOMEM with the answer left queued. The buffers'
 * sum is noted as the size of a read, which sizes the socket's answers
 * (`netlink_note_recv`), as Linux's netlink_recvmsg notes the reader's length
 * (net/netlink/af_netlink.c:1944-1947 in 6.12). The caller has the socket.
 */
static int32_t netlink_readv(struct socket *sock, const struct kernel_iovec *iov, int iovcnt,
                             int peek, int32_t *whole)
{
    uint8_t small[NETLINK_READ_STACK];
    uint8_t *message = small;
    uint32_t want = 0, held;
    int32_t total;
    int i, taken, length;

    for (i = 0; i < iovcnt; i++) {
        want += (uint32_t)iov[i].iov_len;
    }
    held = net_lock();
    netlink_note_recv(sock, want);
    length = netlink_pending(sock);
    if ((uint32_t)(length < 0 ? 0 : length) < want) {
        want = (uint32_t)(length < 0 ? 0 : length);
    }
    if (want > sizeof(small)) {
        message = kmalloc(want);
        if (!message) {
            net_unlock(held);
            return -ENOMEM;
        }
    }
    taken = netlink_peek(sock, 0, message, (int)want);
    if (taken < 0) {
        taken = 0;
    }
    if (!peek) {
        netlink_consume(sock);
    }
    net_unlock(held);
    if (whole) {
        *whole = length < taken ? taken : length;
    }
    total = dgram_spread(iov, iovcnt, message, (uint32_t)taken);
    if (message != small) {
        kfree(message);
    }
    return total;
}

/**
 * The datagram is taken off the queue under the socket's `rx_lock`
 * (`socket_dgram_take`) and spread across the buffers from its own block, with
 * that lock free, since a user copy may sleep (usercopy.h). The caller has the
 * socket throughout, so a second reader takes the next datagram, and one that a
 * peek leaves queued stays at the head. The rest of a longer datagram is
 * dropped, and `whole` gets its whole length, so that the caller reports it
 * truncated. A blocking receive on a socket shut for receiving with nothing
 * queued returns 0 and names no sender, as Linux's udp_recvmsg returns 0 with
 * no address there.
 *
 * The vector was copied before the wait, as Linux copies the native or compat
 * vector first (lib/iov_iter.c:1408, from fs/read_write.c:1011): a buffer
 * that points at the caller's own iovec array is written as any other, and
 * the destinations after it stay those the call was given. `copy_to_user`
 * fails on an address it cannot fault in, and any copy that fails makes the
 * call -EFAULT, the datagram consumed or, with MSG_PEEK, kept, as Linux's
 * udp_recvmsg fails at any element (net/ipv4/udp.c:1932-1949).
 */
int32_t readv_dgram(fd_entry_t *entry, const struct kernel_iovec *iov, int iovcnt,
                    net_addr_t *src_ip, uint16_t *src_port, int flags, int32_t *whole)
{
    int nonblock =
        (flags & MSG_DONTWAIT) || (entry->ofd && (entry->ofd->status_flags & OFD_NONBLOCK));
    int peek = (flags & MSG_PEEK) != 0;
    struct socket *sock = entry->sock;
    struct sock_dgram *d;
    int32_t rc = nonblock ? socket_dgram_nowait(sock) : socket_dgram_wait(sock);

    if (rc < 0) {
        return rc;
    }
    if (whole) {
        *whole = 0;
    }
    if (rc == SOCK_RECV_SHUT) {
        return 0;
    }
    if (sock->family == AF_NETLINK) {
        return netlink_readv(sock, iov, iovcnt, peek, whole);
    }
    d = socket_dgram_take(sock, peek);
    if (!d) {
        return -EAGAIN;
    }
    if (src_ip) {
        *src_ip = d->src;
    }
    if (src_port) {
        *src_port = d->port;
    }
    if (whole) {
        *whole = (int32_t)d->len;
    }
    rc = dgram_spread(iov, iovcnt, SOCK_DGRAM_DATA(d), d->len);
    if (!peek) {
        kfree(d);
    }
    return rc;
}

/**
 * The bytes of the buffer `iov` of a readv, at most `left`, that lie in
 * user space and can be written, up to its first page that cannot
 * (`iov_prefix`), which are brought in: 0 when none can.
 */
static uint32_t readv_room(const struct kernel_iovec *iov, uint32_t left)
{
    struct kernel_iovec room[1];

    room[0] = *iov;
    if (room[0].iov_len > left) {
        room[0].iov_len = left;
    }
    if (!user_access_ok(room[0].iov_base, room[0].iov_len)) {
        return 0;
    }
    return iov_prefix(room, 1, 1);
}

/**
 * Read the descriptor `fd`, whose entry is `entry`, into the `count`
 * elements of the copied vector `iov`, `wanted` bytes in all, for `readv`
 * on anything but a file of a mount: the bytes read or a negative errno.
 *
 * How depends on what is behind the descriptor, since a second read is not
 * always reading on. A socket of the network is read as its read(2) reads
 * it (`socket_readv`): a datagram, raw or packet socket once
 * (`readv_dgram`), since one datagram is one message and a second read
 * would take the next one, and any other as a stream. An AF_UNIX socket of
 * any type is one receive into the whole vector (`unix_readv`), as Linux's
 * sock_read_iter gives it to unix_recvmsg: a datagram or sequenced-packet
 * socket takes one message across the elements (net/unix/af_unix.c:2496-2501
 * in 6.12), and a stream socket's copy that faults keeps its message queued
 * (af_unix.c:2921-2927). A stream socket of the network (`stream_readv`)
 * and a pipe (`pipe_readv`) read the vector as one read, as Linux's
 * tcp_recvmsg and pipe_read take an iov_iter: the wait, the end of input
 * and -EAGAIN come first, and a copy that faults leaves its bytes queued.
 * The master of a pseudo-terminal does too (`pty_master_readv`), as Linux's
 * tty_read, whose copy that faults loses the bytes it had taken.
 * A tap is one frame scattered across the vector (`tap_readv`), as Linux's
 * tun_chr_read_iter, and /dev/fuse one request (`fuse_device_readv`), as
 * Linux's fuse_dev_read.
 *
 * Anything else, a device or a /proc file among them, is read for the first
 * buffer by the ordinary read, which waits if it must, and for each later
 * one only while it has bytes waiting (`read_ready`), since a read of an
 * empty one would wait for input nobody has written; a file is read on into
 * each buffer, since its bytes have no boundary. A terminal is
 * read once: its line discipline returns one line, and a second buffer
 * filled with the next would return two lines where the reader asked for
 * one. Each buffer is brought in for writing before it is read into and cut
 * before its first page that cannot be written (`readv_room`), so that the
 * read ends there with the bytes before it; a first buffer of which no byte
 * can be written goes to the read whole, so that the object answers its
 * wait, end of input and -EAGAIN before the copy fails, as Linux's import
 * checks only that a range lies in user space (lib/iov_iter.c:1474). The
 * walk stops at the first buffer it does not fill, and once a byte has been
 * read, a later failure ends it with the total.
 */
static long readv_elements(fd_entry_t *entry, const struct kernel_iovec *iov, int count,
                           uint32_t wanted)
{
    uint32_t total = 0;
    int walk;
    int i;

    if (entry->type == FD_TYPE_SOCKET && entry->sock && !entry->ops) {
        return socket_readv(entry, iov, count);
    }
    if (entry->type == FD_TYPE_UNIX) {
        return unix_readv(entry, iov, count, wanted);
    }
    if (pipe_is(entry)) {
        return pipe_readv(entry, iov, count);
    }
    if (pty_master_link(entry)) {
        return pty_master_readv(entry, iov, count);
    }
    if (tap_is(entry)) {
        return tap_readv(entry, iov, count);
    }
    if (fuse_device_is(entry)) {
        return fuse_device_readv(entry, iov, count, wanted);
    }
    walk = !entry->ops && entry->type == FD_TYPE_FILE;

    for (i = 0; i < count && total < wanted; i++) {
        char __user *buf = (char __user *)iov[i].iov_base;
        uint32_t len;
        int32_t r;

        if (iov[i].iov_len == 0) {
            continue;
        }
        len = readv_room(&iov[i], wanted - total);
        if (len == 0 && total > 0) {
            break;
        }
        if (total > 0 && !walk) {
            r = read_ready(entry, buf, len);
            if (r <= 0) {
                break;
            }
        } else {
            if (len == 0) {
                len = iov[i].iov_len < wanted ? (uint32_t)iov[i].iov_len : wanted;
            }
            r = read_entry(entry, buf, len);
            if (r < 0) {
                return (total > 0) ? (long)total : r;
            }
        }
        total += (uint32_t)r;
        if ((uint32_t)r < iov[i].iov_len) {
            break;
        }
    }

    return (long)total;
}

/**
 * readv(2): read from the descriptor `entry`, NULL for one that is not open,
 * into the buffers of the user's iovec array at `iov_user`, of the count
 * `iovcnt`, in order; the total bytes read, or a negative errno. musl's stdio
 * reads through this call whenever it asks for more than one byte, so `fgets`,
 * `fread` and `scanf` depend on it.
 *
 * The descriptor is checked first (`read_allowed`), as Linux's vfs_readv
 * checks it, so a vector that asks for nothing returns 0 only from a
 * descriptor a read could use, a directory among them. A file of a mount is
 * read by `iov_file_read`, which takes the vector whole, as Linux's
 * vfs_iter_read takes an iov_iter, under the description's lock held across
 * the vector and the check of its end at the offset, as Linux holds
 * f_pos_lock. For anything else the vector is copied into the kernel once
 * and checked whole, as Linux's import copies and checks it
 * (`iov_import`): a count past IOV_MAX_LOCAL, or a negative length, is
 * -EINVAL, and an iovec the caller cannot read or a range outside user space
 * is -EFAULT; the total is cut at MAX_RW_COUNT, as Linux's is, and that
 * total ending past 2^63-1 at the description's offset is -EINVAL
 * (`rw_offset_end`); a vector of more than eight elements that the heap has
 * no room for is -ENOMEM. The copy, with its cut lengths, serves the whole
 * transfer (`readv_elements`), so a destination that overwrites a later
 * iovec in the caller's memory does not move that later destination, as
 * Linux copies the vector before any read (lib/iov_iter.c:1408, from
 * fs/read_write.c:1011).
 *
 * The call returns less than was asked whenever a buffer is not filled,
 * which is what a reader must handle; musl's stdio loops.
 */
static long readv(fd_entry_t *entry, uintptr_t iov_user, int iovcnt)
{
    struct kernel_iovec local[8], *iov = local;
    long wanted;

    wanted = read_allowed(entry);
    if (wanted != 0) {
        return wanted;
    }
    if (iovcnt < 0 || iovcnt > IOV_MAX_LOCAL) {
        return -EINVAL;
    }
    if (iov_mount_file(entry)) {
        return iov_file_read(entry, iov_user, iovcnt, -1);
    }
    if (iovcnt > (int)(sizeof(local) / sizeof(local[0]))) {
        iov = kmalloc((size_t)iovcnt * sizeof(*iov));
        if (!iov) {
            return -ENOMEM;
        }
    }
    wanted = iov_import(iov, iov_user, iovcnt, -1);
    if (wanted > 0 && (rw_offset_end(entry, (size_t)wanted) != 0 ||
                       block_vec_misaligned(entry, iov_user, iovcnt, -1))) {
        wanted = -EINVAL;
    }
    if (wanted > 0) {
        wanted = readv_elements(entry, iov, iovcnt, (uint32_t)wanted);
    }
    if (iov != local) {
        kfree(iov);
    }
    return wanted;
}

/** readv(2): the descriptor, vector and count in the caller's registers,
 * under the big lock where a read(2) of the descriptor takes it
 * (`rw_call_lock`). The descriptor is looked up once, as `sys_writev` does. */
long sys_readv(isr_params_t *params)
{
    fd_entry_t *e = current_proc ? fd_get(current_proc->fds, (int)SC_ARG(params, 0)) : NULL;
    int big = rw_call_lock(e, FD_MODE_READ_FREE);
    long rc = readv(e, SC_ARG(params, 1), (int)SC_ARG(params, 2));

    file_ops_unlock(big);
    return rc;
}

/**
 * dup(2): a copy of the descriptor in argument 0 at the lowest free
 * number; the new number, or -EBADF for a descriptor that is not open,
 * -EMFILE or -ENOMEM (`fd_alloc_from`).
 *
 * The copy shares the open file description, and with it the offset and
 * the status flags, and the object behind it with its vtable; a socket
 * gains a reference. FD_CLOEXEC is clear on the copy and FD_FLAG_PATH is
 * kept, so the copy of an O_PATH descriptor is one too. The fresh
 * description the allocation made is dropped for the shared one. Runs
 * without the big lock but for a source that needs it (`dup_big`).
 */
long sys_dup(isr_params_t *params)
{
    int oldfd = (int)SC_ARG(params, 0);
    fd_entry_t *entry;
    int newfd, big;

    if (!current_proc) {
        return -ESRCH;
    }
    entry = fd_get(current_proc->fds, oldfd);
    if (!entry) {
        return -EBADF;
    }
    newfd = fd_alloc_from(current_proc->fds, 0);
    if (newfd < 0) {
        return newfd;
    }
    big = dup_big(entry);
    if (big) {
        bkl_enter();
    }
    dup_fill(fd_slot(current_proc->fds, newfd), entry, 0);
    if (big) {
        bkl_exit();
    }
    fd_install(current_proc->fds, newfd);
    return newfd;
}

/**
 * Put `nw`, a copy the caller made with its references, in slot `fd` for
 * dup2 and dup3, closing the descriptor there if there is one, as Linux's
 * do_dup2 does (fs/file.c:1205-1248): the copy takes the slot's place in
 * one step under the table's lock (`fd_dup_swap`), so that no lookup by
 * another sharer finds the number empty between, and the old entry then
 * loses the table's record locks on its file and is released with every
 * backing it held, which may sleep, unless a call of another thread sharing
 * the table holds it, a close left it to such a call or a release of it is
 * under way, which then ends with it. 0, -EBUSY when an open has reserved
 * the slot and not yet filled it, which is when Linux's dup2 answers EBUSY,
 * or -ENOMEM when the heap has no room for the entry that replaces an open
 * one; on an error `nw` is still the caller's.
 */
static int32_t dup_clear(int fd, const fd_entry_t *nw)
{
    fd_entry_t *e;
    int rc = fd_dup_swap(current_proc->fds, fd, nw, &e);

    if (rc == 0 && e) {
        (void)fd_close_locks(e, 1);
    }
    if (rc == 0) {
        fd_gone_release();
    }
    return rc;
}

/**
 * dup2(2) and dup3(2): make the descriptor `newfd` a copy of `oldfd`,
 * closing what `newfd` had open, FD_CLOEXEC set as `cloexec` says;
 * `newfd`, or a negative errno. A bad `oldfd`, and a `newfd` that is
 * negative or past the process's limit, is -EBADF, and when the two are
 * equal the call checks `oldfd` and changes nothing. A `newfd` past the
 * end of the table grows it, and a heap with no room for that or for the
 * entry that replaces an open one is -ENOMEM; a slot an open has reserved
 * and not yet filled is -EBUSY (`dup_clear`).
 *
 * The copy shares the open file description, and with it the offset, as
 * POSIX has it, and the object behind it with its vtable; a socket gains a
 * reference. It is made whole, with its FD_CLOEXEC and none of the
 * source's closing state, from what the call looked up, as Linux's dup2
 * installs the file it looked up: the call holds `oldfd`, so a close of it
 * by another thread leaves it to the call. Then it is published in one
 * step (`dup_clear`), and a reference it took goes back when it is not.
 * The table's lock covers the publishing, and what the number had open is
 * released as close(2) releases it, so the call needs the big lock only
 * for a file of the KRFFS root (`dup_big`).
 */
static long dup_to(int oldfd, int newfd, int cloexec)
{
    fd_entry_t *old_entry;
    fd_entry_t nw;
    int32_t rc;
    int big;

    if (!current_proc) {
        return -ESRCH;
    }
    old_entry = fd_get(current_proc->fds, oldfd);
    if (!old_entry) {
        return -EBADF;
    }
    if (newfd < 0 || newfd >= fd_limit(current_proc->fds)) {
        return -EBADF;
    }
    if (oldfd == newfd) {
        return newfd;
    }
    rc = fd_table_reach(current_proc->fds, newfd);
    if (rc != 0) {
        return rc;
    }
    big = dup_big(old_entry);
    if (big) {
        bkl_enter();
    }
    k_memset(&nw, 0, sizeof(nw));
    dup_fill(&nw, old_entry, cloexec);
    rc = dup_clear(newfd, &nw);
    if (rc != 0) {
        fd_peek_drop(&nw);
    }
    if (big) {
        bkl_exit();
    }
    return rc != 0 ? rc : newfd;
}

/** dup2(2): argument 0 copied to argument 1 (`dup_to`). */
long sys_dup2(isr_params_t *params)
{
    return dup_to((int)SC_ARG(params, 0), (int)SC_ARG(params, 1), 0);
}

/** Whether a synthetic node of `kind` is one of the directories, a /sys
 * device link among them, which leads to its device's directory. */
static int synth_kind_is_dir(int kind)
{
    return kind == VNODE_DEV_DIR || kind == VNODE_PTS_DIR || kind == VNODE_PROC_DIR ||
           kind == VNODE_PROC_NET_DIR || kind == VNODE_PROC_PID || kind == VNODE_PROC_FD_DIR ||
           kind == VNODE_PROC_TASK_DIR || kind == VNODE_PROC_SYS_DIR || kind == VNODE_SYS_DIR ||
           kind == VNODE_SYS_LINK || kind == VNODE_PROC_SYSVIPC_DIR ||
           kind == VNODE_PROC_NET_STAT_DIR || kind == VNODE_PROC_NS_DIR ||
           kind == VNODE_PROC_FDINFO_DIR || kind == VNODE_DEV_SUBDIR ||
           kind == VNODE_PROC_IRQ_DIR || kind == VNODE_PROC_ACPI_DIR || kind == VNODE_PROC_FS_DIR ||
           kind == VNODE_PROC_ASOUND_DIR || kind == VNODE_PROC_BUS_DIR ||
           kind == VNODE_PROC_PRESSURE_DIR;
}

/** The entry root made under /dev (devtree.h) that the descriptor `e` is
 * open on, a directory or an O_PATH descriptor of one, or 0. */
static int synth_fd_made(const fd_entry_t *e)
{
    if (e->type == FD_TYPE_SYNTH_DIR && e->priv &&
        ((const struct synth_dir *)e->priv)->kind == VNODE_DEV_MADE) {
        return ((const struct synth_dir *)e->priv)->pid;
    }
    if (e->type == FD_TYPE_SYNTH_PATH && e->priv &&
        ((const struct vpath *)e->priv)->kind == VNODE_DEV_MADE) {
        return ((const struct vpath *)e->priv)->syskey;
    }
    return 0;
}

/** Whether the synthetic node `vp` is a directory: one of its kind's
 * (`synth_kind_is_dir`), or one root made under /dev that is still there. */
static int synth_vp_is_dir(const struct vpath *vp)
{
    return synth_kind_is_dir(vp->kind) ||
           (vp->kind == VNODE_DEV_MADE && devtree_is_dir(vp->syskey) == 1);
}

/** The parent (devtree.h) that the synthetic directory `parent` holds is to
 * an entry root makes in it: /dev, a directory of its table that is there,
 * or a directory made there. DEVTREE_NONE for any other node, /dev/pts,
 * /proc and /sys among them, and for a mount made read-only. */
static int synth_dev_parent(const struct vfs_ref *parent)
{
    const struct vpath *vp = vfs_synth_vpath(parent->mnt, parent->node);

    if (!vp || vfs_mount_rdonly(parent->mnt)) {
        return DEVTREE_NONE;
    }
    if (vp->kind == VNODE_DEV_DIR) {
        return DEVTREE_ROOT;
    }
    if (vp->kind == VNODE_DEV_SUBDIR && devfs_subdir_present(vp->devdir)) {
        return DEVTREE_ROW(vp->devdir);
    }
    if (vp->kind == VNODE_DEV_MADE && devtree_is_dir(vp->syskey) == 1) {
        return vp->syskey;
    }
    return DEVTREE_NONE;
}

/**
 * Make `leaf` in the synthetic directory `parent`, as mkdir(2) and
 * symlink(2) do under /dev: a directory with the permission bits of `mode`
 * when `target` is NULL, else a link to the `target` text, owned by the
 * caller's file-system ids (devtree.h). The caller has refused a name the
 * directory has; a directory of /dev's table that is absent now is -EEXIST
 * too, since its name is the table's. 0, -EROFS for a directory that takes
 * no entry
 * (`synth_dev_parent`), the write permission's error, or `devtree_make`'s.
 */
static int32_t synth_dev_make(const struct vfs_ref *parent, const char *leaf, uint32_t mode,
                              const char *target)
{
    int where = synth_dev_parent(parent);
    int32_t rc;

    if (where == DEVTREE_NONE) {
        return -EROFS;
    }
    if (where <= DEVTREE_ROOT &&
        synth_dev_dir_child(where == DEVTREE_ROOT ? -1 : DEVTREE_ROW(0) - where, leaf,
                            (int)k_strlen(leaf)) >= 0) {
        return -EEXIST; /* a directory of the table, absent now */
    }
    rc = cred_access_ref(parent, CRED_W, 0);
    if (rc == 0) {
        rc = devtree_make(where, leaf, mode, target, current_fsuid(), current_fsgid());
    }
    return rc < 0 ? rc : 0;
}

/**
 * The answer of unlink(2) to `leaf/`, `leaf` an entry root made in the
 * synthetic directory `parent`, for which it removes nothing: -EISDIR for a
 * directory, -ENOTDIR for a link, which Linux judges by the name itself,
 * -EROFS for a name that is no such entry, or -ENOENT for one that is gone.
 */
static int32_t synth_dev_slash(const struct vfs_ref *parent, const char *leaf)
{
    int where = synth_dev_parent(parent);
    int id = where == DEVTREE_NONE ? 0 : devtree_child(where, leaf, (uint32_t)k_strlen(leaf));
    int dir = id ? devtree_is_dir(id) : 0;

    return !id ? -EROFS : dir < 0 ? dir : dir ? -EISDIR : -ENOTDIR;
}

/* renameat2's flags: do not replace the new name, swap the two names, and
 * leave a whiteout at the old name. */
#define RENAME_NOREPLACE VFS_RENAME_NOREPLACE
#define RENAME_EXCHANGE  VFS_RENAME_EXCHANGE
#define RENAME_WHITEOUT  VFS_RENAME_WHITEOUT
/* Not a renameat2 flag: a slash after either name, for `synth_dev_rename`. */
#define RENAME_SLASH     0x80000000u
/* Which names of a rename had a slash after them (`do_rename`'s `slash`). */
#define SLASH_OLD        1
#define SLASH_NEW        2

static int synth_name_fixed(const char *path);

/**
 * Rename `oleaf`, an entry root made in the synthetic directory `opar`, to
 * `nleaf` in `npar`, the last name of `new_path`, both directories that
 * take entries (`synth_dev_parent`), with rename(2)'s rules
 * (`devtree_rename`): RENAME_NOREPLACE in `flags` keeps an entry there, and
 * RENAME_SLASH, a slash after either name, asks for a directory. The caller
 * has checked the write permission of both. 0; -EROFS for a name that is no
 * such entry, a device among them, or a new name that another kind of entry
 * of /dev has; -EINVAL for RENAME_EXCHANGE and RENAME_WHITEOUT, which the
 * tree of /dev does not take; -ENOTDIR for a link under RENAME_SLASH; or
 * `devtree_rename`'s.
 */
static int32_t synth_dev_rename(const struct vfs_ref *opar, const char *oleaf,
                                const struct vfs_ref *npar, const char *nleaf, const char *new_path,
                                uint32_t flags)
{
    int from = synth_dev_parent(opar), to = synth_dev_parent(npar);

    if (from == DEVTREE_NONE || to == DEVTREE_NONE ||
        !devtree_child(from, oleaf, (uint32_t)k_strlen(oleaf)) ||
        (!devtree_child(to, nleaf, (uint32_t)k_strlen(nleaf)) && synth_name_fixed(new_path))) {
        return -EROFS;
    }
    if (flags & (RENAME_EXCHANGE | RENAME_WHITEOUT)) {
        return -EINVAL;
    }
    return devtree_rename(from, oleaf, to, nleaf,
                          ((flags & RENAME_NOREPLACE) ? DEVTREE_NOREPLACE : 0) |
                              ((flags & RENAME_SLASH) ? DEVTREE_DIR : 0));
}

/**
 * Remove `leaf`, an entry root made, from the synthetic directory `parent`,
 * as unlink(2) does when `dir` is 0 and rmdir(2) when it is 1. 0; -EROFS for
 * a name that is not such an entry, a device among them; the write
 * permission's error, or `devtree_remove`'s.
 */
static int32_t synth_dev_remove(const struct vfs_ref *parent, const char *leaf, int dir)
{
    int where = synth_dev_parent(parent);
    int32_t rc;

    if (where == DEVTREE_NONE || !devtree_child(where, leaf, (uint32_t)k_strlen(leaf))) {
        return -EROFS;
    }
    rc = cred_access_ref(parent, CRED_W, 0);
    return rc != 0 ? rc : devtree_remove(where, leaf, dir);
}

/** Store `to` in the caller's own directories (`vfs_dirs_store`), which other
 * threads may share, only while the walk of the stamp `st`, NULL for none,
 * still stands. Returns 0, CALL_AGAIN or -ENOMEM, each but 0 with nothing
 * changed. */
static int32_t dirs_enter(const struct vfs_dirs_new *to, const struct vfs_stamp *st)
{
    int32_t rc = vfs_dirs_store(current_proc->fs, to, st);

    return rc == -EAGAIN ? CALL_AGAIN : rc;
}

/**
 * Make `path`, the canonical path of the directory at (`mnt`, `node`), the
 * working directory and hold it and its mount; a directory passed without a
 * mount takes no hold. A chdir sets its walk's stamp as the one the thread
 * consumes (`walk_consume`), and the directory is stored only while that stamp
 * holds, so that a rename since the walk, which the path made meanwhile may not
 * show, sends the call round again. Returns what `dirs_enter` does.
 */
static int32_t cwd_enter(const char *path, struct vfs_mount *mnt, void *node)
{
    struct vfs_dirs_new to = {NULL, NULL, NULL, NULL, NULL};
    struct vfs_ref at;

    at.mnt = mnt;
    at.node = node;
    to.path = path;
    to.cwd = &at;
    return dirs_enter(&to, current_proc->walk_consume);
}

/** Mark the spelling of a working directory outside the process root. */
static int cwd_mark_outside(char *path, int outside)
{
    size_t len;

    if (!outside)
        return 0;
    len = k_strlen(path);
    if (len + 2 > VFS_PATH_MAX)
        return -ENAMETOOLONG;
    k_memmove(path + 1, path, len + 1);
    return 0;
}

/** Enter a held directory from its path in the mount table. */
static int cwd_enter_fd(const struct vfs_ref *ref, char *path)
{
    int outside = 0;
    int rc = path_in_root_at(path, &outside);

    if (rc == 0)
        rc = cwd_mark_outside(path, outside);
    return rc != 0 ? rc : cwd_enter(path, ref->mnt, ref->node);
}

/**
 * Enter the directory `ref` holds, a node of a mounted type, for `do_chdir`,
 * `path` being its mount-table path if `via_fd`, or the request as the walk
 * took it. The node must be a directory
 * the caller may search (-ENOTDIR, -EACCES). The working directory is named
 * by the type when it can name it, so a walk through a link records where it
 * arrived and not what was typed, and otherwise by the request with its dots
 * collapsed, which the physical walk that found the node makes exact.
 */
static int32_t chdir_mounted(const struct vfs_ref *ref, char *path, int via_fd)
{
    struct vfs_stat vst;
    char *named;
    int32_t rc = vfs_getattr(ref->mnt, ref->node, &vst);

    if (rc == 0 && (vst.mode & 0170000u) != 0040000u) {
        rc = -ENOTDIR;
    }
    if (rc == 0) {
        rc = (int)cred_access_ref(ref, CRED_X, 0);
    }
    if (rc != 0) {
        return rc;
    }
    if (via_fd) {
        return cwd_enter_fd(ref, path);
    }
    path_expand_links(path);
    collapse_dots(path);
    named = ref->mnt->type->ops->path ? path_buf_get() : NULL;
    if (named && vfs_node_path(ref->mnt, ref->node, named, VFS_PATH_MAX) == 0 &&
        path_in_root(named) == 0) {
        rc = cwd_enter(named, ref->mnt, ref->node);
    } else {
        rc = cwd_enter(path, ref->mnt, ref->node);
    }
    path_buf_put(named);
    return rc;
}

/**
 * Write into the path page `path` the canonical path of the synthetic
 * directory `vp`, for `do_chdir`: a /sys directory by its node and key, any
 * other by its kind and its coordinates, with /proc/self resolved to the
 * caller's pid so that a later relative name classifies right. Returns 0;
 * -ENOENT for a /proc directory whose process has exited, a /sys directory
 * whose device is gone or a directory made under /dev that is removed;
 * -ENOTDIR for anything that is no directory; or -EACCES for a /proc/PID/fd
 * the caller may not search by its mode and owner, or a /proc/PID/fdinfo of
 * a process the caller may not trace (`proc_fd_dir_access`).
 */
static int32_t synth_chdir_path(const struct vpath *vp, char *path)
{
    int id = -1;
    int at = 0;

    if (synth_dir_of_proc(vp->kind)) {
        id = procfs_resolve_id(vp);
        if (id < 0) {
            return -ENOENT;
        }
        at = (int)procfs_pid_number((uint32_t)procfs_resolve_pid(vp->pid, vp->view.pidns_ino),
                                    vp->view.pidns_ino);
    }
    if (vp->kind == VNODE_DEV_MADE && devtree_is_dir(vp->syskey) < 0) {
        return -ENOENT;
    }
    if (!synth_vp_is_dir(vp)) {
        return -ENOTDIR;
    }
    if (synth_dir_of_proc(vp->kind)) {
        int32_t rc = proc_fd_dir_access(vp->kind, id, CRED_X, NULL, 0);

        if (rc != 0) {
            return rc;
        }
    }
    if ((vp->kind == VNODE_SYS_DIR || vp->kind == VNODE_SYS_LINK) && SYSFS_KEYED(vp->sysent) &&
        !sysfs_device_exists(vp->sysent, vp->syskey)) {
        return -ENOENT;
    }
    if (synth_dir_of_proc(vp->kind)) {
        synth_dir_path(vp->kind, at, vp->tid, path, VFS_PATH_MAX);
    } else {
        synth_vpath_dir(vp, path, VFS_PATH_MAX);
    }
    return 0;
}

/** Enter a synthetic directory by its mount's name in the caller's root. */
static int chdir_synth(const struct vfs_ref *ref, const struct vpath *vp, char *path)
{
    const struct synth_owner *own = vfs_proc_dir_owner(ref);
    int outside = 0, rc;

    if (own) {
        rc = proc_held_dir_permission(vp, own, CRED_X, 0);
        synth_dir_path(vp->kind, vp->pid, vp->tid, path, VFS_PATH_MAX);
    } else {
        rc = synth_chdir_path(vp, path);
    }

    if (rc != 0 || !vp->view.pidns_ino) {
        return rc != 0 ? rc : cwd_enter(path, ref->mnt, ref->node);
    }
    rc = procfs_dir_name(ref->mnt, path, VFS_PATH_MAX);
    if (rc == 0) {
        rc = path_in_root_at(path, &outside);
    }
    if (rc == 0)
        rc = cwd_mark_outside(path, outside);
    return rc != 0 ? rc : cwd_enter(path, ref->mnt, ref->node);
}

/**
 * Enter the synthetic directory `ref` holds, reached through a descriptor
 * link on a mount other than the system's /dev, /proc and /sys, a bind of
 * one of them as in a sandbox: by `path`, its mount-table path, with its
 * mount and node, so the working directory stays on that mount and keeps
 * its flags, as Linux's chdir keeps the descriptor's path. The checks are
 * `chdir_synth`'s.
 */
static int chdir_synth_fd(const struct vfs_ref *ref, const struct vpath *vp, char *path)
{
    const struct synth_owner *own = vfs_proc_dir_owner(ref);
    char *scratch;
    int rc;

    if (own) {
        rc = proc_held_dir_permission(vp, own, CRED_X, 0);
    } else if ((scratch = path_buf_get()) == NULL) {
        rc = -ENOMEM;
    } else {
        rc = synth_chdir_path(vp, scratch);
        path_buf_put(scratch);
    }
    return rc != 0 ? rc : cwd_enter_fd(ref, path);
}

static int32_t chdir_held(struct vfs_ref *ref, char *path, int via_fd);

/**
 * Change the working directory to `path`, an absolute canonical path in a
 * path page, which this may write over.
 *
 * The working directory keeps a canonical path from the process's root
 * (`path_in_root`), so each kind of directory is named its own way: a
 * synthetic one by its kind, with /proc/self resolved to the caller's pid so
 * that a later relative name classifies right; one of another type as
 * `chdir_mounted` names it; one of the KRFFS boot root by its node. Entering
 * a directory takes search permission on it; anything else is -ENOTDIR. The
 * KRFFS root is a directory whatever its stored mode says, since no `mkdir`
 * made it. "/" is taken without a walk only when it names the KRFFS boot
 * root itself, which everyone may search; a root chroot gave the process is
 * resolved and checked like any other directory.
 *
 * A type that keeps a node only while it is open, mounted KRFFS, counts no
 * hold for the walk's reference, and the checks between the walk and the
 * record may sleep for the disk. The node is pinned (`pin`) under the lock
 * the walk ends with, and the pin is let go once the working directory
 * records the node, so an rmdir that comes between finds the pin, and one
 * that comes after finds the working directory, and neither frees the
 * directory the record then names.
 *
 * The working directory is stored only while the walk's stamp holds
 * (`cwd_enter`); otherwise the call runs again from the start
 * (`vfs_call_again`), having changed nothing.
 *
 * Returns 0, or a negative errno: the walk's, -ENOTDIR, -EACCES, -ENOENT
 * for a /proc directory whose process has exited or a /sys directory whose
 * device is gone, -ENAMETOOLONG, -ENOMEM, or -EINTR with the call marked
 * to run again.
 */
static int32_t do_chdir(char *path)
{
    struct vfs_ref ref;
    struct vfs_stamp st;
    struct fd_kept *kept;
    int via_fd, rc;

    if (names_tree_root(path) && vfs_root_mount()->type == &vfs_krffs_type) {
        return cwd_enter("/", NULL, NULL);
    }
    via_fd = vfs_resolve_fd(path, VFS_WALK_LOCK, &ref, path, &kept);
    if (via_fd < 0) {
        return via_fd;
    }
    vfs_stamp_get(&st);
    current_proc->walk_consume = &st;
    rc = chdir_held(&ref, path, via_fd);
    current_proc->walk_consume = NULL;
    fd_unkeep(kept);
    return rc == CALL_AGAIN ? vfs_call_again() : rc;
}

/**
 * The rest of `do_chdir` once the walk holds `ref` under its lock, `path`
 * and `via_fd` being as `chdir_mounted` takes them: the reference and the
 * lock are released either way.
 */
static int32_t chdir_held(struct vfs_ref *ref, char *path, int via_fd)
{
    const struct vpath *svp;
    krffs_node_t *node;
    void *pin = NULL;
    int32_t rc;

    rc = 0;
    if (!mnt_is_root(ref->mnt)) {
        rc = vfs_pin(ref->mnt, ref->node, &pin);
    }
    vfs_walk_unlock(ref->mnt);
    if (rc != 0) {
        vfs_ref_release(ref);
        return rc;
    }
    svp = vfs_synth_vpath(ref->mnt, ref->node);
    if (svp) {
        rc = via_fd && !mount_permanent_at(ref->mnt) ? chdir_synth_fd(ref, svp, path)
                                                     : chdir_synth(ref, svp, path);
        vfs_ref_release(ref);
        return rc;
    }
    node = ref->node;
    if (!mnt_is_root(ref->mnt) || via_fd) {
        rc = chdir_mounted(ref, path, via_fd);
        vfs_unpin(ref->mnt, pin);
        vfs_ref_release(ref);
        return rc;
    }
    rc = krffs_node_is_dir(node);
    if (rc <= 0) {
        vfs_ref_release(ref);
        return rc < 0 ? -EIO : -ENOTDIR;
    }
    rc = cred_access_node(node, CRED_X, 0);
    if (rc == 0 && krffs_node_path(node, path, VFS_PATH_MAX) != 0) {
        rc = -ENAMETOOLONG;
    }
    if (rc == 0) {
        rc = path_in_root(path);
    }
    if (rc == 0) {
        rc = cwd_enter(path, ref->mnt, node);
    }
    vfs_ref_release(ref);
    return rc;
}

/** Whether the directory `ref` is of a type whose directories a chdir, a
 * fchdir and a chroot without the big lock take and name: one that sets
 * `reads_unlocked` and tells a directory's path. The others count their nodes'
 * holds under that lock or have none. */
static int dir_unlocked(const struct vfs_ref *ref)
{
    const struct vfs_type *type = vfs_mount_base(ref->mnt)->type;

    return type->reads_unlocked && type->ops->path;
}

/**
 * Make the directory `ref`, which the caller holds, the working directory
 * without the big lock. `seen` is the walk that found it, or for a descriptor's
 * directory one that began before anything was read. The checks and the name
 * are `chdir_mounted`'s, and the name is used only when no name was renamed
 * while it was made. Returns 0 or a negative errno; CALL_AGAIN with nothing
 * changed when a change came between; or CALL_LOCKED for a directory
 * `dir_unlocked` leaves, one outside the process's root and one whose path
 * cannot be had so, as a removed one's.
 */
static int32_t chdir_unlocked(const struct vfs_ref *ref, struct walk_seen *seen)
{
    struct vfs_dirs_new to = {NULL, NULL, NULL, NULL, NULL};
    struct vfs_stamp st;
    struct vfs_stat vst;
    char *path, *root;
    int32_t rc;

    if (!dir_unlocked(ref)) {
        return CALL_LOCKED;
    }
    rc = vfs_getattr(ref->mnt, ref->node, &vst);
    if (rc == 0) {
        rc = (vst.mode & S_IFMT) == S_IFDIR ? cred_access_ref(ref, CRED_X, 0) : -ENOTDIR;
    }
    if (rc != 0) {
        return rc;
    }
    path = path_buf_get();
    root = path_buf_get();
    rc = CALL_LOCKED;
    if (path && root && vfs_node_path_unlocked(ref->mnt, ref->node, path, VFS_PATH_MAX) == 0 &&
        vfs_root_path_unlocked(root, VFS_PATH_MAX) == 0 && path_cut_root(path, root) == 0) {
        vfs_stamp_init(&st, seen->seq, 1);
        st.path = seen;
        to.path = path;
        to.cwd = ref;
        rc = walk_seen_above_still(seen) ? dirs_enter(&to, &st) : CALL_AGAIN;
    }
    path_buf_put(root);
    path_buf_put(path);
    return rc;
}

/**
 * chdir(2) or chroot(2) of the user's path `upath`: the path is copied once,
 * and `enter` takes the directory a walk without the big lock finds, which
 * begins again while changes come between (CALL_AGAIN). What it leaves
 * (CALL_LOCKED), and a path that walk does not finish, goes to `locked`, the
 * second try (`vfs_names_lock`), with the path as `path_from_text_dir` makes
 * it, a page to write over. The answer of either, or a negative errno of the
 * path.
 */
static int32_t dir_from_user(const char __user *upath,
                             int32_t (*enter)(const struct vfs_ref *ref, struct walk_seen *seen),
                             int32_t (*locked)(char *path))
{
    struct file_walk w;
    char *raw = NULL, *path;
    int32_t rc = upath ? user_text(upath, &raw) : -EFAULT;
    int tries, how;

    if (rc != 0) {
        return rc;
    }
    rc = CALL_AGAIN;
    for (tries = 0; rc == CALL_AGAIN && tries < NAME_TRIES; tries++) {
        rc = file_walk(AT_FDCWD, raw, 1, 0, &w);
        if (rc == 0) {
            rc = enter(&w.ref, &w.up.seen);
            vfs_cached_release(&w.ref);
        }
    }
    if (rc == CALL_AGAIN || rc == CALL_LOCKED) {
        how = vfs_names_lock();
        rc = path_from_text_dir(AT_FDCWD, raw, &path, NULL);
        if (rc == 0) {
            rc = locked(path);
            path_buf_put(path);
        }
        vfs_names_unlock(how);
    }
    path_buf_put(raw);
    return rc;
}

/**
 * chdir(2): make the directory the user's path in argument 0 names the
 * working directory; 0 or a negative errno. The working directory records the
 * canonical path of the directory the walk reached. A directory of ext2, a
 * tmpfs or an overlay is entered by the first try (`chdir_unlocked`), and one
 * of a KRFFS, /dev, /proc or /sys by the second (`do_chdir`).
 * A NULL path is -EFAULT, a path to anything but a directory -ENOTDIR, and a
 * missing one -ENOENT.
 */
long sys_chdir(isr_params_t *params)
{
    if (!current_proc) {
        return -EFAULT;
    }
    return dir_from_user((const char __user *)SC_ARG(params, 0), chdir_unlocked, do_chdir);
}

/** `chdir_unlocked` of the directory the descriptor `entry` is open on, which
 * the descriptor holds, begun again while changes come between: its answer, or
 * CALL_LOCKED for any other descriptor and for what that leaves. */
static int32_t fchdir_unlocked(const fd_entry_t *entry)
{
    struct walk_seen seen;
    struct vfs_ref ref;
    int32_t rc = CALL_AGAIN;
    int tries;

    if (entry->type != FD_TYPE_DIR || entry->node || !entry->ofd || !entry->ofd->vmnt) {
        return CALL_LOCKED;
    }
    ref.mnt = entry->ofd->vmnt;
    ref.node = entry->ofd->vnode;
    for (tries = 0; rc == CALL_AGAIN && tries < NAME_TRIES; tries++) {
        rc = vfs_walk_begin(&seen) ? chdir_unlocked(&ref, &seen) : CALL_AGAIN;
    }
    return rc == CALL_AGAIN ? CALL_LOCKED : rc;
}

/** `sys_fchdir` of the descriptor `entry`, under the big lock when it is open
 * on a KRFFS. */
static int32_t fchdir_locked(fd_entry_t *entry)
{
    struct vfs_ref ref;
    char *path = path_buf_get();
    int outside = 0;
    int32_t rc;

    if (!path) {
        return -ENOMEM;
    }
    if (entry->type == FD_TYPE_SYNTH_DIR) {
        const struct synth_dir *sd = (const struct synth_dir *)entry->priv;

        rc = sd ? 0 : -EBADF;
        if (sd && sd->own.kept) {
            struct vpath vp;
            synth_dir_vpath(sd, &vp);
            rc = proc_held_dir_permission(&vp, &sd->own, CRED_X, 0);
        }
        if (rc == 0) {
            int pid, tid;

            if (sd->view.pidns_ino && entry->ofd && entry->ofd->synth_mnt) {
                rc = fd_dir_path(entry, path, VFS_PATH_MAX, &outside);
                if (rc == 0)
                    rc = cwd_mark_outside(path, outside);
                if (rc == 0) {
                    rc = cwd_enter(path, entry->ofd->synth_mnt, entry->ofd->synth_node);
                }
                path_buf_put(path);
                return rc;
            }
            rc = procfs_dir_coords(sd, &pid, &tid);
            if (rc == 0) {
                synth_dir_path(sd->kind, pid, tid, path, VFS_PATH_MAX);
                rc = entry->ofd && entry->ofd->synth_mnt
                         ? cwd_enter(path, entry->ofd->synth_mnt, entry->ofd->synth_node)
                         : cwd_enter(path, NULL, NULL);
            }
        }
        path_buf_put(path);
        return rc;
    }
    rc = fd_dir_path(entry, path, VFS_PATH_MAX, &outside);
    if (rc == 0)
        rc = cwd_mark_outside(path, outside);
    if (rc == 0 && (!entry->ofd || !entry->ofd->vmnt)) {
        rc = -EBADF;
    } else if (rc == 0) {
        ref.mnt = entry->ofd->vmnt;
        ref.node = entry->ofd->vnode;
        rc = mnt_is_root(ref.mnt) ? cred_access_node((krffs_node_t *)ref.node, CRED_X, 0)
                                  : cred_access_ref(&ref, CRED_X, 0);
        if (rc == 0) {
            rc = cwd_enter(path, ref.mnt, ref.node);
        }
    }
    path_buf_put(path);
    return rc;
}

/** The second try of fchdir on `entry` (`fchdir_locked`): the directory is
 * stored only while the stamp taken before its path is made holds
 * (`cwd_enter`), so that a mount that moves meanwhile, whose move finds the
 * caller elsewhere, leaves no old path; otherwise the call runs again. */
static int32_t fchdir_again(fd_entry_t *entry)
{
    struct vfs_stamp st;
    uint64_t seq;
    int32_t rc;

    vfs_seq_wait(&seq);
    vfs_stamp_init(&st, seq, 1);
    current_proc->walk_consume = &st;
    rc = fchdir_locked(entry);
    current_proc->walk_consume = NULL;
    return rc == CALL_AGAIN ? vfs_call_again() : rc;
}

/**
 * fchdir(2): make the directory the descriptor in argument 0 is open on the
 * working directory; 0 or a negative errno, -EBADF for a descriptor that is
 * not open.
 *
 * The working directory's path is the one the descriptor's `*at` calls
 * resolve against (`fd_dir_path`), so it follows a directory a type can name
 * after a rename; a descriptor on anything but a directory is -ENOTDIR, and
 * one on a directory ext2 or tmpfs removed since is -ENOENT. A synthetic
 * directory is named by its kind, as `do_chdir` names it, in whatever root
 * the caller has, since a root chroot gave it has /dev, /proc or /sys by a
 * bind, which the path from the root of the mount table does not pass
 * through. Entering takes search permission on the directory and the mount
 * hold chdir takes. A synthetic directory grants search to everybody but
 * /proc/PID/fd and fdinfo (`proc_fd_dir_access`): the fd directory of a
 * process that has ended is judged by its owner at the open, and the fdinfo
 * directory of one is -ESRCH. A
 * descriptor opened with O_PATH does as well as any other. A directory
 * outside the process's root, on a descriptor opened before a chroot or a
 * pivot_root, is entered as on Linux: the working directory keeps its path
 * from the root of the mount table (`cwd_outside`), relative names are
 * resolved from it, and getcwd answers -ENOENT until a chdir.
 */
long sys_fchdir(isr_params_t *params)
{
    fd_entry_t *entry;
    int32_t rc;
    int big;

    if (!current_proc) {
        return -ESRCH;
    }
    entry = fd_get(current_proc->fds, (int)SC_ARG(params, 0));
    if (!entry) {
        return -EBADF;
    }
    rc = fchdir_unlocked(entry);
    if (rc == CALL_LOCKED) {
        big = fstat_unlocked(entry) ? 0 : big_take();
        rc = fchdir_again(entry);
        big_give(big);
    }
    return rc;
}

/**
 * Whether the node `ref` holds may be a process's root: a directory, which
 * the KRFFS root is whatever its stored mode says, that the caller may
 * search, and a caller with CAP_SYS_CHROOT, checked in Linux's order.
 * The root of /dev, /proc or /sys may be one, as rtkit-daemon makes /proc
 * its own, and the walk keeps a `..` there. A directory below it is EINVAL:
 * those types take the rest of a path in one call, and the resolver could
 * not stop `..` inside it. The exception is a /proc/PID/fdinfo the caller
 * may read, which a browser's sandbox enters to have a root that holds
 * nothing once that process has ended (`sys_chroot`). Returns 0, -ENOTDIR,
 * -EACCES, -EPERM or -EINVAL.
 */
static int32_t root_check(const struct vfs_ref *ref)
{
    const struct vpath *vp = vfs_synth_vpath(ref->mnt, ref->node);
    const krffs_node_t *node = ref->node;
    struct vfs_stat vst;
    int32_t rc = 0;

    if (vp) {
        rc = synth_vp_is_dir(vp) ? 0 : -ENOTDIR;
    } else if (mnt_is_root(ref->mnt)) {
        rc = krffs_node_is_dir(node);
        rc = rc < 0 ? -EIO : rc == 0 ? -ENOTDIR : 0;
        if (rc == 0) {
            rc = cred_access_node(node, CRED_X, 0);
        }
    } else {
        rc = vfs_getattr(ref->mnt, ref->node, &vst);
        if (rc == 0 && (vst.mode & S_IFMT) != S_IFDIR) {
            rc = -ENOTDIR;
        }
        if (rc == 0) {
            rc = cred_access_ref(ref, CRED_X, 0);
        }
    }
    if (rc == 0 && vp && vfs_proc_dir_owner(ref))
        rc = proc_held_dir_permission(vp, vfs_proc_dir_owner(ref), CRED_X, 0);
    else if (rc == 0 && vp && vp->kind == VNODE_PROC_FDINFO_DIR &&
             (procfs_resolve_id(vp) < 0 ||
              !procfs_may_read(procfs_resolve_pid(vp->pid, vp->view.pidns_ino)))) {
        rc = -EACCES;
    }
    if (rc == 0 && !cap_holds(current_proc, CAP_SYS_CHROOT)) {
        rc = -EPERM;
    }
    if (rc == 0 && vp && vp->kind != VNODE_PROC_FDINFO_DIR && ref->node != ref->mnt->root) {
        rc = -EINVAL;
    }
    return rc;
}

/**
 * The working directory's path from the root of the mount table, into `buf`
 * of VFS_PATH_MAX bytes: its path from the calling process's root, behind
 * the path of that root when chroot gave the process one, or the path an
 * outside one keeps (`cwd_outside`).
 *
 * The path is copied before anything sleeps, and the root is held while its
 * path is rebuilt (`root_global`): the threads that share them (CLONE_FS) may
 * change either meanwhile. The caller's stamp then no longer holds, so the
 * path of one root is never used with the other. Returns 0, -ENOMEM,
 * -ENAMETOOLONG for a path that does not fit, or the error of `root_global`.
 * Needs no big lock.
 */
static int32_t cwd_global(char *buf)
{
    char *root;
    uint32_t rl, cl;
    int32_t rc;

    proc_cwd_read(current_proc, buf);
    cl = (uint32_t)k_strlen(buf);
    if (cwd_outside(buf)) {
        k_memmove(buf, buf + 1, cl);
        return 0;
    }
    root = path_buf_get();
    rc = root ? root_global(root) : -ENOMEM;
    rl = rc == 0 && root[1] != '\0' ? (uint32_t)k_strlen(root) : 0;
    if (rl > 0 && cl == 1) {
        k_memcpy(buf, root, rl + 1);
    } else if (rl + cl + 1 > VFS_PATH_MAX) {
        rc = -ENAMETOOLONG;
    } else if (rl > 0) {
        k_memmove(buf + rl, buf, cl + 1);
        k_memcpy(buf, root, rl);
    }
    path_buf_put(root);
    return rc;
}

/**
 * Make the directory `ref` holds the calling process's root, and keep the
 * working directory in it: `buf`, a path page, takes the working
 * directory's path, which stays where it is under its path from the new
 * root when it is inside it, and otherwise moves to the new root.
 *
 * The working directory's new path is made before anything changes, and is
 * stored with the root: a thread that shares both (CLONE_FS) never joins a
 * path from one root to the other. They are stored only while the stamp `st` of
 * chroot's walk holds (`dirs_enter`) and, for a walk without the big lock, only
 * when no name was renamed while the paths were made, so that a rename or a
 * chdir since, which the paths may not show, sends the call round again.
 * Returns 0, or CALL_AGAIN with nothing changed: a working directory whose new
 * path cannot be made, for want of a page or of room, moves to the new root as
 * well.
 */
static int32_t root_enter(const struct vfs_ref *ref, char *buf, const struct vfs_stamp *st)
{
    struct vfs_dirs_new to = {NULL, NULL, NULL, NULL, NULL};
    char *root = path_buf_get();
    int32_t rc = root ? cwd_global(buf) : -ENOMEM;

    if (root && vfs_node_path_unlocked(ref->mnt, ref->node, root, VFS_PATH_MAX) == 0) {
        to.root_name = vfs_text_copy(root);
        rc = rc == 0 ? path_strip(buf, root) : rc;
    } else {
        rc = rc == 0 ? -ENOENT : rc;
    }
    path_buf_put(root);
    if (st->path && !walk_seen_above_still(st->path)) {
        vfs_text_free(to.root_name);
        return CALL_AGAIN;
    }
    to.root = ref;
    to.path = rc == 0 ? buf : "/";
    to.cwd = rc == 0 ? NULL : ref;
    rc = dirs_enter(&to, st);
    if (rc == -ENOMEM) {
        to.root_name = NULL;
        to.path = "/";
        to.cwd = ref;
        rc = dirs_enter(&to, st);
    }
    return rc;
}

/** chroot(2) to the directory `ref`, which the caller holds and the walk `seen`
 * found without the big lock: the checks and the change of `chroot_locked`, or
 * CALL_LOCKED for a directory `dir_unlocked` leaves. */
static int32_t chroot_unlocked(const struct vfs_ref *ref, struct walk_seen *seen)
{
    struct vfs_stamp st;
    int32_t rc = dir_unlocked(ref) ? root_check(ref) : CALL_LOCKED;
    char *path;

    if (rc != 0) {
        return rc;
    }
    path = path_buf_get();
    vfs_stamp_init(&st, seen->seq, 1);
    st.path = seen;
    rc = path ? root_enter(ref, path, &st) : -ENOMEM;
    path_buf_put(path);
    return rc;
}

/** chroot(2) to the directory of the absolute canonical path in the page
 * `path`, which this writes over: the second try (`vfs_names_lock`). */
static int32_t chroot_locked(char *path)
{
    struct vfs_stamp st;
    struct vfs_ref ref;
    int32_t rc = vfs_resolve(0, path, 0, &ref, 0, 0);

    vfs_stamp_get(&st);
    if (rc == 0) {
        rc = root_check(&ref);
        if (rc == 0 && vfs_synth_vpath(ref.mnt, ref.node) && ref.node != ref.mnt->root) {
            struct vfs_ref empty;

            empty.mnt = vfs_memfd_mount();
            empty.node = empty.mnt->root;
            rc = root_enter(&empty, path, &st);
        } else if (rc == 0) {
            rc = root_enter(&ref, path, &st);
        }
        vfs_ref_release(&ref);
    }
    return rc == CALL_AGAIN ? vfs_call_again() : rc;
}

/**
 * chroot(2) takes path. Make the directory `path` names the calling process's
 * root: its absolute paths and the absolute targets of its symbolic links start
 * there, and `..` there stays there (fs/vfs.Readme.md).
 *
 * The refusals come in Linux's order: the path's own (ENOENT, ENOTDIR,
 * ELOOP, ENAMETOOLONG, EACCES on the way), then `root_check`'s. The working
 * directory stays where it is when it is inside the new root, and moves to
 * the new root when it is outside, since it is a path from the process's
 * root; Linux leaves it where it was either way. fork passes the root on
 * and exec keeps it. The root holds its mount against unmount, and its
 * directory: one that rmdir removes meanwhile stays the process's root,
 * empty, and no name can be made in it. On KRFFS, which counts no holds,
 * rmdir answers EBUSY in place of that (`vfs_leaf_root`).
 *
 * A /proc/PID/fdinfo becomes the root of the tmpfs of memfd_create, an
 * empty directory no name is ever made in and no path reaches. Linux's root
 * is the directory itself, which lists that process's descriptors while it
 * lives and nothing after; the sandbox that does this has a helper process
 * enter it, through CLONE_FS, and end.
 *
 * A directory of ext2, a tmpfs or an overlay is entered without the big lock
 * (`chroot_unlocked`).
 */
long sys_chroot(isr_params_t *params)
{
    if (!current_proc) {
        return -EFAULT;
    }
    return dir_from_user((const char __user *)SC_ARG(params, 0), chroot_unlocked, chroot_locked);
}

/**
 * swapon(2): add the swap area at the path of argument 0, a partition or a
 * file in Linux's swap format, with the flags of argument 1 (`swap_on`).
 * -EPERM for a caller without CAP_SYS_ADMIN, checked first, as on Linux.
 */
long sys_swapon(isr_params_t *params)
{
    const char __user *upath = (const char __user *)SC_ARG(params, 0);
    int flags = (int)SC_ARG(params, 1);
    char *path;
    int32_t rc;

    if (!proc_capable(current_proc, CAP_SYS_ADMIN)) {
        return -EPERM;
    }
    rc = path_from_user(AT_FDCWD, upath, &path);
    if (rc != 0) {
        return rc;
    }
    rc = swap_on(path, flags);
    path_buf_put(path);
    return rc;
}

/**
 * swapoff(2): take away the swap area at the path of argument 0, reading
 * its pages back into memory (`swap_off`). -EPERM for a caller without
 * CAP_SYS_ADMIN.
 */
long sys_swapoff(isr_params_t *params)
{
    const char __user *upath = (const char __user *)SC_ARG(params, 0);
    char *path;
    int32_t rc;

    if (!proc_capable(current_proc, CAP_SYS_ADMIN)) {
        return -EPERM;
    }
    rc = path_from_user(AT_FDCWD, upath, &path);
    if (rc != 0) {
        return rc;
    }
    rc = swap_off(path);
    path_buf_put(path);
    return rc;
}

/** Whether the working directory has lost its name (`vfs_dir_removed`), for a
 * caller without the big lock: asked under the record's lock, since a thread
 * that shares the directories (CLONE_FS) may chdir meanwhile and let the
 * directory go. */
static int cwd_nameless(void)
{
    struct fs_struct *fs = current_proc->fs;
    uint32_t flags = spin_lock_irqsave(&fs->lock);
    int gone = fs->cwd_mnt && vfs_dir_removed(fs->cwd_mnt, fs->cwd_node);

    spin_unlock_irqrestore(&fs->lock, flags);
    return gone;
}

/**
 * getcwd(2): copy the working directory's path from the process's root,
 * with its NUL, into the user's buffer in argument 0, of the size in
 * argument 1; the path's length with its NUL, as Linux's system call
 * returns, or -EFAULT for a NULL or bad buffer, -EINVAL for a size of 0,
 * -ERANGE for a path that does not fit, -ENOENT for a working directory that
 * was removed, or for one outside the root, which no path from the root
 * names, as the C libraries report Linux's "(unreachable)" path, or -ENOMEM
 * when no path page is to be had.
 *
 * The path is copied into a path page before the copy out, which may sleep
 * on a fault, and under its own lock (`proc_cwd_read`), since a thread that
 * shares the working directory (CLONE_FS) may chdir meanwhile, which frees a
 * long path's string. Needs no big lock.
 */
long sys_getcwd(isr_params_t *params)
{
    char __user *buf = (char __user *)SC_ARG(params, 0);
    uint32_t size = USER_LEN32(SC_ARG(params, 1));
    uint32_t cwd_len;
    char *cwd;
    int32_t rc;

    if (!current_proc) {
        return -ESRCH;
    }
    if (!buf) {
        return -EFAULT;
    }
    if (size == 0) {
        return -EINVAL;
    }
    cwd = path_buf_get();
    if (!cwd) {
        return -ENOMEM;
    }
    proc_cwd_read(current_proc, cwd);
    cwd_len = (uint32_t)k_strlen(cwd);
    if (cwd_outside(cwd) || cwd_nameless()) {
        rc = -ENOENT;
    } else if (cwd_len + 1 > size) {
        rc = -ERANGE;
    } else if (copy_to_user(buf, cwd, cwd_len + 1) != 0) {
        rc = -EFAULT;
    } else {
        rc = (int32_t)(cwd_len + 1);
    }
    path_buf_put(cwd);
    return rc;
}

/*
 * The attributes of a file as the stat calls gather them, before
 * `stat64_put` lays them out in the user's stat64 or `statx_from_kstat` in a
 * struct statx. The times are 64-bit seconds on every architecture: i386's
 * stat64 keeps the low 32 bits of each, and statx reports them whole.
 */
struct kstat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    int64_t st_size;
    uint32_t st_blksize;
    uint64_t st_blocks;
    int64_t st_atime;
    uint32_t st_atime_nsec;
    int64_t st_mtime;
    uint32_t st_mtime_nsec;
    int64_t st_ctime;
    uint32_t st_ctime_nsec;
    /* The id of the mount the file is on, as /proc/PID/mountinfo gives it,
     * which statx reports; 0 for an object on no mount of the table. */
    uint32_t st_mnt_id;
    /* The inode's generation, which a file handle carries; 0 on a type that
     * keeps none. stat64 and statx do not report it. */
    uint32_t st_gen;
    /* Whether a handle reopens the file (`handle_decodable`), read while its
     * mount was held: the number alone may be another mount's by now. */
    int st_reopens;
};

/** Whether the files of the mount `m` reopen from a handle: those of ext2 and
 * tmpfs (see `sys_name_to_handle_at`). The caller holds the mount. */
static int handle_decodable(const struct vfs_mount *m)
{
    const struct vfs_type *t = m ? vfs_mount_base(m)->type : NULL;

    return t == &vfs_ext2_type || t == &vfs_tmpfs_type;
}

/** Put in `kst` what it says of the mount `m` its file is on, which the caller
 * holds. */
static void kstat_mount(struct kstat *kst, const struct vfs_mount *m)
{
    kst->st_mnt_id = procfs_mount_id(m);
    kst->st_reopens = handle_decodable(m);
}

/**
 * Report the three times of a KRFFS node, whose header the caller read into
 * `head` (`krffs_node_head`), into a kstat. No read advances the access
 * time (`krffs_stamp_at` in fs/krffs.c): the file system is behind a
 * write-back page cache, and stamping an access time at every read would
 * dirty a page at every read. One set by utimensat is reported as it was
 * set.
 */
static void stat64_node_times(struct kstat *kst, const krffs_node_t *head)
{
    kst->st_atime = head->access_time.seconds;
    kst->st_atime_nsec = (uint32_t)head->access_time.nanoseconds;
    kst->st_mtime = head->modification_time.seconds;
    kst->st_mtime_nsec = (uint32_t)head->modification_time.nanoseconds;
    kst->st_ctime = head->attribute_change_time.seconds;
    kst->st_ctime_nsec = (uint32_t)head->attribute_change_time.nanoseconds;
}

/**
 * Report the boot time into a kstat, for a node with no history of its own: a
 * device, a /proc file, a pipe, a socket. It is `btime` of /proc/stat, and not
 * the time now, since a synthetic file whose modification time moved at every
 * stat would look freshly written to a program comparing times, as make does;
 * it moves only when the clock is set.
 */
static void stat64_boot_times(struct kstat *kst)
{
    int64_t boot = rtc_boot_epoch();

    kst->st_atime = boot;
    kst->st_mtime = boot;
    kst->st_ctime = boot;
    kst->st_atime_nsec = 0;
    kst->st_mtime_nsec = 0;
    kst->st_ctime_nsec = 0;
}

/** Give `kst` the identity of a read-only /proc file that is not a
 * process's: proc's device, a regular file of mode 0444, and the inode
 * `inode`. Returns 0, for `synth_stat` to return. */
static int32_t synth_proc_stat(struct kstat *kst, uint32_t inode)
{
    kst->st_dev = PROCFS_FSID;
    kst->st_mode = S_IFREG | 0444;
    kst->st_ino = inode;
    return 0;
}

/**
 * The identity of a node of /sys, `follow` taking a device's link for the
 * directory it leads to, whether or not its device is still there: what a
 * descriptor open on the node reports after the device has gone. A uevent's
 * size is 4096, as Linux gives every attribute file.
 */
static void synth_sys_identity(const struct vpath *vp, struct kstat *kst, int follow)
{
    kst->st_dev = SYSFS_FSID;
    if (vp->kind == VNODE_SYS_FILE) {
        kst->st_mode =
            S_IFREG | (vp->sysent == SYSFS_REG ? sysfs_node_mode(vp->syskey)
                                               : sysfs_attr_mode(vp->sysent, vp->procfile));
        kst->st_size = 4096;
        if (vp->sysent == SYSFS_PCI_DEVICE && vp->procfile >= SYSFS_PCI_RESOURCE0) {
            /* Both names of a BAR's file are root's and as long as the BAR. */
            kst->st_mode = S_IFREG | 0600u;
            kst->st_size = (int64_t)sysfs_pci_bar_size(
                vp->syskey, (vp->procfile - SYSFS_PCI_RESOURCE0) % SYSFS_PCI_BARS);
        }
        kst->st_ino = sysfs_ino(vp->sysent, vp->syskey, 1 + vp->procfile);
    } else if (vp->kind == VNODE_SYS_LINK && !follow && vp->sysreg) {
        kst->st_mode = 0120777; /* S_IFLNK | 0777 */
        kst->st_ino = sysfs_ino(SYSFS_REG, vp->sysreg, 0);
    } else if (vp->kind == VNODE_SYS_LINK && !follow) {
        kst->st_mode = 0120777; /* S_IFLNK | 0777 */
        kst->st_ino =
            sysfs_ino(vp->sysent, vp->syskey,
                      SYSFS_IS_BLOCK(vp->sysent) || vp->sysent == SYSFS_RFKILL ? 0xFF : 2);
    } else {
        kst->st_mode = S_IFDIR | 0555;
        kst->st_ino = sysfs_ino(vp->sysent, vp->syskey, 0);
    }
}

/** The identity of a node of /sys, as `synth_sys_identity` gives it, or
 * -ENOENT for a device that is not there. */
static int32_t synth_sys_stat(const struct vpath *vp, struct kstat *kst, int follow)
{
    if (SYSFS_KEYED(vp->sysent) && !sysfs_device_exists(vp->sysent, vp->syskey)) {
        return -ENOENT;
    }
    if (vp->kind == VNODE_SYS_FILE && vp->sysent == SYSFS_PCI_DEVICE &&
        !sysfs_pci_attr_present(vp->syskey, vp->procfile)) {
        return -ENOENT;
    }
    if (vp->kind == VNODE_SYS_FILE && !sysfs_attr_present(vp->sysent, vp->procfile)) {
        return -ENOENT;
    }
    synth_sys_identity(vp, kst, follow);
    return 0;
}

/** Whether `vp` is a node of /sys. */
static int synth_is_sys(const struct vpath *vp)
{
    return vp &&
           (vp->kind == VNODE_SYS_DIR || vp->kind == VNODE_SYS_LINK || vp->kind == VNODE_SYS_FILE);
}

/**
 * Copy `kst` out to the user's stat64 `st`: with the owner and group the
 * caller's user namespace maps them to (`uid_seen`), which every stat gives
 * the caller, and the times cut to the structure's longs. Returns 0 or
 * -EFAULT.
 */
static int32_t stat64_put(struct user_stat __user *st, const struct kstat *kst)
{
    struct user_stat u;

    k_memset(&u, 0, sizeof(u));
    u.st_dev = kst->st_dev;
    STAT_SET_INO(&u, kst->st_ino);
    u.st_mode = kst->st_mode;
    u.st_nlink = kst->st_nlink;
    u.st_uid = uid_seen(kst->st_uid);
    u.st_gid = gid_seen(kst->st_gid);
    u.st_rdev = kst->st_rdev;
    u.st_size = kst->st_size;
    u.st_blksize = kst->st_blksize;
    u.st_blocks = kst->st_blocks;
    u.st_atime = (unsigned long)kst->st_atime;
    u.st_atime_nsec = kst->st_atime_nsec;
    u.st_mtime = (unsigned long)kst->st_mtime;
    u.st_mtime_nsec = kst->st_mtime_nsec;
    u.st_ctime = (unsigned long)kst->st_ctime;
    u.st_ctime_nsec = kst->st_ctime_nsec;
    return copy_to_user(st, &u, sizeof(u)) != 0 ? -EFAULT : 0;
}

/**
 * The root directory's own three times, into a kstat.
 *
 * The root is a node like any other, and creating an entry in it stamps its
 * times, so it reports them as any directory does; a machine with no file
 * system mounted has nothing to report but the boot time. 0, or -EIO, with
 * the boot time, when the root's header cannot be read.
 */
static int32_t stat64_root_times(struct kstat *kst)
{
    krffs_node_t head;

    if (krffs_fs && krffs_fs->node) {
        if (krffs_node_head(krffs_fs->node, &head) != 0) {
            stat64_boot_times(kst);
            return -EIO;
        }
        stat64_node_times(kst, &head);
    } else {
        stat64_boot_times(kst);
    }
    return 0;
}

/**
 * Fill `kst` for the node `r` holds on a mount that is not the KRFFS root,
 * from the type's getattr; 0, or the getattr's error. The device is the one
 * `procfs_mount_dev` gives the mount's entry in the table, a bind mount
 * taking that of the mount it shows: the device numbers of the node the
 * mount was made from, or a number of the mount's own, so a program telling
 * files apart by (st_dev, st_ino) sees two mounts as two devices. A type
 * that does not count blocks reports the size in 512-byte blocks, rounded
 * up.
 */
static int32_t vfs_fill_stat64(struct kstat *kst, const struct vfs_ref *r)
{
    const struct vfs_mount *base = vfs_mount_base(r->mnt);
    struct vfs_stat st;
    int rc;
    int i;

    k_memset(&st, 0, sizeof(st));
    rc = vfs_getattr(r->mnt, r->node, &st);
    if (rc != 0) {
        return rc;
    }
    k_memset(kst, 0, sizeof(*kst));
    if (base->source_dev) {
        kst->st_dev = base->source_dev;
    } else {
        i = vfs_mount_index(base);
        if (i >= 0) {
            kst->st_dev = procfs_mount_dev(i, base);
        }
    }
    kst->st_mode = st.mode;
    kst->st_nlink = st.nlink;
    kst->st_uid = st.uid;
    kst->st_gid = st.gid;
    kst->st_rdev = st.rdev;
    kst->st_size = (long long)st.size;
    kst->st_blksize = 4096;
    kst->st_blocks = (long long)(st.blocks_known ? st.blocks : (st.size + 511) / 512);
    kst->st_ino = st.ino;
    kst->st_atime = st.atime_sec;
    kst->st_atime_nsec = (uint32_t)st.atime_nsec;
    kst->st_mtime = st.mtime_sec;
    kst->st_mtime_nsec = (uint32_t)st.mtime_nsec;
    kst->st_ctime = st.ctime_sec;
    kst->st_ctime_nsec = (uint32_t)st.ctime_nsec;
    kst->st_gen = st.generation_known ? st.generation : 0;
    return 0;
}

/**
 * Fill `kst` from the node `node` of the KRFFS boot root: its type and
 * permission bits, owner, group, size and times, the size in 512-byte
 * blocks, and the inode `krffs_node_ino` gives it. The root node is a
 * directory of mode 0755 whatever its stored mode says: no mkdir made it,
 * and a path can reach it through "..". 0, or -EIO when the node's header
 * cannot be read.
 */
static int32_t krffs_fill_stat64(struct kstat *kst, krffs_node_t *node)
{
    krffs_node_t head;

    k_memset(kst, 0, sizeof(*kst));
    if (krffs_node_head(node, &head) != 0) {
        return -EIO;
    }
    if (node == krffs_fs->node) {
        kst->st_mode = S_IFDIR | 0755;
    } else {
        kst->st_mode = krffs_mode_type(head.mode) | (head.mode & 07777);
    }
    kst->st_nlink = 1; /* KRFFS has no hard links */
    kst->st_uid = head.uid;
    kst->st_gid = head.gid;
    kst->st_size = (long long)head.data_size;
    kst->st_blksize = 4096;
    kst->st_blocks = (head.data_size + 511) / 512;
    kst->st_ino = krffs_node_ino(&head);
    stat64_node_times(kst, &head);
    return 0;
}

/* The stat of a descriptor, for a /proc/PID/fd/N followed; defined with
 * sys_fstat64. */
static int32_t fstat_getattr(fd_entry_t *e, struct kstat *kst);

int32_t fd_stat_ids(struct fd_entry *copy, uint32_t *mnt_id, uint64_t *ino)
{
    struct kstat kst;
    int32_t rc = fstat_getattr(copy, &kst);

    if (rc == 0) {
        *mnt_id = kst.st_mnt_id;
        *ino = kst.st_ino;
    }
    return rc;
}

/* The slaves' inodes, N below PTY_KERNEL_INDEX, end below the first of
 * devfs's registry (devfs.h). */
typedef char pts_ino_fits[PTS_INO_BASE + PTY_KERNEL_INDEX <= DEVFS_INO_SLOT_BASE ? 1 : -1];

/** Fill `kst` for an entry root made under /dev, `id` (devtree.h): its own
 * type, mode, owner, size and times, which a removed one keeps while it is
 * held; or -ENOENT. */
static int32_t synth_stat_made(int id, struct kstat *kst)
{
    struct devtree_attr a;

    if (devtree_attr(id, &a) != 0) {
        return -ENOENT;
    }
    kst->st_mode = a.mode;
    kst->st_ino = a.ino;
    kst->st_nlink = a.nlink;
    kst->st_uid = a.uid;
    kst->st_gid = a.gid;
    kst->st_size = (int64_t)a.size;
    kst->st_atime = a.atime;
    kst->st_atime_nsec = (uint32_t)a.atime_ns;
    kst->st_mtime = a.mtime;
    kst->st_mtime_nsec = (uint32_t)a.mtime_ns;
    kst->st_ctime = a.ctime;
    kst->st_ctime_nsec = (uint32_t)a.ctime_ns;
    return 0;
}

/** Fill `kst` for a directory of /dev that `vp` names, a row of its table
 * or an entry root made: a directory of /dev's mount with the row's inode,
 * or -ENOENT while the row is absent (`devfs_subdir_present`); a made
 * entry as `synth_stat_made` gives it. */
static int32_t synth_stat_dev_dir(const struct vpath *vp, struct kstat *kst)
{
    kst->st_dev = DEVFS_FSID;
    if (vp->kind == VNODE_DEV_MADE) {
        return synth_stat_made(vp->syskey, kst);
    }
    if (!devfs_subdir_present(vp->devdir)) {
        return -ENOENT;
    }
    kst->st_mode = S_IFDIR | 0755;
    kst->st_ino = synth_dev_dir_at(vp->devdir)->ino;
    return 0;
}

/** Give `kst` the owner of process `pid`'s node under /proc, for the mode
 * already in `st_mode`, as Linux's task_dump_owner does: the effective
 * IDs for a 0555 directory, or for any node of a dumpable process, and
 * root otherwise (`procfs_pid_owner`). BusyBox's ps and top read a
 * process's user from its directory's owner. */
static void synth_pid_owner(int pid, struct kstat *kst)
{
    uint32_t uid, gid;

    if (procfs_pid_owner(pid, kst->st_mode, &uid, &gid) == 0) {
        kst->st_uid = uid;
        kst->st_gid = gid;
    }
}

/** Return the type and permissions of a process directory under /proc.
 * Linux gives fd mode 0500, ns 0511 and the public directories 0555;
 * procfs_pid_owner uses these bits to choose the owner. */
static uint32_t synth_pid_dir_mode(const struct vpath *vp)
{
    if (vp->kind == VNODE_PROC_FD_DIR) {
        return S_IFDIR | 0500;
    }
    if (vp->kind == VNODE_PROC_NS_DIR) {
        return S_IFDIR | 0511;
    }
    return S_IFDIR | 0555;
}

/**
 * Whether /proc/`rpid`/fd/`fd`, or with `info` its fdinfo file, is there for
 * the caller, judged in the order of Linux's lookup: first its directory's
 * permission, the search of /proc/PID/fd by its mode and owner, or for
 * fdinfo Linux's ptrace check (`proc_fd_dir_access`), -EACCES; then -ENOENT
 * when the descriptor is not open (the check readlink makes, so stat and
 * readlink agree). An lstat of a link takes no check past the lookup, as
 * Linux's link inode has no permission or getattr of its own; following it
 * takes the ptrace check of Linux's `proc_pid_get_link`, with the
 * descriptor's copy (`procfs_fd_hold`). With `use_real` the checks go by the
 * real ids, as access(2)'s lookup does. Returns 0 when it is there.
 */
static int32_t synth_fd_visible(int rpid, int fd, int info, int use_real)
{
    uint32_t mode;
    int32_t rc;

    if (rpid < 0) {
        return -ENOENT;
    }
    rc = proc_fd_dir_access(info ? VNODE_PROC_FDINFO_DIR : VNODE_PROC_FD_DIR, rpid, CRED_X, NULL,
                            use_real);
    if (rc != 0) {
        return rc == -ESRCH ? -ENOENT : rc;
    }
    return procfs_fd_link_mode(rpid, fd, &mode) < 0 ? -ENOENT : 0;
}

/**
 * A copy of the descriptor the /proc/PID/fd/N link `vp` followed names, for
 * a followed stat, access, chmod, chown and utimensat, after the checks of
 * Linux's lookup and `proc_pid_get_link` (fs/proc/base.c): the search of the
 * fd directory by its mode and owner and the descriptor open
 * (`synth_fd_visible`), then the ptrace read check of the process, with which
 * the copy is taken (`procfs_fd_hold`), by the real ids with `use_real`, as
 * access(2) makes them. The caller gives the copy back with `fd_peek_drop`.
 * 0, -ENOENT or -EACCES.
 */
static int32_t proc_fd_follow(const struct vpath *vp, fd_entry_t *src, int use_real)
{
    int rpid = procfs_resolve_id(vp);
    int32_t rc = synth_fd_visible(rpid, vp->procfd, 0, use_real);

    return rc != 0 ? rc : procfs_fd_hold(rpid, vp->procfd, use_real, src);
}

/** The stat into `kst` of what the /proc/PID/fd/N link `vp` followed names,
 * with the big lock where an fstat of it needs that (`fstat_unlocked`): 0, an
 * error of `proc_fd_follow`, or the one of a mounted type's getattr. */
static int32_t proc_fd_follow_stat(const struct vpath *vp, struct kstat *kst, int use_real)
{
    fd_entry_t e;
    int32_t rc = proc_fd_follow(vp, &e, use_real);

    int big;

    if (rc == 0) {
        big = fstat_unlocked(&e) ? 0 : big_take();
        rc = fstat_getattr(&e, kst);
        big_give(big);
        fd_peek_drop(&e);
    }
    return rc;
}

/** The stat into `kst`, as `synth_stat_node` has begun it, of the namespace of
 * `kind` that a link of /proc/`rpid`/ns followed names: 0, or an error of
 * `procfs_ns_hold`. */
static int32_t proc_ns_follow_stat(int rpid, int kind, struct kstat *kst, int use_real)
{
    struct ns_common *c;
    int32_t rc = procfs_ns_hold(rpid, kind, use_real, &c);

    if (rc == 0) {
        kst->st_dev = NSFS_DEV;
        kst->st_mode = S_IFREG | 0444;
        kst->st_ino = c->inum;
        kst->st_nlink = 1;
        ns_put(c);
    }
    return rc;
}

/**
 * Fill `kst`, as `synth_stat_node` has begun it, for the link
 * /proc/`rpid`/fd/`fd` unfollowed. Its owner is the process's
 * (`synth_pid_owner`), and its mode is the one Linux's `tid_fd_update_inode`
 * gives from the descriptor's access: S_IFLNK with read and execute for the
 * owner when the descriptor reads, write and execute when it writes, and no
 * bit for an O_PATH one. Returns 0, or -ENOENT when the process or the
 * descriptor is gone.
 */
static int32_t proc_fd_link_stat(const struct vpath *vp, int rpid, struct kstat *kst)
{
    uint32_t mode;

    if (procfs_fd_link_mode(rpid, vp->procfd, &mode) != 0) {
        return -ENOENT;
    }
    kst->st_dev = PROCFS_FSID;
    kst->st_mode = mode;
    kst->st_ino = procfs_fd_link_ino(vp, rpid);
    synth_pid_owner(rpid, kst);
    return 0;
}

/**
 * The lookup of the /proc/PID/fd/N link `vp` unfollowed, for access(2) with
 * AT_SYMLINK_NOFOLLOW, lchown(2), and chmod(2) and utimensat(2) of the
 * link itself: `synth_fd_visible`'s checks, by the real ids with
 * `use_real`, then the link's attributes into `kst` (`proc_fd_link_stat`),
 * which the lookup also gives the descriptors open on the link
 * (`procfs_lookup_owner`), as Linux's `tid_fd_revalidate` sets its inode.
 * The calls make it before any check of their own, as Linux's walk ends
 * before the call begins. 0, -ENOENT or -EACCES.
 */
static int32_t proc_fd_link_lookup(const struct vpath *vp, struct kstat *kst, int use_real)
{
    int rpid = procfs_resolve_id(vp);
    int32_t rc = synth_fd_visible(rpid, vp->procfd, 0, use_real);

    if (rc != 0) {
        return rc;
    }
    k_memset(kst, 0, sizeof(*kst));
    kst->st_nlink = 1;
    kst->st_blksize = 4096;
    stat64_boot_times(kst);
    rc = proc_fd_link_stat(vp, rpid, kst);
    if (rc == 0) {
        procfs_lookup_owner(vp);
    }
    return rc;
}

/** Whether the file `procfile` of a process's directory takes a write,
 * mode 0644 as Linux gives it: oom_score_adj, the ID maps, setgroups,
 * comm, sched and autogroup. */
static int synth_proc_writable(int procfile)
{
    return procfile == SYNTH_PROC_OOM_ADJ || procfile == SYNTH_PROC_UID_MAP ||
           procfile == SYNTH_PROC_GID_MAP || procfile == SYNTH_PROC_SETGROUPS ||
           procfile == SYNTH_PROC_COMM || procfile == SYNTH_PROC_SCHED ||
           procfile == SYNTH_PROC_AUTOGROUP;
}

/**
 * Fill `kst`, as `synth_stat_node` has begun it, for the directory of a
 * process or thread that `vp` names, or for /proc/self or /proc/thread-self
 * unfollowed, a link.
 * A task directory has the links `procfs_task_links` counts, and an fd
 * directory the number of descriptors open as its size (`procfs_fd_count`),
 * as Linux's `proc_fd_getattr` gives it (fs/proc/fd.c:350-366). Returns 0,
 * or -ENOENT once the process or thread is gone. An unfollowed self link
 * has its attributes whether or not the mount's PID namespace sees the
 * caller, as Linux's link inode is made with the mount (fs/proc/self.c and
 * thread_self.c); only its text and its target need the caller.
 */
static int32_t synth_stat_pid_dir(const struct vpath *vp, struct kstat *kst, int follow, int id)
{
    kst->st_dev = PROCFS_FSID;
    if (synth_self_link(vp) && !follow) {
        kst->st_mode = 0120777; /* S_IFLNK | 0777 */
        kst->st_ino = synth_self_link(vp) == 1 ? procfs_ino_self() : procfs_ino_thread_self();
        return 0;
    }
    if (id < 0) {
        return -ENOENT;
    }
    kst->st_mode = synth_pid_dir_mode(vp);
    kst->st_ino = procfs_ino_node(vp, id);
    synth_pid_owner(id, kst);
    if (vp->kind == VNODE_PROC_TASK_DIR) {
        kst->st_nlink = procfs_task_links(id);
    }
    if (vp->kind == VNODE_PROC_FD_DIR) {
        int n = procfs_fd_count(id);

        if (n < 0) {
            return n;
        }
        kst->st_size = n;
    }
    return 0;
}

/** Stat one fixed directory of procfs. */
static int synth_proc_dir_stat(struct kstat *kst, uint32_t ino)
{
    kst->st_dev = PROCFS_FSID;
    kst->st_mode = S_IFDIR | 0555;
    kst->st_ino = ino;
    return 0;
}

/** Stat /proc/asound or /proc/bus, a directory of either, or one of their
 * files, `vp->pid` naming which as the classifier gives it. */
static int synth_sound_bus_stat(const struct vpath *vp, struct kstat *kst)
{
    switch (vp->kind) {
    case VNODE_PROC_ASOUND_DIR:
        return synth_proc_dir_stat(kst, procfs_ino_asound(-1, vp->pid));
    case VNODE_PROC_ASOUND:
        synth_proc_stat(kst, procfs_ino_asound(vp->pid, 0));
        kst->st_mode = S_IFREG | (uint32_t)asound_mode(vp->pid);
        return 0;
    case VNODE_PROC_BUS_DIR:
        return synth_proc_dir_stat(kst, procfs_ino_bus(-1, vp->pid));
    default:
        return synth_proc_stat(kst, procfs_ino_bus(vp->pid, 0));
    }
}

/** Stat an enabled message's directory or affinity file. */
static int synth_irq_stat(const struct vpath *vp, struct kstat *kst)
{
    if (vp->pid >= 0 && !procfs_irq_exists(vp->pid)) {
        return -ENOENT;
    }
    kst->st_dev = PROCFS_FSID;
    kst->st_mode =
        vp->kind == VNODE_PROC_IRQ_DIR ? S_IFDIR | 0555 : S_IFREG | (vp->procfile ? 0444 : 0644);
    kst->st_ino = procfs_ino_irq(vp->pid, vp->kind == VNODE_PROC_IRQ_DIR ? 0 : vp->procfile + 1);
    return 0;
}

/**
 * Fill `kst` with the attributes stat gives the /dev, /proc or /sys node
 * `vp`, a /proc link followed to what it names when `follow`. Returns 0, or
 * -ENOENT for a node that is not there, a process that has exited, a device
 * that is gone and a pty that is not allocated among them; -ENOTDIR for a
 * name under a node that is not a directory; or -EACCES for a descriptor's
 * entry under /proc/PID/fd the caller may not search, a link of it followed
 * or an entry under /proc/PID/fdinfo of a process the caller may not read
 * (`synth_fd_visible`), or for a followed namespace link of one.
 *
 * Each node has one link, 4096-byte blocks and the boot time for its times;
 * a task directory has the links `procfs_task_links` counts, and a pty
 * slave the access and modification times of its pty. A /proc file is a
 * regular file of mode 0444, root's unless it is a process's, whose files
 * and directories are owned as `synth_pid_owner` has it; oom_score_adj,
 * uid_map, gid_map and setgroups are their owner's to write, mode 0644, as
 * on Linux, and so is a /proc/sys file that can be written. A
 * descriptor's fdinfo file is 0444 (fs/proc/fd.c:383); /proc/disk is 0400,
 * as are a process's syscall, environ and auxv files; its mem file is 0600
 * and its fd directory 0500, whose size is the number of descriptors the
 * process has open (`procfs_fd_count`), as Linux's `proc_fd_getattr` gives
 * it (fs/proc/fd.c:350-366).
 *
 * The /proc links, /proc/self, a process's cwd, root and exe and its namespace
 * links, are links of mode 0777 when not followed, and a descriptor's link has
 * the mode `proc_fd_link_stat` gives it. A cwd, root or exe link comes here
 * only unfollowed, since the walk follows it; one the caller may not read is
 * there, as on Linux, and one of no process, or the exe of a process with no
 * program, is not. Followed, /proc/self is the process's directory, a namespace
 * link is nsfs's file of the namespace, and a descriptor's link is the stat of
 * the file the descriptor is open on (`synth_fd_stat`).
 *
 * A pty slave, /dev/pts/N, is a character device whose mode, owner and
 * group are kept on the pty, where the login server's chown and chmod put
 * them.
 */
static int32_t synth_stat_node(const struct vpath *vp, struct kstat *kst, int follow, int use_real)
{
    uint32_t mode = 0, rdev = 0, ino = 0;

    k_memset(kst, 0, sizeof(*kst));
    kst->st_nlink = 1;
    kst->st_blksize = 4096;
    stat64_boot_times(kst);

    switch (vp->kind) {
    case VNODE_DEV_DIR:
        (void)devfs_stat("", &mode, &rdev, &ino);
        kst->st_dev = DEVFS_FSID;
        kst->st_mode = mode;
        kst->st_ino = ino;
        return 0;
    case VNODE_DEV:
        if (devfs_stat(vp->name, &mode, &rdev, &ino) != 0 ||
            devfs_owner(vp->name, &kst->st_uid, &kst->st_gid) != 0) {
            return -ENOENT;
        }
        kst->st_dev = DEVFS_FSID;
        kst->st_mode = mode;
        kst->st_rdev = rdev;
        kst->st_ino = ino;
        return 0;
    case VNODE_PROC_DIR:
        kst->st_dev = PROCFS_FSID;
        kst->st_mode = S_IFDIR | 0555;
        kst->st_ino = procfs_ino_dir();
        return 0;
    case VNODE_PROC_CMDLINE:
        return synth_proc_stat(kst, procfs_ino_cmdline());
    case VNODE_PROC_NET_DIR:
    case VNODE_PROC_NET_STAT_DIR:
    case VNODE_PROC_SYSVIPC_DIR:
        kst->st_dev = PROCFS_FSID;
        kst->st_mode = S_IFDIR | 0555;
        kst->st_ino = vp->kind == VNODE_PROC_NET_DIR        ? procfs_ino_netdir()
                      : vp->kind == VNODE_PROC_NET_STAT_DIR ? procfs_ino_netstatdir()
                                                            : procfs_ino_sysvipcdir();
        return 0;
    case VNODE_PROC_NET_DEV:
        return synth_proc_stat(kst, procfs_ino_netdev());
    case VNODE_PROC_UPTIME:
        return synth_proc_stat(kst, procfs_ino_uptime());
    case VNODE_PROC_STAT_SYS:
        return synth_proc_stat(kst, procfs_ino_statsys());
    case VNODE_PROC_MEMINFO:
        return synth_proc_stat(kst, procfs_ino_meminfo());
    case VNODE_PROC_CPUINFO:
        return synth_proc_stat(kst, procfs_ino_cpuinfo());
    case VNODE_PROC_LOADAVG:
        return synth_proc_stat(kst, procfs_ino_loadavg());
    case VNODE_PROC_DISKSTATS:
        return synth_proc_stat(kst, procfs_ino_diskstats());
    case VNODE_PROC_VERSION:
        return synth_proc_stat(kst, procfs_ino_version());
    case VNODE_PROC_PARTITIONS:
        return synth_proc_stat(kst, procfs_ino_partitions());
    case VNODE_PROC_VMSTAT:
        return synth_proc_stat(kst, procfs_ino_vmstat());
    case VNODE_PROC_SLABINFO:
        return synth_proc_stat(kst, procfs_ino_slabinfo());
    case VNODE_PROC_SWAPS:
        return synth_proc_stat(kst, procfs_ino_swaps());
    case VNODE_PROC_LOCKS:
        return synth_proc_stat(kst, procfs_ino_locks());
    case VNODE_PROC_SYS_FILE: {
        int32_t rc = synth_proc_stat(kst, procfs_ino_sys(vp->sysent));

        kst->st_mode = S_IFREG | synth_sys_mode(vp->sysent);
        return rc;
    }
    case VNODE_PROC_SYS_DIR:
        kst->st_dev = PROCFS_FSID;
        kst->st_mode = S_IFDIR | 0555;
        kst->st_ino = procfs_ino_sys(vp->sysent);
        return 0;
    case VNODE_PROC_MOUNTS:
        return synth_proc_stat(kst, procfs_ino_mounts());
    case VNODE_PROC_AUDIO:
        return synth_proc_stat(kst, procfs_ino_audio());
    case VNODE_PROC_USB:
        return synth_proc_stat(kst, procfs_ino_usb());
    case VNODE_PROC_LOOP:
        return synth_proc_stat(kst, procfs_ino_loop());
    case VNODE_PROC_FILESYSTEMS:
        return synth_proc_stat(kst, procfs_ino_filesystems());
    case VNODE_PROC_DEVICES:
        return synth_proc_stat(kst, procfs_ino_devices());
    case VNODE_PROC_INTERRUPTS:
        return synth_proc_stat(kst, procfs_ino_interrupts());
    case VNODE_PROC_CONSOLE:
        return synth_proc_stat(kst, procfs_ino_console());
    case VNODE_PROC_NET_ROUTE:
        return synth_proc_stat(kst, procfs_ino_netroute());
    case VNODE_PROC_NET_ARP:
        return synth_proc_stat(kst, procfs_ino_netarp());
    case VNODE_PROC_NET_TCP:
        return synth_proc_stat(kst, procfs_ino_nettcp());
    case VNODE_PROC_NET_FILE:
        return synth_proc_stat(kst, procfs_ino_net(vp->procfile));
    case VNODE_PROC_SYSVIPC:
        return synth_proc_stat(kst, procfs_ino_sysvipc(vp->procfile));
    case VNODE_PROC_IRQ_DIR:
    case VNODE_PROC_IRQ_FILE:
        return synth_irq_stat(vp, kst);
    case VNODE_PROC_ACPI_DIR:
        return synth_proc_dir_stat(kst, procfs_ino_acpidir());
    case VNODE_PROC_ACPI_CALL:
        kst->st_dev = PROCFS_FSID;
        kst->st_mode = S_IFREG | 0600;
        kst->st_ino = procfs_ino_acpicall();
        return 0;
    case VNODE_PROC_FS_DIR:
        return synth_proc_dir_stat(kst, procfs_ino_fsdir());
    case VNODE_PROC_PRESSURE_DIR:
        return synth_proc_dir_stat(kst, procfs_ino_pressure(-1));
    case VNODE_PROC_ASOUND_DIR:
    case VNODE_PROC_ASOUND:
    case VNODE_PROC_BUS_DIR:
    case VNODE_PROC_BUS_INPUT:
        return synth_sound_bus_stat(vp, kst);
    case VNODE_SYS_DIR:
    case VNODE_SYS_LINK:
    case VNODE_SYS_FILE:
        return synth_sys_stat(vp, kst, follow);
    case VNODE_PROC_DISK:
        kst->st_dev = PROCFS_FSID;
        kst->st_mode = S_IFREG | 0400;
        kst->st_ino = procfs_ino_disk();
        return 0;
    case VNODE_PROC_CWD:
    case VNODE_PROC_ROOT:
    case VNODE_PROC_EXE: {
        char scratch[1];
        int rpid = procfs_resolve_id(vp);

        if (rpid < 0 ||
            (vp->kind == VNODE_PROC_EXE
                 ? procfs_readlink_exe(rpid, scratch, 0)
                 : procfs_readlink_dir(rpid, vp->kind == VNODE_PROC_ROOT, scratch, 0)) == -ENOENT) {
            return -ENOENT;
        }
        kst->st_dev = PROCFS_FSID;
        kst->st_mode = 0120777; /* S_IFLNK | 0777 */
        kst->st_ino = procfs_ino_node(vp, rpid);
        synth_pid_owner(rpid, kst);
        return 0;
    }
    case VNODE_PROC_NS_LINK: {
        int rpid = procfs_resolve_id(vp);

        if (rpid < 0) {
            return -ENOENT;
        }
        if (follow) {
            return proc_ns_follow_stat(rpid, vp->procfd, kst, use_real);
        }
        kst->st_dev = PROCFS_FSID;
        kst->st_mode = 0120777; /* S_IFLNK | 0777 */
        kst->st_ino = procfs_ino_node(vp, rpid);
        synth_pid_owner(rpid, kst);
        return 0;
    }
    case VNODE_PROC_PID:
    case VNODE_PROC_FD_DIR:
    case VNODE_PROC_FDINFO_DIR:
    case VNODE_PROC_TASK_DIR:
    case VNODE_PROC_NS_DIR:
        return synth_stat_pid_dir(vp, kst, follow, procfs_resolve_id(vp));
    case VNODE_PROC_FILE:
        if (procfs_resolve_id(vp) < 0) {
            return -ENOENT;
        }
        kst->st_dev = PROCFS_FSID;
        kst->st_mode = S_IFREG | 0444;
        kst->st_ino = procfs_ino_node(vp, procfs_resolve_id(vp));
        synth_pid_owner(procfs_resolve_id(vp), kst);
        if (synth_proc_writable(vp->procfile)) {
            kst->st_mode = S_IFREG | 0644;
        } else if (procfs_owner_mode(vp->procfile) != 0) {
            kst->st_mode = S_IFREG | procfs_owner_mode(vp->procfile);
        }
        return 0;
    case VNODE_PROC_FDINFO: {
        int rpid = procfs_resolve_id(vp);
        int32_t rc = synth_fd_visible(rpid, vp->procfd, 1, use_real);

        if (rc != 0) {
            return rc;
        }
        kst->st_dev = PROCFS_FSID;
        kst->st_mode = S_IFREG | 0444;
        kst->st_ino = procfs_ino_node(vp, rpid);
        synth_pid_owner(rpid, kst);
        return 0;
    }
    case VNODE_PROC_FD_LINK: {
        int rpid = procfs_resolve_id(vp);
        int32_t rc;

        if (follow) {
            return proc_fd_follow_stat(vp, kst, use_real);
        }
        rc = synth_fd_visible(rpid, vp->procfd, 0, use_real);
        return rc != 0 ? rc : proc_fd_link_stat(vp, rpid, kst);
    }
    case VNODE_PTS_DIR:
        kst->st_dev = pts_dev(vp->view.pts);
        kst->st_mode = S_IFDIR | 0755;
        kst->st_ino = PTS_INO_DIR;
        return 0;
    case VNODE_DEV_SUBDIR:
    case VNODE_DEV_MADE:
        return synth_stat_dev_dir(vp, kst);
    case VNODE_PTS: {
        struct pts_node pt;
        struct pts_numbers n;

        if (!pts_node_read(vp->pts_index, &pt)) {
            return -ENOENT;
        }
        pts_numbers_of(vp->pts_index, &n);
        kst->st_dev = n.dev;
        kst->st_mode = 0020000u | (uint32_t)(pt.mode & 0777u);
        kst->st_uid = pt.uid;
        kst->st_gid = pt.gid;
        kst->st_rdev = n.rdev;
        kst->st_ino = n.ino;
        kst->st_atime = pt.atime;
        kst->st_mtime = pt.mtime;
        return 0;
    }
    case VNODE_ENOTDIR:
        return -ENOTDIR;
    default:
        return procfs_ino_global(vp->kind) ? synth_proc_stat(kst, procfs_ino_global(vp->kind))
                                           : -ENOENT;
    }
}

/**
 * Fill `kst` for the node `vp` as a lookup of its path finds it
 * (`synth_stat_node`). A lookup that finds a file of /proc/<pid>, an fdinfo
 * file, a process's fd, fdinfo or task directory, or one of its links gives
 * the descriptors open on it the owner it reports, as Linux's walk sets
 * the owner of the inode they share (`procfs_lookup_owner`); the fstat of a
 * descriptor takes `synth_stat_node`, which sets nothing.
 */
static int32_t synth_stat(const struct vpath *vp, struct kstat *kst, int follow)
{
    int32_t rc = synth_stat_node(vp, kst, follow, 0);

    if (rc == 0) {
        procfs_lookup_owner(vp);
    }
    return rc;
}

/** Fill the inode attributes of a held proc directory. A public getattr of
 * an fd directory needs its original task to count the open files. */
static int32_t stat_held_proc_dir(const struct vpath *vp, const struct synth_owner *own,
                                  struct kstat *kst)
{
    int id = procfs_held_pid(own);
    int32_t rc = 0;

    k_memset(kst, 0, sizeof(*kst));
    stat64_boot_times(kst);
    kst->st_dev = PROCFS_FSID;
    kst->st_ino = own->ino;
    kst->st_mode = synth_pid_dir_mode(vp);
    kst->st_nlink = vp->kind == VNODE_PROC_TASK_DIR ? 2 : 1;
    kst->st_blksize = 4096;
    if (id >= 0) {
        rc = synth_stat_pid_dir(vp, kst, 1, id);
    } else if (vp->kind == VNODE_PROC_FD_DIR) {
        rc = -ENOENT;
    }
    if (vp->kind != VNODE_PROC_PID && vp->kind != VNODE_PROC_NS_DIR) {
        kst->st_uid = own->uid;
        kst->st_gid = own->gid;
    }
    return rc;
}

/** Read the attributes of the inode reached by a synthetic walk. */
static int32_t synth_stat_ref(const struct vfs_ref *ref, const struct vpath *vp, struct kstat *kst,
                              int follow)
{
    const struct synth_owner *own = vfs_proc_dir_owner(ref);

    return own ? stat_held_proc_dir(vp, own, kst) : synth_stat(vp, kst, follow);
}

/** Whether the synthetic node `vp` is a block device, a disk or a loop
 * device of /dev, as its stat reports it. */
static int synth_is_block(const struct vpath *vp)
{
    struct kstat kst;

    return synth_stat(vp, &kst, 0) == 0 && (kst.st_mode & S_IFMT) == S_IFBLK;
}

/**
 * Whether the node `r` a walk reached is a directory: 0, -ENOTDIR for
 * anything else, or the error reading the node gave. A /dev or /proc node is
 * judged by the stat `synth_stat` gives it, a /proc link followed when
 * `follow`, so /proc/self and a descriptor's link to a directory are
 * directories only when followed; a node of the KRFFS root by its mode and
 * the root itself by its identity; and a node of a mounted type by its
 * attributes. The caller need not hold the big lock, which is taken for a node
 * of a KRFFS and for what a followed descriptor needs it for.
 */
static int32_t ref_dir_check(const struct vfs_ref *r, int follow)
{
    const struct vpath *vp = vfs_synth_vpath(r->mnt, r->node);
    struct kstat kst;
    struct vfs_stat vst;
    int32_t rc;
    int big, dir;

    if (vp && vfs_proc_dir_owner(r)) {
        return 0;
    }
    big = !vp && !vfs_attrs_unlocked(r->mnt) ? big_take() : 0;
    if (vp) {
        rc = synth_stat(vp, &kst, follow);
        dir = rc == 0 && (kst.st_mode & S_IFMT) == S_IFDIR;
    } else if (mnt_is_root(r->mnt)) {
        dir = krffs_node_is_dir(r->node);
        rc = dir < 0 ? -EIO : 0;
    } else {
        rc = vfs_getattr(r->mnt, r->node, &vst);
        dir = rc == 0 && (vst.mode & S_IFMT) == S_IFDIR;
    }
    big_give(big);
    return rc != 0 ? rc : dir ? 0 : -ENOTDIR;
}

/**
 * Whether the name `leaf` in the held directory `parent`, which is not in
 * /dev or /proc, is a directory: 0, -ENOTDIR for anything else, a symbolic
 * link to a directory among them, since the link is not followed, or the
 * lookup's error, -ENOENT for a name that is not there. It is what a slash
 * after the last name asks of an unlink or a rename, which Linux judges by
 * the name itself.
 */
static int32_t leaf_dir_check(const struct vfs_ref *parent, const char *leaf)
{
    struct vfs_ref at;
    int32_t rc = parent->mnt->type->ops->lookup(parent->mnt, parent->node, leaf, &at.node);

    if (rc != 0) {
        return rc;
    }
    at.mnt = parent->mnt;
    rc = ref_dir_check(&at, 0);
    if (parent->mnt->type->ops->put) {
        parent->mnt->type->ops->put(parent->mnt, at.node);
    }
    return rc;
}

/** Hold the working directory for an empty pathname by its pair
 * (`vfs_resolve_cwd`), or walk its path when the pair is NULL. The caller
 * releases the walk as usual. */
static int32_t resolve_cwd(int walk, struct vfs_ref *ref)
{
    char *path;
    int rc = vfs_resolve_cwd(walk, ref);

    if (rc != 1)
        return rc;
    path = path_buf_get();
    if (!path)
        return -ENOMEM;
    cwd_page(path);
    rc = vfs_resolve(NULL, path, walk, ref, NULL, 0);
    path_buf_put(path);
    return rc;
}

/**
 * The node checked is the node returned, so a call that goes on with `ref` acts
 * on what was checked; execve opens its program and interpreters through it
 * (`exec_open` in `syscall_proc.c`), since a second walk could meet a symbolic
 * link replaced in between.
 */
int32_t resolve_named(const char *name, int walk, int dir, struct vfs_ref *ref)
{
    return name ? resolve_named_real(name, walk, dir, ref, NULL) : resolve_cwd(walk, ref);
}

int32_t resolve_named_real(const char *name, int walk, int dir, struct vfs_ref *ref, char *real)
{
    return resolve_named_entry(name, walk, dir, ref, real, NULL);
}

int32_t resolve_named_entry(const char *name, int walk, int dir, struct vfs_ref *ref, char *real,
                            struct vfs_name **entry)
{
    int32_t rc =
        vfs_resolve_entry(name, dir ? walk & ~VFS_WALK_NOFOLLOW : walk, ref, real, entry, NULL);

    if (rc == 0 && dir) {
        rc = ref_dir_check(ref, 1);
        if (rc != 0) {
            if (entry) {
                vfs_name_put(*entry);
                *entry = NULL;
            }
            if (walk & VFS_WALK_LOCK) {
                vfs_walk_unlock(ref->mnt);
            }
            vfs_ref_release(ref);
        }
    }
    return rc;
}

/**
 * The open with O_CREAT, which asks for a file, of a path that named a
 * directory by its end (`end`), which no file can be: -EISDIR once the
 * directories before its last name are walked, as Linux answers, and for a
 * last "." or "..", which names a directory that exists, -EEXIST under
 * O_EXCL; the walk's error, -ENOTDIR for a "." after a name that is not a
 * directory among them, comes first.
 */
static int32_t open_create_dir_end(const char *name, int flags, int end)
{
    char leaf[VFS_NAME_MAX + 1];
    struct vfs_ref ref;
    int32_t rc;

    if (end == PATH_END_SLASH && name[0] != '\0') {
        rc = vfs_resolve(0, name, VFS_WALK_PARENT, &ref, leaf, sizeof(leaf));
        if (rc == 0) {
            vfs_ref_release(&ref);
        }
        return rc != 0 ? rc : -EISDIR;
    }
    rc = resolve_named(name, 0, end, &ref);
    if (rc != 0) {
        return rc;
    }
    vfs_ref_release(&ref);
    return (flags & O_EXCL) ? -EEXIST : -EISDIR;
}

/** Write `v` in decimal after "#" into `buf` of 24 bytes, as Linux's
 * `d_tmpfile` names a file with no name by its inode number. */
static void tmpfile_leaf(char *buf, uint64_t v)
{
    char digits[21];
    int n = 0, i = 0;

    do {
        digits[n++] = (char)('0' + (int)(v % 10u));
        v /= 10u;
    } while (v != 0 && n < 20);
    buf[i++] = '#';
    while (n > 0) {
        buf[i++] = digits[--n];
    }
    buf[i] = '\0';
}

/** The file of `open_tmpfile` in the directory `dir` its walk found, whose
 * stamp is `stamp`, into `*node`: 0, CALL_AGAIN when what a path names
 * changed by the time the directory's lock was held, or the errors
 * `open_tmpfile` lists. */
static int32_t tmpfile_make(struct vfs_ref *dir, int flags, uint32_t mode,
                            const struct vfs_stamp *stamp, void **node)
{
    int32_t rc = ref_dir_check(dir, 0);

    if (rc == 0 && vfs_synth_vpath(dir->mnt, dir->node)) {
        rc = -EOPNOTSUPP;
    } else if (rc == 0 && vfs_mount_rdonly(dir->mnt)) {
        rc = -EROFS;
    } else if (rc == 0) {
        rc = cred_access_ref(dir, CRED_W | CRED_X, 0);
    }
    if (rc == 0 && mnt_is_root(dir->mnt)) {
        rc = -EOPNOTSUPP;
    }
    if (rc == 0) {
        vfs_node_lock(dir);
        rc = walk_handoff(stamp);
        if (rc == 0) {
            rc = vfs_tmpfile(dir->mnt, dir->node, mode_strip_umask(dir->mnt, mode), flags, node);
        }
        vfs_node_unlock(dir);
    }
    return rc;
}

/** What `tmpfile_make` made, `node`, held in `file` on the mount of `dir`,
 * whose entry it shares, with its attributes in `*st`, its name "#INO" in
 * `leaf` and the record of that name in `*entry`: 0, or a negative errno with
 * the file let go. */
static int32_t tmpfile_record(const struct vfs_ref *dir, void *node, struct vfs_ref *file,
                              struct vfs_stat *st, char leaf[24], struct vfs_name **entry)
{
    int32_t rc;

    file->mnt = dir->mnt;
    file->node = node;
    rc = vfs_getattr(file->mnt, node, st);
    if (rc == 0) {
        tmpfile_leaf(leaf, st->ino);
        rc = vfs_name_capture_deleted(dir, leaf, entry);
    }
    if (rc != 0) {
        vfs_ref_put(file);
    }
    return rc;
}

/** One try of `open_tmpfile_unlocked` in the directory `w` found, on a type
 * whose changes need no big lock, in the slot `*fd`, which is -1 once this
 * has published or freed it: the descriptor, a negative errno, CALL_AGAIN when
 * what the walk found changed, or CALL_LOCKED for another type. */
static int32_t tmpfile_open_in(struct file_walk *w, int *fd, int flags, uint32_t mode)
{
    struct vfs_name *entry = NULL;
    int slot = *fd;
    struct vfs_ref file;
    struct vfs_stat st;
    void *node = NULL;
    char leaf[24];
    int32_t rc;

    if (!mnt_writes_unlocked(w->ref.mnt)) {
        return CALL_LOCKED;
    }
    walk_gate(WALK_GATE_HANDOFF);
    rc = tmpfile_make(&w->ref, flags, mode, &w->st, &node);
    if (rc == 0) {
        rc = tmpfile_record(&w->ref, node, &file, &st, leaf, &entry);
    }
    if (rc != 0) {
        return rc;
    }
    vfs_ref_put(&w->ref);
    *fd = -1;
    rc = open_make_unlocked(&file, entry, slot, NULL, flags & ~O_TRUNC, &st);
    return rc == 0 ? open_install_unlocked(slot, NULL, flags, NULL) : rc;
}

/**
 * `open_tmpfile` for a caller without the big lock, of the path `raw`, which is
 * relative to `dirfd` or absolute, canonical and with its ending in `end`: the
 * descriptor, a negative errno, or CALL_LOCKED with nothing made, for
 * `open_tmpfile`. The file's path is the one its record gives.
 */
static int32_t open_tmpfile_unlocked(int dirfd, const char *raw, int flags, uint32_t mode, int end)
{
    int32_t rc = CALL_AGAIN;
    struct file_walk w;
    int fd, tries;

    if ((flags & O_DIRECT) || (flags & O_ACCMODE) == O_ACCMODE) {
        return CALL_LOCKED;
    }
    fd = fd_alloc(current_proc->fds);
    if (fd < 0) {
        return fd;
    }
    for (tries = 0; rc == CALL_AGAIN && tries < NAME_TRIES; tries++) {
        rc = file_walk(dirfd, raw, end || !(flags & O_NOFOLLOW), 0, &w);
        if (rc == 0) {
            rc = tmpfile_open_in(&w, &fd, flags, mode);
            vfs_cached_release(&w.ref);
        }
    }
    if (fd >= 0) {
        fd_free(current_proc->fds, fd);
    }
    return rc == CALL_AGAIN ? CALL_LOCKED : rc;
}

/**
 * The open with O_TMPFILE of the directory `name`, leading '/' stripped: a
 * new regular file with no name there, opened with `flags`, as Linux's
 * `do_tmpfile` and `vfs_tmpfile` make one (fs/namei.c in 6.12). The walk
 * follows a final link unless O_NOFOLLOW, and whatever O_NOFOLLOW says when
 * the path named a directory by its end, `end` (`path_names_dir`), as
 * Linux's walk follows a link before a trailing slash. Then come -ENOTDIR
 * for anything but a directory, -EOPNOTSUPP for /dev, /proc and /sys,
 * -EROFS on a read-only mount, the write and search permission on the
 * directory, -EOPNOTSUPP on the KRFFS root and on a type without
 * `tmpfile`, and the type's error, made under the directory's lock
 * (`vfs_node_lock`). The file's permission bits are those of `mode` less
 * the umask, and it is owned as a file `create` makes. Without O_EXCL the
 * file is linkable: linkat(2) may give it a name once, through
 * /proc/self/fd/N or AT_EMPTY_PATH. The description's record names "#INO"
 * in the directory, deleted from the start, so that /proc/PID/fd shows
 * "/dir/#INO (deleted)", as Linux's d_path shows such a file; inotify hears
 * of the open by that name. O_TRUNC has nothing to cut. The descriptor,
 * reserved before the walk as `do_open` reserves it, or -errno with
 * everything given back.
 */
static int32_t open_tmpfile(const char *name, int flags, uint32_t mode, int end)
{
    const void *keeps;
    struct vfs_name *entry = NULL;
    struct vfs_ref dir, file;
    struct vfs_stat st;
    struct vfs_stamp stamp;
    char leaf[24];
    char *path;
    void *node = NULL;
    uint32_t len;
    int32_t rc;
    int fd;

    fd = fd_alloc(current_proc->fds);
    if (fd < 0) {
        return fd;
    }
    keeps = vfs_walk_keeps_mark();
again:
    vfs_walk_keeps_back(keeps);
    rc = resolve_named(name, (flags & O_NOFOLLOW) && !end ? VFS_WALK_NOFOLLOW : 0, 0, &dir);
    if (rc != 0) {
        fd_free(current_proc->fds, fd);
        return rc;
    }
    walk_taken(&stamp, dir.mnt);
    rc = tmpfile_make(&dir, flags, mode, &stamp, &node);
    if (rc == CALL_AGAIN) {
        vfs_ref_release(&dir);
        goto again;
    }
    if (rc == 0) {
        rc = tmpfile_record(&dir, node, &file, &st, leaf, &entry);
    }
    path = rc == 0 ? path_buf_get() : NULL;
    if (rc == 0 && !path) {
        vfs_name_put(entry);
        vfs_ref_put(&file);
        rc = -ENOMEM;
    }
    if (rc != 0) {
        vfs_ref_release(&dir);
        fd_free(current_proc->fds, fd);
        return rc;
    }
    vfs_ref_put(&dir);
    len = (uint32_t)k_strlen(name);
    while (len > 0 && name[len - 1] == '/') {
        len--;
    }
    if (len + 1 + k_strlen(leaf) + 1 > VFS_PATH_MAX) {
        len = 0;
    }
    k_memcpy(path, name, len);
    if (len > 0) {
        path[len++] = '/';
    }
    k_memcpy(path + len, leaf, k_strlen(leaf) + 1);
    fd_slot(current_proc->fds, fd)->ofd->name = entry;
    fd_slot(current_proc->fds, fd)->ofd->watch_flags = OFD_WATCH_MADE;
    rc = open_install(&file, fd, path, flags & ~O_TRUNC, NULL);
    if (rc >= 0) {
        open_done(rc, path, flags & ~O_TRUNC);
    }
    path_buf_put(path);
    return rc;
}

/**
 * open(2), openat(2) and creat(2) of the path `name`, leading '/' stripped,
 * which named a directory by its end when `end` is not 0
 * (`path_names_dir`): such a path must reach a directory, so the open acts
 * as with O_DIRECTORY and follows a final symbolic link whatever O_NOFOLLOW
 * says, as Linux's does, and with O_CREAT, which asks for a file, it is
 * `open_create_dir_end`'s. An O_TMPFILE open is `open_tmpfile`'s. Any other
 * path is `do_open`'s. `reserved` is -1 or the pending slot of an
 * absolute open that already excluded O_PATH, O_TMPFILE, the legacy
 * devices and an O_CREAT directory ending, and goes straight to `open_file`.
 */
static int32_t open_named(const char *name, int flags, uint32_t mode, int end, int reserved)
{
    if (open_is_tmpfile(flags)) {
        return open_tmpfile(name, flags, mode, end);
    }
    if (end && (flags & (O_CREAT | O_PATH)) == O_CREAT) {
        return open_create_dir_end(name, flags, end);
    }
    if (end) {
        flags = (flags | O_DIRECTORY) & ~O_NOFOLLOW;
    }
    if (reserved >= 0) {
        return open_file(name, flags, mode, NULL, reserved);
    }
    return do_open(name, flags, mode, NULL);
}

/**
 * An O_PATH descriptor on the synthetic node `vp`. A directory is
 * FD_TYPE_SYNTH_DIR, as an open of it makes, and anything else
 * FD_TYPE_SYNTH_PATH, which keeps a copy of `vp` for fstat and fstatfs and
 * the owner a lookup last gave a /proc node whose inode keeps it
 * (`procfs_owner_keep`); the caller records its path (`synth_path_record`).
 * Nothing is opened: a device does not learn of it and a /proc file takes
 * no snapshot.
 *
 * The /proc links are classified, not resolved, so the O_NOFOLLOW choice is
 * made here: /proc/self is the process directory unless O_NOFOLLOW names the
 * link, and a /proc/PID/fd link follows its descriptor to the mounted or
 * synthetic object unless O_NOFOLLOW names the link itself. O_DIRECTORY on
 * anything but a directory is -ENOTDIR, and a node that is gone, a process
 * that exited among them, is -ENOENT.
 */
static int32_t synth_open_path(const struct vpath *vp, int flags)
{
    int follow = !(flags & O_NOFOLLOW);
    struct kstat kst;
    struct synth_path *copy;
    fd_entry_t *e;
    int fd;

    if (follow && vp->kind == VNODE_PROC_FD_LINK) {
        return proc_fd_open_path(vp, flags);
    }
    if (synth_stat(vp, &kst, follow) != 0) {
        return -ENOENT;
    }
    if ((kst.st_mode & S_IFMT) == S_IFDIR) {
        return synth_open_dir(vp, (flags & O_CLOEXEC) | O_PATH, NULL);
    }
    if (flags & O_DIRECTORY) {
        return -ENOTDIR;
    }
    copy = kzalloc(sizeof(*copy));
    if (!copy) {
        return -ENOMEM;
    }
    fd = fd_alloc(current_proc->fds);
    if (fd < 0) {
        kfree(copy);
        return fd;
    }
    copy->vp = *vp;
    procfs_owner_keep(&copy->own, vp);
    e = fd_slot(current_proc->fds, fd);
    e->type = FD_TYPE_SYNTH_PATH;
    e->node = NULL;
    e->sock = NULL;
    e->ops = NULL;
    e->priv = copy;
    e->dev = NULL;
    e->flags = FD_FLAG_PATH | ((flags & O_CLOEXEC) ? FD_FLAG_CLOEXEC : 0);
    fd_install(current_proc->fds, fd);
    return fd;
}

/**
 * An O_PATH descriptor on the node `ref` resolved to, on the KRFFS boot root
 * or a mounted type: a directory as FD_TYPE_DIR and anything else as
 * FD_TYPE_FILE, with FD_FLAG_PATH and neither access flag. The description
 * takes the resolution's hold and a reference on the mount, as an open's
 * does, and no handle, since the type's `open` does not run: a device node
 * of ext2 is not refused, and its last close runs no `release`. On a type
 * that keeps a node only while it is open, mounted KRFFS, the description
 * also takes a pin through the type's `pin`, which its last close drops, so
 * an unlink leaves the node to the descriptor as it would to an open one.
 * O_DIRECTORY on anything but a directory is -ENOTDIR. The reference
 * and `name_entry` are released on every error, a failed pin's among them.
 * On success the name record is installed before the descriptor is published.
 */
static int32_t path_install(struct vfs_ref *ref, struct vfs_name *name_entry, const char *name,
                            int flags)
{
    krffs_node_t *node = ref->node;
    int is_dir;
    int fd;

    if (mnt_is_root(ref->mnt)) {
        is_dir = krffs_node_is_dir(node);
        if (is_dir < 0) {
            vfs_name_put(name_entry);
            vfs_ref_release(ref);
            return -EIO;
        }
    } else {
        struct vfs_stat vst;
        int rc = vfs_getattr(ref->mnt, ref->node, &vst);

        if (rc != 0) {
            vfs_name_put(name_entry);
            vfs_ref_release(ref);
            return rc;
        }
        is_dir = (vst.mode & S_IFMT) == S_IFDIR;
    }
    if (!is_dir && (flags & O_DIRECTORY)) {
        vfs_name_put(name_entry);
        vfs_ref_release(ref);
        return -ENOTDIR;
    }
    fd = fd_alloc(current_proc->fds);
    if (fd < 0) {
        vfs_name_put(name_entry);
        vfs_ref_release(ref);
        return fd;
    }
    if (!mnt_is_root(ref->mnt)) {
        int rc = vfs_pin(ref->mnt, ref->node, &fd_slot(current_proc->fds, fd)->ofd->pin);

        if (rc != 0) {
            fd_free(current_proc->fds, fd);
            vfs_name_put(name_entry);
            vfs_ref_release(ref);
            return rc;
        }
    }
    return path_publish(ref, name_entry, name, flags, fd, is_dir);
}

static int32_t proc_fd_open_path_from(fd_entry_t *src, int flags);

/**
 * Open the object of a proc descriptor link with O_PATH and no device open.
 * Mounted files keep their inode through path_install; synthetic objects
 * keep the source description, which O_PATH cannot read or advance.
 * The big lock is taken for a file of a KRFFS alone. Return a descriptor or a
 * negative errno.
 */
static int32_t proc_fd_open_path(const struct vpath *vp, int flags)
{
    fd_entry_t src;
    int32_t rc;
    int big;

    rc = proc_fd_entry(vp, &src);
    if (rc != 0) {
        return rc;
    }
    big = src.node || ofd_big(src.ofd) ? big_take() : 0;
    rc = proc_fd_open_path_from(&src, flags);
    big_give(big);
    fd_peek_drop(&src);
    return rc;
}

/** `proc_fd_open_path` of the copy `src` of the descriptor its link names. */
static int32_t proc_fd_open_path_from(fd_entry_t *src, int flags)
{
    struct vfs_ref ref;
    char *page;
    struct vfs_mount *mnt;
    int32_t rc;
    int fd;

    rc = proc_fd_xdev(src, current_proc->walk_replay_mnt);
    if (rc != 0) {
        return rc;
    }
    if (fd_names_file(src)) {
        rc = held_file_ref(src->ofd, &ref);
        if (rc != 0) {
            return rc;
        }
        mnt = ref.mnt;
        fd = path_install(&ref, vfs_name_ref(src->ofd->name), opened_name(src->ofd, &page), flags);
        path_buf_put(page);
        vfs_walk_unlock(mnt);
        return fd;
    }
    if (src->type != FD_TYPE_SYNTH_DIR && src->type != FD_TYPE_SYNTH_PATH) {
        return -ENOENT;
    }
    if ((flags & O_DIRECTORY) && src->type != FD_TYPE_SYNTH_DIR) {
        return -ENOTDIR;
    }
    return proc_fd_share(src, flags | PROC_FD_SHARE_PATH);
}

/** `path_install` for the node `ref` of /dev, /proc or /sys, whose meaning
 * is `vp`, at the path `name`. The reference is released. */
static int32_t synth_path_install(struct vfs_ref *ref, const struct vpath *vp, const char *name,
                                  int flags)
{
    struct vpath vpc = *vp;
    int permanent = mount_permanent_at(ref->mnt);
    int32_t rc = vfs_proc_dir_owner(ref) ? synth_open_dir(&vpc, flags, vfs_proc_dir_owner(ref))
                                         : synth_open_path(&vpc, flags);

    synth_mount_record(rc, ref, &vpc, flags);
    vfs_ref_release(ref);
    synth_path_record(rc, &vpc, flags, permanent, name);
    return rc;
}

int32_t mount_open_root(struct vfs_mount *m, int flags)
{
    const struct vpath *vp;
    struct vfs_ref ref;
    int32_t rc = vfs_enter(m);
    int big;

    if (rc != 0) {
        return rc;
    }
    vp = vfs_synth_vpath(m, m->root);
    big = !vp && !vfs_mount_base(m)->type->reads_unlocked ? big_take() : 0;
    vfs_ns_lock(m);
    ref.mnt = m;
    ref.node = m->root;
    vfs_ref_hold(&ref);
    if (!vp) {
        rc = path_install(&ref, NULL, "", flags | O_PATH);
    }
    vfs_ns_unlock(m);
    if (vp) {
        rc = synth_path_install(&ref, vp, "", flags | O_PATH | O_NOFOLLOW);
    }
    big_give(big);
    return rc;
}

/**
 * open(2) and openat(2) with O_PATH: a descriptor that names the file at
 * `name`, leading '/' stripped, and opens nothing.
 *
 * Linux keeps O_DIRECTORY, O_NOFOLLOW and O_CLOEXEC beside O_PATH and drops
 * every other flag, so nothing is created or truncated. The directories on
 * the way need search permission and the file itself none. A symbolic link
 * at the end is followed unless O_NOFOLLOW, which names the link. The
 * descriptor serves fstat, fstatfs, fchdir, the *at calls as a directory
 * and with AT_EMPTY_PATH, the two duplications, F_GETFD, F_SETFD, F_GETFL
 * and close; read, write and the other calls on a descriptor are -EBADF.
 */
static int32_t open_path(const char *name, int flags, const struct handle_want *want)
{
    struct vfs_ref ref;
    struct vfs_name *entry = NULL;
    struct vfs_mount *locked;
    const struct vpath *vp;
    int walk = VFS_WALK_LOCK;
    int32_t rc;

    flags &= O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    if (flags & O_NOFOLLOW) {
        walk |= VFS_WALK_NOFOLLOW;
    }
    if (!fd_can_alloc(current_proc->fds)) {
        return -EMFILE;
    }
    rc = vfs_resolve_entry(name, walk, &ref, NULL, &entry, NULL);
    rc = rc == 0 ? handle_check(&ref, want) : rc;
    if (rc != 0) {
        vfs_name_put(entry);
        return rc;
    }
    locked = ref.mnt;
    vp = vfs_synth_vpath(ref.mnt, ref.node);
    if (vp) {
        vfs_walk_unlock(locked);
        vfs_name_put(entry);
        return synth_path_install(&ref, vp, name, flags);
    }
    rc = path_install(&ref, entry, name, flags);
    vfs_walk_unlock(locked);
    return rc;
}

static int synth_readlink(const struct vpath *vp, char *link);
static int32_t readlink_put(int n, char *link, char __user *ubuf, uint32_t bufsiz);
static int user_path_empty(const char __user *upath);

/** The target of the link `ref` that a walk found, which this gives back, into
 * `link`, a path page: its length with no NUL, or a negative errno, -EINVAL for
 * a file that is no link. The caller holds the big lock. May sleep. */
static int readlink_found(struct vfs_ref *ref, char *link)
{
    const struct vpath *svp = vfs_synth_vpath(ref->mnt, ref->node);
    const struct vfs_ops *ops = ref->mnt->type->ops;
    struct vpath vp;
    int n;

    if (!svp) {
        n = ops->readlink ? ops->readlink(ref->mnt, ref->node, link, VFS_PATH_MAX) : -EINVAL;
        vfs_ref_release(ref);
    } else {
        vp = *svp;
        vfs_ref_release(ref);
        n = synth_readlink(&vp, link);
    }
    return n;
}

/**
 * The core of readlink(2) and readlinkat(2): copy the target of the link at
 * `name`, leading '/' stripped, into the user's `ubuf` of `bufsiz` bytes,
 * cut to fit and with no NUL, as the call's contract has it; the bytes
 * copied, or a negative errno. musl's readlink returns the count as it is,
 * and its ttyname_r appends the NUL and takes a full buffer as truncation.
 *
 * The links are those of a mounted type that has them, read through the
 * type, and the synthetic ones: /proc/self, the number of the caller's
 * process as its PID namespace sees it, and /proc/thread-self, that number,
 * "/task/" and the calling thread's; a process's exe, cwd and root, its
 * namespace links, and its descriptors' links, which ttyname reads and
 * which are -EACCES to a caller that may not read the process's
 * descriptors; and a /sys device link, relative as Linux writes it. A
 * process that has exited, or a device that is gone, is -ENOENT.
 *
 * A NULL buffer or a size of 0 is -EINVAL, and so is a node that is not a
 * link. A path that named a directory by its end, `dir`, follows a final
 * link and must reach a directory (`resolve_named`), which is no link:
 * -EINVAL, as on Linux. The target is made in a path page, up to the
 * resolver's own bound, and no page to be had is -ENOMEM.
 */
static int32_t do_readlink(const char *name, char __user *ubuf, uint32_t bufsiz, int dir)
{
    struct vfs_ref ref;
    char *link;
    int kind;

    if (!ubuf || bufsiz == 0) {
        return -EINVAL;
    }
    kind = (int)resolve_named(name, VFS_WALK_NOFOLLOW, dir, &ref);
    if (kind != 0) {
        return kind;
    }
    if (dir) {
        vfs_ref_release(&ref);
        return -EINVAL;
    }
    link = path_buf_get();
    if (!link) {
        vfs_ref_release(&ref);
        return -ENOMEM;
    }
    return readlink_put(readlink_found(&ref, link), link, ubuf, bufsiz);
}

/**
 * The target of the synthetic link `vp` into `link`, a path page, with no
 * NUL: its length, -EINVAL for a node that is no link, or the error
 * `do_readlink` describes.
 */
static int synth_readlink(const struct vpath *vp, char *link)
{
    int n, pid;
    int kind = vp->kind;

    if (synth_self_link(vp)) {
        n = procfs_readlink_self(vp, link, VFS_PATH_MAX);
    } else if (kind == VNODE_DEV_MADE) {
        n = devtree_readlink(vp->syskey, link, VFS_PATH_MAX);
    } else if (kind == VNODE_PROC_FD_LINK) {
        pid = procfs_resolve_id(vp);
        n = pid < 0 ? -ENOENT : procfs_readlink_fd(pid, vp->procfd, link, VFS_PATH_MAX);
    } else if (kind == VNODE_PROC_NS_LINK) {
        pid = procfs_resolve_id(vp);
        n = pid < 0 ? -ENOENT : procfs_readlink_ns(pid, vp->procfd, link, VFS_PATH_MAX);
    } else if (kind == VNODE_PROC_EXE) {
        pid = procfs_resolve_id(vp);
        n = pid < 0 ? -ENOENT : procfs_readlink_exe(pid, link, VFS_PATH_MAX);
    } else if (kind == VNODE_PROC_CWD || kind == VNODE_PROC_ROOT) {
        pid = procfs_resolve_id(vp);
        n = pid < 0 ? -ENOENT
                    : procfs_readlink_dir(pid, kind == VNODE_PROC_ROOT, link, VFS_PATH_MAX);
    } else if (kind == VNODE_SYS_LINK) {
        n = synth_sys_readlink(vp, link, VFS_PATH_MAX);
    } else {
        n = -EINVAL;
    }
    return n;
}

/**
 * Finish a readlink: copy the `n` bytes of `link` that fit the user's
 * `ubuf` of `bufsiz` bytes and give the page back; the count, or `n` itself
 * when it is an errno, or -EFAULT.
 */
static int32_t readlink_put(int n, char *link, char __user *ubuf, uint32_t bufsiz)
{
    if (n >= 0 && (uint32_t)n > bufsiz) {
        n = (int)bufsiz;
    }
    if (n >= 0 && copy_to_user(ubuf, link, (uint32_t)n) != 0) {
        n = -EFAULT;
    }
    path_buf_put(link);
    return n;
}

/**
 * `do_readlink` for a caller without the big lock: a link that one walk finds
 * by a path absolute or relative to the working or a descriptor's directory
 * (`resolve_attrs`, `walk_text_begin`), whose `readlink` needs no lock of the
 * mount's (`vfs_attrs_unlocked`), or one of a KRFFS, read under the big lock,
 * or of /proc, /sys or /dev, as Linux's readlinkat walks a path under RCU first
 * and reads an ext2 link under no global lock (fs/stat.c:504-538,
 * fs/namei.c:2651-2653). A link a driver added to /sys is read from its node.
 * The count copied, a negative errno, or CALL_LOCKED with nothing done, for
 * `do_readlink`: a path that names a directory by its end among them.
 */
static int32_t readlink_unlocked(int dirfd, const char *raw, char __user *ubuf, uint32_t bufsiz)
{
    const struct vfs_ops *ops;
    const struct vpath *vp;
    struct unlocked_path up;
    struct vfs_ref ref;
    char *link;
    int dir = 0, big, n = -1;
    int32_t rc;

    rc = walk_text_begin(dirfd, raw, &dir, &up);
    if (rc != 0 || dir) {
        return rc != 0 ? rc : CALL_LOCKED;
    }
    rc = resolve_attrs(&up, VFS_WALK_NOFOLLOW, &ref, &big);
    if (rc != 0) {
        return rc == VFS_CACHED_MISS ? CALL_LOCKED : rc;
    }
    if (big) {
        vfs_attrs_unlock(ref.mnt);
    }
    link = path_buf_get();
    if (!link) {
        attrs_release(&ref, big);
        return -ENOMEM;
    }
    ops = ref.mnt->type->ops;
    vp = vfs_synth_vpath(ref.mnt, ref.node);
    if (!big && !vp) {
        n = ops->readlink ? ops->readlink(ref.mnt, ref.node, link, VFS_PATH_MAX) : -EINVAL;
        vfs_cached_release(&ref);
        return readlink_put(n, link, ubuf, bufsiz);
    }
    if (!big && vp->kind == VNODE_SYS_LINK && vp->sysreg) {
        n = ops->readlink_cached(ref.mnt, ref.node, link, VFS_PATH_MAX);
    }
    if (n < 0 && !big) {
        n = synth_readlink(vp, link);
    }
    if (!big) {
        vfs_cached_release(&ref);
    } else {
        n = readlink_found(&ref, link);
        bkl_exit();
    }
    return readlink_put(n, link, ubuf, bufsiz);
}

/**
 * The target of the link at the user's path `upath`, relative to `dirfd`,
 * into the user's `ubuf` of `bufsiz` bytes (`do_readlink`): without the big
 * lock where `readlink_unlocked` finishes it, and under it otherwise, both
 * from one copy of the path (`user_text`). The count copied or a negative
 * errno, -EINVAL first for no buffer.
 */
static int32_t readlink_path(int dirfd, const char __user *upath, char __user *ubuf,
                             uint32_t bufsiz)
{
    char *path, *raw;
    int dir, how, below;
    int32_t rc;

    if (!ubuf || bufsiz == 0) {
        return -EINVAL;
    }
    rc = user_text(upath, &raw);
    if (rc == 0 && !raw) {
        rc = -EFAULT;
    }
    if (rc != 0) {
        return rc;
    }
    below = text_is_below(raw);
    rc = bkl_held() ? CALL_LOCKED : readlink_unlocked(dirfd, raw, ubuf, bufsiz);
    if (rc != CALL_LOCKED) {
        path_buf_put(raw);
        return below_stands(dirfd, below, rc);
    }
    how = vfs_names_lock();
    rc = path_from_text_dir(dirfd, raw, &path, &dir);
    if (rc == 0) {
        rc = do_readlink(path_name(path), ubuf, bufsiz, dir);
        path_buf_put(path);
    }
    vfs_names_unlock(how);
    path_buf_put(raw);
    return below_stands(dirfd, below, rc);
}

/**
 * readlinkat(2) with an empty path: the target of the link the descriptor
 * `dirfd` is open on, an O_PATH descriptor opened with O_NOFOLLOW, into the
 * user's `ubuf` of `bufsiz` bytes, as `do_readlink` copies it.
 * steam-runtime-tools resolves each component of a path this way. A
 * descriptor on anything but a link, AT_FDCWD among them, is -ENOENT, as
 * on Linux; one not open is -EBADF.
 */
static int32_t fd_readlink(int dirfd, char __user *ubuf, uint32_t bufsiz)
{
    fd_entry_t *entry;
    struct vfs_mount *mnt;
    struct vfs_stat vst;
    char *link;
    int n;

    if (!ubuf || bufsiz == 0) {
        return -EINVAL;
    }
    if (dirfd == AT_FDCWD) {
        return -ENOENT;
    }
    entry = fd_get(current_proc->fds, dirfd);
    if (!entry) {
        return -EBADF;
    }
    if (entry->type == FD_TYPE_SYNTH_PATH && entry->priv) {
        link = path_buf_get();
        if (!link) {
            return -ENOMEM;
        }
        n = synth_readlink((const struct vpath *)entry->priv, link);
        return readlink_put(n == -EINVAL ? -ENOENT : n, link, ubuf, bufsiz);
    }
    if (entry->type != FD_TYPE_FILE || !entry->ofd || !entry->ofd->vmnt ||
        mnt_is_root(entry->ofd->vmnt)) {
        return -ENOENT;
    }
    mnt = entry->ofd->vmnt;
    n = vfs_getattr(mnt, entry->ofd->vnode, &vst);
    if (n != 0) {
        return n;
    }
    if ((vst.mode & S_IFMT) != 0120000u || !mnt->type->ops->readlink) { /* S_IFLNK */
        return -ENOENT;
    }
    link = path_buf_get();
    if (!link) {
        return -ENOMEM;
    }
    n = mnt->type->ops->readlink(mnt, entry->ofd->vnode, link, VFS_PATH_MAX);
    return readlink_put(n, link, ubuf, bufsiz);
}

/**
 * readlink(2): copy the target of the link at the user's path in argument 0
 * into the buffer in argument 1, of the size in argument 2 (`readlink_path`);
 * the bytes copied, or a negative errno, -EFAULT for a NULL path. The call
 * runs without the big lock, which `readlink_path` takes for what the name
 * cache leaves.
 */
long sys_readlink(isr_params_t *params)
{
    const char __user *upath = (const char __user *)SC_ARG(params, 0);

    if (!current_proc || !upath) {
        return -EFAULT;
    }
    return readlink_path(AT_FDCWD, upath, (char __user *)SC_ARG(params, 1),
                         USER_LEN32(SC_ARG(params, 2)));
}

/**
 * readlinkat(2): readlink(2) of a path relative to the directory descriptor
 * in argument 0, or to the working directory for AT_FDCWD; the path, the
 * buffer and its size are arguments 1 to 3. An empty path reads the link
 * the descriptor itself is open on (`fd_readlink`), as Linux does without
 * a flag, under the big lock but for a file `file_vfs_unlocked` admits; any
 * other runs without it where the name cache finishes it (`readlink_path`).
 */
long sys_readlinkat(isr_params_t *params)
{
    int dirfd = (int)SC_ARG(params, 0);
    const char __user *upath = (const char __user *)SC_ARG(params, 1);
    char __user *ubuf = (char __user *)SC_ARG(params, 2);
    uint32_t bufsiz = USER_LEN32(SC_ARG(params, 3));
    int32_t rc;
    int big;

    if (!current_proc || !upath) {
        return -EFAULT;
    }
    rc = user_path_empty(upath);
    if (rc == 0) {
        return readlink_path(dirfd, upath, ubuf, bufsiz);
    }
    if (rc < 0) {
        return rc;
    }
    big = !bkl_held() && !file_vfs_unlocked(fd_get(current_proc->fds, dirfd));
    if (big) {
        bkl_enter();
    }
    rc = fd_readlink(dirfd, ubuf, bufsiz);
    if (big) {
        bkl_exit();
    }
    return rc;
}

/** Whether the synthetic node `vp` is a link when not followed, by the mode
 * `synth_stat` gives it: a /proc link, a /sys device link or a link made
 * under /dev. */
static int synth_is_link(const struct vpath *vp)
{
    struct kstat lst;

    return synth_stat(vp, &lst, 0) == 0 && (lst.st_mode & 0170000u) == 0120000u;
}

/**
 * The second try of `stat_user_path`, from the prepared `pathbuf` with
 * directory ending `dir`: the attributes into `kst`, a final symbolic link
 * followed when `follow`; 0, or a negative errno: the walk's error for a
 * missing name or a directory on the way that is not one or may not be
 * searched, or -ENOTDIR for a path that names a directory by its end, which
 * follows a final link whatever `follow` says, and reaches anything else.
 *
 * The KRFFS root has a fixed identity, inode 1 and mode 0755, and times of
 * its own, which an entry made in it stamps, so that a program watching the
 * directory sees the change.
 *
 * The walk takes the lock of the mount it ends on, where the type asks for
 * one, and keeps it until the attributes are read: a node of a mounted
 * KRFFS volume is its offset, which a growing write that held the lock would
 * move, and a read at the offset the walk found would report whatever the
 * volume put there since.
 */
static int32_t stat64_locked(const char *pathbuf, int dir, int follow, struct kstat *kst)
{
    follow |= dir;
    k_memset(kst, 0, sizeof(*kst));

    {
        struct vfs_ref ref;
        const struct vpath *vp;
        int rc =
            vfs_resolve(0, pathbuf, VFS_WALK_LOCK | (follow ? 0 : VFS_WALK_NOFOLLOW), &ref, 0, 0);
        if (rc != 0) {
            return rc;
        }
        vp = vfs_synth_vpath(ref.mnt, ref.node);
        if (vp) {
            rc = synth_stat_ref(&ref, vp, kst, follow);
        } else if (!mnt_is_root(ref.mnt)) {
            rc = vfs_fill_stat64(kst, &ref);
        } else if ((krffs_node_t *)ref.node == krffs_fs->node) {
            kst->st_mode = S_IFDIR | 0755;
            kst->st_nlink = 1;
            kst->st_ino = 1;
            kst->st_blksize = 4096;
            rc = stat64_root_times(kst);
        } else {
            rc = krffs_fill_stat64(kst, (krffs_node_t *)ref.node);
        }
        vfs_walk_unlock(ref.mnt);
        vfs_ref_release(&ref);
        if (rc != 0) {
            return rc;
        }
    }

    return dir && (kst->st_mode & S_IFMT) != S_IFDIR ? -ENOTDIR : 0;
}

static int32_t stat_at_unlocked(int dirfd, const char *raw, int flags, struct kstat *kst,
                                int *root);
static int32_t stat_cached_path(struct unlocked_path *up, int dir, int follow, struct kstat *kst,
                                int *root);

static int stat_mount_root(const struct kstat *st);

/** The attributes of the file at the user's `path` into `kst`, a final symbolic
 * link followed when `follow`: the path is copied once and walked without the
 * big lock and, for what that leaves, walked again in its canonical form, under
 * the big lock while a KRFFS is mounted (`vfs_names_lock`). 0 or a negative
 * errno. */
static int32_t stat_user_path(const char __user *path, int follow, struct kstat *kst)
{
    char *raw, *full = NULL;
    int dir = 0, how;
    int32_t rc = user_text(path, &raw);

    if (rc != 0) {
        return rc;
    }
    rc = bkl_held() ? CALL_LOCKED
                    : stat_at_unlocked(AT_FDCWD, raw, follow ? 0 : AT_SYMLINK_NOFOLLOW, kst, NULL);
    if (rc == CALL_LOCKED) {
        how = vfs_names_lock();
        rc = path_from_text_dir(AT_FDCWD, raw, &full, &dir);
        if (rc == 0) {
            rc = stat64_locked(full, dir, follow, kst);
        }
        path_buf_put(full);
        vfs_names_unlock(how);
    }
    path_buf_put(raw);
    return rc;
}

/** stat64 and lstat64 of the user's `path` into `st` (`stat_user_path`), with
 * the owner and group the caller's user namespace sees: 0 or a negative errno,
 * -EFAULT for a NULL pointer or a copy that fails among them. */
static int32_t do_stat64(const char __user *path, struct user_stat __user *st, int follow)
{
    struct kstat kst;
    int32_t rc;

    if (!current_proc || !path || !st) {
        return -EFAULT;
    }
    rc = stat_user_path(path, follow, &kst);
    return rc != 0 ? rc : stat64_put(st, &kst);
}

/**
 * stat64(2), and stat(2) on x86-64: copy out the attributes of the file at
 * the user's path in argument 0, through a final symbolic link, to the
 * buffer in argument 1 (`do_stat64`); 0 or a negative errno. musl's stat
 * comes here on x86-64, and on i386 when statx is missing.
 */
long sys_stat64(isr_params_t *params)
{
    return do_stat64((const char __user *)SC_ARG(params, 0),
                     (struct user_stat __user *)SC_ARG(params, 1), 1);
}

/**
 * lstat64(2), and lstat(2) on x86-64: as stat64(2), but a final symbolic
 * link, on /proc or on a mounted type, is reported itself. A link the path
 * names as a directory by its end is followed either way
 * (`path_names_dir`).
 */
long sys_lstat64(isr_params_t *params)
{
    return do_stat64((const char __user *)SC_ARG(params, 0),
                     (struct user_stat __user *)SC_ARG(params, 1), 0);
}

/*
 * The struct statfs a statfs fills, as Linux writes it and musl reads it
 * (`struct user_statfs`, in the architecture's uabi.h). `f_bsize` is the
 * unit `f_blocks` and `f_bfree` count in. KRFFS has no blocks, so the unit
 * is chosen: 1024, the unit `df` prints in by default, so that `df` prints
 * the kernel's counts as they are.
 */

#define STATFS_BSIZE 1024u

/* The magic numbers statfs reports for the KRFFS boot root, for /proc,
 * /dev and /sys, and for the file systems Linux keeps the objects of pipes,
 * sockets, namespace files and other anonymous descriptors on; a mounted
 * volume, the tmpfs at /dev/shm among them, answers with its own statfs.
 * The synthetic ones have Linux's numbers, so a program that recognises
 * them finds what it expects; KRFFS has no assigned number and reports its
 * own name. */
#define STATFS_MAGIC_KRFFS 0x4B524646u /* "KRFF" */

#define STATFS_MAGIC_PROC 0x9FA0u

#define STATFS_MAGIC_DEVFS  0x1373u
#define STATFS_MAGIC_DEVPTS 0x1CD1u
#define STATFS_MAGIC_SYSFS  0x62656572u

#define STATFS_MAGIC_PIPEFS 0x50495045u
#define STATFS_MAGIC_SOCKFS 0x534F434Bu
#define STATFS_MAGIC_NSFS   0x6E736673u
#define STATFS_MAGIC_ANON   0x09041934u

/**
 * Copy out to `out` the statfs of the KRFFS boot root, of a synthetic
 * mount, or of the file system of a pipe, a socket or an anonymous
 * descriptor, by its `magic`; 0, or -EFAULT. A mounted volume answers from
 * its own statfs (`statfs_fill_mount`).
 *
 * Only the boot root has blocks: the size of its region and the usable
 * bytes of its free nodes, in units of STATFS_BSIZE. Every other magic
 * reports no blocks, which is what Linux reports for /proc, /dev and /sys
 * and for pipefs, sockfs, nsfs and the anonymous inode file system.
 * `f_files` and `f_ffree` are 0, which a reader takes as not counted, since
 * KRFFS keeps no count of inodes, and `f_namelen` is KRFFS's longest name
 * for all of them. `f_flags` is `flags`, what `statfs_flags` gives for the
 * mount the caller reached the node through, or 0 for none. The boot root's
 * answer needs the big lock, under which its free nodes change.
 */
static int32_t statfs_fill(struct user_statfs __user *out, uint32_t magic, uint32_t flags)
{
    struct user_statfs st;
    int i;

    k_memset(&st, 0, sizeof(st));
    st.f_type = magic;
    st.f_bsize = STATFS_BSIZE;
    st.f_frsize = STATFS_BSIZE;
    if (magic == STATFS_MAGIC_KRFFS) {
        st.f_blocks = krffs_total_bytes() / STATFS_BSIZE;
        st.f_bfree = krffs_free_bytes() / STATFS_BSIZE;
        st.f_bavail = st.f_bfree;
    }
    st.f_files = 0;
    st.f_ffree = 0;
    st.f_namelen = KRFFS_FILE_NAME_BUFFER_SIZE - 1;
    st.f_flags = flags;
    for (i = 0; i < 4; i++) {
        st.f_spare[i] = 0;
    }
    if (copy_to_user(out, &st, sizeof(st)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/* statfs's f_flags, Linux's ST_ values, which statvfs(3) gives as f_flag:
 * ST_VALID says the others are given. */
#define ST_RDONLY      0x0001u
#define ST_NOSUID      0x0002u
#define ST_NODEV       0x0004u
#define ST_NOEXEC      0x0008u
#define ST_SYNCHRONOUS 0x0010u
#define ST_VALID       0x0020u
#define ST_NOATIME     0x0400u
#define ST_NODIRATIME  0x0800u
#define ST_RELATIME    0x1000u
#define ST_NOSYMFOLLOW 0x2000u

/** The f_flags of a statfs through the mount `m` as the caller's mount
 * namespace sees it, Linux's `calculate_f_flags`: ST_VALID, the mount's own
 * flags and its file system's read-only and synchronous state; 0, which
 * leaves the C library to read /proc/mounts, for no mount. */
static uint32_t statfs_flags(const struct vfs_mount *m)
{
    static const uint32_t map[][2] = {
        {VFS_MS_NOSUID, ST_NOSUID},          {VFS_MS_NODEV, ST_NODEV},
        {VFS_MS_NOEXEC, ST_NOEXEC},          {VFS_MS_NOATIME, ST_NOATIME},
        {VFS_MS_NODIRATIME, ST_NODIRATIME},  {VFS_MS_RELATIME, ST_RELATIME},
        {VFS_MS_NOSYMFOLLOW, ST_NOSYMFOLLOW}};
    uint32_t own, f = ST_VALID, i;

    if (!m) {
        return 0;
    }
    own = vfs_mount_flags(m);
    for (i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (own & map[i][0]) {
            f |= map[i][1];
        }
    }
    if (vfs_mount_rdonly(m)) {
        f |= ST_RDONLY;
    }
    if (vfs_mount_base(m)->flags & VFS_MS_SYNCHRONOUS) {
        f |= ST_SYNCHRONOUS;
    }
    return f;
}

/** Copy out to `out` the statfs a file system type gave in `vs`, with the
 * f_flags `flags`, what `statfs_flags` gives for the mount, and the free blocks
 * only a privileged writer takes left out of `f_bavail`; 0, or -EFAULT. */
static int32_t statfs_put(struct user_statfs __user *out, const struct vfs_statfs *vs,
                          uint32_t flags)
{
    struct user_statfs st;

    k_memset(&st, 0, sizeof(st));
    st.f_type = vs->magic;
    st.f_bsize = vs->bsize;
    st.f_frsize = vs->bsize;
    st.f_blocks = vs->blocks;
    st.f_bfree = vs->bfree;
    st.f_bavail = vs->bfree > vs->reserved ? vs->bfree - vs->reserved : 0;
    st.f_files = vs->files;
    st.f_ffree = vs->ffree;
    st.f_namelen = vs->namelen;
    st.f_flags = flags;
    if (copy_to_user(out, &st, sizeof(st)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/**
 * The state of the mounted volume `m`, which the caller holds: its type's
 * statfs into `vs` and `statfs_flags` into `*flags`. 0 or the type's error. The
 * counts are read without the big lock on a type that sets `reads_unlocked`,
 * whose own locks keep them, as Linux's `ext2_statfs` reads its counters under
 * the superblock's `s_lock` (fs/ext2/super.c), and under it on any other.
 */
static int32_t statfs_of_mount(struct vfs_mount *m, struct vfs_statfs *vs, uint32_t *flags)
{
    int big = vfs_mount_base(m)->type->reads_unlocked ? 0 : big_take();
    int32_t rc = vfs_statfs(m, vs);

    *flags = statfs_flags(m);
    big_give(big);
    return rc;
}

/** Copy out to `out` the statfs of the mounted volume `m` (`statfs_of_mount`,
 * `statfs_put`); 0, the type's error, or -EFAULT. */
static int32_t statfs_fill_mount(struct user_statfs __user *out, struct vfs_mount *m)
{
    struct vfs_statfs vs;
    uint32_t flags;
    int32_t rc = statfs_of_mount(m, &vs, &flags);

    return rc != 0 ? rc : statfs_put(out, &vs, flags);
}

/** The magic of the mount a synthetic node of `kind` belongs to: that of a
 * mount of devpts, whose instance is `pts`, /dev's, /sys's or /proc's, or
 * KRFFS's for VNODE_KRFFS. */
static uint32_t statfs_magic_for(int kind, int pts)
{
    if (pts != 0) {
        return STATFS_MAGIC_DEVPTS;
    }
    if (kind == VNODE_DEV_DIR || kind == VNODE_DEV || kind == VNODE_PTS_DIR || kind == VNODE_PTS ||
        kind == VNODE_DEV_SUBDIR || kind == VNODE_DEV_MADE) {
        return STATFS_MAGIC_DEVFS;
    }
    if (kind == VNODE_KRFFS) {
        return STATFS_MAGIC_KRFFS;
    }
    if (kind == VNODE_SYS_DIR || kind == VNODE_SYS_LINK || kind == VNODE_SYS_FILE) {
        return STATFS_MAGIC_SYSFS;
    }
    return STATFS_MAGIC_PROC;
}

/** statfs of the canonical path in the path page `path`, which named a
 * directory by its end with `dir`, under the big lock: 0 with the copy made to
 * `out`, or a negative errno. */
static int32_t statfs_locked(const char *path, int dir, struct user_statfs __user *out)
{
    const struct vpath *vp;
    struct vfs_statfs vs;
    struct vfs_ref ref;
    uint32_t magic = STATFS_MAGIC_KRFFS, flags;
    int32_t rc = resolve_named(path, 0, dir, &ref);

    if (rc != 0) {
        return rc;
    }
    vp = vfs_synth_vpath(ref.mnt, ref.node);
    if (!vp && !mnt_is_root(ref.mnt)) {
        rc = statfs_of_mount(ref.mnt, &vs, &flags);
        vfs_ref_release(&ref);
        return rc != 0 ? rc : statfs_put(out, &vs, flags);
    }
    if (vp) {
        magic = statfs_magic_for(vp->kind, vp->view.pts);
    }
    flags = statfs_flags(ref.mnt);
    vfs_ref_release(&ref);
    return statfs_fill(out, magic, flags);
}

/** statfs of the path `raw`, copied once from the caller, without the big lock
 * but for the counts of a type that needs it (`statfs_of_mount`): 0 with the
 * copy made to `out`, a negative errno, or CALL_LOCKED with nothing done, for
 * `statfs_locked`. A node of /proc, /sys or /dev answers by what it is, which
 * never changes. */
static int32_t statfs_unlocked(const char *raw, struct user_statfs __user *out)
{
    const struct vpath *vp;
    struct vfs_statfs vs;
    struct file_walk w;
    uint32_t flags, magic;
    int32_t rc = file_walk(AT_FDCWD, raw, 1, VFS_WALK_TABLES, &w);

    if (rc != 0) {
        return rc == CALL_AGAIN ? CALL_LOCKED : rc;
    }
    vp = vfs_synth_vpath(w.ref.mnt, w.ref.node);
    if (vp) {
        magic = statfs_magic_for(vp->kind, vp->view.pts);
        flags = statfs_flags(w.ref.mnt);
        vfs_cached_release(&w.ref);
        return statfs_fill(out, magic, flags);
    }
    rc = statfs_of_mount(w.ref.mnt, &vs, &flags);
    vfs_cached_release(&w.ref);
    return rc != 0 ? rc : statfs_put(out, &vs, flags);
}

long ksys_statfs(const char __user *upath, struct user_statfs __user *out)
{
    char *raw = NULL, *path;
    int dir, how;
    int32_t rc = upath ? user_text(upath, &raw) : -EFAULT;

    if (rc != 0) {
        return rc;
    }
    rc = bkl_held() ? CALL_LOCKED : statfs_unlocked(raw, out);
    if (rc == CALL_LOCKED) {
        how = vfs_names_lock();
        rc = path_from_text_dir(AT_FDCWD, raw, &path, &dir);
        if (rc == 0) {
            rc = statfs_locked(path, dir, out);
            path_buf_put(path);
        }
        vfs_names_unlock(how);
    }
    path_buf_put(raw);
    return rc;
}

/** Whether `fstatfs_entry` of `e` needs the big lock: for a file, a directory
 * or a named pipe of the KRFFS boot root, whose free bytes it guards. The
 * others answer from what their description holds, or by their type's `statfs`
 * (`statfs_of_mount`). */
static int fstatfs_big(const fd_entry_t *e)
{
    const struct vfs_mount *m = e->ofd ? e->ofd->vmnt : NULL;

    return ((e->type == FD_TYPE_FILE || e->type == FD_TYPE_DIR) && !m) ||
           (m && mnt_is_root(m) &&
            (e->type == FD_TYPE_FILE || e->type == FD_TYPE_DIR || e->type == FD_TYPE_PIPE));
}

/** `ksys_fstatfs` of the open descriptor `e`, which the call holds, under the
 * big lock where `fstatfs_big` says. */
static long fstatfs_entry(fd_entry_t *e, struct user_statfs __user *out)
{
    const struct open_file *ofd = e->ofd;
    struct vfs_statfs vs;

    switch (e->type) {
    case FD_TYPE_FILE:
    case FD_TYPE_DIR:
    case FD_TYPE_PIPE:
        if (ofd && ofd->vmnt && !mnt_is_root(ofd->vmnt)) {
            return statfs_fill_mount(out, ofd->vmnt);
        }
        if (e->type == FD_TYPE_PIPE && !(ofd && ofd->vmnt)) {
            return statfs_fill(out, STATFS_MAGIC_PIPEFS, 0);
        }
        return statfs_fill(out, STATFS_MAGIC_KRFFS, statfs_flags(ofd ? ofd->vmnt : NULL));
    case FD_TYPE_PROC:
        return statfs_fill(out, procfs_fd_is_sys(e) ? STATFS_MAGIC_SYSFS : STATFS_MAGIC_PROC,
                           statfs_flags(ofd ? ofd->synth_mnt : NULL));
    case FD_TYPE_SYNTH_DIR: {
        const struct synth_dir *sd = (const struct synth_dir *)e->priv;

        return statfs_fill(out, sd ? statfs_magic_for(sd->kind, sd->view.pts) : STATFS_MAGIC_DEVFS,
                           statfs_flags(ofd ? ofd->synth_mnt : NULL));
    }
    case FD_TYPE_SYNTH_PATH: {
        const struct vpath *vp = (const struct vpath *)e->priv;

        return statfs_fill(out, vp ? statfs_magic_for(vp->kind, vp->view.pts) : STATFS_MAGIC_PROC,
                           statfs_flags(ofd ? ofd->synth_mnt : NULL));
    }
    case FD_TYPE_SOCKET:
    case FD_TYPE_UNIX:
        return statfs_fill(out, STATFS_MAGIC_SOCKFS, 0);
    case FD_TYPE_ANON:
        if (mq_fd_statfs(e, &vs)) {
            return statfs_put(out, &vs, 0);
        }
        return statfs_fill(out, nsfs_ns(e) ? STATFS_MAGIC_NSFS : STATFS_MAGIC_ANON, 0);
    case FD_TYPE_CONSOLE:
    case FD_TYPE_FRAMEBUFFER:
    case FD_TYPE_MOUSE:
    case FD_TYPE_DEVICE:
    case FD_TYPE_PTM:
        return statfs_fill(out, STATFS_MAGIC_DEVFS, statfs_flags(ofd ? ofd->synth_mnt : NULL));
    case FD_TYPE_PTS:
        return statfs_fill(out, statfs_magic_for(VNODE_PTS, PTS_INSTANCE(pty_slave_index(e))),
                           statfs_flags(ofd ? ofd->synth_mnt : NULL));
    case FD_TYPE_NONE:
    default:
        return -EBADF;
    }
}

long ksys_fstatfs(int fd, struct user_statfs __user *out)
{
    fd_entry_t *e = fd_get(current_proc->fds, fd);
    long rc;
    int big;

    if (!e) {
        return -EBADF;
    }
    big = fstatfs_big(e) ? big_take() : 0;
    rc = fstatfs_entry(e, out);
    big_give(big);
    return rc;
}

/**
 * statfs(2) as a 64-bit architecture has it: the path and the buffer, the
 * architecture's struct statfs.
 */
long sys_statfs(isr_params_t *params)
{
    if (!current_proc || !SC_ARG(params, 0) || !SC_ARG(params, 1)) {
        return -EFAULT;
    }
    return ksys_statfs((const char __user *)SC_ARG(params, 0),
                       (struct user_statfs __user *)SC_ARG(params, 1));
}

/** fstatfs(2) as a 64-bit architecture has it: the descriptor and the
 * buffer. */
long sys_fstatfs(isr_params_t *params)
{
    if (!current_proc || !SC_ARG(params, 1)) {
        return -EFAULT;
    }
    return ksys_fstatfs((int)SC_ARG(params, 0), (struct user_statfs __user *)SC_ARG(params, 1));
}

/**
 * statfs64(2) of a 32-bit architecture: the path, the caller's
 * sizeof(struct statfs64) and the buffer. The size is checked, and any
 * other is -EINVAL: a caller built against a different layout would
 * otherwise be handed bytes it would read as different fields.
 */
long sys_statfs64(isr_params_t *params)
{
    if (!current_proc || !SC_ARG(params, 0) || !SC_ARG(params, 2)) {
        return -EFAULT;
    }
    if (SC_ARG(params, 1) != sizeof(struct user_statfs)) {
        return -EINVAL;
    }
    return ksys_statfs((const char __user *)SC_ARG(params, 0),
                       (struct user_statfs __user *)SC_ARG(params, 2));
}

/** fstatfs64(2) of a 32-bit architecture: the descriptor, the caller's size
 * and the buffer; a size other than statfs64's is -EINVAL. */
long sys_fstatfs64(isr_params_t *params)
{
    if (SC_ARG(params, 1) != sizeof(struct user_statfs)) {
        return -EINVAL;
    }
    if (!current_proc || !SC_ARG(params, 2)) {
        return -EFAULT;
    }
    return ksys_fstatfs((int)SC_ARG(params, 0), (struct user_statfs __user *)SC_ARG(params, 2));
}

/** The first mount in the table that is no bind and has the device number `dev`
 * and that can be entered, entered for `vfs_leave`; NULL for none. Under the
 * tree lock no unmount is deciding, so a mount that stays is found. May
 * sleep. */
static struct vfs_mount *mount_of_dev(uint32_t dev)
{
    struct vfs_mount *found = NULL;
    int i;

    vfs_tree_lock();
    for (i = 0; !found && i < vfs_mount_slots(); i++) {
        struct vfs_mount *m = vfs_mount_at(i);

        if (m && vfs_mount_base(m) == m && procfs_mount_dev(i, m) == dev && vfs_enter(m) == 0) {
            found = m;
        }
    }
    vfs_tree_unlock();
    return found;
}

int ksys_ustat_counts(uint32_t dev, uint64_t *bfree, uint64_t *ffree)
{
    struct vfs_mount *m = mount_of_dev(dev);
    struct vfs_statfs vs;
    int big, rc = 0;

    if (!m) {
        return -EINVAL;
    }
    *bfree = 0;
    *ffree = 0;
    big = m->type->reads_unlocked ? 0 : big_take();
    if (mnt_is_root(m)) {
        *bfree = krffs_free_bytes() / STATFS_BSIZE;
    } else if (m->type->ops->statfs) {
        rc = vfs_statfs(m, &vs);
        if (rc == 0) {
            *bfree = vs.bfree;
            *ffree = vs.ffree;
        }
    }
    big_give(big);
    vfs_leave(m);
    return rc;
}

/* The struct ustat of the kernel's own ABI: 20 bytes on i686, 32 on x86-64,
 * whose f_tinode is a long. */
struct user_ustat {
    int32_t f_tfree;
    unsigned long f_tinode;
    char f_fname[6];
    char f_fpack[6];
};

/**
 * ustat(2): the device number and the buffer. The free blocks and inodes
 * of the file system on that device, truncated to the structure's fields
 * as Linux truncates them, and empty names; -EINVAL for a device with no
 * mounted file system (`ksys_ustat_counts`), -EFAULT for the buffer.
 */
long sys_ustat(isr_params_t *params)
{
    struct user_ustat u;
    uint64_t bfree;
    uint64_t ffree;
    int rc = ksys_ustat_counts((uint32_t)SC_ARG(params, 0), &bfree, &ffree);

    if (rc != 0) {
        return rc;
    }
    k_memset(&u, 0, sizeof(u));
    u.f_tfree = (int32_t)bfree;
    u.f_tinode = (unsigned long)ffree;
    return copy_to_user((void __user *)SC_ARG(params, 1), &u, sizeof(u)) != 0 ? -EFAULT : 0;
}

/* The longest type name sysfs(2) can match; a longer one matches none. */
#define SYSFS_TYPE_NAME_MAX 31

/**
 * sysfs(2): option 1 gives the index of the type named by the string at
 * the second argument, option 2 copies the name of the type whose index is
 * the second argument into the buffer at the third, and option 3 gives the
 * number of types, each in the order /proc/filesystems lists them
 * (`procfs_filesystem_at`). -EINVAL for any other option, an unknown name
 * or an index past the last; a name is read as a path is, so an empty one
 * is -ENOENT and one with no NUL in 4096 bytes -ENAMETOOLONG. The index is
 * an unsigned int, as Linux's `fs_name` takes it.
 */
long sys_sysfs(isr_params_t *params)
{
    char want[SYSFS_TYPE_NAME_MAX + 1];
    const char *name;
    int len;
    int i;

    switch ((int)SC_ARG(params, 0)) {
    case 1:
        len = strnlen_user((const char __user *)SC_ARG(params, 1), VFS_PATH_MAX);
        if (len < 0) {
            return len;
        }
        if (len == 0) {
            return -ENOENT;
        }
        if (len > SYSFS_TYPE_NAME_MAX) {
            return -EINVAL;
        }
        len = strncpy_from_user(want, (const char __user *)SC_ARG(params, 1), sizeof(want));
        if (len < 0) {
            return len == -ENAMETOOLONG ? -EINVAL : len;
        }
        for (i = 0; procfs_filesystem_at(i, &name) >= 0; i++) {
            if (name_is(name, want)) {
                return i;
            }
        }
        return -EINVAL;
    case 2:
        if ((uint32_t)SC_ARG(params, 1) > 0x7FFFFFFFu ||
            procfs_filesystem_at((int)SC_ARG(params, 1), &name) < 0) {
            return -EINVAL;
        }
        return copy_to_user((void __user *)SC_ARG(params, 2), name, k_strlen(name) + 1) != 0
                   ? -EFAULT
                   : 0;
    case 3:
        for (i = 0; procfs_filesystem_at(i, &name) >= 0; i++) {
        }
        return i;
    default:
        return -EINVAL;
    }
}

/**
 * Fill `kst`, which has the boot times, with the stat of the anonymous
 * descriptor `entry`, for `fstat_fill`: a message queue's is its file's, a
 * namespace's nsfs's file of the namespace, a dma-buf's size and distinct
 * inode, and any other's Linux's anonymous inode. Returns 0, or the error
 * of the queue's getattr.
 */
static int32_t fstat_anon(fd_entry_t *entry, struct kstat *kst)
{
    struct vfs_ref mq;

    if (mq_fd_ref(entry, &mq)) {
        return vfs_fill_stat64(kst, &mq);
    }
    kst->st_nlink = 1;
    kst->st_blksize = 4096;
    if (is_dma_buf_file(entry)) {
        struct dma_buf *buf = entry->priv;
        kst->st_mode = S_IFREG | 0600;
        kst->st_ino = buf->ino;
        kst->st_size = (int64_t)buf->size;
    } else if (nsfs_ns(entry)) {
        kst->st_dev = NSFS_DEV;
        kst->st_mode = S_IFREG | 0444;
        kst->st_ino = nsfs_ns(entry)->inum;
    } else {
        kst->st_mode = 0600;
    }
    return 0;
}

/** Read a directory inode for a descriptor permission check. */
static void fstat_synth_dir(const struct synth_dir *sd, struct kstat *kst)
{
    struct vpath vp;

    synth_dir_vpath(sd, &vp);
    if (sd && sd->own.kept) {
        (void)stat_held_proc_dir(&vp, &sd->own, kst);
    } else if (synth_stat_node(&vp, kst, 1, 0) != 0) {
        kst->st_mode = S_IFDIR | 0555;
        kst->st_nlink = 1;
        kst->st_blksize = 4096;
        kst->st_dev = PROCFS_FSID;
        if (synth_is_sys(&vp)) {
            synth_sys_identity(&vp, kst, 1);
        }
    }
}

/**
 * Fill `kst`, zeroed with the boot times, for the synthetic descriptor
 * `entry`, FD_TYPE_SYNTH_DIR or FD_TYPE_SYNTH_PATH, as `fstat_fill_attrs`
 * describes, with the owner its record keeps (`procfs_owner_keep`) when the
 * node's inode keeps one, and for a descriptor's link the mode the record
 * keeps too, which the last lookup of the link set.
 */
static void fstat_synth(fd_entry_t *entry, struct kstat *kst)
{
    const struct synth_owner *own = NULL;

    if (entry->type == FD_TYPE_SYNTH_DIR) {
        const struct synth_dir *sd = (const struct synth_dir *)entry->priv;
        fstat_synth_dir(sd, kst);
        return;
    } else {
        const struct synth_path *sp = (const struct synth_path *)entry->priv;
        const struct vpath *vp = sp ? &sp->vp : NULL;

        own = sp ? &sp->own : NULL;
        if (own && own->kept && (own->mode || own->node[0] == VNODE_PROC_FDINFO)) {
            k_memset(kst, 0, sizeof(*kst));
            stat64_boot_times(kst);
            kst->st_dev = PROCFS_FSID;
            kst->st_ino = own->ino;
            kst->st_mode = own->mode ? own->mode : S_IFREG | 0444u;
            kst->st_blksize = 4096;
            kst->st_nlink = 1;
        } else if (!vp || synth_stat_node(vp, kst, 0, 0) != 0) {
            int dev = vp && (vp->kind == VNODE_DEV || vp->kind == VNODE_PTS);

            k_memset(kst, 0, sizeof(*kst));
            stat64_boot_times(kst);
            kst->st_mode = dev ? 020600 : (S_IFREG | 0444); /* S_IFCHR | 0600 */
            kst->st_blksize = 4096;
            kst->st_dev = dev ? pts_dev(vp->view.pts) : PROCFS_FSID;
            if (synth_is_sys(vp)) {
                synth_sys_identity(vp, kst, 0);
            }
        }
    }
    if (own && own->kept) {
        kst->st_uid = own->uid;
        kst->st_gid = own->gid;
    }
    if (own && own->kept && own->mode != 0) {
        kst->st_mode = own->mode;
    }
}

/** The name under /dev of the device `entry` is open on, the console's
 * two, /dev/console and /dev/tty, among them; NULL for one on no device. */
static const char *fd_dev_name(fd_entry_t *entry)
{
    if (entry->type == FD_TYPE_CONSOLE) {
        return !entry->ofd || entry->ofd->tty_console ? "console" : "tty";
    }
    return entry->type == FD_TYPE_DEVICE ? devfs_fd_name(entry) : NULL;
}

/** Fill `kst`, zeroed with the boot times, for the console's descriptor
 * `entry`: what a stat of its node under /dev gives. */
static void fstat_console(fd_entry_t *entry, struct kstat *kst)
{
    const char *name = fd_dev_name(entry);
    uint32_t mode = 020666, rdev = 0, ino = 0; /* S_IFCHR | 0666 */

    (void)devfs_stat(name, &mode, &rdev, &ino);
    (void)devfs_owner(name, &kst->st_uid, &kst->st_gid);
    kst->st_mode = mode;
    kst->st_nlink = 1;
    kst->st_blksize = 4096;
    kst->st_dev = DEVFS_FSID;
    kst->st_rdev = rdev;
    kst->st_ino = ino;
}

/**
 * Fill `kst` with the attributes of what the descriptor `entry` is open on,
 * for fstat64, for fstatat64 and statx with AT_EMPTY_PATH, and for a
 * followed /proc/PID/fd link; 0, or the error of a mounted type's getattr.
 * Where the object has an identity of its own, a socket, a pipe, a device, a
 * /proc snapshot or a KRFFS node, the inode is that identity, the number the
 * descriptor's /proc/PID/fd link shows, so that a program can match the two.
 * An object without times of its own reports the boot time.
 *
 * A file or a directory of a mounted type is `vfs_fill_stat64`'s. The KRFFS
 * root directory has the identity a stat of "/" gives, inode 1, mode 0755
 * and the root's own times. A KRFFS node reports its attributes while
 * `fd_node_check` finds it live; a descriptor whose file went away by a
 * route that did not look for its holders reports only the boot times, and
 * reads nothing of a node that may be the free list's now.
 *
 * A network socket is a socket of mode 0666 whose inode is the socket's
 * own, the number /proc/net/tcp shows, and an AF_UNIX socket one of mode
 * 0777. A namespace descriptor is nsfs's file of the namespace, whose inode
 * is the namespace's, and a message queue's descriptor the queue's file in
 * the mqueue file system (`mq_fd_ref`), which a stat of /dev/mqueue/NAME
 * gives; any other anonymous descriptor, an eventfd, an epoll or a timerfd
 * among them, is Linux's anonymous inode, mode 0600 with no type bits
 * (`fstat_anon`). A pipe end is a FIFO of mode 0666 with the pipe's own
 * inode.
 *
 * A devfs device reports the identity a stat of its /dev path gives, the
 * mode included, and the console that of /dev/console, which ttyname
 * compares. A /proc file is a regular file of mode 0444 whose inode is that
 * of the path it was opened by; a file of a process, or an fdinfo file, is
 * owned as the last lookup of its path found it (`procfs_fd_owner`), the
 * open's own or a later stat's, as Linux's inode keeps the owner its
 * lookup set, and any other is root's; oom_score_adj, the user
 * namespace's maps and a file a privileged caller may write have mode 0644,
 * and a /sys file is on sysfs with a size of 4096.
 *
 * A /dev, /proc or /sys directory reports what a stat of its path gives,
 * from the descriptor's record of its kind, process and thread, a process's
 * fd directory the number of descriptors open as its size, or a bare
 * directory once its process has exited, which for an fd directory only the
 * callers of `fstat_fill` see, since `fstat_getattr` fails then. An O_PATH
 * descriptor on a synthetic leaf, or on a /proc link under O_NOFOLLOW,
 * reports what an lstat of its path gives while the node is there, and a
 * bare device or file once it is gone. Either kind of descriptor on a
 * process's fd, fdinfo or task directory, a file of /proc/<pid>, an fdinfo
 * file or a process's link reports the owner the last lookup of its node gave
 * (`procfs_owner_keep`), as Linux's fstat reads the inode's owner
 * (fs/stat.c:229), which only a lookup sets. A pty slave reports what a stat
 * of /dev/pts/N gives, which the /proc/self/fd link names, or a character
 * device of mode 0620 once its pty is gone. Anything else, a pty master, the
 * framebuffer or the mouse, is a character device of mode 0666 and size 0.
 */
static int32_t fstat_fill_attrs(fd_entry_t *entry, struct kstat *kst)
{
    if ((entry->type == FD_TYPE_FILE || entry->type == FD_TYPE_DIR) && entry->ofd &&
        entry->ofd->vmnt && !mnt_is_root(entry->ofd->vmnt)) {
        struct vfs_ref r;

        r.mnt = entry->ofd->vmnt;
        r.node = entry->ofd->vnode;
        return vfs_fill_stat64(kst, &r);
    }
    k_memset(kst, 0, sizeof(*kst));
    stat64_boot_times(kst);
    if (entry->type == FD_TYPE_DIR && entry->node == NULL) {
        kst->st_mode = S_IFDIR | 0755;
        kst->st_ino = 1;
        kst->st_nlink = 1;
        kst->st_blksize = 4096;
        return stat64_root_times(kst);
    } else if (entry->node) {
        int32_t rc = fd_node_check(entry);

        if (rc == -EIO) {
            return rc;
        }
        if (rc == 0) {
            return krffs_fill_stat64(kst, entry->node);
        }
    } else if (entry->type == FD_TYPE_SOCKET) {
        kst->st_mode = 0140666; /* S_IFSOCK | 0666 */
        kst->st_nlink = 1;
        kst->st_blksize = 4096;
        kst->st_ino = entry->sock ? entry->sock->inode : 0u;
    } else if (entry->type == FD_TYPE_UNIX) {
        kst->st_mode = 0140777; /* S_IFSOCK | 0777 */
        kst->st_nlink = 1;
        kst->st_blksize = 4096;
        kst->st_ino = entry->priv ? unix_inode(entry) : 0u;
    } else if (entry->type == FD_TYPE_ANON) {
        return fstat_anon(entry, kst);
    } else if (entry->type == FD_TYPE_PIPE) {
        pipe_t *pp = (pipe_t *)entry->priv;
        kst->st_mode = 010666; /* S_IFIFO | 0666 */
        kst->st_nlink = 1;
        kst->st_blksize = 4096;
        kst->st_ino = pp ? pp->inode : 0u;
    } else if (entry->type == FD_TYPE_DEVICE) {
        kst->st_mode = devfs_fd_mode(entry);
        devfs_fd_owner(entry, &kst->st_uid, &kst->st_gid);
        kst->st_nlink = 1;
        kst->st_blksize = 4096;
        kst->st_dev = DEVFS_FSID;
        kst->st_rdev = devfs_rdev(entry);
        kst->st_ino = devfs_fd_ino(entry);
    } else if (entry->type == FD_TYPE_PROC) {
        uint32_t uid, gid;
        int owned, perm;

        kst->st_mode = 0100444; /* S_IFREG | 0444 */
        kst->st_nlink = 1;
        kst->st_blksize = 4096;
        kst->st_dev = procfs_fd_is_sys(entry) ? SYSFS_FSID : PROCFS_FSID;
        kst->st_size = procfs_fd_is_sys(entry) ? 4096 : 0;
        kst->st_ino = procfs_fd_ino(entry);
        owned = procfs_fd_owner(entry, &uid, &gid);
        if (owned >= 0) {
            kst->st_uid = uid;
            kst->st_gid = gid;
        }
        perm = procfs_fd_writable(entry);
        if (perm != 0) {
            kst->st_mode = 0100000 | (uint32_t)perm; /* S_IFREG */
        } else if (owned == 1) {
            kst->st_mode = 0100644; /* S_IFREG | 0644 */
        }
    } else if (entry->type == FD_TYPE_CONSOLE) {
        fstat_console(entry, kst);
    } else if (entry->type == FD_TYPE_SYNTH_DIR || entry->type == FD_TYPE_SYNTH_PATH) {
        fstat_synth(entry, kst);
    } else if (entry->type == FD_TYPE_PTS) {
        struct vpath vp;
        k_memset(&vp, 0, sizeof(vp));
        vp.kind = VNODE_PTS;
        vp.pts_index = pty_slave_index(entry);
        if (synth_stat_node(&vp, kst, 1, 0) != 0) {
            kst->st_mode = 020620; /* S_IFCHR | 0620 */
            kst->st_nlink = 1;
            kst->st_blksize = 4096;
            kst->st_dev = DEVFS_FSID;
        }
    } else {
        kst->st_mode = 020666; /* S_IFCHR | 0666 */
        kst->st_nlink = 1;
        kst->st_blksize = 4096;
    }
    return 0;
}

/**
 * Fill `kst` as `fstat_fill_attrs` does, with the id of the mount the
 * object is on: the description's mount for a file or a directory of a
 * mounted type, the root's for the KRFFS root and its nodes, the /dev,
 * /proc or /sys mount held by a synthetic description, falling back to its
 * device when no mount was recorded, and none for a
 * pipe, a socket or an anonymous descriptor, which Linux keeps on internal
 * mounts that no mountinfo lists.
 */
static int32_t fstat_fill(fd_entry_t *entry, struct kstat *kst)
{
    int32_t rc = fstat_fill_attrs(entry, kst);

    if (rc != 0) {
        return rc;
    }
    if ((entry->type == FD_TYPE_FILE || entry->type == FD_TYPE_DIR) && entry->ofd &&
        entry->ofd->vmnt) {
        kstat_mount(kst, entry->ofd->vmnt);
    } else if (entry->node || (entry->type == FD_TYPE_DIR && entry->node == NULL)) {
        kst->st_mnt_id = procfs_mount_id(vfs_root_mount());
    } else if (entry->ofd && entry->ofd->synth_mnt) {
        kst->st_mnt_id = procfs_mount_id(entry->ofd->synth_mnt);
    } else {
        kst->st_mnt_id = procfs_synth_mount_id(kst->st_dev, NULL);
    }
    return 0;
}

/**
 * Fill `kst` for a stat of the descriptor `entry`, fstat64's, fstatat64's
 * and statx's with AT_EMPTY_PATH and a followed /proc/PID/fd link's, as
 * `fstat_fill` does; but -ENOENT for a descriptor on a process's fd
 * directory once the process is gone, as Linux's `proc_fd_getattr` fails
 * when `proc_readfd_count` finds no task (fs/proc/fd.c:291-292, 362-364).
 * Access checks, sync_file_range and cachestat read the inode without its
 * getattr on Linux, and call `fstat_fill` directly.
 */
static int32_t fstat_getattr(fd_entry_t *entry, struct kstat *kst)
{
    if (entry->priv && (entry->type == FD_TYPE_SYNTH_DIR || entry->type == FD_TYPE_SYNTH_PATH)) {
        const struct synth_owner *own;
        struct vpath vp;

        if (entry->type == FD_TYPE_SYNTH_DIR) {
            const struct synth_dir *sd = entry->priv;
            synth_dir_vpath(sd, &vp);
            own = &sd->own;
        } else {
            const struct synth_path *sp = entry->priv;
            vp = sp->vp;
            own = &sp->own;
        }
        if (own->kept && synth_dir_of_proc(vp.kind)) {
            int32_t rc = stat_held_proc_dir(&vp, own, kst);
            kst->st_mnt_id = procfs_synth_mount_id(PROCFS_FSID, fd_mount(entry));
            return rc;
        }
        if (vp.kind == VNODE_PROC_FD_DIR && procfs_resolve_id(&vp) < 0) {
            return -ENOENT;
        }
    }
    return fstat_fill(entry, kst);
}

/**
 * Validate sync_file_range's descriptor, range and inode kind, in Linux's
 * order, then flush the file's data for WRITE (bit 1) as fdatasync does
 * (`sync_entry`). All writes here finish synchronously, so the WAIT_BEFORE
 * and WAIT_AFTER bits need no separate wait. Returns 0, -EBADF for an
 * absent or O_PATH descriptor, -EINVAL for flags outside 0..7 or a
 * negative or overflowing range, -ESPIPE for an inode other than a regular
 * file, directory, block device or symlink, or a flush error.
 */
long ksys_sync_file_range(int fd, int64_t off, int64_t len, uint32_t flags)
{
    fd_entry_t *entry;
    struct kstat st;
    uint32_t kind;
    long rc;

    if (!current_proc) {
        return -ESRCH;
    }
    entry = fd_get(current_proc->fds, fd);
    if (!entry || (entry->flags & FD_FLAG_PATH)) {
        return -EBADF;
    }
    if ((flags & ~7u) || off < 0 || len < 0 || off > 0x7FFFFFFFFFFFFFFFll - len) {
        return -EINVAL;
    }
    rc = fstat_fill(entry, &st);
    if (rc != 0) {
        return rc;
    }
    kind = st.st_mode & S_IFMT;
    if (kind != S_IFREG && kind != S_IFDIR && kind != S_IFBLK && kind != 0120000u) {
        return -ESPIPE;
    }
    if (!(flags & 2u)) {
        return 0;
    }
    return sync_entry(entry, vfs_fdatasync);
}

/** sync_file_range(2) with one register each for its 64-bit range. */
long sys_sync_file_range(isr_params_t *params)
{
    return ksys_sync_file_range((int)SC_ARG(params, 0), (int64_t)SC_ARG(params, 1),
                                (int64_t)SC_ARG(params, 2), (uint32_t)SC_ARG(params, 3));
}

/**
 * fstat64(2), and fstat(2) on x86-64: copy out the attributes of what the
 * descriptor in argument 0 is open on (`fstat_fill`), an O_PATH
 * descriptor's included, to the user's buffer in argument 1, with the
 * owner and group the caller's user namespace sees; 0, -EBADF for a
 * descriptor that is not open, -EFAULT for a NULL or bad buffer, or the
 * error of a mounted type's getattr. The call holds the big lock unless
 * `fstat_unlocked` says it needs none; i386's fstat calls come here too
 * (arch/x86_64/ia32_fs.c).
 */
long sys_fstat64(isr_params_t *params)
{
    int32_t rc;
    int fd = (int)SC_ARG(params, 0);
    struct user_stat __user *st = (struct user_stat __user *)SC_ARG(params, 1);
    struct kstat kst;
    fd_entry_t *entry;
    int big;

    if (!current_proc || !st) {
        return -EFAULT;
    }
    entry = fd_get(current_proc->fds, fd);
    if (!entry) {
        return -EBADF;
    }
    big = fstat_unlocked(entry) ? 0 : big_take();
    rc = fstat_getattr(entry, &kst);
    big_give(big);
    if (rc != 0) {
        return rc;
    }
    return stat64_put(st, &kst);
}

/**
 * Whether the user's path is the empty string, which with AT_EMPTY_PATH names
 * the descriptor a call is given rather than a file below it. A NULL path
 * counts as empty, as it does on Linux since 6.11. Returns 1, 0 or -EFAULT.
 */
static int user_path_empty(const char __user *upath)
{
    char c;

    if (!upath) {
        return 1;
    }
    if (copy_from_user(&c, upath, 1) != 0) {
        return -EFAULT;
    }
    return c == '\0';
}

/** Fill `kst` for the node `ref` holds, under its mount's lock: what
 * `fstatat_path` does once it has walked. */
static int32_t ref_stat(struct vfs_ref *ref, int follow, struct kstat *kst)
{
    const struct vpath *svp = vfs_synth_vpath(ref->mnt, ref->node);
    int32_t rc;

    if (svp) {
        /* A followed /proc/PID/fd link has its file's mount already. */
        rc = synth_stat_ref(ref, svp, kst, follow);
        if (rc == 0 && kst->st_mnt_id == 0) {
            kst->st_mnt_id = procfs_synth_mount_id(kst->st_dev, ref->mnt);
        }
        return rc;
    }
    rc = mnt_is_root(ref->mnt) ? krffs_fill_stat64(kst, (krffs_node_t *)ref->node)
                               : vfs_fill_stat64(kst, ref);
    kstat_mount(kst, ref->mnt);
    return rc;
}

/**
 * Fill `kst` for the absolute canonical path `path`, a final symbolic link
 * followed when `follow`: the path half of fstatat64. The KRFFS root has the
 * fixed identity `stat` reports for it, and a /proc link is reported as a
 * link when it is not followed. The walk keeps the lock of the mount it ends
 * on until the attributes are read, as `do_stat64`'s does, and for the same
 * reason.
 */
static int32_t fstatat_path(const char *path, int follow, struct kstat *kst)
{
    struct vfs_ref ref;
    int32_t rc;

    k_memset(kst, 0, sizeof(*kst));
    if (path && names_tree_root(path) && vfs_root_mount()->type == &vfs_krffs_type) {
        kst->st_mode = S_IFDIR | 0755;
        kst->st_ino = 1;
        kst->st_nlink = 1;
        kst->st_blksize = 4096;
        kst->st_mnt_id = procfs_mount_id(vfs_root_mount());
        return stat64_root_times(kst);
    }
    rc = resolve_named(path, VFS_WALK_LOCK | (follow ? 0 : VFS_WALK_NOFOLLOW), 0, &ref);
    if (rc != 0) {
        return rc;
    }
    rc = ref_stat(&ref, follow, kst);
    vfs_walk_unlock(ref.mnt);
    vfs_ref_release(&ref);
    return rc;
}

/**
 * The attributes fstatat64 and statx report for the path `raw`, the text
 * `user_text` copied from the caller, NULL for a NULL path, and `flags`,
 * into `kst`, whose flags the caller has checked.
 *
 * The path resolves as openat's does: absolute, or relative to the working
 * directory for AT_FDCWD or to the directory `dirfd` is open on (see
 * copy_path_at). AT_SYMLINK_NOFOLLOW reports a final symbolic link itself,
 * but not one the path names as a directory by a trailing slash, "." or
 * "..", which is followed, as Linux's walk does; a path that names a
 * directory by its end and reaches anything else is -ENOTDIR.
 * With AT_EMPTY_PATH an empty or null path reports the object `dirfd` refers
 * to, whatever it is, as fstat64 does, or the working directory for
 * AT_FDCWD. Returns 0 or a negative errno.
 */
static int32_t stat_at_text(int dirfd, const char *raw, int flags, struct kstat *kst)
{
    int follow = !(flags & AT_SYMLINK_NOFOLLOW);
    char *pathbuf;
    int empty = (flags & AT_EMPTY_PATH) && (!raw || raw[0] == '\0');
    int dir = 0, big;
    int32_t rc;

    if (empty && dirfd != AT_FDCWD) {
        fd_entry_t *entry = fd_get(current_proc->fds, dirfd);

        if (!entry) {
            return -EBADF;
        }
        big = fstat_unlocked(entry) ? 0 : big_take();
        rc = fstat_getattr(entry, kst);
        big_give(big);
        return rc;
    }
    if (empty) {
        return fstatat_path(NULL, 1, kst);
    }
    if (!raw) {
        return -EFAULT;
    }
    rc = path_from_text_dir(dirfd, raw, &pathbuf, &dir);
    if (rc != 0) {
        return rc;
    }
    rc = fstatat_path(pathbuf, follow || dir, kst);
    path_buf_put(pathbuf);
    if (rc == 0 && dir && (kst->st_mode & S_IFMT) != S_IFDIR) {
        return -ENOTDIR;
    }
    return rc;
}

/** Whether the inode `ino` of the mount `m`, which the caller holds and whose
 * type's attributes need no lock (`vfs_attrs_unlocked`), is the mount's root,
 * which stays the same while the mount lasts. The big lock is not needed. */
static int mount_root_is(struct vfs_mount *m, uint64_t ino)
{
    struct vfs_stat st;

    k_memset(&st, 0, sizeof(st));
    return vfs_getattr(m, m->root, &st) == 0 && st.ino == ino;
}

/**
 * `stat_at_text` without the big lock: a descriptor with AT_EMPTY_PATH
 * that `fstat_unlocked` admits, or a path a walk without it finishes
 * (`vfs_resolve_cached`), absolute or relative to the working or a
 * descriptor's directory (`walk_text_begin`), as Linux's `vfs_statx`
 * walks a path under RCU first (fs/namei.c:2651-2653). `*root`, unless `root`
 * is NULL, takes whether the file is the root of its mount, as
 * `stat_mount_root` gives it: a node of /proc, /sys or /dev is judged by its
 * class (`vfs_synth_is_root`), and a description of one that keeps no node
 * is left to `stat_mount_root`. 0, a negative errno, or CALL_LOCKED with
 * nothing done but `*kst` written, for `stat_at_text` under the big lock.
 */
static int32_t stat_at_unlocked(int dirfd, const char *raw, int flags, struct kstat *kst, int *root)
{
    int follow = !(flags & AT_SYMLINK_NOFOLLOW);
    int empty = (flags & AT_EMPTY_PATH) && (!raw || raw[0] == '\0'), dir = 0;
    struct unlocked_path up;
    int32_t rc;

    if (empty) {
        fd_entry_t *entry = dirfd == AT_FDCWD ? NULL : fd_get(current_proc->fds, dirfd);

        if (!entry || !fstat_unlocked(entry)) {
            return CALL_LOCKED;
        }
        rc = fstat_getattr(entry, kst);
        if (rc != 0 || !root) {
            return rc;
        }
        if (file_attrs_unlocked(entry)) {
            *root = mount_root_is(entry->ofd->vmnt, kst->st_ino);
        } else if (kst->st_mnt_id == 0) {
            *root = 0;
        } else if (entry->ofd && entry->ofd->synth_mnt) {
            *root = vfs_synth_is_root(entry->ofd->synth_mnt, entry->ofd->synth_node);
        } else {
            return CALL_LOCKED;
        }
        return 0;
    }
    if (!raw) {
        return -EFAULT;
    }
    rc = walk_text_begin(dirfd, raw, &dir, &up);
    return rc != 0 ? rc : stat_cached_path(&up, dir, follow, kst, root);
}

/** Read the attributes of the file one walk finds, by the text that `up` has
 * begun (`walk_text_begin`, `resolve_attrs`), and `*root` as `stat_at_unlocked`
 * does, or CALL_LOCKED for a miss and for the root directory of the boot root,
 * whose fixed identity `fstatat_path` knows. Any other file of a KRFFS is read
 * as that reads it, under the big lock and the locks the walk took. What a
 * followed link of a descriptor or a namespace names is on another mount than
 * the link, the one its attributes give. */
static int32_t stat_cached_path(struct unlocked_path *up, int dir, int follow, struct kstat *kst,
                                int *root)
{
    const struct vpath *vp;
    struct vfs_ref ref;
    int big, through = follow || dir, by_id;
    int32_t rc = resolve_attrs(up, through ? 0 : VFS_WALK_NOFOLLOW, &ref, &big);

    if (rc != 0) {
        return rc == VFS_CACHED_MISS ? CALL_LOCKED : rc;
    }
    vp = vfs_synth_vpath(ref.mnt, ref.node);
    by_id = big ||
            (vp && through && (vp->kind == VNODE_PROC_FD_LINK || vp->kind == VNODE_PROC_NS_LINK));
    if (big) {
        int top = mnt_is_root(ref.mnt) && (krffs_node_t *)ref.node == krffs_fs->node;

        k_memset(kst, 0, sizeof(*kst));
        rc = top ? CALL_LOCKED : ref_stat(&ref, through, kst);
        vfs_attrs_unlock(ref.mnt);
    } else if (vp) {
        rc = ref_stat(&ref, through, kst);
    } else {
        rc = vfs_fill_stat64(kst, &ref);
        kstat_mount(kst, ref.mnt);
    }
    if (rc == 0 && root) {
        *root = by_id ? stat_mount_root(kst)
                : vp  ? vfs_synth_is_root(ref.mnt, ref.node)
                      : mount_root_is(ref.mnt, kst->st_ino);
    }
    attrs_release(&ref, big);
    if (rc == 0 && dir && (kst->st_mode & S_IFMT) != S_IFDIR) {
        return -ENOTDIR;
    }
    return rc;
}

/** The attributes that fstatat64 and name_to_handle_at find for the descriptor
 * `dirfd`, the user's path `upath` and `flags`, into `kst`, without the big
 * lock but for what `stat_at_unlocked` leaves, both from one copy of the path
 * (`user_text`): 0 or a negative errno. */
static int32_t stat_of_call(int dirfd, const char __user *upath, int flags, struct kstat *kst)
{
    char *raw;
    int32_t rc = user_text(upath, &raw);

    if (rc != 0) {
        return rc;
    }
    rc = bkl_held() ? CALL_LOCKED : stat_at_unlocked(dirfd, raw, flags, kst, NULL);
    if (rc == CALL_LOCKED) {
        int how = vfs_names_lock();

        rc = stat_at_text(dirfd, raw, flags, kst);
        vfs_names_unlock(how);
    }
    rc = below_stands(dirfd, text_is_below(raw), rc);
    path_buf_put(raw);
    return rc;
}

/**
 * fstatat64(2), and newfstatat(2) on x86-64: copy out the attributes
 * `stat_of_call` finds for the directory descriptor, the path and the flags of
 * arguments 0, 1 and 3 to the user's buffer in argument 2, with the owner
 * and group the caller's user namespace sees; 0 or a negative errno.
 * AT_NO_AUTOMOUNT is accepted and means nothing here, and any other flag
 * but AT_SYMLINK_NOFOLLOW and AT_EMPTY_PATH is -EINVAL before the path is
 * read. GNU libc's fstat is this call with AT_EMPTY_PATH, on i386 when
 * statx is missing. The call runs without the big lock (`stat_of_call`).
 */
long sys_fstatat64(isr_params_t *params)
{
    struct user_stat __user *st = (struct user_stat __user *)SC_ARG(params, 2);
    int flags = (int)SC_ARG(params, 3);
    struct kstat kst;
    int32_t rc;

    if (!current_proc || !st) {
        return -EFAULT;
    }
    if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH | AT_NO_AUTOMOUNT)) {
        return -EINVAL;
    }
    rc = stat_of_call((int)SC_ARG(params, 0), (const char __user *)SC_ARG(params, 1), flags, &kst);
    return rc != 0 ? rc : stat64_put(st, &kst);
}

/* The statx flags that ask how fresh an answer must be; this kernel has one
 * answer, and both at once are EINVAL. */
#define AT_STATX_SYNC_TYPE 0x6000

/* The attributes statx reports, the mount id among them when the file is
 * on a mount of the table, and the mask bit reserved for a larger
 * structure, which is EINVAL. */
#define STATX_BASIC_STATS 0x7FFu
#define STATX_MNT_ID      0x1000u
#define STATX_MOUNT_ROOT  0x2000u /* STATX_ATTR_MOUNT_ROOT, an attribute */
#define STATX_RESERVED    0x80000000u

/* struct statx as Linux writes it: 256 bytes, laid out the same on every
 * architecture, 64-bit fields at multiples of eight. */
struct linux_statx_time {
    int64_t tv_sec;
    uint32_t tv_nsec;
    int32_t reserved;
};

struct linux_statx {
    uint32_t stx_mask;
    uint32_t stx_blksize;
    uint64_t stx_attributes;
    uint32_t stx_nlink;
    uint32_t stx_uid;
    uint32_t stx_gid;
    uint16_t stx_mode;
    uint16_t spare0;
    uint64_t stx_ino;
    uint64_t stx_size;
    uint64_t stx_blocks;
    uint64_t stx_attributes_mask;
    struct linux_statx_time stx_atime;
    struct linux_statx_time stx_btime;
    struct linux_statx_time stx_ctime;
    struct linux_statx_time stx_mtime;
    uint32_t stx_rdev_major;
    uint32_t stx_rdev_minor;
    uint32_t stx_dev_major;
    uint32_t stx_dev_minor;
    uint64_t stx_mnt_id;
    uint64_t spare[13];
};

typedef char linux_statx_is_256_bytes[sizeof(struct linux_statx) == 256 ? 1 : -1];

/** The major number of the device number `dev` in Linux's 32-bit
 * encoding, which st_dev and st_rdev have: bits 8 to 19. */
static uint32_t dev_major(uint64_t dev)
{
    return (uint32_t)(dev >> 8) & 0xFFFu;
}

/** The minor number of `dev` in the same encoding: bits 0 to 7, and bits
 * 20 to 31 above them. */
static uint32_t dev_minor(uint64_t dev)
{
    return ((uint32_t)dev & 0xFFu) | (((uint32_t)dev >> 12) & 0xFFF00u);
}

/**
 * Put the attributes of `st` into `sx` as statx reports them: the basic
 * set, the owner and group the caller's user namespace sees, the device
 * numbers split into their major and minor numbers, the times whole, as
 * the signed 64-bit seconds the file system stores, on i386 as on x86-64,
 * and the mount id with STATX_MNT_ID when the file has one.
 */
static void statx_from_kstat(struct linux_statx *sx, const struct kstat *st)
{
    k_memset(sx, 0, sizeof(*sx));
    sx->stx_mask = STATX_BASIC_STATS;
    sx->stx_blksize = st->st_blksize;
    sx->stx_nlink = st->st_nlink;
    sx->stx_uid = uid_seen(st->st_uid);
    sx->stx_gid = gid_seen(st->st_gid);
    sx->stx_mode = (uint16_t)st->st_mode;
    sx->stx_ino = st->st_ino;
    sx->stx_size = (uint64_t)st->st_size;
    sx->stx_blocks = st->st_blocks;
    sx->stx_atime.tv_sec = st->st_atime;
    sx->stx_atime.tv_nsec = st->st_atime_nsec;
    sx->stx_ctime.tv_sec = st->st_ctime;
    sx->stx_ctime.tv_nsec = st->st_ctime_nsec;
    sx->stx_mtime.tv_sec = st->st_mtime;
    sx->stx_mtime.tv_nsec = st->st_mtime_nsec;
    sx->stx_rdev_major = dev_major(st->st_rdev);
    sx->stx_rdev_minor = dev_minor(st->st_rdev);
    sx->stx_dev_major = dev_major(st->st_dev);
    sx->stx_dev_minor = dev_minor(st->st_dev);
    if (st->st_mnt_id != 0) {
        sx->stx_mask |= STATX_MNT_ID;
        sx->stx_mnt_id = st->st_mnt_id;
    }
}

/** The mount of the number `id` that `stat` gives, one more than its slot's,
 * entered for `vfs_leave`; NULL for none or one that cannot be entered. The
 * tree lock keeps the record meanwhile, and no unmount is deciding under it.
 * May sleep. */
static struct vfs_mount *mount_entered(uint32_t id)
{
    struct vfs_mount *m;

    vfs_tree_lock();
    m = id != 0 ? vfs_mount_at((int)id - 1) : NULL;
    if (m && vfs_enter(m) != 0) {
        m = NULL;
    }
    vfs_tree_unlock();
    return m;
}

/** Whether the file of the attributes `st` is the root of the mount it is
 * on, by its inode number, which no other node of the mount has. The mount is
 * the one of its number now: no more than a flag is wrong when it was unmounted
 * since the attributes were read and another has the number. */
static int stat_mount_root(const struct kstat *st)
{
    struct vfs_mount *m = mount_entered((uint32_t)st->st_mnt_id);
    struct kstat root;
    struct vfs_ref ref;
    int is = 0;

    if (m) {
        ref.mnt = m;
        ref.node = m->root;
        vfs_ref_hold(&ref);
        k_memset(&root, 0, sizeof(root));
        if (m->type->ns_serialised) {
            vfs_ns_lock(m);
        }
        is = ref_stat(&ref, 0, &root) == 0 && root.st_ino == st->st_ino;
        if (m->type->ns_serialised) {
            vfs_ns_unlock(m);
        }
        vfs_ref_release(&ref);
    }
    return is;
}

/**
 * statx takes dirfd, path, flags, mask and struct statx buffer.
 *
 * The attributes are fstatat64's, found by `stat_at_text` for the same path and
 * flags, in struct statx: the basic set of STATX_BASIC_STATS whatever `mask`
 * asks for, since the kernel may report more than it is asked, and the id of
 * the file's mount, STATX_MNT_ID, as /proc/PID/mountinfo gives it, for a
 * file on a mount of the table, with no birth time and, of the attributes,
 * STATX_ATTR_MOUNT_ROOT alone, set for the root of a mount. The
 * two sync flags are accepted and change nothing; both at once, a flag
 * fstatat64 does not take, or STATX__RESERVED in `mask` is EINVAL. On i386
 * GNU libc and musl call this first for every stat and fall back to the
 * stat64 calls on ENOSYS alone. The call takes the big lock where
 * fstatat64 does, for what `stat_at_unlocked` leaves.
 */
long sys_statx(isr_params_t *params)
{
    int flags = (int)SC_ARG(params, 2);
    void __user *out = (void __user *)SC_ARG(params, 4);
    struct kstat kst;
    struct linux_statx sx;
    char *raw;
    int32_t rc;
    int root = 0;

    if (!current_proc) {
        return -EFAULT;
    }
    if ((flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH | AT_NO_AUTOMOUNT | AT_STATX_SYNC_TYPE)) ||
        (flags & AT_STATX_SYNC_TYPE) == AT_STATX_SYNC_TYPE ||
        (SC_ARG(params, 3) & STATX_RESERVED)) {
        return -EINVAL;
    }
    rc = user_text((const char __user *)SC_ARG(params, 1), &raw);
    if (rc != 0) {
        return rc;
    }
    rc = bkl_held() ? CALL_LOCKED
                    : stat_at_unlocked((int)SC_ARG(params, 0), raw, flags, &kst, &root);
    if (rc == CALL_LOCKED) {
        int how = vfs_names_lock();

        rc = stat_at_text((int)SC_ARG(params, 0), raw, flags, &kst);
        root = rc == 0 && stat_mount_root(&kst);
        vfs_names_unlock(how);
    }
    rc = below_stands((int)SC_ARG(params, 0), text_is_below(raw), rc);
    path_buf_put(raw);
    if (rc != 0) {
        return rc;
    }
    statx_from_kstat(&sx, &kst);
    sx.stx_attributes_mask = STATX_MOUNT_ROOT;
    sx.stx_attributes = root ? STATX_MOUNT_ROOT : 0u;
    return copy_to_user(out, &sx, sizeof(sx)) != 0 ? -EFAULT : 0;
}

/*
 * File handles, name_to_handle_at(2) and open_by_handle_at(2). A handle is
 * Linux's FILEID_INO64_GEN: the file's inode number in 64 bits and its
 * generation in 32, twelve bytes, which identify the file within its mount;
 * the generation is ext2's, which a reused inode number changes, and 0 on
 * the types that keep none.
 * A handle reopens a file only where no other file can take its identity
 * while the handle lives: on ext2, by the generation, and on tmpfs, whose
 * inode numbers count up and are never given again within a mount. KRFFS
 * derives a file's inode from its name's hash and FAT from its directory
 * entry, so a file made again under the name has the old one's identity,
 * and neither keeps a generation; a handle of a file there, as of any other
 * mount, is a FID, which AT_HANDLE_FID asks for, and which identifies the
 * file and reopens nothing, as Linux's of a type without export operations.
 */
#define MAX_HANDLE_SZ     128
#define FILEID_INO64_GEN  0x51
#define HANDLE_BYTES      12u
#define AT_HANDLE_FID     0x200
#define HANDLE_WALK_DEPTH 64

/* struct file_handle's fixed part, which f_handle's bytes follow. */
struct linux_file_handle {
    uint32_t handle_bytes;
    int32_t handle_type;
};

/**
 * name_to_handle_at takes dirfd, path, the struct file_handle, the int the
 * mount's id goes into, and flags.
 *
 * The file is fstatat64's for the same dirfd and path, a final symbolic
 * link reported itself unless AT_SYMLINK_FOLLOW, and the object dirfd
 * refers to with AT_EMPTY_PATH and an empty path. Its handle (above) goes
 * into the struct, and the id /proc/PID/mountinfo gives its mount into the
 * int. A struct whose handle_bytes is below 12 gets 12 there and no handle,
 * and the call answers EOVERFLOW, with the mount's id written, so that the
 * caller can ask again with room, as on Linux. The file is found as fstatat
 * finds it (`stat_of_call`), and its mount is asked what it is while the file
 * holds it, as Linux holds the path to the call's end.
 *
 * 0, or -EINVAL for a flag other than AT_SYMLINK_FOLLOW, AT_EMPTY_PATH and
 * AT_HANDLE_FID, or a handle_bytes above MAX_HANDLE_SZ; the path's error;
 * -EOPNOTSUPP for a file whose type reopens nothing without AT_HANDLE_FID,
 * and for an object on no mount of the table, a pipe, a socket or an
 * anonymous descriptor; -EOVERFLOW; or -EFAULT.
 */
long sys_name_to_handle_at(isr_params_t *params)
{
    struct linux_file_handle __user *uh = (struct linux_file_handle __user *)SC_ARG(params, 2);
    int32_t __user *umnt = (int32_t __user *)SC_ARG(params, 3);
    int flags = (int)SC_ARG(params, 4);
    struct linux_file_handle h;
    unsigned char bytes[HANDLE_BYTES];
    struct kstat kst;
    int32_t rc, mnt_id;
    uint32_t i;

    if (!current_proc) {
        return -EFAULT;
    }
    if (flags & ~(AT_SYMLINK_FOLLOW | AT_EMPTY_PATH | AT_HANDLE_FID)) {
        return -EINVAL;
    }
    k_memset(&kst, 0, sizeof(kst));
    rc = stat_of_call(
        (int)SC_ARG(params, 0), (const char __user *)SC_ARG(params, 1),
        ((flags & AT_SYMLINK_FOLLOW) ? 0 : AT_SYMLINK_NOFOLLOW) | (flags & AT_EMPTY_PATH), &kst);
    if (rc != 0) {
        return rc;
    }
    if (kst.st_mnt_id == 0 || (!(flags & AT_HANDLE_FID) && !kst.st_reopens)) {
        return -EOPNOTSUPP;
    }
    if (copy_from_user(&h, uh, sizeof(h)) != 0) {
        return -EFAULT;
    }
    if (h.handle_bytes > MAX_HANDLE_SZ) {
        return -EINVAL;
    }
    rc = h.handle_bytes < HANDLE_BYTES ? -EOVERFLOW : 0;
    h.handle_bytes = HANDLE_BYTES;
    h.handle_type = FILEID_INO64_GEN;
    for (i = 0; i < 8; i++) {
        bytes[i] = (unsigned char)(kst.st_ino >> (8 * i));
    }
    for (i = 0; i < 4; i++) {
        bytes[8 + i] = (unsigned char)(kst.st_gen >> (8 * i));
    }
    mnt_id = (int32_t)kst.st_mnt_id;
    if (copy_to_user(umnt, &mnt_id, sizeof(mnt_id)) != 0 || copy_to_user(uh, &h, sizeof(h)) != 0 ||
        (rc == 0 && copy_to_user((char __user *)uh + sizeof(h), bytes, sizeof(bytes)) != 0)) {
        return -EFAULT;
    }
    return rc;
}

/* One directory of `handle_find`'s walk: held, open, where its listing is,
 * and the length of its path in the walk's buffer. */
struct handle_level {
    struct vfs_ref dir;
    void *h;
    uint32_t cursor;
    uint32_t len;
};

/** Open the held directory `dir` as level `l` of a walk, its path `len`
 * bytes long; on failure `dir` is released. 0, or the type's error. */
static int32_t handle_push(struct handle_level *l, struct vfs_ref *dir, uint32_t len)
{
    int32_t rc = vfs_open_node(dir->mnt, dir->node, 0, &l->h);

    if (rc != 0) {
        vfs_ref_release(dir);
        return rc;
    }
    l->dir = *dir;
    l->cursor = 0;
    l->len = len;
    return 0;
}

/** Close and release level `l` of a walk. */
static void handle_pop(struct handle_level *l)
{
    vfs_release(l->dir.mnt, l->h);
    vfs_ref_release(&l->dir);
}

/**
 * Take the entry `de` of the walk's level `depth` of `lv`: put its path in
 * `out` after the level's, and give 1 when it has the inode `ino`; else
 * open it as the next level when it is a directory of the mount of `root`
 * that fits, and give 0. `*depth` is then the deeper level's.
 */
static int handle_entry(struct handle_level *lv, int *depth, const struct vfs_dirent *de,
                        const struct vfs_ref *root, uint64_t ino, char *out)
{
    struct handle_level *l = &lv[*depth];
    uint32_t len = (uint32_t)k_strlen(de->name);
    uint32_t n = l->len + (l->len ? 1u : 0u) + len;
    struct vfs_ref dir;

    if ((de->name[0] == '.' && (!de->name[1] || (de->name[1] == '.' && !de->name[2]))) ||
        n + 1 > VFS_PATH_MAX || (de->ino != ino && !de->is_dir)) {
        return 0;
    }
    if (l->len) {
        out[l->len] = '/';
    }
    k_memcpy(out + n - len, de->name, len + 1);
    if (de->ino == ino) {
        return 1;
    }
    if (*depth + 1 < HANDLE_WALK_DEPTH &&
        vfs_resolve(&l->dir, de->name, VFS_WALK_NOFOLLOW, &dir, 0, 0) == 0) {
        if (dir.mnt != root->mnt) {
            vfs_ref_release(&dir);
        } else if (handle_push(&lv[*depth + 1], &dir, n) == 0) {
            (*depth)++;
        }
    }
    return 0;
}

/**
 * Find the entry of inode `ino` on the mount of `root`, its root directory,
 * held: its path below the root, without a leading slash, into `out` of
 * VFS_PATH_MAX bytes, "" for the root itself. The tree is read depth first
 * through the type's readdir, as find(1) reads it, each directory on the way
 * down held and open; a directory that is another mount's place is passed
 * by, as is one past HANDLE_WALK_DEPTH or a path that does not fit. The
 * directories are read as getdents64 reads them, under their type's own lock,
 * and need no other. 0, or -ESTALE when no entry has the inode, or -ENOMEM.
 */
static int32_t handle_find(const struct vfs_ref *root, uint64_t ino, char *out)
{
    struct handle_level *lv = kmalloc(sizeof(*lv) * HANDLE_WALK_DEPTH);
    struct vfs_dirent *de = kmalloc(sizeof(*de));
    struct vfs_ref dir;
    struct vfs_stat st;
    int depth;
    int32_t rc = -ESTALE;

    out[0] = '\0';
    if (!lv || !de) {
        rc = -ENOMEM;
    } else if (vfs_getattr(root->mnt, root->node, &st) == 0 && st.ino == ino) {
        rc = 0;
    } else if (vfs_enter(root->mnt) == 0) {
        dir = *root;
        vfs_ref_hold(&dir);
        depth = handle_push(&lv[0], &dir, 0) == 0 ? 0 : -1;
        while (depth >= 0 && rc != 0) {
            struct handle_level *l = &lv[depth];

            if (vfs_readdir(l->dir.mnt, l->h, &l->cursor, de) <= 0) {
                handle_pop(&lv[depth--]);
            } else if (handle_entry(lv, &depth, de, root, ino, out)) {
                rc = 0;
            }
        }
        while (depth >= 0) {
            handle_pop(&lv[depth--]);
        }
    }
    kfree(lv);
    kfree(de);
    return rc;
}

/**
 * Read the user's handle `uh` for open_by_handle_at, of a file of the mount
 * `m`, into `want`'s inode and generation: 0, or -EFAULT, -EINVAL for a
 * handle_bytes of 0 or above MAX_HANDLE_SZ or a negative handle_type, or
 * -ESTALE for a handle of another kind or size or a mount whose files do
 * not reopen.
 */
static int32_t handle_read(const struct linux_file_handle __user *uh, const struct vfs_mount *m,
                           struct handle_want *want)
{
    struct linux_file_handle h;
    unsigned char bytes[HANDLE_BYTES];
    uint32_t i;

    if (copy_from_user(&h, uh, sizeof(h)) != 0) {
        return -EFAULT;
    }
    if (h.handle_bytes == 0 || h.handle_bytes > MAX_HANDLE_SZ || h.handle_type < 0) {
        return -EINVAL;
    }
    if (h.handle_type != FILEID_INO64_GEN || h.handle_bytes != HANDLE_BYTES ||
        !handle_decodable(m)) {
        return -ESTALE;
    }
    if (copy_from_user(bytes, (const char __user *)uh + sizeof(h), sizeof(bytes)) != 0) {
        return -EFAULT;
    }
    want->ino = 0;
    want->gen = 0;
    for (i = 0; i < 8; i++) {
        want->ino |= (uint64_t)bytes[i] << (8 * i);
    }
    for (i = 0; i < 4; i++) {
        want->gen |= (uint32_t)bytes[8 + i] << (8 * i);
    }
    return 0;
}

/**
 * The path from the caller's root of the file of inode `ino` on the mount
 * `m` into `path`, a path page: the mount's root's path and the path
 * `handle_find` gives below it. 0, or -ESTALE for a mount that is going, a
 * file it does not find or one outside the caller's root, -ENAMETOOLONG,
 * or -ENOMEM.
 */
static int32_t handle_path(struct vfs_mount *m, uint64_t ino, char *path)
{
    char *rel = path_buf_get();
    struct vfs_ref root;
    uint32_t n;
    int32_t rc;

    if (!rel) {
        return -ENOMEM;
    }
    root.mnt = m;
    root.node = m->root;
    rc = vfs_enter_held(m) != 0 ? -ESTALE : 0;
    if (rc == 0) {
        vfs_ref_hold(&root);
        rc = vfs_node_path(m, m->root, path, VFS_PATH_MAX);
        if (rc == 0) {
            rc = handle_find(&root, ino, rel);
        }
        vfs_ref_release(&root);
    }
    if (rc == 0 && path_in_root(path) != 0) {
        rc = -ESTALE;
    }
    n = rc == 0 ? (uint32_t)k_strlen(path) : 0;
    if (rc == 0 && rel[0] && n + 1 + k_strlen(rel) + 1 > VFS_PATH_MAX) {
        rc = -ENAMETOOLONG;
    }
    if (rc == 0 && rel[0]) {
        if (n > 1) {
            path[n++] = '/';
        }
        k_memcpy(path + n, rel, k_strlen(rel) + 1);
    }
    path_buf_put(rel);
    return rc;
}

/** Whether the held node `ref` that an open's walk found is the file `want`
 * names, as open_by_handle_at asks, since a rename and a new file at the path
 * `handle_find` gave may have come between the search and the walk: the same
 * file system, and the inode's number and generation that `stat` and
 * name_to_handle_at give. 0, at once for a NULL `want`; otherwise -ESTALE, or
 * the error of the attributes' read. */
static int32_t handle_is(const struct vfs_ref *ref, const struct handle_want *want)
{
    struct kstat kst;
    int32_t rc;

    if (!want) {
        return 0;
    }
    if (vfs_synth_vpath(ref->mnt, ref->node) || vfs_mount_base(ref->mnt) != want->base) {
        return -ESTALE;
    }
    rc = vfs_fill_stat64(&kst, ref);
    return rc != 0 ? rc : kst.st_ino == want->ino && kst.st_gen == want->gen ? 0 : -ESTALE;
}

/** `handle_is` of the node `ref`, held with its mount's walk lock, which for
 * any answer but 0 is let go of, and `ref` released. */
static int32_t handle_check(struct vfs_ref *ref, const struct handle_want *want)
{
    int32_t rc = handle_is(ref, want);

    if (rc != 0) {
        vfs_walk_unlock(ref->mnt);
        vfs_ref_release(ref);
    }
    return rc;
}

/**
 * The mount of what `dirfd` refers to, or of the working directory for
 * AT_FDCWD, into `*m` with a reference (`vfs_mount_get`), taken while the
 * descriptor or the walk holds it; NULL for an object on no mount. 0, -EBADF
 * for a descriptor that is not open, or the error of the working directory.
 */
static int32_t handle_mount(int dirfd, struct vfs_mount **m)
{
    const fd_entry_t *e = dirfd == AT_FDCWD ? NULL : fd_get(current_proc->fds, dirfd);
    struct vfs_ref ref;
    int32_t rc = 0;
    int how;

    *m = NULL;
    if (e) {
        *m = fd_mount(e);
        if (*m) {
            vfs_mount_get(*m);
        }
    } else if (dirfd != AT_FDCWD) {
        rc = -EBADF;
    } else {
        how = vfs_names_lock();
        rc = resolve_named(NULL, 0, 0, &ref);
        if (rc == 0) {
            *m = ref.mnt;
            vfs_mount_get(*m);
            vfs_ref_release(&ref);
        }
        vfs_names_unlock(how);
    }
    return rc;
}

/**
 * Open the file `want` names on the mount `m`, which the caller holds, by the
 * path `handle_path` finds for it, with `flags`, in the two tries of open(2)
 * (`open_unlocked_by`, then `do_open` as `open_named` calls it). A file that
 * the search did not find, or that its path no longer reaches, is looked for
 * again when a name has changed since the search began, since Linux opens the
 * inode itself; one that is gone is not found then. The descriptor or a
 * negative errno.
 */
static int32_t handle_open(struct vfs_mount *m, int flags, const struct handle_want *want)
{
    char *path = path_buf_get();
    int32_t rc = path ? -ESTALE : -ENOMEM;
    int tries, how, calm = 0;
    uint64_t seq = 0;

    for (tries = 0; (rc == -ESTALE || rc == -ENOENT) && tries < NAME_TRIES; tries++) {
        if (calm && vfs_seq_still(seq)) {
            break;
        }
        calm = vfs_seq_read(&seq);
        rc = handle_path(m, want->ino, path);
        if (rc != 0) {
            continue;
        }
        walk_gate(WALK_GATE_HANDOFF);
        rc = bkl_held() ? CALL_LOCKED : open_unlocked_by(AT_FDCWD, path, flags, 0, 1, want, NULL);
        if (rc == CALL_LOCKED) {
            how = vfs_names_lock();
            rc = do_open(path_name(path), flags, 0, want);
            if (rc >= 0) {
                open_done(rc, path_name(path), flags);
            }
            vfs_names_unlock(how);
        }
    }
    path_buf_put(path);
    return rc;
}

/**
 * open_by_handle_at takes the descriptor of any file of the mount, the
 * struct file_handle name_to_handle_at gave, and open flags.
 *
 * The mount is that of what the descriptor refers to, the working
 * directory's for AT_FDCWD, and the call holds it to its end, as Linux holds
 * the descriptor's path. The file with the handle's inode is found on it
 * (`handle_find`) and opened by its path from the caller's root as open(2)
 * opens it (`handle_open`), with `flags` less O_CREAT and O_EXCL, and
 * O_NOFOLLOW, so that a symbolic link opens only with O_PATH, as Linux
 * opens the inode itself. The node the open's walk holds must be the
 * handle's file, of the same inode and generation, which is checked before
 * the open goes on (`handle_is`): a FIFO, a
 * device or a truncation is never reached through another file, and
 * O_TRUNC is applied by the open itself, with open(2)'s checks of write
 * permission and of a read-only mount. O_TMPFILE, which would make a file
 * in the handle's directory, is refused. The caller must be privileged, as
 * Linux asks CAP_DAC_READ_SEARCH.
 *
 * The descriptor, or -EBADF for a descriptor that is not open, -EPERM for an
 * unprivileged caller, -EFAULT, -EINVAL for a handle_bytes of 0 or above
 * MAX_HANDLE_SZ or a negative handle_type, -EOPNOTSUPP for O_TMPFILE,
 * -ESTALE for a handle of another kind or size, of a mount whose files do
 * not reopen or that is going, or of a file that is gone or outside the
 * caller's root, -ENOMEM, or open(2)'s error.
 */
long sys_open_by_handle_at(isr_params_t *params)
{
    const struct linux_file_handle __user *uh =
        (const struct linux_file_handle __user *)SC_ARG(params, 1);
    int flags = (int)SC_ARG(params, 2) & ~(O_CREAT | O_EXCL);
    struct handle_want want;
    struct vfs_mount *m;
    int32_t rc;

    if (!current_proc) {
        return -EFAULT;
    }
    rc = handle_mount((int)SC_ARG(params, 0), &m);
    if (rc != 0) {
        return rc;
    }
    rc = proc_capable(current_proc, CAP_DAC_READ_SEARCH) ? handle_read(uh, m, &want) : -EPERM;
    if (rc == 0 && open_is_tmpfile(flags)) {
        rc = -EOPNOTSUPP;
    }
    if (rc == 0) {
        want.base = vfs_mount_base(m);
        rc = handle_open(m, flags | O_NOFOLLOW, &want);
    }
    if (m && vfs_mount_put(m)) {
        vfs_reap_detached();
    }
    return rc;
}

/* access(2) mode bits. */
#define F_OK 0

#define X_OK 1

#define W_OK 2

#define R_OK 4

/** Check mount execution, superblock write and immutable restrictions before
 * the inode's permission operation. */
static int32_t access_precheck(struct vfs_mount *mnt, const struct vfs_stat *st, int mode)
{
    if (mnt && (mode & X_OK) && (st->mode & S_IFMT) == S_IFREG &&
        ((vfs_mount_flags(mnt) & VFS_MS_NOEXEC) || vfs_mount_base(mnt)->sb_noexec)) {
        return -EACCES;
    }
    if (inode_read_only(mnt, st->mode, mode)) {
        return -EROFS;
    }
    if ((mode & W_OK) && st->flags_known && (st->flags & VFS_FL_IMMUTABLE)) {
        return -EPERM;
    }
    return 0;
}

/**
 * access(2)'s judgement of a file with the type, mode, owner, group and
 * inode flags of `st`, reached through `mnt`, NULL for no mount, for `mode`
 * by the real ids with `real`, in Linux 6.12's order
 * (fs/open.c:468-519, fs/namei.c:476-551): X_OK of a regular file through
 * a noexec mount is -EACCES; W_OK of anything but a device, FIFO or socket
 * on a read-only file system -EROFS (`vfs_sb_rdonly`, `sb_permission`); W_OK
 * of an immutable file -EPERM; then the nine-bit check, or the POSIX ACL
 * of the node `node` of `mnt` where its type keeps one (`vfs_may_access`),
 * with X_OK of anything but a directory needing an execute bit even for
 * root, -EACCES;
 * and last W_OK of anything but a device, FIFO or socket through a mount
 * made read-only alone -EROFS (`__mnt_is_readonly`). The halted KRFFS root
 * is a read-only file system.
 */
static int32_t access_judge(struct vfs_mount *mnt, void *node, const struct vfs_stat *st, int mode,
                            int real)
{
    uint32_t fmode = st->mode;
    int write = (mode & W_OK) && !special_file(fmode);
    int32_t rc;

    rc = access_precheck(mnt, st, mode);
    if (rc != 0)
        return rc;
    rc = mnt && node ? vfs_may_access(mnt, node, st, mode, real)
                     : cred_access_bits(st->uid, st->gid, fmode, mode, real);
    if (rc == 0 && (mode & X_OK) && (fmode & S_IFMT) != S_IFDIR && !(fmode & 0111u)) {
        rc = -EACCES;
    }
    if (rc == 0 && mnt && write && vfs_mount_rdonly(mnt)) {
        rc = -EROFS;
    }
    return rc;
}

/**
 * `access_judge` of the file `ref` of a file system, the KRFFS root's
 * included, by its attributes. 0 or a negative errno, the attributes' read
 * among them.
 */
static int32_t access_ref(const struct vfs_ref *ref, int mode, int real)
{
    struct vfs_stat st;
    int32_t rc;

    rc = vfs_getattr(ref->mnt, ref->node, &st);
    return rc != 0 ? rc : access_judge(ref->mnt, ref->node, &st, mode, real);
}

static int32_t access_fd(fd_entry_t *entry, int mode, int flags, int dir);

/** Judge a synthetic inode, using its kept task for an empty pathname. */
static int32_t access_synth_ref(const struct vfs_ref *ref, const struct vpath *vp,
                                const struct synth_owner *own, int mode, int dir, int flags)
{
    struct kstat s;
    struct vfs_stat st;
    int real = !(flags & AT_EACCESS);
    int follow = !(flags & AT_SYMLINK_NOFOLLOW);
    int32_t rc;

    if (own) {
        st.mode = synth_pid_dir_mode(vp);
        if (inode_read_only(ref->mnt, st.mode, mode))
            return -EROFS;
        rc = proc_held_dir_permission(vp, own, mode, real);
        if (!rc && (mode & W_OK) && ref->mnt && vfs_mount_rdonly(ref->mnt))
            return -EROFS;
        return rc;
    } else {
        rc = vp->kind == VNODE_PROC_FD_LINK ? proc_fd_link_lookup(vp, &s, real)
                                            : synth_stat_node(vp, &s, follow || dir, real);
    }
    if (rc == 0 && dir && (s.st_mode & S_IFMT) != S_IFDIR) {
        rc = -ENOTDIR;
    }
    if (rc == 0 && (vp->kind == VNODE_PROC_FD_DIR || vp->kind == VNODE_PROC_FDINFO_DIR)) {
        if (inode_read_only(ref->mnt, s.st_mode, mode))
            return -EROFS;
        rc = proc_fd_dir_access(vp->kind, procfs_resolve_id(vp), mode, NULL, real);
        if (vp->kind == VNODE_PROC_FD_DIR) {
            s.st_mode |= 0777u; /* proc_fd_permission already checked the mode */
        }
    }
    if (rc == 0) {
        k_memset(&st, 0, sizeof(st));
        st.mode = s.st_mode;
        st.uid = (uint32_t)s.st_uid;
        st.gid = (uint32_t)s.st_gid;
        rc = access_judge(ref->mnt, vp->kind == VNODE_DEV ? ref->node : NULL, &st, mode, real);
    }
    return rc;
}

/** The judgement of `do_access` on the file `ref` its walk found, whose lock
 * the walk keeps on a type with a namespace lock. The caller holds the big
 * lock for a file of a KRFFS, and gives `ref` back. May sleep. */
static int32_t access_found(struct vfs_ref *ref, int mode, int dir, int flags)
{
    int real = !(flags & AT_EACCESS);
    const struct vpath *vp = vfs_synth_vpath(ref->mnt, ref->node);
    int32_t rc;
    int big;

    if (vp && vp->kind == VNODE_PROC_FD_LINK && (dir || !(flags & AT_SYMLINK_NOFOLLOW))) {
        fd_entry_t src;

        rc = proc_fd_follow(vp, &src, real);
        if (rc == 0) {
            big = fstat_unlocked(&src) ? 0 : big_take();
            rc = access_fd(&src, mode, flags, dir);
            big_give(big);
            fd_peek_drop(&src);
        }
        return rc;
    }
    if (vp) {
        return access_synth_ref(ref, vp, vfs_proc_dir_owner(ref), mode, dir, flags);
    }
    rc = dir ? ref_dir_check(ref, 1) : 0;
    return rc != 0 ? rc : access_ref(ref, mode, real);
}

/**
 * The core of access(2), faccessat(2) and faccessat2(2): 0 when the file at
 * `name`, leading '/' stripped, exists and grants `mode`, an OR of R_OK,
 * W_OK and X_OK, or F_OK alone, to the caller's real ids, or to its
 * effective ids with AT_EACCESS in `flags`; otherwise a negative errno:
 * -EINVAL for any other bit in `mode`, the walk's error, or an error of
 * `access_judge`, in Linux's order. A final symbolic link is followed
 * unless `flags` has AT_SYMLINK_NOFOLLOW, and a path that named a directory
 * by its end, `dir`, must reach one (`resolve_named`); a followed
 * /proc/PID/fd/N is judged as its descriptor (`access_fd`), once
 * `proc_fd_follow` has made the checks of Linux's lookup and of
 * `proc_pid_get_link`, and one unfollowed by the mode its descriptor gives
 * it (`proc_fd_link_lookup`), both lookups by the ids the walk uses.
 *
 * access(2) is the one call judged by the real ids: it exists so that a set-id
 * program can ask what its invoker could do. The walk charges search permission
 * the same way, so a set-id program cannot report a reachability its invoker
 * does not have. A /dev, /proc or /sys node is judged by the owner, group and
 * mode its stat gives, through a final link, so W_OK on /proc/PID/stat is
 * -EACCES to a caller other than root, and R_OK succeeds. R_OK, W_OK and X_OK
 * are the octal digits the permission check takes. The walk keeps the lock of
 * the mount it ends on until the attributes are read, as `do_stat64`'s does,
 * and for the same reason.
 */
static int32_t do_access(const char *name, int mode, int dir, int flags)
{
    int real = !(flags & AT_EACCESS);
    int follow = !(flags & AT_SYMLINK_NOFOLLOW);
    struct vfs_ref ref;
    int32_t rc;
    int werr;

    if (mode & ~(R_OK | W_OK | X_OK)) {
        return -EINVAL;
    }
    werr = resolve_named(name,
                         (real ? VFS_WALK_REAL_IDS : 0) | VFS_WALK_LOCK |
                             (follow || dir ? 0 : VFS_WALK_NOFOLLOW),
                         0, &ref);
    if (werr != 0) {
        return werr;
    }
    rc = access_found(&ref, mode, dir, flags);
    vfs_walk_unlock(ref.mnt);
    vfs_ref_release(&ref);
    return rc;
}

/**
 * `do_access` for a caller without the big lock: a path that one walk finishes
 * (`resolve_attrs`), absolute or relative to the working or a descriptor's
 * directory (`walk_text_begin`), to a file whose attributes and permission need
 * no lock of the mount's (`vfs_attrs_unlocked`), or to one of a KRFFS, judged
 * under the big lock and the locks the walk took, or of /proc, /sys or /dev, as
 * Linux's faccessat walks a path under RCU first (fs/open.c:465-535,
 * fs/namei.c:2651-2653). The walk charges search permission to the real ids
 * unless `flags` has AT_EACCESS, as `do_access`'s does. 0, a negative errno, or
 * CALL_LOCKED with nothing done, for `do_access` under the big lock: a `mode`
 * with another bit, whose -EINVAL that call gives first, among them.
 */
static int32_t access_unlocked(int dirfd, const char *raw, int mode, int flags)
{
    int real = !(flags & AT_EACCESS);
    int follow = !(flags & AT_SYMLINK_NOFOLLOW);
    struct unlocked_path up;
    struct vfs_ref ref;
    struct vfs_stat st;
    int dir = 0, big;
    int32_t rc;

    if (mode & ~(R_OK | W_OK | X_OK)) {
        return CALL_LOCKED;
    }
    rc = walk_text_begin(dirfd, raw, &dir, &up);
    if (rc != 0) {
        return rc;
    }
    rc = resolve_attrs(
        &up, (real ? VFS_WALK_REAL_IDS : 0) | (follow || dir ? 0 : VFS_WALK_NOFOLLOW), &ref, &big);
    if (rc != 0) {
        return rc == VFS_CACHED_MISS ? CALL_LOCKED : rc;
    }
    if (big) {
        rc = access_found(&ref, mode, dir, flags);
        vfs_attrs_unlock(ref.mnt);
    } else if (vfs_synth_vpath(ref.mnt, ref.node)) {
        rc = access_found(&ref, mode, dir, flags);
    } else {
        if (dir) {
            rc = vfs_getattr(ref.mnt, ref.node, &st);
            rc = rc != 0 ? rc : ((st.mode & S_IFMT) == S_IFDIR ? 0 : -ENOTDIR);
        }
        if (rc == 0) {
            rc = access_ref(&ref, mode, real);
        }
    }
    attrs_release(&ref, big);
    return rc;
}

/**
 * The access check of the user's path `upath`, relative to `dirfd`, for
 * `mode` and `flags` (`do_access`): without the big lock where
 * `access_unlocked` finishes it, and under it otherwise, both from one copy
 * of the path (`user_text`). 0 or a negative errno.
 */
static int32_t access_path(int dirfd, const char __user *upath, int mode, int flags)
{
    char *path, *raw;
    int dir, how, below;
    int32_t rc;

    rc = user_text(upath, &raw);
    if (rc == 0 && !raw) {
        rc = -EFAULT;
    }
    if (rc != 0) {
        return rc;
    }
    below = text_is_below(raw);
    rc = bkl_held() ? CALL_LOCKED : access_unlocked(dirfd, raw, mode, flags);
    if (rc != CALL_LOCKED) {
        path_buf_put(raw);
        return below_stands(dirfd, below, rc);
    }
    how = vfs_names_lock();
    rc = path_from_text_dir(dirfd, raw, &path, &dir);
    if (rc == 0) {
        rc = do_access(path_name(path), mode, dir, flags);
        path_buf_put(path);
    }
    vfs_names_unlock(how);
    path_buf_put(raw);
    return below_stands(dirfd, below, rc);
}

/**
 * access(2): whether the caller's real ids may use the file at the user's
 * path in argument 0 as the mode in argument 1 asks (`access_path`); 0 or a
 * negative errno, -EFAULT for a NULL path. The call runs without the big
 * lock, which `access_path` takes for what the name cache leaves.
 */
long sys_access(isr_params_t *params)
{
    const char __user *upath = (const char __user *)SC_ARG(params, 0);

    if (!current_proc || !upath) {
        return -EFAULT;
    }
    return access_path(AT_FDCWD, upath, (int)SC_ARG(params, 1), 0);
}

/** The errno of a watch of the synthetic node `vp`, of which `own` is the kept
 * owner or NULL: -ENOTDIR for no directory where the caller asks for one with
 * `dir`, then that of a caller that may not read it, or 0 with its inode's
 * number in `*ino` and whether it is a directory in `*isdir`. A last link was
 * followed with `follow`. */
static int32_t watch_synth(const struct vpath *vp, const struct synth_owner *own, int follow,
                           int dir, uint64_t *ino, int *isdir)
{
    struct kstat s;
    int32_t rc;

    if (own) {
        *ino = own->ino;
        *isdir = 1;
        return proc_held_dir_permission(vp, own, CRED_R, 0);
    }
    rc = synth_stat(vp, &s, follow);
    if (rc == 0) {
        *ino = s.st_ino;
        *isdir = (s.st_mode & S_IFMT) == S_IFDIR;
        rc = dir && !*isdir ? -ENOTDIR
                            : cred_access_bits((uint32_t)s.st_uid, (uint32_t)s.st_gid,
                                               s.st_mode & 0777u, CRED_R, 0);
    }
    return rc;
}

/**
 * Add a watch of the file `ref`, which the caller holds, for the events of
 * `mask` to the inotify instance at `fd`: the watch's descriptor or a negative
 * errno. The path named a directory by its end with `dir`. The hold on the file
 * keeps its number, so that the last name that goes meanwhile ends the watch
 * once the hold is given back (`inotify_gone`). The caller holds the big lock
 * for a KRFFS. May sleep.
 */
static int32_t watch_node(int fd, const struct vfs_ref *ref, int dir, uint32_t mask)
{
    const struct vpath *vp = vfs_synth_vpath(ref->mnt, ref->node);
    int follow = dir || !(mask & IN_DONT_FOLLOW);
    struct vfs_stat st;
    uint64_t ino = 0;
    int isdir = 0;
    int32_t rc;

    dir = dir || (mask & IN_ONLYDIR);
    if (vp) {
        rc = watch_synth(vp, vfs_proc_dir_owner(ref), follow, dir, &ino, &isdir);
    } else {
        rc = vfs_getattr(ref->mnt, ref->node, &st);
        ino = st.ino;
        isdir = (st.mode & S_IFMT) == S_IFDIR;
        rc = rc != 0         ? rc
             : dir && !isdir ? -ENOTDIR
             : mnt_is_root(ref->mnt)
                 ? (int32_t)cred_access_node((krffs_node_t *)ref->node, CRED_R, 0)
                 : cred_access_attrs(ref, &st, CRED_R, 0);
    }
    return rc != 0 ? rc : inotify_watch(fd, ref->mnt, ino, isdir, mask);
}

/** `watch_node`, into `*rc`, of the file or directory that the descriptor of
 * the /proc/PID/fd/N link `vp` is open on, with its description held, and under
 * the big lock where its attributes need it, as those of a KRFFS do; or 0 with
 * nothing done for a descriptor of anything else, whose link is watched. */
static int watch_linked(int fd, const struct vpath *vp, int dir, uint32_t mask, int32_t *rc)
{
    struct open_file *held;
    struct vfs_ref obj;
    fd_entry_t src;
    int big, is_file;

    if (proc_fd_entry(vp, &src) != 0) {
        return 0;
    }
    big = ofd_big(src.ofd) ? big_take() : 0;
    is_file = fd_copy_file(&src, &obj, &held) == 0;
    if (is_file) {
        vfs_walk_unlock(obj.mnt);
        *rc = watch_node(fd, &obj, dir, mask);
        vfs_ref_release(&obj);
        fd_ofd_unref(held);
    }
    big_give(big);
    return is_file;
}

/** `watch_node` of the file `ref` that a walk found, or of the one that the
 * link of a descriptor names when the call follows it (`watch_linked`). */
static int32_t watch_found(int fd, const struct vfs_ref *ref, int dir, uint32_t mask)
{
    const struct vpath *vp = vfs_synth_vpath(ref->mnt, ref->node);
    int32_t rc;

    if (vp && vp->kind == VNODE_PROC_FD_LINK && (dir || !(mask & IN_DONT_FOLLOW)) &&
        watch_linked(fd, vp, dir, mask, &rc)) {
        return rc;
    }
    return watch_node(fd, ref, dir, mask);
}

/** `sys_inotify_add_watch` of the path `raw`, copied once from the caller
 * (`user_text`), without the big lock but for a file system that needs it
 * (`resolve_attrs`): a watch's descriptor, a negative errno, or CALL_LOCKED
 * with nothing done for a path that the walk does not finish. */
static int32_t watch_unlocked(int fd, const char *raw, uint32_t mask)
{
    struct unlocked_path up;
    struct vfs_ref ref;
    int dir = 0, big;
    int32_t rc = walk_text_begin(AT_FDCWD, raw, &dir, &up);

    if (rc != 0) {
        return rc;
    }
    rc = resolve_attrs(&up, dir || !(mask & IN_DONT_FOLLOW) ? 0 : VFS_WALK_NOFOLLOW, &ref, &big);
    if (rc != 0) {
        return rc == VFS_CACHED_MISS ? CALL_LOCKED : rc;
    }
    rc = watch_found(fd, &ref, dir, mask);
    if (big) {
        vfs_attrs_unlock(ref.mnt);
    }
    attrs_release(&ref, big);
    return rc;
}

/** `watch_unlocked` by a walk that may sleep, the second try
 * (`vfs_names_lock`). */
static int32_t watch_locked(int fd, const char *raw, uint32_t mask)
{
    struct vfs_ref ref;
    char *path;
    int dir;
    int32_t rc = path_from_text_dir(AT_FDCWD, raw, &path, &dir);

    if (rc != 0) {
        return rc;
    }
    rc = resolve_named(path_name(path), (mask & IN_DONT_FOLLOW) ? VFS_WALK_NOFOLLOW : 0, dir, &ref);
    path_buf_put(path);
    if (rc == 0) {
        rc = watch_found(fd, &ref, dir, mask);
        vfs_ref_release(&ref);
    }
    return rc;
}

/**
 * inotify_add_watch(2): add a watch of the file at the user's path in
 * argument 1, for the events of the mask in argument 2, to the inotify
 * instance at the descriptor in argument 0; the watch descriptor, or a
 * negative errno.
 *
 * The mask is checked first: IN_MASK_ADD with IN_MASK_CREATE, or a mask
 * with no event, is -EINVAL. Then the descriptor: -EBADF when it is not
 * open, -EINVAL when it is no inotify instance. The path is resolved
 * through a final link unless IN_DONT_FOLLOW, it must name a directory
 * under IN_ONLYDIR (-ENOTDIR), and the caller must be able to read what it
 * names (-EACCES), in that order, as on Linux; `inotify_watch` adds the watch,
 * with its own errors. A /proc/PID/fd/N link that is followed watches the file
 * or directory its descriptor is open on (`watch_linked`), as Linux does, so
 * that `udevadm settle`'s watch of /run/udev through an O_PATH descriptor
 * hears the queue's removal. A device node of /dev reports its opens and
 * closes, as udev watches a disk's (`open_done_device`); any other node of
 * /dev, /proc or /sys can be watched and reports nothing, since no call that
 * changes one tells inotify. What `watch_unlocked` leaves has a second try
 * (`watch_locked`, `vfs_names_lock`).
 */
long sys_inotify_add_watch(isr_params_t *params)
{
    int fd = (int)SC_ARG(params, 0);
    const char __user *upath = (const char __user *)SC_ARG(params, 1);
    uint32_t mask = (uint32_t)SC_ARG(params, 2);
    char *raw = NULL;
    int32_t rc;
    int how;

    if (((mask & IN_MASK_ADD) && (mask & IN_MASK_CREATE)) || !(mask & IN_ALL_EVENTS)) {
        return -EINVAL;
    }
    if (!current_proc || !fd_get(current_proc->fds, fd)) {
        return -EBADF;
    }
    if (!inotify_is(fd)) {
        return -EINVAL;
    }
    rc = upath ? user_text(upath, &raw) : -EFAULT;
    if (rc != 0) {
        return rc;
    }
    rc = bkl_held() ? CALL_LOCKED : watch_unlocked(fd, raw, mask);
    if (rc == CALL_LOCKED) {
        how = vfs_names_lock();
        rc = watch_locked(fd, raw, mask);
        vfs_names_unlock(how);
    }
    path_buf_put(raw);
    return rc;
}

/** Read access permission from a synthetic descriptor's retained inode. */
static int32_t access_proc_dir(const fd_entry_t *entry, int mode, int flags, int *handled)
{
    const struct synth_owner *own;
    struct vpath vp;
    struct vfs_ref ref;

    *handled = 0;
    if (!entry->priv)
        return 0;
    if (entry->type == FD_TYPE_SYNTH_DIR) {
        const struct synth_dir *sd = entry->priv;
        own = &sd->own;
        synth_dir_vpath(sd, &vp);
    } else if (entry->type == FD_TYPE_SYNTH_PATH) {
        const struct synth_path *sp = entry->priv;
        own = &sp->own;
        vp = sp->vp;
    } else {
        return 0;
    }
    if (!own->kept || !synth_dir_of_proc(vp.kind))
        return 0;
    *handled = 1;
    ref.mnt = fd_mount(entry);
    ref.node = NULL;
    return access_synth_ref(&ref, &vp, own, mode, 1, flags);
}

/** Check a proc superblock before calling its inode permission hook. */
static int32_t access_proc_fd(fd_entry_t *entry, const struct vfs_stat *st, int mode, int real)
{
    struct vfs_mount *mnt = fd_mount(entry);
    int32_t rc = mnt && mnt->type == &vfs_procfs_type ? access_precheck(mnt, st, mode) : 0;

    return rc != 0 ? rc : procfs_fdinfo_access(entry, real);
}

/** The node of `fd_mount`'s mount whose POSIX ACL `access_fd` consults: the
 * open file's, else the device node `file` names, else NULL. */
static void *access_fd_node(const struct open_file *ofd, const struct vfs_ref *file)
{
    if (ofd && ofd->vmnt) {
        return ofd->vnode;
    }
    if (file->mnt)
        return file->node;
    return ofd && ofd->synth_mnt && ofd->synth_mnt->type == &vfs_devfs_type ? ofd->synth_node
                                                                            : NULL;
}

/**
 * Whether the caller may use what the descriptor `entry` is open on as `mode`
 * asks, for faccessat2's AT_EMPTY_PATH and access(2) of a followed
 * /proc/PID/fd/N: `access_judge` by the real ids unless `flags` has AT_EACCESS,
 * through the mount the descriptor was opened through (`fd_mount`). A file, a
 * named FIFO, or a device opened through a device node is judged by that file's
 * or node's own attributes, and anything else by those fstat reports. A
 * /proc/PID/fd directory is judged first by `access_proc_dir`. With `dir`,
 * for a path that named a directory by its end, anything but a directory is
 * -ENOTDIR. Returns 0 or a negative errno.
 */
static int32_t access_fd(fd_entry_t *entry, int mode, int flags, int dir)
{
    const struct open_file *ofd = entry->ofd;
    struct vfs_ref file;
    struct vfs_stat vst;
    struct kstat st;
    int32_t rc;
    int handled;

    if (mode & ~(R_OK | W_OK | X_OK)) {
        return -EINVAL;
    }
    rc = access_proc_dir(entry, mode, flags, &handled);
    if (handled)
        return rc;
    rc = fstat_fill(entry, &st);
    if (rc != 0) {
        return rc;
    }
    k_memset(&vst, 0, sizeof(vst));
    vst.mode = st.st_mode;
    vst.uid = (uint32_t)st.st_uid;
    vst.gid = (uint32_t)st.st_gid;
    file.mnt = NULL;
    if (ofd && ofd->vmnt && ofd->vnode && entry->type != FD_TYPE_FILE &&
        entry->type != FD_TYPE_DIR) {
        file.mnt = ofd->vmnt; /* a named FIFO */
        file.node = ofd->vnode;
    } else if (ofd && !ofd->vmnt && ofd->dev_mnt && ofd->dev_node) {
        file.mnt = ofd->dev_mnt;
        file.node = ofd->dev_node;
    }
    if (file.mnt) {
        rc = vfs_getattr(file.mnt, file.node, &vst);
        if (rc != 0) {
            return rc;
        }
    } else if (ofd && ofd->vmnt && ofd->vnode && !mnt_is_root(vfs_mount_base(ofd->vmnt))) {
        struct vfs_stat fst; /* a file's: its immutable flag, which fstat leaves out */

        if (vfs_getattr(ofd->vmnt, ofd->vnode, &fst) == 0) {
            vst.flags_known = fst.flags_known;
            vst.flags = fst.flags;
        }
    }
    if (dir && (vst.mode & S_IFMT) != S_IFDIR) {
        return -ENOTDIR;
    }
    rc = access_proc_fd(entry, &vst, mode, !(flags & AT_EACCESS));
    if (rc != 0)
        return rc;
    return access_judge(fd_mount(entry), access_fd_node(ofd, &file), &vst, mode,
                        !(flags & AT_EACCESS));
}

/**
 * faccessat2's AT_EMPTY_PATH: what `dirfd` is open on (`access_fd`), or the
 * working directory for AT_FDCWD (`do_access`). The caller holds the big
 * lock, unless `access_empty_unlocked` says that this needs none. 0 or a
 * negative errno.
 */
static int32_t access_empty(int dirfd, int mode, int flags)
{
    if (dirfd != AT_FDCWD) {
        fd_entry_t *entry = fd_get(current_proc->fds, dirfd);

        return entry ? access_fd(entry, mode, flags, 0) : -EBADF;
    }
    return do_access(NULL, mode, 0, flags);
}

/** Whether `access_empty` of `dirfd` needs no big lock: for a descriptor whose
 * attributes, and the access list of its file, are read without it, as in the
 * access of a path to the same file (`access_path`), and for one that is not
 * open. */
static int access_empty_unlocked(int dirfd)
{
    const fd_entry_t *e = dirfd == AT_FDCWD ? NULL : fd_get(current_proc->fds, dirfd);

    return e ? file_attrs_unlocked(e) || synth_fstat_unlocked(e) : dirfd != AT_FDCWD;
}

/**
 * The body of faccessat(2) and faccessat2(2): access(2) of the user's path
 * `upath` relative to the directory descriptor `dirfd`, or to the working
 * directory for AT_FDCWD, by `do_access` with `flags`. With AT_EMPTY_PATH an
 * empty or null path names what `dirfd` is open on (`access_fd`), or the
 * working directory for AT_FDCWD. Any other flag is -EINVAL, a null path
 * without AT_EMPTY_PATH -EFAULT. A path runs without the big lock where the
 * name cache finishes it (`access_path`), and an empty one where
 * `access_empty_unlocked` says so.
 */
static int32_t access_at(int dirfd, const char __user *upath, int mode, int flags)
{
    int empty = 0, big;
    int32_t rc;

    if (!current_proc) {
        return -ESRCH;
    }
    if (flags & ~(AT_EACCESS | AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) {
        return -EINVAL;
    }
    if (flags & AT_EMPTY_PATH) {
        empty = user_path_empty(upath);
        if (empty < 0) {
            return empty;
        }
    }
    if (!empty) {
        return upath ? access_path(dirfd, upath, mode, flags) : -EFAULT;
    }
    big = access_empty_unlocked(dirfd) ? 0 : big_take();
    rc = access_empty(dirfd, mode, flags);
    big_give(big);
    return rc;
}

/**
 * faccessat(2): access(2) of a path relative to the directory descriptor in
 * argument 0, or to the working directory for AT_FDCWD; the path and the
 * mode are arguments 1 and 2. Linux's call has no flags; libc's flags go
 * to faccessat2.
 */
long sys_faccessat(isr_params_t *params)
{
    return access_at((int)SC_ARG(params, 0), (const char __user *)SC_ARG(params, 1),
                     (int)SC_ARG(params, 2), 0);
}

/**
 * faccessat2(2): faccessat with the flags in argument 3, AT_EACCESS to
 * judge by the effective ids, AT_SYMLINK_NOFOLLOW to judge a final symbolic
 * link itself, and AT_EMPTY_PATH (`access_at`).
 */
long sys_faccessat2(isr_params_t *params)
{
    return access_at((int)SC_ARG(params, 0), (const char __user *)SC_ARG(params, 1),
                     (int)SC_ARG(params, 2), (int)SC_ARG(params, 3));
}

/**
 * chmod of the node `node` of the KRFFS boot root: the owner or a
 * privileged caller (`cred_privileged`) replaces its permission bits with
 * those of `mode`, which stamps its attribute-change time, and anyone else
 * is -EPERM; 0 on success. The root node's mode is never changed,
 * since its set-user-ID bit is the volume's dirty flag (KRFFS_MODE_DIRTY),
 * but the rule still answers, so a caller who does not own `/` gets -EPERM.
 *
 * An unprivileged caller who stores a mode on a file whose group is not one
 * of the caller's loses setgid, on a directory as on a regular file.
 * That is the third set-id clear POSIX names, after write and chown, and
 * the one no clear at a write can stand for, since an owner could make a
 * gid-0 file 02710 by chmod alone and never write it. The clear does not
 * depend on group-execute, as the write clear does, since the caller
 * chooses that bit in the same call. Setuid needs no rule here: only the
 * owner may chmod, and the bit grants that owner's own identity. A halted
 * root (`krffs_root_halted`) is -EROFS before anything else, as a file
 * system turned read-only is on Linux, and a header that cannot be read or
 * a store that fails is -EIO.
 */
static int32_t krffs_chmod_node(krffs_node_t *node, uint32_t mode)
{
    krffs_node_t head;

    if (krffs_root_halted()) {
        return -EROFS;
    }
    if (krffs_node_head(node, &head) != 0) {
        return -EIO;
    }
    if (!inode_owner_or_capable(head.uid)) {
        return -EPERM;
    }
    if (node != krffs_fs->node) {
        uint32_t want = mode & 07777u;

        if (!inode_capable(head.uid, head.gid, CAP_FSETID) && !cred_in_group(head.gid)) {
            want &= ~(uint32_t)KRFFS_MODE_SGID;
        }
        if (krffs_node_set_mode(node, (uint16_t)((head.mode & ~07777u) | want)) != 0) {
            return -EIO;
        }
        krffs_stamp(node, KRFFS_STAMP_ATTR);
    }
    return 0;
}

/**
 * Whether the caller may give a node owned by `ouid` and `ogid` the owner
 * `uid` and the group `gid`, -1 asking for neither, as Linux's `chown_ok`
 * and `chgrp_ok` judge it (fs/attr.c:21-74): an owner given, even the one
 * the node has, takes the owner naming itself or a privileged caller, and a
 * group given the owner naming the node's group or one of its own, or a
 * privileged caller. Every chown applies it before it looks at what would
 * change. 0 or -EPERM.
 */
static int32_t chown_rule(uint32_t ouid, uint32_t ogid, uint32_t uid, uint32_t gid)
{
    uint32_t fsuid = current_fsuid();

    if (inode_capable(ouid, ogid, CAP_CHOWN)) {
        return 0;
    }
    if (uid != (uint32_t)-1 && (fsuid != ouid || uid != ouid)) {
        return -EPERM;
    }
    if (gid != (uint32_t)-1 && (fsuid != ouid || (gid != ogid && !cred_in_group(gid)))) {
        return -EPERM;
    }
    return 0;
}

/**
 * Plan Linux's chown in `st`: check supplied IDs, including unchanged
 * ones, and permission to clear set-id bits. Return the setattr mask,
 * including an attribute-change time when nothing else changes, or -EPERM.
 */
static int vfs_chown_plan(struct vfs_stat *st, uint32_t uid, uint32_t gid)
{
    uint32_t clear = chown_setid_bits(st->mode, st->uid, st->gid);
    int what = 0;

    if (chown_rule(st->uid, st->gid, uid, gid) != 0 ||
        (clear && !inode_owner_or_capable(st->uid))) {
        return -EPERM;
    }
    if (clear && gid != (uint32_t)-1 && !cred_in_group(gid) &&
        !inode_capable(st->uid, st->gid, CAP_FSETID)) {
        clear |= st->mode & 02000u;
    }
    if (uid != (uint32_t)-1) {
        st->uid = uid;
        what |= VFS_SET_UID;
    }
    if (gid != (uint32_t)-1) {
        st->gid = gid;
        what |= VFS_SET_GID;
    }
    if (clear) {
        st->mode &= ~clear;
        what |= VFS_SET_MODE;
    }
    return what ? what : VFS_SET_CTIME;
}

/**
 * Apply the chown plan to a node of the KRFFS boot root and return its
 * inotify mask in `events`. The root's mode field holds the dirty bit,
 * so present it to the plan as a directory, whose set-id bits stay. The
 * set-id clear is stored before the ids, so that a store that fails leaves
 * the owner as it was. 0, -EPERM, -EROFS on a halted root, or -EIO for a
 * header that cannot be read or a store that fails.
 */
static int32_t krffs_chown_node(krffs_node_t *node, uint32_t uid, uint32_t gid, uint32_t *events)
{
    krffs_node_t head;
    struct vfs_stat st;
    int what, which;

    if (krffs_root_halted()) {
        return -EROFS;
    }
    if (krffs_node_head(node, &head) != 0) {
        return -EIO;
    }
    k_memset(&st, 0, sizeof(st));
    st.mode = node == krffs_fs->node ? S_IFDIR : krffs_mode_type(head.mode) | (head.mode & 07777u);
    st.uid = head.uid;
    st.gid = head.gid;
    what = vfs_chown_plan(&st, uid, gid);
    if (what < 0) {
        return what;
    }
    which = ((what & VFS_SET_UID) ? KRFFS_SET_UID : 0) | ((what & VFS_SET_GID) ? KRFFS_SET_GID : 0);
    if ((what & VFS_SET_MODE) &&
        krffs_node_set_mode(node, (uint16_t)((head.mode & ~07777u) | (st.mode & 07777u))) != 0) {
        return krffs_root_halted() ? -EROFS : -EIO;
    }
    if (which && krffs_node_set_owner(node, st.uid, st.gid, which) != 0) {
        return krffs_root_halted() ? -EROFS : -EIO;
    }
    krffs_stamp(node, KRFFS_STAMP_ATTR);
    *events = vfs_setattr_events(what);
    return 0;
}

/**
 * The core of chmod(2) and fchmodat(2): set the permission bits of the file
 * at `name`, leading '/' stripped, through a final symbolic link, to those
 * of `mode`; 0 or a negative errno. A path that named a directory by its
 * end, `dir`, must reach one, as in `do_access`.
 *
 * A node of the KRFFS boot root follows `krffs_chmod_node`. A node of a
 * mounted type follows the same rule, the owner or a privileged caller and
 * otherwise -EPERM, and an unprivileged caller loses setgid on a file or a
 * directory whose group is not one of the caller's; the read, the check
 * and the store are one hold of the mount's namespace lock. A pty slave
 * (/dev/pts/N) stores the bits on the pty, its owner or a privileged caller
 * only, which dropbear does before it hands the terminal to the user;
 * -ENOENT when the pty is gone. An entry root made under /dev keeps its
 * own (`chmod_made`). Every other /dev, /proc or /sys node has fixed
 * metadata: a caller whose file-system uid is 0 succeeds without a change,
 * and anyone else is -EPERM.
 *
 * The walk takes the lock of the mount it ends on, where the type asks for
 * one, and the lookup, the check and the store are one hold of it: a node of
 * a mounted KRFFS volume is its offset, which a growing write that held the
 * lock would move, and a store made at the offset the walk found would
 * change whatever the volume put there since.
 */
/**
 * chmod of the entry `id` root made under /dev (devtree.h): its owner or a
 * privileged caller sets its permission bits, an unprivileged one losing
 * setgid on an entry whose group is not one of the caller's. 0, -ENOENT for
 * an entry that is gone, or -EPERM.
 */
static int32_t chmod_made(int id, uint32_t mode)
{
    struct devtree_attr a;
    uint32_t bits;
    int32_t rc;

    do {
        if (devtree_attr(id, &a) != 0) {
            return -ENOENT;
        }
        if (!inode_owner_or_capable(a.uid)) {
            return -EPERM;
        }
        bits = mode & 07777u;
        if (!inode_capable(a.uid, a.gid, CAP_FSETID) && !cred_in_group(a.gid)) {
            bits &= ~02000u;
        }
        rc = devtree_setattr(id, &a, bits, (uint32_t)-1, (uint32_t)-1);
    } while (rc == -EAGAIN); /* another call changed what the caller was judged by */
    return rc;
}

/**
 * chown of the entry `id` root made under /dev, by `chown_rule`; -1 leaves
 * a field. 0, -ENOENT for an entry that is gone, or -EPERM.
 */
static int32_t chown_made(int id, uint32_t uid, uint32_t gid)
{
    struct devtree_attr a;
    int32_t rc;

    do {
        if (devtree_attr(id, &a) != 0) {
            return -ENOENT;
        }
        rc = chown_rule(a.uid, a.gid, uid, gid);
        if (rc != 0) {
            return rc;
        }
        rc = devtree_setattr(id, &a, (uint32_t)-1, uid, gid);
    } while (rc == -EAGAIN); /* as in `chmod_made` */
    return rc;
}

/**
 * chmod of the device `name` under /dev: its owner or a privileged caller
 * sets its permission bits, as udev sets those of Linux's devtmpfs nodes
 * (`devfs_setattr`); 0, -ENOENT, -ENOSPC or -EPERM.
 */
static int32_t chmod_dev(const char *name, uint32_t mode)
{
    uint32_t uid, gid;
    int32_t rc;

    do {
        if (devfs_owner(name, &uid, &gid) != 0) {
            return -ENOENT;
        }
        if (!inode_owner_or_capable(uid)) {
            return -EPERM;
        }
        rc = devfs_setattr(name, uid, gid, mode & 0777u, (uint32_t)-1, (uint32_t)-1);
    } while (rc == -EAGAIN); /* as in `chmod_made` */
    return rc;
}

/**
 * chown of the device `name` under /dev, by `chown_rule`; -1 leaves a
 * field. 0, -ENOENT, -ENOSPC or -EPERM.
 */
static int32_t chown_dev(const char *name, uint32_t uid, uint32_t gid)
{
    uint32_t ouid, ogid;
    int32_t rc;

    do {
        if (devfs_owner(name, &ouid, &ogid) != 0) {
            return -ENOENT;
        }
        rc = chown_rule(ouid, ogid, uid, gid);
        if (rc != 0) {
            return rc;
        }
        rc = devfs_setattr(name, ouid, ogid, (uint32_t)-1, uid, gid);
    } while (rc == -EAGAIN); /* as in `chmod_made` */
    return rc;
}

/**
 * chown of the pty slave or the ptmx numbered `index` (pty.h), which keeps its
 * owner and group, by `chown_rule`, as a devpts node takes it on Linux; -1
 * leaves a field. The judgement and the stores are one hold of `tty_mutex`,
 * where Linux holds the inode's lock. 0, -EPERM, or `gone` for a pair that is
 * no longer there.
 */
static int32_t chown_pty(int index, uint32_t uid, uint32_t gid, int32_t gone)
{
    struct pts_node *pt;
    int32_t rc;

    mutex_lock(&tty_mutex);
    pt = pts_node_at(index);
    rc = pt ? chown_rule(pt->uid, pt->gid, uid, gid) : gone;
    if (rc == 0 && uid != (uint32_t)-1) {
        pt->uid = uid;
    }
    if (rc == 0 && gid != (uint32_t)-1) {
        pt->gid = gid;
    }
    mutex_unlock(&tty_mutex);
    return rc;
}

/** chmod of the node `chown_pty` takes to `mode`, by its owner or a privileged
 * caller, in one hold as there. 0, -EPERM or `gone`. */
static int32_t chmod_pty(int index, uint32_t mode, int32_t gone)
{
    struct pts_node *pt;
    int32_t rc;

    mutex_lock(&tty_mutex);
    pt = pts_node_at(index);
    rc = !pt ? gone : inode_owner_or_capable(pt->uid) ? 0 : -EPERM;
    if (rc == 0) {
        pt->mode = (uint16_t)(mode & 0777u);
    }
    mutex_unlock(&tty_mutex);
    return rc;
}

/**
 * chown of a node whose owner `ouid` and group `ogid` do not change: what
 * `chown_rule` allows that names the ids the node has, and -EPERM for any
 * other. 0 or -EPERM.
 */
static int32_t chown_fixed(uint32_t ouid, uint32_t ogid, uint32_t uid, uint32_t gid)
{
    int32_t rc = chown_rule(ouid, ogid, uid, gid);

    if (rc == 0 && ((uid != (uint32_t)-1 && uid != ouid) || (gid != (uint32_t)-1 && gid != ogid))) {
        rc = -EPERM;
    }
    return rc;
}

static int32_t chmod_fd(fd_entry_t *entry, uint32_t mode);

/**
 * chmod of the /dev, /proc or /sys node `vp` itself: a pty slave on the pty,
 * its owner or a privileged caller only, -ENOENT when the pty is gone; an
 * entry root made under /dev by `chmod_made`; a device by `chmod_dev`; and a
 * /proc/PID/fd/N link, as any symbolic link, -EOPNOTSUPP, as Linux 6.12's
 * `notify_change` answers. A followed link is the caller's
 * (`chmod_proc_link`). Every other node has fixed metadata, which root's
 * request leaves as it is.
 */
static int32_t chmod_synth(const struct vpath *vp, uint32_t mode)
{
    if (vp->kind == VNODE_PTS) {
        return chmod_pty(vp->pts_index, mode, -ENOENT);
    }
    if (vp->kind == VNODE_DEV_MADE) {
        return chmod_made(vp->syskey, mode);
    }
    if (vp->kind == VNODE_DEV && vp->name[0] != '\0') {
        return chmod_dev(vp->name, mode);
    }
    if (synth_is_link(vp)) {
        return -EOPNOTSUPP; /* a link's mode does not change, as on Linux */
    }
    return current_fsuid() == 0 ? 0 : -EPERM; /* fixed metadata root owns */
}

/**
 * chmod of a followed /proc/PID/fd/N link `vp`: what the descriptor it names
 * is open on (`chmod_fd`), as Linux follows the link to the descriptor's
 * path, which udev's chmod of an O_PATH descriptor takes. 0 or a negative
 * errno, an error of `proc_fd_follow` among them.
 */
static int32_t chmod_proc_link(const struct vpath *vp, uint32_t mode)
{
    fd_entry_t src;
    int32_t rc = proc_fd_follow(vp, &src, 0);

    if (rc == 0) {
        rc = chmod_fd(&src, mode);
        fd_peek_drop(&src);
    }
    return rc;
}

/**
 * Set the mode of the node `ref` of a mounted type, or of a bind of the
 * KRFFS root, to `mode`: its owner or a privileged caller, -EPERM for
 * another, and the setgid bit dropped for a caller outside the file's group
 * who lacks privilege. With `link_refused`, a symbolic link is -EOPNOTSUPP,
 * as Linux answers for a link's mode. The read, the check and the store are
 * one step under the file's lock (`vfs_node_lock`), and with `st`, the stamp
 * of the walk that found the file, the store is CALL_AGAIN when what the
 * walk found changed before it (`walk_handoff`). 0 or a negative errno.
 */
static int32_t chmod_vfs(const struct vfs_ref *ref, uint32_t mode, int link_refused,
                         const struct vfs_stamp *st)
{
    struct vfs_stat vst;
    int32_t rc;

    vfs_node_lock(ref);
    rc = vfs_getattr(ref->mnt, ref->node, &vst);
    if (rc == 0 && link_refused && (vst.mode & 0170000u) == 0120000u) {
        rc = -EOPNOTSUPP;
    }
    if (rc == 0 && !inode_owner_or_capable(vst.uid)) {
        rc = -EPERM;
    }
    if (rc == 0 && st) {
        rc = walk_handoff(st);
    }
    if (rc == 0) {
        if (!inode_capable(vst.uid, vst.gid, CAP_FSETID) && !cred_in_group(vst.gid)) {
            mode &= ~02000u;
        }
        vst.mode = mode;
        rc = attr_store(ref, VFS_SET_MODE, &vst);
    }
    vfs_node_unlock(ref);
    return rc;
}

/**
 * Set the mode of the file `name`, resolved against `dir`, for chmod,
 * fchmodat and fchmodat2.  A nonzero `follow` follows a last symbolic link;
 * zero gives -EOPNOTSUPP for a link, as Linux does, since a link has no mode
 * of its own.  A read-only mount or file system is -EROFS once the path
 * resolves, before any other check, as Linux's `chmod_common` takes
 * `mnt_want_write` first (`attr_read_only`); a followed /proc/PID/fd/N is
 * judged by the descriptor's own mount (`chmod_proc_link`), and one
 * unfollowed is looked up first (`proc_fd_link_lookup`).  Under the file's
 * lock, and before the change, the call checks that nothing has changed
 * what a path names since its walk (`walk_handoff`), and runs again from
 * the walk when something has.  Returns 0 or a negative errno.
 */
static int32_t do_chmod(const char *name, uint32_t mode, int dir, int follow)
{
    const void *keeps;
    struct vpath vp;
    const struct vpath *svp;
    struct vfs_ref ref;
    struct vfs_stamp st;
    krffs_node_t *node;
    int32_t rc;

    keeps = vfs_walk_keeps_mark();
again:
    vfs_walk_keeps_back(keeps);
    rc = resolve_named(name, VFS_WALK_LOCK | (follow ? 0 : VFS_WALK_NOFOLLOW), dir, &ref);
    if (rc != 0) {
        return rc;
    }
    walk_taken(&st, ref.mnt);
    svp = vfs_synth_vpath(ref.mnt, ref.node);
    if (svp && svp->kind == VNODE_PROC_FD_LINK && (follow || dir)) {
        vp = *svp;
        vfs_walk_unlock(ref.mnt);
        rc = chmod_proc_link(&vp, mode);
        vfs_ref_release(&ref);
        return rc;
    }
    if (svp && svp->kind == VNODE_PROC_FD_LINK) {
        struct kstat ks;

        rc = proc_fd_link_lookup(svp, &ks, 0);
        if (rc != 0) {
            vfs_walk_unlock(ref.mnt);
            vfs_ref_release(&ref);
            return rc;
        }
    }
    if (attr_read_only(ref.mnt)) {
        vfs_walk_unlock(ref.mnt);
        vfs_ref_release(&ref);
        return -EROFS;
    }
    if (svp) {
        vp = *svp;
        vfs_walk_unlock(ref.mnt);
        vfs_ref_release(&ref);
        if (!follow && !dir && synth_is_link(&vp)) {
            return -EOPNOTSUPP; /* a link's mode does not change, as on Linux */
        }
        rc = walk_handoff(&st);
        if (rc == CALL_AGAIN) {
            goto again;
        }
        return chmod_synth(&vp, mode);
    }
    if (!mnt_is_root(vfs_mount_base(ref.mnt))) {
        rc = chmod_vfs(&ref, mode, !follow, &st);
        vfs_walk_unlock(ref.mnt);
        if (rc == 0) {
            attr_told(name, ref.mnt, ref.node, IN_ATTRIB, 0);
        }
        vfs_ref_release(&ref);
        if (rc == CALL_AGAIN) {
            goto again;
        }
        return rc;
    }
    node = ref.node;
    rc = walk_handoff(&st);
    rc = rc == 0 ? krffs_chmod_node(node, mode) : rc;
    vfs_walk_unlock(ref.mnt);
    if (rc == 0) {
        attr_told(name, ref.mnt, ref.node, IN_ATTRIB, 1);
    }
    vfs_ref_release(&ref);
    if (rc == CALL_AGAIN) {
        goto again;
    }
    return rc;
}

/* The ids of a chown, as the call names them in its user namespace or as the
 * kernel does (`chown_ids_named`). */
struct chown_ids {
    uint32_t uid, gid;
};

static int32_t chown_fd(fd_entry_t *entry, uint32_t uid, uint32_t gid);
static int32_t chown_ids_named(uint32_t *uid, uint32_t *gid);

/* One chown of a /proc/PID/fd/N link at a time, from the lookup that gives the
 * link its owner to the store of the one it was judged by, where Linux holds
 * the inode's lock. */
static struct mutex proc_link_chown = {0,
                                       -1,
                                       0,
                                       {0}
#ifdef RACH2_LOCKDEP
                                       ,
                                       LOCKDEP_MAP_STATIC("proc_link_chown")
#endif
};

/**
 * chown of a /proc/PID/fd/N link `vp` itself, for lchown(2) and fchownat(2)
 * with AT_SYMLINK_NOFOLLOW, whose lookup `proc_fd_link_lookup` has made and
 * whose attributes it gave in `ks`, and for fchownat(2) with AT_EMPTY_PATH
 * of an O_PATH descriptor of the link, `ks` NULL, whose record `held` keeps
 * the owner its node had, as Linux's held inode does, with no lookup made
 * again: the process's (`synth_pid_owner`), root's once it is gone, when the
 * record is not kept. The rule is `chown_rule` over that owner and group,
 * and what it allows is stored in the node's kept owners
 * (`procfs_owner_chown`), as Linux's `proc_setattr` stores it in the inode,
 * until a lookup gives the link its process's owner again
 * (`tid_fd_revalidate`, fs/proc/fd.c). The caller holds `proc_link_chown`. 0 or
 * -EPERM.
 */
static int32_t chown_proc_link(const struct vpath *vp, const struct synth_owner *held,
                               const struct kstat *ks, uint32_t uid, uint32_t gid)
{
    struct kstat s;
    int32_t rc;

    if (!ks) {
        k_memset(&s, 0, sizeof(s));
        s.st_mode = 0120000u;
        synth_pid_owner(procfs_resolve_id(vp), &s);
        if (held && held->kept) {
            s.st_uid = held->uid;
            s.st_gid = held->gid;
        }
        ks = &s;
    }
    rc = chown_rule((uint32_t)ks->st_uid, (uint32_t)ks->st_gid, uid, gid);
    if (rc == 0) {
        procfs_owner_chown(vp, held, uid, gid);
    }
    return rc;
}

/**
 * chown of the /dev or /proc node `vp` itself, for the path forms and for a
 * descriptor opened with O_PATH on one, to the kernel's ids `uid` and `gid`.
 * A pty slave keeps its owner and group on the pty (`chown_pty`), an entry
 * root made under /dev its own (`chown_made`), and a device its own
 * (`chown_dev`); a /proc/PID/fd/N link, followed or not, is `do_chown`'s.
 * Every other node has a fixed owner, the one its stat gives
 * (`chown_fixed`). 0 or a negative errno, -ENOENT for a pty or a node that
 * is gone among them.
 */
static int32_t chown_synth(const struct vpath *vp, uint32_t uid, uint32_t gid)
{
    struct kstat ks;
    int32_t rc;

    if (vp->kind == VNODE_DEV_MADE) {
        return chown_made(vp->syskey, uid, gid);
    }
    if (vp->kind == VNODE_DEV && vp->name[0] != '\0') {
        return chown_dev(vp->name, uid, gid);
    }
    if (vp->kind == VNODE_PTS) {
        return chown_pty(vp->pts_index, uid, gid, -ENOENT);
    }
    rc = synth_stat(vp, &ks, 0);
    return rc != 0 ? rc : chown_fixed((uint32_t)ks.st_uid, (uint32_t)ks.st_gid, uid, gid);
}

/**
 * Change the owner and group of the node `ref` of a mounted type, or of a
 * bind of the KRFFS root, to `uid` and `gid` by `vfs_chown_plan`, the plan
 * into `*what`. The read, the plan and the store are one step under the
 * file's lock, for the reason `do_chown` gives, and with `st` the store is
 * CALL_AGAIN when what the walk of that stamp found changed before it
 * (`walk_handoff`). The call is a writer of the mount from before the file
 * loses its capabilities, so that a remount read-only refuses both changes or
 * neither. 0 or a negative errno.
 */
static int32_t chown_vfs(const struct vfs_ref *ref, uint32_t uid, uint32_t gid, int *what,
                         const struct vfs_stamp *st)
{
    struct vfs_stat vst;
    int32_t rc;

    vfs_node_lock(ref);
    rc = vfs_getattr(ref->mnt, ref->node, &vst);
    *what = 0;
    if (rc == 0 && st) {
        rc = walk_handoff(st);
    }
    if (rc == 0) {
        *what = vfs_chown_plan(&vst, uid, gid);
        rc = *what < 0 ? *what : fd_mount_write_begin(ref->mnt);
        if (rc == 0) {
            if ((vst.mode & S_IFMT) != S_IFDIR) {
                rc = filecap_kill(ref->mnt, ref->node);
            }
            if (rc == 0) {
                rc = vfs_setattr(ref->mnt, ref->node, *what, &vst);
            }
            fd_mount_write_end(ref->mnt);
        }
    }
    vfs_node_unlock(ref);
    return rc;
}

/**
 * chown of a followed /proc/PID/fd/N link `vp`: what the descriptor it names
 * is open on (`chown_fd`), as Linux follows the link to the descriptor's
 * path, with the ids as the caller's namespace names them. 0 or a negative
 * errno, an error of `proc_fd_follow` among them.
 */
static int32_t chown_proc_follow(const struct vpath *vp, uint32_t uid, uint32_t gid)
{
    fd_entry_t src;
    int32_t rc = proc_fd_follow(vp, &src, 0);

    if (rc == 0) {
        rc = chown_fd(&src, uid, gid);
        fd_peek_drop(&src);
    }
    return rc;
}

/**
 * chown core for the path forms: the file at `name`, leading '/' stripped,
 * through a final symbolic link when `follow`, as chown(2) and fchownat(2)
 * without AT_SYMLINK_NOFOLLOW go, and the link itself otherwise, as lchown(2)
 * and fchownat(2) with the flag go, to `uid` and `gid` as the caller's user
 * namespace names them. Once the path resolves, a read-only mount or file
 * system is -EROFS (`attr_read_only`), then an id the namespace does not map
 * -EINVAL, as Linux's `do_fchownat` takes `mnt_want_write` before
 * `chown_common` maps the ids; a followed /proc/PID/fd/N is judged through
 * the descriptor (`chown_proc_follow`), and one unfollowed is looked up
 * first and changed itself (`chown_proc_link`). A /dev or /proc node is
 * `chown_synth`'s, a node of a mounted type follows `vfs_chown_plan`, and a
 * KRFFS node `krffs_chown_node`; the boot root has no links, so there
 * `follow` changes nothing. A path that named a directory by its end,
 * `dir`, follows a final link either way and must reach a directory
 * (`resolve_named`). The walk
 * keeps its mount's lock through the store, as `do_chmod`'s does, and for
 * the same reason.
 *
 * On a mounted type the read, the plan and the store are one step under the
 * file's lock, or the mount's namespace lock on a type whose files have none
 * (`file_lock`). Were the lock taken inside `vfs_setattr`, the
 * plan would be made from attributes another process can change while this
 * one waits for the lock: a privileged chown planned over a 0755 file would
 * store the new owner without the set-id clear the file earned from a chmod
 * that came in between, and leave a set-id program with an owner the caller
 * chose. The lock is recursive for its holder, so the calls under it take
 * it again for nothing. Under it, and before the store, the call checks
 * that nothing has changed what a path names since its walk
 * (`walk_handoff`), and runs again from the walk when something has.
 */
static int32_t do_chown(const char *name, uint32_t uid, uint32_t gid, int follow, int dir)
{
    const void *keeps;
    struct vpath vp;
    const struct vpath *svp;
    struct vfs_ref ref;
    struct vfs_stamp st;
    struct chown_ids to; /* the kernel's, of `uid` and `gid` */
    krffs_node_t *node;
    int32_t rc;
    uint32_t events = 0;

    keeps = vfs_walk_keeps_mark();
again:
    vfs_walk_keeps_back(keeps);
    to.uid = uid;
    to.gid = gid;
    rc = resolve_named(name, (follow ? 0 : VFS_WALK_NOFOLLOW) | VFS_WALK_LOCK, dir, &ref);
    if (rc != 0) {
        return rc;
    }
    walk_taken(&st, ref.mnt);
    svp = vfs_synth_vpath(ref.mnt, ref.node);
    if (svp && svp->kind == VNODE_PROC_FD_LINK && (follow || dir)) {
        vp = *svp;
        vfs_walk_unlock(ref.mnt);
        rc = chown_proc_follow(&vp, uid, gid);
        vfs_ref_release(&ref);
        return rc;
    }
    if (svp && svp->kind == VNODE_PROC_FD_LINK) {
        struct kstat ks;

        vp = *svp;
        vfs_walk_unlock(ref.mnt);
        mutex_lock(&proc_link_chown);
        rc = proc_fd_link_lookup(&vp, &ks, 0);
        if (rc == 0) {
            rc = attr_read_only(ref.mnt) ? -EROFS : chown_ids_named(&to.uid, &to.gid);
        }
        if (rc == 0) {
            rc = chown_proc_link(&vp, NULL, &ks, to.uid, to.gid);
        }
        mutex_unlock(&proc_link_chown);
        vfs_ref_release(&ref);
        return rc;
    }
    rc = attr_read_only(ref.mnt) ? -EROFS : chown_ids_named(&to.uid, &to.gid);
    if (rc != 0) {
        vfs_walk_unlock(ref.mnt);
        vfs_ref_release(&ref);
        return rc;
    }
    if (svp) {
        const struct synth_owner *own = vfs_proc_dir_owner(&ref);

        if (own) {
            rc = chown_fixed(own->uid, own->gid, to.uid, to.gid);
            vfs_walk_unlock(ref.mnt);
            vfs_ref_release(&ref);
            return rc;
        }
        vp = *svp;
        vfs_walk_unlock(ref.mnt);
        vfs_ref_release(&ref);
        rc = walk_handoff(&st);
        if (rc == CALL_AGAIN) {
            goto again;
        }
        return chown_synth(&vp, to.uid, to.gid);
    }
    if (!mnt_is_root(vfs_mount_base(ref.mnt))) {
        int what;

        rc = chown_vfs(&ref, to.uid, to.gid, &what, &st);
        vfs_walk_unlock(ref.mnt);
        if (rc == 0) {
            attr_told(name, ref.mnt, ref.node, vfs_setattr_events(what), 0);
        }
        vfs_ref_release(&ref);
        if (rc == CALL_AGAIN) {
            goto again;
        }
        return rc;
    }
    node = ref.node;
    rc = walk_handoff(&st);
    rc = rc == 0 ? krffs_chown_node(node, to.uid, to.gid, &events) : rc;
    vfs_walk_unlock(ref.mnt);
    if (rc == 0) {
        attr_told(name, ref.mnt, ref.node, events, 1);
    }
    vfs_ref_release(&ref);
    if (rc == CALL_AGAIN) {
        goto again;
    }
    return rc;
}

/** The change of chmod, fchmodat and fchmodat2 (`attr_change_t`), `arg` the
 * mode: `do_chmod`'s for a file of a mounted type. */
static int32_t chmod_walked(const struct vfs_ref *ref, int follow, const void *arg,
                            uint32_t *events, const struct vfs_stamp *st)
{
    *events = IN_ATTRIB;
    return attr_read_only(ref->mnt) ? -EROFS : chmod_vfs(ref, *(const uint32_t *)arg, !follow, st);
}

/** `do_chmod` of the canonical `path`, for `attr_change_from_user`. */
static int32_t chmod_locked(const char *path, int dir, int follow, const void *arg)
{
    return do_chmod(path_name(path), *(const uint32_t *)arg, dir, follow);
}

/**
 * chmod(2): set the permission bits of the file at the user's path in
 * argument 0 to those of the mode in argument 1 (`do_chmod`); 0 or a
 * negative errno, -EFAULT for a NULL path. This call and the others of its
 * family run without the big lock, which `attr_change_from_user` takes while a
 * KRFFS is mounted and `chmod_fd` for a descriptor that needs it.
 */
long sys_chmod(isr_params_t *params)
{
    uint32_t mode = (uint32_t)SC_ARG(params, 1);

    if (!current_proc) {
        return -EFAULT;
    }
    return attr_change_from_user(AT_FDCWD, (const char __user *)SC_ARG(params, 0), 1, chmod_walked,
                                 chmod_locked, &mode);
}

/**
 * fchmodat(2): chmod(2) of a path relative to the directory descriptor in
 * argument 0, or to the working directory for AT_FDCWD; the path and the
 * mode are arguments 1 and 2. The system call takes no flags, and a final
 * symbolic link is followed.
 */
long sys_fchmodat(isr_params_t *params)
{
    uint32_t mode = (uint32_t)SC_ARG(params, 2);

    if (!current_proc) {
        return -EFAULT;
    }
    return attr_change_from_user((int)SC_ARG(params, 0), (const char __user *)SC_ARG(params, 1), 1,
                                 chmod_walked, chmod_locked, &mode);
}

/**
 * fchmodat2(2): fchmodat(2) with Linux's flags in argument 3.
 * AT_SYMLINK_NOFOLLOW leaves a final symbolic link unfollowed, whose mode
 * does not change, -EOPNOTSUPP, and AT_EMPTY_PATH with an empty path
 * changes what `dirfd` is open on, an O_PATH descriptor's included, or the
 * working directory for AT_FDCWD; any other bit is -EINVAL. An empty path
 * without AT_EMPTY_PATH is -ENOENT, and a NULL one -EFAULT. systemd's
 * udevd sets a device node's mode through it.
 */
long sys_fchmodat2(isr_params_t *params)
{
    int dirfd = (int)SC_ARG(params, 0);
    const char __user *upath = (const char __user *)SC_ARG(params, 1);
    uint32_t mode = (uint32_t)SC_ARG(params, 2);
    int flags = (int)SC_ARG(params, 3);
    int empty = 0, how;
    int32_t rc;

    if (!current_proc) {
        return -ESRCH;
    }
    if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) {
        return -EINVAL;
    }
    if (!upath) {
        return -EFAULT;
    }
    if (flags & AT_EMPTY_PATH) {
        empty = user_path_empty(upath);
        if (empty < 0) {
            return empty;
        }
    }
    if (empty && dirfd != AT_FDCWD) {
        fd_entry_t *entry = fd_get(current_proc->fds, dirfd);

        return entry ? chmod_fd(entry, mode) : -EBADF;
    }
    if (empty) {
        how = vfs_names_lock();
        rc = do_chmod(NULL, mode, 0, 1);
        vfs_names_unlock(how);
        return rc;
    }
    return attr_change_from_user(dirfd, upath, !(flags & AT_SYMLINK_NOFOLLOW), chmod_walked,
                                 chmod_locked, &mode);
}

/**
 * fchmod of the descriptor `entry` when it is on no file of a file system:
 * a pty slave stores the bits on the pty under the owner-or-root rule
 * (-EBADF when the pty is gone), a directory made under /dev on the entry
 * (`chmod_made`), a device on its node (`chmod_dev`), and any other has
 * fixed metadata, which root's request leaves as it is and anyone else's is
 * -EPERM.
 */
static int32_t fchmod_synth(fd_entry_t *entry, uint32_t mode)
{
    if (entry->type == FD_TYPE_SYNTH_PATH) { /* a link's own: -EOPNOTSUPP */
        return entry->priv ? chmod_synth((const struct vpath *)entry->priv, mode) : -EBADF;
    }
    if (synth_fd_made(entry)) {
        return chmod_made(synth_fd_made(entry), mode);
    }
    if (fd_dev_name(entry)) {
        return chmod_dev(fd_dev_name(entry), mode);
    }
    if (entry->type == FD_TYPE_PTS) {
        return chmod_pty(pty_slave_index(entry), mode, -EBADF);
    }
    return current_fsuid() == 0 ? 0 : -EPERM;
}

/**
 * fchmod(2): set the permission bits of what the descriptor in argument 0
 * is open on to those of the mode in argument 1, under the rules `do_chmod`
 * keeps; 0 or a negative errno. A node of the KRFFS boot root or of a
 * mounted type stores the mode, a pty slave stores it on the pty, -EBADF
 * when the pty is gone, and every other descriptor has fixed metadata, as
 * its path has: a caller whose file-system uid is 0 succeeds without a
 * change, and anyone else is -EPERM. A descriptor that is not open, or was
 * opened with O_PATH, is -EBADF, as on Linux.
 */
long sys_fchmod(isr_params_t *params)
{
    int fd = (int)SC_ARG(params, 0);
    uint32_t mode = (uint32_t)SC_ARG(params, 1);
    fd_entry_t *entry;

    if (!current_proc) {
        return -ESRCH;
    }
    entry = fd_get(current_proc->fds, fd);
    if (!entry || (entry->flags & FD_FLAG_PATH)) {
        return -EBADF;
    }
    return chmod_fd(entry, mode);
}

/**
 * The file a descriptor is open on that is no file or directory of its own
 * kind: a named FIFO's node (`vmnt`, `vnode`), or the device node a device
 * was opened through (`dev_mnt`, `dev_node`), into `*file`. 0 when `entry`
 * has none. Its attributes are the node's, as Linux's `fchmod` and `fchown`
 * of such a descriptor change the inode its path names.
 */
static int fd_node_file(const fd_entry_t *entry, struct vfs_ref *file)
{
    const struct open_file *ofd = entry->ofd;

    if (!ofd || entry->type == FD_TYPE_FILE || entry->type == FD_TYPE_DIR) {
        return 0;
    }
    if (ofd->vmnt && ofd->vnode) {
        file->mnt = ofd->vmnt;
        file->node = ofd->vnode;
        return 1;
    }
    if (ofd->dev_mnt && ofd->dev_node) {
        file->mnt = ofd->dev_mnt;
        file->node = ofd->dev_node;
        return 1;
    }
    return 0;
}

/**
 * The file whose attributes a change through the descriptor `entry` changes,
 * into `*file`: the file or directory it is open on, or its node
 * (`fd_node_file`). 0 when it has none, as a descriptor on /dev, /proc or a
 * socket.
 */
static int fd_attr_file(const fd_entry_t *entry, struct vfs_ref *file)
{
    const struct open_file *ofd = entry->ofd;

    if ((entry->type == FD_TYPE_FILE || entry->type == FD_TYPE_DIR) && ofd && ofd->vmnt &&
        ofd->vnode) {
        file->mnt = ofd->vmnt;
        file->node = ofd->vnode;
        return 1;
    }
    return fd_node_file(entry, file);
}

/** The big lock for a change of the attributes of what `entry` is open on:
 * none for a file that `mnt_writes_unlocked` admits, which changes under its
 * own lock, or for a descriptor on no file whose attributes are read without it
 * (`fstat_unlocked`), since those that can change have locks of their own, and
 * taken for any other unless the caller holds it. Returns whether it was taken,
 * for `big_give`. */
static int fd_attr_lock(const fd_entry_t *entry)
{
    struct vfs_ref file;
    int free = fd_attr_file(entry, &file) ? mnt_writes_unlocked(file.mnt) : fstat_unlocked(entry);

    return free ? 0 : big_take();
}

/**
 * The boot root's KRFFS node the descriptor `entry` refers to, its
 * description's, its own or that of the node a FIFO or a device was opened
 * through (`fd_node_file`), or NULL for one on no KRFFS root. A relocation
 * moves a file and repoints its descriptions and descriptors under the
 * root's namespace lock (`fd_ofd_repoint`, `fd_table_repoint`), so a caller
 * that changes the node reads it under that lock and changes it before
 * letting go (`krffs_fd_lock`); the description comes first, since a caller
 * may hold a copy of another process's entry (`proc_fd_follow`), which no
 * relocation repoints.
 */
static krffs_node_t *krffs_fd_node(fd_entry_t *entry)
{
    struct vfs_ref file;
    int open = entry->type == FD_TYPE_FILE || entry->type == FD_TYPE_DIR;

    if (open && entry->ofd && entry->ofd->vmnt && entry->ofd->vnode) {
        file.mnt = entry->ofd->vmnt;
        file.node = entry->ofd->vnode;
    } else if (open && entry->node) {
        return entry->node;
    } else if (!fd_node_file(entry, &file)) {
        return NULL;
    }
    return mnt_is_root(vfs_mount_base(file.mnt)) ? file.node : NULL;
}

/** Take the boot root's namespace lock when `entry` refers to a node of
 * the KRFFS root and return that node as it is under the lock, or NULL,
 * with nothing taken, for any other descriptor. The caller gives the lock
 * back with `vfs_ns_unlock(vfs_root_mount())`. */
static krffs_node_t *krffs_fd_lock(fd_entry_t *entry)
{
    krffs_node_t *node;

    if (!krffs_fd_node(entry)) {
        return NULL;
    }
    vfs_ns_lock(vfs_root_mount());
    node = krffs_fd_node(entry);
    if (!node) {
        vfs_ns_unlock(vfs_root_mount());
    }
    return node;
}

/**
 * chmod of the file descriptor `entry` refers to, for fchmod(2), and for
 * fchmodat2(2) with AT_EMPTY_PATH and chmod(2) of /proc/PID/fd/N, which
 * take an O_PATH descriptor too: -EROFS first through a read-only mount the
 * descriptor was opened through (`fd_mount`, `attr_read_only`); a KRFFS
 * node or a node of a mounted type by the rules of the path forms, a named
 * FIFO or a device opened through a device node on that node
 * (`fd_node_file`), and any other kind as `fchmod_synth` says. The caller has
 * taken `fd_attr_lock`.
 */
static int32_t chmod_fd_held(fd_entry_t *entry, uint32_t mode)
{
    struct vfs_ref file;
    krffs_node_t *node;
    int rc;

    if (attr_read_only(fd_mount(entry))) {
        return -EROFS;
    }
    if ((node = krffs_fd_lock(entry)) != NULL) {
        rc = krffs_chmod_node(node, mode);
        vfs_ns_unlock(vfs_root_mount());
        if (rc == 0) {
            attr_told_desc(entry->ofd, IN_ATTRIB, 1);
        }
        return rc;
    }
    if (!fd_attr_file(entry, &file)) {
        return fchmod_synth(entry, mode);
    }
    rc = chmod_vfs(&file, mode, 0, NULL);
    if (rc == 0) {
        attr_told_desc(entry->ofd, IN_ATTRIB, 0);
    }
    return rc;
}

/** `chmod_fd_held` with the big lock where the descriptor's file needs it. */
static int32_t chmod_fd(fd_entry_t *entry, uint32_t mode)
{
    int big = fd_attr_lock(entry);
    int32_t rc = chmod_fd_held(entry, mode);

    big_give(big);
    return rc;
}

/**
 * The kernel's ids of the owner `*uid` and group `*gid` a chown names in the
 * caller's user namespace (`uid_named`), -1 left as it is. 0, or -EINVAL
 * for one the namespace does not map.
 */
static int32_t chown_ids_named(uint32_t *uid, uint32_t *gid)
{
    int64_t u = *uid == 0xFFFFFFFFu ? (int64_t)*uid : uid_named(*uid);
    int64_t g = *gid == 0xFFFFFFFFu ? (int64_t)*gid : gid_named(*gid);

    if (u < 0 || g < 0) {
        return -EINVAL;
    }
    *uid = (uint32_t)u;
    *gid = (uint32_t)g;
    return 0;
}

/** The change of the chown family (`attr_change_t`), `arg` a `struct
 * chown_ids`: `do_chown`'s for a file of a mounted type. */
static int32_t chown_walked(const struct vfs_ref *ref, int follow, const void *arg,
                            uint32_t *events, const struct vfs_stamp *st)
{
    struct chown_ids ids = *(const struct chown_ids *)arg;
    int what = 0;
    int32_t rc = attr_read_only(ref->mnt) ? -EROFS : chown_ids_named(&ids.uid, &ids.gid);

    (void)follow;
    if (rc == 0) {
        rc = chown_vfs(ref, ids.uid, ids.gid, &what, st);
    }
    *events = rc == 0 ? vfs_setattr_events(what) : 0;
    return rc;
}

/** `do_chown` of the canonical `path`, for `attr_change_from_user`. */
static int32_t chown_locked(const char *path, int dir, int follow, const void *arg)
{
    const struct chown_ids *ids = arg;

    return do_chown(path_name(path), ids->uid, ids->gid, follow, dir);
}

/**
 * The path forms of the chown family: change the owner and group of the file
 * at the user's `upath`, relative to `dirfd`, to `uid` and `gid`, as the
 * caller's user namespace names them, through a final symbolic link when
 * `follow` (`do_chown`), without the big lock where the file's type allows it
 * (`attr_change_from_user`); 0 or a negative errno, -EFAULT for a NULL path and
 * -EINVAL for an id the namespace does not map.
 */
static int32_t chown_path(int dirfd, const char __user *upath, uint32_t uid, uint32_t gid,
                          int follow)
{
    struct chown_ids ids;

    if (!current_proc) {
        return -EFAULT;
    }
    ids.uid = uid;
    ids.gid = gid;
    return attr_change_from_user(dirfd, upath, follow, chown_walked, chown_locked, &ids);
}

/**
 * chown(2): `chown_path` of the path in argument 0 to the ids in arguments
 * 1 and 2, through a final symbolic link. On i386 the 16-bit call, 182,
 * takes 32-bit ids here, as chown32, 212, does.
 */
long sys_chown(isr_params_t *params)
{
    return chown_path(AT_FDCWD, (const char __user *)SC_ARG(params, 0), (uint32_t)SC_ARG(params, 1),
                      (uint32_t)SC_ARG(params, 2), 1);
}

/** lchown(2): as chown(2), but a final symbolic link is changed itself,
 * as on Linux. On i386 the 16-bit call, 16, takes 32-bit ids here, as
 * lchown32, 198, does. */
long sys_lchown(isr_params_t *params)
{
    return chown_path(AT_FDCWD, (const char __user *)SC_ARG(params, 0), (uint32_t)SC_ARG(params, 1),
                      (uint32_t)SC_ARG(params, 2), 0);
}

/**
 * fchownat(2) takes dirfd, path, uid, gid and flags.
 *
 * The flags are Linux's two, checked first: AT_SYMLINK_NOFOLLOW changes a
 * final symbolic link itself, and AT_EMPTY_PATH with an empty path changes
 * the file `dirfd` is open on, an O_PATH descriptor's included, or the
 * working directory for AT_FDCWD; any other bit is -EINVAL. An empty path
 * without AT_EMPTY_PATH is -ENOENT, and a NULL one -EFAULT.
 */
long sys_fchownat(isr_params_t *params)
{
    int dirfd = (int)SC_ARG(params, 0);
    const char __user *upath = (const char __user *)SC_ARG(params, 1);
    uint32_t uid = (uint32_t)SC_ARG(params, 2);
    uint32_t gid = (uint32_t)SC_ARG(params, 3);
    int flags = (int)SC_ARG(params, 4);
    int empty = 0, how;
    int32_t rc;

    if (!current_proc) {
        return -ESRCH;
    }
    if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) {
        return -EINVAL;
    }
    if (!upath) {
        return -EFAULT;
    }
    if (flags & AT_EMPTY_PATH) {
        empty = user_path_empty(upath);
        if (empty < 0) {
            return empty;
        }
    }
    if (empty && dirfd != AT_FDCWD) {
        fd_entry_t *entry = fd_get(current_proc->fds, dirfd);

        return entry ? chown_fd(entry, uid, gid) : -EBADF;
    }
    if (empty) {
        how = vfs_names_lock();
        rc = do_chown(NULL, uid, gid, 1, 0);
        vfs_names_unlock(how);
        return rc;
    }
    return chown_path(dirfd, upath, uid, gid, !(flags & AT_SYMLINK_NOFOLLOW));
}

/**
 * fchown(2): change the owner and group of what the descriptor in argument
 * 0 is open on to the ids in arguments 1 and 2 (`chown_fd`), under the rule
 * of the path forms; 0 or a negative errno, -EBADF for a descriptor that is
 * not open or was opened with O_PATH, as on Linux, and -EINVAL for an id
 * the caller's user namespace does not map. On i386 the 16-bit call, 95,
 * takes 32-bit ids here, as fchown32, 207, does.
 */
long sys_fchown(isr_params_t *params)
{
    int fd = (int)SC_ARG(params, 0);
    uint32_t uid, gid;
    fd_entry_t *entry;

    if (!current_proc) {
        return -ESRCH;
    }
    entry = fd_get(current_proc->fds, fd);
    if (!entry || (entry->flags & FD_FLAG_PATH)) {
        return -EBADF;
    }
    uid = (uint32_t)SC_ARG(params, 1);
    gid = (uint32_t)SC_ARG(params, 2);
    return chown_fd(entry, uid, gid);
}

/**
 * chown_fd of a descriptor on no file of a file system: a /dev or /proc
 * node opened with O_PATH by `chown_synth`, a /proc/PID/fd/N link so opened
 * by `chown_proc_link`, a directory made under /dev by `chown_made`, a
 * device by `chown_dev`, a pty slave on the pty (`chown_pty`), -EBADF when
 * the pty is gone, and every other kind with the fixed owner its fstat gives
 * (`chown_fixed`).
 */
static int32_t chown_fd_synth(fd_entry_t *entry, uint32_t uid, uint32_t gid)
{
    struct kstat ks;
    int32_t rc;

    if (entry->type == FD_TYPE_SYNTH_PATH) { /* a link's own, never followed */
        const struct synth_path *sp = (const struct synth_path *)entry->priv;

        if (!sp) {
            return -EBADF;
        }
        if (sp->vp.kind == VNODE_PROC_FD_LINK) {
            mutex_lock(&proc_link_chown);
            rc = chown_proc_link(&sp->vp, &sp->own, NULL, uid, gid);
            mutex_unlock(&proc_link_chown);
            return rc;
        }
        return chown_synth(&sp->vp, uid, gid);
    }
    if (synth_fd_made(entry)) {
        return chown_made(synth_fd_made(entry), uid, gid);
    }
    if (fd_dev_name(entry)) {
        return chown_dev(fd_dev_name(entry), uid, gid);
    }
    if (entry->type == FD_TYPE_PTS) {
        return chown_pty(pty_slave_index(entry), uid, gid, -EBADF);
    }
    rc = fstat_fill_attrs(entry, &ks);
    return rc != 0 ? rc : chown_fixed((uint32_t)ks.st_uid, (uint32_t)ks.st_gid, uid, gid);
}

/**
 * chown of the file descriptor `entry` refers to, for fchown(2) and for
 * fchownat(2) with AT_EMPTY_PATH, which takes an O_PATH descriptor too, to
 * `uid` and `gid` as the caller's user namespace names them: -EROFS first
 * through a read-only mount the descriptor was opened through (`fd_mount`,
 * `attr_read_only`), then -EINVAL for an id the namespace does not map, as
 * Linux's `vfs_fchown` takes `mnt_want_write_file` first; a KRFFS node or a
 * node of a mounted type by the rules of the path forms, a named FIFO or a
 * device opened through a device node on that node (`fd_node_file`), and
 * any other kind as `chown_fd_synth` says. On a mounted type
 * the read, the plan and the store are one step under the file's lock, as
 * in `do_chown`, and for the same reason. The caller has taken `fd_attr_lock`.
 */
static int32_t chown_fd_held(fd_entry_t *entry, uint32_t uid, uint32_t gid)
{
    struct vfs_ref file;
    krffs_node_t *node;
    int what = 0;
    int rc;
    uint32_t events;

    if (attr_read_only(fd_mount(entry))) {
        return -EROFS;
    }
    if (chown_ids_named(&uid, &gid) != 0) {
        return -EINVAL;
    }
    if ((node = krffs_fd_lock(entry)) != NULL) {
        rc = krffs_chown_node(node, uid, gid, &events);
        vfs_ns_unlock(vfs_root_mount());
        if (rc == 0) {
            attr_told_desc(entry->ofd, events, 1);
        }
        return rc;
    }
    if (fd_attr_file(entry, &file)) {
        rc = chown_vfs(&file, uid, gid, &what, NULL);
        if (rc == 0) {
            attr_told_desc(entry->ofd, vfs_setattr_events(what), 0);
        }
        return rc;
    }
    return chown_fd_synth(entry, uid, gid);
}

/** `chown_fd_held` with the big lock where the descriptor's file needs it. */
static int32_t chown_fd(fd_entry_t *entry, uint32_t uid, uint32_t gid)
{
    int big = fd_attr_lock(entry);
    int32_t rc = chown_fd_held(entry, uid, gid);

    big_give(big);
    return rc;
}

/**
 * The refusals of truncate(2) for the file `ref` resolved to, in order:
 * a directory is -EISDIR and another nonregular file -EINVAL; a read-only
 * mount is -EROFS, an immutable file -EPERM, denied write access -EACCES,
 * an append-only file -EPERM and a loop backing file -EBUSY. A proc data
 * file on a writable mount gives -EACCES.
 * Returns 0 or the errno.
 */
static int32_t truncate_checks(const struct vfs_ref *ref)
{
    const struct vpath *vp = vfs_synth_vpath(ref->mnt, ref->node);
    krffs_node_t *node = ref->node;
    uint32_t mode;
    int append = 0;
    int32_t rc;

    if (vp) {
        struct kstat kst;

        rc = synth_stat(vp, &kst, 1);
        if (rc != 0) {
            return rc;
        }
        mode = kst.st_mode;
    } else if (mnt_is_root(ref->mnt)) {
        krffs_node_t head;

        if (node != krffs_fs->node && krffs_node_head(node, &head) != 0) {
            return -EIO;
        }
        mode = node == krffs_fs->node ? S_IFDIR : krffs_mode_type(head.mode);
    } else {
        struct vfs_stat vst;

        rc = vfs_getattr(ref->mnt, ref->node, &vst);
        if (rc != 0) {
            return rc;
        }
        append = vst.flags_known && (vst.flags & VFS_FL_APPEND);
        mode = vst.mode;
    }
    if ((mode & S_IFMT) == S_IFDIR) {
        return -EISDIR;
    }
    if ((mode & S_IFMT) != S_IFREG) {
        return -EINVAL;
    }
    if (attr_read_only(ref->mnt))
        return -EROFS;
    if (vp)
        return -EACCES;
    if (mnt_is_root(ref->mnt)) {
        rc = cred_access_node(node, CRED_W, 0);
    } else {
        rc = cred_access_ref(ref, CRED_W, 0);
    }
    if (rc != 0) {
        return rc;
    }
    if (append)
        return -EPERM;
    return loop_backs(ref->mnt, ref->node) ? -EBUSY : 0;
}

/**
 * Set the length of the file `ref`, which the walk of stamp `st` found, to
 * `length` bytes, which is not negative, for `truncate_path` and
 * `truncate_unlocked`: 0, a negative errno, or CALL_AGAIN with nothing changed
 * for another walk. `ref` is the caller's to give back unless its `mnt` is NULL
 * after.
 *
 * `truncate_checks` has what is refused. The file is then truncated through an
 * open file description of its own, which no descriptor points at, with the
 * open, the lock and the close of an open for writing and an ftruncate, so that
 * a loop attachment sees the truncation in progress, as it sees an ftruncate. A
 * caller without privilege clears the file's set-id bits with the truncation,
 * under the same locks and once the file system has taken the length, as
 * Linux's notify_change stores the mode after the size, so that a refused
 * length leaves the mode and the change time alone; a clear that fails is the
 * answer. A length that grows the file past the caller's RLIMIT_FSIZE is -EFBIG
 * with SIGXFSZ, judged under the file's lock (`file_lock`,
 * `fsize_growth_refused`); a shrink is never refused. A file
 * reserved for execution gives -ETXTBSY, as on Linux. Under the file's locks,
 * and before the truncation, the call checks that nothing has changed what a
 * path names since its walk (`walk_handoff`). Its mappings lose the pages past
 * the new end before the file's lock goes (`filemap_file_truncated`). The
 * caller holds the big lock for a KRFFS.
 */
static int32_t truncate_ref(struct vfs_ref *ref, long long length, const struct vfs_stamp *st)
{
    struct vfs_ref file;
    struct open_file *desc = NULL;
    struct vfs_stat now;
    int32_t rc = truncate_checks(ref);
    int own, ns, kill = 0;

    if (rc == 0) {
        desc = fd_ofd_new();
        rc = desc ? fd_ofd_access(desc, ref, 1) : -ENOMEM;
        if (rc == 0) {
            rc = vfs_open_node(ref->mnt, ref->node, 1 /* O_WRONLY */, &desc->fhandle);
        }
    }
    if (rc != 0) {
        fd_ofd_unref(desc);
        return rc;
    }
    desc->vmnt = ref->mnt;
    vfs_wb_err_sample(ref->mnt, &desc->wb_seen, &desc->sb_seen);
    desc->vnode = ref->node;
    vfs_desc_open(ref->mnt);
    vfs_leave(ref->mnt);
    ref->mnt = NULL;
    fd_ofd_lock(desc);
    own = file_lock(desc, &file);
    ns = size_ns_lock(desc);
    rc = -EBUSY;
    if (!loop_backs(desc->vmnt, desc->vnode)) {
        rc = fsize_growth_refused(desc, (uint64_t)length);
    }
    if (rc == 0) {
        rc = walk_handoff(st);
    }
    if (rc == 0) {
        rc = vfs_truncate(desc->vmnt, desc->fhandle, (uint64_t)length, 0);
    }
    if (rc == 0) {
        kill = write_kill_setid(desc);
    }
    size_ns_unlock(desc, ns);
    if (rc == 0 && vfs_getattr(desc->vmnt, desc->vnode, &now) == 0) {
        filemap_file_truncated(desc->vmnt, now.ino, (uint64_t)length);
        if (inotify_watches) {
            inotify_file(desc->vmnt, now.ino, IN_MODIFY);
        }
    }
    file_unlock(&file, own);
    fd_ofd_unlock(desc);
    fd_ofd_unref(desc);
    return rc != 0 ? rc : kill;
}

/**
 * Set the length of the file at `path`, an absolute path in a path page, to
 * `length` bytes, the second try of truncate(2) and truncate64(2); 0 or a
 * negative errno. The path is resolved through links, to a directory when it
 * named one by its end, `dir` (`resolve_named`), the file is truncated as
 * `truncate_ref` says, and the call runs again from the walk when something has
 * changed what the path names.
 */
static int32_t truncate_path(const char *path, long long length, int dir)
{
    const void *keeps = vfs_walk_keeps_mark();
    struct vfs_ref ref;
    struct vfs_mount *locked;
    struct vfs_stamp stamp;
    int32_t rc;

    do {
        vfs_walk_keeps_back(keeps);
        rc = resolve_named(path_name(path), VFS_WALK_LOCK, dir, &ref);
        if (rc != 0) {
            return rc;
        }
        walk_taken(&stamp, ref.mnt);
        locked = ref.mnt;
        rc = truncate_ref(&ref, length, &stamp);
        vfs_walk_unlock(locked);
        if (ref.mnt) {
            vfs_ref_release(&ref);
        }
    } while (rc == CALL_AGAIN);
    return rc;
}

/**
 * `truncate_path` for a caller without the big lock, of the path `raw` copied
 * once from the caller: the file's own lock covers the change, as Linux's
 * `do_truncate` holds the inode's (fs/open.c). 0, a negative errno, or
 * CALL_LOCKED with nothing changed, for `truncate_path`.
 */
static int32_t truncate_unlocked(const char *raw, long long length)
{
    struct file_walk w;
    int32_t rc = CALL_AGAIN;
    int tries;

    for (tries = 0; rc == CALL_AGAIN && tries < NAME_TRIES; tries++) {
        rc = file_walk(AT_FDCWD, raw, 1, VFS_WALK_LOCK, &w);
        if (rc == 0) {
            walk_gate(WALK_GATE_HANDOFF);
            rc = truncate_ref(&w.ref, length, &w.st);
            vfs_cached_release(&w.ref);
        }
    }
    return rc == CALL_AGAIN ? CALL_LOCKED : rc;
}

/** truncate(2) of the user's path `upath` to `length` bytes: by one walk
 * without the big lock where `truncate_unlocked` finishes it, and otherwise by
 * a second try (`truncate_path`, `vfs_names_lock`), both from one copy of the
 * path. 0 or a negative errno. */
long ksys_truncate(const char __user *upath, long long length)
{
    char *raw = NULL, *path;
    int dir, how;
    int32_t rc;

    if (!current_proc) {
        return -ESRCH;
    }
    if (length < 0) {
        return -EINVAL;
    }
    rc = upath ? user_text(upath, &raw) : -EFAULT;
    if (rc != 0) {
        return rc;
    }
    rc = bkl_held() ? CALL_LOCKED : truncate_unlocked(raw, length);
    if (rc == CALL_LOCKED) {
        how = vfs_names_lock();
        rc = path_from_text_dir(AT_FDCWD, raw, &path, &dir);
        if (rc == 0) {
            rc = truncate_path(path, length, dir);
            path_buf_put(path);
        }
        vfs_names_unlock(how);
    }
    path_buf_put(raw);
    return rc;
}

/** truncate(2) takes path and the length, a signed register's worth, so of
 * 32 bits on i686, whose truncate64 is in arch/i686/sys_ia32.c. */
long sys_truncate(isr_params_t *params)
{
    return ksys_truncate((const char __user *)SC_ARG(params, 0), SC_SIGNED(params, 1));
}

/**
 * Walk to the parent of the new name `path`, with or without its leading
 * '/', for a call that makes a node other than a directory there:
 * `vfs_resolve` with VFS_WALK_PARENT, the last name in `leaf` of `leafcap`
 * bytes, and on success `parent` held for the caller to release. The root,
 * which exists and has no last name to make, is -EEXIST, as Linux answers
 * link(2), symlink(2) and mknod(2) there, and bind(2) as EADDRINUSE.
 */
static int32_t new_name_parent(const char *path, struct vfs_ref *parent, char *leaf,
                               uint32_t leafcap)
{
    if (path[0] == '\0' || (path[0] == '/' && path[1] == '\0')) {
        return -EEXIST;
    }
    return vfs_resolve(0, path, VFS_WALK_PARENT, parent, leaf, leafcap);
}

/**
 * Whether the name the path `path` ends in, in a directory of /dev, /proc or
 * /sys, exists: -EEXIST when it does, a final link not followed, and the
 * walk's error, -ENOENT for a name the namespace does not have, when it does
 * not. The synthetic types look whole paths up, so the name is looked up by
 * `path`, and a device name they classify exists only when `synth_stat`
 * finds its device; any other failure of `synth_stat` is of a name that
 * exists.
 */
static int32_t synth_name_exists(const char *path)
{
    struct kstat kst;
    const struct vpath *vp;
    struct vfs_ref ref;
    int32_t rc = vfs_resolve(0, path, VFS_WALK_NOFOLLOW, &ref, 0, 0);

    if (rc != 0) {
        return rc;
    }
    vp = vfs_synth_vpath(ref.mnt, ref.node);
    rc = vp ? synth_stat(vp, &kst, 0) : 0;
    vfs_ref_release(&ref);
    return rc == -ENOENT ? rc : -EEXIST;
}

/** Whether the path `path`, a name in a directory of /dev, leads to anything
 * but an entry root made there, which a rename may replace. */
static int synth_name_fixed(const char *path)
{
    const struct vpath *vp;
    struct kstat kst;
    struct vfs_ref ref;
    int fixed;

    if (vfs_resolve(0, path, VFS_WALK_NOFOLLOW, &ref, 0, 0) != 0) {
        return 0;
    }
    vp = vfs_synth_vpath(ref.mnt, ref.node);
    fixed = !vp || (vp->kind != VNODE_DEV_MADE && synth_stat(vp, &kst, 0) != -ENOENT);
    vfs_ref_release(&ref);
    return fixed;
}

/**
 * The answer of a call that makes a node other than a directory, `leaf` in
 * the held directory `parent`, the last name of `path`, when `path` named a
 * directory by its end, `end` (`path_names_dir`), as Linux answers it before
 * a read-only mount's EROFS: -EEXIST for a last "." or "..", which exists,
 * and after a slash -EEXIST for a name that exists, a mount point among
 * them, and the lookup's -ENOENT for one that does not, in /dev, /proc and
 * /sys too (`synth_name_exists`), where the call's -EROFS comes after. 0 for
 * any other path.
 */
static int32_t make_dir_end(const struct vfs_ref *parent, const char *leaf, int end,
                            const char *path)
{
    void *found;
    int rc;

    if (leaf_is_dot(leaf)) {
        return -EEXIST;
    }
    if (end != PATH_END_SLASH) {
        return 0;
    }
    if (vfs_synth_vpath(parent->mnt, parent->node)) {
        return synth_name_exists(path);
    }
    if (vfs_leaf_named(parent->mnt, parent->node, leaf)) {
        return -EEXIST;
    }
    rc = parent->mnt->type->ops->lookup(parent->mnt, parent->node, leaf, &found);
    if (rc != 0) {
        return rc;
    }
    if (parent->mnt->type->ops->put) {
        parent->mnt->type->ops->put(parent->mnt, found);
    }
    return -EEXIST;
}

/**
 * Whether the new name `leaf` in the held directory `parent`, the last name
 * of `path`, is taken, for a call that makes a node there: -EEXIST when a
 * node has it, or a nameless mount enters by it, whatever the type's own
 * lookup says (a KRFFS /dev would shadow the synthetic mount), 0 when nothing
 * does, or the lookup's error. Linux's walk to a new name answers this first,
 * so a name that exists is -EEXIST before the refusals of a read-only mount,
 * of /dev, /proc and /sys, of another mount, of a file system without the
 * kind, and of the write permission. A directory of /dev, /proc or /sys has
 * the name looked up by `path` (`synth_name_exists`).
 */
static int32_t new_name_taken(const struct vfs_ref *parent, const char *leaf, const char *path)
{
    int32_t rc;

    if (vfs_synth_vpath(parent->mnt, parent->node)) {
        rc = synth_name_exists(path);
        return rc == -ENOENT ? 0 : rc;
    }
    if (vfs_leaf_named(parent->mnt, parent->node, leaf)) {
        return -EEXIST;
    }
    rc = name_present(parent->mnt, parent->node, leaf);
    return rc == 1 ? -EEXIST : rc;
}

/**
 * Whether the caller may make a hard link to the file `src` of attributes
 * `st`, as Linux's may_linkat (fs/namei.c:1198-1218): 0, or -EPERM under
 * fs.protected_hardlinks for a file the caller neither owns nor may act as
 * owner of (CAP_FOWNER) that is not a regular file, is setuid, is setgid
 * and group-executable, or that the caller may not both read and write. A
 * user who could link /etc/shadow into a directory of its own could leave a
 * name there that a root process later acts on, and could keep a setuid
 * program's old version alive past an upgrade.
 */
static int32_t may_linkat(const struct vfs_ref *src, const struct vfs_stat *st)
{
    if (!vfs_protected_hardlinks || st->uid == current_fsuid() ||
        proc_capable(current_proc, CAP_FOWNER)) {
        return 0;
    }
    if ((st->mode & S_IFMT) == S_IFREG && !(st->mode & 04000u) && (st->mode & 02010u) != 02010u &&
        cred_access_ref(src, CRED_R | CRED_W, 0) == 0) {
        return 0;
    }
    return -EPERM;
}

/**
 * Make the hard link `to`, a name whose directory a walk found, to the file
 * `src`: the body of `link_ref` and of a link without the big lock. `path` is
 * the whole new path, which a directory of /dev, /proc or /sys alone asks
 * for. Returns 0 or a negative errno.
 *
 * The refusals come in this order: a new name that named a directory by its
 * end, as `make_dir_end` answers it; a new name that exists, EEXIST
 * (`new_name_taken`); another mount, EXDEV; a source in /dev, /proc or /sys or
 * on the KRFFS root, whose types have no links, and a directory, EPERM; a
 * read-only mount, EROFS; fs.protected_hardlinks, EPERM (`may_linkat`); and
 * the parent's write permission. The type makes the link under the parent's
 * lock (`vfs_node_lock`), and under the source's after it on a type that sets
 * `file_locked`, and one without links answers EPERM. Under those locks, and
 * before the link, the call checks that nothing has changed what a path names
 * since the stamp `to->st` (`walk_handoff`): CALL_AGAIN when something has.
 */
static int32_t link_in(const struct vfs_ref *src, const struct name_walk *to, const char *path)
{
    const struct vfs_ref *parent = &to->dir;
    struct vfs_stat st;
    int own = vfs_file_locked(parent->mnt);
    int32_t rc = make_dir_end(parent, to->leaf, to->end, path);

    if (rc == 0) {
        rc = new_name_taken(parent, to->leaf, path);
    }
    if (rc != 0) {
        return rc;
    }
    st.mode = 0;
    if (parent->mnt != src->mnt) {
        rc = -EXDEV;
    } else if (vfs_synth_vpath(src->mnt, src->node) || mnt_is_root(src->mnt)) {
        rc = -EPERM;
    } else {
        rc = vfs_getattr(src->mnt, src->node, &st);
    }
    if (rc == 0 && (st.mode & 0170000u) == 0040000u) {
        rc = -EPERM;
    } else if (rc == 0 && vfs_mount_rdonly(parent->mnt)) {
        rc = -EROFS;
    } else if (rc == 0) {
        rc = may_linkat(src, &st);
    }
    if (rc == 0) {
        rc = (int32_t)cred_access_ref(parent, CRED_W, 0);
    }
    if (rc != 0) {
        return rc;
    }
    rc = dir_lock(parent, to->leaf, RECHECK_WRITE | RECHECK_NEW, &to->st);
    if (own) {
        sleep_lock_subclass(2);
        vfs_node_lock(src);
        sleep_lock_subclass(0);
    }
    if (rc == 0) {
        rc = walk_handoff(&to->st);
    }
    if (rc == 0) {
        rc = vfs_link(parent->mnt, parent->node, to->leaf, src->node);
    }
    if (own) {
        vfs_node_unlock(src);
    }
    vfs_node_unlock(parent);
    return rc;
}

/**
 * Make the hard link `newname`, a canonical path, to the file `src`, which
 * the caller resolved and which this releases: the core of link(2) and
 * linkat(2). `newend` says how the new name named a directory by its end.
 * Returns 0 or a negative errno: the root as the new name is EEXIST
 * (`new_name_parent`), then `link_in`'s. The stamp is `first`, of the source's
 * walk when the caller walked to it, or else of this walk to the new name's
 * parent: CALL_AGAIN when something has changed what a path names since, for
 * the caller to take the source again and come back.
 */
static int32_t link_ref(struct vfs_ref *src, const char *newname, int newend,
                        const struct vfs_stamp *first)
{
    struct name_walk to;
    int32_t rc = new_name_parent(newname, &to.dir, to.leaf, sizeof(to.leaf));

    if (rc == 0) {
        to.end = newend;
        walk_taken(&to.st, to.dir.mnt);
        if (first) {
            to.st = *first;
        }
        rc = link_in(src, &to, newname);
        vfs_ref_release(&to.dir);
    }
    vfs_ref_release(src);
    return rc;
}

/**
 * Walk without the big lock to the file that `raw`, relative to `dirfd`,
 * names as itself, for a hard link to it: 0 with the file held and its mount
 * entered in `*src`, for `vfs_cached_release`, and in `*up` what the walk
 * read; CALL_AGAIN as `name_walk` answers it; or CALL_LOCKED for anything
 * else, a name that is not there and a path that names a directory by its end
 * among them.
 */
static int32_t link_source(int dirfd, const char *raw, struct vfs_ref *src,
                           struct unlocked_path *up)
{
    int end = 0;
    int32_t rc = walk_text_begin(dirfd, raw, &end, up);

    if (rc == 0) {
        rc = end ? CALL_LOCKED : resolve_unlocked(NULL, up, VFS_WALK_NOFOLLOW, src, NULL);
    }
    return rc == 0 ? 0 : walk_seen_raced(&up->seen) ? CALL_AGAIN : CALL_LOCKED;
}

/**
 * Whether the caller may name what `e`, a held copy of its descriptor, is open
 * on by linkat's AT_EMPTY_PATH: the caller's credentials opened it
 * (`fd_ofd_opener_is_current`), or the caller has CAP_DAC_READ_SEARCH, as
 * Linux 6.12's path_init asks, so that a process cannot name a file it was
 * only handed. The link must then be made from this copy, since another thread
 * may put another file at the descriptor's number at any time.
 */
static int link_opener_ok(const fd_entry_t *e)
{
    return e->ofd &&
           (fd_ofd_opener_is_current(e->ofd) || cap_holds(current_proc, CAP_DAC_READ_SEARCH));
}

/** What the caller's descriptor `fd` is open on, for a hard link to it by an
 * empty path: 0 with the file held and its mount entered in `*src`, for
 * `vfs_cached_release`; or CALL_LOCKED for a descriptor that is not open, that
 * the caller may not link from (`link_opener_ok`), or that is open on anything
 * but a file of a type whose changes need no big lock. */
static int32_t link_source_fd(int fd, struct vfs_ref *src)
{
    int32_t rc = CALL_LOCKED;
    fd_entry_t e;

    if (fd < 0 || fd_peek_hold(current_proc, fd, &e) != 0) {
        return CALL_LOCKED;
    }
    if (link_opener_ok(&e) && e.type == FD_TYPE_FILE && e.ofd->vmnt &&
        mnt_writes_unlocked(e.ofd->vmnt) && vfs_enter(e.ofd->vmnt) == 0) {
        src->mnt = e.ofd->vmnt;
        src->node = e.ofd->vnode;
        vfs_ref_hold(src);
        rc = 0;
    }
    fd_peek_drop(&e);
    return rc;
}

/** A hard link whose walks take no big lock: `rawold`, relative to `olddirfd`,
 * or with `rawold` NULL what that descriptor is open on, by the name `rawnew`,
 * relative to `newdirfd`, neither followed. The answer, or CALL_LOCKED with
 * nothing changed, for the second try, which gives the refusals of the walks in
 * their order. */
static int32_t link_unlocked(int olddirfd, const char *rawold, int newdirfd, char *rawnew)
{
    struct vfs_ref src;
    struct unlocked_path from;
    struct name_walk to;
    int32_t rc = CALL_AGAIN;
    int tries;

    for (tries = 0; rc == CALL_AGAIN && tries < NAME_TRIES; tries++) {
        rc = rawold ? link_source(olddirfd, rawold, &src, &from) : link_source_fd(olddirfd, &src);
        if (rc != 0) {
            continue;
        }
        rc = name_walk(newdirfd, rawnew, 0, &to);
        if (rc == 0) {
            to.st.also = rawold ? &from.seen : NULL;
            walk_gate(WALK_GATE_HANDOFF);
            rc = link_in(&src, &to, NULL);
            name_walk_end(&to);
        } else if (rc != CALL_AGAIN) {
            rc = CALL_LOCKED;
        }
        vfs_cached_release(&src);
    }
    return rc == CALL_AGAIN ? CALL_LOCKED : rc;
}

/**
 * The file of `e`, a held copy of a descriptor, which this drops, into `src`
 * as a walk leaves it, entered and held, for linkat: an O_PATH descriptor's
 * file and a file with no name among them, as on Linux. 0, -EXDEV for a
 * descriptor of a pipe, a socket or a node of /dev or /proc, which have no
 * mount to link on, or -ENOENT for a mount that is going.
 */
static int32_t link_fd_copy(fd_entry_t *e, struct vfs_ref *src)
{
    struct open_file *held;
    int32_t rc = fd_copy_file(e, src, &held);

    if (rc != 0) {
        return rc == -EACCES ? -EXDEV : rc;
    }
    if (src->mnt->type->ns_serialised) {
        vfs_ns_unlock(src->mnt);
    }
    fd_ofd_unref(held);
    return 0;
}

/** The file the /proc/PID/fd/N link `vp` reaches, into `src` for linkat: as
 * `link_fd_copy` answers, or -ENOENT for a link that has gone. */
static int32_t link_fd_vpath(const struct vpath *vp, struct vfs_ref *src)
{
    fd_entry_t e;
    int32_t rc = proc_fd_entry(vp, &e);

    return rc == 0 ? link_fd_copy(&e, src) : rc;
}

/**
 * The file the caller's descriptor `fd` is open on, for linkat's
 * AT_EMPTY_PATH with an empty path, into `src` as `link_fd_copy` leaves
 * it: what /proc/self/fd/N reaches, without the walk to it. 0, -EBADF for a
 * descriptor that is not open, -ENOENT for one that the caller may not link
 * from (`link_opener_ok`), or `link_fd_copy`'s error.
 */
static int32_t link_fd_file(int fd, struct vfs_ref *src)
{
    fd_entry_t e;

    if (fd < 0 || fd_peek_hold(current_proc, fd, &e) != 0) {
        return -EBADF;
    }
    if (!link_opener_ok(&e)) {
        fd_peek_drop(&e);
        return -ENOENT;
    }
    return link_fd_copy(&e, src);
}

/**
 * Make the hard link `newname` to `oldname`, both canonical paths, by
 * `link_ref`. The source is resolved as itself unless `follow`; one that
 * named a directory by its end, `olddir`, follows a final link and must
 * reach a directory (`resolve_named`), which is EPERM later. A followed
 * /proc/PID/fd/N, where the walk stops, is followed here to its file
 * (`link_fd_vpath`), as Linux's walk follows the magic link, so that a file
 * with no name that O_TMPFILE made can be named through it. The two walks
 * and the link are one step: a change of what a path names after the
 * source's walk sends both walks round again (`link_ref`). Returns 0 or a
 * negative errno.
 */
static int32_t do_link(const char *oldname, const char *newname, int follow, int olddir, int newend)
{
    const void *keeps;
    const struct vpath *vp;
    struct vfs_stamp first;
    struct vfs_ref src;
    struct vpath fdlink;
    int32_t rc;

    keeps = vfs_walk_keeps_mark();
again:
    vfs_walk_keeps_back(keeps);
    rc = resolve_named(oldname, follow ? 0 : VFS_WALK_NOFOLLOW, olddir, &src);
    if (rc != 0) {
        return rc;
    }
    vfs_stamp_get(&first);
    vp = follow ? vfs_synth_vpath(src.mnt, src.node) : NULL;
    if (vp && vp->kind == VNODE_PROC_FD_LINK) {
        fdlink = *vp;
        vfs_ref_release(&src);
        rc = link_fd_vpath(&fdlink, &src);
        if (rc != 0) {
            return rc;
        }
    }
    rc = link_ref(&src, newname, newend, &first);
    if (rc == CALL_AGAIN) {
        goto again;
    }
    return rc;
}

/**
 * linkat's AT_EMPTY_PATH before either path is copied, as Linux 6.12's
 * path_init has it: a relative old path, the empty one among them, read
 * from the descriptor `dirfd` needs that descriptor open, else -EBADF, and
 * one the caller may link from (`link_opener_ok`), else -ENOENT. `*empty` says
 * whether the path is empty. 0, or -EFAULT for a path outside the caller's
 * memory. This gives the refusal its place before those of the new name; what
 * is linked for an empty path is judged again where it is looked up. A path
 * from a directory needs no second look, since without AT_EMPTY_PATH the call
 * walks it unasked. Needs no lock.
 */
static int32_t link_empty_check(int dirfd, const char __user *upath, int *empty)
{
    fd_entry_t e;
    int32_t rc = 0;
    char c;

    if (copy_from_user(&c, upath, 1) != 0) {
        return -EFAULT;
    }
    *empty = c == '\0';
    if (c == '/' || dirfd == AT_FDCWD) {
        return 0;
    }
    if (dirfd < 0 || fd_peek_hold(current_proc, dirfd, &e) != 0) {
        return -EBADF;
    }
    if (!link_opener_ok(&e)) {
        rc = -ENOENT;
    }
    fd_peek_drop(&e);
    return rc;
}

/** The body of `do_symlink` and of a symlink without the big lock: make the
 * link `leaf` in `parent` to the target `arg`, a string. */
static int32_t symlink_in(const struct vfs_ref *parent, const char *leaf, const char *path, int end,
                          const void *arg, const struct vfs_stamp *st)
{
    const char *target = arg;
    int32_t rc = make_dir_end(parent, leaf, end, path);

    if (rc == 0) {
        rc = new_name_taken(parent, leaf, path);
    }
    if (rc != 0) {
        return rc;
    }
    if (vfs_synth_vpath(parent->mnt, parent->node)) {
        rc = walk_handoff(st);
        return rc == 0 ? synth_dev_make(parent, leaf, 0777u, target) : rc;
    }
    if (vfs_mount_rdonly(parent->mnt)) {
        rc = -EROFS;
    } else if (mnt_is_root(parent->mnt) || !parent->mnt->type->ops->symlink) {
        rc = -EPERM;
    } else {
        rc = (int32_t)cred_access_ref(parent, CRED_W, 0);
    }
    if (rc == 0) {
        rc = dir_lock(parent, leaf, RECHECK_WRITE | RECHECK_NEW, st);
        if (rc == 0) {
            rc = walk_handoff(st);
        }
        if (rc == 0) {
            rc = vfs_symlink(parent->mnt, parent->node, leaf, target);
        }
        vfs_node_unlock(parent);
    }
    return rc;
}

/**
 * Make the symbolic link `newname`, a canonical path, to `target`, which is
 * stored as it is: the core of symlink(2) and symlinkat(2). Returns 0 or a
 * negative errno: -ENOENT for an empty target, as on Linux; -EEXIST for the
 * root as the new name (`new_name_parent`); for a new name that named a
 * directory by its end, `end`, what `make_dir_end` answers; -EEXIST for a
 * new name that exists (`new_name_taken`); then a directory of /dev takes the
 * link (`synth_dev_make`), and the rest of /dev, /proc and /sys and a
 * read-only mount are -EROFS, -EPERM on the KRFFS root and on a type
 * without symbolic links, and the directory's write permission. The type
 * makes the link under the directory's lock (`dir_lock`), once the call has
 * checked there that nothing has changed what a path names since its walk
 * (`walk_handoff`); the call runs again from the walk when something has.
 */
static int32_t do_symlink(const char *newname, int end, const void *target)
{
    const void *keeps;
    struct vfs_ref parent;
    struct vfs_stamp st;
    char leaf[VFS_NAME_MAX + 1];
    int32_t rc;

    keeps = vfs_walk_keeps_mark();
again:
    vfs_walk_keeps_back(keeps);
    rc = new_name_parent(newname, &parent, leaf, sizeof(leaf));
    if (rc != 0) {
        return rc;
    }
    walk_taken(&st, parent.mnt);
    rc = symlink_in(&parent, leaf, newname, end, target, &st);
    vfs_ref_release(&parent);
    if (rc == CALL_AGAIN) {
        goto again;
    }
    return rc;
}

/**
 * symlink(2) and symlinkat(2) after their arguments: the target is copied as
 * it is, up to `VFS_PATH_MAX` bytes with its terminator, and never resolved;
 * the new name is resolved from `newdirfd`. Returns 0 or a negative errno:
 * -ENOMEM with no path page, the copies' errors, -ENOENT for an empty target
 * among them, as on Linux, or `do_symlink`'s.
 */
static int32_t symlink_from_user(const char __user *utarget, int newdirfd, const char __user *unew)
{
    char *target = path_buf_get();
    int32_t rc;

    if (!target) {
        return -ENOMEM;
    }
    rc = strncpy_from_user(target, utarget, VFS_PATH_MAX);
    if (rc == 0) {
        rc = -ENOENT;
    }
    if (rc > 0) {
        rc = name_change_from_user(newdirfd, unew, symlink_in, do_symlink, target);
    }
    path_buf_put(target);
    return rc;
}

/**
 * symlink(2): the target and the new name, which is resolved from the
 * working directory. -EFAULT for a NULL pointer, or `symlink_from_user`'s
 * answer.
 */
long sys_symlink(isr_params_t *params)
{
    const char __user *utarget = (const char __user *)SC_ARG(params, 0);
    const char __user *unew = (const char __user *)SC_ARG(params, 1);

    if (!current_proc || !utarget || !unew) {
        return -EFAULT;
    }
    return symlink_from_user(utarget, AT_FDCWD, unew);
}

/**
 * symlinkat(2): the target, the directory descriptor and the new name, which
 * is resolved from `newdirfd` when it is relative. -EFAULT for a NULL
 * pointer, or `symlink_from_user`'s answer.
 */
long sys_symlinkat(isr_params_t *params)
{
    const char __user *utarget = (const char __user *)SC_ARG(params, 0);
    int newdirfd = (int)SC_ARG(params, 1);
    const char __user *unew = (const char __user *)SC_ARG(params, 2);

    if (!current_proc || !utarget || !unew) {
        return -EFAULT;
    }
    return symlink_from_user(utarget, newdirfd, unew);
}

/**
 * The second try of linkat(2) with the texts of its paths, `rawold` and
 * `rawnew`: each is joined to its directory, which reports a bad directory
 * descriptor as -EBADF, before the source is looked up. A NULL `rawold` names
 * what `olddirfd` is open on (`link_fd_file`), or the working directory for
 * AT_FDCWD, which as a directory is -EPERM. AT_SYMLINK_FOLLOW in `flags` has
 * a final link of the source followed. Returns 0 or a negative errno,
 * `link_ref`'s after the paths.
 */
static int32_t link_locked(int olddirfd, const char *rawold, int newdirfd, const char *rawnew,
                           int flags)
{
    const void *keeps;
    struct vfs_ref src;
    char *oldpath = NULL;
    char *newpath = NULL;
    int olddir = 0;
    int newend = 0;
    int32_t rc = 0;

    if (rawold) {
        rc = path_from_text_dir(olddirfd, rawold, &oldpath, &olddir);
    }
    if (rc == 0) {
        rc = path_from_text_dir(newdirfd, rawnew, &newpath, &newend);
    }
    keeps = vfs_walk_keeps_mark();
    while (rc == 0 && !oldpath) {
        rc = olddirfd == AT_FDCWD ? resolve_cwd(0, &src) : link_fd_file(olddirfd, &src);
        if (rc == 0) {
            rc = link_ref(&src, path_name(newpath), newend, NULL);
        }
        if (rc != CALL_AGAIN) {
            break;
        }
        vfs_walk_keeps_back(keeps);
        rc = 0;
    }
    if (rc == 0 && oldpath) {
        rc = do_link(path_name(oldpath), path_name(newpath), (flags & AT_SYMLINK_FOLLOW) != 0,
                     olddir, newend);
    }
    path_buf_put(newpath);
    path_buf_put(oldpath);
    return rc;
}

/**
 * link(2) and linkat(2) after their arguments: both paths are copied, which
 * reports a bad pointer as -EFAULT, before the source is looked up, so a
 * missing source is -ENOENT and not the -EPERM of a file system without
 * links. The link is tried without the big lock (`link_unlocked`), but for one
 * that follows its source, and what that leaves is a second try's
 * (`link_locked`, `vfs_names_lock`). With AT_EMPTY_PATH the old directory
 * descriptor is checked first (`link_empty_check`). Returns 0 or a negative
 * errno.
 */
static int32_t link_from_user(int olddirfd, const char __user *uold, int newdirfd,
                              const char __user *unew, int flags)
{
    char *rawold = NULL, *rawnew = NULL;
    int empty = 0, how;
    int32_t rc = 0;

    if (flags & AT_EMPTY_PATH) {
        rc = link_empty_check(olddirfd, uold, &empty);
    }
    if (rc == 0 && !empty) {
        rc = user_text(uold, &rawold);
    }
    if (rc == 0) {
        rc = user_text(unew, &rawnew);
    }
    if (rc == 0 && ((flags & AT_SYMLINK_FOLLOW) || bkl_held())) {
        rc = CALL_LOCKED;
    } else if (rc == 0) {
        vfs_seq_give_way();
        rc = link_unlocked(olddirfd, rawold, newdirfd, rawnew);
    }
    if (rc == CALL_LOCKED) {
        how = vfs_names_lock();
        rc = link_locked(olddirfd, rawold, newdirfd, rawnew, flags);
        vfs_names_unlock(how);
    }
    path_buf_put(rawnew);
    path_buf_put(rawold);
    return rc;
}

/**
 * link(2): the old and the new path, each resolved from the working
 * directory; a final link of the old path is not followed, as on Linux.
 * -EFAULT for a NULL pointer, or `link_from_user`'s answer.
 */
long sys_link(isr_params_t *params)
{
    const char __user *uold = (const char __user *)SC_ARG(params, 0);
    const char __user *unew = (const char __user *)SC_ARG(params, 1);

    if (!current_proc || !uold || !unew) {
        return -EFAULT;
    }
    return link_from_user(AT_FDCWD, uold, AT_FDCWD, unew, 0);
}

/**
 * linkat(2): the old directory descriptor and path, the new ones, and the
 * flags. AT_SYMLINK_FOLLOW has a final link of the old path followed, and
 * AT_EMPTY_PATH lets an empty old path name the file the old descriptor is
 * open on, which gives a file O_TMPFILE made its name; any other flag is
 * -EINVAL. -EFAULT for a NULL pointer, or `link_from_user`'s answer.
 */
long sys_linkat(isr_params_t *params)
{
    int olddirfd = (int)SC_ARG(params, 0);
    const char __user *uold = (const char __user *)SC_ARG(params, 1);
    int newdirfd = (int)SC_ARG(params, 2);
    const char __user *unew = (const char __user *)SC_ARG(params, 3);
    int flags = (int)SC_ARG(params, 4);

    if (!current_proc || !uold || !unew) {
        return -EFAULT;
    }
    if (flags & ~(AT_SYMLINK_FOLLOW | AT_EMPTY_PATH)) {
        return -EINVAL;
    }
    return link_from_user(olddirfd, uold, newdirfd, unew, flags);
}

/** The 64-bit displacement `_llseek` takes as two words, high and low. */
static long long off_from(uint32_t high, uint32_t low)
{
    return (long long)(((uint64_t)high << 32) | (uint64_t)low);
}

/**
 * `_llseek` on a raw disk window, by `raw_seek_resolve`'s rules, under the
 * description's lock: -ENXIO when the window's size cannot be read,
 * -EOVERFLOW for a place past the largest offset and -EFAULT with the offset
 * unchanged when `result` is NULL, and with it moved when the copy fails.
 * Returns 0 or a negative errno.
 */
static int32_t llseek_raw(fd_entry_t *entry, long long off, int whence, long long __user *result)
{
    uint64_t raw_size, resolved;
    long long new_off = 0;
    int32_t rc;

    fd_ofd_lock(entry->ofd);
    if (!devfs_fd_raw_size(entry, &raw_size)) {
        fd_ofd_unlock(entry->ofd);
        return -ENXIO;
    }
    rc = raw_seek_resolve(entry->ofd->raw_offset, raw_size, off, whence, &resolved);
    if (rc == 0 && resolved > (uint64_t)0x7FFFFFFFFFFFFFFFull) {
        rc = -EOVERFLOW;
    }
    if (rc == 0 && !result) {
        rc = -EFAULT;
    }
    if (rc == 0) {
        new_off = (long long)resolved;
        entry->ofd->raw_offset = resolved;
    }
    fd_ofd_unlock(entry->ofd);
    if (rc != 0) {
        return rc;
    }
    return copy_to_user(result, &new_off, sizeof(new_off)) != 0 ? -EFAULT : 0;
}

/**
 * `_llseek` on /dev/null, /dev/zero or /dev/full, which land at 0 whatever
 * the displacement. A NULL `result` is allowed; a bad one is -EFAULT.
 */
static int32_t llseek_zero(fd_entry_t *entry, long long __user *result)
{
    long long zero = 0;

    entry->ofd->offset = 0;
    if (result && copy_to_user(result, &zero, sizeof(zero)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/**
 * `_llseek` on `/dev/bootlog`, by `seek_bootlog`'s rules, with the new offset
 * written to the caller's `result`: -EFAULT with the offset unchanged when
 * `result` is NULL, and -EFAULT with it moved when the copy fails. Returns 0
 * or a negative errno.
 */
static int32_t llseek_bootlog(fd_entry_t *entry, long long off, int whence,
                              long long __user *result)
{
    long long at;
    int rc = seek_bootlog(entry, off, whence, 0xFFFFFFFFull, result != NULL, &at);

    if (rc == 0 && !result) {
        rc = -EFAULT;
    }
    if (rc != 0) {
        return rc;
    }
    return copy_to_user(result, &at, sizeof(at)) != 0 ? -EFAULT : 0;
}

/**
 * `_llseek` on a directory or a /proc file, by `seek_listing`'s rules, with
 * the new offset written to the caller's `result`, which must not be NULL.
 * Returns 0 or a negative errno. A negative offset, which only /proc/PID/mem
 * takes, is stored and returned as an int with `result` unwritten, as Linux's
 * llseek returns it.
 */
static int32_t llseek_listing(fd_entry_t *entry, long long off, int whence,
                              long long __user *result)
{
    long long at;
    int rc;

    if (!result) {
        return -EFAULT;
    }
    rc = seek_listing(entry, off, whence, 0x7FFFFFFFFFFFFFFFull, &at);
    if (rc == 0 && at < 0) {
        mem_result((int32_t)at);
        return (int32_t)at;
    }
    if (rc == 0 && copy_to_user(result, &at, sizeof(at)) != 0) {
        rc = -EFAULT;
    }
    return rc;
}

/**
 * `_llseek` on /fb, by `seek_framebuffer`'s rules, with the new offset
 * written to the caller's `result`, which must not be NULL. Returns 0 or a
 * negative errno.
 */
static int32_t llseek_framebuffer(fd_entry_t *entry, long long off, int whence,
                                  long long __user *result)
{
    long long at;
    int rc;

    if (!result) {
        return -EFAULT;
    }
    rc = seek_framebuffer(entry, off, whence, 0x7FFFFFFFFFFFFFFFull, &at);
    if (rc == 0 && copy_to_user(result, &at, sizeof(at)) != 0) {
        rc = -EFAULT;
    }
    return rc;
}

/**
 * The current size of the file an ordinary descriptor is open on, into
 * `*out`: a KRFFS root file's from its node, and another type's from its
 * file system.
 *
 * A `SEEK_END` resolves against this, so the caller reads it inside the
 * description's lock: a process sharing the description can extend the
 * file while this one waits.
 *
 * @return 0; -EBADF for a KRFFS root file whose node was unlinked or moved
 * from under the descriptor (`fd_node_check`) and for a descriptor with no
 * file; -EIO for one whose header cannot be read; or the file system's
 * error for its size.
 */
static int file_size_now(fd_entry_t *entry, uint64_t *out)
{
    if (entry->node) {
        krffs_node_t head;
        int rc = fd_node_check(entry);

        if (rc != 0) {
            return rc == -EIO ? -EIO : -EBADF;
        }
        if (krffs_node_head(entry->node, &head) != 0) {
            return -EIO;
        }
        *out = head.data_size;
        return 0;
    }
    if (entry->ofd->vmnt) {
        struct vfs_stat vst;
        int rc = vfs_getattr(entry->ofd->vmnt, entry->ofd->vnode, &vst);

        if (rc != 0) {
            return rc;
        }
        *out = vst.size;
        return 0;
    }
    return -EBADF;
}

/** Seek a devfs descriptor and copy its 64-bit position to the caller. */
static int32_t device_llseek(fd_entry_t *entry, long long off, int whence, long long __user *result)
{
    if (devfs_fd_is_raw(entry)) {
        return llseek_raw(entry, off, whence, result);
    }
    if (devfs_fd_log_size(entry, NULL)) {
        return llseek_bootlog(entry, off, whence, result);
    }
    if (devfs_lseek_zero(entry)) {
        return llseek_zero(entry, result);
    }
    return -ESPIPE;
}

/**
 * _llseek(2), i386's 64-bit lseek: the descriptor, the high and low words of
 * the displacement, the address of the 64-bit result and `whence`. Moves the
 * offset and writes it to `*result`. Returns 0 or a negative errno: -EBADF
 * for a descriptor that is not open or is an O_PATH one; -ESPIPE for any
 * other descriptor that does not seek, among them a pipe, a socket, a
 * terminal, the mouse and a device; -ENXIO for a disk window whose size
 * cannot be read; -EINVAL for a bad `whence` or a place before 0; -ENXIO
 * for SEEK_DATA or SEEK_HOLE at or past the end of a file;
 * -EOVERFLOW for a place past the largest offset; -EFAULT for a NULL or bad
 * `result`.
 *
 * A raw disk window seeks by `llseek_raw`, the log by `llseek_bootlog`, /fb
 * by `llseek_framebuffer`, a directory or a /proc file by `llseek_listing`,
 * and /dev/null, /dev/zero and /dev/full land at 0 and take a NULL `result`.
 * A file's offset moves under the description's lock, as read and write move
 * it: every descriptor a dup or a fork made shares the offset, and a seek
 * from the current place that read it outside the lock would start from a
 * place another process had already left. SEEK_END reads the size again
 * inside the lock, since another process on the description may extend the
 * file while this call waits for it, and so do SEEK_DATA and SEEK_HOLE
 * (`seek_data_hole`). A NULL `result` is -EFAULT for a file; musl always
 * passes one.
 */
static long llseek_call(isr_params_t *params, fd_entry_t *entry)
{
    uint32_t offset_high = (uint32_t)SC_ARG(params, 1);
    uint32_t offset_low = (uint32_t)SC_ARG(params, 2);
    long long __user *result = (long long __user *)SC_ARG(params, 3);
    int whence = (int)SC_ARG(params, 4);
    long long off, new_off;
    uint64_t size = 0;
    int seek_rc;

    if (!entry || (entry->flags & FD_FLAG_PATH)) {
        return -EBADF;
    }
    if (entry->ops && entry->ops->llseek) {
        new_off = entry->ops->llseek(entry, off_from(offset_high, offset_low), whence);
        if (new_off < 0)
            return (long)new_off;
        if (copy_to_user(result, &new_off, sizeof(new_off)))
            return -EFAULT;
        entry->ofd->offset = (uint64_t)new_off;
        return 0;
    }
    if (entry->type == FD_TYPE_PIPE) {
        return -ESPIPE; /* a pipe is not seekable (POSIX) */
    }
    if (entry->type == FD_TYPE_DEVICE) {
        return device_llseek(entry, off_from(offset_high, offset_low), whence, result);
    }
    if (entry->type == FD_TYPE_CONSOLE || entry->type == FD_TYPE_MOUSE) {
        return -ESPIPE;
    }
    if (entry->type == FD_TYPE_FRAMEBUFFER && entry->ofd) {
        return llseek_framebuffer(entry, off_from(offset_high, offset_low), whence, result);
    }
    if (seeks_listing(entry)) {
        return llseek_listing(entry, off_from(offset_high, offset_low), whence, result);
    }
    if (entry->type != FD_TYPE_FILE) {
        return -ESPIPE;
    }
    if (!entry->ofd) {
        return -EBADF;
    }
    if (seek_needs_attrs(entry->ofd, whence)) {
        seek_rc = file_size_now(entry, &size);
        if (seek_rc != 0) {
            return seek_rc;
        }
    }

    if (!result) {
        return -EFAULT;
    }
    off = (long long)(((uint64_t)offset_high << 32) | (uint64_t)offset_low);
    fd_ofd_lock(entry->ofd);
    if (whence >= 2) {
        seek_rc = file_size_now(entry, &size);
        if (seek_rc != 0) {
            fd_ofd_unlock(entry->ofd);
            return seek_rc;
        }
    }
    switch (whence) {
    case 0: /* SEEK_SET */
        new_off = off;
        seek_rc = 0;
        break;
    case 1: /* SEEK_CUR */
        seek_rc = seek_add(entry->ofd->offset, off, &new_off);
        break;
    case 2: /* SEEK_END */
        seek_rc = seek_add(size, off, &new_off);
        break;
    case 3: /* SEEK_DATA */
    case 4: /* SEEK_HOLE */
        seek_rc = seek_data_hole(size, off, whence, &new_off);
        break;
    default:
        fd_ofd_unlock(entry->ofd);
        return -EINVAL;
    }
    if (seek_rc != 0) {
        fd_ofd_unlock(entry->ofd);
        return seek_rc;
    }
    if (new_off < 0) {
        fd_ofd_unlock(entry->ofd);
        return -EINVAL;
    }
    entry->ofd->offset = (uint64_t)new_off;
    fd_ofd_unlock(entry->ofd);
    if (copy_to_user(result, &new_off, sizeof(new_off)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/** _llseek(2): `llseek_call`, under the big lock for a descriptor that
 * `seek_unlocked` does not admit. The same held entry determines the lock
 * and receives the seek. */
long sys__llseek(isr_params_t *params)
{
    fd_entry_t *entry;
    long rc;

    if (!current_proc) {
        return -ESRCH;
    }
    entry = fd_get(current_proc->fds, (int)SC_ARG(params, 0));
    if (bkl_held() || seek_unlocked(entry, (int)SC_ARG(params, 4))) {
        return llseek_call(params, entry);
    }
    bkl_enter();
    rc = llseek_call(params, entry);
    bkl_exit();
    return rc;
}

/**
 * The refusals pread64 and pwrite64 share, in Linux's order: a negative
 * offset is -EINVAL before the descriptor is looked at, a descriptor that is
 * not open or is an O_PATH one is -EBADF, one that cannot seek is -ESPIPE,
 * one not open for the direction (`write` or not) is -EBADF, one with no
 * method for it is -EINVAL, a buffer outside user memory is -EFAULT, a
 * count or an end past the signed range is -EINVAL (`rw_end_past`), and a
 * directory is -EISDIR. The buffer and count are the original request,
 * before its cut.
 *
 * What cannot seek is `pio_seekable`'s list. A /proc snapshot is read at an
 * offset, as Linux reads one, the framebuffer written at one, and an
 * anonymous object with a position, a VFIO device's, both.
 * `entry` is the caller's lookup, NULL for none.
 * Returns 0 with the descriptor in `*out`, or the errno.
 */
static int32_t pio_check(fd_entry_t *entry, int write, uintptr_t buf, size_t count, long long pos,
                         fd_entry_t **out)
{
    int32_t rc;

    if (pos < 0) {
        return -EINVAL;
    }
    if (!current_proc) {
        return -ESRCH;
    }
    if (!entry || (entry->flags & FD_FLAG_PATH)) {
        return -EBADF;
    }
    if (!pio_seekable(entry)) {
        return -ESPIPE;
    }
    rc = write ? write_allowed(entry) : read_allowed(entry);
    if (rc != 0) {
        return rc;
    }
    rc = rw_buffer_range(buf, count);
    if (rc != 0) {
        return rc;
    }
    if (rw_end_past(entry, (uint64_t)pos, (uint64_t)count)) {
        return -EINVAL;
    }
    if (entry->type == FD_TYPE_DIR || entry->type == FD_TYPE_SYNTH_DIR) {
        return -EISDIR;
    }
    *out = entry;
    return 0;
}

/** `pio_check` for descriptor `fd`, which it looks up. */
static int32_t pio_entry(int fd, int write, uintptr_t buf, size_t count, long long pos,
                         fd_entry_t **out)
{
    return pio_check(current_proc ? fd_get(current_proc->fds, fd) : NULL, write, buf, count, pos,
                     out);
}

/**
 * Make `view` a copy of the device or /proc descriptor `entry` whose
 * description is `desc`, a copy of the shared one with both offsets at `at`,
 * for pread64 and pwrite64.
 *
 * A device's read or write moves the offset it uses, a raw window's own or
 * the description's for the log, a /proc snapshot, /proc/PID/mem and the
 * framebuffer, and reads nothing else of the description. Given the copy, it
 * uses and moves the copy's, and the shared description, which a sharer may
 * be reading or seeking at the same time, never changes. The offset is the
 * whole position, since one of /proc/PID/mem is an address, past 4 GiB on
 * x86-64; the log and a snapshot are shorter than 4 GiB, and take a position
 * past that as their end.
 */
static void pio_view(fd_entry_t *entry, uint64_t at, fd_entry_t *view, struct open_file *desc)
{
    *desc = *entry->ofd;
    desc->offset = at;
    desc->raw_offset = at;
    *view = *entry;
    view->ofd = desc;
}

/**
 * A regular file is read at the offset under the description's lock, as read(2)
 * reads it, and a device, a /proc snapshot or a debugfs file, whose
 * operations read, through `pio_view`. `e` is the caller's lookup.
 */
static long pread_at(fd_entry_t *e, char __user *buf, size_t requested, long long pos)
{
    uint64_t at = (uint64_t)pos;
    fd_entry_t *entry = NULL;
    fd_entry_t view;
    struct open_file desc;
    int32_t rc = pio_check(e, 0, (__force uintptr_t)buf, requested, pos, &entry);
    uint32_t count = USER_RW_LEN(requested);

    if (rc != 0 || count == 0) {
        return rc;
    }
    if (entry->type == FD_TYPE_FILE && !entry->ops) {
        return file_read(entry, buf, count, &at, count);
    }
    if (!entry->ops || !entry->ops->read || !entry->ofd) {
        return -EBADF;
    }
    pio_view(entry, at, &view, &desc);
    return entry->ops->read(&view, buf, count);
}

/** Write at the offset through file_write or a device's private view,
 * after checking the original request as pread64 does. `e` is the caller's
 * lookup. */
static long pwrite_at(fd_entry_t *e, const char __user *buf, size_t requested, long long pos)
{
    uint64_t at = (uint64_t)pos;
    fd_entry_t *entry = NULL;
    fd_entry_t view;
    struct open_file desc;
    int32_t rc = pio_check(e, 1, (__force uintptr_t)buf, requested, pos, &entry);
    uint32_t count = USER_RW_LEN(requested);

    if (rc != 0 || count == 0) {
        return rc;
    }
    if (entry->type == FD_TYPE_FILE && !entry->ops) {
        return file_write(entry, buf, count, &at, count);
    }
    if (!entry->ops || !entry->ops->write || !entry->ofd) {
        return -EBADF;
    }
    pio_view(entry, at, &view, &desc);
    return entry->ops->write(&view, buf, count);
}

/** The descriptor is looked up once, and the call holds the big lock
 * unless its mode says its reads run without it (FD_MODE_READ_FREE,
 * `rw_call_lock`). */
long ksys_pread64(int fd, char __user *buf, size_t requested, long long pos)
{
    fd_entry_t *e = current_proc ? fd_get(current_proc->fds, fd) : NULL;
    int big = rw_call_lock(e, FD_MODE_READ_FREE);
    long rc = pread_at(e, buf, requested, pos);

    file_ops_unlock(big);
    return rc;
}

/** `pwrite_at` on the descriptor looked up once, under the big lock unless
 * its mode says its writes run without it (FD_MODE_WRITE_FREE,
 * `rw_call_lock`). */
long ksys_pwrite64(int fd, const char __user *buf, size_t requested, long long pos)
{
    fd_entry_t *e = current_proc ? fd_get(current_proc->fds, fd) : NULL;
    int big = rw_call_lock(e, FD_MODE_WRITE_FREE);
    long rc = pwrite_at(e, buf, requested, pos);

    file_ops_unlock(big);
    return rc;
}

/**
 * pread64(2) as a 64-bit architecture has it: the descriptor, the buffer,
 * the count and the offset, one register each. i386's, which splits the
 * offset, is in arch/i686/sys_ia32.c.
 */
long sys_pread64(isr_params_t *params)
{
    return ksys_pread64((int)SC_ARG(params, 0), (char __user *)SC_ARG(params, 1), SC_ARG(params, 2),
                        SC_SIGNED(params, 3));
}

/** pwrite64(2) as a 64-bit architecture has it, pread64's arguments. */
long sys_pwrite64(isr_params_t *params)
{
    return ksys_pwrite64((int)SC_ARG(params, 0), (const char __user *)SC_ARG(params, 1),
                         SC_ARG(params, 2), SC_SIGNED(params, 3));
}

/** The position preadv(2) and pwritev(2) take as two registers, low first:
 * the high one's bits lie above a long's, so on a 64-bit architecture the
 * low register is the whole position, as Linux's pos_from_hilo has it. */
static long long pos_from_hilo(unsigned long high, unsigned long low)
{
    return (long long)((((uint64_t)high << (sizeof(long) * 4)) << (sizeof(long) * 4)) | low);
}

/**
 * Move the first `wanted` bytes of the checked vector at `iov_user` from or,
 * with `write`, to `fd` at `pos`, element by element through `ksys_pread64`
 * or `ksys_pwrite64`, each at the position the ones before it reached. A
 * short transfer ends the call, and an error after bytes moved returns
 * those bytes. Returns the bytes moved or the first element's error.
 */
static long iov_at_move(int fd, uintptr_t iov_user, int iovcnt, long long pos, int write,
                        uint32_t wanted)
{
    struct kernel_iovec iov;
    long total = 0;
    int i;

    for (i = 0; i < iovcnt && (uint32_t)total < wanted; i++) {
        uint32_t len;
        long r;

        if (iov_fetch(&iov, iov_user, (uint32_t)i) != 0) {
            return total > 0 ? total : -EFAULT;
        }
        if (iov.iov_len == 0) {
            continue;
        }
        len = iov.iov_len < wanted - (uint32_t)total ? (uint32_t)iov.iov_len
                                                     : wanted - (uint32_t)total;
        r = write ? ksys_pwrite64(fd, (const char __user *)iov.iov_base, len, pos)
                  : ksys_pread64(fd, (char __user *)iov.iov_base, len, pos);
        if (r < 0) {
            return total > 0 ? total : r;
        }
        total += r;
        pos += r;
        if ((uint32_t)r < iov.iov_len) {
            break;
        }
    }
    return total;
}

/**
 * The elements of the vector at `iov_user` read from or, with `write`, written
 * to `fd` at the position `pos`, which the descriptor's own offset does not
 * follow. The position and the descriptor are checked first (`pio_entry`), as
 * Linux's do_preadv and vfs_readv, or do_pwritev and vfs_writev, test them
 * before the vector, a directory's EISDIR left to its read. A file of a
 * mount takes the vector whole, as Linux's vfs_iter_read and
 * vfs_iter_write take an iov_iter, with one lock across it and a bad buffer
 * ending the transfer with the bytes before it: a write through
 * iov_file_write, which an O_APPEND description takes before the vector is
 * imported, and cuts to the whole 2 MiB chunks a sealed tmpfs file lets in,
 * and a read through iov_file_read. Other transfers check the vector whole
 * (`iov_import`), so a bad element is refused before a byte moves, its
 * total cut at MAX_RW_COUNT, and then move it (`iov_at_move`). A vector of
 * no bytes has the descriptor checked again by the transfer, but for a
 * directory's, which is 0, as Linux's vfs_readv returns before the read.
 * Returns the bytes moved or a negative errno: -EINVAL for a negative
 * position, a count past IOV_MAX_LOCAL or below 0, a negative length, or a
 * vector whose end would pass 2^63-1; -EBADF or -ESPIPE for a descriptor
 * `pio_entry` refuses; -EFAULT for a vector or a first buffer the caller
 * cannot reach; -EPERM, with nothing written, for a write to a file sealed
 * against growth of which no whole 2 MiB chunk before the end fits, as
 * Linux takes the vector as one stream; or the first element's error.
 */
static long iov_at(int fd, uintptr_t iov_user, int iovcnt, long long pos, int write)
{
    fd_entry_t *entry = NULL, *held;
    uint32_t wanted;
    long rc = pio_entry(fd, write, 0, 0, pos, &entry);
    int dir = rc == -EISDIR, mounted;

    if (rc != 0 && !dir) {
        return rc;
    }
    if (iovcnt < 0 || iovcnt > IOV_MAX_LOCAL) {
        return -EINVAL;
    }
    held = entry;
    entry = write ? entry : NULL;
    if (iov_append_file(entry)) {
        return iov_file_write(entry, iov_user, iovcnt, pos, 1);
    }
    mounted = !dir && iov_mount_file(held);
    rc = iov_import(NULL, iov_user, iovcnt, mounted ? -1 : !write);
    if (rc < 0) {
        return rc;
    }
    wanted = (uint32_t)rc;
    if (wanted == 0) {
        if (dir) {
            return 0;
        }
        return write ? ksys_pwrite64(fd, NULL, 0, pos) : ksys_pread64(fd, NULL, 0, pos);
    }
    if (rw_end_past(held, (uint64_t)pos, (uint64_t)wanted)) {
        return -EINVAL;
    }
    if (mounted) {
        return write ? iov_file_write(held, iov_user, iovcnt, pos, 0)
                     : iov_file_read(held, iov_user, iovcnt, pos);
    }
    if (block_vec_misaligned(held, iov_user, iovcnt, pos)) {
        return -EINVAL;
    }
    return iov_at_move(fd, iov_user, iovcnt, pos, write, wanted);
}

/** `iov_at` with the arguments of preadv or, with `write`, pwritev in
 * `params`, under the big lock where a pread64 or a pwrite64 of the descriptor
 * takes it (`rw_call_lock`). The later lookups of the call find the entry this
 * one holds (`fd_get`). */
static long piov(isr_params_t *params, int write)
{
    fd_entry_t *e = current_proc ? fd_get(current_proc->fds, (int)SC_ARG(params, 0)) : NULL;
    int big = rw_call_lock(e, write ? FD_MODE_WRITE_FREE : FD_MODE_READ_FREE);
    long rc = iov_at((int)SC_ARG(params, 0), SC_ARG(params, 1), (int)SC_ARG(params, 2),
                     pos_from_hilo(SC_ARG(params, 4), SC_ARG(params, 3)), write);

    file_ops_unlock(big);
    return rc;
}

/** preadv(2): the descriptor, the vector, its count and the position as two
 * registers, low first. */
long sys_preadv(isr_params_t *params)
{
    return piov(params, 0);
}

/** pwritev(2): preadv's arguments, the vector written from. */
long sys_pwritev(isr_params_t *params)
{
    return piov(params, 1);
}

/** Bring in the buffers of an imported vector before taking file locks, for
 * writing when `into`, as a read fills them, or for reading, as a write
 * takes them. At the first bad data page keep only the prefix before it,
 * including a partial element, and clear the lengths after it, so that the
 * transfer ends there with the bytes before it, as Linux's copy to or from
 * an iov_iter stops at the first fault. Return the accessible byte count.
 * Faults may sleep and take another file's lock, so this step precedes the
 * file's locks. */
static uint32_t iov_prefix(struct kernel_iovec *iov, int count, int into)
{
    uint32_t total = 0;
    int i;

    for (i = 0; i < count; i++) {
        uintptr_t addr = iov[i].iov_base;
        uint32_t len = (uint32_t)iov[i].iov_len, have = 0;

        if (!len || user_buffer_ok(addr, len, into)) {
            total += len;
            continue;
        }
        while (have < len) {
            uint32_t piece = PAGE_SIZE - ((addr + have) & (PAGE_SIZE - 1));

            if (piece > len - have) {
                piece = len - have;
            }
            if (!user_buffer_ok(addr + have, piece, into)) {
                break;
            }
            have += piece;
        }
        iov[i].iov_len = have;
        total += have;
        while (++i < count) {
            iov[i].iov_len = 0;
        }
        break;
    }
    return total;
}

/** Import a vector (`iov_import`), its total in `*wanted`, and retain its
 * prefix accessible for writing, when `into`, or for reading before
 * locking (`iov_prefix`). Return 0, an import error, or EFAULT when no
 * requested byte is accessible. */
static long iov_copy_in(struct kernel_iovec *iov, uintptr_t addr, int count, uint32_t *wanted,
                        int into)
{
    long rc = iov_import(iov, addr, count, -1);

    if (rc < 0) {
        return rc;
    }
    *wanted = (uint32_t)rc;
    return *wanted && iov_prefix(iov, count, into) == 0 ? -EFAULT : 0;
}

/** Cut the imported vector `iov` of `count` elements to its first `room`
 * bytes, clearing the lengths after them. */
static void iov_trim(struct kernel_iovec *iov, int count, uint32_t room)
{
    int i;

    for (i = 0; i < count; i++) {
        if (iov[i].iov_len > room) {
            iov[i].iov_len = room;
        }
        room -= (uint32_t)iov[i].iov_len;
    }
}

/** Write the imported vector with the description and file locks in
 * `state` held. An explicit `pos` advances only within this call; -1
 * advances the shared offset. Return the bytes written before a short
 * write or error, or the first error when no byte was written. */
static long iov_file_elements(fd_entry_t *entry, const struct kernel_iovec *iov, int count,
                              long long pos, struct file_write_state *state)
{
    uint64_t at = (uint64_t)pos;
    long total = 0, rc = 0;
    int i;

    for (i = 0; i < count; i++) {
        if (!iov[i].iov_len) {
            continue;
        }
        rc = file_write_locked(entry, (const char __user *)iov[i].iov_base,
                               (uint32_t)iov[i].iov_len, pos == -1 ? NULL : &at, state);
        if (rc < 0) {
            break;
        }
        total += rc;
        at += (uint64_t)rc;
        if ((unsigned long)rc < iov[i].iov_len) {
            break;
        }
    }
    return total > 0 ? total : rc;
}

/**
 * The refusals of `iov_file_write` under the description's lock of `entry`:
 * -EINVAL when, at the shared offset (`pos` -1), the end of `wanted` bytes
 * passes 2^63-1 (`rw_offset_end`), which a sharer's seek may have moved
 * since the caller's check, -EBUSY for a file that backs a loop device,
 * then -EINVAL for an O_DIRECT write whose vector of `count` elements at
 * `iov` breaks the alignment rules (`direct_iov_misaligned`), or 0.
 */
static long iov_file_refused(fd_entry_t *entry, const struct kernel_iovec *iov, int count,
                             long long pos, uint32_t wanted)
{
    if (pos == -1 && rw_offset_end(entry, wanted) != 0) {
        return -EINVAL;
    }
    if (loop_backs(entry->ofd->vmnt, entry->ofd->vnode)) {
        return -EBUSY;
    }
    return direct_iov_misaligned(entry->ofd, iov, count) ? -EINVAL : 0;
}

/**
 * Write the vector of `count` elements at `addr` to the regular file of the
 * descriptor `entry`, which the caller holds, holding its description and file
 * locks across the elements (`file_write_locked`), or the mount's namespace
 * lock on a type without per-file locks. The vector is copied and range-checked
 * first, and its accessible prefix is brought in before the locks, since a
 * fault may need another file's lock. The descriptor is checked after those
 * copies, which may sleep. The explicit position `pos` is ignored when `append`
 * requests end placement; otherwise it is used even on an O_APPEND description.
 * -1 alone uses and advances the shared offset. The shared O_APPEND flag is
 * never changed. A vector that would grow a sealed tmpfs file is cut to the
 * whole 2 MiB chunks before its end (`iov_seal_grow`). Returns the bytes
 * written, including those before a bad data page, or an error when no byte was
 * written: -EINVAL for a count below 0 or past IOV_MAX_LOCAL, a negative
 * length, or a vector whose end at `pos`, or at the shared offset under the
 * description's lock (`iov_file_refused`), would pass 2^63-1, -EFAULT for a
 * vector or a buffer the caller cannot reach, -EBADF for a descriptor that is
 * not a file of a mount open for writing, -EBUSY for a file that backs a loop
 * device, or the write's error.
 */
static long iov_file_write(fd_entry_t *entry, uintptr_t addr, int count, long long pos, int append)
{
    struct kernel_iovec *iov;
    struct open_file *ofd;
    struct file_write_state state;
    uint32_t wanted = 0, room = 0;
    long rc = 0;

    if (count < 0 || count > IOV_MAX_LOCAL) {
        return -EINVAL;
    }
    iov = kmalloc((size_t)(count > 0 ? count : 1) * sizeof(*iov));
    if (!iov) {
        return -ENOMEM;
    }
    rc = iov_copy_in(iov, addr, count, &wanted, 0);
    if (rc != 0) {
        goto out;
    }
    ofd = entry->ofd;
    if (entry->type != FD_TYPE_FILE || entry->ops || !ofd || !ofd->vmnt ||
        !(entry->flags & FD_FLAG_WRITE)) {
        rc = -EBADF;
        goto out;
    }
    if (wanted == 0) {
        goto out;
    }
    if (pos >= 0 && (uint64_t)wanted > 0x7FFFFFFFFFFFFFFFull - (uint64_t)pos) {
        rc = -EINVAL; /* rw_verify_area's check, which O_APPEND does not skip */
        goto out;
    }
    fd_ofd_lock(ofd);
    state.own = file_lock(ofd, &state.file);
    if (!state.own) {
        rc = vfs_node_lock_killable(&state.file);
    }
    state.append = append;
    state.lo = ~(uint64_t)0;
    state.hi = 0;
    if (rc == 0) {
        rc = iov_file_refused(entry, iov, count, pos, wanted);
    }
    if (rc == 0) {
        rc = iov_seal_grow(ofd, pos == -1 ? ofd->offset : (uint64_t)pos, wanted, append, &room);
    }
    if (rc == 0 && room < wanted) {
        iov_trim(iov, count, room);
    }
    if (rc == 0) {
        rc = iov_file_elements(entry, iov, count, pos, &state);
    }
    if (!state.own) {
        vfs_node_unlock(&state.file);
    }
    file_unlock(&state.file, state.own);
    fd_ofd_unlock(ofd);
    if (rc > 0) {
        desc_told(ofd, IN_MODIFY);
    }
    rc = write_synced(entry, rc, &state);
out:
    kfree(iov);
    return rc;
}

/** Read the elements of the imported vector `iov` of `count` from the file
 * of `ofd`, whose description's lock the caller holds, at the description's
 * offset, which moves past the bytes read, for `pos` -1, or at `pos`, each
 * element where the one before it ended (`file_read_locked`). Return the
 * bytes read, stopping at the first element not filled, or when none was
 * read 0 at the end of the file or the read's error. */
static long iov_file_elements_read(struct open_file *ofd, const struct kernel_iovec *iov, int count,
                                   long long pos)
{
    uint64_t at = (uint64_t)pos;
    long total = 0;
    int32_t r = 0;
    int i;

    for (i = 0; i < count; i++) {
        uint32_t len = (uint32_t)iov[i].iov_len;

        if (len == 0) {
            continue;
        }
        r = file_read_locked(ofd, (char __user *)iov[i].iov_base, len,
                             pos == -1 ? ofd->offset : at);
        if (r <= 0) {
            break;
        }
        if (pos == -1) {
            ofd->offset += (uint64_t)r;
        }
        at += (uint64_t)r;
        total += r;
        if ((uint32_t)r < len) {
            break;
        }
    }
    return total > 0 ? total : r;
}

/**
 * The part of `iov_file_read` under the description's lock of `entry`, which it
 * takes and drops, for the imported vector `iov` of `count` elements and
 * `wanted` bytes, whose first `room` bytes the caller can write: -EINVAL when,
 * at the shared offset (`pos` -1), the end passes 2^63-1 (`rw_offset_end`); for
 * an O_DIRECT read whose vector or offset breaks the alignment rules, judged
 * over the whole vector before an element moves, `direct_read_refused`'s answer
 * when it refuses; for no writable byte, `file_read_unwritable`'s; otherwise
 * the elements' read (`iov_file_elements_read`). A read of a byte or more
 * reports IN_ACCESS to inotify.
 */
static long iov_file_read_locked(fd_entry_t *entry, const struct kernel_iovec *iov, int count,
                                 long long pos, uint32_t wanted, uint32_t room)
{
    struct open_file *ofd = entry->ofd;
    uint64_t at;
    int32_t answer;
    long rc;

    fd_ofd_lock(ofd);
    at = pos == -1 ? ofd->offset : (uint64_t)pos;
    if (pos == -1 && rw_offset_end(entry, wanted) != 0) {
        rc = -EINVAL;
    } else if ((direct_iov_misaligned(ofd, iov, count) || direct_misaligned(ofd, 0, wanted, at)) &&
               direct_read_refused(ofd, iov, count, at, &answer)) {
        rc = answer;
    } else if (room == 0) {
        rc = file_read_unwritable(ofd, pos == -1 ? ofd->offset : (uint64_t)pos);
    } else {
        rc = iov_file_elements_read(ofd, iov, count, pos);
    }
    fd_ofd_unlock(ofd);
    if (rc > 0) {
        desc_told(ofd, IN_ACCESS);
    }
    return rc;
}

/**
 * Read the vector of `count` elements at `addr` from the file of a mount
 * that the descriptor `entry`, held by the caller, is open on, as Linux's
 * vfs_iter_read reads an iov_iter whole: at the description's offset for
 * `pos` -1, which moves past the bytes read, or at `pos`, which leaves it.
 * The vector is copied and range-checked once (`iov_import`), and its
 * buffers are brought in for writing before the lock, keeping the bytes
 * before the first that cannot be written (`iov_prefix`), so that the read
 * ends there with the bytes before it, as Linux's copy to an iov_iter stops
 * at its first fault. The description's lock is held across the elements
 * and the check of the vector's end at the offset, as Linux holds
 * f_pos_lock, so that a sharer's seek cannot come between them. Each
 * element is read from where the one before it ended (`file_read_locked`),
 * which reads the pages mappings of the file hold from memory, so that an
 * element sees what an earlier one stored into a mapping of the file, as
 * Linux's filemap_read reads the shared folio. Returns the bytes read,
 * stopping at the first element not filled, or when none was read 0 at the
 * end of the file or a negative errno: -EINVAL for a count below 0 or past
 * IOV_MAX_LOCAL, a negative length or an end past 2^63-1, -EFAULT for a
 * vector the caller cannot read or, where the file has a byte to read, a
 * first buffer it cannot write (`file_read_unwritable`), -ENOMEM, -EBADF
 * for no file, or the type's error. The end check and the file's end come
 * before that -EFAULT, as Linux's rw_verify_area and filemap_read run
 * before any copy.
 * A read of a byte or more reports IN_ACCESS to inotify. May sleep.
 */
static long iov_file_read(fd_entry_t *entry, uintptr_t addr, int count, long long pos)
{
    struct kernel_iovec local[8], *iov = local;
    struct open_file *ofd = entry->ofd;
    uint32_t wanted = 0, room = 0;
    long rc;

    if (count < 0 || count > IOV_MAX_LOCAL) {
        return -EINVAL;
    }
    if (count > (int)(sizeof(local) / sizeof(local[0]))) {
        iov = kmalloc((size_t)count * sizeof(*iov));
        if (!iov) {
            return -ENOMEM;
        }
    }
    rc = iov_import(iov, addr, count, -1);
    if (rc >= 0) {
        wanted = (uint32_t)rc;
        room = wanted ? iov_prefix(iov, count, 1) : 0;
        rc = 0;
    }
    if (rc == 0 && wanted > 0 && (!ofd || !ofd->vmnt)) {
        rc = -EBADF;
    } else if (rc == 0 && wanted > 0 && pos >= 0 &&
               (uint64_t)wanted > 0x7FFFFFFFFFFFFFFFull - (uint64_t)pos) {
        rc = -EINVAL;
    } else if (rc == 0 && wanted > 0) {
        rc = iov_file_read_locked(entry, iov, count, pos, wanted, room);
    }
    if (iov != local) {
        kfree(iov);
    }
    return rc;
}

/** The transfer of `fd_ring_rw`, judged and under the big lock where the file
 * needs it. */
static int32_t ring_rw(fd_entry_t *e, uintptr_t addr, uint32_t count, int64_t pos, int write,
                       int vector)
{
    if (vector) {
        if (count > IOV_MAX_LOCAL) {
            return -EINVAL;
        }
        return write ? (int32_t)iov_file_write(e, addr, (int)count, pos, iov_append_file(e))
                     : (int32_t)iov_file_read(e, addr, (int)count, pos);
    }
    if (pos >= 0) {
        return write ? (int32_t)pwrite_at(e, (const char __user *)addr, count, pos)
                     : (int32_t)pread_at(e, (char __user *)addr, count, pos);
    }
    return write ? write_entry(e, (const char __user *)addr, count)
                 : read_entry(e, (char __user *)addr, count);
}

int32_t fd_ring_rw(fd_entry_t *e, uintptr_t addr, uint32_t count, int64_t pos, int write,
                   int vector)
{
    int32_t rc;
    int big;

    if (pos < -1) {
        return -EINVAL;
    }
    rc = write ? write_allowed(e) : read_allowed(e);
    if (rc != 0) {
        return rc;
    }
    if (!iov_mount_file(e)) {
        return -EOPNOTSUPP;
    }
    big = rw_call_lock(e, write ? FD_MODE_WRITE_FREE : FD_MODE_READ_FREE);
    rc = ring_rw(e, addr, count, pos, write, vector);
    file_ops_unlock(big);
    return rc;
}

int32_t fd_ring_sync(fd_entry_t *e, int data)
{
    int32_t rc;
    int big;

    if (!e || (e->flags & FD_FLAG_PATH)) {
        return -EBADF;
    }
    if (!iov_mount_file(e)) {
        return -EINVAL;
    }
    big = file_vfs_writes_unlocked(e) ? 0 : big_take();
    rc = (int32_t)sync_entry(e, data ? vfs_fdatasync : vfs_fsync);
    big_give(big);
    return rc;
}

/* Linux 6.12's per-call read/write flags; NOWAIT and ATOMIC are unsupported. */
#define RWF_HIPRI     0x01u
#define RWF_DSYNC     0x02u
#define RWF_SYNC      0x04u
#define RWF_NOWAIT    0x08u
#define RWF_APPEND    0x10u
#define RWF_NOAPPEND  0x20u
#define RWF_ATOMIC    0x40u
#define RWF_SUPPORTED 0x7fu

/**
 * The descriptor checks of preadv2 and pwritev2, which Linux makes before
 * it imports the vector: -EINVAL for a position below -1, -EBADF for a
 * descriptor `fd` that is not open; at another position, -ESPIPE for one
 * that cannot seek; then -EBADF for the wrong direction. At a position
 * other than -1 these are `pio_entry`'s errors but
 * -EISDIR, which the read itself answers. 0 with the held entry in
 * `*entry`, NULL for a directory.
 */
static long rwv2_entry(int fd, long long pos, int write, fd_entry_t **entry)
{
    fd_entry_t *e;
    long rc;

    *entry = NULL;
    if (pos < -1) {
        return -EINVAL;
    }
    if (!current_proc) {
        return -ESRCH;
    }
    if (pos != -1) {
        rc = pio_entry(fd, write, 0, 0, pos, entry);
        if (rc == -EISDIR) {
            *entry = NULL;
            return 0;
        }
        return rc;
    }
    e = fd_get(current_proc->fds, fd);
    if (!e || (e->flags & FD_FLAG_PATH) || !(e->flags & (write ? FD_FLAG_WRITE : FD_FLAG_READ))) {
        return -EBADF;
    }
    *entry = e;
    return 0;
}

/**
 * Import `count` vectors from `addr` into `iov`, which holds that many
 * native elements, by `iov_import`, leaving faulting in the data pages to
 * the transfer. Returns the byte count or -EFAULT/-EINVAL. The result keeps
 * the caller's layout, packed back into 32-bit pairs for an i386 entry, for
 * iov_fetch to read through a user-copy window. The caller checks count
 * before allocating iov.
 */
static long rwv2_import(struct kernel_iovec *iov, uintptr_t addr, int count)
{
    long total = iov_import(iov, addr, count, -1);
    int i;

    if (total < 0) {
        return total;
    }
    if (in_compat_syscall()) {
        for (i = 0; i < count; i++) {
            uint32_t pair[2];

            pair[0] = (uint32_t)iov[i].iov_base;
            pair[1] = (uint32_t)iov[i].iov_len;
            k_memcpy((uint8_t *)iov + (size_t)i * sizeof(pair), pair, sizeof(pair));
        }
    }
    return total;
}

/** Transfer the copied vector at `addr`, opened to the user-copy checks,
 * using the held descriptor `entry` and the arguments of `params`:
 * APPEND ignores the position, NOAPPEND overrides O_APPEND for this call,
 * -1 uses the shared position, and a positive write with SYNC or DSYNC
 * flushes the description the call holds, under the big lock but for a file
 * whose type syncs it without (`file_vfs_writes_unlocked`), as fsync does.
 * Returns the byte count or -errno. */
static long rwv2_transfer(isr_params_t *params, fd_entry_t *entry, uintptr_t addr, int count,
                          int write)
{
    int fd = (int)SC_ARG(params, 0);
    long long pos = pos_from_hilo(SC_ARG(params, 4), SC_ARG(params, 3));
    uint32_t flags = (uint32_t)SC_ARG(params, 5);
    long rc;

    if (write && (flags & (RWF_APPEND | RWF_NOAPPEND)) && entry && entry->type == FD_TYPE_FILE &&
        !entry->ops && entry->ofd && entry->ofd->vmnt) {
        rc = iov_file_write(entry, addr, count, pos, (flags & RWF_APPEND) != 0);
    } else if (pos == -1) {
        rc = write ? writev(entry, addr, count) : readv(entry, addr, count);
    } else {
        rc = iov_at(fd, addr, count, pos, write);
    }
    if (rc > 0 && write && entry && (flags & (RWF_DSYNC | RWF_SYNC))) {
        int big = file_vfs_writes_unlocked(entry) ? 0 : big_take();
        long synced = sync_entry(entry, (flags & RWF_SYNC) ? vfs_fsync : vfs_fdatasync);

        big_give(big);
        if (synced < 0) {
            return synced;
        }
    }
    return rc;
}

/**
 * preadv2 or pwritev2 in Linux's order: a position below -1 is -EINVAL;
 * a descriptor not open is -EBADF; at a position other than -1, one that
 * cannot seek is -ESPIPE; then the wrong direction is -EBADF. Import the
 * vector next, return zero for no bytes, then refuse unsupported flags
 * with -EOPNOTSUPP. APPEND with NOAPPEND is -EINVAL, after unknown flags
 * but before known flags the file does not support, and NOAPPEND on an
 * O_APPEND description of an append-only file is -EPERM after those, as
 * Linux 6.12's kiocb_set_rw_flags orders them. A data page is faulted in
 * only afterward. The vector is kept in the caller's layout and opened to
 * the shared readv/writev paths, so each reads the same copy across
 * sleeping I/O. The transfer takes the big lock where a read or a write of the
 * descriptor does (`rw_call_lock`); the checks before it read what the call
 * holds or its own copy.
 * The other arguments and errors are preadv's and pwritev's.
 */
static long rwv2(isr_params_t *params, int write)
{
    long long pos = pos_from_hilo(SC_ARG(params, 4), SC_ARG(params, 3));
    uint32_t flags = (uint32_t)SC_ARG(params, 5);
    int fd = (int)SC_ARG(params, 0), count = (int)SC_ARG(params, 2);
    struct kernel_iovec local[8], *iov = local;
    fd_entry_t *entry = NULL;
    long rc = rwv2_entry(fd, pos, write, &entry);
    int big;

    if (rc != 0) {
        return rc;
    }
    if (SC_ARG(params, 2) > IOV_MAX_LOCAL) {
        return -EINVAL;
    }
    if (count > (int)(sizeof(local) / sizeof(local[0]))) {
        iov = kmalloc((size_t)count * sizeof(*iov));
        if (!iov) {
            return -ENOMEM;
        }
    }
    rc = rwv2_import(iov, SC_ARG(params, 1), count);
    if (rc <= 0) {
        goto out;
    }
    if (pos == -1 ? rw_offset_end(entry, (size_t)rc) != 0
                  : rw_end_past(entry, (uint64_t)pos, (uint64_t)rc)) {
        rc = -EINVAL;
        goto out;
    }
    if (flags & ~RWF_SUPPORTED) {
        rc = -EOPNOTSUPP;
        goto out;
    }
    if ((flags & RWF_APPEND) && (flags & RWF_NOAPPEND)) {
        rc = -EINVAL;
        goto out;
    }
    if (flags & (RWF_NOWAIT | RWF_ATOMIC)) {
        rc = -EOPNOTSUPP;
        goto out;
    }
    if ((flags & RWF_NOAPPEND) && entry && entry->ofd && (entry->ofd->status_flags & OFD_APPEND) &&
        ofd_append_only(entry->ofd)) {
        rc = -EPERM;
        goto out;
    }
    big = rw_call_lock(entry, write ? FD_MODE_WRITE_FREE : FD_MODE_READ_FREE);
    user_window_open(iov, (uint32_t)((size_t)count * sizeof(*iov)));
    rc = rwv2_transfer(params, entry, (uintptr_t)iov, count, write);
    user_window_close();
    file_ops_unlock(big);
out:
    if (iov != local) {
        kfree(iov);
    }
    return rc;
}

/** preadv2(2): preadv's arguments followed by per-call flags. */
long sys_preadv2(isr_params_t *params)
{
    return rwv2(params, 0);
}

/** pwritev2(2): pwritev's arguments followed by per-call flags. */
long sys_pwritev2(isr_params_t *params)
{
    return rwv2(params, 1);
}

/* fcntl64's lock commands: struct flock, with 32-bit offsets, for the first
 * three; struct flock64 for the 64-bit forms and the open file description
 * ones. */
#define F_GETLK      5
#define F_SETLK      6
#define F_SETLKW     7
#define F_GETLK64    12
#define F_SETLK64    13
#define F_SETLKW64   14
#define F_OFD_GETLK  36
#define F_OFD_SETLK  37
#define F_OFD_SETLKW 38

/**
 * The byte range a struct flock names, into `req`, as Linux reads it: from
 * the file's start, the description's offset or the file's end by `whence`,
 * backwards from `start` for a negative length, and to LOCK_EOF, the end
 * however far the file grows, for a length of 0. A range whose last byte is
 * the largest offset is that same range, as Linux has it, and is given as
 * LOCK_EOF too, so the two join and F_GETLK reports either with a length of
 * 0. The end of a file of a mounted type is its size as the file system
 * reports it now, and one of anything else, a pipe or a device, is 0.
 * Returns 0, -EINVAL for a `whence` of none of the three or a range before
 * byte 0, -EOVERFLOW for one past the largest offset, or the error the file
 * system gives for its size, EIO for a removed device among them.
 */
static int32_t flock_range(const fd_entry_t *entry, int whence, int64_t start, int64_t len,
                           struct lock_req *req)
{
    const int64_t max = 0x7FFFFFFFFFFFFFFFll;
    int64_t base = 0;
    struct vfs_stat st;
    int32_t rc;

    if (whence == 1) {
        base = (int64_t)entry->ofd->offset;
    } else if (whence == 2 && entry->ofd->vmnt) {
        rc = vfs_getattr(entry->ofd->vmnt, entry->ofd->vnode, &st);
        if (rc != 0) {
            return rc;
        }
        base = (int64_t)st.size;
    } else if (whence != 0 && whence != 2) {
        return -EINVAL;
    }
    if (start > 0 && base > max - start) {
        return -EOVERFLOW;
    }
    start += base;
    if (start < 0) {
        return -EINVAL;
    }
    if (len > 0 && len - 1 > max - start) {
        return -EOVERFLOW;
    }
    if (len < 0 && start + len < 0) {
        return -EINVAL;
    }
    req->start = (uint64_t)(len < 0 ? start + len : start);
    req->end = len > 0 ? (uint64_t)(start + (len - 1)) : len < 0 ? (uint64_t)(start - 1) : LOCK_EOF;
    if (req->end == (uint64_t)max) {
        req->end = LOCK_EOF;
    }
    return 0;
}

/**
 * The lock operation an fcntl64 lock command asks for: LOCK_GET, LOCK_SET or
 * LOCK_WAIT, with `*wide` set for the commands that take struct flock64 and
 * `*by_ofd` for the open file description ones.
 */
static int flock_cmd(int cmd, int *wide, int *by_ofd)
{
    *wide = cmd != F_GETLK && cmd != F_SETLK && cmd != F_SETLKW;
    *by_ofd = cmd == F_OFD_GETLK || cmd == F_OFD_SETLK || cmd == F_OFD_SETLKW;
    switch (cmd) {
    case F_GETLK:
    case F_GETLK64:
    case F_OFD_GETLK:
        return LOCK_GET;
    case F_SETLKW:
    case F_SETLKW64:
    case F_OFD_SETLKW:
        return LOCK_WAIT;
    default:
        return LOCK_SET;
    }
}

/* Linux's struct flock, whose offsets are longs, and struct flock64, whose
 * offsets are 64 bits: the two are one layout where a long has 64 bits. */
struct kernel_flock {
    int16_t type;
    int16_t whence;
    long start;
    long len;
    int32_t pid;
};

struct kernel_flock64 {
    int16_t type;
    int16_t whence;
    int64_t start;
    int64_t len;
    int32_t pid;
};

/* Whether an offset fits the long of a struct flock. */
#define FITS_LONG(v) ((uint64_t)(v) <= (uint64_t)(~0UL >> 1))

/* The fields of a struct flock or struct flock64. */
struct flock_args {
    int16_t type;
    int16_t whence;
    int64_t start;
    int64_t len;
    int32_t pid;
};

/**
 * Read the caller's lock description at `arg` into `fl`: struct flock64, 24
 * bytes, when `wide`, and otherwise struct flock, 16 bytes with 32-bit
 * offsets. Returns 0 or -EFAULT.
 */
static int32_t flock_read(uintptr_t arg, int wide, struct flock_args *fl)
{
    if (wide) {
        struct kernel_flock64 f;

        if (copy_from_user(&f, (const void __user *)arg, sizeof(f)) != 0) {
            return -EFAULT;
        }
        fl->type = f.type;
        fl->whence = f.whence;
        fl->start = f.start;
        fl->len = f.len;
        fl->pid = f.pid;
    } else {
        struct kernel_flock f;

        if (copy_from_user(&f, (const void __user *)arg, sizeof(f)) != 0) {
            return -EFAULT;
        }
        fl->type = f.type;
        fl->whence = f.whence;
        fl->start = f.start;
        fl->len = f.len;
        fl->pid = f.pid;
    }
    return 0;
}

/**
 * The pid `pid` of F_GETLK's answer, a kernel id, as the caller sees it in
 * its PID namespace (`pid_seen`), or `pid` itself when it is not positive,
 * -1 for a description's lock. `pid_seen` reads the process table, which
 * the big lock guards, so the big lock is taken here when the caller runs
 * without it, as Linux translates the pid under RCU (fs/locks.c,
 * locks_translate_pid). An owner reaped since the lock was found reads as
 * 0, as on Linux.
 */
static int32_t flock_pid_seen(int32_t pid)
{
    int take = !bkl_held();
    uint32_t seen;

    if (pid <= 0) {
        return pid;
    }
    if (take) {
        bkl_enter();
    }
    seen = pid_seen((uint32_t)pid);
    if (take) {
        bkl_exit();
    }
    return (int32_t)seen;
}

/**
 * Write F_GETLK's answer, the lock `req` found, over the caller's lock
 * description at `arg`, in the layout `flock_read` read: its type, its range
 * from the start of the file with a length of 0 for one to the end, and its
 * owner's pid as the caller sees it (`flock_pid_seen`); or F_UNLCK in
 * `l_type` alone when none conflicts. Returns 0, -EFAULT, or -EOVERFLOW for
 * a lock struct flock cannot describe.
 */
static int32_t flock_write(uintptr_t arg, int wide, const struct lock_req *req)
{
    int64_t start = (int64_t)req->start;
    int64_t len = req->end == LOCK_EOF ? 0 : (int64_t)(req->end - req->start + 1u);
    int32_t pid = flock_pid_seen(req->pid);
    int16_t type = (int16_t)req->type;

    if (req->type == F_UNLCK) {
        return copy_to_user((void __user *)arg, &type, sizeof(type)) != 0 ? -EFAULT : 0;
    }
    if (wide) {
        struct kernel_flock64 f;

        k_memset(&f, 0, sizeof(f));
        f.type = type;
        f.start = start;
        f.len = len;
        f.pid = pid;
        return copy_to_user((void __user *)arg, &f, sizeof(f)) != 0 ? -EFAULT : 0;
    } else {
        struct kernel_flock f;

        if (!FITS_LONG(req->start) || (req->end != LOCK_EOF && !FITS_LONG(req->end))) {
            return -EOVERFLOW;
        }
        k_memset(&f, 0, sizeof(f));
        f.type = type;
        f.start = (long)start;
        f.len = (long)len;
        f.pid = pid;
        return copy_to_user((void __user *)arg, &f, sizeof(f)) != 0 ? -EFAULT : 0;
    }
}

/**
 * Whether descriptor `entry` of the caller's table is not being closed,
 * read under the table's lock after a lock command set its lock, as Linux's
 * fcntl_setlk looks the descriptor up again under `file_lock`
 * (fs/locks.c:2468-2482): a close marks the descriptor closing under that
 * lock before it drops the table's locks (`close_fd`), so either this sees
 * the mark or the close sees the lock.
 */
static int fd_lock_still_open(const fd_entry_t *entry)
{
    uint32_t flags = fd_table_lock(current_proc->fds);
    int open = !(entry->flags & FD_FLAG_CLOSING);

    fd_table_unlock(current_proc->fds, flags);
    return open;
}

/**
 * The record-lock commands of fcntl64 on `entry`: `cmd` one of the nine,
 * `arg` the caller's struct flock, 16 bytes with 32-bit offsets for F_GETLK,
 * F_SETLK and F_SETLKW, or struct flock64, 24 bytes, for the rest. Returns
 * 0 or a negative errno.
 *
 * A POSIX lock belongs to the descriptor table and an open file description
 * lock (F_OFD_*, whose `l_pid` must be 0) to the description, as
 * lock.Readme.md describes. Setting a read lock needs a descriptor open for
 * reading and a write lock one open for writing (EBADF). F_GETLK reports the
 * first lock that conflicts, with its range from the start of the file, a
 * length of 0 for one to the end, and the pid of the process that took it,
 * -1 for a description's; or F_UNLCK in `l_type` alone when none does. The
 * 32-bit form answers EOVERFLOW for a lock it cannot describe.
 *
 * A thread that shares the descriptor table may close the descriptor while
 * this call waits for a lock or reads the caller's structure; the close
 * drops the table's locks on the file and only marks the descriptor closing
 * while the call has it. A POSIX lock gained after that is let go with the
 * table's others on the file and the call answers EBADF, as Linux's does,
 * so no lock outlives the close that should have dropped it.
 * The file's key is taken again for that, since a KRFFS file a write moved
 * during the wait has a new one. An OFD lock belongs to the description,
 * which the call still holds.
 *
 * The call runs without the big lock, as Linux's fcntl_setlk takes none:
 * the locks have their own (lock.c). It takes the big lock for a file keyed
 * by its node (`fd_locks_by_node`), for a SEEK_END range on a file whose
 * attributes need it, which `file_vfs_unlocked` does not admit, and for
 * F_GETLK's translation of the owner's pid into the caller's PID namespace
 * (`flock_pid_seen`).
 */
static int32_t fcntl_lock(fd_entry_t *entry, int cmd, uintptr_t arg)
{
    int wide, by_ofd, big;
    int op = flock_cmd(cmd, &wide, &by_ofd);
    struct flock_args fl;
    struct lock_req req;
    struct lock_key key;
    int32_t rc;

    if (!entry->ofd) {
        return -EBADF;
    }
    rc = flock_read(arg, wide, &fl);
    if (rc != 0) {
        return rc;
    }
    if (by_ofd && fl.pid != 0) {
        return -EINVAL;
    }
    if (op != LOCK_GET && ((fl.type == F_RDLCK && !(entry->flags & FD_FLAG_READ)) ||
                           (fl.type == F_WRLCK && !(entry->flags & FD_FLAG_WRITE)))) {
        return -EBADF;
    }
    big = fd_locks_by_node(entry) ||
          (fl.whence == 2 && entry->ofd->vmnt && !file_vfs_unlocked(entry));
    if (big) {
        bkl_enter();
    }
    rc = flock_range(entry, fl.whence, fl.start, fl.len, &req);
    if (rc == 0) {
        req.type = fl.type;
        req.pid = 0;
        fd_lock_key(entry, &key);
        rc = lock_record(&key, by_ofd ? entry->ofd : NULL, op, &req);
    }
    if (rc == 0 && op != LOCK_GET && req.type != F_UNLCK && !by_ofd && !fd_lock_still_open(entry)) {
        fd_lock_key(entry, &key);
        lock_close(&key);
        rc = -EBADF;
    }
    if (big) {
        bkl_exit();
    }
    if (rc != 0 || op != LOCK_GET) {
        return rc;
    }
    return flock_write(arg, wide, &req);
}

/* fcntl's seal commands, on a tmpfs file. */
#define F_ADD_SEALS 1033
#define F_GET_SEALS 1034

/**
 * F_ADD_SEALS and F_GET_SEALS on `entry`: the seals of a tmpfs file
 * (tmpfs.h), which a memfd made with MFD_ALLOW_SEALING starts without and
 * every other tmpfs file starts with F_SEAL_SEAL alone, which refuses more.
 * A descriptor of anything else, a file of memfd_secret among them, is
 * EINVAL; adding needs a descriptor open
 * for writing (EPERM), then `arg` must be seals (EINVAL), the file not
 * sealed against sealing (EPERM), and for F_SEAL_WRITE no shared mapping there
 * that may be written (EBUSY), in Linux's order. The seals are added under the
 * locks of a write (`file_lock`), so that a write is whole before the seal or
 * refused after it. Returns the seals for F_GET_SEALS, 0 for F_ADD_SEALS, or a
 * negative errno.
 */
static int32_t fcntl_seals(const fd_entry_t *entry, int cmd, uint32_t arg)
{
    struct vfs_ref file;
    int32_t rc;
    int own;

    if (entry->type != FD_TYPE_FILE || !entry->ofd || !entry->ofd->vmnt ||
        entry->ofd->vmnt->type != &vfs_tmpfs_type || tmpfs_secret(entry->ofd->vnode)) {
        return -EINVAL;
    }
    if (cmd == F_GET_SEALS) {
        return (int32_t)tmpfs_seals(entry->ofd->vnode);
    }
    if (!(entry->flags & FD_FLAG_WRITE)) {
        return -EPERM;
    }
    own = file_lock(entry->ofd, &file);
    rc = tmpfs_add_seals(entry->ofd->vnode, arg);
    file_unlock(&file, own);
    return rc;
}

/* memfd_create's flags. */
#define MFD_CLOEXEC       0x01u
#define MFD_ALLOW_SEALING 0x02u
#define MFD_NOEXEC_SEAL   0x08u
#define MFD_EXEC          0x10u

/* splice's and tee's flags: SPLICE_F_NONBLOCK, the one this kernel acts
 * on, and all four, of which a move or a gift of pages is a copy here and
 * SPLICE_F_MORE a hint. */
#define SPLICE_F_NONBLOCK 0x02u
#define SPLICE_F_ALL      0x0Fu

/* The bytes a copy between descriptors moves through its kernel buffer at a
 * time. */
#define COPY_CHUNK 32768u

/* The most of one message a splice from a socket takes, past the largest a
 * socket sends by default. */
#define SPLICE_MESSAGE_MAX 262144u

/* The largest file offset, Linux's loff_t's, and the largest i386's sendfile
 * with a 32-bit offset reaches, Linux's MAX_NON_LFS. */
#define COPY_POS_MAX   ((((uint64_t)0x7FFFFFFFu) << 32) | 0xFFFFFFFFu)
#define COPY_POS_MAX32 0x7FFFFFFFu

/** The caller's descriptor `fd` for a copy, or NULL when it is not open or
 * was opened with O_PATH. */
static fd_entry_t *copy_fd(int fd)
{
    fd_entry_t *e = fd_get(current_proc->fds, fd);

    return e && !(e->flags & FD_FLAG_PATH) ? e : NULL;
}

/** Whether the description of `e` has O_NONBLOCK. */
static int copy_nonblock(const fd_entry_t *e)
{
    return e->ofd && (e->ofd->status_flags & OFD_NONBLOCK);
}

/**
 * Whether `e` is open on a regular file of the KRFFS root or of a mounted
 * type, which the copies read and write at an offset: 0, -EISDIR for a
 * directory, or -EINVAL for anything else, a FIFO, a device and a /proc
 * file among them.
 */
static int32_t copy_regular(fd_entry_t *e)
{
    struct vfs_stat st;

    if (e->type == FD_TYPE_DIR) {
        return -EISDIR;
    }
    if (e->type != FD_TYPE_FILE || e->ops || !e->ofd || !e->ofd->vmnt ||
        vfs_getattr(e->ofd->vmnt, e->ofd->vnode, &st) != 0) {
        return -EINVAL;
    }
    if ((st.mode & S_IFMT) == S_IFDIR) {
        return -EISDIR;
    }
    return (st.mode & S_IFMT) == S_IFREG ? 0 : -EINVAL;
}

/**
 * Whether a copy may move bytes through the descriptor `e` without the big
 * lock, `free` being FD_MODE_READ_FREE for the copy's input and
 * FD_MODE_WRITE_FREE for its output: an end of a pipe or of a FIFO, whose
 * rings have locks of their own, or an object whose read(2) or write(2) takes
 * none (`fd_mode_of`), a socket and /dev/fuse among them.
 */
static int copy_end_free(fd_entry_t *e, uint32_t free)
{
    return pipe_is(e) || (fd_mode(e) & free) != 0;
}

/** Take the big lock for a copy from `in` to `out`, either of which may be
 * NULL, unless `copy_end_free` admits both; whether it was taken, for
 * `file_ops_unlock`. */
static int copy_lock(fd_entry_t *in, fd_entry_t *out)
{
    if ((!in || copy_end_free(in, FD_MODE_READ_FREE)) &&
        (!out || copy_end_free(out, FD_MODE_WRITE_FREE))) {
        return 0;
    }
    bkl_enter();
    return 1;
}

/** The offset of the description of `e`, read under its lock, since a 32-bit
 * processor reads it in two halves. */
static uint64_t copy_pos_now(const fd_entry_t *e)
{
    uint64_t pos;

    fd_ofd_lock(e->ofd);
    pos = e->ofd->offset;
    fd_ofd_unlock(e->ofd);
    return pos;
}

/** Whether `e` is a socket, of the network or AF_UNIX. */
static int copy_is_socket(const fd_entry_t *e)
{
    return e->type == FD_TYPE_UNIX || (e->type == FD_TYPE_SOCKET && e->sock);
}

/** Read the offset at the user's `uoff` into `*pos`: a 64-bit loff_t, or
 * with `narrow` i386's 32-bit off_t. Returns 0, -EFAULT, or -EINVAL for an
 * offset below 0. */
static int32_t copy_off_get(uintptr_t uoff, int narrow, uint64_t *pos)
{
    if (narrow) {
        int32_t v;

        if (copy_from_user(&v, (const void __user *)uoff, sizeof(v)) != 0) {
            return -EFAULT;
        }
        if (v < 0) {
            return -EINVAL;
        }
        *pos = (uint64_t)v;
    } else {
        long long v;

        if (copy_from_user(&v, (const void __user *)uoff, sizeof(v)) != 0) {
            return -EFAULT;
        }
        if (v < 0) {
            return -EINVAL;
        }
        *pos = (uint64_t)v;
    }
    return 0;
}

/** Store `pos` at the user's `uoff`, as `copy_off_get` reads it: 0 or
 * -EFAULT. */
static int32_t copy_off_put(uintptr_t uoff, int narrow, uint64_t pos)
{
    if (narrow) {
        int32_t v = (int32_t)pos;

        return copy_to_user((void __user *)uoff, &v, sizeof(v)) != 0 ? -EFAULT : 0;
    } else {
        long long v = (long long)pos;

        return copy_to_user((void __user *)uoff, &v, sizeof(v)) != 0 ? -EFAULT : 0;
    }
}

/**
 * The kernel buffer of a copy, `size` bytes from the heap opened to the
 * user-copy checks (`user_window_open`), so that the read and write paths,
 * which take user buffers, take it; NULL when the heap has no room. The
 * copy gives it back with `copy_buf_put`.
 */
static char *copy_buf_sized(uint32_t size)
{
    char *buf = kmalloc(size);

    if (buf) {
        user_window_open(buf, size);
    }
    return buf;
}

/** A copy's buffer of the size most take, COPY_CHUNK (`copy_buf_sized`). */
static char *copy_buf_get(void)
{
    return copy_buf_sized(COPY_CHUNK);
}

/** Close the window on a copy's buffer and free it. */
static void copy_buf_put(char *buf)
{
    user_window_close();
    kfree(buf);
}

/**
 * Write `n` bytes of a copy's buffer `buf` to `out`: to a pipe without
 * waiting, since the caller waited for its room, in a page buffer for each
 * page of the source the bytes come from, whose first byte lies `src` bytes
 * into its page (`pipe_splice_write`); to a regular file at `*at` when `at` is
 * not NULL, as pwrite64 writes; and otherwise as write(2) writes, at the
 * description's offset and by its O_NONBLOCK. Returns the bytes written or a
 * negative errno.
 */
static int32_t copy_put(fd_entry_t *out, const char *buf, uint32_t n, const uint64_t *at,
                        uint32_t src)
{
    if (pipe_is(out)) {
        return pipe_splice_write(out, (const char __force __user *)buf, n, 1, src);
    }
    if (at) {
        return file_write(out, (const char __force __user *)buf, n, at, n);
    }
    return write_entry(out, (const char __force __user *)buf, n);
}

/**
 * Copy up to `count` bytes of the regular file `in` from `*pos` to `out`, at
 * `*out_at` when that is not NULL, a chunk at a time through `buf`, a copy's
 * buffer (`copy_buf_get`). Each chunk is read at `*pos` as pread64 reads, and
 * `*pos` and `*out_at` move past what `out` took.
 *
 * A pipe's room is waited for before the first chunk unless `nonblock`, and
 * a chunk is no larger than the room, so a copy into a pipe returns what
 * fitted, as Linux's splice does, and never holds bytes it cannot write. A
 * chunk the room cuts is the copy's last, and one COPY_CHUNK cuts ends at a
 * page of the file, so that each page is one buffer of the pipe, as Linux's
 * splice links it once. The copy ends at the end of the file, at a short
 * write and, once a byte has moved, at a signal. Returns the bytes copied,
 * or the first error when none were.
 */
static int32_t copy_from_file(fd_entry_t *in, uint64_t *pos, fd_entry_t *out, uint64_t *out_at,
                              uint32_t count, int nonblock, char *buf)
{
    uint32_t done = 0;

    while (done < count) {
        uint32_t want = count - done;
        uint32_t src;
        int full = 0;
        int32_t got, put;

        if (want > COPY_CHUNK) {
            want = COPY_CHUNK;
        }
        src = (uint32_t)(*pos & (PAGE_SIZE - 1));
        if (pipe_is(out)) {
            int32_t room = pipe_splice_room(out, nonblock || done > 0, src);

            if (room < 0) {
                return done > 0 ? (int32_t)done : room;
            }
            if ((uint32_t)room < want) {
                want = (uint32_t)room;
                full = 1;
            }
        }
        if (pipe_is(out) && !full && want < count - done) {
            want -= (src + want) & (PAGE_SIZE - 1);
        }
        got = file_read(in, (char __force __user *)buf, want, pos, want);
        if (got <= 0) {
            return done > 0 ? (int32_t)done : got;
        }
        put = copy_put(out, buf, (uint32_t)got, out_at, src);
        if (put == -EAGAIN && pipe_is(out) && !nonblock && done == 0) {
            continue; /* another writer took the room while the read slept */
        }
        if (put < 0) {
            return done > 0 ? (int32_t)done : put;
        }
        *pos += (uint64_t)put;
        if (out_at) {
            *out_at += (uint64_t)put;
        }
        done += (uint32_t)put;
        if (full || put < got || (uint32_t)got < want || signal_pending()) {
            break;
        }
    }
    return (int32_t)done;
}

/**
 * Copy up to `count` bytes from the pipe of the read end `in` to `out`,
 * which is not a pipe, at `*out_at` when that is
 * not NULL, which moves past what was written, through `buf` as
 * `copy_from_file` does. Each chunk is copied out of the ring and held,
 * written, and only then taken from the ring (`pipe_splice_consume`), so a
 * short or failed write leaves the rest in the pipe, and no other reader
 * takes the held bytes while the write sleeps. The pipe's bytes are waited for
 * before the first chunk unless `nonblock`. Returns the bytes copied, 0 for
 * an empty pipe with no writer, or the first error when none were.
 */
static int32_t copy_from_pipe(fd_entry_t *in, fd_entry_t *out, uint64_t *out_at, uint32_t count,
                              int nonblock, char *buf)
{
    uint32_t done = 0;

    while (done < count) {
        uint32_t want = count - done;
        int32_t got, put;

        if (want > COPY_CHUNK) {
            want = COPY_CHUNK;
        }
        got = pipe_splice_peek(in, (uint8_t *)buf, want, nonblock || done > 0);
        if (got <= 0) {
            return done > 0 ? (int32_t)done : got;
        }
        put = copy_put(out, buf, (uint32_t)got, out_at, 0);
        pipe_splice_consume(in, put > 0 ? (uint32_t)put : 0);
        if (put < 0) {
            return done > 0 ? (int32_t)done : put;
        }
        if (out_at) {
            *out_at += (uint64_t)put;
        }
        done += (uint32_t)put;
        if (put < got || signal_pending()) {
            break;
        }
    }
    return (int32_t)done;
}

/** Store the offset a copy left in `pos` for the descriptor `e`: at the
 * user's `uoff` when it gave one, and otherwise as the description's
 * offset, under its lock. Returns 0 or -EFAULT. */
static int32_t copy_pos_done(fd_entry_t *e, uintptr_t uoff, int narrow, uint64_t pos)
{
    if (uoff) {
        return copy_off_put(uoff, narrow, pos);
    }
    fd_ofd_lock(e->ofd);
    e->ofd->offset = pos;
    fd_ofd_unlock(e->ofd);
    return 0;
}

static long splice_file(const isr_params_t *params, fd_entry_t *in, fd_entry_t *out);

/**
 * splice(2): move up to the length in argument 4 between the descriptors in
 * arguments 0 and 2, at least one of them a pipe, with the offsets at the
 * user's addresses in arguments 1 and 3 and the flags in argument 5.
 *
 * Pipe to pipe moves the bytes ring to ring (`pipe_tee`). Pipe to anything
 * else writes the pipe's bytes as write(2) would and takes from the pipe
 * what was written (`copy_from_pipe`), into a regular file at the offset at
 * argument 3, which moves past them, or at and past the description's. A
 * regular file to a pipe reads what fits in the pipe from the offset at
 * argument 1, or from and past the description's (`copy_from_file`). A
 * socket to a pipe receives what fits in the pipe (`splice_socket`).
 * /dev/fuse to a pipe moves one whole request, and a pipe to /dev/fuse one
 * whole reply, as a FUSE daemon's read and write of the device do
 * (`fuse_device_splice_read`, `fuse_device_splice_write`). A pipe end is
 * waited on unless SPLICE_F_NONBLOCK or its description's O_NONBLOCK; the
 * other flags change nothing.
 *
 * The call runs without the big lock, as read(2) and write(2) do, and takes
 * it where they would for the end that is no pipe (`copy_lock`): pipe to pipe
 * needs only the pipes' locks, and a holder of the big lock that waits for the
 * next write would spin only while no other processor wants the lock
 * (`bkl_spin_ok`), so GNU cat, which splices its input pipe into a pipe of its
 * own, would sleep for each of the writer's records.
 *
 * Returns the bytes moved, 0 for a length of 0 or an empty pipe with no
 * writer, or a negative errno, in Linux's order: -EINVAL for an unknown
 * flag, -EBADF for a descriptor not open, -ESPIPE for an offset given for a
 * pipe, -EBADF for an input not open for reading or an output not open for
 * writing, -EINVAL for one pipe at both ends, for no pipe, for a source
 * other than a pipe, a regular file or a socket, for an output with
 * O_APPEND, and for an offset below 0 or given for an end that cannot seek,
 * -EFAULT, or the pipe's, the file's and the socket's errors.
 */
long sys_splice(isr_params_t *params)
{
    int fd_in = (int)SC_ARG(params, 0);
    uintptr_t uoff_in = SC_ARG(params, 1);
    int fd_out = (int)SC_ARG(params, 2);
    uintptr_t uoff_out = SC_ARG(params, 3);
    uint32_t len = USER_RW_LEN(SC_ARG(params, 4));
    uint32_t flags = (uint32_t)SC_ARG(params, 5);
    int nonblock = (flags & SPLICE_F_NONBLOCK) != 0;
    fd_entry_t *in, *out;
    int big;
    long rc;

    if (len == 0) {
        return 0;
    }
    if (flags & ~SPLICE_F_ALL) {
        return -EINVAL;
    }
    if (!current_proc) {
        return -ESRCH;
    }
    in = copy_fd(fd_in);
    out = copy_fd(fd_out);
    if (!in || !out) {
        return -EBADF;
    }
    if ((pipe_is(in) && uoff_in) || (pipe_is(out) && uoff_out)) {
        return -ESPIPE;
    }
    if (!(in->flags & FD_FLAG_READ) || !(out->flags & FD_FLAG_WRITE)) {
        return -EBADF;
    }
    if (pipe_is(in) && pipe_is(out)) {
        return pipe_tee(in, out, len, nonblock || copy_nonblock(in) || copy_nonblock(out), 1);
    }
    big = copy_lock(in, out);
    rc = splice_file(params, in, out);
    file_ops_unlock(big);
    return rc;
}

/** Receive up to `n` bytes of the socket `in` into a copy's buffer `buf`
 * with the MSG_ flags `flags`, as read(2) of the socket does (`read_entry`):
 * the bytes received, 0 at the end of input, or a negative errno. A message
 * socket's one message is cut to `n`, and takes no flags. */
static int32_t splice_recv(fd_entry_t *in, char *buf, uint32_t n, int flags)
{
    struct kernel_iovec one[1];

    one[0].iov_base = (uintptr_t)buf;
    one[0].iov_len = n;
    if (in->type == FD_TYPE_UNIX) {
        return unix_recvfrom(in, one[0].iov_base, n, flags, 0, 0);
    }
    if (flags == 0 || in->sock->type == SOCK_DGRAM || in->sock->type == SOCK_RAW) {
        return socket_readv(in, one, 1);
    }
    return stream_readv(in, one, 1, flags);
}

/** Whether the socket `e` gives its bytes as a stream and not by message. */
static int splice_is_stream(const fd_entry_t *e)
{
    return e->type == FD_TYPE_UNIX ? unix_is_stream(e) : e->sock->type == SOCK_STREAM;
}

/**
 * Move up to `len` bytes from the socket `in` to the pipe `out`, for a
 * splice with SPLICE_F_NONBLOCK or without, `nonblock`.
 *
 * The pipe's room is waited for first, unless `nonblock` or the pipe's
 * O_NONBLOCK, and then the socket's input, unless its O_NONBLOCK, as
 * Linux's `splice_file_to_pipe` orders them; `nonblock` stops the second
 * wait for an AF_UNIX stream alone, as in `unix_stream_splice_read`, since
 * `tcp_splice_read` and `copy_splice_read` read the socket's flag (6.12). A
 * stream gives what it has queued, as much as the pipe has room for, and
 * waits for its first byte only. A message socket gives one message, cut to
 * the room. Bytes off the socket cannot go back, so the room and the ring
 * are taken before the receive (`pipe_splice_hold`) and the bytes written
 * into them after it (`pipe_splice_finish`), which no other writer can take
 * meanwhile, as Linux keeps them out with the pipe's lock; held here, that
 * lock would meet the close of a descriptor that comes with the bytes.
 *
 * Returns the bytes moved, 0 at the end of input or for an empty message,
 * or a negative errno when none were: the pipe's or the receive's, or
 * -ENOMEM.
 */
static int32_t splice_socket(fd_entry_t *in, fd_entry_t *out, uint32_t len, int nonblock)
{
    int stream = splice_is_stream(in);
    int flags = nonblock && stream && in->type == FD_TYPE_UNIX ? MSG_DONTWAIT : 0;
    uint32_t done = 0, most = stream ? COPY_CHUNK : SPLICE_MESSAGE_MAX;
    int32_t rc;
    char *buf;

    do {
        uint32_t want = len - done;
        struct pipe_hold hold;

        if (want > most) {
            want = most;
        }
        rc = pipe_splice_hold(out, nonblock || done > 0 || copy_nonblock(out), 0, want, &hold);
        if (rc < 0) {
            break;
        }
        want = (uint32_t)rc;
        buf = copy_buf_sized(want);
        if (!buf) {
            pipe_splice_unhold(out, &hold);
            rc = -ENOMEM;
            break;
        }
        rc = splice_recv(in, buf, want, flags);
        if (rc > 0) {
            rc = pipe_splice_finish(out, (const char __force __user *)buf, (uint32_t)rc, &hold);
        } else {
            pipe_splice_unhold(out, &hold);
        }
        copy_buf_put(buf);
        if (rc <= 0) {
            break;
        }
        done += (uint32_t)rc;
        flags = MSG_DONTWAIT;
    } while (stream && done < len && !signal_pending());
    return done > 0 ? (int32_t)done : rc;
}

/** Reject splice on a queue after checking the offset and output pipe. */
static long splice_queue(fd_entry_t *in, fd_entry_t *out, uintptr_t uin, uintptr_t uout,
                         int nonblock)
{
    uintptr_t offset = in->ops == &mq_ops ? uin : uout;
    uint64_t pos = 0;
    int rc;

    if (offset && (rc = copy_off_get(offset, 0, &pos)) != 0)
        return rc;
    if (in->ops == &mq_ops && pipe_is(out)) {
        rc = pipe_splice_room(out, nonblock || copy_nonblock(out), (uint32_t)pos);
        if (rc < 0)
            return rc;
    }
    return -EINVAL;
}

/** `splice_file` from the pipe `in` to `out`, which is not a pipe, at the
 * offset at the user's `uoff_out` when that is not 0, which only a regular
 * file takes. */
static int32_t splice_from_pipe(fd_entry_t *in, fd_entry_t *out, uintptr_t uoff_out, uint32_t len,
                                int nonblock)
{
    uint64_t pos = 0;
    int32_t rc;
    char *buf;

    if (out->ofd && (out->ofd->status_flags & OFD_APPEND)) {
        return -EINVAL;
    }
    if (uoff_out) {
        if (copy_regular(out) != 0) {
            return -EINVAL;
        }
        rc = copy_off_get(uoff_out, 0, &pos);
        if (rc != 0) {
            return rc;
        }
    }
    buf = copy_buf_get();
    if (!buf) {
        return -ENOMEM;
    }
    rc = copy_from_pipe(in, out, uoff_out ? &pos : NULL, len, nonblock || copy_nonblock(in), buf);
    copy_buf_put(buf);
    if (rc > 0 && uoff_out && copy_off_put(uoff_out, 0, pos) != 0) {
        return -EFAULT;
    }
    return rc;
}

/**
 * The part of splice(2) in `params` whose ends are a pipe and something
 * else, the descriptors `in` and `out`, which `sys_splice` has looked up
 * and checked with the call's flags and length. Called with the lock that
 * `copy_lock` takes for them. Returns what `sys_splice` does.
 */
static long splice_file(const isr_params_t *params, fd_entry_t *in, fd_entry_t *out)
{
    uintptr_t uoff_in = SC_ARG(params, 1);
    uintptr_t uoff_out = SC_ARG(params, 3);
    uint32_t len = USER_RW_LEN(SC_ARG(params, 4));
    int nonblock = (SC_ARG(params, 5) & SPLICE_F_NONBLOCK) != 0;
    uint64_t pos = 0;
    int32_t rc;
    char *buf;

    if (in->ops == &mq_ops || out->ops == &mq_ops)
        return splice_queue(in, out, uoff_in, uoff_out, nonblock);
    if (pipe_is(in) && fuse_device_is(out)) {
        return uoff_out ? -EINVAL : fuse_device_splice_write(in, out, len);
    }
    if (pipe_is(out) && fuse_device_is(in)) {
        return uoff_in ? -EINVAL
                       : fuse_device_splice_read(in, out, len, nonblock || copy_nonblock(out));
    }
    if (pipe_is(in)) {
        return splice_from_pipe(in, out, uoff_out, len, nonblock);
    }
    if (pipe_is(out) && copy_is_socket(in)) {
        rc = uoff_in ? copy_off_get(uoff_in, 0, &pos) : 0;
        if (uoff_in) {
            return rc != 0 ? rc : -EINVAL;
        }
        return splice_socket(in, out, len, nonblock);
    }
    if (!pipe_is(out) || copy_regular(in) != 0) {
        return -EINVAL;
    }
    if (uoff_in) {
        rc = copy_off_get(uoff_in, 0, &pos);
        if (rc != 0) {
            return rc;
        }
    } else {
        pos = copy_pos_now(in);
    }
    buf = copy_buf_get();
    if (!buf) {
        return -ENOMEM;
    }
    rc = copy_from_file(in, &pos, out, NULL, len, nonblock || copy_nonblock(out), buf);
    copy_buf_put(buf);
    if (rc > 0 && copy_pos_done(in, uoff_in, 0, pos) != 0) {
        return -EFAULT;
    }
    return rc;
}

/**
 * tee(2): copy up to the length in argument 2 from the pipe of the read end
 * in argument 0 to that of the write end in argument 1, leaving the bytes in
 * the first (`pipe_tee`), with the flags in argument 3. Waits as splice
 * does. Returns the bytes copied, 0 for a length of 0 or an empty pipe with
 * no writer, or a negative errno: -EINVAL for an unknown flag, -EBADF for a
 * descriptor not open for its direction, -EINVAL for a descriptor that is no
 * pipe or one pipe at both ends, or the pipes' errors. It runs without the
 * big lock, as a splice between pipes does.
 */
long sys_tee(isr_params_t *params)
{
    uint32_t len = USER_RW_LEN(SC_ARG(params, 2));
    uint32_t flags = (uint32_t)SC_ARG(params, 3);
    fd_entry_t *in, *out;

    if (flags & ~SPLICE_F_ALL) {
        return -EINVAL;
    }
    if (len == 0) {
        return 0;
    }
    if (!current_proc) {
        return -ESRCH;
    }
    in = copy_fd((int)SC_ARG(params, 0));
    if (!in || !(in->flags & FD_FLAG_READ)) {
        return -EBADF;
    }
    out = copy_fd((int)SC_ARG(params, 1));
    if (!out || !(out->flags & FD_FLAG_WRITE)) {
        return -EBADF;
    }
    if (!pipe_is(in) || !pipe_is(out)) {
        return -EINVAL;
    }
    return pipe_tee(in, out, len,
                    (flags & SPLICE_F_NONBLOCK) || copy_nonblock(in) || copy_nonblock(out), 0);
}

/* The bytes vmsplice moves from a pipe through the kernel stack at a time. */
#define VMSPLICE_CHUNK 512u

/**
 * Copy the pipe of the read end `e` into the `iovcnt` buffers of the
 * caller's vector at `uiov`, in order, for vmsplice: the first buffer waits
 * for bytes unless `nonblock`, as a read does, and the rest take only what
 * the pipe holds, as Linux's vmsplice_to_user stops at an empty pipe once it
 * has copied. Bytes leave the pipe only once copied out, and no more than
 * `wanted`, the vector's total cut at MAX_RW_COUNT. Returns the bytes
 * copied, 0 for an empty pipe with no writer, or the first error.
 */
static long vmsplice_read(fd_entry_t *e, uintptr_t uiov, int iovcnt, uint32_t wanted, int nonblock)
{
    uint8_t chunk[VMSPLICE_CHUNK];
    struct kernel_iovec iov;
    long total = 0;
    int i;

    for (i = 0; i < iovcnt && (uint32_t)total < wanted; i++) {
        uintptr_t done = 0;

        if (iov_fetch(&iov, uiov, (uint32_t)i) != 0) {
            return total > 0 ? total : -EFAULT;
        }
        if (iov.iov_len > wanted - (uint32_t)total) {
            iov.iov_len = wanted - (uint32_t)total;
        }
        while (done < iov.iov_len) {
            uint32_t want = iov.iov_len - done > VMSPLICE_CHUNK ? VMSPLICE_CHUNK
                                                                : (uint32_t)(iov.iov_len - done);
            int32_t got = pipe_splice_peek(e, chunk, want, nonblock || total > 0);

            if (got <= 0) {
                return total > 0 ? total : got;
            }
            if (copy_to_user((void __user *)(iov.iov_base + done), chunk, (uint32_t)got) != 0) {
                pipe_splice_consume(e, 0);
                return total > 0 ? total : -EFAULT;
            }
            pipe_splice_consume(e, (uint32_t)got);
            done += (uint32_t)got;
            total += got;
        }
    }
    return total;
}

/**
 * Copy the `iovcnt` buffers of the caller's vector at `uiov` into the pipe
 * of the write end `e`, in order, for vmsplice (`pipe_vmsplice_write`),
 * waiting for room before the first byte unless `nonblock` and never after
 * it, as Linux's `vmsplice_to_pipe` waits once and takes what fits. A short
 * write ends the call, and so do `wanted` bytes, the vector's total cut at
 * MAX_RW_COUNT. Returns the bytes copied, or the first error when none were.
 */
static long vmsplice_write(fd_entry_t *e, uintptr_t uiov, int iovcnt, uint32_t wanted, int nonblock)
{
    struct kernel_iovec iov;
    long total = 0;
    int i;

    for (i = 0; i < iovcnt && (uint32_t)total < wanted; i++) {
        int32_t r;

        if (iov_fetch(&iov, uiov, (uint32_t)i) != 0) {
            return total > 0 ? total : -EFAULT;
        }
        if (iov.iov_len > wanted - (uint32_t)total) {
            iov.iov_len = wanted - (uint32_t)total;
        }
        if (iov.iov_len == 0) {
            continue;
        }
        r = pipe_vmsplice_write(e, (const char __user *)iov.iov_base, (uint32_t)iov.iov_len,
                                nonblock || total > 0);
        if (r < 0) {
            return total > 0 ? total : r;
        }
        total += r;
        if ((uint32_t)r < iov.iov_len) {
            break;
        }
    }
    return total;
}

/**
 * vmsplice(2): the descriptor of a pipe, a vector of the caller's buffers,
 * its count and the flags. Into a write end it copies the buffers into the
 * pipe, and from a read end the pipe into the buffers; a descriptor open
 * both ways writes, as Linux's does. Linux gives the pipe the caller's pages
 * where it can; this kernel copies the bytes, which is the same for a caller
 * that does not change a buffer after a SPLICE_F_GIFT, and refuses a source
 * page that Linux's get_user_pages refuses, such as `[vvar]` or an untouched
 * page of a mapping without PROT_READ, with -EFAULT. The import brings no
 * source page in, as Linux's import_iovec brings none, so that the pipe
 * judges each page before its own fault makes it present (`pipe_put`).
 * The pipe end waits unless SPLICE_F_NONBLOCK, whatever its description's
 * O_NONBLOCK, as Linux's vmsplice passes the caller's flags alone, a write
 * end only before its first byte, so that the call returns what fitted in
 * the pipe, as Linux's does. Returns the bytes
 * moved or a negative errno, in Linux's order: -EINVAL for an unknown flag,
 * -EBADF for a descriptor not open, -EINVAL for a count past IOV_MAX_LOCAL
 * or a buffer of a negative length (`iov_import`, which cuts the total at
 * MAX_RW_COUNT), -EFAULT for a vector or a buffer the caller cannot reach,
 * 0 for buffers of no bytes, -EBADF for a descriptor that is no pipe, or
 * the pipe's error.
 */
long sys_vmsplice(isr_params_t *params)
{
    uintptr_t uiov = SC_ARG(params, 1);
    unsigned long cnt = SC_ARG(params, 2);
    uint32_t flags = (uint32_t)SC_ARG(params, 3);
    fd_entry_t *e;
    int write, nonblock;
    long wanted;

    if (flags & ~SPLICE_F_ALL) {
        return -EINVAL;
    }
    if (!current_proc) {
        return -ESRCH;
    }
    e = copy_fd((int)SC_ARG(params, 0));
    if (!e || !(e->flags & (FD_FLAG_READ | FD_FLAG_WRITE))) {
        return -EBADF;
    }
    write = (e->flags & FD_FLAG_WRITE) != 0;
    if (cnt > IOV_MAX_LOCAL) {
        return -EINVAL;
    }
    wanted = iov_import(NULL, uiov, (int)cnt, write ? -1 : 1);
    if (wanted <= 0) {
        return wanted;
    }
    if (!pipe_is(e)) {
        return -EBADF;
    }
    nonblock = (flags & SPLICE_F_NONBLOCK) != 0;
    return write ? vmsplice_write(e, uiov, (int)cnt, (uint32_t)wanted, nonblock)
                 : vmsplice_read(e, uiov, (int)cnt, (uint32_t)wanted, nonblock);
}

/**
 * The body of sendfile(2) between the descriptors `in` and `out`, NULL for one
 * not open: copy up to `count` bytes of the regular file `in` to `out`
 * (`copy_from_file`), from the offset at the user's `uoff`, which moves past
 * what was sent while the description's stays, or from and past the
 * description's offset when `uoff` is 0. With `narrow` the offset is i386's
 * 32-bit one, and the copy stops at the largest it holds.
 *
 * A pipe takes what fits in it, waited for unless either description has
 * O_NONBLOCK; any other output is written as write(2) writes it, a socket
 * among them. Returns the bytes sent, or a negative errno in Linux's order:
 * -EBADF for an input not open for reading, -ESPIPE for an offset given for
 * a pipe, -EINVAL for an input that is not a regular file or an offset below
 * 0, -EFAULT, -EBADF for an output not open for writing, -EINVAL for one
 * with O_APPEND, -EOVERFLOW for a 32-bit offset at its limit, or the error
 * of the first read or write.
 */
static long sendfile_run(fd_entry_t *in, fd_entry_t *out, uintptr_t uoff, uint32_t count,
                         int narrow)
{
    uint64_t limit = narrow ? COPY_POS_MAX32 : COPY_POS_MAX;
    uint64_t pos;
    int32_t rc;
    char *buf;

    if (!in || !(in->flags & FD_FLAG_READ)) {
        return -EBADF;
    }
    if (uoff && pipe_is(in)) {
        return -ESPIPE;
    }
    if (copy_regular(in) != 0) {
        return -EINVAL;
    }
    if (uoff) {
        rc = copy_off_get(uoff, narrow, &pos);
        if (rc != 0) {
            return rc;
        }
    } else {
        pos = copy_pos_now(in);
    }
    if (!out || !(out->flags & FD_FLAG_WRITE)) {
        return -EBADF;
    }
    if (!pipe_is(out) && out->ofd && (out->ofd->status_flags & OFD_APPEND)) {
        return -EINVAL;
    }
    if (pos + count > limit) {
        if (pos >= limit) {
            return -EOVERFLOW;
        }
        count = (uint32_t)(limit - pos);
    }
    if (count == 0) {
        return 0;
    }
    buf = copy_buf_get();
    if (!buf) {
        return -ENOMEM;
    }
    rc = copy_from_file(in, &pos, out, NULL, count,
                        copy_nonblock(in) || (pipe_is(out) && copy_nonblock(out)), buf);
    copy_buf_put(buf);
    if (rc > 0 && copy_pos_done(in, uoff, narrow, pos) != 0) {
        return -EFAULT;
    }
    return rc;
}

/** `sendfile_run` between the caller's descriptors `in_fd` and `out_fd`, under
 * the big lock where a read of the one or a write of the other takes it
 * (`copy_lock`). */
static long do_sendfile(int out_fd, int in_fd, uintptr_t uoff, uint32_t count, int narrow)
{
    fd_entry_t *in, *out;
    int big;
    long rc;

    if (!current_proc) {
        return -ESRCH;
    }
    in = copy_fd(in_fd);
    out = copy_fd(out_fd);
    big = copy_lock(in, out);
    rc = sendfile_run(in, out, uoff, count, narrow);
    file_ops_unlock(big);
    return rc;
}

/** sendfile(2) with a 64-bit offset: x86-64's sendfile and i386's
 * sendfile64, with the output descriptor, the input descriptor, the offset's
 * address and the count (`do_sendfile`). */
long sys_sendfile(isr_params_t *params)
{
    return do_sendfile((int)SC_ARG(params, 0), (int)SC_ARG(params, 1), SC_ARG(params, 2),
                       USER_RW_LEN(SC_ARG(params, 3)), 0);
}

/** i386's sendfile, whose offset is a 32-bit off_t (`do_sendfile`). */
long sys_sendfile32(isr_params_t *params)
{
    return do_sendfile((int)SC_ARG(params, 0), (int)SC_ARG(params, 1), SC_ARG(params, 2),
                       USER_RW_LEN(SC_ARG(params, 3)), 1);
}

/**
 * Whether the descriptors `a` and `b`, each open on a file of a mounted
 * type, reach one file: the key their locks are found by (`fd_lock_key`),
 * which names a file by the mount whose file system it is on, so that two
 * bind views of one file, whose mounts differ, are one file.
 */
static int copy_same_file(const fd_entry_t *a, const fd_entry_t *b)
{
    struct lock_key ka, kb;

    fd_lock_key(a, &ka);
    fd_lock_key(b, &kb);
    return ka.mnt == kb.mnt && ka.ino == kb.ino;
}

/**
 * copy_file_range(2): copy up to the length in argument 4 from the regular
 * file open on the descriptor in argument 0 to the one in argument 2, with
 * the offsets at the user's addresses in arguments 1 and 3, each moving
 * past what was copied, or the descriptions' offsets where an address is 0,
 * and the flags in argument 5, which must be 0. There is no file system
 * here that shares extents, so every copy is the generic one, through the
 * read and write paths (`copy_from_file`), between any two mounts, as Linux
 * falls back to for a file system without its own. The length is cut at
 * the end of the input.
 *
 * Returns the bytes copied, 0 at or past the end of the input, or a negative
 * errno in Linux's order: -EINVAL for a flag, -EBADF for a descriptor not
 * open, -EISDIR for a directory, -EINVAL for anything else not a regular
 * file, -EBADF for an input not open for reading or an output not open for
 * writing or with O_APPEND, -EFAULT, -EINVAL for an offset below 0,
 * -EOVERFLOW for a range past the largest offset, -EINVAL for ranges of one
 * file that overlap, or the error of the first read or write.
 */
long sys_copy_file_range(isr_params_t *params)
{
    uintptr_t uoff_in = SC_ARG(params, 1);
    uintptr_t uoff_out = SC_ARG(params, 3);
    uint32_t len = USER_RW_LEN(SC_ARG(params, 4));
    struct vfs_stat st;
    fd_entry_t *in, *out;
    uint64_t pos_in, pos_out;
    int32_t rc;
    char *buf;

    if (SC_ARG(params, 5) != 0) {
        return -EINVAL;
    }
    if (!current_proc) {
        return -ESRCH;
    }
    in = copy_fd((int)SC_ARG(params, 0));
    out = copy_fd((int)SC_ARG(params, 2));
    if (!in || !out) {
        return -EBADF;
    }
    rc = copy_regular(in);
    if (rc == 0) {
        rc = copy_regular(out);
    }
    if (rc != 0) {
        return rc;
    }
    if (!(in->flags & FD_FLAG_READ) || !(out->flags & FD_FLAG_WRITE) ||
        (out->ofd->status_flags & OFD_APPEND)) {
        return -EBADF;
    }
    pos_in = copy_pos_now(in);
    pos_out = copy_pos_now(out);
    rc = uoff_in ? copy_off_get(uoff_in, 0, &pos_in) : 0;
    if (rc == 0 && uoff_out) {
        rc = copy_off_get(uoff_out, 0, &pos_out);
    }
    if (rc != 0) {
        return rc;
    }
    if (pos_in + len > COPY_POS_MAX || pos_out + len > COPY_POS_MAX) {
        return -EOVERFLOW;
    }
    rc = vfs_getattr(in->ofd->vmnt, in->ofd->vnode, &st);
    if (rc != 0) {
        return rc;
    }
    if (pos_in >= st.size) {
        len = 0;
    } else if (len > st.size - pos_in) {
        len = (uint32_t)(st.size - pos_in);
    }
    if (copy_same_file(in, out) && pos_out < pos_in + len && pos_in < pos_out + len) {
        return -EINVAL;
    }
    if (len == 0) {
        return 0;
    }
    buf = copy_buf_get();
    if (!buf) {
        return -ENOMEM;
    }
    rc = copy_from_file(in, &pos_in, out, &pos_out, len, 0, buf);
    copy_buf_put(buf);
    if (rc > 0 && (copy_pos_done(in, uoff_in, 0, pos_in) != 0 ||
                   copy_pos_done(out, uoff_out, 0, pos_out) != 0)) {
        return -EFAULT;
    }
    return rc;
}

/* fallocate's modes, of which one at most is given, and its one flag. */
#define FALLOC_FL_KEEP_SIZE      0x01u
#define FALLOC_FL_PUNCH_HOLE     0x02u
#define FALLOC_FL_COLLAPSE_RANGE 0x08u
#define FALLOC_FL_ZERO_RANGE     0x10u
#define FALLOC_FL_INSERT_RANGE   0x20u
#define FALLOC_FL_UNSHARE_RANGE  0x40u
#define FALLOC_FL_WRITE_ZEROES   0x80u
#define FALLOC_FL_MODE_MASK                                                   \
    (FALLOC_FL_PUNCH_HOLE | FALLOC_FL_COLLAPSE_RANGE | FALLOC_FL_ZERO_RANGE | \
     FALLOC_FL_INSERT_RANGE | FALLOC_FL_UNSHARE_RANGE | FALLOC_FL_WRITE_ZEROES)

/** Whether Linux takes fallocate mode `mode` (vfs_fallocate), 1 or 0: one
 * mode at most, a hole punched with the size kept, and a range collapsed,
 * inserted or zeroed by writes without it. The caller answers 0 with
 * -EOPNOTSUPP. */
static int32_t fallocate_mode_ok(uint32_t mode)
{
    uint32_t kind = mode & FALLOC_FL_MODE_MASK;

    if (mode & ~(FALLOC_FL_MODE_MASK | FALLOC_FL_KEEP_SIZE)) {
        return 0;
    }
    if (kind == 0 || kind == FALLOC_FL_UNSHARE_RANGE || kind == FALLOC_FL_ZERO_RANGE) {
        return 1;
    }
    if (kind == FALLOC_FL_PUNCH_HOLE) {
        return (mode & FALLOC_FL_KEEP_SIZE) != 0;
    }
    if (kind == FALLOC_FL_COLLAPSE_RANGE || kind == FALLOC_FL_INSERT_RANGE ||
        kind == FALLOC_FL_WRITE_ZEROES) {
        return (mode & FALLOC_FL_KEEP_SIZE) == 0;
    }
    return 0;
}

/** The file type, as st_mode has it, of what `entry` is open on, for
 * fallocate: a file or a /proc file is regular, a directory of a file
 * system or of /dev, /proc or /sys a directory, a pipe a FIFO, a device as
 * devfs gives its mode, and anything else, a socket or a terminal among
 * them, no file at all (0). */
static uint32_t fallocate_type(fd_entry_t *entry)
{
    if (entry->type == FD_TYPE_FILE || entry->type == FD_TYPE_PROC) {
        return S_IFREG;
    }
    if (entry->type == FD_TYPE_DIR || entry->type == FD_TYPE_SYNTH_DIR) {
        return S_IFDIR;
    }
    if (entry->type == FD_TYPE_PIPE) {
        return S_IFIFO;
    }
    if (entry->type == FD_TYPE_DEVICE) {
        return devfs_fd_mode(entry) & S_IFMT;
    }
    return 0;
}

/**
 * The body of fallocate(2), which `ksys_fallocate` locks: 0 or a negative
 * errno, by Linux's vfs_fallocate's checks in its order and then the
 * type's operation under the description's lock and the file's
 * (`file_lock`). The type checks RLIMIT_FSIZE itself (`vfs_newsize_ok`)
 * once it has taken the mode, as Linux's shmem_fallocate does
 * (mm/shmem.c:3459-3498 in 6.12), so that a mode or a type that takes no
 * allocation is -EOPNOTSUPP with no SIGXFSZ. The file's lock is held from
 * before `vfs_fallocate` asks whether a loop device stands on the file to
 * the end of the change, since an attachment publishes itself under that
 * lock (`loop_attach`): a check made before it could pass a file attached
 * while the change waited for the lock.
 */
static long fallocate_fd(int fd, uint32_t mode, uint64_t offset, uint64_t len)
{
    fd_entry_t *entry;
    struct vfs_ref file;
    uint32_t type;
    int32_t rc;
    int own;

    if (!current_proc) {
        return -ESRCH;
    }
    entry = fd_get(current_proc->fds, fd);
    if (!entry || (entry->flags & FD_FLAG_PATH)) {
        return -EBADF;
    }
    if ((offset >> 63) != 0 || len == 0 || (len >> 63) != 0) {
        return -EINVAL;
    }
    if (!fallocate_mode_ok(mode)) {
        return -EOPNOTSUPP;
    }
    if (!(entry->flags & FD_FLAG_WRITE)) {
        return -EBADF;
    }
    type = fallocate_type(entry);
    if (type == S_IFIFO) {
        return -ESPIPE;
    }
    if (type == S_IFDIR) {
        return -EISDIR;
    }
    if (type != S_IFREG && type != S_IFBLK) {
        return -ENODEV;
    }
    if (((offset + len) >> 63) != 0) {
        return -EFBIG;
    }
    if (type != S_IFREG || entry->type != FD_TYPE_FILE || !entry->ofd || !entry->ofd->vmnt) {
        return -EOPNOTSUPP;
    }
    fd_ofd_lock(entry->ofd);
    own = file_lock(entry->ofd, &file);
    rc = vfs_fallocate(entry->ofd->vmnt, entry->ofd->fhandle, mode, offset, len);
    file_unlock(&file, own);
    fd_ofd_unlock(entry->ofd);
    return rc;
}

/** fallocate(2) under the big lock unless the descriptor names a file
 * `file_vfs_writes_unlocked` admits, whose type then runs it under the
 * file's lock (`fd_change_lock`). Returns as `fallocate_fd` does. */
long ksys_fallocate(int fd, uint32_t mode, uint64_t offset, uint64_t len)
{
    int big = fd_change_lock(fd);
    long rc = fallocate_fd(fd, mode, offset, len);

    big_give(big);
    return rc;
}

/**
 * fallocate(2) as a 64-bit architecture has it: the descriptor, the mode,
 * the offset and the length, one register each. i386's, which splits the
 * offset and the length, is in arch/i686/sys_ia32.c.
 */
long sys_fallocate(isr_params_t *params)
{
    return ksys_fallocate((int)SC_ARG(params, 0), (uint32_t)SC_ARG(params, 1),
                          (uint64_t)SC_ARG(params, 2), (uint64_t)SC_ARG(params, 3));
}

/**
 * Open the file `node` of `mnt`, made with one hold for the caller, for
 * reading and writing on a new descriptor of the current process,
 * close-on-exec when `cloexec`: the descriptor, or a negative errno with the
 * hold put back.
 */
static long memfd_open(struct vfs_mount *mnt, void *node, int cloexec)
{
    struct vfs_stat st;
    fd_entry_t *e;
    int fd = fd_alloc(current_proc->fds);

    if (fd < 0 || vfs_open_node(mnt, node, 2, &fd_slot(current_proc->fds, fd)->ofd->fhandle) != 0) {
        if (fd >= 0) {
            fd_free(current_proc->fds, fd);
        }
        mnt->type->ops->put(mnt, node);
        return fd < 0 ? fd : -ENOMEM;
    }
    e = fd_slot(current_proc->fds, fd);
    e->type = FD_TYPE_FILE;
    e->node = NULL;
    e->flags = FD_FLAG_READ | FD_FLAG_WRITE | (cloexec ? FD_FLAG_CLOEXEC : 0u);
    e->ofd->vmnt = mnt;
    vfs_wb_err_sample(mnt, &e->ofd->wb_seen, &e->ofd->sb_seen);
    e->ofd->vnode = node;
    e->ofd->ino = vfs_getattr(mnt, node, &st) == 0 ? st.ino : 0;
    e->ofd->ino_seen = vfs_ino_err_sample(mnt, e->ofd->ino);
    vfs_desc_open(mnt);
    fd_install(current_proc->fds, fd);
    return fd;
}

/* The longest memfd name: Linux's NAME_MAX less the "memfd:" of its link. */
#define MFD_NAME_MAX 249

/**
 * memfd_create(2) takes name and flags.
 *
 * A file in memory that no path names, on the tmpfs `vfs_memfd_mount` has,
 * open for reading and writing on a new descriptor: mode 0777 and the
 * caller's owner, 0666 with MFD_NOEXEC_SEAL; sealed against sealing unless
 * MFD_ALLOW_SEALING or MFD_NOEXEC_SEAL, and sealed against a change of its
 * execute bits with MFD_NOEXEC_SEAL; close-on-exec with MFD_CLOEXEC. It goes
 * with its descriptions' last close, and /proc/PID/fd names it
 * "/memfd:NAME (deleted)". Returns the descriptor or a negative errno: a
 * name longer than 249 bytes, MFD_HUGETLB or another unknown flag, and
 * MFD_NOEXEC_SEAL with MFD_EXEC are EINVAL; a name the caller cannot reach
 * is EFAULT, a full descriptor table EMFILE, and the rest ENOMEM or
 * `tmpfs_memfd`'s.
 */
long sys_memfd_create(isr_params_t *params)
{
    uint32_t flags = (uint32_t)SC_ARG(params, 1);
    struct vfs_mount *mnt = vfs_memfd_mount();
    uint32_t mode = 0777u, seals = TMPFS_SEAL_SEAL;
    char name[MFD_NAME_MAX + 2];
    void *node;
    int32_t rc;

    if (!current_proc) {
        return -ESRCH;
    }
    if ((flags & ~(MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL | MFD_EXEC)) ||
        ((flags & MFD_NOEXEC_SEAL) && (flags & MFD_EXEC))) {
        return -EINVAL;
    }
    rc = strncpy_from_user(name, (const char __user *)SC_ARG(params, 0), sizeof(name));
    if (rc > MFD_NAME_MAX || rc == -ENAMETOOLONG) {
        return -EINVAL;
    }
    if (rc < 0) {
        return rc;
    }
    if (flags & MFD_NOEXEC_SEAL) {
        mode = 0666u;
        seals = TMPFS_SEAL_EXEC;
    } else if (flags & MFD_ALLOW_SEALING) {
        seals = 0;
    }
    if (!fd_can_alloc(current_proc->fds)) {
        return -EMFILE;
    }
    rc = tmpfs_memfd(mnt, name, mode, seals, &node);
    if (rc != 0) {
        return rc;
    }
    return memfd_open(mnt, node, (flags & MFD_CLOEXEC) != 0);
}

/* memfd_secret's one flag, O_CLOEXEC. */
#define SECRET_CLOEXEC 0x80000u

/**
 * memfd_secret(2) takes flags.
 *
 * A file in memory whose pages only its shared mappings reach, on the tmpfs
 * `vfs_memfd_mount` has (`tmpfs_secret_file`), open for reading and writing
 * on a new descriptor, close-on-exec with O_CLOEXEC; /proc/PID/fd names it
 * "/secretmem (deleted)". Linux takes its pages out of the kernel's own
 * mapping of memory; here the kernel's mapping keeps them, and only the
 * paths that reach a page through another process or a device are refused.
 * Returns the descriptor or a negative errno: another flag is EINVAL, a full
 * descriptor table EMFILE, and the rest ENOMEM.
 */
long sys_memfd_secret(isr_params_t *params)
{
    uint32_t flags = (uint32_t)SC_ARG(params, 0);
    struct vfs_mount *mnt = vfs_memfd_mount();
    void *node;
    int32_t rc;

    if (!current_proc) {
        return -ESRCH;
    }
    if (flags & ~SECRET_CLOEXEC) {
        return -EINVAL;
    }
    if (!mnt) {
        return -ENOMEM;
    }
    if (!fd_can_alloc(current_proc->fds)) {
        return -EMFILE;
    }
    rc = tmpfs_secret_file(mnt, &node);
    if (rc != 0) {
        return rc;
    }
    return memfd_open(mnt, node, (flags & SECRET_CLOEXEC) != 0);
}

/**
 * Whether the caller may count the cached pages of what `e` is open on, as
 * Linux's can_do_cachestat has it since a fix that 6.12's stable kernels
 * carry: the descriptor is open for writing, or the caller owns the file
 * by its file-system user id or has privilege over files, as Linux's
 * inode_owner_or_capable judges, or may write it by its mode, as Linux's
 * file_permission judges, which a read-only file system refuses and a
 * mount read-only alone does not.
 */
static int cachestat_allowed(fd_entry_t *e)
{
    struct vfs_mount *m = fd_mount(e);
    struct kstat st;
    int32_t rc;

    if (e->flags & FD_FLAG_WRITE) {
        return 1;
    }
    if (fstat_fill(e, &st) != 0) {
        return 0;
    }
    if ((uint32_t)st.st_uid == current_fsuid() || proc_capable(current_proc, CAP_FOWNER)) {
        return 1;
    }
    rc = access_fd(e, W_OK, AT_EACCESS, 0);
    return rc == 0 || (rc == -EROFS && m && !vfs_sb_rdonly(m) && !halted_root_mount(m));
}

/**
 * cachestat(2) takes fd, a range, a record and flags.
 *
 * The counts of the pages of the file `fd` is open on, in the range of
 * Linux's struct cachestat_range, an offset and a length in bytes, a length
 * of 0 reaching to the end, that are in memory and dirty there
 * (`vfs_cachestat`), copied out as Linux's struct cachestat; the layouts are
 * the same for an i386 program. What is not a file of a mounted file system
 * counts no page. Returns 0 or a negative errno, in Linux 6.12's order: a
 * descriptor that is not open, or is an O_PATH one, is EBADF; a range that
 * cannot be read EFAULT; a caller `cachestat_allowed` refuses EPERM; flags
 * not 0 EINVAL; a record that cannot be written EFAULT.
 */
long sys_cachestat(isr_params_t *params)
{
    fd_entry_t *e;
    uint64_t range[2], first, last;
    struct vfs_cachestat cs;

    if (!current_proc) {
        return -ESRCH;
    }
    e = fd_get(current_proc->fds, (int)SC_ARG(params, 0));
    if (!e || (e->flags & FD_FLAG_PATH)) {
        return -EBADF;
    }
    if (copy_from_user(range, (const void __user *)SC_ARG(params, 1), sizeof(range)) != 0) {
        return -EFAULT;
    }
    if (!cachestat_allowed(e)) {
        return -EPERM;
    }
    if ((uint32_t)SC_ARG(params, 3) != 0) {
        return -EINVAL;
    }
    first = range[0] >> 12;
    last = range[1] == 0 ? ~(uint64_t)0 : (range[0] + range[1] - 1u) >> 12;
    k_memset(&cs, 0, sizeof(cs));
    if ((e->type == FD_TYPE_FILE || e->type == FD_TYPE_DIR) && e->ofd && e->ofd->vmnt &&
        e->ofd->vnode) {
        fd_ofd_lock(e->ofd);
        vfs_cachestat(e->ofd->vmnt, e->ofd->vnode, first, last, &cs);
        fd_ofd_unlock(e->ofd);
    }
    return copy_to_user((void __user *)SC_ARG(params, 2), &cs, sizeof(cs)) != 0 ? -EFAULT : 0;
}

/* flock(2)'s obsolete mandatory-lock bit, which Linux accepts and ignores. */
#define LOCK_MAND 32

/**
 * flock(2) takes fd and operation.
 *
 * LOCK_SH, LOCK_EX or LOCK_UN, with LOCK_NB for no wait, over the whole of
 * what `fd` is open on, owned by the open file description, as
 * lock.Readme.md describes: a dup or a fork shares it, and the last close of
 * the description lets it go. A lock of the other kind the description holds
 * is let go first, so a conversion is not atomic, as on Linux. LOCK_MAND is
 * accepted and ignored, as Linux does. Returns 0; EINVAL for another
 * operation; EBADF for a descriptor that is not open, is an O_PATH one, or
 * is not open for reading or writing when it asks for a lock; EWOULDBLOCK
 * when LOCK_NB meets a conflict; EINTR when a signal ends the wait; or
 * ENOLCK.
 *
 * The call runs without the big lock, as Linux's flock takes none: the
 * locks have their own (lock.c), and the big lock is taken only for a file
 * keyed by its node (`fd_locks_by_node`).
 */
long sys_flock(isr_params_t *params)
{
    int op = (int)SC_ARG(params, 1);
    int kind = op & ~LOCK_NB;
    fd_entry_t *e;
    struct lock_key key;
    int32_t rc;

    if (op & LOCK_MAND) {
        return 0;
    }
    if (kind != LOCK_SH && kind != LOCK_EX && kind != LOCK_UN) {
        return -EINVAL;
    }
    if (!current_proc) {
        return -ESRCH;
    }
    e = fd_get(current_proc->fds, (int)SC_ARG(params, 0));
    if (!e || !e->ofd || (e->flags & FD_FLAG_PATH) ||
        (kind != LOCK_UN && !(e->flags & (FD_FLAG_READ | FD_FLAG_WRITE)))) {
        return -EBADF;
    }
    if (!fd_locks_by_node(e)) {
        fd_lock_key(e, &key);
        return lock_flock(&key, e->ofd, op);
    }
    bkl_enter();
    fd_lock_key(e, &key);
    rc = lock_flock(&key, e->ofd, op);
    bkl_exit();
    return rc;
}

/** Whether the description of the held descriptor `entry` may have
 * O_DIRECT, as open(2) gives it: a file or a directory of a mount whose
 * type takes it (`open_direct_refused`), or a block device; or an end of a
 * pipe or a FIFO, whose O_DIRECT is packet mode (ipc/pipe.c), as Linux's
 * setfl lets one have it (fs/fcntl.c:61-65 in 6.18). The stat of a device
 * takes the big lock. */
static int fcntl_direct_ok(fd_entry_t *entry)
{
    struct kstat kst;
    int big, ok;

    if (pipe_is(entry)) {
        return 1;
    }
    if (entry->ofd->vmnt && (entry->type == FD_TYPE_FILE || entry->type == FD_TYPE_DIR)) {
        return !open_direct_refused(entry->ofd->vmnt,
                                    entry->type == FD_TYPE_DIR ? S_IFDIR : S_IFREG, O_DIRECT);
    }
    if (entry->type != FD_TYPE_DEVICE) {
        return 0;
    }
    big = !bkl_held();
    if (big) {
        bkl_enter();
    }
    ok = fstat_getattr(entry, &kst) == 0 && (kst.st_mode & S_IFMT) == S_IFBLK;
    if (big) {
        bkl_exit();
    }
    return ok;
}

/** F_SETFL on the held descriptor `entry`: set the O_APPEND, O_NONBLOCK and
 * O_DIRECT bits of `arg` on its description, in one atomic step
 * (`fd_ofd_status_set`). 0, -EPERM for a change of O_APPEND on an
 * append-only file, which Linux's setfl refuses either way, or -EINVAL for
 * a change of O_DIRECT on a file that cannot have it (`fcntl_direct_ok`),
 * as Linux's setfl answers after that. */
static long fcntl_setfl(fd_entry_t *entry, uintptr_t arg)
{
    const uint32_t bits = OFD_APPEND | OFD_NONBLOCK | OFD_DIRECT;

    if (!entry->ofd) {
        return 0;
    }
    if (((arg ^ entry->ofd->status_flags) & OFD_APPEND) && ofd_append_only(entry->ofd)) {
        return -EPERM;
    }
    if (((arg ^ entry->ofd->status_flags) & OFD_DIRECT) && !fcntl_direct_ok(entry)) {
        return -EINVAL;
    }
    fd_ofd_status_set(entry->ofd, bits, (uint32_t)arg & bits);
    return 0;
}

/* fcntl's commands besides the record locks' and the seals'. */
enum {
    F_DUPFD = 0,
    F_GETFD = 1,
    F_SETFD = 2,
    F_GETFL = 3,
    F_SETFL = 4,
    F_DUPFD_CLOEXEC = 1030,
    F_SETPIPE_SZ = 1031,
    F_GETPIPE_SZ = 1032
};

/**
 * Whether fcntl's command `cmd` on the held descriptor `entry` needs the big
 * lock, which every command Linux's do_fcntl runs without one
 * (fs/fcntl.c:446-528) does not: F_GETFD and F_GETFL read a word, F_SETFD
 * changes the descriptor under the table's lock (`fd_set_flags`), as
 * Linux's set_close_on_exec under `file_lock` (fs/file.c:1183-1194), F_SETFL
 * changes the description in one atomic step, F_DUPFD and F_DUPFD_CLOEXEC
 * take a slot and publish it under the table's lock with a reference on the
 * description, the record locks have their own (`fcntl_lock`), and
 * F_GETPIPE_SZ reads a word; the seals are a file's own, under its locks
 * (`fcntl_seals`). The big lock is still taken for F_SETFL on a file whose
 * attributes need it, which `ofd_append_only` reads, for a duplicate of a file
 * of the KRFFS root, whose holders it counts, and for F_SETPIPE_SZ, which
 * charges what it guards.
 */
static int fcntl_big(const fd_entry_t *entry, int cmd)
{
    switch (cmd) {
    case F_SETFL:
        return entry->ofd && entry->ofd->vmnt && !file_vfs_unlocked(entry);
    case F_DUPFD:
    case F_DUPFD_CLOEXEC:
        return dup_big(entry);
    case F_SETPIPE_SZ:
        return 1;
    default:
        return 0;
    }
}

static long fcntl_cmd(fd_entry_t *entry, int cmd, uintptr_t arg);

/**
 * fcntl64(2) on i386 and fcntl(2) on x86-64: the descriptor, the command
 * and its argument. Returns what the command gives or a negative errno:
 * -EBADF for a descriptor that is not open, -EINVAL for a command it does
 * not take.
 *
 * F_GETFD and F_SETFD read and set the close-on-exec bit, which belongs to the
 * descriptor. F_GETFL reports the access mode, 0, 1 or 2 for O_RDONLY, O_WRONLY
 * and O_RDWR, with O_APPEND, O_NONBLOCK, O_SYNC and O_DSYNC, O_PATH for an
 * O_PATH descriptor, O_DIRECT and O_EXCL for a pidfd of a thread. F_SETFL
 * sets O_APPEND, O_NONBLOCK and O_DIRECT, which belong to the open file
 * description a dup or a fork shares, and ignores the other bits, the
 * access mode, O_CLOEXEC and the sync flags among them, as POSIX allows and
 * Linux's setfl does; it is -EPERM when it would change O_APPEND of an
 * append-only file, as Linux's setfl refuses either way, and -EINVAL when
 * it would change O_DIRECT of a file that cannot have it.
 *
 * F_DUPFD and F_DUPFD_CLOEXEC duplicate onto the lowest free descriptor at
 * or above `arg`, as POSIX requires. The description the allocation gave
 * the new slot is dropped, and the duplicate shares the source's, and so
 * the offset, with a reference to it and to a socket; it is close-on-exec
 * only with F_DUPFD_CLOEXEC. An `arg` at or past the descriptor limit is
 * -EINVAL, since the table grows to the limit and no further; no free slot
 * at or above it is -EMFILE, and no room in the heap -ENOMEM. The
 * allocation may move the table's entries, so the source is looked up again
 * after it.
 *
 * The record locks are `fcntl_lock`'s and the seals `fcntl_seals`'s.
 * F_GETPIPE_SZ gives a pipe's capacity, which bash asks before it writes a
 * here-document into a pipe it reads itself, and F_SETPIPE_SZ sets it
 * (`pipe_set_size`), as GNU cat asks before it splices; both are -EBADF
 * for anything else. An O_PATH descriptor takes the commands Linux lets it
 * take, the two duplications, F_GETFD, F_SETFD and F_GETFL, and is -EBADF to
 * the rest.
 *
 * The call runs without the big lock, and takes it only for the commands
 * and descriptors `fcntl_big` names.
 */
long sys_fcntl64(isr_params_t *params)
{
    int fd = (int)SC_ARG(params, 0);
    int cmd = (int)SC_ARG(params, 1);
    uintptr_t arg = SC_ARG(params, 2);
    fd_entry_t *entry;
    long rc;

    if (!current_proc) {
        return -ESRCH;
    }
    entry = fd_get(current_proc->fds, fd);
    if (!entry) {
        return -EBADF;
    }
    if ((entry->flags & FD_FLAG_PATH) && cmd != F_DUPFD && cmd != F_DUPFD_CLOEXEC &&
        cmd != F_GETFD && cmd != F_SETFD && cmd != F_GETFL) {
        return -EBADF;
    }
    if (bkl_held() || !fcntl_big(entry, cmd)) {
        return fcntl_cmd(entry, cmd, arg);
    }
    bkl_enter();
    rc = fcntl_cmd(entry, cmd, arg);
    bkl_exit();
    return rc;
}

/**
 * fcntl's command `cmd` with its argument `arg` on the held descriptor
 * `entry`, which `sys_fcntl64` checked, as that function describes it.
 */
static long fcntl_cmd(fd_entry_t *entry, int cmd, uintptr_t arg)
{
    switch (cmd) {
    case F_GETFD:
        return (entry->flags & FD_FLAG_CLOEXEC) ? 1 : 0; /* 1 == FD_CLOEXEC */
    case F_SETFD:
        fd_set_flags(current_proc->fds, entry, FD_FLAG_CLOEXEC, (arg & 1) ? FD_FLAG_CLOEXEC : 0u);
        return 0;
    case F_GETFL: {
        int fl = fd_access_mode(entry);
        if (entry->ofd) {
            fl |= (int)(entry->ofd->status_flags &
                        (OFD_EXCL | OFD_APPEND | OFD_NONBLOCK | OFD_SYNC | OFD_DIRECT));
        }
        if (entry->flags & FD_FLAG_PATH) {
            fl |= O_PATH;
        }
        return fl;
    }
    case F_SETFL:
        return fcntl_setfl(entry, arg);
    case F_DUPFD:
    case F_DUPFD_CLOEXEC: {
        int newfd;

        if (arg >= (uintptr_t)fd_limit(current_proc->fds)) {
            return -EINVAL;
        }
        newfd = fd_alloc_from(current_proc->fds, (int)arg);
        if (newfd < 0) {
            return newfd;
        }
        dup_fill(fd_slot(current_proc->fds, newfd), entry, cmd == F_DUPFD_CLOEXEC);
        fd_install(current_proc->fds, newfd);
        return newfd;
    }
    case F_GETLK:
    case F_SETLK:
    case F_SETLKW:
    case F_GETLK64:
    case F_SETLK64:
    case F_SETLKW64:
    case F_OFD_GETLK:
    case F_OFD_SETLK:
    case F_OFD_SETLKW:
        return fcntl_lock(entry, cmd, arg);
    case F_ADD_SEALS:
    case F_GET_SEALS:
        return fcntl_seals(entry, cmd, (uint32_t)arg);
    case F_GETPIPE_SZ:
        return pipe_is(entry) ? pipe_get_size(entry) : -EBADF;
    case F_SETPIPE_SZ:
        return pipe_is(entry) ? pipe_set_size(entry, (uint32_t)arg,
                                              proc_capable(current_proc, CAP_SYS_RESOURCE))
                              : -EBADF;
    default:
        return -EINVAL;
    }
}

#ifdef ARCH_WANT_OLD_STAT
/**
 * Copy the three times out of a kstat into the narrower old stat, a
 * structure of its own, which every path that fills it fills separately.
 */
static void stat_times_from_stat64(struct linux_stat *kst, const struct kstat *s64)
{
    kst->st_atime = (unsigned long)s64->st_atime;
    kst->st_atime_nsec = s64->st_atime_nsec;
    kst->st_mtime = (unsigned long)s64->st_mtime;
    kst->st_mtime_nsec = s64->st_mtime_nsec;
    kst->st_ctime = (unsigned long)s64->st_ctime;
    kst->st_ctime_nsec = s64->st_ctime_nsec;
}

/** Copy `kst` out to the user's old stat `st`, each field cut to the old one's
 * width, with the owner and group the caller's user namespace sees, as
 * `stat64_put` does: 0 or -EFAULT. */
static int32_t old_stat_put(struct linux_stat __user *st, const struct kstat *kst)
{
    struct linux_stat old;

    k_memset(&old, 0, sizeof(old));
    old.st_dev = (unsigned long)kst->st_dev;
    old.st_ino = (unsigned long)kst->st_ino;
    old.st_mode = (unsigned short)kst->st_mode;
    old.st_nlink = (unsigned short)kst->st_nlink;
    old.st_uid = (unsigned short)uid_seen(kst->st_uid);
    old.st_gid = (unsigned short)gid_seen(kst->st_gid);
    old.st_rdev = (unsigned long)kst->st_rdev;
    old.st_size = (unsigned long)kst->st_size;
    old.st_blksize = (unsigned long)kst->st_blksize;
    old.st_blocks = (unsigned long)kst->st_blocks;
    stat_times_from_stat64(&old, kst);
    return copy_to_user(st, &old, sizeof(old)) != 0 ? -EFAULT : 0;
}

/**
 * The core of the old stat(2) and lstat(2): the attributes stat64 gives for the
 * user path `path` (`stat_user_path`), a final link followed when `follow`,
 * into the old `struct linux_stat` at `st`. Returns 0 or a negative errno:
 * -EFAULT for a NULL pointer or a copy that fails, or the path's error.
 */
static int32_t do_old_stat(const char __user *path, struct linux_stat __user *st, int follow)
{
    struct kstat kst;
    int32_t rc;

    if (!current_proc || !path || !st) {
        return -EFAULT;
    }
    rc = stat_user_path(path, follow, &kst);
    return rc != 0 ? rc : old_stat_put(st, &kst);
}

/**
 * The old stat(2), 106 on i386: the path and the old stat, a final symbolic
 * link followed (`do_old_stat`). musl maps SYS_stat and SYS_lstat to the
 * 64-bit forms, 195 and 196, so this call and `sys_lstat` serve a caller
 * that issues the old numbers itself.
 */
long sys_stat(isr_params_t *params)
{
    return do_old_stat((const char __user *)SC_ARG(params, 0),
                       (struct linux_stat __user *)SC_ARG(params, 1), 1);
}

/** The old lstat(2), 107 on i386: `sys_stat` with a final link not
 * followed. */
long sys_lstat(isr_params_t *params)
{
    return do_old_stat((const char __user *)SC_ARG(params, 0),
                       (struct linux_stat __user *)SC_ARG(params, 1), 0);
}
#endif /* ARCH_WANT_OLD_STAT */

/** creat(2) takes a path and a mode: open(2) with O_CREAT, O_WRONLY and
 * O_TRUNC (`open_from_user`). */
long sys_creat(isr_params_t *params)
{
    if (!current_proc) {
        return -EFAULT;
    }
    return open_from_user(AT_FDCWD, (const char __user *)SC_ARG(params, 0),
                          O_CREAT | 1 /* O_WRONLY */ | O_TRUNC, (uint32_t)SC_ARG(params, 1));
}

/**
 * Remove the name `leaf` from the KRFFS root's directory `parent`: the
 * root's half of `unlink_named`, run under the root's namespace lock, which
 * the caller took with its walk and keeps until this returns. Returns 0 or a
 * negative errno.
 *
 * The directory's write bit is checked before the name is looked up, so a
 * caller who may not write there sees -EACCES and does not learn whether
 * the name exists. The root and a directory are -EISDIR, the root known by
 * its node, since its stored mode may lack the directory bits, and anything
 * else -ENOTDIR when the path had a slash after the name (`slash`); the sticky
 * rule may answer -EPERM, and a file a loop device stands on is -EBUSY: the
 * holder count below is the descriptor tables, which an attachment is not
 * in, and the root has no count of its own to keep the extent.
 *
 * The holder count is the last decision, because keeping the node bypasses
 * the refusals the file system would have made: with a holder the node
 * loses its name and stays until the last close; with none it is freed
 * now, since only a last close frees a kept node and a node nobody holds
 * would never be freed. The count is right only under the lock. An open
 * holds it from its walk until it has published its descriptor, so the
 * count sees every descriptor an open has made, and an open that walks
 * after the removal finds no name. Before it removes anything it checks that
 * nothing has changed what a path names since the walk of stamp `st`
 * (`walk_handoff`), CALL_AGAIN when something has.
 */
static int32_t unlink_root_name(const struct vfs_ref *parent, const char *leaf, int slash,
                                const struct vfs_stamp *st)
{
    krffs_node_t *node;
    void *found;
    int32_t rc = cred_access_node((krffs_node_t *)parent->node, CRED_W, 0);

    if (rc != 0) {
        return rc;
    }
    rc = parent->mnt->type->ops->lookup(parent->mnt, parent->node, leaf, &found);
    if (rc != 0) {
        return rc;
    }
    node = found;
    rc = krffs_node_is_dir(node);
    if (rc != 0) {
        return rc < 0 ? -EIO : -EISDIR;
    }
    if (slash) {
        return -ENOTDIR;
    }
    rc = cred_sticky_ok((krffs_node_t *)parent->node, node);
    if (rc != 0) {
        return rc;
    }
    if (loop_backs(parent->mnt, node)) {
        return -EBUSY;
    }
    if (vfs_mount_rdonly(parent->mnt)) {
        return -EROFS;
    }
    rc = walk_handoff(st);
    if (rc != 0) {
        return rc;
    }
    if (fd_node_holders(node, NULL) > 0) {
        vfs_name_change_begin();
        rc = krffs_unlink_held(node);
        vfs_name_change_end();
        if (rc != 0) {
            return krffs_root_halted() ? -EROFS : -EIO;
        }
        return 0;
    }
    return vfs_unlink_name(parent->mnt, parent->node, leaf, 0);
}

/* What `unlink_locked` says of a removal that is to wait for files given to
 * another volume (`vfs_removal_waits`). */
#define UNLINK_WAITS 1

/** Remove the name `leaf` of `parent`, on a type with the common rules, under
 * the locks of the directory and the file: 0, a negative errno, CALL_AGAIN,
 * or, with `ask` and nothing changed, UNLINK_WAITS. */
static int32_t unlink_locked(const struct vfs_ref *parent, const char *leaf, int end,
                             const struct vfs_stamp *st, int ask)
{
    struct vfs_ref victim;
    int32_t rc;
    int missing;

    vfs_name_lock_changes(parent->mnt);
    vfs_node_lock(parent);
    rc = vfs_child_lock(parent, leaf, &victim);
    missing = rc == -ENOENT;
    if (rc == 0 || missing) {
        rc = dir_recheck(parent, leaf, RECHECK_WRITE | RECHECK_MOUNT, st);
    }
    if (rc == 0 && end == PATH_END_SLASH) {
        rc = leaf_dir_check(parent, leaf);
        rc = rc == 0 ? -EISDIR : rc;
    } else if (rc == 0) {
        rc = missing ? 0 : cred_remove_ref(parent, leaf);
        if (rc == 0) {
            rc = walk_handoff(st);
        }
        if (rc == 0 && ask && !missing) {
            rc = vfs_removal_waits(parent->mnt, parent->node, victim.node, leaf) ? UNLINK_WAITS : 0;
        }
        if (rc == 0) {
            rc = vfs_unlink_name(parent->mnt, parent->node, leaf, missing);
        }
    }
    vfs_child_unlock(&victim);
    vfs_node_unlock(parent);
    vfs_name_unlock_changes(parent->mnt);
    return rc;
}

/** The body of `unlink_named` and of an unlink without the big lock: remove
 * the name `leaf` of `parent`, which is not a directory. A file that its
 * session may have copied to another volume goes once the copy is on the
 * medium, which is waited for with no lock held, once a call
 * (`vfs_given_write`). */
static int32_t unlink_in(const struct vfs_ref *parent, const char *leaf, const char *path, int end,
                         const void *arg, const struct vfs_stamp *st)
{
    int32_t rc;

    (void)path;
    (void)arg;
    if (leaf_is_dot(leaf)) {
        rc = -EISDIR;
    } else if (vfs_synth_vpath(parent->mnt, parent->node)) {
        rc = end == PATH_END_SLASH ? synth_dev_slash(parent, leaf) : walk_handoff(st);
        rc = rc == 0 && end != PATH_END_SLASH ? synth_dev_remove(parent, leaf, 0) : rc;
    } else if (vfs_leaf_mount(parent->mnt, parent->node, leaf)) {
        rc = -EBUSY;
    } else if (mnt_is_root(vfs_mount_base(parent->mnt))) {
        rc = unlink_root_name(parent, leaf, end == PATH_END_SLASH, st);
    } else {
        rc = unlink_locked(parent, leaf, end, st, 1);
        if (rc == UNLINK_WAITS) {
            rc = vfs_given_write(parent->mnt);
            rc = rc == 0 ? unlink_locked(parent, leaf, end, st, 0) : rc;
        }
    }
    return rc;
}

/**
 * Remove the name `path`, an absolute canonical path, which is not a
 * directory: the core of unlink(2) and of unlinkat(2) without AT_REMOVEDIR,
 * `end` saying how the path as written named a directory by its end
 * (`path_names_dir`); `arg` is unused. Returns 0 or a negative errno.
 *
 * The walk gives -ENOENT for a missing component and -ENOTDIR for a file in
 * the middle of the path. The root, a last name of "." or "..", and any
 * directory are -EISDIR, which tells a caller to use rmdir; an empty path is
 * -EINVAL, a name in /dev, /proc or /sys -EROFS, and a mount point -EBUSY.
 * A path with a slash after its last name, `end` PATH_END_SLASH, names a
 * directory too: a name there that is not one, a symbolic link to one among
 * them, is -ENOTDIR, as on Linux. On the KRFFS root every refusal is made
 * before the core is called (`unlink_root_name`), since `krffs_unlink`
 * answers each with -1, which `kfs_unlink` reports as -EIO; on another type
 * the removal rules are `cred_remove_ref`'s and the rest the type's.
 *
 * The walk keeps the parent's namespace lock, where its type takes one,
 * until the name is gone: on the KRFFS root the holder count of
 * `unlink_root_name` is right only under that lock, which an open holds
 * until it has published its descriptor. On a type that sets `file_locked`
 * the removal holds the directory's lock and then the file's
 * (`vfs_child_lock`), so that the sticky and immutable checks see the file
 * the removal takes, and the permission and the mounts are checked again
 * under them (`dir_recheck`). With every lock of the removal held, and
 * before it, the removal checks that nothing has changed what a path names
 * since the walk (`walk_handoff`), and runs again from the walk when
 * something has. An absent name has no owner, flags or watch to read.
 * The directory stays locked through the file system's unlink.
 */
static int32_t unlink_named(const char *path, int end, const void *arg)
{
    const void *keeps;
    const char *name;
    struct vfs_stamp st;
    struct vfs_ref parent;
    char leaf[VFS_NAME_MAX + 1];
    int32_t rc;

    (void)arg;
    if (path[0] == '/' && path[1] == '\0') {
        return -EISDIR;
    }

    name = path;
    if (name[0] == '/') {
        name++;
    }

    if (name[0] == '\0') {
        return -EINVAL;
    }
    keeps = vfs_walk_keeps_mark();
again:
    vfs_walk_keeps_back(keeps);
    rc = vfs_resolve(0, path, VFS_WALK_PARENT | VFS_WALK_LOCK, &parent, leaf, sizeof(leaf));
    if (rc != 0) {
        return rc;
    }
    walk_taken(&st, parent.mnt);
    rc = unlink_in(&parent, leaf, path, end, NULL, &st);
    vfs_walk_unlock(parent.mnt);
    vfs_ref_release(&parent);
    if (rc == CALL_AGAIN) {
        goto again;
    }
    return rc;
}

/** `unlink_named` of a path the kernel names itself, which names no
 * directory by its end. Under the big lock. */
static int32_t do_unlink(const char *path)
{
    return unlink_named(path, 0, NULL);
}

/** unlink(2): the path, resolved from the working directory; -EFAULT for a
 * NULL path, or `unlink_named`'s answer. */
long sys_unlink(isr_params_t *params)
{
    const char __user *upath = (const char __user *)SC_ARG(params, 0);

    if (!current_proc || !upath) {
        return -EFAULT;
    }
    return name_change_from_user(AT_FDCWD, upath, unlink_in, unlink_named, NULL);
}

/* Where `fs_core_file` writes: the open file, the place of the next byte,
 * the end of the last bytes written, which a hole leaves short of it, and
 * the count of bytes written, the count RLIMIT_CORE bounds. */
struct core_file {
    struct open_file *ofd;
    uint64_t pos;
    uint64_t end;
    uint64_t written;
};

/** The core file's writer for `core_write`: `len` bytes of `buf` at the
 * file's place, or a hole of `len` bytes for a null `buf`. Returns 0 or the
 * write's error; a short write is a full disk, -ENOSPC. Each piece takes
 * the file's write lock and then its node lock (`vfs_write_lock`), as
 * write(2) does, so that it never lands between the pieces of another
 * process's write. A file a loop
 * device stands on is -EBUSY, asked under the file's lock before each write
 * as write(2) asks: the dump holds no description lock, so another process
 * may attach the file while the dump sleeps between pieces, and an
 * attachment publishes itself under that lock. A SIGKILL sent to
 * the dumping thread, which a SIGKILL to its process during the dump sends
 * it (`sig_complete`), stops the file with -EINTR before each piece, as
 * Linux 6.12.115's `dump_interrupted` stops it (fs/coredump.c:495-499,
 * 859-860, 876-877). */
static int32_t core_file_put(void *ctx, const void *buf, uint32_t len)
{
    struct core_file *cf = ctx;
    struct vfs_ref file;
    int32_t n;

    if (current_proc->sig_pending & KSIG_BIT(SIGKILL)) {
        return -EINTR;
    }
    if (buf) {
        file.mnt = cf->ofd->vmnt;
        file.node = cf->ofd->vnode;
        vfs_write_lock(&file);
        n = vfs_node_lock_killable(&file);
        if (n == 0 && loop_backs(cf->ofd->vmnt, cf->ofd->vnode)) {
            n = -EBUSY;
        }
        if (n != 0) {
            vfs_node_unlock(&file);
            vfs_write_unlock(&file);
            return n;
        }
        n = vfs_write(cf->ofd->vmnt, cf->ofd->fhandle, buf, len, cf->pos);
        if (n > 0) {
            filemap_disk_written(cf->ofd->vmnt, cf->ofd->ino, cf->pos, buf, (uint32_t)n);
        }
        vfs_node_unlock(&file);
        vfs_write_unlock(&file);
        if (n < 0) {
            return n;
        }
        if ((uint32_t)n != len) {
            return -ENOSPC;
        }
        cf->end = cf->pos + len;
        cf->written += len;
    }
    cf->pos += len;
    return 0;
}

/**
 * The core file of the current process (coredump.h), through a descriptor
 * of its table that no other call can reach: it is marked closing and
 * releasing as soon as the open has published it, before anything sleeps,
 * so a process that shares the table cannot write through it, or take a
 * reference to a description the end of the dump frees, and it stays in
 * the table, where the holder rule of the KRFFS root counts it. The slot is
 * taken as it is, not through `fd_get`, whose hold on a shared table no
 * call's end would let go of on the way to a death.
 *
 * A file whose last bytes are a hole is given the byte at its end, a zero,
 * so that it has its whole length. That byte counts toward `limit` as the
 * others do, as Linux counts the byte its dump writes there: a file already
 * at the limit stops short, with -EFBIG.
 */
int32_t fs_core_file(int signo, unsigned long limit)
{
    static const char zero;
    uint64_t most = limit;
    struct core_file cf;
    fd_entry_t *entry;
    uint32_t notes_size;
    uint8_t *notes = core_notes(signo, &notes_size);
    char *path = path_buf_get();
    int32_t fd = -ENOMEM;
    int32_t rc;
    int len, outside;

    if (!notes || !path) {
        goto out;
    }
    k_memcpy(path, "core", 5);
    len = join_cwd(path, VFS_PATH_MAX, 4, &outside);
    if (len >= 0) {
        len = canonicalize_abs(path);
    }
    if (len < 0) {
        fd = len;
        goto out;
    }
    (void)do_unlink(path);
    fd = do_open(path_name(path), 1 /* O_WRONLY */ | O_CREAT | O_EXCL | O_NOFOLLOW, 0600, NULL);
out:
    path_buf_put(path);
    if (fd < 0) {
        kfree(notes);
        return fd;
    }
    entry = fd_slot(current_proc->fds, fd);
    fd_set_flags(current_proc->fds, entry, 0, FD_FLAG_CLOSING | FD_FLAG_RELEASING);
    if (!entry->ofd || !entry->ofd->vmnt) {
        rc = -EINVAL;
    } else {
        cf.ofd = entry->ofd;
        cf.pos = 0;
        cf.end = 0;
        cf.written = 0;
        rc = core_write(core_file_put, &cf, notes, notes_size, most);
        if (rc == 0 && cf.end < cf.pos) {
            cf.pos--;
            rc = cf.written < most ? core_file_put(&cf, &zero, 1) : -EFBIG;
        }
    }
    kfree(notes);
    fd_release_backing(entry);
    fd_free_after(current_proc->fds, fd, entry);
    return rc;
}

/**
 * Make the directory `leaf` in `parent`, the last name of `path`, which the
 * caller's walk reached and whose namespace lock it holds where the type
 * takes one: the body of `do_mkdir` and of a mkdir without the big lock, with
 * the permission bits, a uint32_t, at `arg`. A last name of "." or ".." is
 * -EEXIST. The lookup that answers -EEXIST
 * (`new_name_taken`) and the creation are one hold of that lock, so a
 * directory of the same name that another process makes while this one
 * waits for the lock is a name that exists here, and not one handed to the
 * file system, which refuses it as it refuses a full volume (ENOSPC on the
 * KRFFS root) or a failing one (EIO on a KRFFS volume). A name that exists
 * in /dev, /proc or /sys is -EEXIST too, before the -EROFS of a name that
 * does not, as on Linux; a directory of /dev takes a new directory
 * (`synth_dev_make`). On a type that sets `file_locked` the walk holds
 * nothing, and the directory's own lock covers the creation alone, with the
 * permission and the mounts checked again under it (`dir_lock`), so a name
 * made meanwhile is the type's -EEXIST. The KRFFS root, through any mount
 * of it, a bind or a mount namespace's copy among them, takes the new
 * directory's owner, group and mode from the stamp after it is made
 * (`krffs_stamp_new_node`), inside one change of what paths name with the
 * creation. Under the lock of the creation, and before it, the call checks
 * that nothing has changed what a path names since the walk of stamp `st`
 * (`walk_handoff`). Returns 0, CALL_AGAIN, or a negative errno.
 */
static int32_t mkdir_in(const struct vfs_ref *parent, const char *leaf, const char *path, int end,
                        const void *arg, const struct vfs_stamp *st)
{
    uint32_t mode = *(const uint32_t *)arg;
    void *found;
    int32_t rc;

    (void)end;
    rc = leaf_is_dot(leaf) ? -EEXIST : new_name_taken(parent, leaf, path);
    if (rc != 0) {
        return rc;
    }
    if (vfs_synth_vpath(parent->mnt, parent->node)) {
        rc = walk_handoff(st);
        return rc != 0
                   ? rc
                   : synth_dev_make(parent, leaf, mode & 07777u & ~current_proc->fs->umask, NULL);
    }
    if (!mnt_is_root(vfs_mount_base(parent->mnt))) {
        rc = cred_access_ref(parent, CRED_W, 0);
        if (rc == 0) {
            rc = dir_lock(parent, leaf, RECHECK_WRITE | RECHECK_NEW, st);
            if (rc == 0) {
                rc = walk_handoff(st);
            }
            if (rc == 0) {
                rc =
                    vfs_mkdir(parent->mnt, parent->node, leaf, mode_strip_umask(parent->mnt, mode));
            }
            vfs_node_unlock(parent);
        }
        return rc;
    }
    rc = cred_access_node((krffs_node_t *)parent->node, CRED_W, 0);
    if (rc != 0) {
        return rc;
    }
    vfs_ns_lock(parent->mnt);
    rc = walk_handoff(st);
    if (rc != 0) {
        vfs_ns_unlock(parent->mnt);
        return rc;
    }
    vfs_seq_begin();
    rc = vfs_mkdir(parent->mnt, parent->node, leaf, mode);
    vfs_ns_unlock(parent->mnt);
    if (rc == 0 && parent->mnt->type->ops->lookup(parent->mnt, parent->node, leaf, &found) == 0) {
        rc = krffs_stamp_new_node(found, (krffs_node_t *)parent->node, mode);
    }
    vfs_seq_end();
    return rc;
}

/**
 * Create the directory `pathbuf`, an absolute canonical path that ended as
 * `end` says (`path_names_dir`), with the permission bits at `mode`, a
 * uint32_t, less the umask, as any creation takes them: the
 * core of mkdir(2) and mkdirat(2). Returns 0 or a negative errno: -EEXIST
 * for the root, which `mkdir -p` walks through, and for any name that
 * exists, a last name of "." or ".." among them; -ENOENT before the root
 * file system is mounted; the walk's errors, -ENOENT for a missing parent
 * and -EACCES for an ancestor the caller may not search among them; or
 * `mkdir_in`'s. The walk keeps the parent's namespace lock, where its type
 * takes one, until the directory is made (`mkdir_in`), and the call runs
 * again from the walk when what the walk found changed before the creation
 * (`walk_handoff`).
 */
static int32_t do_mkdir(const char *pathbuf, int end, const void *mode)
{
    const void *keeps;
    struct vfs_ref parent;
    struct vfs_stamp st;
    char leaf[VFS_NAME_MAX + 1];
    int32_t rc;

    if (!vfs_root_mounted()) {
        return -ENOENT;
    }
    if (pathbuf[0] == '/' && pathbuf[1] == '\0') {
        return -EEXIST;
    }
    keeps = vfs_walk_keeps_mark();
again:
    vfs_walk_keeps_back(keeps);
    rc = vfs_resolve(0, pathbuf, VFS_WALK_PARENT | VFS_WALK_LOCK, &parent, leaf, sizeof(leaf));
    if (rc != 0) {
        return rc; /* a missing parent, or a denied ancestor */
    }
    walk_taken(&st, parent.mnt);
    rc = mkdir_in(&parent, leaf, pathbuf, end, mode, &st);
    vfs_walk_unlock(parent.mnt);
    vfs_ref_release(&parent);
    if (rc == CALL_AGAIN) {
        goto again;
    }
    return rc;
}

/**
 * mkdir(2): the path, resolved from the working directory, and the mode.
 * -EFAULT for a NULL path, or `mkdir_in`'s answer, without the big lock where
 * it can be had (`name_change_from_user`). The path is copied with
 * a last "." put back (`path_put_dot`), so the walk gives "." as the name
 * and the call answers -EEXIST, as on Linux.
 */
long sys_mkdir(isr_params_t *params)
{
    const char __user *upath = (const char __user *)SC_ARG(params, 0);
    uint32_t mode = (uint32_t)SC_ARG(params, 1);

    if (!current_proc || !upath) {
        return -EFAULT;
    }
    return name_change_from_user(AT_FDCWD, upath, mkdir_in, do_mkdir, &mode);
}

/** mkdirat(2): the directory descriptor, the path and the mode; `sys_mkdir`
 * with a relative path resolved from `dirfd`, as openat resolves it. */
long sys_mkdirat(isr_params_t *params)
{
    const char __user *upath = (const char __user *)SC_ARG(params, 1);
    uint32_t mode = (uint32_t)SC_ARG(params, 2);

    if (!current_proc || !upath) {
        return -EFAULT;
    }
    return name_change_from_user((int)SC_ARG(params, 0), upath, mkdir_in, do_mkdir, &mode);
}

/**
 * The first refusal of mknod(2) and mknodat(2), made before the path is
 * copied, as Linux makes it: 0 for a `mode` whose S_IF type bits are none
 * or one of the five kinds, -EPERM for a directory's, and -EINVAL for any
 * other.
 */
static int32_t mknod_kind(uint32_t mode)
{
    uint32_t type = mode & S_IFMT;

    if (type == S_IFDIR) {
        return -EPERM;
    }
    if (type != 0 && type != S_IFREG && type != S_IFCHR && type != S_IFBLK && type != S_IFIFO &&
        type != S_IFSOCK) {
        return -EINVAL;
    }
    return 0;
}

/**
 * Whether the caller may make a node of the S_IF type `type` and the device
 * number `dev`: 0 for a node that is no device, and for the character
 * device 0:0, an overlay's whiteout, which Linux lets anyone who may write
 * the directory make (`vfs_mknod`, fs/namei.c in 6.12); -EPERM for a caller
 * without CAP_MKNOD; otherwise the answer of the device policy
 * (`devfs_check`), such as a container's rules, for DEVFS_ACC_MKNOD. Needs
 * no lock.
 */
static int32_t mknod_policy(uint32_t type, uint32_t dev)
{
    if ((type != S_IFCHR && type != S_IFBLK) || (type == S_IFCHR && dev == 0)) {
        return 0;
    }
    if (!proc_capable(current_proc, CAP_MKNOD)) {
        return -EPERM;
    }
    return devfs_check(type == S_IFBLK, (dev >> 8) & 0xFFFu,
                       (dev & 0xFFu) | ((dev >> 12) & 0xFFF00u), DEVFS_ACC_MKNOD);
}

/* What mknod(2) and mknodat(2) ask of a new node: its S_IF type and permission
 * bits, and a device's number, Linux's 32-bit encoding, which is the kernel's
 * own. */
struct mknod_arg {
    uint32_t mode;
    uint32_t dev;
};

/**
 * Make the node `leaf` in the held directory `parent`, the last name of
 * `path`, which only a directory of /dev, /proc or /sys asks for: the body of
 * `do_mknod` and of a mknod without the big lock, with a `struct mknod_arg` at
 * `arg`, whose kind `mknod_kind` has passed, a regular file for no type bits.
 * Returns 0, CALL_AGAIN, or a negative errno.
 *
 * The refusals come in Linux's order: a path that named a directory by its
 * end, `end`, as `make_dir_end` answers it, a name that exists (EEXIST, a
 * symbolic link included, `new_name_taken`), then /dev, /proc and /sys, where
 * nothing is made (EROFS), a read-only mount, the write permission on the
 * directory, a device node made by a caller without CAP_MKNOD (EPERM), and last
 * the device policy's refusal of it (`mknod_policy`). A file system that cannot
 * keep the kind answers EPERM. Under the directory's lock the call checks that
 * nothing has changed what a path names since its walk, of stamp `st`
 * (`walk_handoff`).
 */
static int32_t mknod_in(const struct vfs_ref *parent, const char *leaf, const char *path, int end,
                        const void *arg, const struct vfs_stamp *st)
{
    const struct mknod_arg *a = arg;
    struct vfs_ref child;
    int32_t rc = make_dir_end(parent, leaf, end, path);

    if (rc == 0) {
        rc = new_name_taken(parent, leaf, path);
    }
    if (rc != 0) {
        return rc;
    }
    if (vfs_synth_vpath(parent->mnt, parent->node)) {
        return -EROFS;
    }
    if (mnt_is_root(parent->mnt)) {
        rc = cred_access_node((krffs_node_t *)parent->node, CRED_W, 0);
    } else if (vfs_mount_rdonly(parent->mnt)) {
        rc = -EROFS;
    } else {
        rc = cred_access_ref(parent, CRED_W, 0);
    }
    if (rc == 0) {
        rc = mknod_policy(a->mode & S_IFMT, a->dev);
    }
    if (rc != 0) {
        return rc;
    }
    child.mnt = parent->mnt;
    child.node = NULL;
    rc = dir_lock(parent, leaf, RECHECK_WRITE | RECHECK_NEW, st);
    if (rc == 0) {
        rc = walk_handoff(st);
    }
    if (rc == 0) {
        rc = node_make(parent, leaf, a->mode, a->dev, NULL, &child.node);
    }
    vfs_node_unlock(parent);
    if (rc == 0) {
        vfs_ref_put(&child);
    }
    return rc;
}

/**
 * Make the node `path` names, an absolute canonical path that ended as `end`
 * says: the second try of mknod(2) and mknodat(2), with `mknod_in`'s `arg`.
 * Returns 0 or a negative errno: the root is EEXIST (`new_name_parent`), and
 * the rest is `mknod_in`'s. The call runs again from the walk when what the
 * walk found has changed.
 */
static int32_t do_mknod(const char *path, int end, const void *arg)
{
    const void *keeps;
    struct vfs_ref parent;
    struct vfs_stamp st;
    char leaf[VFS_NAME_MAX + 1];
    int32_t rc;

    keeps = vfs_walk_keeps_mark();
again:
    vfs_walk_keeps_back(keeps);
    rc = new_name_parent(path, &parent, leaf, sizeof(leaf));
    if (rc != 0) {
        return rc;
    }
    walk_taken(&st, parent.mnt);
    rc = mknod_in(&parent, leaf, path, end, arg, &st);
    vfs_ref_release(&parent);
    if (rc == CALL_AGAIN) {
        goto again;
    }
    return rc;
}

/** mknod(2) and mknodat(2) after their arguments: the kind in `mode` is
 * checked before the path is read (`mknod_kind`); then -EFAULT for a NULL path,
 * the copy's errors, or `mknod_in`'s answer, without the big lock where it can
 * be had (`name_change_from_user`). */
static int32_t mknod_from_user(int dirfd, const char __user *upath, uint32_t mode, uint32_t dev)
{
    struct mknod_arg arg;
    int32_t rc;

    if (!current_proc) {
        return -EFAULT;
    }
    rc = mknod_kind(mode);
    if (rc != 0) {
        return rc;
    }
    arg.mode = mode;
    arg.dev = dev;
    return name_change_from_user(dirfd, upath, mknod_in, do_mknod, &arg);
}

/** mknod(2): the path, resolved from the working directory, the mode and the
 * device number (`mknod_from_user`). */
long sys_mknod(isr_params_t *params)
{
    return mknod_from_user(AT_FDCWD, (const char __user *)SC_ARG(params, 0),
                           (uint32_t)SC_ARG(params, 1), (uint32_t)SC_ARG(params, 2));
}

/** mknodat(2): the directory descriptor, the path, the mode and the device
 * number; `sys_mknod` with a relative path resolved from `dirfd`, as openat
 * resolves it. */
long sys_mknodat(isr_params_t *params)
{
    return mknod_from_user((int)SC_ARG(params, 0), (const char __user *)SC_ARG(params, 1),
                           (uint32_t)SC_ARG(params, 2), (uint32_t)SC_ARG(params, 3));
}

/**
 * Whether the directory `dir` of the KRFFS root on `mnt` is in use: a
 * description has it, an O_PATH descriptor's or one in flight on a socket
 * among them, it is a process's working directory, or a walk holds it, as its
 * start or while it sleeps (`vfs_walk_holds`), through any mount of the root,
 * a bind or a mount namespace's copy among them. A descriptor of the root
 * finds its directory by the node's place, which the allocator gives the next
 * node it makes once the directory is freed, so `rmdir` answers -EBUSY for a
 * directory in use, as a KRFFS volume does (`kv_rmdir`); ext2 removes one and
 * keeps its inode for the holders.
 */
static int root_dir_in_use(const struct vfs_mount *mnt, const krffs_node_t *dir)
{
    return fd_ofd_holders(mnt, dir, NULL) > 0 || vfs_walk_holds(mnt, dir) ||
           proc_dir_held(mnt, dir, 0);
}

/**
 * Remove the directory `leaf` from the KRFFS root's directory `parent`: the
 * root's half of `do_rmdir`, run under the root's namespace lock, which the
 * caller took with its walk and keeps until this returns.
 *
 * The answers come in this order: a missing name, -ENOENT; a name that is
 * not a directory, -ENOTDIR; a parent the caller may not write, -EACCES;
 * the sticky rule, -EPERM; a directory in use, -EBUSY (`root_dir_in_use`);
 * and a directory with names in it, -ENOTEMPTY from the core. The use is
 * right only under the lock: an open holds it from its walk until it has
 * published its descriptor, and a chdir sleeps nowhere between the lookup
 * that finds the directory and its record of it. Last, CALL_AGAIN when what
 * the walk of stamp `st` found changed since (`walk_handoff`).
 */
static int32_t rmdir_root_name(const struct vfs_ref *parent, const char *leaf,
                               const struct vfs_stamp *st)
{
    krffs_node_t *node;
    krffs_node_t head;
    void *found;
    int32_t rc = parent->mnt->type->ops->lookup(parent->mnt, parent->node, leaf, &found);

    if (rc != 0) {
        return rc;
    }
    node = found;
    if (krffs_node_head(node, &head) != 0) {
        return -EIO;
    }
    if (!KRFFS_IS_DIR(head.mode)) {
        return -ENOTDIR;
    }
    rc = cred_access_node((krffs_node_t *)parent->node, CRED_W, 0);
    if (rc == 0) {
        rc = cred_sticky_ok((krffs_node_t *)parent->node, node);
    }
    if (rc == 0 && root_dir_in_use(parent->mnt, node)) {
        rc = -EBUSY;
    }
    if (rc == 0) {
        rc = walk_handoff(st);
    }
    return rc != 0 ? rc : vfs_rmdir(parent->mnt, parent->node, leaf);
}

/** The body of `do_rmdir` and of an rmdir without the big lock: remove the
 * directory `leaf` of `parent`. */
static int32_t rmdir_in(const struct vfs_ref *parent, const char *leaf, const char *path, int end,
                        const void *arg, const struct vfs_stamp *st)
{
    int32_t rc;

    (void)path;
    (void)end;
    (void)arg;
    if (leaf_is_dot(leaf)) {
        rc = leaf[1] == '\0' ? -EINVAL : -ENOTEMPTY;
    } else if (vfs_synth_vpath(parent->mnt, parent->node)) {
        rc = walk_handoff(st);
        rc = rc == 0 ? synth_dev_remove(parent, leaf, 1) : rc;
    } else if (vfs_leaf_mount(parent->mnt, parent->node, leaf) ||
               vfs_leaf_root(parent->mnt, parent->node, leaf)) {
        rc = -EBUSY;
    } else if (mnt_is_root(vfs_mount_base(parent->mnt))) {
        rc = rmdir_root_name(parent, leaf, st);
    } else {
        struct vfs_ref victim;

        vfs_name_lock_changes(parent->mnt);
        vfs_node_lock(parent);
        rc = vfs_child_lock(parent, leaf, &victim);
        if (rc == 0 || rc == -ENOENT) {
            rc = dir_recheck(parent, leaf, RECHECK_WRITE | RECHECK_MOUNT, st);
        }
        if (rc == 0) {
            rc = cred_remove_ref(parent, leaf);
        }
        if (rc == 0) {
            rc = walk_handoff(st);
        }
        if (rc == 0) {
            rc = vfs_rmdir(parent->mnt, parent->node, leaf);
        }
        vfs_child_unlock(&victim);
        vfs_node_unlock(parent);
        vfs_name_unlock_changes(parent->mnt);
    }
    return rc;
}

/**
 * Remove the empty directory `pathbuf`, an absolute canonical path that ended
 * as `end` says: the core of rmdir(2) and of unlinkat(2) with AT_REMOVEDIR;
 * `arg` is unused. Returns 0 or -errno
 * (-ENOENT, -ENOTDIR, -EBUSY, -ENOTEMPTY). The root is -EBUSY, a last name
 * of "." -EINVAL and one of ".." -ENOTEMPTY once the walk to them is made, as
 * on Linux, whatever the directory holds. A mount point is -EBUSY, and on
 * KRFFS a process's root and a bind's (`vfs_leaf_root`). A directory in /dev,
 * /proc or /sys is -EROFS but one root made under /dev (`synth_dev_remove`),
 * and any path is -ENOENT before the root file system is mounted.
 *
 * The walk keeps the parent's namespace lock, where its type takes one,
 * until the directory is gone: on the KRFFS root, through any mount of it,
 * the use `rmdir_root_name` finds is right only under that lock. On a type
 * that sets `file_locked` the removal holds the parent's lock and then the
 * victim's (`vfs_child_lock`), under which it looks again for a mount on
 * the victim, which a mount places under the victim's lock too
 * (`dir_recheck`). With every lock of the removal held, and before it, the
 * call checks that nothing has changed what a path names since the walk
 * (`walk_handoff`), and runs again from the walk when something has.
 */
static int32_t do_rmdir(const char *pathbuf, int end, const void *arg)
{
    const void *keeps;
    struct vfs_ref parent;
    struct vfs_stamp st;
    char leaf[VFS_NAME_MAX + 1];
    int32_t rc;

    (void)arg;
    if (!vfs_root_mounted()) {
        return -ENOENT;
    }
    if (pathbuf[0] == '/' && pathbuf[1] == '\0') {
        return -EBUSY;
    }
    keeps = vfs_walk_keeps_mark();
again:
    vfs_walk_keeps_back(keeps);
    rc = vfs_resolve(0, pathbuf, VFS_WALK_PARENT | VFS_WALK_LOCK, &parent, leaf, sizeof(leaf));
    if (rc != 0) {
        return rc;
    }
    walk_taken(&st, parent.mnt);
    rc = rmdir_in(&parent, leaf, pathbuf, end, NULL, &st);
    vfs_walk_unlock(parent.mnt);
    vfs_ref_release(&parent);
    if (rc == CALL_AGAIN) {
        goto again;
    }
    return rc;
}

/* rmdir(2) takes path. */
long sys_rmdir(isr_params_t *params)
{
    const char __user *upath = (const char __user *)SC_ARG(params, 0);

    if (!current_proc || !upath) {
        return -EFAULT;
    }
    return name_change_from_user(AT_FDCWD, upath, rmdir_in, do_rmdir, NULL);
}

/* The unlinkat flag that makes it rmdir. */
#define AT_REMOVEDIR 0x200

/**
 * unlinkat(2) takes dirfd, path and flags. The name is removed as unlink
 * removes it, or as rmdir does with AT_REMOVEDIR; any other flag is -EINVAL
 * before the path is read. A relative path is resolved from `dirfd`.
 */
long sys_unlinkat(isr_params_t *params)
{
    const char __user *upath = (const char __user *)SC_ARG(params, 1);
    int dirfd = (int)SC_ARG(params, 0);
    int flags = (int)SC_ARG(params, 2);

    if (flags & ~AT_REMOVEDIR) {
        return -EINVAL;
    }
    if (!current_proc || !upath) {
        return -EFAULT;
    }
    return (flags & AT_REMOVEDIR)
               ? name_change_from_user(dirfd, upath, rmdir_in, do_rmdir, NULL)
               : name_change_from_user(dirfd, upath, unlink_in, unlink_named, NULL);
}

/**
 * The refusals RENAME_NOREPLACE and RENAME_EXCHANGE in `flags` add to a
 * rename: -ENOENT for a source that is not there, as the rename would
 * answer, then under RENAME_NOREPLACE -EEXIST for a new name that is, and
 * under RENAME_EXCHANGE -ENOENT for a new name that is not, a mount point
 * being there for either, before the EBUSY a mount point is otherwise, as
 * Linux's `do_renameat2` orders them (fs/namei.c in 6.12). The caller holds
 * the rename's locks from this check through the rename
 * (`vfs_rename_lock`), and every change of a name takes its directory's, so
 * no name can appear or go between the two.
 */
static int32_t rename_presence(const struct vfs_ref *opar, const char *oleaf,
                               const struct vfs_ref *npar, const char *nleaf, int flags)
{
    int rc = vfs_leaf_mount(opar->mnt, opar->node, oleaf)
                 ? 1
                 : name_present(opar->mnt, opar->node, oleaf);

    if (rc <= 0) {
        return rc == 0 ? -ENOENT : rc;
    }
    rc = vfs_leaf_mount(npar->mnt, npar->node, nleaf) ? 1
                                                      : name_present(npar->mnt, npar->node, nleaf);
    if (rc < 0) {
        return rc;
    }
    if (flags & RENAME_EXCHANGE) {
        return rc == 0 ? -ENOENT : 0;
    }
    return rc == 1 && (flags & RENAME_NOREPLACE) ? -EEXIST : 0;
}

/**
 * Whether `oleaf` in `opar` and `nleaf` in `npar`, on one mount, are names of
 * one node: 1, or 0 when they are not or either is missing, as Linux's
 * `vfs_rename` does nothing for a source that is its own target.
 */
static int rename_same_node(const struct vfs_ref *opar, const char *oleaf,
                            const struct vfs_ref *npar, const char *nleaf)
{
    const struct vfs_ops *ops = opar->mnt->type->ops;
    void *a, *b;
    int same = 0;

    if (ops->lookup(opar->mnt, opar->node, oleaf, &a) != 0) {
        return 0;
    }
    if (ops->lookup(npar->mnt, npar->node, nleaf, &b) == 0) {
        same = a == b;
        if (ops->put) {
            ops->put(npar->mnt, b);
        }
    }
    if (ops->put) {
        ops->put(opar->mnt, a);
    }
    return same;
}

/**
 * Rename `oleaf` in `opar` to `nleaf` in `npar` on the KRFFS root: the
 * root's half of `do_rename`, run under the root's namespace lock, which the
 * caller takes after both walks and keeps until this returns.
 * RENAME_NOREPLACE in `flags` refuses a new name that exists with -EEXIST,
 * once a missing source has given -ENOENT, as `rename_mounted_names` does;
 * RENAME_EXCHANGE, once both names are found, and RENAME_WHITEOUT are
 * -EINVAL, since the root's files cannot be swapped or whited out.
 *
 * Then a source that is not a directory is -ENOTDIR when either name had a
 * slash after it, `slash`, the order Linux keeps. The sticky rule applies to
 * both names, since taking an entry out of its directory is a removal and so
 * is renaming over one; a caller that checked only the source would leave
 * the attack open while a probe that tries only unlink passes. A directory
 * source is -EPERM, since a directory's children reference its id; a
 * directory destination is -EISDIR; a destination a loop device stands on
 * is -EBUSY. A lookup of the destination that fails other than with
 * -ENOENT, and a header that cannot be read, are the rename's error.
 *
 * A destination the rename replaces loses only its name when a descriptor
 * holds it, so the holder keeps reading the file it opened, and is freed by
 * the rename when none does. The root's `rename` counts the holders, under
 * this lock, which an open holds until it has published its descriptor,
 * and the core drops the name only once nothing can refuse the rename
 * (`krffs_rename_err`), since a rename that then failed would have taken
 * the name of the file it refused to touch.
 */
static int32_t rename_root_names(const struct vfs_ref *opar, const char *oleaf,
                                 const struct vfs_ref *npar, const char *nleaf, int flags,
                                 int slash, const struct vfs_stamp *st)
{
    krffs_node_t *node;
    krffs_node_t *existing = NULL;
    void *found;
    int is_dir;
    int32_t rc = opar->mnt->type->ops->lookup(opar->mnt, opar->node, oleaf, &found);

    if (rc != 0) {
        return rc;
    }
    node = found;
    rc = (flags & (RENAME_NOREPLACE | RENAME_EXCHANGE))
             ? rename_presence(opar, oleaf, npar, nleaf, flags)
             : 0;
    if (rc != 0) {
        return rc;
    }
    if (flags & (RENAME_EXCHANGE | RENAME_WHITEOUT)) {
        return -EINVAL;
    }
    is_dir = krffs_node_is_dir(node);
    if (is_dir < 0) {
        return -EIO;
    }
    if (slash && !is_dir) {
        return -ENOTDIR;
    }
    rc = cred_sticky_ok((krffs_node_t *)opar->node, node);
    if (rc != 0) {
        return rc;
    }
    if (is_dir) {
        return -EPERM;
    }
    if (vfs_mount_rdonly(opar->mnt)) {
        return -EROFS;
    }
    if (flags & RENAME_NOREPLACE) {
        rc = walk_handoff(st);
        return rc != 0 ? rc : vfs_rename(opar, oleaf, npar, nleaf, NULL);
    }
    rc = npar->mnt->type->ops->lookup(npar->mnt, npar->node, nleaf, &found);
    if (rc == 0) {
        existing = found;
    } else if (rc != -ENOENT) {
        return rc;
    }
    if (existing && existing != node) {
        rc = cred_sticky_ok((krffs_node_t *)npar->node, existing);
        if (rc != 0) {
            return rc;
        }
        is_dir = krffs_node_is_dir(existing);
        if (is_dir < 0) {
            return -EIO;
        }
        if (is_dir) {
            return -EISDIR;
        }
        if (loop_backs(npar->mnt, existing)) {
            return -EBUSY;
        }
    }
    rc = walk_handoff(st);
    return rc != 0 ? rc : vfs_rename(opar, oleaf, npar, nleaf, NULL);
}

/**
 * Write permission on the directory that `leaf` names in `parent`, which a
 * rename that gives it another parent changes by rewriting its `..`, as
 * Linux's `vfs_rename` asks of each directory it moves (fs/namei.c in 6.12).
 * 0 for a name that is missing or not a directory, else `cred_access_ref`'s
 * answer or the lookup's error.
 */
static int32_t rename_dir_write(const struct vfs_ref *parent, const char *leaf)
{
    const struct vfs_ops *ops = parent->mnt->type->ops;
    struct vfs_ref r;
    struct vfs_stat st;
    int32_t rc = ops->lookup(parent->mnt, parent->node, leaf, &r.node);

    if (rc != 0) {
        return rc == -ENOENT ? 0 : rc;
    }
    r.mnt = parent->mnt;
    rc = vfs_getattr(r.mnt, r.node, &st);
    if (rc == 0 && (st.mode & 0170000u) == 0040000u) {
        rc = cred_access_ref(&r, CRED_W, 0);
    }
    if (ops->put) {
        ops->put(r.mnt, r.node);
    }
    return rc;
}

/**
 * Rename `oleaf` in `opar` to `nleaf` in `npar` on a mounted type: the
 * other half of `do_rename`, which holds the rename's locks
 * (`vfs_rename_lock`) from the first lookup through the rename: the mount's
 * namespace lock, or on a type that sets `file_locked` the mount's rename
 * lock, both directories' and the nodes of both names, under which the
 * write permission on both directories and the mounts on both names are
 * checked again (`dir_recheck`), since the walks held nothing.
 * RENAME_NOREPLACE in `flags` refuses a new name that exists with -EEXIST,
 * and RENAME_EXCHANGE one that does not with -ENOENT (`rename_presence`).
 * A source that is not a directory is -ENOTDIR when either name had a slash
 * after it, `slash`; under RENAME_EXCHANGE each name is judged by its own
 * slash, the new one first, as Linux's `do_renameat2` judges them. Two
 * names of one node then change nothing under RENAME_EXCHANGE and
 * RENAME_WHITEOUT, as Linux's `vfs_rename` returns before it looks further;
 * then come the removal rules of `cred_remove_ref` for both names, write
 * permission on each directory that changes parent (`rename_dir_write`),
 * and, before the rename, CALL_AGAIN when anything changed what a path names
 * since the first of the rename's walks, of stamp `st` (`walk_handoff`),
 * and last the type's own answers (`vfs_rename_flags` for either flag).
 */
static int32_t rename_mounted_names(const struct vfs_ref *opar, const char *oleaf,
                                    const struct vfs_ref *npar, const char *nleaf, int flags,
                                    int slash, const struct vfs_stamp *st)
{
    struct vfs_rename_hold h;
    int32_t rc;

    rc = vfs_rename_lock(opar, oleaf, npar, nleaf, &h);
    if (rc != 0) {
        return rc;
    }
    rc = dir_recheck(opar, oleaf, RECHECK_WRITE | RECHECK_MOUNT, st);
    if (rc == 0) {
        rc = dir_recheck(npar, nleaf, RECHECK_WRITE | RECHECK_MOUNT, st);
    }
    if (rc == 0 && (flags & (RENAME_NOREPLACE | RENAME_EXCHANGE))) {
        rc = rename_presence(opar, oleaf, npar, nleaf, flags);
    }
    if (rc == 0 && (flags & RENAME_EXCHANGE)) {
        if (slash & SLASH_NEW) {
            rc = leaf_dir_check(npar, nleaf);
        }
        if (rc == 0 && (slash & SLASH_OLD)) {
            rc = leaf_dir_check(opar, oleaf);
        }
    } else if (rc == 0 && slash) {
        rc = leaf_dir_check(opar, oleaf);
    }
    if (rc == 0 && (flags & (RENAME_EXCHANGE | RENAME_WHITEOUT)) &&
        rename_same_node(opar, oleaf, npar, nleaf)) {
        vfs_rename_unlock(&h);
        return 0;
    }
    if (rc == 0) {
        rc = cred_remove_ref(opar, oleaf);
    }
    if (rc == 0) {
        rc = cred_remove_ref(npar, nleaf);
    }
    if (rc == 0 && opar->node != npar->node) {
        rc = rename_dir_write(opar, oleaf);
        if (rc == 0 && (flags & RENAME_EXCHANGE)) {
            rc = rename_dir_write(npar, nleaf);
        }
    }
    if (rc == 0) {
        rc = walk_handoff(st);
    }
    if (rc == 0 && (flags & (RENAME_EXCHANGE | RENAME_WHITEOUT))) {
        rc = vfs_rename_flags(opar, oleaf, npar, nleaf, (uint32_t)flags, &h);
    } else if (rc == 0) {
        rc = vfs_rename(opar, oleaf, npar, nleaf, &h);
    }
    vfs_rename_unlock(&h);
    return rc;
}

/** RENAME_NOREPLACE or RENAME_EXCHANGE when a name of the rename is a mount
 * point: `rename_presence`'s -ENOENT or -EEXIST, -EBUSY otherwise, or the
 * locks' error. */
static int32_t rename_on_mount(const struct vfs_ref *opar, const char *oleaf,
                               const struct vfs_ref *npar, const char *nleaf, int flags)
{
    struct vfs_rename_hold h;
    int32_t rc;

    rc = vfs_rename_lock(opar, oleaf, npar, nleaf, &h);
    if (rc == 0) {
        rc = rename_presence(opar, oleaf, npar, nleaf, flags);
        vfs_rename_unlock(&h);
    }
    return rc == 0 ? -EBUSY : rc;
}

/** The write permission on the directory `par` a rename takes a name from
 * or puts one in: 0 or -EACCES. */
static int32_t rename_dir_access(const struct vfs_ref *par)
{
    return mnt_is_root(par->mnt) ? cred_access_node((krffs_node_t *)par->node, CRED_W, 0)
                                 : cred_access_ref(par, CRED_W, 0);
}

/**
 * Rename the name `from` to the name `to`, whose directories the call's walks
 * found: the body of `do_rename` and of a rename without the big lock, with
 * `do_rename`'s `flags` and `slash`, and its refusals after the walks.
 * `new_buf` is the whole new path, which a directory of /dev alone asks for.
 * The stamp is the first walk's, `from->st`. 0, a negative errno, or
 * CALL_AGAIN with nothing changed.
 */
static int32_t rename_in(const struct name_walk *from, const struct name_walk *to, int flags,
                         int slash, const char *new_buf)
{
    const struct vfs_ref *opar = &from->dir, *npar = &to->dir;
    int32_t rc;

    /* rename is within one mount; across two it is the common layer's
     * EXDEV, and a program falls back to copy and unlink. */
    if (opar->mnt != npar->mnt) {
        return -EXDEV;
    }
    if (leaf_is_dot(from->leaf) || leaf_is_dot(to->leaf)) {
        return (!leaf_is_dot(from->leaf) && (flags & RENAME_NOREPLACE)) ? -EEXIST : -EBUSY;
    }
    rc = rename_dir_access(opar);
    if (rc == 0) {
        rc = rename_dir_access(npar);
    }
    if (rc == 0 && vfs_synth_vpath(opar->mnt, opar->node)) {
        rc = walk_handoff(&from->st);
        return rc == 0 ? synth_dev_rename(opar, from->leaf, npar, to->leaf, new_buf,
                                          (uint32_t)flags | (slash ? RENAME_SLASH : 0u))
                       : rc;
    }
    if (rc != 0) {
        return rc;
    }
    if (vfs_leaf_mount(opar->mnt, opar->node, from->leaf) ||
        vfs_leaf_mount(npar->mnt, npar->node, to->leaf)) {
        return (flags & (RENAME_NOREPLACE | RENAME_EXCHANGE))
                   ? rename_on_mount(opar, from->leaf, npar, to->leaf, flags)
                   : -EBUSY;
    }
    if (!mnt_is_root(vfs_mount_base(opar->mnt))) {
        vfs_name_lock_changes(opar->mnt);
        rc = rename_mounted_names(opar, from->leaf, npar, to->leaf, flags, slash, &from->st);
        vfs_name_unlock_changes(opar->mnt);
    } else {
        vfs_ns_lock(opar->mnt);
        rc = rename_root_names(opar, from->leaf, npar, to->leaf, flags, slash, &from->st);
        vfs_ns_unlock(opar->mnt);
    }
    return rc;
}

/**
 * Rename `old_buf` to `new_buf`, both absolute canonical paths: the core of
 * rename(2), renameat(2) and renameat2(2), whose RENAME_NOREPLACE in `flags`
 * refuses a new name that exists with -EEXIST, decided with the rename under
 * one namespace lock; RENAME_EXCHANGE swaps the two names and
 * RENAME_WHITEOUT leaves a whiteout at the old one, on a type that takes
 * them (`rename_mounted_names`). `slash` has SLASH_OLD and SLASH_NEW for
 * the paths that had a slash after their last name. Returns 0 or -errno.
 *
 * Either path naming the root is -EBUSY, or -EEXIST for the new path under
 * RENAME_NOREPLACE, before either path is walked, where Linux walks both
 * first: the path copy canonicalizes the root to "/", which has no last name
 * for a walk to the parent to give. The walks give -ENOENT for a missing
 * parent and -ENOTDIR for a file used as a directory, and two mounts are
 * -EXDEV, after which a program copies and unlinks. A last name of "." or
 * ".." in either path, which the walk to its parent returns as the name, is
 * then -EBUSY, and in the new path -EEXIST under RENAME_NOREPLACE, as on
 * Linux, which checks these before it asks for write access: before the
 * write bits, and before the -EROFS of /dev, /proc and /sys, where nothing
 * is renamed.
 *
 * A rename writes both directories, the entry leaving one and landing in the
 * other, so both write bits are checked before either name is looked up, as
 * unlink orders it: a caller without them sees -EACCES where Linux would
 * report the lookups' -ENOENT or -EEXIST. A mount point at either name is
 * -EBUSY, after the -ENOENT and -EEXIST of RENAME_NOREPLACE and the -ENOENT
 * of RENAME_EXCHANGE.
 *
 * On the KRFFS root every other refusal is made here and in
 * `rename_root_names`, since `krffs_rename` answers each with -1, which
 * `kfs_rename` reports as -EIO. Of the two directory cases POSIX separates,
 * a directory source is -EPERM, since a directory's children refer to its
 * id and a move would orphan them, and a directory destination under a
 * plain source is -EISDIR, the case that errno is for. A mounted KRFFS
 * volume gives the same answers (`kv_rename`), and ext2 moves directories.
 * The root, refused before the walks, never reaches the identity tests of
 * `rename_root_names`; they keep a replaced destination that is the root
 * from being freed, which would take the file system with it, whatever the
 * path copy does.
 *
 * Both names are walked without the namespace lock, which is taken for the
 * lookups and the rename that follow, or on a type that sets `file_locked`
 * the rename's locks of `vfs_rename_lock`. A walk takes the lock of each
 * mount it looks in, as ext2's lookup does, so a rename that walked its new
 * name holding the lock of the old one would hold one mount's lock while it
 * waited for another's, and two renames, or a rename and a read through a
 * loop device, could wait for each other. On the KRFFS root the holder count of
 * the replaced file is right only under the lock, which an open holds until
 * it has published its descriptor.
 *
 * The two walks and the rename are one step: with every lock of the rename
 * held, and before it, the call checks that nothing has changed what a path
 * names since the first walk (`walk_handoff`), and runs both walks again
 * when something has. The rename itself is a change of what paths name,
 * which `vfs_rename` brackets (`rename_names` in vfs.c).
 */
static int32_t do_rename(const char *old_buf, const char *new_buf, int flags, int slash)
{
    const void *keeps;
    struct name_walk from, to;
    int32_t rc;

    if (path_name(old_buf)[0] == '\0' || path_name(new_buf)[0] == '\0') {
        return (path_name(old_buf)[0] != '\0' && (flags & RENAME_NOREPLACE)) ? -EEXIST : -EBUSY;
    }

    keeps = vfs_walk_keeps_mark();
again:
    vfs_walk_keeps_back(keeps);
    rc = vfs_resolve(0, old_buf, VFS_WALK_PARENT, &from.dir, from.leaf, sizeof(from.leaf));
    if (rc != 0) {
        return rc;
    }
    vfs_stamp_get(&from.st);
    rc = vfs_resolve(0, new_buf, VFS_WALK_PARENT, &to.dir, to.leaf, sizeof(to.leaf));
    if (rc != 0) {
        vfs_ref_release(&from.dir);
        return rc;
    }
    if (!to.dir.mnt->type->ns_serialised) {
        walk_gate(WALK_GATE_HANDOFF);
    }
    rc = rename_in(&from, &to, flags, slash, new_buf);
    vfs_ref_release(&to.dir);
    vfs_ref_release(&from.dir);
    if (rc == CALL_AGAIN) {
        goto again;
    }
    return rc;
}

/** Which of a rename's two paths had a slash after its last name, from how
 * each named a directory by its end: `do_rename`'s `slash`. */
static int rename_slash(int oldend, int newend)
{
    return (oldend == PATH_END_SLASH ? SLASH_OLD : 0) | (newend == PATH_END_SLASH ? SLASH_NEW : 0);
}

/** A rename, whose walks take no big lock, of `rawold`, relative to
 * `olddirfd`, to `rawnew`, relative to `newdirfd`. The answer, or CALL_LOCKED
 * with nothing changed, for the second try, which gives the refusals of the
 * walks in their order. */
static int32_t rename_unlocked(int olddirfd, char *rawold, int newdirfd, char *rawnew, int flags)
{
    struct name_walk from, to;
    int32_t rc = CALL_AGAIN;
    int tries;

    for (tries = 0; rc == CALL_AGAIN && tries < NAME_TRIES; tries++) {
        rc = name_walk(olddirfd, rawold, 0, &from);
        if (rc == 0) {
            rc = name_walk(newdirfd, rawnew, 0, &to);
            if (rc == 0) {
                from.st.also = &to.up.seen;
                walk_gate(WALK_GATE_HANDOFF);
                rc = rename_in(&from, &to, flags, rename_slash(from.end, to.end), NULL);
                name_walk_end(&to);
                name_walk_end(&from);
                continue;
            }
            name_walk_end(&from);
        }
        rc = rc == CALL_AGAIN ? rc : CALL_LOCKED;
    }
    return rc == CALL_AGAIN ? CALL_LOCKED : rc;
}

/** The second try of a rename (`rename_unlocked`): each path is joined to its
 * own directory before either is resolved. The paths' errors, or
 * `do_rename`'s answer. */
static int32_t rename_locked(int olddirfd, const char *rawold, int newdirfd, const char *rawnew,
                             int flags)
{
    char *oldpath = NULL, *newpath = NULL;
    int oldend = 0, newend = 0;
    int32_t rc = path_from_text_dir(olddirfd, rawold, &oldpath, &oldend);

    if (rc == 0) {
        rc = path_from_text_dir(newdirfd, rawnew, &newpath, &newend);
    }
    if (rc == 0) {
        rc = do_rename(oldpath, newpath, flags, rename_slash(oldend, newend));
    }
    path_buf_put(newpath);
    path_buf_put(oldpath);
    return rc;
}

/**
 * rename(2), renameat(2) and renameat2(2) after their arguments: both paths
 * are copied before either is resolved, a last "." kept as the name the walk
 * to the parent returns (`path_put_dot`). The rename is tried without the big
 * lock (`rename_unlocked`), and what that leaves is a second try's
 * (`rename_locked`, `vfs_names_lock`). Returns 0 or a negative errno.
 */
static int32_t rename_from_user(int olddirfd, const char __user *uold, int newdirfd,
                                const char __user *unew, int flags)
{
    char *rawold = NULL, *rawnew = NULL;
    int32_t rc = user_text(uold, &rawold);
    int how;

    if (rc == 0) {
        rc = user_text(unew, &rawnew);
    }
    if (rc == 0 && bkl_held()) {
        rc = CALL_LOCKED;
    } else if (rc == 0) {
        vfs_seq_give_way();
        rc = rename_unlocked(olddirfd, rawold, newdirfd, rawnew, flags);
    }
    if (rc == CALL_LOCKED) {
        how = vfs_names_lock();
        rc = rename_locked(olddirfd, rawold, newdirfd, rawnew, flags);
        vfs_names_unlock(how);
    }
    path_buf_put(rawnew);
    path_buf_put(rawold);
    return rc;
}

/** rename(2): the old and the new path, each resolved from the working
 * directory; -EFAULT for a NULL path, or `rename_from_user`'s answer. */
long sys_rename(isr_params_t *params)
{
    const char __user *old_path = (const char __user *)SC_ARG(params, 0);
    const char __user *new_path = (const char __user *)SC_ARG(params, 1);

    if (!current_proc || !old_path || !new_path) {
        return -EFAULT;
    }
    return rename_from_user(AT_FDCWD, old_path, AT_FDCWD, new_path, 0);
}

/**
 * renameat(2): the old directory descriptor and path and the new ones; each
 * relative path is resolved from its own descriptor. -EFAULT for a NULL
 * path, or `rename_from_user`'s answer.
 */
long sys_renameat(isr_params_t *params)
{
    const char __user *old_path = (const char __user *)SC_ARG(params, 1);
    const char __user *new_path = (const char __user *)SC_ARG(params, 3);

    if (!current_proc || !old_path || !new_path) {
        return -EFAULT;
    }
    return rename_from_user((int)SC_ARG(params, 0), old_path, (int)SC_ARG(params, 2), new_path, 0);
}

/**
 * renameat2(2): renameat's arguments and the flags. RENAME_NOREPLACE
 * refuses a new name that exists with -EEXIST, RENAME_EXCHANGE swaps two
 * names that exist, and RENAME_WHITEOUT leaves a whiteout at the old name,
 * on a type that takes them, which tmpfs alone does, as Linux's ext2 takes
 * neither (`do_rename`). Any other flag, and RENAME_EXCHANGE with either of
 * the others, is -EINVAL before a path is read, as Linux's `do_renameat2`
 * answers it.
 */
long sys_renameat2(isr_params_t *params)
{
    const char __user *old_path = (const char __user *)SC_ARG(params, 1);
    const char __user *new_path = (const char __user *)SC_ARG(params, 3);
    int flags = (int)SC_ARG(params, 4);

    if ((flags & ~(RENAME_NOREPLACE | RENAME_EXCHANGE | RENAME_WHITEOUT)) ||
        ((flags & RENAME_EXCHANGE) && (flags & (RENAME_NOREPLACE | RENAME_WHITEOUT)))) {
        return -EINVAL;
    }
    if (!current_proc || !old_path || !new_path) {
        return -EFAULT;
    }
    return rename_from_user((int)SC_ARG(params, 0), old_path, (int)SC_ARG(params, 2), new_path,
                            flags);
}

/* utimensat's tv_nsec for a time set to now, and for a time left alone. */
#define UTIME_NOW ((1L << 30) - 1L)

#define UTIME_OMIT ((1L << 30) - 2L)

void get_current_time(int64_t *seconds, int64_t *nanoseconds)
{
    rtc_realtime(seconds, nanoseconds);
}

/* A time utimensat is given: seconds of 64 bits, which i686's
 * utimensat_time64 fills past 2038, and nanoseconds, UTIME_NOW or
 * UTIME_OMIT. */
struct utime_spec {
    int64_t tv_sec;
    long tv_nsec;
};

/** Whether `nsec` is a time's nanoseconds, UTIME_NOW or UTIME_OMIT. */
static int utime_nsec_valid(long nsec)
{
    return nsec == UTIME_NOW || nsec == UTIME_OMIT || (nsec >= 0 && nsec <= 999999999);
}

/** Whether utimensat on (`mnt`, `node`) is -EROFS whoever asks: a
 * synthetic file, which has no stored times, or a file reached through a
 * read-only mount or file system, the halted KRFFS root among them, as
 * Linux's `vfs_utimes` takes `mnt_want_write` before any permission check
 * (`attr_read_only`). */
static int utimes_read_only(struct vfs_mount *mnt, void *node)
{
    return vfs_synth_vpath(mnt, node) || attr_read_only(mnt);
}

/**
 * Set the times of the node `kn` of the KRFFS root as `utimes_node` does,
 * with the clock's `now_sec` and `now_nsec` already read and `now_both` set
 * when both times are to be now. The root's own node keeps no times and
 * succeeds unchanged; a header that cannot be read or a store that fails is
 * -EIO. The caller holds the big lock.
 */
static int32_t utimes_root_node(krffs_node_t *kn, const struct utime_spec *times, int64_t now_sec,
                                int64_t now_nsec, int now_both)
{
    krffs_node_t head;

    if (krffs_node_head(kn, &head) != 0) {
        return -EIO;
    }
    if (now_both) {
        if (!inode_owner_or_capable(head.uid) && cred_access_node(kn, CRED_W, 0) != 0) {
            return -EACCES;
        }
    } else if (!inode_owner_or_capable(head.uid)) {
        return -EPERM;
    }
    if (kn == krffs_fs->node) {
        return 0;
    }
    if (times == NULL || times[0].tv_nsec != UTIME_OMIT) {
        int now = times == NULL || times[0].tv_nsec == UTIME_NOW;

        if (krffs_node_set_time(kn, KRFFS_FIELD_ATIME, now ? now_sec : times[0].tv_sec,
                                now ? now_nsec : times[0].tv_nsec) != 0) {
            return -EIO;
        }
    }
    if (times == NULL || times[1].tv_nsec != UTIME_OMIT) {
        int now = times == NULL || times[1].tv_nsec == UTIME_NOW;

        if (krffs_node_set_time(kn, KRFFS_FIELD_MTIME, now ? now_sec : times[1].tv_sec,
                                now ? now_nsec : times[1].tv_nsec) != 0) {
            return -EIO;
        }
    }
    return krffs_node_set_time(kn, KRFFS_FIELD_CTIME, now_sec, now_nsec) == 0 ? 0 : -EIO;
}

/** Put the times `times` asks for into `vst`, now being `now_sec` and
 * `now_nsec`, as `utimes_node` reads them: the VFS_SET_ATIME and
 * VFS_SET_MTIME bits of those it set. */
static int utimes_fill(const struct utime_spec *times, int64_t now_sec, int64_t now_nsec,
                       struct vfs_stat *vst)
{
    int what = 0, now;

    if (times == NULL || times[0].tv_nsec != UTIME_OMIT) {
        now = times == NULL || times[0].tv_nsec == UTIME_NOW;
        vst->atime_sec = now ? now_sec : times[0].tv_sec;
        vst->atime_nsec = now ? now_nsec : times[0].tv_nsec;
        what |= VFS_SET_ATIME;
    }
    if (times == NULL || times[1].tv_nsec != UTIME_OMIT) {
        now = times == NULL || times[1].tv_nsec == UTIME_NOW;
        vst->mtime_sec = now ? now_sec : times[1].tv_sec;
        vst->mtime_nsec = now ? now_nsec : times[1].tv_nsec;
        what |= VFS_SET_MTIME;
    }
    return what;
}

/**
 * Set the access and modification times of the file at (`mnt`, `node`), for
 * utimensat by path and by descriptor. `times` is the pair [atime, mtime];
 * NULL sets both to now, a tv_nsec of UTIME_NOW sets that one to now and
 * UTIME_OMIT leaves it, and any change advances ctime.
 *
 * The POSIX permission split: setting both to now is the owner's, or anyone's
 * with write permission, or root's; an explicit time is the owner's or root's
 * alone. A tv_nsec out of range is -EINVAL, as on Linux. A synthetic file has
 * no stored times and is -EROFS, as is a file reached through a read-only
 * mount or file system (`utimes_read_only`), before any permission check;
 * the KRFFS root's times are not changed and the call succeeds, and a
 * header of the KRFFS root that cannot be read or a store that fails is
 * -EIO. On another type the read, the check and the store are one step
 * under the file's lock (`vfs_node_lock`), as for chmod and chown. With
 * `st`, the stamp of the walk that found the file, the store, and the KRFFS
 * root's, is CALL_AGAIN when what the walk found changed before it
 * (`walk_handoff`).
 */
static int32_t utimes_node(struct vfs_mount *mnt, void *node, const struct utime_spec *times,
                           const struct vfs_stamp *st)
{
    int64_t now_sec, now_nsec;
    int now_both =
        times == NULL || (times[0].tv_nsec == UTIME_NOW && times[1].tv_nsec == UTIME_NOW);
    int32_t rc;

    if (times && (!utime_nsec_valid(times[0].tv_nsec) || !utime_nsec_valid(times[1].tv_nsec))) {
        return -EINVAL;
    }
    if (utimes_read_only(mnt, node)) {
        return -EROFS;
    }
    get_current_time(&now_sec, &now_nsec);
    if (!mnt_is_root(vfs_mount_base(mnt))) {
        struct vfs_ref ref;
        struct vfs_stat vst;
        int what = 0;

        ref.mnt = mnt;
        ref.node = node;
        vfs_node_lock(&ref);
        rc = vfs_getattr(mnt, node, &vst);
        if (rc == 0 && !inode_owner_or_capable(vst.uid)) {
            rc = now_both ? cred_access_ref(&ref, CRED_W, 0) : -EPERM;
        }
        if (rc == 0) {
            what = utimes_fill(times, now_sec, now_nsec, &vst);
            rc = walk_handoff(st);
        }
        if (rc == 0) {
            rc = attr_store(&ref, what, &vst);
        }
        vfs_node_unlock(&ref);
        return rc;
    }
    if (walk_handoff(st) != 0) {
        return CALL_AGAIN;
    }
    return utimes_root_node(node, times, now_sec, now_nsec, now_both);
}

/**
 * The inotify events of a change of the times `times`, which `utimes_node`
 * takes: both times are IN_ATTRIB, the access time alone IN_ACCESS and the
 * modification time alone IN_MODIFY, as `vfs_setattr_events` gives them. The
 * KRFFS root, whose changes do not pass through `vfs_setattr`, and the
 * directory's watches are told them by the callers.
 */
static uint32_t utimes_events(const struct utime_spec *times)
{
    int what = 0;

    if (times == NULL || times[0].tv_nsec != UTIME_OMIT) {
        what |= VFS_SET_ATIME;
    }
    if (times == NULL || times[1].tv_nsec != UTIME_OMIT) {
        what |= VFS_SET_MTIME;
    }
    return vfs_setattr_events(what);
}

/**
 * utimensat on the file the descriptor `entry` refers to, NULL for one not
 * open: a NULL path, which is GNU libc's futimens, an empty one with
 * AT_EMPTY_PATH, which `empty` says, and a followed /proc/PID/fd/N link,
 * whose copy of the descriptor `utimes_path` passes with `empty` set.
 *
 * In Linux's order (`do_utimes_fd`, `vfs_utimes`): a descriptor that is not
 * open is -EBADF, a tv_nsec out of range -EINVAL, and a read-only mount the
 * descriptor was opened through, or its file system, -EROFS (`fd_mount`,
 * `attr_read_only`). A file or a directory of a file system has its times
 * set by the rules of `utimes_node`, and one of the KRFFS boot root must
 * still be the node it was, or have lost its name to an unlink since,
 * -EBADF otherwise and -EIO when that cannot be read (`fd_node_check`); a
 * named FIFO, or a device opened through a device node, has its node's
 * times set (`fd_node_file`). An anonymous pipe, a socket, a terminal, a
 * device of /dev or a synthetic directory has no times stored for it and
 * is -EROFS, as the path to a synthetic one answers; Linux sets the times
 * of such an inode. An O_PATH descriptor names its file for the empty path
 * and is -EBADF to the NULL one, as on Linux.
 *
 * The description's node is read under the mount's namespace lock, which
 * `utimes_node` takes again: a KRFFS write that grows the file moves it
 * under that lock and repoints the description, so a node read before the
 * wait for the lock could be the storage the file left. The caller has taken
 * `fd_attr_lock` for a descriptor that is open.
 */
static int32_t utimes_fd_held(fd_entry_t *entry, const struct utime_spec *times, int empty)
{
    struct vfs_ref file;
    struct vfs_mount *mnt;
    int32_t rc;

    if (!entry || (!empty && (entry->flags & FD_FLAG_PATH))) {
        return -EBADF;
    }
    if (times && (!utime_nsec_valid(times[0].tv_nsec) || !utime_nsec_valid(times[1].tv_nsec))) {
        return -EINVAL;
    }
    if (attr_read_only(fd_mount(entry))) {
        return -EROFS;
    }
    if (entry->type != FD_TYPE_FILE && entry->type != FD_TYPE_DIR) {
        if (!fd_node_file(entry, &file)) {
            return -EROFS;
        }
        vfs_node_lock(&file);
        rc = utimes_node(file.mnt, file.node, times, NULL);
        vfs_node_unlock(&file);
        if (rc == 0) {
            attr_told_desc(entry->ofd, utimes_events(times), mnt_is_root(vfs_mount_base(file.mnt)));
        }
        return rc;
    }
    if (!entry->ofd || !entry->ofd->vmnt) {
        return -EBADF;
    }
    mnt = entry->ofd->vmnt;
    file.mnt = mnt;
    file.node = entry->ofd->vnode;
    vfs_node_lock(&file);
    rc = entry->node ? fd_node_check(entry) : 0;
    if (rc == 0) {
        rc = utimes_node(mnt, entry->ofd->vnode, times, NULL);
    }
    vfs_node_unlock(&file);
    if (rc == 0) {
        attr_told_desc(entry->ofd, utimes_events(times), mnt_is_root(vfs_mount_base(mnt)));
    }
    return rc;
}

/** `utimes_fd_held` with the big lock where the descriptor's file needs it. */
static int32_t utimes_fd(fd_entry_t *entry, const struct utime_spec *times, int empty)
{
    int big = entry ? fd_attr_lock(entry) : 0;
    int32_t rc = utimes_fd_held(entry, times, empty);

    big_give(big);
    return rc;
}

/**
 * utimensat on the file the absolute canonical path `path` names, a final
 * symbolic link's own times unless `follow`, by the rules of `utimes_node`; a
 * path that named a directory by its end, `dir`, follows a final link either
 * way and must reach a directory (`resolve_named`). A followed
 * /proc/PID/fd/N, which the walk leaves to
 * the caller, is the file its descriptor refers to, through the mount the
 * descriptor was opened through (`utimes_fd`), once `proc_fd_follow` has
 * made the checks of Linux's lookup, as Linux's `vfs_utimes` takes the
 * path the link leads to; one unfollowed is looked up first
 * (`proc_fd_link_lookup`). A type that serialises its uses keeps the final
 * mount's namespace lock from the resolution to the store, so a KRFFS write
 * cannot move the file between the two.
 */
static int32_t utimes_path(const char *path, int dir, int follow, const struct utime_spec *times)
{
    const void *keeps;
    const struct vpath *svp;
    struct vfs_ref ref;
    struct vfs_stamp st;
    int32_t rc;

    keeps = vfs_walk_keeps_mark();
again:
    vfs_walk_keeps_back(keeps);
    rc = resolve_named(path, (follow ? 0 : VFS_WALK_NOFOLLOW) | VFS_WALK_LOCK, dir, &ref);
    if (rc != 0) {
        return rc;
    }
    walk_taken(&st, ref.mnt);
    svp = vfs_synth_vpath(ref.mnt, ref.node);
    if (svp && svp->kind == VNODE_PROC_FD_LINK && (follow || dir)) {
        struct vpath vp = *svp;
        fd_entry_t src;

        vfs_walk_unlock(ref.mnt);
        rc = proc_fd_follow(&vp, &src, 0);
        if (rc == 0) {
            rc = utimes_fd(&src, times, 1);
            fd_peek_drop(&src);
        }
        vfs_ref_release(&ref);
        return rc;
    }
    rc = 0;
    if (svp && svp->kind == VNODE_PROC_FD_LINK) {
        struct kstat ks;

        rc = proc_fd_link_lookup(svp, &ks, 0);
    }
    if (rc == 0) {
        rc = utimes_node(ref.mnt, ref.node, times, &st);
    }
    vfs_walk_unlock(ref.mnt);
    if (rc == 0) {
        attr_told(path, ref.mnt, ref.node, utimes_events(times),
                  mnt_is_root(vfs_mount_base(ref.mnt)));
    }
    vfs_ref_release(&ref);
    if (rc == CALL_AGAIN) {
        goto again;
    }
    return rc;
}

/** The change of utimensat (`attr_change_t`), `arg` the pair of times or NULL:
 * `utimes_path`'s for a file of a mounted type. */
static int32_t utimes_walked(const struct vfs_ref *ref, int follow, const void *arg,
                             uint32_t *events, const struct vfs_stamp *st)
{
    (void)follow;
    *events = utimes_events(arg);
    return utimes_node(ref->mnt, ref->node, arg, st);
}

/** `utimes_path` of the canonical `path`, for `attr_change_from_user`. */
static int32_t utimes_locked(const char *path, int dir, int follow, const void *arg)
{
    return utimes_path(path, dir, follow, arg);
}

/**
 * Read the pair of times utimensat is given at `u` into `t`: two timespecs of
 * longs, 32 bits on i686 and 64 on x86-64, or with `wide` of 64-bit fields,
 * utimensat_time64's on i686. Of a wide tv_nsec only the low 32 bits count,
 * as on Linux i386, since GNU libc leaves the high half as padding. 0 or
 * -EFAULT.
 */
static int32_t utimes_get(const void __user *u, int wide, struct utime_spec *t)
{
    if (wide) {
        int64_t v[4];

        if (copy_from_user(v, u, sizeof(v)) != 0) {
            return -EFAULT;
        }
        t[0].tv_sec = v[0];
        t[0].tv_nsec = (int32_t)v[1];
        t[1].tv_sec = v[2];
        t[1].tv_nsec = (int32_t)v[3];
    } else {
        struct kernel_timespec v[2];

        if (copy_from_user(v, u, sizeof(v)) != 0) {
            return -EFAULT;
        }
        t[0].tv_sec = v[0].tv_sec;
        t[0].tv_nsec = v[0].tv_nsec;
        t[1].tv_sec = v[1].tv_sec;
        t[1].tv_nsec = v[1].tv_nsec;
    }
    return 0;
}

/**
 * The body of utimensat, and of utimensat_time64 when `wide`, whose times
 * `utimes_get` reads.
 *
 * Its arguments are dirfd, path, times and flags. `times` is the pair [atime,
 * mtime] or NULL, as `utimes_node` takes it, and a pair of UTIME_OMIT changes
 * nothing and returns 0 before anything else is looked at, as on Linux. A NULL
 * path names the file `dirfd` refers to, with no flags (-EINVAL otherwise);
 * with AT_FDCWD it is -EFAULT. Otherwise the path resolves as openat's does,
 * AT_SYMLINK_NOFOLLOW sets a final symbolic link's own times, and with
 * AT_EMPTY_PATH an empty path names the file `dirfd` refers to, or the working
 * directory for AT_FDCWD; `utimes_path` sets the times. The call runs without
 * the big lock, which `attr_change_from_user` takes while a KRFFS is mounted
 * and `utimes_fd` for a descriptor that needs it. Returns 0 or -errno.
 */
static long utimensat_body(isr_params_t *params, int wide)
{
    int dirfd = (int)SC_ARG(params, 0);
    const char __user *user_path = (const char __user *)SC_ARG(params, 1);
    const void __user *user_times = (const void __user *)SC_ARG(params, 2);
    int flags = (int)SC_ARG(params, 3);
    struct utime_spec ktimes[2];
    const struct utime_spec *times = NULL;
    int empty = 0, how;
    int32_t rc;

    if (!current_proc) {
        return -EFAULT;
    }
    if (user_times) {
        if (utimes_get(user_times, wide, ktimes) != 0) {
            return -EFAULT;
        }
        if (ktimes[0].tv_nsec == UTIME_OMIT && ktimes[1].tv_nsec == UTIME_OMIT) {
            return 0;
        }
        times = ktimes;
    }
    if (!user_path && dirfd != AT_FDCWD) {
        return flags != 0 ? -EINVAL : utimes_fd(fd_get(current_proc->fds, dirfd), times, 0);
    }
    if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) {
        return -EINVAL;
    }
    if (!user_path) {
        return -EFAULT;
    }
    if (flags & AT_EMPTY_PATH) {
        empty = user_path_empty(user_path);
        if (empty < 0) {
            return empty;
        }
    }
    if (empty && dirfd != AT_FDCWD) {
        return utimes_fd(fd_get(current_proc->fds, dirfd), times, 1);
    }
    if (empty) {
        how = vfs_names_lock();
        rc = utimes_path(NULL, 0, !(flags & AT_SYMLINK_NOFOLLOW), times);
        vfs_names_unlock(how);
        return rc;
    }
    return attr_change_from_user(dirfd, user_path, !(flags & AT_SYMLINK_NOFOLLOW), utimes_walked,
                                 utimes_locked, times);
}

/** Update a file's access and modification timestamps (utimensat(2)), with
 * the timespec of longs; `utimensat_body` has the contract. */
long sys_utimensat(isr_params_t *params)
{
    return utimensat_body(params, 0);
}

/** utimensat_time64: utimensat with the 64-bit timespec, i686's call for a
 * time past 2038. */
long sys_utimensat_time64(isr_params_t *params)
{
    return utimensat_body(params, 1);
}

/* A record of getdents64(2), Linux's struct linux_dirent64. */
struct linux_dirent64 {
    uint64_t d_ino;    /* inode number */
    int64_t d_off;     /* the directory's offset after this record */
    uint16_t d_reclen; /* bytes in the record, a multiple of 8 */
    uint8_t d_type;    /* a DT_ value, DT_UNKNOWN for a type not given */
    char d_name[1];    /* the name and its NUL, which run past the struct */
};

/* Directory entry types */
#define DT_REG 8 /* Regular file */

#define DT_DIR 4 /* Directory */

#ifndef DT_CHR

#define DT_CHR 2

#endif

#ifndef DT_LNK

#define DT_LNK 10

#endif

/** Write `v` in decimal into `out`, which has room for 11 bytes, with its
 * terminator. */
static void synth_u32_str(char *out, uint32_t v)
{
    char tmp[12];
    int n = 0;
    int i = 0;

    if (v == 0) {
        out[0] = '0';
        out[1] = '\0';
        return;
    }
    while (v) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n) {
        out[i++] = tmp[--n];
    }
    out[i] = '\0';
}

/** Entry `n` of the directory of a process, or of its thread `tid` when that
 * is not 0: its name in `name`, its type in `*dtype` and its node in `vp`,
 * and 1; or 0 past the last. */
static int synth_pid_entry(int tid, int n, char *name, uint8_t *dtype, struct vpath *vp)
{
    static const struct {
        const char *name;
        uint8_t type;
        int kind;     /* VNODE_PROC_* */
        int procfile; /* of a file, SYNTH_PROC_* */
    } files[] = {{"stat", DT_REG, VNODE_PROC_FILE, SYNTH_PROC_STAT},
                 {"cmdline", DT_REG, VNODE_PROC_FILE, SYNTH_PROC_CMDLINE},
                 {"fd", DT_DIR, VNODE_PROC_FD_DIR, 0},
                 {"maps", DT_REG, VNODE_PROC_FILE, SYNTH_PROC_MAPS},
                 {"smaps", DT_REG, VNODE_PROC_FILE, SYNTH_PROC_SMAPS},
                 {"status", DT_REG, VNODE_PROC_FILE, SYNTH_PROC_STATUS},
                 {"statm", DT_REG, VNODE_PROC_FILE, SYNTH_PROC_STATM},
                 {"auxv", DT_REG, VNODE_PROC_FILE, SYNTH_PROC_AUXV},
                 {"environ", DT_REG, VNODE_PROC_FILE, SYNTH_PROC_ENVIRON},
                 {"comm", DT_REG, VNODE_PROC_FILE, SYNTH_PROC_COMM},
                 {"mem", DT_REG, VNODE_PROC_FILE, SYNTH_PROC_MEM},
                 {"oom_score_adj", DT_REG, VNODE_PROC_FILE, SYNTH_PROC_OOM_ADJ},
                 {"mounts", DT_REG, VNODE_PROC_FILE, SYNTH_PROC_PIDMOUNTS},
                 {"mountinfo", DT_REG, VNODE_PROC_FILE, SYNTH_PROC_MOUNTINFO},
                 {"limits", DT_REG, VNODE_PROC_FILE, SYNTH_PROC_LIMITS},
                 {"uid_map", DT_REG, VNODE_PROC_FILE, SYNTH_PROC_UID_MAP},
                 {"gid_map", DT_REG, VNODE_PROC_FILE, SYNTH_PROC_GID_MAP},
                 {"setgroups", DT_REG, VNODE_PROC_FILE, SYNTH_PROC_SETGROUPS},
                 {"ns", DT_DIR, VNODE_PROC_NS_DIR, 0},
                 {"fdinfo", DT_DIR, VNODE_PROC_FDINFO_DIR, 0},
                 {"exe", DT_LNK, VNODE_PROC_EXE, 0},
                 {"cwd", DT_LNK, VNODE_PROC_CWD, 0},
                 {"root", DT_LNK, VNODE_PROC_ROOT, 0},
                 {"numa_maps", DT_REG, VNODE_PROC_FILE, SYNTH_PROC_NUMA_MAPS},
                 {"syscall", DT_REG, VNODE_PROC_FILE, SYNTH_PROC_SYSCALL},
                 {"wchan", DT_REG, VNODE_PROC_FILE, SYNTH_PROC_WCHAN},
                 {"schedstat", DT_REG, VNODE_PROC_FILE, SYNTH_PROC_SCHEDSTAT},
                 {"sched", DT_REG, VNODE_PROC_FILE, SYNTH_PROC_SCHED},
                 {"autogroup", DT_REG, VNODE_PROC_FILE, SYNTH_PROC_AUTOGROUP},
                 {"task", DT_DIR, VNODE_PROC_TASK_DIR, 0}};
    int i, last = (int)(sizeof(files) / sizeof(files[0])) - 1;
    const char *entry;

    if (tid != 0 && n >= last - 1) {
        n++; /* a thread's directory has no autogroup */
    }
    if (n > last) {
        return 0;
    }
    entry = files[n].name;
    *dtype = files[n].type;
    vp->kind = files[n].kind;
    vp->procfile = files[n].procfile;
    if (n == last && tid != 0) {
        entry = "children";
        *dtype = DT_REG;
        vp->kind = VNODE_PROC_FILE;
        vp->procfile = SYNTH_PROC_CHILDREN;
    }
    for (i = 0; entry[i]; i++) {
        name[i] = entry[i];
    }
    name[i] = '\0';
    return 1;
}

/** The number in the kernel's numbering of the thread at place `n` in the
 * `task` directory of the process of `p`, with the number the view of `sd`
 * shows it by in `*seen`; -1 past the last. The caller holds `p`. */
static int task_dirent(const process_t *p, const struct synth_dir *sd, int n, uint32_t *seen)
{
    uint32_t flags = tasklist_read_lock();
    const process_t *t;
    int tid = -1, c = 0;

    tgroup_for_each(t, p->tg)
    {
        if (t->state == PROC_UNUSED || (t->state == PROC_ZOMBIE && t != p->tg->leader)) {
            continue;
        }
        if (c++ == n) {
            tid = (int)t->pid;
            *seen = procfs_pid_number(t->pid, sd->view.pidns_ino);
            break;
        }
    }
    tasklist_read_unlock(flags);
    return tid;
}

/**
 * The entry at position `*at`, "." and ".." counted off, of a process's
 * directory or of its `task`, `fd`, `fdinfo` or `ns` directory, from the
 * directory descriptor's record `sd`: fills name/ino/dtype and returns 1, or
 * 0 past the end or once the process, or the thread a thread's directory is
 * of, is gone, which leaves the directory with "." and ".." alone. A thread's
 * directory has the files of the thread with no `task` among them, and its
 * fd directory the thread's descriptors, and `children` takes the place of
 * `task`, the last entry, in a thread's directory, which has no `autogroup`,
 * the process's alone as on Linux. `task` lists the process's
 * threads, the leader first, without a thread that has ended and is not yet
 * reaped unless it is the leader.
 *
 * The n-th entry is at position n, but in `fd` and `fdinfo` a descriptor is
 * at its number: the entry is the lowest open descriptor at `*at` or above,
 * and `*at` is set to its number. So a descriptor closed between two reads of
 * the directory moves no other, as a program that closes each descriptor it
 * reads before an exec needs.
 */
static int synth_proc_dirent(const struct synth_dir *sd, int *at, char *name, uint64_t *ino,
                             uint8_t *dtype)
{
    struct vpath vp;
    process_t *p;
    uint32_t seen = 0;
    int n = *at;
    int id, i = 0;

    synth_dir_vpath(sd, &vp);
    id = sd->own.kept ? procfs_held_pid(&sd->own) : procfs_resolve_id(&vp);
    p = id < 0 ? NULL : get_process_ref((uint32_t)id);
    if (!p) {
        return 0;
    }
    if (sd->kind == VNODE_PROC_TASK_DIR) {
        i = task_dirent(p, sd, n, &seen);
    } else if (sd->kind != VNODE_PROC_PID && sd->kind != VNODE_PROC_NS_DIR) {
        i = fd_next_open(p, n);
    }
    proc_ref_put(p);
    if (i < 0) {
        return 0;
    }
    if (sd->kind == VNODE_PROC_PID) {
        if (!synth_pid_entry(sd->tid, n, name, dtype, &vp)) {
            return 0;
        }
        *ino = procfs_ino_node(&vp, id);
        return 1;
    }
    if (sd->kind == VNODE_PROC_NS_DIR) {
        const char *kind = synth_ns_name(n);

        if (!kind) {
            return 0;
        }
        for (i = 0; kind[i]; i++) {
            name[i] = kind[i];
        }
        name[i] = '\0';
        vp.kind = VNODE_PROC_NS_LINK;
        vp.procfd = n;
        *ino = procfs_ino_node(&vp, id);
        *dtype = DT_LNK;
        return 1;
    }
    if (sd->kind == VNODE_PROC_TASK_DIR) {
        synth_u32_str(name, seen);
        vp.tid = i;
        vp.kind = VNODE_PROC_PID;
        *ino = procfs_ino_node(&vp, i);
        *dtype = DT_DIR;
        return 1;
    }
    *at = i;
    synth_u32_str(name, (uint32_t)i);
    vp.kind = sd->kind == VNODE_PROC_FDINFO_DIR ? VNODE_PROC_FDINFO : VNODE_PROC_FD_LINK;
    vp.procfd = i;
    *ino = procfs_ino_node(&vp, id);
    *dtype = sd->kind == VNODE_PROC_FDINFO_DIR ? DT_REG : DT_LNK;
    return 1;
}

/* The room for the name of a synthetic directory's entry, the NUL with it. */
#define SYNTH_DIRENT_NAME 256

/** Put `what` in `name`, a listing's entry of SYNTH_DIRENT_NAME bytes, whole:
 * a name of a component, of at most NAME_MAX bytes, always fits. */
static void synth_name_put(char *name, const char *what)
{
    k_strncpy(name, what, SYNTH_DIRENT_NAME - 1);
    name[SYNTH_DIRENT_NAME - 1] = '\0';
}

/**
 * The `n`th entry of /sys/class/net or of an interface's directory under it,
 * `node`, whose interface is `key`: an interface's directory each in the
 * first; its attribute files, its `statistics` and its `device` link in the
 * second; and the counters in `statistics`. 1, or 0 past the last.
 */
static int synth_sys_net_dirent(int node, int key, int n, char *name, uint64_t *ino, uint8_t *dtype)
{
    const char *attr;
    int i, phy;

    if (node == SYSFS_CLASS_NET) {
        uint32_t flags = net_enter();
        const struct netdev *nd = netdev_seen_at(n);

        if (nd) {
            k_memcpy(name, nd->name, NETDEV_NAME_SIZE);
            *ino = sysfs_ino(SYSFS_NET_IF, nd->index, 0);
            *dtype = DT_DIR;
        }
        net_unlock(flags);
        return nd != NULL;
    }
    for (i = 0; (attr = sysfs_attr(node, i)) != NULL; i++) {
        if (i == n) {
            k_strncpy(name, attr, 31);
            name[31] = '\0';
            *ino = sysfs_ino(node, key, 1 + i);
            *dtype = DT_REG;
            return 1;
        }
    }
    if (node == SYSFS_NET_IF && n == i) {
        k_strncpy(name, "statistics", 31);
        *ino = sysfs_ino(SYSFS_NET_STATS, key, 0);
        *dtype = DT_DIR;
        return 1;
    }
    if (node == SYSFS_NET_IF && (phy = sysfs_net_wiphy(key)) >= 0) {
        if (n == i + 1 || n == i + 2) {
            k_strncpy(name, n == i + 1 ? "device" : "phy80211", 31);
            *ino = sysfs_ino(n == i + 1 ? SYSFS_WLAN_DEVICE : SYSFS_WLAN_PHY, phy, 0);
            *dtype = n == i + 1 ? DT_DIR : DT_LNK;
            return 1;
        }
        return 0;
    }
    if (node == SYSFS_NET_IF && n == i + 1 && sysfs_net_pci_key(key) >= 0) {
        k_strncpy(name, "device", 31);
        *ino = sysfs_ino(SYSFS_PCI_DEVICE, sysfs_net_pci_key(key), 2);
        *dtype = DT_LNK;
        return 1;
    }
    return 0;
}

/** Write MAJOR:MINOR into `out`, which has room for it. */
static void synth_put_devno(char *out, uint32_t major, uint32_t minor)
{
    char digits[12];
    uint32_t v[2];
    int pos = 0, k, d;

    v[0] = major;
    v[1] = minor;
    for (k = 0; k < 2; k++) {
        d = 0;
        do {
            digits[d++] = (char)('0' + v[k] % 10u);
            v[k] /= 10u;
        } while (v[k] != 0);
        while (d > 0) {
            out[pos++] = digits[--d];
        }
        if (k == 0) {
            out[pos++] = ':';
        }
    }
    out[pos] = '\0';
}

/**
 * The `n`th entry of a directory of disks: /sys/block, a directory for each
 * disk; /sys/dev/block, a link named MAJOR:MINOR for each disk node; a
 * disk's own, its attributes, `queue`, `device`, a bound loop device's
 * `loop` and its partitions' directories; and the others, their attributes.
 * 1 with the entry's name, inode and type, or 0 past the last.
 */
static int synth_sys_block_dirent(int node, int key, int n, char *name, uint64_t *ino,
                                  uint8_t *dtype)
{
    struct devfs_disk_row row;
    const char *attr = SYSFS_IS_BLOCK(node) ? sysfs_attr(node, n) : NULL;
    int i, count = 0, looped;

    if (attr) {
        k_strncpy(name, attr, 31);
        name[31] = '\0';
        *ino = sysfs_ino(node, key, 1 + n);
        *dtype = DT_REG;
        return 1;
    }
    while (SYSFS_IS_BLOCK(node) && sysfs_attr(node, count)) {
        count++;
    }
    n -= count;
    looped = node == SYSFS_BLOCK_DISK && sysfs_block_loop(key) >= 0;
    if (n == 2 && looped) {
        k_strncpy(name, "loop", 31);
        *ino = sysfs_ino(SYSFS_BLOCK_LOOP, key, 0);
        *dtype = DT_DIR;
        return 1;
    }
    if (node == SYSFS_BLOCK_DISK && (n == 0 || n == 1)) {
        k_strncpy(name, n == 0 ? "queue" : "device", 31);
        *ino = sysfs_ino(n == 0 ? SYSFS_BLOCK_QUEUE : SYSFS_BLOCK_DEV, key, 0);
        *dtype = DT_DIR;
        return 1;
    }
    if (node != SYSFS_BLOCK && node != SYSFS_DEV_BLOCK && node != SYSFS_BLOCK_DISK) {
        return 0;
    }
    i = devfs_disk_nth(node == SYSFS_BLOCK        ? DEVFS_DISKS_WHOLE
                       : node == SYSFS_BLOCK_DISK ? key
                                                  : DEVFS_DISKS_ALL,
                       node == SYSFS_BLOCK_DISK ? n - 2 - looped : n, &row);
    if (i < 0) {
        return 0;
    }
    if (node == SYSFS_DEV_BLOCK) {
        synth_put_devno(name, row.major, row.minor);
        *ino = sysfs_ino(row.partno ? SYSFS_BLOCK_PART : SYSFS_BLOCK_DISK, i, 0xFF);
        *dtype = DT_LNK;
        return 1;
    }
    synth_name_put(name, row.name);
    *ino = sysfs_ino(row.partno ? SYSFS_BLOCK_PART : SYSFS_BLOCK_DISK, i, 0);
    *dtype = DT_DIR;
    return 1;
}

/** Give a listing the entry `what` with the inode `inode` and the type
 * `type`, and 1; or 0 when `what` is NULL, past the directory's last. */
static int synth_entry(const char *what, uint32_t inode, uint8_t type, char *name, uint64_t *ino,
                       uint8_t *dtype)
{
    if (what == NULL) {
        return 0;
    }
    synth_name_put(name, what);
    *ino = inode;
    *dtype = type;
    return 1;
}

/** The `n`th entry, past "." and "..", of row `row` of /dev's directories:
 * the rows in it present now, /dev/cpu's /dev/cpu/N, then its devices
 * present now (`devfs_subdir_dirent`), as `synth_entry` gives one. */
static int synth_dev_dir_dirent(int row, int n, char *name, uint64_t *ino, uint8_t *dtype)
{
    const struct synth_dev_dir *d = synth_dev_dir_at(row);
    char dn[DEVFS_NODE_NAME_MAX];
    uint32_t dino = 0;
    int i;

    for (i = 0; d && i < synth_dev_dir_count(); i++) {
        const struct synth_dev_dir *sub = synth_dev_dir_at(i);

        if (sub->parent == row && devfs_subdir_present(i) && n-- == 0) {
            return synth_entry(synth_dev_dir_leaf(sub), sub->ino, DT_DIR, name, ino, dtype);
        }
    }
    i = d && devfs_subdir_dirent(d->name, n, dn, &dino);
    return synth_entry(i ? dn : NULL, dino, DT_CHR, name, ino, dtype);
}

/** The `n`th entry of /sys/devices/system/cpu, as `synth_sys_dirent`
 * gives it: a directory for each processor, then the attributes. */
static int synth_sys_cpu_dirent(int n, char *name, uint64_t *ino, uint8_t *dtype)
{
    int key = sysfs_device_key(SYSFS_CPUN, n), dev;

    if (key >= 0) {
        name[0] = 'c';
        name[1] = 'p';
        name[2] = 'u';
        k_itoa(key, name + 3, 28, 10, false);
        *ino = sysfs_ino(SYSFS_CPUN, key, 0);
        *dtype = DT_DIR;
        return 1;
    }
    for (dev = 0; sysfs_device_key(SYSFS_CPUN, dev) >= 0; dev++) {
    }
    n -= dev;
    return synth_entry(sysfs_attr(SYSFS_CPU, n), sysfs_ino(SYSFS_CPU, 0, 1 + n), DT_REG, name, ino,
                       dtype);
}

/**
 * The `n`th entry of a processor's directory `node`, SYSFS_CPUN, of its
 * caches', SYSFS_CPU_CACHE, or of a directory of attribute files, whose
 * key is `key`, as `synth_sys_dirent` gives it: a processor's `topology`
 * and, when it describes its caches, `cache`; a directory `indexM` for each
 * cache; and the attributes `sysfs_attr` lists that are there, of which
 * /sys/class/dmi/id has only the fields the firmware's table holds.
 */
static int synth_sys_attr_dirent(int node, int key, int n, char *name, uint64_t *ino,
                                 uint8_t *dtype)
{
    int i;

    if (node == SYSFS_CPUN) {
        if (n == 1 && !sysfs_device_exists(SYSFS_CPU_CACHE, key)) {
            n = 2;
        }
        return synth_entry(n == 0   ? "topology"
                           : n == 1 ? "cache"
                                    : NULL,
                           sysfs_ino(n == 0 ? SYSFS_CPU_TOPOLOGY : SYSFS_CPU_CACHE, key, 0), DT_DIR,
                           name, ino, dtype);
    }
    if (node == SYSFS_CPU_CACHE) {
        if (n > 15 || !sysfs_device_exists(SYSFS_CPU_CACHE_INDEX, key << 4 | n)) {
            return 0;
        }
        k_strncpy(name, "index", 31);
        k_itoa(n, name + 5, 26, 10, false);
        *ino = sysfs_ino(SYSFS_CPU_CACHE_INDEX, key << 4 | n, 0);
        *dtype = DT_DIR;
        return 1;
    }
    for (i = 0; sysfs_attr(node, i); i++) {
        if (sysfs_attr_present(node, i) && n-- == 0) {
            break;
        }
    }
    return synth_entry(sysfs_attr(node, i), sysfs_ino(node, key, 1 + i), DT_REG, name, ino, dtype);
}

/**
 * The `n`th entry of the radio directory `node` of /sys, whose radio or
 * switch is `key`, as `synth_sys_dirent` gives it: /sys/class/ieee80211 a
 * directory for each radio, a radio's its attributes and `device`, the
 * device its `driver` link and the driver's directory, which is empty,
 * /sys/class/rfkill a directory for each switch, and a switch's its
 * attributes and a `device` link to its radio, or to itself when it has none.
 */
static int synth_sys_radio_dirent(int node, int key, int n, char *name, uint64_t *ino,
                                  uint8_t *dtype)
{
    int i;

    if (node == SYSFS_CLASS_IEEE80211) {
        const struct wlan *wlan;
        int phy;

        rcu_read_lock();
        wlan = net_ns_seen() ? wlan_at((unsigned)n) : 0;
        phy = wlan ? (int)wlan->radio->index : -1;
        rcu_read_unlock();
        if (phy < 0)
            return 0;
        k_memcpy(name, "phy", 3);
        k_itoa(phy, name + 3, 29, 10, 0);
        *ino = sysfs_ino(SYSFS_WLAN_PHY, phy, 0);
        *dtype = DT_DIR;
        return 1;
    }
    if (node == SYSFS_WLAN_PHY) {
        for (i = 0; sysfs_attr(node, i); ++i) {
            if (n == i)
                return synth_entry(sysfs_attr(node, i), sysfs_ino(node, key, i + 1), DT_REG, name,
                                   ino, dtype);
        }
        return synth_entry(n == i ? "device" : NULL, sysfs_ino(SYSFS_WLAN_DEVICE, key, 0), DT_DIR,
                           name, ino, dtype);
    }
    if (node == SYSFS_WLAN_DEVICE) {
        return synth_entry(n == 0   ? "driver"
                           : n == 1 ? sysfs_wlan_driver(key)
                                    : NULL,
                           sysfs_ino(SYSFS_WLAN_DRIVER, key, 0), n ? DT_DIR : DT_LNK, name, ino,
                           dtype);
    }
    if (node == SYSFS_CLASS_RFKILL) {
        int index = rfkill_nth(n);
        if (index < 0)
            return 0;
        k_memcpy(name, "rfkill", 6);
        k_itoa(index, name + 6, 26, 10, 0);
        *ino = sysfs_ino(SYSFS_RFKILL, index, 0);
        *dtype = DT_DIR;
        return 1;
    }
    if (node == SYSFS_RFKILL) {
        if (sysfs_attr(node, n))
            return synth_entry(sysfs_attr(node, n), sysfs_ino(node, key, 1 + n), DT_REG, name, ino,
                               dtype);
        return synth_entry(n == RFKILL_ATTRS ? "device" : NULL,
                           rfkill_phy(key) >= 0 ? sysfs_ino(SYSFS_WLAN_PHY, rfkill_phy(key), 2)
                                                : sysfs_ino(SYSFS_RFKILL, key, 0xFF),
                           DT_LNK, name, ino, dtype);
    }
    return 0;
}

/**
 * The `n`th entry of the /sys directory `node` of the PCI or USB bus, as
 * `synth_sys_dirent` gives it: a device's uevent, and a PCI function's
 * config after it, its `subsystem` and the directory of each USB device of
 * the controller it is; a link for each device in the bus's `devices`, and
 * a directory for each PCI function in /sys/devices/pci0000:00. 0 past the
 * last and for any other node.
 */
static int synth_sys_bus_dirent(int node, int key, int n, char *name, uint64_t *ino, uint8_t *dtype)
{
    int dev, links, attr, i;

    if (node == SYSFS_PCI_DEVICE) {
        for (attr = 0; attr < SYSFS_PCI_ATTRS; attr++) {
            if (!sysfs_pci_attr(attr) || !sysfs_pci_attr_present(key, attr)) {
                continue;
            }
            if (n-- == 0) {
                return synth_entry(sysfs_pci_attr(attr), sysfs_ino(node, key, 1 + attr), DT_REG,
                                   name, ino, dtype);
            }
        }
        if (n-- == 0) {
            return synth_entry("subsystem", sysfs_ino(SYSFS_BUS_PCI, 0, 2), DT_LNK, name, ino,
                               dtype);
        }
        for (i = 0; (dev = sysfs_device_key(SYSFS_USB_DEVICE, i)) >= 0; i++) {
            if (sysfs_usb_pci_key(dev) == key && n-- == 0) {
                synth_sys_device_name(SYSFS_USB_DEVICE, dev, name, 32);
                *ino = sysfs_ino(SYSFS_USB_DEVICE, dev, 0);
                *dtype = DT_DIR;
                return 1;
            }
        }
        return 0;
    }
    if (node == SYSFS_USB_DEVICE) {
        return synth_entry(n == 0 ? "uevent" : NULL, sysfs_ino(node, key, 1), DT_REG, name, ino,
                           dtype);
    }
    links = node == SYSFS_PCI_LINKS || node == SYSFS_USB_LINKS;
    if (!links && node != SYSFS_PCI_ROOT) {
        return 0;
    }
    dev = node == SYSFS_USB_LINKS ? SYSFS_USB_DEVICE : SYSFS_PCI_DEVICE;
    key = sysfs_device_key(dev, n);
    if (key < 0) {
        return 0;
    }
    synth_sys_device_name(dev, key, name, 32);
    *ino = sysfs_ino(dev, key, links ? 2 : 0);
    *dtype = links ? DT_LNK : DT_DIR;
    return 1;
}

/**
 * The `n`th entry of the fixed /sys directory `node`, whose device is `key`:
 * its name, inode and type, and 1, or 0 past the last. The fixed
 * directories hold the next ones down, a bus's `devices` a link for each
 * device, /sys/devices/pci0000:00 a directory for each PCI function, a
 * controller's function one for each of its USB devices, a device's
 * directory its uevent, a processor's its `topology`, /sys/class/net its
 * interfaces and /sys/class/backlight its backlights, each with its
 * attributes.
 */
static int synth_sys_fixed_dirent(int node, int key, int n, char *name, uint64_t *ino,
                                  uint8_t *dtype)
{
    static const struct {
        int node;
        const char *name;
        int child;
    } fixed[] = {{SYSFS_ROOT, "bus", SYSFS_BUS},
                 {SYSFS_ROOT, "devices", SYSFS_DEVICES},
                 {SYSFS_BUS, "pci", SYSFS_BUS_PCI},
                 {SYSFS_BUS, "usb", SYSFS_BUS_USB},
                 {SYSFS_BUS_PCI, "devices", SYSFS_PCI_LINKS},
                 {SYSFS_BUS_USB, "devices", SYSFS_USB_LINKS},
                 {SYSFS_DEVICES, "pci0000:00", SYSFS_PCI_ROOT},
                 {SYSFS_DEVICES, "system", SYSFS_SYSTEM},
                 {SYSFS_SYSTEM, "cpu", SYSFS_CPU},
                 {SYSFS_SYSTEM, "memory", SYSFS_MEMORY},
                 {SYSFS_MEMORY, "memory0", SYSFS_MEMORY0},
                 {SYSFS_ROOT, "class", SYSFS_CLASS},
                 {SYSFS_ROOT, "power", SYSFS_POWER},
                 {SYSFS_CLASS, "backlight", SYSFS_CLASS_BACKLIGHT},
                 {SYSFS_CLASS, "net", SYSFS_CLASS_NET},
                 {SYSFS_CLASS, "ieee80211", SYSFS_CLASS_IEEE80211},
                 {SYSFS_CLASS, "rfkill", SYSFS_CLASS_RFKILL},
                 {SYSFS_CLASS, "rtc", SYSFS_CLASS_RTC},
                 {SYSFS_CLASS_RTC, "rtc0", SYSFS_RTC0},
                 {SYSFS_RTC0, "device", SYSFS_RTC_DEVICE},
                 {SYSFS_RTC_DEVICE, "power", SYSFS_RTC_POWER},
                 {SYSFS_ROOT, "block", SYSFS_BLOCK},
                 {SYSFS_ROOT, "dev", SYSFS_DEV},
                 {SYSFS_DEV, "block", SYSFS_DEV_BLOCK},
                 {SYSFS_DEV, "char", SYSFS_DEV_CHAR},
                 {SYSFS_ROOT, "kernel", SYSFS_KERNEL},
                 {SYSFS_KERNEL, "debug", SYSFS_KERNEL_DEBUG},
                 {SYSFS_KERNEL, "mm", SYSFS_KERNEL_MM},
                 {SYSFS_KERNEL_MM, "transparent_hugepage", SYSFS_THP},
                 {SYSFS_THP, "khugepaged", SYSFS_THP_KHUGEPAGED},
                 {SYSFS_CLASS, "drm", SYSFS_CLASS_DRM},
                 {SYSFS_DEVICES, "platform", SYSFS_PLATFORM},
                 {SYSFS_BUS, "platform", SYSFS_BUS_PLATFORM},
                 {SYSFS_BUS_PLATFORM, "devices", SYSFS_PLATFORM_LINKS},
                 {SYSFS_SYSTEM, "node", SYSFS_NODE},
                 {SYSFS_NODE, "node0", SYSFS_NODE0},
                 {SYSFS_SYSTEM, "clocksource", SYSFS_CLOCKSOURCE},
                 {SYSFS_CLOCKSOURCE, "clocksource0", SYSFS_CLOCKSOURCE0},
                 {SYSFS_CLASS, "dmi", SYSFS_CLASS_DMI},
                 {SYSFS_CLASS_DMI, "id", SYSFS_DMI_ID}};
    int i;

    for (i = 0; i < (int)(sizeof(fixed) / sizeof(fixed[0])); i++) {
        if (fixed[i].node == node && n-- == 0) {
            return synth_entry(fixed[i].name, sysfs_ino(fixed[i].child, 0, 0), DT_DIR, name, ino,
                               dtype);
        }
    }
    if (node == SYSFS_CLASS_NET || node == SYSFS_NET_IF || node == SYSFS_NET_STATS) {
        return synth_sys_net_dirent(node, key, n, name, ino, dtype);
    }
    if (SYSFS_IS_RADIO(node)) {
        return synth_sys_radio_dirent(node, key, n, name, ino, dtype);
    }
    if (node == SYSFS_CLASS_BACKLIGHT) {
        return synth_entry(backlight_name(n), sysfs_ino(SYSFS_BACKLIGHT, n, 0), DT_DIR, name, ino,
                           dtype);
    }
    if (node == SYSFS_BLOCK || node == SYSFS_DEV_BLOCK || SYSFS_IS_BLOCK(node)) {
        return synth_sys_block_dirent(node, key, n, name, ino, dtype);
    }
    if (node == SYSFS_CPU) {
        return synth_sys_cpu_dirent(n, name, ino, dtype);
    }
    if (node == SYSFS_CPUN || node == SYSFS_CPU_CACHE || sysfs_attr(node, 0)) {
        return synth_sys_attr_dirent(node, key, n, name, ino, dtype);
    }
    if (node >= SYSFS_REG) {
        return 0;
    }
    return synth_sys_bus_dirent(node, key, n, name, ino, dtype);
}

/**
 * The `n`th entry of the /sys directory `node` of device `key`: first the
 * entries drivers added below it (sysfs.h), in the order of their slots,
 * then the fixed directory's own (`synth_sys_fixed_dirent`); a registered
 * directory has only the first. Its name, inode and type, and 1, or 0 past
 * the last.
 */
static int synth_sys_dirent(int node, int key, int n, char *name, uint64_t *ino, uint8_t *dtype)
{
    int anchor = node == SYSFS_REG ? key : sysfs_anchor_find(node, key);
    struct sysfs_entry e;
    int h = sysfs_node_entry(anchor, n, &e);

    if (h) {
        return synth_entry(e.name, sysfs_ino(SYSFS_REG, h, 0),
                           e.kind == SYSFS_NODE_ATTR   ? DT_REG
                           : e.kind == SYSFS_NODE_LINK ? DT_LNK
                                                       : DT_DIR,
                           name, ino, dtype);
    }
    return node == SYSFS_REG ? 0 : synth_sys_fixed_dirent(node, key, n - e.count, name, ino, dtype);
}

/**
 * Entry `n` of /proc/net, or with `stat` of /proc/net/stat: 1 with its name,
 * inode and type, or 0 past the last. /proc/net has dev, route, arp and tcp,
 * then the files `synth_net_file` gives, then the directory `stat`, which
 * has rt_cache and arp_cache.
 */
static int synth_net_dirent(int stat, int n, char *name, uint64_t *ino, uint8_t *dtype)
{
    static const char *const netfiles[] = {"dev", "route", "arp", "tcp"};
    int count = (int)(sizeof(netfiles) / sizeof(netfiles[0]));
    const char *entry;

    if (stat) {
        if (n > 1) {
            return 0;
        }
        k_strncpy(name, n == 0 ? "rt_cache" : "arp_cache", 31);
        *dtype = DT_REG;
        *ino = procfs_ino_net(n == 0 ? SYNTH_PROC_NETSTAT_RT : SYNTH_PROC_NETSTAT_ARP);
        return 1;
    }
    entry = n < count ? netfiles[n] : synth_net_name(synth_net_file(n - count));
    if (!entry && n > count && synth_net_file(n - count - 1)) {
        k_strncpy(name, "stat", 31);
        *dtype = DT_DIR;
        *ino = procfs_ino_netstatdir();
        return 1;
    }
    if (!entry) {
        return 0;
    }
    k_strncpy(name, entry, 31);
    *dtype = DT_REG;
    if (n == 0) {
        *ino = procfs_ino_netdev();
    } else if (n == 1) {
        *ino = procfs_ino_netroute();
    } else if (n == 2) {
        *ino = procfs_ino_netarp();
    } else if (n == 3) {
        *ino = procfs_ino_nettcp();
    } else {
        *ino = procfs_ino_net(synth_net_file(n - count));
    }
    return 1;
}

/** Entry `n` of /proc/sysvipc: its three files. */
static int synth_sysvipc_dirent(int n, char *name, uint64_t *ino, uint8_t *dtype)
{
    const char *entry = synth_sysvipc_name(SYNTH_PROC_SYSVIPC + n);

    if (!entry) {
        return 0;
    }
    k_strncpy(name, entry, 31);
    *dtype = DT_REG;
    *ino = procfs_ino_sysvipc(SYNTH_PROC_SYSVIPC + n);
    return 1;
}

/** The `n`th entry of the root of the devfs mount `dev` past "." and "..",
 * as `synth_dirent_at` lists it: the named mounts on `dev`, the descriptors'
 * links, the directories of synthfs's table present now and the devices of
 * devfs. A fresh devtmpfs lists none of the system /dev's named mounts, as
 * its lookup (`vfs_leaf_mount`) finds none of them. */
static int synth_dev_dirent(const struct vfs_mount *dev, int n, char *name, uint64_t *ino,
                            uint8_t *dtype)
{
    char dn[DEVFS_NODE_NAME_MAX];
    uint32_t dino = 0;
    uint32_t dmode = 0;
    uint64_t mino = 0;
    int i, named = 0;

    while (dev && vfs_named_mount(dev, named, NULL, NULL)) {
        named++;
    }
    if (n < named && vfs_named_mount(dev, n, dn, &mino)) {
        synth_name_put(name, dn);
        *ino = mino;
        *dtype = DT_DIR;
        return 1;
    }
    n -= named;
    if (n < 4) {
        static const char *const fdnames[] = {"fd", "stdin", "stdout", "stderr"};
        struct kstat fst;
        struct vpath fvp;

        k_memset(&fvp, 0, sizeof(fvp));
        fvp.pid = SYNTH_PID_SELF;
        fvp.kind = n == 0 ? VNODE_PROC_FD_DIR : VNODE_PROC_FD_LINK;
        fvp.procfd = n - 1;
        for (i = 0; fdnames[n][i]; i++) {
            name[i] = fdnames[n][i];
        }
        name[i] = '\0';
        *ino = synth_stat_node(&fvp, &fst, 0, 0) == 0 ? fst.st_ino : 1u;
        *dtype = n == 0 ? DT_DIR : DT_LNK;
        return 1;
    }
    n -= 4;
    for (i = 0; i < synth_dev_dir_count(); i++) {
        if (synth_dev_dir_at(i)->parent < 0 && devfs_subdir_present(i) && n-- == 0) {
            synth_name_put(name, synth_dev_dir_at(i)->name);
            *ino = synth_dev_dir_at(i)->ino;
            *dtype = DT_DIR;
            return 1;
        }
    }
    if (!devfs_dirent(n, dn, &dino)) {
        return 0;
    }
    synth_name_put(name, dn);
    *ino = dino;
    (void)devfs_stat(dn, &dmode, NULL, NULL);
    *dtype = (uint8_t)VFS_DT_OF(dmode);
    return 1;
}

/* Where the entries root made in a directory of /dev begin in its listing, past
 * any number of those of the tables: the entry of the id N is at
 * DEV_MADE_AT + N (`devtree_dirent`), so that one removed does not move those
 * after it. */
#define DEV_MADE_AT 0x10000

/** Whether the entry of a listing's name is as long as one of devtree's. */
typedef char dirent_name_fits[SYNTH_DIRENT_NAME >= DEVTREE_NAME ? 1 : -1];

/**
 * The entry at the place `*pos`, past those of "." and "..", or the next one,
 * of the directory of /dev that `sd` is: the root of the devfs mount `dev`
 * (VNODE_DEV_DIR), the directory of its table in `sd->pid` (VNODE_DEV_SUBDIR)
 * or the directory made under /dev that `sd->pid` is (VNODE_DEV_MADE). First
 * the entries `synth_dev_dirent` or `synth_dev_dir_dirent` gives, then those
 * root made there. 1 with the entry's place in `*pos`, or 0 past the last.
 */
static int synth_dev_any_dirent(const struct synth_dir *sd, const struct vfs_mount *dev, int *pos,
                                char *name, uint64_t *ino, uint8_t *dtype)
{
    uint32_t mino;
    int row = sd->kind == VNODE_DEV_SUBDIR ? sd->pid : -1;
    int made = sd->kind == VNODE_DEV_MADE, n = *pos - 2, id;

    if (!made && n < DEV_MADE_AT &&
        (row >= 0 ? synth_dev_dir_dirent(row, n, name, ino, dtype)
                  : synth_dev_dirent(dev, n, name, ino, dtype))) {
        return 1;
    }
    id = devtree_dirent(made       ? sd->pid
                        : row >= 0 ? DEVTREE_ROW(row)
                                   : DEVTREE_ROOT,
                        n - DEV_MADE_AT, name, &mino, dtype);
    if (id == 0) {
        return 0;
    }
    *pos = DEV_MADE_AT + id + 2;
    *ino = mino;
    return 1;
}

/** The `n`-th entry of the directory of the instance `pts` of devpts: a
 * mounted one's `ptmx`, then each slave whose master is open, by its
 * number. 1, or 0 past the last. */
static int synth_pts_dirent(int pts, int n, char *name, uint64_t *ino, uint8_t *dtype)
{
    int mounted = pts != 0;
    int at = n < mounted ? 0 : pts_nth(pts, n - mounted);

    if (at < 0) {
        return 0;
    }
    *ino = n < mounted ? PTS_INO_PTMX : PTS_INO_BASE + (uint32_t)at;
    *dtype = DT_CHR;
    if (n < mounted) {
        synth_name_put(name, "ptmx");
    } else {
        synth_u32_str(name, (uint32_t)at);
    }
    return 1;
}

/* The entries of /proc before its processes: name, inode and type. */
static const struct {
    const char *name;
    uint32_t (*inode)(void);
    uint8_t type;
} synth_proc_globals[] = {{"cmdline", procfs_ino_cmdline, DT_REG},
                          {"disk", procfs_ino_disk, DT_REG},
                          {"uptime", procfs_ino_uptime, DT_REG},
                          {"stat", procfs_ino_statsys, DT_REG},
                          {"meminfo", procfs_ino_meminfo, DT_REG},
                          {"cpuinfo", procfs_ino_cpuinfo, DT_REG},
                          {"loadavg", procfs_ino_loadavg, DT_REG},
                          {"diskstats", procfs_ino_diskstats, DT_REG},
                          {"version", procfs_ino_version, DT_REG},
                          {"partitions", procfs_ino_partitions, DT_REG},
                          {"vmstat", procfs_ino_vmstat, DT_REG},
                          {"slabinfo", procfs_ino_slabinfo, DT_REG},
                          {"swaps", procfs_ino_swaps, DT_REG},
                          {"locks", procfs_ino_locks, DT_REG},
#ifdef RACH2_LOCKDEP
                          {"lockdep", procfs_ino_lockdep, DT_REG},
                          {"lockdep_stats", procfs_ino_lockdep_stats, DT_REG},
#endif
                          {"mounts", procfs_ino_mounts, DT_REG},
                          {"net", procfs_ino_netdir, DT_DIR},
                          {"sysvipc", procfs_ino_sysvipcdir, DT_DIR},
                          {"irq", procfs_ino_irqdir, DT_DIR},
                          {"acpi", procfs_ino_acpidir, DT_DIR},
                          {"fs", procfs_ino_fsdir, DT_DIR},
                          {"pressure", procfs_ino_pressuredir, DT_DIR},
                          {"asound", procfs_ino_asounddir, DT_DIR},
                          {"bus", procfs_ino_busdir, DT_DIR},
                          {"sys", procfs_ino_sysdir, DT_DIR},
                          {"self", procfs_ino_self, DT_LNK},
                          {"thread-self", procfs_ino_thread_self, DT_LNK},
                          {"usb", procfs_ino_usb, DT_REG},
                          {"loop", procfs_ino_loop, DT_REG},
                          {"console", procfs_ino_console, DT_REG},
                          {"audio", procfs_ino_audio, DT_REG},
                          {"interrupts", procfs_ino_interrupts, DT_REG},
                          {"filesystems", procfs_ino_filesystems, DT_REG},
                          {"devices", procfs_ino_devices, DT_REG}};

/**
 * List /proc/asound, `card` -1, whose cards file is there always and a
 * cardK directory for each card there, or cardK, `card` K, with its id and
 * the HDMI card's ELD files (audio/asound.h).
 */
static int synth_asound_dirent(int card, int n, char *name, uint64_t *ino, uint8_t *dtype)
{
    char entry[24];
    int file;

    if (card < 0) {
        if (n == 0) {
            return synth_entry("cards", procfs_ino_asound(ASOUND_CARDS, -1), DT_REG, name, ino,
                               dtype);
        }
        if (n - 1 >= asound_card_count()) {
            return 0;
        }
        k_memcpy(entry, "card", 4);
        entry[4] = (char)('0' + (n - 1) % 10);
        entry[5] = '\0';
        return synth_entry(entry, procfs_ino_asound(-1, n - 1), DT_DIR, name, ino, dtype);
    }
    file = asound_entry(card, n);
    if (file < 0 || asound_name(file, entry, (int)sizeof(entry)) != 0) {
        return 0;
    }
    return synth_entry(entry, procfs_ino_asound(file, card), DT_REG, name, ino, dtype);
}

/** List /proc/bus, `dir` -1, which has input, or input, `dir` 0, which has
 * devices and handlers (evdev.h). */
static int synth_bus_dirent(int dir, int n, char *name, uint64_t *ino, uint8_t *dtype)
{
    if (dir < 0) {
        return synth_entry(n == 0 ? "input" : NULL, procfs_ino_bus(-1, 0), DT_DIR, name, ino,
                           dtype);
    }
    return synth_entry(n == EVDEV_PROC_DEVICES    ? "devices"
                       : n == EVDEV_PROC_HANDLERS ? "handlers"
                                                  : NULL,
                       procfs_ino_bus(n, 0), DT_REG, name, ino, dtype);
}

/** List one message directory, the live message numbers, or the fixed
 * files of /proc/acpi, /proc/fs, /proc/asound and /proc/bus. */
static int synth_small_proc_dirent(const struct synth_dir *sd, int n, char *name, uint64_t *ino,
                                   uint8_t *dtype)
{
    int v, seen = 0;

    if (sd->kind == VNODE_PROC_ACPI_DIR) {
        return synth_entry(n == 0 ? "call" : NULL, procfs_ino_acpicall(), DT_REG, name, ino, dtype);
    }
    if (sd->kind == VNODE_PROC_FS_DIR) {
        return synth_entry(n == 0 ? "lockwait" : NULL, procfs_ino_lockwait(), DT_REG, name, ino,
                           dtype);
    }
    if (sd->kind == VNODE_PROC_PRESSURE_DIR) {
        static const char *const names[] = {"io", "memory", "cpu"};

        return synth_entry(n >= 0 && n < 3 ? names[n] : NULL, procfs_ino_pressure(n), DT_REG, name,
                           ino, dtype);
    }
    if (sd->kind == VNODE_PROC_ASOUND_DIR) {
        return synth_asound_dirent(sd->pid, n, name, ino, dtype);
    }
    if (sd->kind == VNODE_PROC_BUS_DIR) {
        return synth_bus_dirent(sd->pid, n, name, ino, dtype);
    }
    if (sd->pid >= 0) {
        return synth_entry(n == 0   ? "smp_affinity"
                           : n == 1 ? "effective_affinity"
                                    : NULL,
                           procfs_ino_irq(sd->pid, n + 1), DT_REG, name, ino, dtype);
    }
    for (v = 0; v < 256; v++) {
        if (procfs_irq_exists(v) && seen++ == n) {
            synth_u32_str(name, (uint32_t)v);
            *ino = procfs_ino_irq(v, 0);
            *dtype = DT_DIR;
            return 1;
        }
    }
    return 0;
}

/**
 * The entry at position `*pos` of a synthetic directory, from the directory
 * descriptor's record `sd`, its kind, pid and tid: fills name/ino/dtype and
 * returns 1, or 0 past the end. "." and ".." are at 0 and 1 of every
 * directory. The n-th entry is at position n, except in a process's `fd` and
 * `fdinfo` directories, where a descriptor is at its number plus 2
 * (`synth_proc_dirent`), and in /proc, where a process is at its number after
 * the places of all the files (`procfs_next_pid`): there the entry is the
 * first at `*pos` or after it, and `*pos` is set to the position of the entry
 * given.
 *
 * /dev, the root of the devfs mount `dev`, NULL outside it
 * (`synth_dev_mount`), lists first the mounts that
 * stand on `dev` by name, /dev/shm; then
 * `log`, the link to the syslog daemon's socket; then the caller's
 * descriptors, `fd` and the three standard ones (`synth_classify`), each
 * with the inode lstat reports for it; then the directories of synthfs's
 * table present now (`devfs_subdir_present`); then the devices
 * `devfs_dirent` gives, with the registry's inodes. `devfs_dirent` skips a
 * device that is absent, so a device after an absent one is still listed,
 * and a directory of the table lists its devices present in the same way.
 * Each directory of /dev lists after these the entries root made in it, and
 * sets `*pos` to the entry's place (`synth_dev_any_dirent`), and a directory
 * root made lists those alone.
 * `name` has room for SYNTH_DIRENT_NAME bytes.
 * /dev/pts has an entry for each allocated pseudoterminal
 * (`synth_pts_dirent`); /proc/acpi has `call`; a directory of /proc/sys has
 * the entries of the table under it; and /proc has its files, those of them
 * a mount with subset=pid keeps alone, then a directory for each process the
 * mount does not hide. The other directories have functions of their own.
 */
static int synth_dirent_at(const struct synth_dir *sd, const struct vfs_mount *dev, int *pos,
                           char *name, uint64_t *ino, uint8_t *dtype)
{
    int kind = sd->kind;
    int n = *pos;

    if (n == 0) {
        name[0] = '.';
        name[1] = '\0';
        *ino = 1;
        *dtype = DT_DIR;
        return 1;
    }
    if (n == 1) {
        name[0] = '.';
        name[1] = '.';
        name[2] = '\0';
        *ino = 1;
        *dtype = DT_DIR;
        return 1;
    }
    n -= 2;

    if (kind == VNODE_DEV_DIR || kind == VNODE_DEV_SUBDIR || kind == VNODE_DEV_MADE) {
        return synth_dev_any_dirent(sd, dev, pos, name, ino, dtype);
    }
    switch (kind) {
    case VNODE_PROC_IRQ_DIR:
    case VNODE_PROC_ACPI_DIR:
    case VNODE_PROC_FS_DIR:
    case VNODE_PROC_PRESSURE_DIR:
    case VNODE_PROC_ASOUND_DIR:
    case VNODE_PROC_BUS_DIR:
        return synth_small_proc_dirent(sd, n, name, ino, dtype);
    default:
        break;
    }
    if (kind == VNODE_PTS_DIR) {
        return synth_pts_dirent(sd->view.pts, n, name, ino, dtype);
    }
    if (kind == VNODE_SYS_DIR) {
        return synth_sys_dirent(sd->pid, sd->tid, n, name, ino, dtype);
    }
    if (kind == VNODE_PROC_SYS_DIR) {
        char room[NETDEV_NAME_SIZE];
        const char *entry;
        int i;

        do { /* an interface that goes before it is named is not the `n`th */
            i = synth_sys_nth(sd->pid, n);
            entry = i < 0 ? NULL : synth_sys_name(i, room);
        } while (entry && entry[0] == '\0');
        return !entry ? 0
                      : synth_entry(entry, procfs_ino_sys(i), synth_sys_text(i) ? DT_REG : DT_DIR,
                                    name, ino, dtype);
    }
    if (kind == VNODE_PROC_SYSVIPC_DIR) {
        return synth_sysvipc_dirent(n, name, ino, dtype);
    }
    if (kind == VNODE_PROC_NET_DIR || kind == VNODE_PROC_NET_STAT_DIR) {
        return synth_net_dirent(kind == VNODE_PROC_NET_STAT_DIR, n, name, ino, dtype);
    }
    if (kind == VNODE_PROC_DIR) {
        const int globals = (int)(sizeof(synth_proc_globals) / sizeof(synth_proc_globals[0]));
        int count = 0, i;

        for (i = 0; n < globals && i < globals; i++) {
            if (sd->view.only_pids && !synth_proc_of_pids(synth_proc_globals[i].name)) {
                continue;
            }
            if (count++ == n) {
                synth_name_put(name, synth_proc_globals[i].name);
                *dtype = synth_proc_globals[i].type;
                *ino = synth_proc_globals[i].inode();
                return 1;
            }
        }
        {
            uint32_t number = n > globals ? (uint32_t)(n - globals) : 0;
            int pid = procfs_next_pid(&number, &sd->view);
            struct vpath vp;

            if (pid < 0) {
                return 0;
            }
            *pos = 2 + globals + (int)number;
            synth_u32_str(name, number);
            vp.kind = VNODE_PROC_PID;
            vp.tid = 0;
            *ino = procfs_ino_node(&vp, pid);
            *dtype = DT_DIR;
            return 1;
        }
    }
    if (kind == VNODE_PROC_PID || kind == VNODE_PROC_TASK_DIR || kind == VNODE_PROC_FD_DIR ||
        kind == VNODE_PROC_NS_DIR || kind == VNODE_PROC_FDINFO_DIR) {
        int found = synth_proc_dirent(sd, &n, name, ino, dtype);

        *pos = n + 2;
        return found;
    }
    return 0;
}

/* The directory record layouts: native 64-bit, i386, and old readdir. */
#define DIRENT_NATIVE 0
#define DIRENT_COMPAT 1
#define DIRENT_OLD    2

/* The bytes that hold any one record, and those a listing collects before it
 * copies them out (`getdents_fill`). */
#define DIRENT_BYTES (VFS_NAME_MAX + SYNTH_DIRENT_NAME + 32)
#define DIRENT_BATCH 4096u

/* One record, aligned for the native layout. */
union dirent_record {
    struct linux_dirent64 native;
    uint8_t bytes[DIRENT_BYTES];
};

/**
 * Build the record of the directory entry `de` in `format` at `out`, in kernel
 * memory with room for `count` bytes and aligned to 8: a native
 * `linux_dirent64`, an i386 `linux_dirent` with
 * the type in its last byte, or an old readdir `old_linux_dirent`, whose
 * length field holds the name's length. `here` is the description's offset
 * at the entry and `next` the one past it; old readdir's offset field takes
 * the former and getdents' d_off the latter. Returns the record's size, or
 * -EINVAL when it does not fit, or -EOVERFLOW for an inode number an i386
 * record cannot hold, with nothing written.
 */
static long dirent_make(void *out, uint32_t count, const struct vfs_dirent *de, uint64_t here,
                        uint64_t next, int format)
{
    struct linux_dirent64 *native = out;
    uint8_t *bytes = out;
    uint32_t name_len = (uint32_t)k_strlen(de->name);
    uint32_t len, word;
    uint16_t half;

    if (format == DIRENT_NATIVE) {
        len = (19u + name_len + 1u + 7u) & ~7u;
    } else {
        if (de->ino > 0xFFFFFFFFu) {
            return -EOVERFLOW;
        }
        len = format == DIRENT_OLD ? 10u + name_len + 1u : (10u + name_len + 2u + 3u) & ~3u;
    }
    if (len > count) {
        return -EINVAL;
    }
    k_memset(bytes, 0, len);
    if (format == DIRENT_NATIVE) {
        native->d_ino = de->ino;
        native->d_off = (int64_t)next;
        native->d_reclen = (uint16_t)len;
        native->d_type = (uint8_t)de->type;
        k_memcpy(native->d_name, de->name, name_len + 1u);
    } else {
        word = (uint32_t)de->ino;
        k_memcpy(bytes, &word, sizeof(word));
        word = (uint32_t)(format == DIRENT_OLD ? here : next);
        k_memcpy(bytes + 4, &word, sizeof(word));
        half = (uint16_t)(format == DIRENT_OLD ? name_len : len);
        k_memcpy(bytes + 8, &half, sizeof(half));
        k_memcpy(bytes + 10, de->name, name_len + 1u);
        if (format == DIRENT_COMPAT) {
            bytes[len - 1u] = (uint8_t)de->type;
        }
    }
    return (long)len;
}

/** Copy the record `dirent_make` builds to the user's `buf` of `count` bytes:
 * its size, its errors, or -EFAULT, with nothing written. The caller holds
 * the directory's description lock and moves its offset only after this
 * copy succeeds, so a record not copied is read again by the next call. */
static long dirent_put(char *buf, uint32_t count, const struct vfs_dirent *de, uint64_t here,
                       uint64_t next, int format)
{
    union dirent_record rec;
    long len = dirent_make(&rec, count, de, here, next, format);

    if (len > 0 && copy_to_user((void __user *)buf, rec.bytes, (uint32_t)len) != 0) {
        return -EFAULT;
    }
    return len;
}

/** The devfs mount whose root the synthetic directory `sd` of `ofd` lists:
 * the mount its open by path found, or, for a directory a followed magic
 * link opened, the caller's /dev (the system's or its namespace's copy),
 * which takes a search of the mounts. NULL for a directory outside /dev or
 * made there, whose listing asks for none. */
static const struct vfs_mount *synth_dev_mount(const struct synth_dir *sd,
                                               const struct open_file *ofd)
{
    if (sd->kind != VNODE_DEV_DIR && sd->kind != VNODE_DEV_SUBDIR) {
        return NULL;
    }
    if (ofd && ofd->synth_mnt && ofd->synth_mnt->type == &vfs_devfs_type) {
        return ofd->synth_mnt;
    }
    return vfs_mount_seen_as(vfs_mount_at(1), 0);
}

/**
 * Whether the directory `sd` is listed under the big lock: one of the
 * terminals, the vectors or the sound cards, whose tables that lock guards. The
 * others list constants, or a table under a lock of its own: the processes, a
 * process's threads and descriptors, the interfaces, the disks, the functions
 * of the PCI bus, the devices of /dev, what drivers put in /sys and what root
 * made under /dev.
 */
static int synth_list_big(const struct synth_dir *sd)
{
    switch (sd->kind) {
    case VNODE_PTS_DIR:
    case VNODE_PROC_IRQ_DIR:
    case VNODE_PROC_ASOUND_DIR:
        return 1;
    default:
        return 0;
    }
}

/**
 * getdents64, getdents or old readdir, by `format`, on the synthetic
 * directory descriptor `e`: the records of the entries `synth_dirent_at`
 * gives from the description's offset on, packed into the user buffer
 * `buf` of `count` bytes as `getdents` packs a mounted directory's, each
 * record's offset the position after its entry and the description's
 * offset moved past each record copied (`dirent_put`). Old readdir copies
 * one record and returns 1. Returns the bytes written, 0 at the end, or,
 * when the first record is not copied, `dirent_put`'s -EINVAL, -EOVERFLOW
 * or -EFAULT. The caller holds the description's lock, and the big lock for a
 * directory `synth_list_big` names, which it lets others have between two
 * entries.
 */
static int32_t synth_getdents(fd_entry_t *e, char *buf, uint32_t count, int format)
{
    static const struct synth_dir none = {VNODE_ENOENT, 0, 0, 0, {0, 0, 0, 0, 0}, {0}};
    const struct synth_dir *sd = e->priv ? (const struct synth_dir *)e->priv : &none;
    uint32_t written = 0;
    int idx = (int)e->ofd->offset;
    struct vfs_dirent de;
    uint8_t dtype;

    while (synth_dirent_at(sd, synth_dev_mount(sd, e->ofd), &idx, de.name, &de.ino, &dtype)) {
        long n;
        uint32_t flags;

        de.type = dtype;
        n = dirent_put(buf + written, count - written, &de, e->ofd->offset, (uint64_t)(idx + 1),
                       format);

        if (n < 0) {
            return written > 0 ? (int32_t)written : (int32_t)n;
        }
        written += (uint32_t)n;
        idx++;
        e->ofd->offset = idx;
        if (format == DIRENT_OLD) {
            return 1;
        }
        if (bkl_held()) {
            flags = kirq_save();
            bkl_yield();
            kirq_restore(flags);
        }
    }
    return (int32_t)written;
}

/**
 * getdents64's answer for the directory `ofd` is open on at an offset past
 * 0xFFFFFFFF, which only a type whose cursor is a byte (`dir_seeks_bytes`)
 * takes and which lies past any directory a 32-bit cursor reaches: the
 * type's `readdir` is asked at 0xFFFFFFFF all the same, so that a failed
 * mount answers -EIO and a removed directory -ENOENT, as Linux's
 * `iterate_dir` checks both before the listing's end (fs/readdir.c:105),
 * and anything else is 0, the end, with the offset kept. The caller holds
 * the description's lock.
 */
static int dir_past_end(struct open_file *ofd)
{
    struct vfs_dirent de;
    uint32_t cursor = 0xFFFFFFFFu;
    int got = vfs_readdir(ofd->vmnt, ofd->fhandle, &cursor, &de);

    return got < 0 ? got : 0;
}

/* The records of a listing that are not copied out yet. */
struct dirent_batch {
    uint8_t *bytes;
    uint32_t size, used;
    int format;
    uint64_t here; /* the offset past the last record */
    long made;     /* what `dirent_make` said of the last entry, or 0 */
};

/** The `vfs_dirent_put` of a listing: add the record of `de` to the batch
 * `arg`, or refuse it when it does not fit, cannot be told in the format, or
 * would be old readdir's second. */
static int dirent_batch_put(void *arg, const struct vfs_dirent *de, uint32_t next)
{
    struct dirent_batch *b = arg;

    if (b->format == DIRENT_OLD && b->used > 0) {
        return 1;
    }
    b->made = dirent_make(b->bytes + b->used, b->size - b->used, de, b->here, next, b->format);
    if (b->made < 0) {
        return 1;
    }
    b->used += (uint32_t)b->made;
    b->here = next;
    return 0;
}

/**
 * The listing of `getdents` for the mounted directory `ofd` is open on, into
 * the user's `buf` of `count` bytes: the bytes written, 1 for old readdir's one
 * record, 0 at the end, or, with nothing written, a negative errno. The file
 * system gives the entries of a batch in one call (`vfs_iterate`), under its
 * lock if it has one, and the batch is copied out after it, since a fault on
 * the user's buffer may itself need a file system. The description's offset
 * moves with each batch copied. With no memory for a batch each has one record.
 * The caller holds the description's lock.
 */
static long getdents_fill(struct open_file *ofd, char *buf, uint32_t count, int format)
{
    union dirent_record one;
    uint32_t cursor = (uint32_t)ofd->offset, written = 0, most, left;
    struct dirent_batch b;
    void *page;
    long rc;

    if (ofd->offset > 0xFFFFFFFFull) {
        return dir_past_end(ofd);
    }
    page = format != DIRENT_OLD && count > sizeof(one) ? kmalloc(DIRENT_BATCH) : 0;
    most = page ? DIRENT_BATCH : sizeof(one);
    b.bytes = page ? page : one.bytes;
    b.format = format;
    b.here = ofd->offset;
    do {
        left = count - written;
        b.size = left < most ? left : most;
        b.used = 0;
        b.made = 0;
        rc = vfs_iterate(ofd->vmnt, ofd->fhandle, &cursor, dirent_batch_put, &b);
        if (b.used > 0 && copy_to_user((void __user *)(buf + written), b.bytes, b.used) != 0) {
            rc = -EFAULT;
            break;
        }
        written += b.used;
        ofd->offset = b.here;
        rc = rc == 0 && b.made < 0 ? b.made : rc;
    } while (b.made < 0 && b.used > 0 && left > most);
    kfree(page);
    if (written > 0) {
        return format == DIRENT_OLD ? 1 : (long)written;
    }
    return rc;
}

/**
 * getdents64(2): the descriptor, the buffer and its size. Packs a struct
 * linux_dirent64 for each entry into the buffer from the description's
 * offset on, and moves the offset past each. A record's `d_type` is the type
 * the file system gives the entry, DT_UNKNOWN where it gives none, and never
 * DT_REG for anything but a regular file. Returns the bytes written, 0 only
 * at the end of the directory, or a negative errno: -EFAULT for a NULL or
 * bad buffer of a nonzero size; -EBADF for a descriptor that is not open,
 * is an O_PATH one, or is on a KRFFS root directory removed since
 * (`fd_node_check`); -ENOTDIR for one that is no directory; -EINVAL when the
 * first record does not fit, as for a size of 0 before the end; -EIO before
 * the root file system is mounted, or for a KRFFS root directory whose
 * header cannot be read; or, with nothing written, the file
 * system's error. A size of 0 checks no buffer, as on Linux.
 *
 * Records are built in kernel memory and copied out, those of a mounted
 * directory in batches (`getdents_fill`), and the whole buffer is checked and
 * faulted in first, so a copy part way through does not meet an unmapped page.
 * A directory of /dev, /proc or /sys lists from the process table and the
 * device registry (`synth_getdents`).
 *
 * Any other directory is read under the description's lock through its
 * type's `readdir`, whose cursor is the type's own: on the KRFFS root the
 * byte offset of the last node returned plus one, and on a mounted type
 * whatever its `readdir` keeps. An offset past 0xFFFFFFFF lies past the
 * directory's end (`dir_past_end`).
 *
 * The offset takes the cursor only with the records copied, so an entry that
 * does not fit is read again by the next call. A cursor is not a count of
 * entries: `rm -rf` reads a batch of names, unlinks them and reads again,
 * and a cursor that counted entries would skip as many survivors as the
 * first batch removed, and leave a directory rm reports as not empty
 * (tests/unlinkdirprobe.c).
 *
 * On the KRFFS root a removal moves no other node:
 * `krffs_remove_reserved_node` only widens free extents, and the allocator
 * splits a free node and does not shift a reserved one, so a listing
 * interleaved with removals sees every surviving entry once. Growing a file
 * can move its node, when the extent after it is not free and large enough
 * (`krffs_resize_reserved_node`), and a file made during a listing may take
 * the place a removed one freed; a listing in progress may miss such an
 * entry or see it twice, a concurrent change of the directory that POSIX
 * leaves unspecified.
 */
static long getdents(int fd_num, char *buf, uint32_t count, int format)
{
    fd_entry_t *entry;

    if (!current_proc) {
        return -EFAULT;
    }
    if (format == DIRENT_NATIVE && count > 0 &&
        (!buf || !user_buffer_ok((uintptr_t)buf, count, 1))) {
        return -EFAULT;
    }

    entry = fd_get(current_proc->fds, fd_num);
    if (!entry || (entry->flags & FD_FLAG_PATH)) {
        return -EBADF;
    }

    if (entry->type == FD_TYPE_SYNTH_DIR) {
        long n;

        if (!entry->ofd) {
            return -EBADF;
        }

        fd_ofd_lock(entry->ofd);
        n = synth_getdents(entry, buf, count, format);
        fd_ofd_unlock(entry->ofd);
        return n;
    }

    if (entry->type != FD_TYPE_DIR) {
        return -ENOTDIR;
    }

    if (!vfs_root_mounted()) {
        return -EIO;
    }
    {
        int rc = fd_node_check(entry);

        if (rc != 0) {
            return rc;
        }
    }

    {
        struct open_file *ofd = entry->ofd;
        long n;

        if (!ofd || !ofd->vmnt) {
            return -EBADF;
        }
        fd_ofd_lock(ofd);
        n = getdents_fill(ofd, buf, count, format);
        fd_ofd_unlock(ofd);
        return n;
    }
}

/** Take the big lock for a listing of the descriptor `fd` that needs it, and
 * say so for `file_ops_unlock`: none for a directory `file_vfs_unlocked`
 * admits, whose `readdir` fills a kernel record, as Linux's `iterate_dir` takes
 * the directory's shared lock alone (fs/readdir.c:101), nor for one of /proc or
 * /sys that `synth_list_big` does not name. */
static int getdents_lock(int fd)
{
    const fd_entry_t *e = current_proc ? fd_get(current_proc->fds, fd) : NULL;

    if (e && e->type == FD_TYPE_SYNTH_DIR && e->priv && !synth_list_big(e->priv)) {
        return 0;
    }
    return file_read_lock(e);
}

/** Read Linux's 64-bit directory records under the description lock, and the
 * big lock where `getdents_lock` takes it. */
long sys_getdents64(isr_params_t *params)
{
    int fd = (int)SC_ARG(params, 0);
    int big = getdents_lock(fd);
    long rc = getdents(fd, (char *)SC_ARG(params, 1), USER_LEN32(SC_ARG(params, 2)), DIRENT_NATIVE);

    file_ops_unlock(big);
    return rc;
}

/** Read i386 directory records, one old record when `old` is nonzero, with the
 * locks of `sys_getdents64`. */
long ksys_getdents32(int fd, uintptr_t buf, uint32_t count, int old)
{
    int big = getdents_lock(fd);
    long rc =
        getdents(fd, (char *)buf, old ? 0xFFFFFFFFu : count, old ? DIRENT_OLD : DIRENT_COMPAT);

    file_ops_unlock(big);
    return rc;
}

/**
 * dup3(2): the old descriptor, the new one and the flags. `sys_dup2`'s
 * answer, except that `oldfd` equal to `newfd` is -EINVAL, and O_CLOEXEC,
 * the one flag taken, makes the new descriptor close-on-exec; another flag
 * is -EINVAL.
 */
long sys_dup3(isr_params_t *params)
{
    int oldfd = (int)SC_ARG(params, 0);
    int newfd = (int)SC_ARG(params, 1);
    uint32_t flags = (uint32_t)SC_ARG(params, 2);
    int32_t r;

    if (oldfd == newfd) {
        return -EINVAL;
    }
    if (flags & ~(uint32_t)O_CLOEXEC) {
        return -EINVAL;
    }
    r = (int32_t)dup_to(oldfd, newfd, (flags & O_CLOEXEC) != 0);
    return r;
}

/**
 * The kernel path `path`, relative to the working directory unless it is
 * absolute, as a canonical absolute path in `buf` of VFS_PATH_MAX bytes, with
 * `*end` how it named a directory by its end and a last "." put back, as
 * `copy_path_at` does for a user path. Returns its length, or -ENOENT,
 * -ENAMETOOLONG or -ENOMEM.
 */
static int kernel_path_cwd(char *buf, const char *path, int *end)
{
    uint32_t len = (uint32_t)k_strlen(path);
    int r, outside;

    if (len == 0) {
        return -ENOENT;
    }
    if (len >= VFS_PATH_MAX) {
        return -ENAMETOOLONG;
    }
    *end = path_names_dir(path, (int)len);
    k_memcpy(buf, path, len + 1u);
    if (buf[0] != '/') {
        r = join_cwd(buf, VFS_PATH_MAX, (int)len, &outside);
        if (r < 0) {
            return r;
        }
    }
    r = canonicalize_abs(buf);
    return *end == PATH_END_DOT ? path_put_dot(buf, r) : r;
}

/**
 * The answers for the name of the socket file a bind makes, `path`, an
 * absolute canonical path that named a directory by its end as `end` says,
 * once the walk to its parent is made and before the file is: `make_dir_end`'s
 * for such an end, -EEXIST for the root (`new_name_parent`), and -EEXIST for
 * a name that exists (`new_name_taken`), before the -EROFS of a read-only
 * mount and of /dev, /proc and /sys that `open_create` would give, as on
 * Linux. 0 when the name may be made.
 */
static int32_t bind_name_check(const char *path, int end)
{
    struct vfs_ref parent;
    char leaf[VFS_NAME_MAX + 1];
    int32_t rc = new_name_parent(path, &parent, leaf, sizeof(leaf));

    if (rc == 0) {
        rc = make_dir_end(&parent, leaf, end, path);
        if (rc == 0) {
            rc = new_name_taken(&parent, leaf, path);
        }
        vfs_ref_release(&parent);
    }
    return rc;
}

/** What a bind keeps of the socket file `ref` it made: the inode number, into
 * `*ino`, and a count on the mount, with which its unmount is -EBUSY. 0, or a
 * negative errno with nothing kept. */
static int32_t socket_file_keep(const struct vfs_ref *ref, uint32_t *ino)
{
    struct vfs_stat st;
    int rc = vfs_getattr(ref->mnt, ref->node, &st);

    if (rc == 0) {
        *ino = (uint32_t)st.ino;
        vfs_mount_get(ref->mnt);
    }
    return rc;
}

/** Make the socket file that `w` names, as `fs_socket_bind` says: 0 with it in
 * `ref`, a negative errno, CALL_AGAIN when what the walk found changed, or
 * CALL_LOCKED for a name that is a mount's place or that names a directory by
 * its end, each with nothing made. */
static int32_t socket_make_in(const struct name_walk *w, uint32_t mode, struct vfs_ref *ref,
                              uint32_t *ino)
{
    int32_t rc;

    if (w->end || vfs_leaf_named(w->dir.mnt, w->dir.node, w->leaf)) {
        return CALL_LOCKED;
    }
    rc = name_present(w->dir.mnt, w->dir.node, w->leaf);
    if (rc != 0) {
        return rc == 1 ? -EEXIST : rc;
    }
    walk_gate(WALK_GATE_HANDOFF);
    ref->mnt = w->dir.mnt;
    rc = create_in(w, O_EXCL, S_IFSOCK | (mode & 07777u), &ref->node, NULL);
    if (rc == 0) {
        rc = socket_file_keep(ref, ino);
        if (rc != 0) {
            vfs_ref_put(ref);
        }
    }
    return rc;
}

/** `fs_socket_bind` for a caller without the big lock, on a type whose files
 * have locks of their own (`name_walk`): 0, a negative errno, or CALL_LOCKED
 * with nothing made, for `socket_bind_locked`. */
static int32_t socket_bind_unlocked(const char *path, uint32_t mode, struct vfs_ref *ref,
                                    uint32_t *ino)
{
    uint32_t len = (uint32_t)k_strlen(path);
    int32_t rc = CALL_AGAIN;
    struct name_walk w;
    int tries;
    char *raw;

    if (len >= VFS_PATH_MAX) {
        return -ENAMETOOLONG;
    }
    raw = path_buf_get();
    if (!raw) {
        return -ENOMEM;
    }
    k_memcpy(raw, path, len + 1u);
    vfs_seq_give_way();
    for (tries = 0; rc == CALL_AGAIN && tries < NAME_TRIES; tries++) {
        rc = name_walk(AT_FDCWD, raw, 1, &w);
        if (rc == 0) {
            rc = socket_make_in(&w, mode, ref, ino);
            name_walk_end(&w);
        }
    }
    path_buf_put(raw);
    return rc == CALL_AGAIN ? CALL_LOCKED : rc;
}

/** The second try of `fs_socket_bind`. The check's walk and the creation's are
 * one step: the creation checks under its lock that nothing has changed what a
 * path names since the check's walk (`open_create`'s `first`), and both run
 * again when something has. 0, 1 or -EEXIST for a name that exists, or another
 * negative errno. */
static int32_t socket_bind_locked(const char *path, uint32_t mode, struct vfs_ref *ref,
                                  uint32_t *ino)
{
    const void *keeps;
    char *buf = path_buf_get();
    struct vfs_stamp first;
    int end;
    int rc;

    if (!buf) {
        return -ENOMEM;
    }
    keeps = vfs_walk_keeps_mark();
again:
    vfs_walk_keeps_back(keeps);
    rc = kernel_path_cwd(buf, path, &end);
    if (rc >= 0) {
        rc = bind_name_check(buf, end);
        vfs_stamp_get(&first);
    }
    if (rc >= 0) {
        rc = open_create(buf, O_EXCL, S_IFSOCK | (mode & 07777u), ref, NULL, &first);
        if (rc == CALL_AGAIN) {
            goto again;
        }
        if (rc == 0) {
            vfs_walk_unlock(ref->mnt);
            rc = socket_file_keep(ref, ino);
            if (rc == 0) {
                vfs_leave(ref->mnt);
            } else {
                vfs_ref_release(ref);
            }
        }
    }
    path_buf_put(buf);
    return rc;
}

/**
 * Make the socket file an AF_UNIX bind names, from the working directory
 * unless the path is absolute. The file is made as O_CREAT with O_EXCL makes
 * one, with the socket type bits; the hold its creation gave is kept for the
 * socket's life, as a working directory keeps its own, and counted on the
 * mount, so an unmount of it is -EBUSY while the socket is bound. A name that
 * exists, or one that names a directory by its end, makes nothing
 * (`bind_name_check`), as on Linux: -ENOENT after a slash for a name nothing
 * has, and -EADDRINUSE, which a name that exists answers, for one that does,
 * for a last "." or "..", and for the root, before a read-only mount's -EROFS.
 * A path the one walk without the big lock does not finish has a second try
 * (`vfs_names_lock`). May sleep.
 */
int32_t fs_socket_bind(const char *path, uint32_t mode, struct vfs_ref *ref, uint32_t *ino)
{
    int32_t rc = bkl_held() ? CALL_LOCKED : socket_bind_unlocked(path, mode, ref, ino);
    int how;

    if (rc == CALL_LOCKED) {
        how = vfs_names_lock();
        rc = socket_bind_locked(path, mode, ref, ino);
        vfs_names_unlock(how);
    }
    return (rc == 1 || rc == -EEXIST) ? -EADDRINUSE : rc;
}

/** Release the node's hold and the mount's count that `fs_socket_bind`
 * kept, and with the last count unmount the mount if no live namespace sees
 * it, as the close of a description does (`vfs_desc_drop`), and like it
 * under the big lock only for a type whose `put` needs it (`ofd_end_big`,
 * fd.c). */
void fs_socket_unbind(struct vfs_ref *ref)
{
    struct vfs_mount *mnt = ref->mnt;
    int big = !vfs_mount_base(mnt)->type->reads_unlocked;

    if (big) {
        bkl_enter();
    }
    vfs_ref_put(ref);
    vfs_desc_drop(mnt);
    if (big) {
        bkl_exit();
    }
}

/** Check the file `ref` that a connect or a send names, whose inode number goes
 * into `*ino`: the type before the write permission, so that a file that is no
 * socket is -ECONNREFUSED whatever its mode. 0 or a negative errno. */
static int32_t socket_file_check(const struct vfs_ref *ref, uint32_t *ino)
{
    struct vfs_stat st;
    int32_t rc = vfs_getattr(ref->mnt, ref->node, &st);

    if (rc == 0 && (st.mode & S_IFMT) != S_IFSOCK) {
        rc = -ECONNREFUSED;
    }
    if (rc == 0) {
        rc = mnt_is_root(ref->mnt) ? (int32_t)cred_access_node((krffs_node_t *)ref->node, CRED_W, 0)
                                   : cred_access_ref(ref, CRED_W, 0);
    }
    if (rc == 0) {
        *ino = (uint32_t)st.ino;
    }
    return rc;
}

/** The walk of `fs_socket_lookup` for a caller without the big lock: 0 with the
 * file held in `ref`, a negative errno, or CALL_LOCKED for a path the walk does
 * not finish. */
static int32_t socket_walk_unlocked(const char *path, struct vfs_ref *ref)
{
    int32_t rc = CALL_AGAIN;
    struct file_walk w;
    int tries;

    for (tries = 0; rc == CALL_AGAIN && tries < NAME_TRIES; tries++) {
        rc = file_walk(AT_FDCWD, path, 1, 0, &w);
    }
    if (rc == 0) {
        *ref = w.ref;
    }
    return rc == CALL_AGAIN ? CALL_LOCKED : rc;
}

/** The second walk of `fs_socket_lookup` (`vfs_names_lock`): 0 with the file
 * held in `ref`, or a negative errno. */
static int32_t socket_walk_locked(const char *path, struct vfs_ref *ref)
{
    char *buf = path_buf_get();
    int end;
    int rc;

    if (!buf) {
        return -ENOMEM;
    }
    rc = kernel_path_cwd(buf, path, &end);
    if (rc >= 0) {
        rc = resolve_named(buf, 0, end, ref);
    }
    path_buf_put(buf);
    return rc;
}

/**
 * Find the socket file a connect or a send names, from the working
 * directory unless the path is absolute. A name that names a directory by
 * its end must reach one, so a socket file so named is -ENOTDIR, as on Linux.
 * The walk's hold on the file goes to the caller, for `fs_socket_release`, as
 * Linux's unix_find_bsd keeps its path until it has searched the table of names
 * (net/unix/af_unix.c:1212-1280 in 6.18). A path the one walk without the big
 * lock does not finish has a second try (`vfs_names_lock`). May sleep.
 */
int32_t fs_socket_lookup(const char *path, struct vfs_ref *ref, uint32_t *ino)
{
    int32_t rc = bkl_held() ? CALL_LOCKED : socket_walk_unlocked(path, ref);
    int how = VFS_NAMES_HELD;

    if (rc == CALL_LOCKED) {
        how = vfs_names_lock();
        rc = socket_walk_locked(path, ref);
    }
    if (rc == 0) {
        rc = socket_file_check(ref, ino);
        if (rc != 0) {
            fs_socket_release(ref);
        }
    }
    vfs_names_unlock(how);
    return rc;
}

void fs_socket_release(struct vfs_ref *ref)
{
    int big = vfs_mount_base(ref->mnt)->type->reads_unlocked ? 0 : big_take();

    vfs_ref_release(ref);
    big_give(big);
}

/**
 * Write a shared file mapping's bytes back: -ENODEV for a descriptor that
 * is not open on a file. It takes the mount's namespace lock, which a type
 * that moves a file's bytes needs, or the file's own on a type whose changes
 * take it (`file_locks_changes`), and not the description's lock, as
 * `fs_read_at` does.
 */
int32_t fs_write_at(fd_entry_t *e, const void *buf, uint32_t count, uint64_t off)
{
    struct open_file *ofd = e->ofd;
    struct vfs_ref file;
    int32_t n;
    int locked;

    if (e->type != FD_TYPE_FILE || !ofd || !ofd->vmnt) {
        return -ENODEV;
    }
    file.mnt = ofd->vmnt;
    file.node = ofd->vnode;
    locked = ofd->vmnt->type->ns_serialised || file_locks_changes(ofd->vmnt);
    if (locked) {
        vfs_node_lock(&file);
    }
    n = vfs_write(ofd->vmnt, ofd->fhandle, buf, count, off);
    if (locked) {
        vfs_node_unlock(&file);
    }
    return n;
}

/**
 * Read a file mapping's bytes: -ENODEV for a descriptor that is not open on
 * a file. It takes the mount's namespace lock, which a type that moves a
 * file's bytes needs, and not the description's lock: a read(2) into a
 * mapping of the file being read faults here while that lock is held.
 */
int32_t fs_read_at(fd_entry_t *e, void *buf, uint32_t count, uint64_t off)
{
    struct open_file *ofd = e->ofd;
    int32_t n;

    if (e->type != FD_TYPE_FILE || !ofd || !ofd->vmnt) {
        return -ENODEV;
    }
    if (ofd->vmnt->type->ns_serialised) {
        vfs_ns_lock(ofd->vmnt);
    }
    n = vfs_read(ofd->vmnt, ofd->fhandle, buf, count, off);
    if (ofd->vmnt->type->ns_serialised) {
        vfs_ns_unlock(ofd->vmnt);
    }
    return n;
}
