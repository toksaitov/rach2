/*
 * process_vm.c: the calls that reach another process's memory.
 * process_vm_readv(2) and process_vm_writev(2) copy between the caller's
 * memory and another process's, as Linux 6.12's mm/process_vm_access.c
 * makes them: under ptrace's rules for attaching, without the force a
 * tracer's access has, so that a page the target may not read or write is
 * refused. strace reads a traced program's strings with them.
 * process_madvise(2) gives advice about another process's memory through a
 * pidfd, and process_mrelease(2) frees the memory of a process that is
 * dying, as Linux 6.12's mm/madvise.c and mm/oom_kill.c do.
 */

#include "process_vm.h"

#include "ns.h"
#include "percpu.h"
#include "pidfd.h"
#include "process.h"
#include "refusal.h"
#include "sched.h"
#include "tgroup.h"
#include "../arch/arch.h"
#include "../lib/kerrno.h"
#include "../lib/ksignal.h"
#include "../mm/kheap.h"
#include "../mm/mm.h"
#include "../mm/paging.h"
#include "../mm/pressure.h"
#include "../mm/usercopy.h"
#include "../mm/vm.h"
#include "../syscall.h"

/* The vectors one call takes on each side, Linux's UIO_MAXIOV. */
#define PVM_IOV_MAX 1024u

/* The most bytes one call moves, Linux's MAX_RW_COUNT: INT_MAX less a
 * page, so that the count fits the return value. */
#define PVM_MAX_RW 0x7FFFF000ul

/* The bytes moved through the kernel at a time. */
#define PVM_CHUNK 512u

/* One buffer of a vector, its address and length. */
struct pvm_vec {
    uintptr_t base;
    uintptr_t len;
};

/**
 * Read the `cnt` buffers of the vector at `uvec` into `*out`, which the
 * caller frees, NULL for none, as Linux's iovec_from_user reads them: in the
 * caller's layout, a struct iovec of two 32-bit words from an i386 caller.
 * More than PVM_IOV_MAX is -EINVAL, a vector that cannot be read -EFAULT, a
 * length that is negative as a signed size -EINVAL, and -ENOMEM when the
 * heap has no room.
 */
static int32_t pvm_import(uintptr_t uvec, unsigned long cnt, struct pvm_vec **out)
{
    int compat = in_compat_syscall();
    unsigned long step = sizeof(struct pvm_vec);
    struct pvm_vec *v;
    unsigned long i;

    if (compat) {
        step = 2u * sizeof(uint32_t);
    }
    *out = NULL;
    if (cnt > PVM_IOV_MAX) {
        return -EINVAL;
    }
    if (cnt == 0) {
        return 0;
    }
    v = kmalloc(cnt * sizeof(*v));
    if (!v) {
        return -ENOMEM;
    }
    for (i = 0; i < cnt; i++) {
        const void __user *at = (const void __user *)(uvec + i * step);
        uint32_t w[2];
        int bad;

        if (compat) {
            bad = copy_from_user(w, at, sizeof(w)) != 0;
            v[i].base = w[0];
            v[i].len = w[1];
        } else {
            bad = copy_from_user(&v[i], at, sizeof(v[i])) != 0;
        }
        if (bad) {
            kfree(v);
            return -EFAULT;
        }
        if (compat ? (int32_t)v[i].len < 0 : (long)v[i].len < 0) {
            kfree(v);
            return -EINVAL;
        }
    }
    *out = v;
    return 0;
}

/**
 * Check the caller's own buffers as Linux's import_iovec does, each in turn:
 * one that runs past user space is -EFAULT, and the lengths are cut so that
 * together they are at most PVM_MAX_RW. Returns the total.
 */
static long pvm_local_total(struct pvm_vec *v, unsigned long cnt)
{
    uintptr_t total = 0;
    unsigned long i;

    for (i = 0; i < cnt; i++) {
        if (v[i].base > USER_ADDR_MAX || v[i].len > USER_ADDR_MAX - v[i].base) {
            return -EFAULT;
        }
        if (v[i].len > PVM_MAX_RW - total) {
            v[i].len = PVM_MAX_RW - total;
        }
        total += v[i].len;
    }
    return (long)total;
}

