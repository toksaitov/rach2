#ifndef _FILE_H_
#define _FILE_H_

/* The operations a descriptor's object provides to the system calls. */

#include "../lib/kint.h"
#include "../lib/kuser.h"
#include "fd.h"

struct wait_queue;
struct vma;

/*
 * The operations of a descriptor's object, Linux's `struct file_operations`.
 * An object such as a pipe end, a terminal, a device or an anonymous object
 * sets `fd_entry_t.ops` to its table and `priv` to itself, and the system
 * calls call through the table; a descriptor with no table (the console, a
 * file, a socket and the other types) is dispatched on `fd_entry_t.type`.
 *
 * Any operation may be NULL: a read or write then fails with EBADF, an ioctl
 * with ENOTTY, a poll falls back to the dispatch on the type, and a close
 * has nothing to release; an mmap fails with ENODEV. The seek calls try
 * `llseek`
 * before dispatching on the descriptor type (sys/fs/Readme.md).
 */
struct file_ops {
    /* Read up to count bytes into the user buffer; bytes read (>=0) or
     * -errno. */
    int32_t (*read)(fd_entry_t *e, char __user *buf, uint32_t count);
    /* Write up to count bytes from the user buffer; bytes written or -errno. */
    int32_t (*write)(fd_entry_t *e, const char __user *buf, uint32_t count);
    /* For poll/select: return the subset of `events` ({POLLIN, POLLOUT}) ready
     * now plus any POLLHUP/POLLERR, and set *wq to the wait queue whose wake
     * signals a readiness change for this fd (NULL if always ready). It may
     * sleep to take a lock; the poll core waits for the change. */
    short (*poll)(fd_entry_t *e, short events, struct wait_queue **wq);
    /* Device/terminal control; request value and arg are the ioctl ABI. */
    int32_t (*ioctl)(fd_entry_t *e, uint32_t request, uintptr_t arg);
    /* Release the object when the last descriptor of its open file
     * description closes. */
    void (*close)(fd_entry_t *e);
    /* Map the object into `vma`, a new region that no address space holds
     * yet, after mmap checked the descriptor's access: its start is 0, its
     * end the length, its kind VM_SHARED for a shared mapping and VM_FILE
     * for a private one, and its protection and page offset the call's.
     * Give the region its backing, with a reference on the object, which
     * munmap, exec and exit drop and fork copies; a device object does it
     * with `vm_device_map` (mm/vm.h). 0, or -ENODEV for an object that
     * cannot be mapped, -EINVAL for a range outside it or a private mapping
     * it refuses, -EACCES or -EPERM for a protection or a caller it
     * refuses, or -ENOMEM. It may sleep. */
    int32_t (*mmap)(fd_entry_t *e, struct vma *vma);
    /* Seek: the offset `whence` (0 SEEK_SET, 1 SEEK_CUR, 2 SEEK_END) and
     * `offset` give, from the description's offset for SEEK_CUR. Returns
     * the new offset, which the call stores in the description, or -errno:
     * -EINVAL for a negative result or an unknown `whence`, -ESPIPE for an
     * object with no position. */
    int64_t (*llseek)(fd_entry_t *e, int64_t offset, int whence);
    /* FILE_OPS_* below; 0 for a table that leaves them out. */
    uint32_t flags;
};

/*
 * The operations are called without the big lock: `read`, `write`, `poll`,
 * `ioctl`, `close` and `llseek` of a descriptor of this table run on any
 * processor beside any other call, under the object's own locks, and so
 * does the release of its last descriptor when its description names no
 * file. The system calls take the big lock around them for every table
 * without it (`file_ops_lock`); an ioctl and a seek use the flag alone, even
 * when the description retains the inode of a device or of a file of debugfs
 * (`file_ioctl_unlocked`, `file_seek_unlocked`). Linux's `unlocked_ioctl` once
 * replaced `ioctl` under the BKL one driver at a time.
 */
#define FILE_OPS_UNLOCKED 1u

/*
 * The `poll` operation alone is called without the big lock, the others
 * with it: it names its queue and reads the object's state without the
 * lock, each word once, or under a spinlock of the object's, and takes no
 * sleeping lock, as Linux's pipe_poll and eventfd_poll read their state
 * after poll_wait (fs/pipe.c:656-705, fs/eventfd.c:118-174). poll, ppoll,
 * select and epoll_wait then scan the descriptor without the big lock.
 */
#define FILE_OPS_POLL_UNLOCKED 2u

/*
 * The `read` and `write` operations work at the description's offset and
 * move it, as a Linux file that is not a stream does, so that pread64 and
 * pwrite64 take the object, at an offset of their own (`pio_view`,
 * syscall_fs.c), and read and write hold the description while they run.
 * An object without the flag that has no other way to an offset is a
 * stream, which pread64 refuses with ESPIPE.
 */
