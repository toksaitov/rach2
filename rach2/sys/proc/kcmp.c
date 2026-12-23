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

/* The keys that hide the objects' addresses while keeping an order, one
 * pair for each kind, drawn at the first call, as Linux's cookies. */
static uintptr_t cookies[KCMP_TYPES][2];
static int cookies_drawn;

/** Draw the keys; the multiplier is odd with its top bit set, as Linux's. */
static void draw_cookies(void)
{
    int i;

    krandom_bytes(cookies, sizeof(cookies));
    for (i = 0; i < KCMP_TYPES; i++) {
        cookies[i][1] |= ~(~(uintptr_t)0 >> 1) | 1u;
    }
    cookies_drawn = 1;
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

/** KCMP_EPOLL_TFD: the file of `t1`'s descriptor `idx1` against the target
 * of the registration `slot` names in an epoll set of `t2`, NULL for one
 * that could not be read, which is -EFAULT. The set's
 * descriptor is held through the lookup (`fd_peek_hold`), as Linux's
 * get_epoll_tfd_slot holds the file it finds, since `t2` may close its last
 * descriptor meanwhile, without the big lock, and free the set. */
static long kcmp_epoll_target(const process_t *t1, const process_t *t2, uintptr_t idx1,
                              const struct kcmp_epoll_slot *slot)
{
    const struct open_file *f1, *target;
    fd_entry_t ep;
    int32_t rc;

    if (!slot) {
        return -EFAULT;
    }
    f1 = file_of(t1, idx1);
    if (!f1) {
        return -EBADF;
    }
    if (slot->efd > 0x7FFFFFFFu || fd_peek_hold(t2, (int)slot->efd, &ep) != 0) {
        return -EBADF;
    }
    rc = epoll_target(&ep, (int)slot->tfd, slot->toff, &target);
    fd_peek_drop(&ep);
    if (rc != 0) {
        return rc;
    }
    return kcmp_ptr(f1, target, KCMP_FILE);
}

/** `sys_kcmp` of the threads `t1` and `t2`, which the caller holds with
 * their processes kept from an exec (`kcmp_lock`), by the call's `type` and
 * its two indexes, the second given for KCMP_EPOLL_TFD as the `slot` it
 * points at. */
static long kcmp_tasks(const process_t *t1, const process_t *t2, int type, uintptr_t idx1,
                       uintptr_t idx2, const struct kcmp_epoll_slot *slot)
{
    const struct open_file *f1, *f2;

    if (!may_inspect(t1) || !may_inspect(t2)) {
        return -EPERM;
    }
    if (!cookies_drawn) {
        draw_cookies();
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
        return kcmp_epoll_target(t1, t2, idx1, slot);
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
 * kept from an exec, since the caller's memory may take any time to come. */
long sys_kcmp(isr_params_t *params)
{
    struct kcmp_epoll_slot slot;
    int type = (int)SC_ARG(params, 2);
    int named = type == KCMP_EPOLL_TFD &&
                copy_from_user(&slot, (const void __user *)SC_ARG(params, 4), sizeof(slot)) == 0;
    process_t *t1 = proc_named_ref((uint32_t)(int32_t)SC_ARG(params, 0));
    process_t *t2 = proc_named_ref((uint32_t)(int32_t)SC_ARG(params, 1));
    long rc = -ESRCH;

    if (t1 && t2) {
        rc = kcmp_lock(t1, t2);
        if (rc == 0) {
            rc = kcmp_tasks(t1, t2, type, (uintptr_t)SC_ARG(params, 3),
                            (uintptr_t)SC_ARG(params, 4), named ? &slot : NULL);
            kcmp_unlock(t1, t2);
        }
    }
    proc_ref_put(t1);
    proc_ref_put(t2);
    return rc;
}