/**
 * Whether the caller may reach the memory `mm` of `t`, as Linux's mm_access
 * with PTRACE_MODE_ATTACH_REALCREDS allows it: its own address space, its own
 * thread group, a caller holding CAP_SYS_PTRACE, or a caller whose real user
 * and group IDs are each of `t`'s three, with `t` dumpable and permitted no
 * capability the caller's permitted set lacks (`proc_cred_covers`).
 */
static int pvm_may_access(const process_t *t, const struct mm *mm)
{
    if (mm == current_proc->mm || t->tg == current_proc->tg ||
        proc_capable(current_proc, CAP_SYS_PTRACE)) {
        return 1;
    }
    return proc_cred_covers(t, 0) && mm->dumpable;
}

/**
 * The address space of `t`, a thread the caller holds, that `may` allows the
 * caller, held in `*mm` until `mm_put`, and 0, as Linux's `mm_access`: the
 * rights are judged and the space is taken in one read hold of the process's
 * exec_update_lock, so that rights over the program it runs never open the one
 * it is about to run. NULL and -ESRCH for a thread without a space, -EACCES
 * for a caller refused, or -EINTR for a wait that a SIGKILL ended.
 */
static int32_t pvm_access(const process_t *t, int (*may)(const process_t *, const struct mm *),
                          struct mm **mm)
{
    int32_t rc = proc_exec_read_lock(t);

    *mm = NULL;
    if (rc != 0) {
        return rc;
    }
    *mm = proc_get_mm(t);
    rc = !*mm ? -ESRCH : !may(t, *mm) ? -EACCES : 0;
    proc_exec_read_unlock(t);
    if (rc != 0) {
        mm_put(*mm);
        *mm = NULL;
    }
    return rc;
}

/** The error of a remote page for which `paging_access` gave `rc`: -EFAULT
 * for one it cannot reach, and for one refused memory too, as Linux tells no
 * other, but once the call has waited for reclaim (`call_refused_as`). */
static int32_t pvm_error(int32_t rc)
{
    return rc == -ENOMEM ? call_refused_as(-EFAULT) : rc == -EIO ? -EFAULT : rc;
}

/**
 * Move `n` bytes, within one page on each side, between the caller's `laddr`
 * and `raddr` of `mm`: a read into the caller with `write` 0, a write into
 * `mm` otherwise. The remote page must lie in a region that allows the
 * access itself, since the copy has no tracer's force, a read PROT_READ
 * (`VM_READABLE`), as Linux's get_user_pages asks VM_READ; one that does not,
 * and one `paging_access` cannot reach, a guard, device memory, a mapping
 * of memfd_secret or the vDSO's data page, are -EFAULT, as is a fault in
 * the caller's buffer. 0 or -errno.
 */
static int32_t pvm_move(struct mm *mm, uintptr_t laddr, uintptr_t raddr, uint32_t n, int write)
{
    const vma_t *vma;
    unsigned char buf[PVM_CHUNK];
    int32_t rc;
    int allowed;

    mmap_read_lock(mm);
    vma = vm_find(&mm->vm, raddr);
    allowed = vma && (write ? (vma->prot & VM_PROT_WRITE) != 0 : VM_READABLE(vma->prot));
    mmap_unlock(mm);
    if (!allowed) {
        return -EFAULT;
    }
    if (write) {
        if (copy_from_user(buf, (const void __user *)laddr, n) != 0) {
            return -EFAULT;
        }
        return pvm_error(paging_access(mm, raddr, buf, n, 1));
    }
    rc = paging_access(mm, raddr, buf, n, 0);
    if (rc != 0) {
        return pvm_error(rc);
    }
    return copy_to_user((void __user *)laddr, buf, n) != 0 ? -EFAULT : 0;
}

/** The least of `a` and `b`. */
static uintptr_t pvm_min(uintptr_t a, uintptr_t b)
{
    return a < b ? a : b;
}

/**
 * Move the remote buffers `r` of `mm`, in order, to or from the local ones
 * `l`, until either side ends or a page fails. Pieces stop at each page of
 * either side, so that a failure leaves every byte before its page moved, as
 * Linux's pinning of whole pages does. Returns the bytes moved, or the
 * error when none were, so that a call that found no memory runs again only
 * with nothing moved. Give way between pieces, while neither address
 * space's regions are locked.
 */
