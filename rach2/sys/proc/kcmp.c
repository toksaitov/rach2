/*
 * kcmp.c: kcmp(2), whether two processes share a kernel object, as Linux
 * 6.12's kernel/kcmp.c answers it: an open file, the address space, the
 * descriptor table, the directories, the signal dispositions, the I/O
 * context, the semaphore adjustments or the target of an epoll
 * registration. Mesa compares descriptors of DRM nodes with it.
 */

#include "kcmp.h"

#include "ns.h"
#include "percpu.h"
#include "process.h"
#include "tgroup.h"
#include "../arch/arch.h"
#include "../fs/fd.h"
#include "../io/epoll.h"
#include "../ipc/sysv.h"
#include "../lib/kerrno.h"
#include "../lib/krandom.h"
#include "../mm/mm.h"
#include "../mm/usercopy.h"
#include "../syscall.h"

/* The kinds of object, Linux's enum kcmp_type. */
#define KCMP_FILE      0
#define KCMP_VM        1
#define KCMP_FILES     2
#define KCMP_FS        3
#define KCMP_SIGHAND   4
#define KCMP_IO        5
#define KCMP_SYSVSEM   6
#define KCMP_EPOLL_TFD 7
#define KCMP_TYPES     8

/* KCMP_EPOLL_TFD's argument: the epoll set of the second process, the
 * descriptor number registered in it and which of its registrations. */
struct kcmp_epoll_slot {
    uint32_t efd;
    uint32_t tfd;
    uint32_t toff;
};

/* What KCMP_EPOLL_TFD compares, for the length of one call. */
struct kcmp_epoll {
    struct kcmp_epoll_slot slot; /* the caller's argument */
    int named;                   /* `slot` could be read */
    int held;                    /* how many of the two copies are taken */
    fd_entry_t file;             /* the first process's descriptor */
    fd_entry_t set;              /* the second's epoll set */
};

/* The keys that hide the objects' addresses while keeping an order, one
 * pair for each kind, as Linux's cookies, drawn once, at the first call, under
 * `cookies_lock`: with other keys two answers would not keep one order. */
static uintptr_t cookies[KCMP_TYPES][2];
static volatile int cookies_drawn;
static struct mutex cookies_lock = {0,
                                    -1,
                                    0,
                                    {0}
#ifdef RACH2_LOCKDEP
                                    ,
                                    LOCKDEP_MAP_STATIC("kcmp_cookies")
#endif
};

/** Draw the keys if no call has; the multiplier is odd with its top bit set,
 * as Linux's. */
static void draw_cookies(void)
{
    int i;

    if (cookies_drawn) {
        return;
    }
    mutex_lock(&cookies_lock);
    if (!cookies_drawn) {
        krandom_bytes(cookies, sizeof(cookies));
        for (i = 0; i < KCMP_TYPES; i++) {
            cookies[i][1] |= ~(~(uintptr_t)0 >> 1) | 1u;
        }
        cookies_drawn = 1;
    }
    mutex_unlock(&cookies_lock);
}

/** The order of two objects of kind `type`: 0 for the same, 1 when the
 * first's key is below the second's, 2 when above. */
static long kcmp_ptr(const void *v1, const void *v2, int type)
{
    uintptr_t t1 = ((uintptr_t)v1 ^ cookies[type][0]) * cookies[type][1];
    uintptr_t t2 = ((uintptr_t)v2 ^ cookies[type][0]) * cookies[type][1];

    return t1 == t2 ? 0 : t1 < t2 ? 1 : 2;
}

/** Whether the caller may inspect `t`, as Linux's ptrace_may_access with
 * PTRACE_MODE_READ_REALCREDS: its own thread group, a caller holding
 * CAP_SYS_PTRACE, or a caller whose real user and group IDs are each of
 * `t`'s three, with `t` dumpable and permitted no capability the caller's
 * permitted set lacks (`proc_cred_covers`). */
static int may_inspect(const process_t *t)
{
    if (t->tg == current_proc->tg || proc_capable(current_proc, CAP_SYS_PTRACE)) {
        return 1;
    }
    return proc_cred_covers(t, 0) && proc_dumpable(t);
}

/** The open file of descriptor `idx` of `t`, or NULL for none, copied
 * under the table's lock; it is compared, never read. */
static const struct open_file *file_of(const process_t *t, uintptr_t idx)
{
    fd_entry_t e;

    if (idx > 0x7FFFFFFFu || fd_peek(t, (int)idx, &e, 0) != 0) {
        return NULL;
    }
    return e.ofd;
}

/** Hold in `e` what KCMP_EPOLL_TFD compares: the file of `t1`'s descriptor
 * `idx1` and the epoll set of `t2` that the slot names, each of which its owner
 * may close and free meanwhile, as Linux's kcmp_epoll_target holds the files it
 * finds. 0, or -EFAULT for a slot that could not be read, or -EBADF; what is
 * held is `kcmp_epoll_end`'s to give back whatever the answer. */
static long kcmp_epoll_hold(const process_t *t1, const process_t *t2, uintptr_t idx1,
                            struct kcmp_epoll *e)
{
    if (!e->named) {
        return -EFAULT;
    }
    if (idx1 > 0x7FFFFFFFu || fd_peek_hold(t1, (int)idx1, &e->file) != 0) {
        return -EBADF;
    }
    e->held = 1;
    if (!e->file.ofd || e->slot.efd > 0x7FFFFFFFu ||
        fd_peek_hold(t2, (int)e->slot.efd, &e->set) != 0) {
        return -EBADF;
    }
    e->held = 2;
    return 0;
}

