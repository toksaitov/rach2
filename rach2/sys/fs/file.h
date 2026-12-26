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
 * `llseek` before dispatching on the descriptor type (sys/fs/Readme.md).
 *
 * The caller holds no lock: every operation may run on any processor beside
 * any other of the same object, so each takes the locks of what it uses, as
 * Linux's file operations do.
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
    /* FILE_OPS_POSITIONED, FILE_OPS_ASYNC or 0. */
    uint32_t flags;
};

/*
 * The `read` and `write` operations work at the description's offset and
 * move it, as a Linux file that is not a stream does, so that pread64 and
 * pwrite64 take the object, at an offset of their own (`pio_view`,
 * syscall_fs.c), and read and write hold the description while they run.
 * An object without the flag that has no other way to an offset is a
 * stream, which pread64 refuses with ESPIPE.
 */
#define FILE_OPS_POSITIONED 1u

/* The object sends a signal for O_ASYNC (fasync.h): its `poll` names one queue
 * for the description's life, whose wakes give the kinds of change. */
#define FILE_OPS_ASYNC 2u

/** Whether `entry` is a file or a directory, /proc's, /sys's and /dev's
 * directories among them, whose type has no request of its own, and `request`
 * none of those `fs_flags_ioctl` and `fs_clone_ioctl` may answer, so that
 * ioctl(2) is -ENOTTY by the entry alone, as a program that asks each file
 * whether it is a terminal is told. */
int fs_ioctl_none(const fd_entry_t *entry, uint32_t request);

#endif /* _FILE_H_ */