static long pvm_copy(struct mm *mm, const struct pvm_vec *l, unsigned long lcnt,
                     const struct pvm_vec *r, unsigned long rcnt, int write)
{
    unsigned long li = 0, ri;
    uintptr_t loff = 0;
    long done = 0;
    int32_t rc = 0;

    for (ri = 0; ri < rcnt && rc == 0; ri++) {
        uintptr_t raddr = r[ri].base;
        uintptr_t rlen = r[ri].len;

        while (rlen > 0 && rc == 0) {
            uintptr_t laddr, n;

            while (li < lcnt && loff == l[li].len) {
                li++;
                loff = 0;
            }
            if (li == lcnt) {
                return done;
            }
            laddr = l[li].base + loff;
            n = pvm_min(rlen, l[li].len - loff);
            n = pvm_min(n, PAGE_SIZE - (raddr & (PAGE_SIZE - 1u)));
            n = pvm_min(n, PAGE_SIZE - (laddr & (PAGE_SIZE - 1u)));
            n = pvm_min(n, PVM_CHUNK);
            rc = pvm_move(mm, laddr, raddr, (uint32_t)n, write);
            if (rc == 0) {
                done += (long)n;
                loff += n;
                raddr += n;
                rlen -= n;
                sched_give_way();
            }
        }
    }
    return done > 0 ? done : rc;
}

/**
 * The call, in Linux 6.12's order of checks: flags other than 0 are
 * -EINVAL; the local vector is read and checked (`pvm_import`,
 * `pvm_local_total`), and with no byte in it the answer is 0; the remote
 * vector is read, and with no byte in it the answer is 0, before the
 * process is looked for; a `pid` that names no process or thread with an
 * address space is -ESRCH, and one the caller may not reach
 * (`pvm_may_access`) -EPERM. The address space is held while the copy may
 * sleep, so that the target's end leaves its pages until the copy is done.
 */
static long process_vm_rw(isr_params_t *params, int write)
{
    struct pvm_vec *l = NULL, *r = NULL;
    unsigned long lcnt = SC_ARG(params, 2);
    unsigned long rcnt = SC_ARG(params, 4);
    unsigned long i;
    uintptr_t rtotal = 0;
    process_t *t;
    struct mm *mm;
    long rc;

    if (SC_ARG(params, 5) != 0) {
        return -EINVAL;
    }
    rc = pvm_import(SC_ARG(params, 1), lcnt, &l);
    if (rc == 0) {
        rc = pvm_local_total(l, lcnt);
    }
    if (rc <= 0) {
        kfree(l);
        return rc;
    }
    rc = pvm_import(SC_ARG(params, 3), rcnt, &r);
    for (i = 0; rc == 0 && i < rcnt; i++) {
        rtotal |= r[i].len;
    }
    if (rc != 0 || rtotal == 0) {
        kfree(l);
        kfree(r);
        return rc;
    }
    t = proc_named_ref((uint32_t)SC_ARG(params, 0));
    mm = NULL;
    rc = t ? pvm_access(t, pvm_may_access, &mm) : -ESRCH;
    if (rc == 0) {
        rc = pvm_copy(mm, l, lcnt, r, rcnt, write);
    } else if (rc == -EACCES) {
        rc = -EPERM;
    }
    proc_ref_put(t);
    mm_put(mm);
    kfree(l);
    kfree(r);
    return rc;
}

long sys_process_vm_readv(isr_params_t *params)
{
    return process_vm_rw(params, 0);
}

long sys_process_vm_writev(isr_params_t *params)
{
    return process_vm_rw(params, 1);
}

/* The advice process_madvise takes, Linux 6.12's
 * process_madvise_behavior_valid: none that discards a page. */
#define PMADV_WILLNEED 3
#define PMADV_COLD     20
#define PMADV_PAGEOUT  21
#define PMADV_COLLAPSE 25

/**
 * Whether the caller may read the memory `mm` of `t`, as Linux's mm_access
 * with PTRACE_MODE_READ_FSCREDS allows it: its own address space or thread
 * group, a caller holding CAP_SYS_PTRACE, or a caller whose file system
 * user and group IDs are each of `t`'s three, with `t` dumpable and
 * permitted no capability the caller's effective set lacks
 * (`proc_cred_covers`). Yama's rule binds an attach alone, not this.
 */
