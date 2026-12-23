/*
 * pidfd.c: descriptors that name a process, as pidfd.h describes them.
 */

#include "pidfd.h"

#include "ns.h"
#include "process.h"
#include "tgroup.h"
#include "wait_queue.h"
#include "../irq.h"
#include "../lib/rcu.h"
#include "../lib/refcount.h"
#include "../fs/fd.h"
#include "../fs/file.h"
#include "../io/anon.h"
#include "../mm/kheap.h"
#include "../mm/mm.h"
#include "../syscall.h"
#include "../lib/kerrno.h"
#include "../lib/spinlock.h"

#define PIDFD_NONBLOCK 04000 /* O_NONBLOCK */
#define PIDFD_THREAD   0200  /* O_EXCL */

#define POLLIN     0x001
#define POLLHUP    0x010
#define POLLRDNORM 0x040

/* A pidfd: the thread group of its process and the PID namespace the
 * process has its number in, each held by a reference so that both outlast
 * the reap, and the kernel id it names with the `serial` of that id's
 * lifetime, as Linux's pidfd holds a struct pid: the process's, which its
 * leader has, an exec by another thread included, or for a pidfd of one
 * thread (PIDFD_THREAD) that thread's, which an exec by another thread of
 * the process gives to the leader it ends, as Linux's exchange_tids does.
 * The serial goes with the id (`proc_exchange_pids`), so no thread given
 * the id once its lifetime has ended passes for it. */
struct pidfd {
    struct anon_obj anon;
    struct tgroup *tg;
    struct pidns *ns;
    uint32_t pid;
    uint32_t thread; /* a pidfd of the one thread `pid`, not of the process */
    uint64_t serial; /* the `serial` (process.h) of `pid`'s lifetime */
    /* Its pollers, which a change of that lifetime wakes, the thread's end
     * and the release of its id, as Linux wakes the struct pid's
     * wait_pidfd, and no other thread's (`pidfd_notify`). */
    wait_queue_t polled;
    struct pidfd *next; /* the next on `tg->pidfds`, under `tg->pidfd_lock` */
};

/** The thread of the thread group `tg` whose id is `pid` in the lifetime
 * `serial`, or NULL once it no longer has the id: the record of the id
 * must be a thread of the group, since the id may have been given to
 * another process since, must have the serial, since another thread of the
 * group may have been given it since, and must not be a thread whose id
 * Linux has let go (`proc_tid_gone`). A process pidfd's leader keeps its
 * id until the reap, and an execve of another thread gives the id and the
 * serial to that thread in one move of the index, so all is read between two
 * moves. The caller holds the list lock or is in a read section of RCU, and
 * the record stays while it does. */
static process_t *group_task(const struct tgroup *tg, uint32_t pid, uint64_t serial)
{
    process_t *p;
    uint32_t mark;

    do {
        mark = pid_walk_begin();
        p = get_process_now(pid);
        if (p != NULL && (p->tg != tg || p->serial != serial)) {
            p = NULL;
        }
    } while (pid_walk_again(mark));
    return p;
}

/** `group_task`'s thread with a reference, which the caller drops with
 * `proc_ref_put`, or NULL. */
static process_t *group_task_ref(const struct tgroup *tg, uint32_t pid, uint64_t serial)
{
    process_t *p;

    rcu_read_lock();
    do {
        p = group_task(tg, pid, serial);
    } while (p != NULL && !ref_get_live(&p->refs)); /* as `get_process_ref` */
    rcu_read_unlock();
    return p;
}

/** The thread `pf` names, the leader for a pidfd of a process, or NULL once
 * it no longer has its id, for as long as the read section of RCU the caller
 * is in. */
static process_t *pidfd_task(const struct pidfd *pf)
{
    return group_task(pf->tg, pf->pid, pf->serial);
}

void pidfd_notify(const process_t *p)
{
    struct tgroup *tg = p->tg;
    struct pidfd *pf;
    uint32_t flags = spin_lock_irqsave(&tg->pidfd_lock);

    for (pf = tg->pidfds; pf; pf = pf->next) {
        if (pf->serial == p->serial) {
            wq_wake_all(&pf->polled);
        }
    }
    spin_unlock_irqrestore(&tg->pidfd_lock, flags);
}

/** A read or a write of a pidfd, which has no data: EINVAL, as on Linux. */
static int32_t pidfd_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    (void)e;
    (void)buf;
    (void)count;
    return -EINVAL;
}

static int32_t pidfd_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    (void)e;
    (void)buf;
    (void)count;
    return -EINVAL;
}

