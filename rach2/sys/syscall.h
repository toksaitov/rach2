#ifndef _SYSCALL_H_
#define _SYSCALL_H_

/* What the rest of the kernel calls in the system call layer. */

#include "irq.h"

/** Fill the dispatch table through `arch_syscall_init`, which routes the
 * architecture's system call entry to the dispatcher, and read
 * `rach2.trace=enosys` and `rach2.cycleaccount` (`sched_cycle_account`)
 * from the command line. */
void init_syscall(void);

/**
 * Whether the current thread is in a system call it made by i386's
 * convention, `int $0x80` on x86-64, as Linux's `in_compat_syscall`: a
 * handler shared by both tables asks it where the two ABIs' structures
 * differ. Always 0 on a kernel with one ABI.
 */
int in_compat_syscall(void);

/*
 * A system call a part of the kernel adds to the tables from its own files
 * (`syscall_register`), in place of a line in each architecture's fill. Its
 * numbers are Linux's, which since 5.1 are one number for every ABI
 * (io_uring_setup is 425 on each), and differ for older calls.
 */
struct syscall_def {
    const char *name; /* for the log */
    int nr_i386;      /* i386's number, which x86-64's i386 table shares; -1 for none */
    int nr_x86_64;    /* x86-64's; -1 for none */
    /* The handler of the kernel's own table. */
    syscall_fn_t native;
    /* The handler of x86-64's i386 table, for a call whose structures have
     * another layout there; NULL to take `native`, which then reads its
     * arguments as every shared handler does and asks `in_compat_syscall`
     * where the two ABIs differ. */
    syscall_fn_t compat;
};

/**
 * Put the call `def` describes in each table of this kernel that has a
 * number for it. Called at boot, after `init_syscall` and before process 1
 * runs, from a part's start (component.h). Returns 0, nothing changed on an
 * error: -EINVAL for a number past its table or a call with no number in
 * any table this kernel has, or -EEXIST for a number the table already
 * gives a handler.
 */
int syscall_register(const struct syscall_def *def);

/**
 * Deliver what the loopback backlog holds, at a return to user mode whose
 * thread's work asks for it (WORK_LOOP, which `ip_loop_put_parts` and
 * `ip_loop_drain_from` set), as Linux's sender runs the softirq it raised: the
 * drain runs over what the call put on the backlog before the program runs
 * again, unless its budgets end it first (`ip_loop_drain_from`), which
 * leaves the rest marked. The backlog is the one the thread's datagrams wait
 * on, though the thread has moved to another processor since; while another
 * processor drains that one, the return waits for it to deliver what is there.
 * It delivers in brackets of its own (net.h). Interrupts are off.
 */
void syscall_loop_drain(void);

/**
 * ioctl(2) of the request `request` with the argument `arg` on the
 * descriptor `fd`, as `sys_ioctl` answers it from a frame. The compat
 * ioctl calls it with a translated argument, a kernel buffer the thread's
 * user-copy window covers (`user_window_open`). Returns what the request
 * returns, or -errno.
 */
long ioctl_fd(int fd, uint32_t request, uintptr_t arg);

struct fd_entry;
/** The mount id and the inode number fstat gives the descriptor whose copy
 * `copy`, made by `fd_peek_hold`, the caller has, for its process's
 * /proc/PID/fdinfo/N: 0, or the error of a mounted type's getattr, which may
 * sleep. The id is 0 for an object on no mount of the table: a pipe, a
 * socket or an anonymous descriptor. */
int32_t fd_stat_ids(struct fd_entry *copy, uint32_t *mnt_id, uint64_t *ino);

struct fd_table;

struct process;

/**
 * A copy of descriptor `fd` of `p`, another process or the caller, into
 * `*out`, taken under its table's lock with what a descriptor in flight holds:
 * a reference to its description and to a socket. The owner may then close the
 * descriptor, and what the copy names stays until `fd_peek_drop`, as Linux's
 * /proc holds the file `fget_task` finds (`proc_fd_link`, fs/proc/fd.c:182) or
 * `get_file` takes under `file_lock` (`seq_show`, fs/proc/fd.c:39-46). 0, or
 * -EBADF for a descriptor that is not open, or of a process with no table.
 */