static int pvm_may_read(const process_t *t, const struct mm *mm)
{
    if (mm == current_proc->mm || t->tg == current_proc->tg ||
        proc_capable(current_proc, CAP_SYS_PTRACE)) {
        return 1;
    }
    return proc_cred_covers(t, 1) && mm->dumpable;
}

/**
 * The advice `advice` over the `len` bytes at `start` of `mm`, as Linux's
 * do_madvise judges it for process_madvise: an unaligned start, a length
 * that rounds up to 0 or a range that wraps is -EINVAL, an empty range 0, a
 * page in no region -ENOMEM, and a region the advice may not touch
 * (`madvise_refused`) -EINVAL. None of the four advice kinds changes
 * anything here, since the kernel takes no page out on advice.
 */
static long pvm_advise(struct mm *mm, uintptr_t start, uintptr_t len, uint32_t advice)
{
    uintptr_t end;
    long rc;

    if ((start & (PAGE_SIZE - 1u)) != 0) {
        return -EINVAL;
    }
    end = start + ((len + PAGE_SIZE - 1u) & ~(uintptr_t)(PAGE_SIZE - 1u));
    if ((len != 0 && end == start) || end < start) {
        return -EINVAL;
    }
    if (end == start) {
        return 0;
    }
    mm_read_begin(mm);
    if (vm_covered(&mm->vm, start, end) != end - start) {
        rc = -ENOMEM;
    } else {
        rc = madvise_refused(&mm->vm, start, end, advice) ? -EINVAL : 0;
    }
    mm_read_end(mm);
    return rc;
}

/** The address space `sys_process_madvise` may give the advice `advice`: the
 * one of `t`, a thread or NULL, held in `*mm` until `mm_put`, and 0, or
 * NULL and the call's error. */
static long pvm_advised(process_t *t, uint32_t advice, struct mm **mm)
{
    long rc;

    *mm = NULL;
    t = pidfd_process(t);
    if (!t) {
        return -ESRCH;
    }
    if (advice != PMADV_WILLNEED && advice != PMADV_COLD && advice != PMADV_PAGEOUT &&
        advice != PMADV_COLLAPSE) {
        return -EINVAL;
    }
    rc = pvm_access(t, pvm_may_read, mm);
    if (rc == 0 && *mm != current_proc->mm && !proc_capable(current_proc, CAP_SYS_NICE)) {
        rc = -EPERM;
        mm_put(*mm);
        *mm = NULL;
    }
    return rc;
}

/**
 * Advise the `cnt` buffers of `v` in order until one fails, and answer the
 * bytes advised, or the failure when none were. The caller holds the space,
 * since the wait for its regions' lock may outlast the process it was found
 * in.
 */
static long pvm_advise_all(struct mm *mm, const struct pvm_vec *v, unsigned long cnt,
                           uint32_t advice)
{
    unsigned long i;
    long rc = 0, done = 0;

    for (i = 0; rc == 0 && i < cnt; i++) {
        rc = pvm_advise(mm, v[i].base, v[i].len, advice);
        if (rc == 0) {
            done += (long)v[i].len;
        }
    }
    return done > 0 ? done : rc;
}

/**
 * process_madvise(pidfd, iovec, vlen, advice, flags), in Linux 6.12's order
 * of checks: flags other than 0 are -EINVAL; the vector is read and checked
 * as readv's (`pvm_import`, `pvm_local_total`); a descriptor that is no
 * pidfd is -EBADF and a process reaped, or a pidfd of a thread that does
 * not lead its process, -ESRCH; advice other than
 * MADV_WILLNEED, MADV_COLD, MADV_PAGEOUT and MADV_COLLAPSE is -EINVAL; a
 * process without an address space -ESRCH, one the caller may not read
 * (`pvm_may_read`) -EACCES, and another process's space without privilege,
 * Linux's CAP_SYS_NICE, -EPERM. The buffers are advised in order until one
 * fails; the answer is the bytes advised, or the failure when none were.
 */
