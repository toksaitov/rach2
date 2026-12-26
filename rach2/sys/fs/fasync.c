/* fasync.c: the signal O_ASYNC asks for, as fasync.h describes it. */

#include "fasync.h"

#include "fd.h"
#include "file.h"
#include "fowner.h"
#include "fuse/device.h"
#include "../arch/arch.h"
#include "../hrtimer.h"
#include "../io/poll.h"
#include "../ipc/pipe.h"
#include "../lib/kerrno.h"
#include "../mm/kheap.h"
#include "../network/driver/tap.h"
#include "../proc/sched.h"
#include "../proc/wait_queue.h"
#include "../syscall_internal.h"
#include "../tty/pty.h"
#include "../tty/tty.h"

/* The reasons a signal gives as its code, by Linux's numbers
 * (include/uapi/asm-generic/siginfo.h). */
#define POLL_IN  1
#define POLL_OUT 2
#define POLL_ERR 4
#define POLL_HUP 6

/* The record of a description with O_ASYNC, which `ofd->fasync` names. */
struct fasync {
    struct wq_waiter wait;      /* on the object's queue; its `wq` is NULL for an
                                 * object that is always ready */
    struct hrtimer timer;       /* sends the signal (`fasync_send`) */
    struct open_file *ofd;      /* outlasts the record */
    struct tty *tty;            /* the terminal that `ofd` is open on, or NULL */
    volatile unsigned int came; /* what to tell the owner of: WQ_DATA, WQ_ROOM,
                                 * WQ_HANGUP and WQ_ERROR */
    uint32_t want;              /* the kinds the description's rights let through */
    int each_room;              /* a pipe's, which tells of each room it makes */
    int fd;                     /* the number F_SETFL or FIOASYNC was given */
};

/**
 * The timer's function: tell the owner of what came since the last signal, each
 * with its code and the band of Linux's table (`band_table`, kernel/signal.c in
 * 6.18). The end of a connection comes before the input a program finds with
 * it, as Linux's tcp_fin sends it, since a second signal of one number is not
 * queued; so data and room together are one signal, whose code is the data's
 * and whose band has both.
 */
static void fasync_send(struct hrtimer *timer)
{
    struct fasync *fa = (struct fasync *)((char *)timer - (char *)&((struct fasync *)0)->timer);
    unsigned int came = arch_atomic_xchg(&fa->came, 0);
    uint32_t band = 0;

    if (came & WQ_DATA) {
        band |= POLLIN | POLLRDNORM;
    }
    if (came & WQ_ROOM) {
        band |= POLLOUT | POLLWRNORM | POLLWRBAND;
    }
    if (came & WQ_HANGUP) {
        fown_signal_io(fa->ofd, fa->fd, POLL_HUP, POLLHUP | POLLERR);
    }
    if (came & WQ_ERROR) {
        fown_signal_io(fa->ofd, fa->fd, POLL_ERR, POLLERR);
    }
    if (band != 0) {
        fown_signal_io(fa->ofd, fa->fd, (came & WQ_DATA) ? POLL_IN : POLL_OUT, band);
    }
}

/**
 * What a wake of the kinds `kinds` tells the owner of: what it names itself
 * (`WQ_TELL`), whatever the description's rights are, and else the data and the
 * room among its kinds that the rights let through, or, without either, a
 * hangup. Room is told of after a write that found none (`fasync_no_room`), and
 * by a pipe always.
 */
static uint32_t told_by(struct fasync *fa, uint32_t kinds)
{
    if (kinds & WQ_TOLD) {
        return kinds >> WQ_TELL_SHIFT;
    }
    if (kinds & (WQ_DATA | WQ_ROOM)) {
        kinds &= ~WQ_HANGUP;
    }
    if ((kinds & WQ_ROOM) && !fa->each_room && arch_atomic_xchg(&fa->ofd->no_room, 0) == 0) {
        kinds &= ~WQ_ROOM;
    }
    return kinds & fa->want;
}

/**
 * The wake of the object's queue, under its lock with interrupts off: note what
 * the owner is to be told of (`told_by`) and start the timer. A terminal's
 * description that is hung up tells of nothing, as Linux's __tty_hangup ends
 * its fasync. Returns 0: the wake woke nobody.
 */