/** poll of a pidfd: POLLIN once the whole process has ended (`proc_ended`),
 * or for a pidfd of one thread once that thread has, and POLLHUP too once
 * the process has been reaped or the thread has let its id go, as Linux
 * 6.12's pidfd_poll has it. The pidfd's own queue is woken at each of these
 * changes (`pidfd_notify`).
 *
 * Runs without the big lock: the list lock keeps the thread and its id while
 * they are looked at, as RCU does in Linux's (fs/pidfs.c:252-275 of 6.18). The
 * end of a process is what its parent's wait takes for one, so a program that
 * was told POLLIN and then waits with WNOHANG finds it. */
static short pidfd_poll(fd_entry_t *e, short events, struct wait_queue **wq)
{
    struct pidfd *pf = (struct pidfd *)e->priv;
    const process_t *t;
    uint32_t irq;
    short mask = 0;

    if (wq) {
        *wq = &pf->polled;
    }
    irq = tasklist_read_lock();
    t = pidfd_task(pf);
    if (!t) {
        mask = POLLIN | POLLRDNORM | POLLHUP;
    } else if (pf->thread ? t->state == PROC_ZOMBIE : proc_ended(t)) {
        mask = POLLIN | POLLRDNORM;
    }
    tasklist_read_unlock(irq);
    return (short)((mask & events) | (mask & POLLHUP));
}

/** The last close of a pidfd lets go of its thread group, without the big
 * lock. */
static void pidfd_close(fd_entry_t *e)
{
    pidfd_free((struct pidfd *)e->priv);
    e->priv = NULL;
}

static const struct file_ops pidfd_ops = {
    pidfd_read,  pidfd_write, pidfd_poll, NULL,
    pidfd_close, NULL,        NULL,       FILE_OPS_UNLOCKED | FILE_OPS_POLL_UNLOCKED};

struct pidfd *pidfd_new(process_t *p, int thread)
{
    struct ns_common *ns = ns_of(p, NS_PID);
    const process_t *named;
    struct pidfd_ref ref;
    struct pidfd *pf;
    uint32_t flags;

    ref.tg = p->tg;
    ref.ns = (struct pidns *)ns;
    ref.thread = thread != 0;
    flags = tasklist_read_lock(); /* an execve exchanges ids and serials */
    ref.pid = thread ? p->pid : p->tgid;
    named = thread ? NULL : get_process(ref.pid);
    ref.serial = named && named->tg == p->tg ? named->serial : p->serial;
    tasklist_read_unlock(flags);
    pf = pidfd_of_ref(&ref);
    ns_put(ns);
    return pf;
}

struct pidfd *pidfd_of_ref(const struct pidfd_ref *ref)
{
    struct pidfd *pf = kzalloc(sizeof(*pf));
    uint32_t flags;

    if (pf) {
        pf->anon.name = "[pidfd]";
        pf->tg = ref->tg;
        tgroup_get(pf->tg);
        pf->ns = pidns_get(ref->ns);
        pf->pid = ref->pid;
        pf->thread = ref->thread;
        pf->serial = ref->serial;
        wait_queue_init(&pf->polled);
        flags = spin_lock_irqsave(&pf->tg->pidfd_lock);
        pf->next = pf->tg->pidfds;
        pf->tg->pidfds = pf;
        spin_unlock_irqrestore(&pf->tg->pidfd_lock, flags);
    }
    return pf;
}

void pidfd_install(struct pidfd *pf, int fd, int nonblock)
{
    fd_entry_t *e = fd_slot(current_proc->fds, fd);

    e->type = FD_TYPE_ANON;
    e->ops = &pidfd_ops;
    e->priv = pf;
    e->flags = FD_FLAG_READ | FD_FLAG_WRITE | FD_FLAG_CLOEXEC;
    if (nonblock) {
        e->ofd->status_flags |= OFD_NONBLOCK;
    }
    if (pf->thread) {
        e->ofd->status_flags |= OFD_EXCL;
    }
    fd_install(current_proc->fds, fd);
}

void pidfd_free(struct pidfd *pf)
{
    struct pidfd **link;
    uint32_t flags;

    if (pf) {
        flags = spin_lock_irqsave(&pf->tg->pidfd_lock);
        link = &pf->tg->pidfds;
        while (*link != pf) {
            link = &(*link)->next;
        }
        *link = pf->next;
        spin_unlock_irqrestore(&pf->tg->pidfd_lock, flags);
        wq_wake_free(&pf->polled);
        tgroup_put(pf->tg);
        ns_put(&pf->ns->c);
        kfree(pf);
    }
}