#define FILE_OPS_POSITIONED 4u

/*
 * The `mmap` operation is called without the big lock, and takes it itself
 * for a device that needs it: it finds its object and gives the region a
 * reference to it under the object's own locks, as Linux's file operations'
 * mmap runs under the caller's mmap_lock alone. Its descriptors are a node
 * of /dev or an anonymous object, whose names need no lock
 * (`procfs_object_path`).
 */
#define FILE_OPS_MMAP_UNLOCKED 8u

/*
 * The `close` operation alone is called without the big lock, the others
 * with it, and takes it itself for a step that needs it: an open file of
 * /proc or /sys frees a record and a text of its own, which nothing else
 * reaches once its last descriptor has gone.
 */
#define FILE_OPS_ENDS_UNLOCKED 16u

/*
 * The `read` operation is called without the big lock, by read, readv and
 * pread64, and `ioctl` with it: a file of /proc or /sys makes its text under
 * the lock of its own record. The description is held across a read that moves
 * its offset, as for every object with an offset.
 */
#define FILE_OPS_READS_UNLOCKED 32u

/*
 * The `write` operation is called without the big lock, by write, writev and
 * pwrite64, and takes it itself where its data needs it, as a file of
 * /proc/sys does (`procfs_sysctl_write`).
 */
#define FILE_OPS_WRITES_UNLOCKED 64u

/*
 * The open of a device of /dev with this table is made without the big lock:
 * the `open` of a node that a driver registers (`struct devfs_node`) takes its
 * references under the driver's own locks, and the node's withdrawal waits for
 * it; that of a device of the built-in table (`devfs_open_state`) has locks of
 * its own or keeps nothing.
 */
#define FILE_OPS_OPENS_UNLOCKED 128u

/** Whether a call on `e`, and the release of its last descriptor, may run
 * without the big lock: its operations are marked FILE_OPS_UNLOCKED, it is
 * no socket, its description names no file unless it is an end of a FIFO, and
 * no operation of it moves the description's offset. The release of an end of a
 * FIFO of the KRFFS root alone takes it. */
int file_ops_unlocked(const fd_entry_t *e);

/** Whether a poll of `e` may run without the big lock: its table sets
 * FILE_OPS_POLL_UNLOCKED, `file_ops_unlocked` holds, it is a TCP socket
 * (`socket_poll`), or it has no poll operation and is no socket: the console,
 * polled under its terminal's lock (`tty_poll`), or a file, which is always
 * ready. */
int file_poll_unlocked(const fd_entry_t *e);

/** Whether `e` has an llseek operation that may run without the big lock: its
 * table sets FILE_OPS_UNLOCKED. */
int file_seek_unlocked(const fd_entry_t *e);

/** Whether `e` is the console or its ioctl dispatcher sets FILE_OPS_UNLOCKED. A
 * held device node's retained inode and offset need no lock for an ioctl. */
int file_ioctl_unlocked(const fd_entry_t *e);

/** Whether `entry` is a file or a directory, /proc's, /sys's and /dev's
 * directories among them, whose type has no request of its own, and `request`
 * none of those `fs_flags_ioctl` and `fs_clone_ioctl` may answer, so that
 * ioctl(2) is -ENOTTY by the entry alone, as a program that asks each file
 * whether it is a terminal is told. */
int fs_ioctl_none(const fd_entry_t *entry, uint32_t request);

/** Whether descriptor `e` names a regular file or a directory of a type
 * that sets `reads_unlocked`, whose reads, listings and attributes run
 * without the big lock (vfs.h). */
int file_vfs_unlocked(const fd_entry_t *e);

/** Whether descriptor `e` names a regular file that `file_vfs_unlocked`
 * admits of a type that also sets `writes_unlocked`, whose writes,
 * truncations, fallocate and syncs run without the big lock (vfs.h). */
int file_vfs_writes_unlocked(const fd_entry_t *e);

/** Take the big lock for a call on `e` unless `file_ops_unlocked` says
 * otherwise, and return whether it was taken, for `file_ops_unlock`. */
int file_ops_lock(const fd_entry_t *e);

/** `file_ops_lock` for descriptor `fd` of the caller's table, looked up and
 * held for the call (`fd_get`); a descriptor not open takes the lock, and
 * the call reports its -EBADF under it. */
int fd_call_lock(int fd);

/** Give back the big lock `file_ops_lock` took when `taken` says so. */
void file_ops_unlock(int taken);

#endif /* _FILE_H_ */
