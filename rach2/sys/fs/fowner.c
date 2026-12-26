/* fowner.c: the owner of an open file description, whom SIGURG and SIGIO go to,
 * as fowner.h describes it. */

#include "fowner.h"

#include "fd.h"
#include "../arch/arch.h"
#include "../lib/kerrno.h"
#include "../lib/ksignal.h"
#include "../lib/kstring.h"
#include "../lib/rcu.h"
#include "../lib/refcount.h"
#include "../lib/spinlock.h"
#include "../mm/kheap.h"
#include "../proc/cred.h"
#include "../proc/ns.h"
#include "../proc/percpu.h"
#include "../proc/process.h"
#include "../proc/tgroup.h"

/* Whom an owner names, and who named it. */
struct fown_who {
    int type;        /* a FOWN_ number */
    uint32_t id;     /* the kernel's id; 0 for none */
    uint64_t serial; /* of the id's lifetime: a thread's `serial`, or for a
                        group its `pgrp_serial`; 0, which none has, for an id
                        that names no thread or no group now */
    uint32_t uid;    /* the setter's real and effective ids, the kernel's */
    uint32_t euid;
};

struct fown {
    volatile unsigned int refs;
    volatile unsigned int owed;   /* 1 while on a processor's list */
    volatile unsigned int unsent; /* the signals owed and not yet posted, one
                                     that `fown_post` is posting too */
    struct fown *next;            /* the next on that list */
    struct spinlock lock;         /* over `who`; nothing is taken under it */
    struct fown_who who;
    volatile int signo; /* F_SETSIG's, for O_ASYNC, or 0 for SIGIO */
};

struct fown *fown_get(struct fown *f)
{
    ref_get(&f->refs);
    return f;
}

void fown_put(struct fown *f)
{
    if (f && ref_put(&f->refs)) {
        kfree(f);
    }
}

/** The record of the owner of `ofd`, made now when it has none, or NULL when
 * the heap has no room. Of two callers that make the first, one stores it. */
static struct fown *fown_of(struct open_file *ofd)
{
    struct fown *f = ofd->owner;

    if (f) {
        return f;
    }
    f = kzalloc(sizeof(*f));
    if (!f) {
        return NULL;
    }
    f->refs = 1;
    spin_lock_init(&f->lock, "fown");
    if (arch_atomic_cmpxchg_ptr((volatile uintptr_t *)&ofd->owner, 0, (uintptr_t)f) != 0) {
        kfree(f);
    }
    return ofd->owner;
}

/** What `f` names now. */
static struct fown_who fown_who(struct fown *f)
{
    struct fown_who who;
    uint32_t flags = spin_lock_irqsave(&f->lock);

    who = f->who;
    spin_unlock_irqrestore(&f->lock, flags);
    return who;
}

/** The thread that has the id of `who` in its lifetime, or NULL once the id
 * has been let go, as Linux's pid_task finds one by its struct pid. The caller
 * is in a read section of RCU, and the record stays while it is. */
static process_t *fown_task(const struct fown_who *who)
{
    process_t *p;
    uint32_t mark;

    do {
        mark = pid_walk_begin();
        p = who->id ? get_process_now(who->id) : NULL;
        if (p && p->serial != who->serial) {
            p = NULL;
        }
    } while (pid_walk_again(mark));
    return p;
}

/**
 * Fill in the id and the serial of `who`, of its type, for what the caller
 * names `nr`, above 0. As with Linux's find_vpid, the number may be any that a
 * thread, a group or a session has, whatever the type; one that is not of
 * the type names nobody, but for a process that may lead a group later.
 * Returns 0 or -ESRCH.
 */
static int32_t fown_find(struct fown_who *who, uint32_t nr)
{
    uint32_t flags = tasklist_read_lock();
    uint32_t id = pid_named_locked(nr);
    const process_t *p = id ? get_process_now(id) : NULL, *member;
    int32_t rc = 0;

    if (!p && (!id || !proc_group_held(id, 1, 0))) {
        rc = -ESRCH;
    } else if (who->type == FOWN_GROUP) {
        member = proc_group_member(id, NULL);
        who->serial = member ? member->pgrp_serial : p && p->pid == p->tgid ? p->tg->serial : 0;
    } else {
        who->serial = p ? p->serial : 0;
    }
    tasklist_read_unlock(flags);
    who->id = id;
    return rc;
}

/** Make `to`, with the caller's ids as the setter's, what `f` names; with
 * `unowned`, only if it names nobody. */
static void fown_store(struct fown *f, struct fown_who *to, int unowned)
{
    uint32_t flags;

    to->uid = current_proc->cred->ruid;
    to->euid = current_proc->cred->euid;
    flags = spin_lock_irqsave(&f->lock);
    if (!unowned || f->who.id == 0) {
        f->who = *to;
    }
    spin_unlock_irqrestore(&f->lock, flags);
}

int32_t fown_set(struct open_file *ofd, int type, int who)
{
    struct fown *f = fown_of(ofd);
    struct fown_who to;
    int32_t rc;

    if (!f) {
        return -ENOMEM;
    }
    k_memset(&to, 0, sizeof(to));
    to.type = type;
    if (who != 0) {
        rc = who > 0 ? fown_find(&to, (uint32_t)who) : -ESRCH;
        if (rc != 0) {
            return rc;
        }
    }
    fown_store(f, &to, 0);
    return 0;
}