long sys_process_madvise(isr_params_t *params)
{
    struct pvm_vec *v = NULL;
    unsigned long cnt = SC_ARG(params, 2);
    uint32_t advice = (uint32_t)SC_ARG(params, 3);
    process_t *t;
    struct mm *mm = NULL;
    long rc;

    if ((uint32_t)SC_ARG(params, 4) != 0) {
        return -EINVAL;
    }
    rc = pvm_import(SC_ARG(params, 1), cnt, &v);
    if (rc == 0) {
        rc = pvm_local_total(v, cnt);
    }
    if (rc < 0) {
        kfree(v);
        return rc;
    }
    rc = pidfd_lookup((int)SC_ARG(params, 0), &t, NULL);
    if (rc == 0) {
        rc = pvm_advised(t, advice, &mm);
        proc_ref_put(t);
    }
    if (rc == 0) {
        rc = pvm_advise_all(mm, v, cnt, advice);
    }
    mm_put(mm);
    kfree(v);
    return rc;
}

/** Whether the thread group `tg` is dying and will free its memory, as
 * Linux's __task_will_free_mem: not while its core is written; once the
 * group is exiting or has a pending SIGKILL, even during exec. A thread's
 * pending SIGKILL also counts, as Linux's complete_signal makes it fatal to
 * the group; during exec only the exec'ing thread's does, since the
 * SIGKILLs exec posts to the other threads end them without ending the
 * process. The caller holds the list lock. */
static int pvm_dying(const struct tgroup *tg)
{
    const process_t *p;

    if (tg->core_dumping) {
        return 0;
    }
    if (tg->exiting || (tg->pending & KSIG_BIT(SIGKILL))) {
        return 1;
    }
    tgroup_for_each(p, tg)
    {
        if ((!tg->exec_task || p == tg->exec_task) && (p->sig_pending & KSIG_BIT(SIGKILL))) {
            return 1;
        }
    }
    return 0;
}

/** Whether a process other than `tg` has the address space `mm` and is not
 * dying (`pvm_dying`). The caller holds the list lock. */
static int pvm_shared_alive(const struct mm *mm, const struct tgroup *tg)
{
    const process_t *p;

    proc_for_each(p)
    {
        if (p->mm == mm && p->tg != tg && p->state != PROC_ZOMBIE && !pvm_dying(p->tg)) {
            return 1;
        }
    }
    return 0;
}

/** `sys_process_mrelease` of the process of the thread `t`, NULL for none,
 * which the caller holds. */
static long pvm_release(process_t *t)
{
    const process_t *p;
    struct mm *mm = NULL;
    uint32_t flags;
    int32_t rc;
    int dying = 0;

    t = pidfd_process(t);
    if (!t) {
        return -ESRCH;
    }
    flags = tasklist_read_lock();
    tgroup_for_each(p, t->tg)
    {
        mm = p->state != PROC_ZOMBIE ? proc_get_mm(p) : NULL;
        if (mm) {
            break;
        }
    }
    if (mm && !mm->reap_over) {
        dying = pvm_dying(t->tg) && !pvm_shared_alive(mm, t->tg);
    }
    tasklist_read_unlock(flags);
    if (!mm) {
        return -ESRCH;
    }
    rc = dying || mm->reap_over ? 0 : -EINVAL;
    if (dying) {
        (void)mem_oom_reap(mm, 0);
    }
    mm_put(mm);
    if (dying) {
        mm_reap();
    }
    return rc;
}

/**
 * process_mrelease(pidfd, flags), as Linux 6.12 answers it: flags other
 * than 0 are -EINVAL; a descriptor that is no pidfd -EBADF; a process
 * reaped, a pidfd of a thread that does not lead its process, or a process
 * with no thread left that has an address space, -ESRCH. The
 * space of a dying process (`pvm_dying`), of which every other process
 * that shares it is dying too, has its private pages freed (`mem_oom_reap`)
 * and the answer is 0, as it is again once they are; a process that is
 * not dying, or that shares its space with one that is not, is -EINVAL.
 */
long sys_process_mrelease(isr_params_t *params)
{
    process_t *t;
    long rc;

    if ((uint32_t)SC_ARG(params, 1) != 0) {
        return -EINVAL;
    }
    rc = pidfd_lookup((int)SC_ARG(params, 0), &t, NULL);
    if (rc == 0) {
        rc = pvm_release(t);
        proc_ref_put(t);
    }
    return rc;
}
