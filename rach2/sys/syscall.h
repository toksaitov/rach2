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

/* The ABIs of `syscall_unlock`: the kernel's own table, and on x86-64 the
 * i386 table of a call SC_COMPAT marks. */
#define SYSCALL_ABI_NATIVE 0
#define SYSCALL_ABI_IA32   1

/**
 * Run the calls of `abi` that dispatch to `handler` without the big lock,
 * as Linux runs every call: the handler takes the locks of what it touches.
 * Every number the table gives `handler` is marked, so the call is made
 * once the table is filled: in `init_syscall`, or at the end of the
 * architecture's fill (`arch_syscall_init`, `ia32_syscall_init`). A
 * handler on no number, or an ABI this kernel does not have, marks nothing.
 */
void syscall_unlock(int abi, syscall_fn_t handler);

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
    /* Nonzero for a call that runs without the big lock (`syscall_unlock`). */
    int unlocked;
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
 * Whether the system call in `params` takes the big lock at its entry: nonzero
 * unless its number has no handler or a marked one (`syscall_unlock`), and the
 * thread has no descriptor holds left from before. A traced thread's call is
 * judged by its number as an untraced one is: its stops take no big lock, and
 * the dispatcher takes it for the handler when the number the tracer leaves at
 * the entry stop needs it. A seccomp filter runs without the lock and takes it
 * only for an action that needs it (`seccomp_check`), and the dispatcher judges
 * the handler by the number a SECCOMP_RET_TRACE stop leaves. Interrupts are
 * off.
 */
int syscall_entry_locked(const isr_params_t *params);

/**
 * Deliver what the loopback backlog holds, at a return to user mode whose
 * thread's work asks for it (WORK_LOOP, which `ip_loop_put_parts` and
 * `ip_loop_drain_from` set), as Linux's sender runs the softirq it raised: the
 * drain runs over what the call put on the backlog before the program runs
 * again, unless its budgets end it first (`ip_loop_drain_from`), which
 * leaves the rest marked. The backlog is the one the thread's datagrams wait
 * on, though the thread has moved to another processor since; while another
 * processor drains that one, the return waits for it to deliver what is there.
 * It delivers in brackets of its own (net.h) and takes no big lock, so the
 * return waits for no other processor's call. Interrupts are off.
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

struct krffs_node;

/**
 * Whether anything holds the KRFFS root node `node`: a descriptor, an end of a
 * FIFO, a descriptor in flight, a file mapping or the address space of a
 * program (`fd_node_holders`).
 *
 * The debug shell removes and renames through the file system directly, below
 * the system call layer, which keeps the rule that a held node is orphaned and
 * not freed, so it asks here and keeps no copy of the rule.
 */
int fs_node_is_held(const struct krffs_node *node);

/**
 * Move every reference to the KRFFS root node `from` to `to`, where the file
 * now is; nothing when `from` is NULL or is `to`. The debug shell writes
 * through the file system directly, and a write that grows a file past its
 * extent relocates it. The sweep over descriptors, descriptions, working
 * directories and roots, mounts, loop devices and locks is the VFS's
 * (`vfs_repoint`), the one place that knows every kind of holder.
 */
void fs_node_moved(const struct krffs_node *from, struct krffs_node *to);

/**
 * Free `node` of the KRFFS root, the root of a bind just unmounted, when it
 * has lost its name and nothing else holds it (`fd_node_holders`), as the
 * release of a file's last descriptor frees one. Takes the root's namespace
 * lock, which the caller may hold. May sleep.
 */
void fs_bind_root_gone(struct krffs_node *node);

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
 * `*out`, taken under its table's lock with what a descriptor in flight
 * holds: a reference to its description and to a socket. The owner
 * may then close the descriptor, with or without the big lock, and what the
 * copy names stays until `fd_peek_drop`, as Linux's /proc holds the file
 * `fget_task` finds (`proc_fd_link`, fs/proc/fd.c:182) or `get_file` takes
 * under `file_lock` (`seq_show`, fs/proc/fd.c:39-46). 0, or -EBADF for a
 * descriptor that is not open, or of a process with no table.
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
 * names, until the operation ends: the copy holds the description, so a
 * mounted KRFFS volume keeps the node's open record or pin, and the KRFFS
 * root counts the copy among the node's holders (`fd_node_holders`), so
 * neither frees a node that loses its name meanwhile, as Linux's
 * `proc_fd_link` keeps the file's path. Return the record and its copy in
 * `*entry`, or NULL with `*err` -ENOMEM or -EBADF. Release with `fd_unkeep`.
 */
struct fd_kept *fd_keep(const struct process *p, int fd, struct fd_entry **entry, int *err);

/** `fd_keep` of the copy `copy`, which the caller took and which this takes
 * over: the record, or NULL when the heap has no room, with the copy given
 * back. */
struct fd_kept *fd_keep_copy(struct fd_entry *copy, struct fd_entry **entry);

/**
 * The node of `mnt` that the description `kept` holds names now, or `node`
 * when it names none there: a KRFFS relocation moves the description's node
 * (`vfs_repoint`) but not a copy taken from it before. Under the namespace
 * lock of `mnt`, which a relocation holds.
 */
void *fd_kept_node(const struct fd_kept *kept, const struct vfs_mount *mnt, void *node);

/** Let go of what `fd_keep` kept, and free the node of the KRFFS root it
 * held if it was the last holder of a node with no name. NULL is nothing.
 * May sleep; the caller holds no namespace lock. */
void fd_unkeep(struct fd_kept *kept);

/** Transfer through an io_uring request's held file. `pos` is -1 for the
 * description's position; `count` names bytes or iovec elements as `vector`
 * says. Returns a byte count or -errno. May sleep. The caller keeps the entry
 * through the call, which takes the big lock where a read or a write of the
 * file does. */
int32_t fd_ring_rw(struct fd_entry *e, uintptr_t addr, uint32_t count, int64_t pos, int write,
                   int vector);

/** Sync the file of a held io_uring request, by fdatasync when `data` is set.
 * Returns 0 or -errno. May sleep. It takes the big lock where fsync does. */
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