int32_t pidfd_lookup(int fd, process_t **out, int *nonblock)
{
    fd_entry_t *e = current_proc ? fd_get(current_proc->fds, fd) : NULL;
    const struct pidfd *pf;

    if (!e || e->ops != &pidfd_ops) {
        return -EBADF;
    }
    pf = (const struct pidfd *)e->priv;
    *out = group_task_ref(pf->tg, pf->pid, pf->serial);
    if (nonblock) {
        *nonblock = e->ofd && (e->ofd->status_flags & OFD_NONBLOCK) != 0;
    }
    return 0;
}

/** The count of ids and the ids `pidfd_fdinfo_ids` gives for the thread `t`,
 * NULL for one that has let its id go. The caller is in a read section of
 * RCU. */
static int task_ids(const process_t *t, uint32_t pidns_ino, int32_t *ids)
{
    const struct pidns *own;
    const struct pidns *ns;
    uint32_t l;
    int n = 1;

    if (!t) {
        ids[0] = -1;
        return 1;
    }
    own = proc_pidns(t);
    for (ns = own; ns; ns = ns->parent) {
        if (pidns_ino ? ns->c.inum == pidns_ino : ns == proc_pidns(current_proc)) {
            break;
        }
    }
    if (!ns) {
        ids[0] = 0;
        return 1;
    }
    /* The first namespace's numbers are the kernel ids. */
    ids[0] = (int32_t)(ns->level ? t->nspid[ns->level] : t->pid);
    for (l = ns->level + 1u; l <= own->level; l++) {
        ids[n++] = (int32_t)t->nspid[l];
    }
    return n;
}

int pidfd_fdinfo_ids(const fd_entry_t *e, uint32_t pidns_ino, int32_t *ids)
{
    int n;

    if (e->ops != &pidfd_ops) {
        return 0;
    }
    rcu_read_lock();
    n = task_ids(pidfd_task((const struct pidfd *)e->priv), pidns_ino, ids);
    rcu_read_unlock();
    return n;
}

int32_t pidfd_ref_get(int fd, struct pidfd_ref *ref)
{
    fd_entry_t *e = current_proc ? fd_get(current_proc->fds, fd) : NULL;
    const struct pidfd *pf;

    if (!e || e->ops != &pidfd_ops) {
        return -EBADF;
    }
    pf = (const struct pidfd *)e->priv;
    ref->tg = pf->tg;
    tgroup_get(ref->tg);
    ref->ns = pidns_get(pf->ns);
    ref->pid = pf->pid;
    ref->serial = pf->serial;
    ref->thread = pf->thread;
    return 0;
}

/** The leader's record, and with it the id's serial, stays while the caller
 * runs: an exec by another thread takes the leader's place only once every
 * other thread has ended. */
void pidfd_ref_self(struct pidfd_ref *ref)
{
    ref->tg = current_proc->tg;
    tgroup_get(ref->tg);
    ref->ns = pidns_get(proc_pidns(current_proc));
    ref->pid = current_proc->tgid;
    ref->serial = current_proc->tg->leader->serial;
    ref->thread = 0;
}

process_t *pidfd_ref_task(const struct pidfd_ref *ref)
{
    return group_task_ref(ref->tg, ref->pid, ref->serial);
}

int pidfd_ref_seen(const struct pidfd_ref *ref)
{
    return pidns_seen(ref->ns);
}

void pidfd_ref_put(struct pidfd_ref *ref)
{
    tgroup_put(ref->tg);
    ns_put(&ref->ns->c);
    ref->tg = NULL;
    ref->ns = NULL;
}

process_t *pidfd_process(process_t *t)
{
    return t && t->pid == t->tgid ? t : NULL;
}

/** Hold in `*ref` the process that `p` leads, or the thread `p` alone when
 * `thread` is not zero, until `pidfd_ref_put`: 0, -ESRCH when `p` is NULL or
 * has let its id go, or -EINVAL when a process is asked for and `p` leads
 * none. The caller holds the list lock, under which an exec changes a
 * thread's ids. */
static int32_t ref_of_task(const process_t *p, int thread, struct pidfd_ref *ref)
{
    if (proc_tid_gone(p)) {
        return -ESRCH;
    }
    if (!thread && p->pid != p->tgid) {
        return -EINVAL;
    }
    ref->tg = p->tg;
    tgroup_get(ref->tg);
    ref->ns = pidns_get(proc_pidns(p));
    ref->pid = p->pid;
    ref->thread = thread != 0;
    ref->serial = p->serial;
    return 0;
}

/** Hold in `*ref` the process, or for `thread` the thread, that `pid` names
 * for the caller, until `pidfd_ref_put`: 0, or `ref_of_task`'s error. The
 * list lock is enough, as Linux's find_get_pid finds a struct pid under
 * RCU. */