/**
 * The end of a call whose `kcmp_tasks` answered `rc`: for KCMP_EPOLL_TFD, the
 * file `e` holds against the target of the registration its slot names in the
 * set it holds, and both given back; else `rc`. The caller holds no
 * exec_update_lock, since a walk through /proc takes that under a file system's
 * namespace lock. A wait on the set may take such a lock with the set's own, to
 * bring in its caller's buffer from a file, and so may the last close of
 * either copy.
 */
static long kcmp_epoll_end(struct kcmp_epoll *e, long rc)
{
    const struct open_file *target = NULL;

    if (e->held == 2) {
        rc = epoll_target(&e->set, (int)e->slot.tfd, e->slot.toff, &target);
        rc = rc == 0 ? kcmp_ptr(e->file.ofd, target, KCMP_FILE) : rc;
        fd_peek_drop(&e->set);
    }
    if (e->held > 0) {
        fd_peek_drop(&e->file);
    }
    return rc;
}

/** `sys_kcmp` of the threads `t1` and `t2`, which the caller holds with
 * their processes kept from an exec (`kcmp_lock`), by the call's `type` and
 * its two indexes; for KCMP_EPOLL_TFD, take what it compares into `e`. */
static long kcmp_tasks(const process_t *t1, const process_t *t2, int type, uintptr_t idx1,
                       uintptr_t idx2, struct kcmp_epoll *e)
{
    const struct open_file *f1, *f2;

    if (!may_inspect(t1) || !may_inspect(t2)) {
        return -EPERM;
    }
    switch (type) {
    case KCMP_FILE:
        f1 = file_of(t1, idx1);
        f2 = file_of(t2, idx2);
        if (!f1 || !f2) {
            return -EBADF;
        }
        return kcmp_ptr(f1, f2, KCMP_FILE);
    case KCMP_VM:
        return kcmp_ptr(t1->mm, t2->mm, KCMP_VM);
    case KCMP_FILES:
        return kcmp_ptr(t1->fds, t2->fds, KCMP_FILES);
    case KCMP_FS:
        return kcmp_ptr(t1->fs, t2->fs, KCMP_FS);
    case KCMP_SIGHAND:
        return kcmp_ptr(t1->sigacts, t2->sigacts, KCMP_SIGHAND);
    case KCMP_IO:
        /* Linux gives a task an I/O context when its priority is set, and
         * a thread one of its own, since nothing here passes CLONE_IO. */
        return kcmp_ptr(t1->ioprio ? t1 : NULL, t2->ioprio ? t2 : NULL, KCMP_IO);
    case KCMP_SYSVSEM:
        return kcmp_ptr(sysv_sem_undo_list(t1->tg), sysv_sem_undo_list(t2->tg), KCMP_SYSVSEM);
    case KCMP_EPOLL_TFD:
        return kcmp_epoll_hold(t1, t2, idx1, e);
    default:
        return -EINVAL;
    }
}

/** Keep the processes of `t1` and `t2` from an exec until `kcmp_unlock`,
 * the one whose lock has the higher address first, as Linux's `kcmp_lock`,
 * and one process once: 0, or -EINTR when a SIGKILL ends a wait. */
static int kcmp_lock(const process_t *t1, const process_t *t2)
{
    struct rwsem *l1 = &t1->tg->exec_update_lock, *l2 = &t2->tg->exec_update_lock;
    int rc;

    if (l2 > l1) {
        l1 = l2;
        l2 = &t1->tg->exec_update_lock;
    }
    rc = down_read_killable(l1);
    if (rc == 0 && l1 != l2) {
        rc = down_read_killable_nested(l2, 1);
        if (rc != 0) {
            up_read(l1);
        }
    }
    return rc;
}

/** End what `kcmp_lock` of `t1` and `t2` began. */
static void kcmp_unlock(const process_t *t1, const process_t *t2)
{
    if (t2->tg != t1->tg) {
        proc_exec_read_unlock(t2);
    }
    proc_exec_read_unlock(t1);
}

/** The registration KCMP_EPOLL_TFD names is read before the processes are
 * kept from an exec, since the caller's memory may take any time to come, and
 * looked for in its set after it, since the set's lock may too. */
long sys_kcmp(isr_params_t *params)
{
    struct kcmp_epoll e;
    int type = (int)SC_ARG(params, 2);
    process_t *t1, *t2;
    long rc = -ESRCH;

    draw_cookies();
    e.held = 0;
    e.named = type == KCMP_EPOLL_TFD &&
              copy_from_user(&e.slot, (const void __user *)SC_ARG(params, 4), sizeof(e.slot)) == 0;
    t1 = proc_named_ref((uint32_t)(int32_t)SC_ARG(params, 0));
    t2 = proc_named_ref((uint32_t)(int32_t)SC_ARG(params, 1));
    if (t1 && t2) {
        rc = kcmp_lock(t1, t2);
        if (rc == 0) {
            rc = kcmp_tasks(t1, t2, type, (uintptr_t)SC_ARG(params, 3),
                            (uintptr_t)SC_ARG(params, 4), &e);
            kcmp_unlock(t1, t2);
        }
    }
    rc = kcmp_epoll_end(&e, rc);
    proc_ref_put(t1);
    proc_ref_put(t2);
    return rc;
}