int32_t fown_set_default(struct open_file *ofd, uint32_t group, uint64_t serial)
{
    struct fown *f = fown_of(ofd);
    struct fown_who to;

    if (!f) {
        return -ENOMEM;
    }
    k_memset(&to, 0, sizeof(to));
    if (group != 0) {
        to.type = FOWN_GROUP;
        to.id = group;
        to.serial = serial;
    } else {
        to.type = FOWN_PROCESS;
        (void)fown_find(&to, pid_seen(current_proc->tgid));
    }
    fown_store(f, &to, 1);
    return 0;
}

int32_t fown_signo_set(struct open_file *ofd, uintptr_t signo)
{
    struct fown *f;

    if (signo > KSIG_MAX) {
        return -EINVAL;
    }
    f = fown_of(ofd);
    if (!f) {
        return -ENOMEM;
    }
    f->signo = (int)signo;
    return 0;
}

int fown_signo(const struct open_file *ofd)
{
    return ofd->owner ? ofd->owner->signo : 0;
}

uint32_t fown_read(const struct open_file *ofd, int *type)
{
    struct fown_who who;
    const process_t *p;
    uint32_t nr = 0, flags;

    *type = FOWN_THREAD;
    if (!ofd->owner) {
        return 0;
    }
    who = fown_who(ofd->owner);
    *type = who.type;
    if (who.type == FOWN_GROUP) {
        flags = tasklist_read_lock();
        p = who.id ? proc_group_member(who.id, NULL) : NULL;
        if (p && p->pgrp_serial == who.serial) {
            nr = pid_seen(who.id);
        }
        tasklist_read_unlock(flags);
        return nr;
    }
    rcu_read_lock();
    p = fown_task(&who);
    if (p && (who.type == FOWN_THREAD || p->pid == p->tgid)) {
        nr = pid_seen_of(p);
    }
    rcu_read_unlock();
    return nr;
}

/** Whether the setter of `who` may have the process `p` signalled, as Linux's
 * sigio_perm judges it: root may, and another when its real or effective id is
 * the real or saved one of `p`. */
static int fown_may(const struct fown_who *who, const process_t *p)
{
    const struct cred *c;
    int may;

    rcu_read_lock();
    c = proc_cred(p);
    may = who->euid == 0 || who->euid == c->suid || who->euid == c->ruid || who->uid == c->suid ||
          who->uid == c->ruid;
    rcu_read_unlock();
    return may;
}

/** Send `signo` to the processes of the group `who` names that its setter may
 * signal, each through its leader, as `tty_signal_group` does. */
static void fown_signal_group(const struct fown_who *who, int signo, const struct k_siginfo *info)
{
    uint32_t flags = tasklist_read_lock();
    process_t *p;

    pgrp_for_each(p, who->id)
    {
        process_t *target = signal_process_target(p);

        if (target && target->pgrp_serial == who->serial && fown_may(who, target)) {
            signal_post_multi(target, signo, info);
        }
    }
    tasklist_read_unlock(flags);
}

/** Send `signo` with `info` to whom `f` names, as Linux's send_sigurg and
 * send_sigio do. */
static void fown_signal(struct fown *f, int signo, const struct k_siginfo *info)
{
    struct fown_who who = fown_who(f);
    process_t *p;

    if (who.id == 0) {
        return;
    }
    if (who.type == FOWN_GROUP) {
        fown_signal_group(&who, signo, info);
        return;
    }
    rcu_read_lock();
    p = fown_task(&who);
    if (p && fown_may(&who, p)) {
        if (who.type == FOWN_THREAD) {
            signal_post_thread(p, signo, info);
        } else {
            signal_post_info(p, signo, info);
        }
    }
    rcu_read_unlock();
}

/** Whether the codes above 0 of `signo` have meanings of their own, Linux's
 * sig_specific_sicodes but for SIGIO, whose are the POLL_ ones. */
static int signo_has_codes(int signo)
{
    return signo == SIGILL || signo == SIGFPE || signo == SIGSEGV || signo == SIGBUS ||
           signo == SIGTRAP || signo == SIGCHLD || signo == SIGSYS;
}

void fown_signal_io(const struct open_file *ofd, int fd, int code, uint32_t band)
{
    struct fown *f = ofd->owner;
    struct k_siginfo info;
    int signo;

    if (!f) {
        return;
    }
    signo = f->signo;
    k_memset(&info, 0, sizeof(info));
    if (signo == 0) {
        info.code = SI_KERNEL;
        fown_signal(f, SIGIO, &info);
        return;
    }
    info.code = signo_has_codes(signo) ? SI_SIGIO : code;
    info.pid = band; /* the place of si_band, and `status` that of si_fd */
    info.status = fd;
    fown_signal(f, signo, &info);
}

void fown_owe_urgent(struct fown *f)
{
    struct percpu *me = this_cpu();

    if (ref_cmpxchg(&f->owed, 0, 1) != 0) {
        return; /* the one owed is sent after this */
    }
    (void)ref_add(&f->unsent, 1);
    f->next = me->net_owed;
    me->net_owed = fown_get(f);
}

void fown_wait_sent(const struct fown *f)
{
    while (f->unsent != 0) {
        arch_relax();
    }
}

/** `owed` is cleared before the signal, so that urgent data which comes after
 * the owner was read owes another. */
void fown_post(struct fown *owed)
{
    struct k_siginfo info;

    k_memset(&info, 0, sizeof(info));
    info.code = SI_KERNEL;
    while (owed) {
        struct fown *f = owed;

        owed = f->next;
        (void)ref_cmpxchg(&f->owed, 1, 0);
        fown_signal(f, SIGURG, &info);
        (void)ref_add(&f->unsent, (unsigned int)-1);
        fown_put(f);
    }
}