static int32_t ref_named(uint32_t pid, int thread, struct pidfd_ref *ref)
{
    uint32_t irq = tasklist_read_lock();
    int32_t rc = ref_of_task(proc_named(pid), thread, ref);

    tasklist_read_unlock(irq);
    return rc;
}

/** pidfd_open(2) of a pid and the flags PIDFD_NONBLOCK and PIDFD_THREAD: the
 * descriptor, -EINVAL for another flag, a pid that is not above 0, or a
 * thread that leads no process when a process is asked for, -ESRCH for a pid
 * that names nothing, -ENOMEM, or `fd_alloc`'s error. Runs without the big
 * lock. */
long sys_pidfd_open(struct isr_params *params)
{
    int32_t pid = (int32_t)SC_ARG(params, 0);
    uint32_t flags = (uint32_t)SC_ARG(params, 1);
    struct pidfd_ref ref;
    struct pidfd *pf;
    int32_t rc;
    int fd;

    if ((flags & ~(uint32_t)(PIDFD_NONBLOCK | PIDFD_THREAD)) != 0 || pid <= 0) {
        return -EINVAL;
    }
    rc = ref_named((uint32_t)pid, (flags & PIDFD_THREAD) != 0, &ref);
    if (rc != 0) {
        return rc;
    }
    pf = pidfd_of_ref(&ref);
    pidfd_ref_put(&ref);
    if (!pf) {
        return -ENOMEM;
    }
    fd = fd_alloc(current_proc->fds);
    if (fd < 0) {
        pidfd_free(pf);
        return fd;
    }
    pidfd_install(pf, fd, (flags & PIDFD_NONBLOCK) != 0);
    return fd;
}

/** Whether the caller may take descriptors of the thread `t`: one of its
 * own process, or one it could attach to with ptrace, as Linux's
 * PTRACE_MODE_ATTACH_REALCREDS check has it: the caller holding
 * CAP_SYS_PTRACE, or its real user and group IDs each of `t`'s three, and
 * `t` dumpable and permitted no capability the caller's permitted set lacks
 * (`proc_cred_covers`). */
static int may_take_fds(const process_t *t)
{
    if (t->tg == current_proc->tg || proc_capable(current_proc, CAP_SYS_PTRACE)) {
        return 1;
    }
    return proc_cred_covers(t, 0) && proc_dumpable(t);
}

/** Hold in `src` the descriptor `targetfd` of the thread `t`, which the caller
 * holds, with its process kept from an exec, as Linux's __pidfd_fget keeps it,
 * so that the rights judged here open no descriptor of the program it runs
 * next. 0, or a negative errno with nothing held. */
static int32_t hold_fd(const process_t *t, int targetfd, fd_entry_t *src)
{
    int32_t rc = proc_exec_read_lock(t);

    if (rc != 0) {
        return rc;
    }
    if (!may_take_fds(t)) {
        rc = -EPERM;
    } else if (fd_peek_hold(t, targetfd, src) != 0) {
        rc = t->fds ? -EBADF : -ESRCH;
    }
    proc_exec_read_unlock(t);
    return rc;
}

/** Put the copy `src`, which this takes over, at a new descriptor of the
 * caller, closed by an exec: the descriptor, or a negative errno. The caller
 * holds no exec_update_lock, since the room for the descriptor may be had by
 * writing back a file. */
static int32_t install_fd(fd_entry_t *src)
{
    fd_entry_t *dst;
    int fd = fd_alloc(current_proc->fds);

    if (fd < 0) {
        fd_peek_drop(src);
        return fd;
    }
    dst = fd_slot(current_proc->fds, fd);
    fd_ofd_unref(dst->ofd);
    dst->type = src->type;
    dst->node = src->node;
    dst->sock = src->sock;
    dst->ops = src->ops;
    dst->priv = src->priv;
    dst->dev = src->dev;
    dst->ofd = src->ofd;
    dst->flags = (src->flags & (FD_FLAG_READ | FD_FLAG_WRITE | FD_FLAG_PATH)) | FD_FLAG_CLOEXEC;
    fd_install(current_proc->fds, fd);
    return fd;
}

long sys_pidfd_getfd(struct isr_params *params)
{
    process_t *t;
    fd_entry_t src;
    int32_t rc;

    if (SC_ARG(params, 2) != 0) {
        return -EINVAL;
    }
    rc = pidfd_lookup((int)SC_ARG(params, 0), &t, NULL);
    if (rc == 0) {
        rc = t ? hold_fd(t, (int)SC_ARG(params, 1), &src) : -ESRCH;
        proc_ref_put(t);
    }
    return rc == 0 ? install_fd(&src) : rc;
}