int fd_peek_hold(const struct process *p, int fd, struct fd_entry *out);

/** Give back what `fd_peek_hold` took with the copy `copy`, as the close of
 * a descriptor in flight does: the last holder of the description releases
 * its objects and ends it, as Linux's `fput` does. May sleep. */
void fd_peek_drop(struct fd_entry *copy);

struct fd_kept;
struct vfs_mount;

/**
 * Keep a copy of descriptor `fd` of `p`, as `fd_peek_hold` takes one, for
 * a mount operation that follows /proc/PID/fd/N to what the descriptor
 * names, until the operation ends: the copy holds the description, and with
 * it the file, whose name may go meanwhile, as Linux's `proc_fd_link` keeps
 * the file's path. Return the record and its copy in
 * `*entry`, or NULL with `*err` -ENOMEM or -EBADF. Release with `fd_unkeep`.
 */
struct fd_kept *fd_keep(const struct process *p, int fd, struct fd_entry **entry, int *err);

/** `fd_keep` of the copy `copy`, which the caller took and which this takes
 * over: the record, or NULL when the heap has no room, with the copy given
 * back. */
struct fd_kept *fd_keep_copy(struct fd_entry *copy, struct fd_entry **entry);

/** Let go of what `fd_keep` kept. NULL is nothing. May sleep; the caller
 * holds no namespace lock. */
void fd_unkeep(struct fd_kept *kept);

struct vfs_name;

/** The entry that the file of the descriptor `kept` was opened by, for as long
 * as that is kept, or NULL for a directory and anything else that has none. */
const struct vfs_name *fd_kept_name(const struct fd_kept *kept);

/** Transfer through an io_uring request's held file. `pos` is -1 for the
 * description's position; `count` names bytes or iovec elements as `vector`
 * says. Returns a byte count or -errno. May sleep. The caller keeps the entry
 * through the call. */
int32_t fd_ring_rw(struct fd_entry *e, uintptr_t addr, uint32_t count, int64_t pos, int write,
                   int vector);

/** Sync the file of a held io_uring request, by fdatasync when `data` is set.
 * Returns 0 or -errno. May sleep. */
int32_t fd_ring_sync(struct fd_entry *e, int data);

struct utsns;

/** Copy the host name of the UTS namespace `ns` to `host` and its domain
 * name to `domain`, 65 bytes each with their NUL, both of one moment; NULL
 * for one that is not wanted. They are uname's node name and domain name and
 * the texts of /proc/sys/kernel/hostname and domainname. It takes no lock
 * but a spinlock of its own. */
void uts_names(const struct utsns *ns, char *host, char *domain);

/** Whether the caller may set them: privileged over its UTS namespace. */
int uts_privileged(void);

/* The fixed fields of uname(2), which /proc/version repeats. The system is
 * named Linux, whose interface the kernel follows, as config.guess, CMake and
 * scripts match the name exactly; the release is the version of the Linux
 * headers the GNU toolchain was built with, and Rach2 names itself in the
 * release's suffix and in the version. */
#define UTS_SYSNAME "Linux"
#define UTS_RELEASE "6.18.0-rach2"
#define UTS_VERSION "#1 Rach2 1.0.0"

/** Set the host name, or the domain name, to the `len` bytes of `name`,
 * at most 64, which need not end in a NUL; the caller has checked the
 * privilege. */
void uts_set_hostname(const char *name, uint32_t len);
void uts_set_domainname(const char *name, uint32_t len);

/* The calls only some architectures have, each defined in the directory of
 * one that has it: set_thread_area, i386's (arch/i686/tls.c, and on x86-64
 * arch/x86_64/tls.c for the compat table, with get_thread_area). */
long sys_set_thread_area(isr_params_t *params);
long sys_get_thread_area(isr_params_t *params);

/** Whether the caller may read the kernel log, through syslog(2) or
 * /dev/kmsg: it holds CAP_SYSLOG or is privileged. */
int syslog_allowed(void);
/** The place in the log, as `klog_written` counts, of syslog(2)'s last
 * clear; 0 before one. */
uint32_t syslog_cleared(void);

#endif