static int fasync_wake(struct wq_waiter *w, uint32_t kinds, unsigned int nest, uint64_t *cpus)
{
    struct fasync *fa = (struct fasync *)((char *)w - (char *)&((struct fasync *)0)->wait);
    unsigned int old;

    (void)nest;
    (void)cpus;
    if ((kinds & WQ_FREE) ||
        (fa->tty && !fa->ofd->tty_console && tty_desc_hung(fa->tty, fa->ofd->tty_hangups))) {
        return 0;
    }
    kinds = told_by(fa, kinds);
    if (kinds == 0) {
        return 0;
    }
    do {
        old = fa->came;
    } while (arch_atomic_cmpxchg(&fa->came, old, old | kinds) != old);
    hrtimer_start(&fa->timer, 0);
    return 0;
}

int fasync_has(const fd_entry_t *e)
{
    if (e->ops && e->type != FD_TYPE_CONSOLE) {
        return (e->ops->flags & FILE_OPS_ASYNC) != 0;
    }
    return e->type == FD_TYPE_CONSOLE || fd_is_net(e);
}

int fasync_on(const struct open_file *ofd)
{
    return ofd->fasync != NULL;
}

/** Take the record `fa` off its queue, wait for a signal it is sending, and
 * free it. After the removal no wake starts the timer. */
static void fasync_end(struct fasync *fa)
{
    wq_entry_remove(&fa->wait);
    (void)hrtimer_cancel(&fa->timer);
    kfree(fa);
}

void fasync_release(struct open_file *ofd)
{
    struct fasync *fa = ofd->fasync;

    if (fa && arch_atomic_cmpxchg_ptr((volatile uintptr_t *)&ofd->fasync, (uintptr_t)fa, 0) ==
                  (uintptr_t)fa) {
        fasync_end(fa);
    }
}

/** The record is on its queue before the description names it, so that nobody
 * else can end it meanwhile. Of two callers that turn O_ASYNC on, the second
 * takes its own off again. */
int32_t fasync_set(fd_entry_t *e, int fd, int on)
{
    struct open_file *ofd = e->ofd;
    struct wait_queue *wq = NULL;
    struct fasync *fa;
    uint64_t serial = 0;
    uint32_t group;
    int32_t rc;

    if (!ofd || !fasync_has(e) || fd_tty_hung(e)) {
        return -ENOTTY;
    }
    if (!on) {
        fasync_release(ofd);
        return 0;
    }
    if (ofd->fasync) {
        return 0;
    }
    if (fuse_device_unmounted(e)) {
        return -EPERM;
    }
    fa = kzalloc(sizeof(*fa));
    if (!fa) {
        return -ENOMEM;
    }
    hrtimer_init(&fa->timer, fasync_send);
    fa->wait.func = fasync_wake;
    fa->ofd = ofd;
    fa->fd = fd;
    fa->tty = fd_tty(e);
    fa->each_room = pipe_is(e);
    fa->want = WQ_HANGUP | ((e->flags & FD_FLAG_READ) ? WQ_DATA : 0u) |
               ((e->flags & FD_FLAG_WRITE) ? WQ_ROOM : 0u);
    if (fa->tty || pty_master_link(e) || tap_is(e)) {
        group = fa->tty ? tty_fg_group(fa->tty, &serial) : 0;
        rc = fown_set_default(ofd, group, serial);
        if (rc != 0) {
            kfree(fa);
            return rc;
        }
    }
    (void)poll_fd(e, POLLIN | POLLOUT, &wq);
    if (wq) {
        wq_entry_add(wq, &fa->wait);
    }
    if (arch_atomic_cmpxchg_ptr((volatile uintptr_t *)&ofd->fasync, 0, (uintptr_t)fa) != 0) {
        fasync_end(fa);
    }
    return 0;
}

/** The mark comes before the look for room: of a wake that made room before the
 * mark, the look sees the room and wakes the queue again, which harms no other
 * waiter, since each tests what it waits for. */
void fasync_no_room(fd_entry_t *e)
{
    struct wait_queue *wq = NULL;

    if (!e->ofd || !e->ofd->fasync) {
        return;
    }
    (void)arch_atomic_xchg(&e->ofd->no_room, 1);
    if ((poll_fd(e, POLLOUT, &wq) & POLLOUT) && wq) {
        wq_wake_pollers(wq, WQ_ROOM);
    }
}

int32_t fasync_wrote(fd_entry_t *e, int32_t rc, uint32_t asked)
{
    if (e->ofd && e->ofd->fasync && (rc == -EAGAIN || (rc >= 0 && (uint32_t)rc < asked))) {
        fasync_no_room(e);
    }
    return rc;
}
