/*
 * tty.c: the terminal object, an N_TTY line discipline with a queue of
 * waiting readers, and console_tty, which writes to the screen (VGA text or
 * the framebuffer console, display/fbcon.c) and to the serial port.
 *
 * The discipline (n_tty.c) has no kernel dependencies and is host-tested;
 * this file makes readers wait and wakes them, posts the signals the
 * discipline recognizes, and drains the console's serial ring. A reader waits
 * in tty_read until tty_input_char (from the keyboard drivers or the serial
 * drain) completes a line; output and echo leave through each tty's sink.
 * The console's echo is held at receipt and written with interrupts on by a
 * thread: its next writer, or its echo thread, kconsoled.
 */

#include "tty.h"
#include "../svctimer.h"
#include "../proc/tgroup.h"
#include "../proc/sched.h"
#include "../arch/arch.h"
#include "../mm/usercopy.h"
#include "../latency.h"
#include "../timer.h"
#include "../rtc.h"

#include "../usb/usb.h"
#include "../io/poll.h"
#include "../serial.h"
#include "../kd.h"
#include "../kio.h"
#include "../display/blank.h"
#include "../klog.h"
#include "../lib/kirq.h"
#include "../lib/kstring.h"
#include "../lib/kerrno.h"
#include "../lib/ksignal.h"

/* Most serial bytes drained into the discipline per interrupt-side pump
 * call, so a flood cannot hold interrupts off for an unbounded stretch. The
 * reader's own drain empties the ring, since a reader that parks with bytes
 * still in the ring is woken for them only by the console's timer. */
#define TTY_PUMP_BUDGET 64
/* Most bytes of echo held a sink that defers its echo (`echo_kick`) takes
 * in one batch, between two service points: a byte to COM1 waits on the
 * UART's transmitter for 87 microseconds, so a batch runs for some 6 ms. */
#define TTY_ECHO_BATCH  64

/* The class of the order of locks is `tty_mutex` (lib/lockdep.h). */
struct mutex tty_mutex = {0,
                          -1,
                          0,
                          {0}
#ifdef RACH2_LOCKDEP
                          ,
                          LOCKDEP_MAP_STATIC("tty_mutex")
#endif
};

static void console_run(void);

/* What the console has to do that no interrupt of its serial port brings
 * (`console_next`). */
static struct svc_timer console_timer = SVC_TIMER_INIT(console_run);

/* VTIME's unit, a tenth of a second, in milliseconds. */
#define TTY_VTIME_MS 100u

/** A sink that discards: tty_init installs it when the caller gives none, so
 * the discipline's echo and output never call through NULL. */
static void null_sink(void *ctx, unsigned char c)
{
    (void)ctx;
    (void)c;
}

uint32_t tty_lock(struct tty *t)
{
    return spin_lock_irqsave(&t->lock);
}

/** The LED follows output's flow as it is once the lock is let go
 * (`kd_scroll_lock`), so that of two changes at once the later one shows. */
void tty_unlock(struct tty *t, uint32_t flags)
{
    uint64_t due = t->sig_due;
    uint64_t serial = t->sig_serial;
    int pgid = t->sig_pgid;
    int led = t->led_due;
    int signo;

    t->sig_due = 0;
    t->led_due = 0;
    spin_unlock_irqrestore(&t->lock, flags);
    if (led) {
        kd_scroll_lock();
    }
    for (signo = 1; due != 0; signo++) {
        if (due & KSIG_BIT(signo)) {
            due &= ~KSIG_BIT(signo);
            tty_signal_group(pgid, serial, signo);
        }
    }
}

void tty_init(struct tty *t, n_tty_out_fn sink, void *sink_ctx)
{
    spin_lock_init(&t->lock, "tty");
    n_tty_init(&t->ldisc);
    wait_queue_init(&t->input_wq);
    t->space_wq = NULL;
    t->winsize.ws_row = 25;
    t->winsize.ws_col = 80;
    t->winsize.ws_xpixel = 0;
    t->winsize.ws_ypixel = 0;
    t->sink = sink ? sink : null_sink;
    t->sink_ctx = sink_ctx;
    t->room = NULL;
    t->pump = NULL;
    t->outq = NULL;
    t->flush = NULL;
    t->flow = NULL;
    t->echo_kick = NULL;
    t->sig_due = 0;
    t->led_due = 0;
    t->writing = 0;
    t->sid = 0;
    t->fg_pgid = 0;
    t->fg_serial = 0;
    t->fg_nums.ns = NULL;
    t->hungup = 0;
    t->vhangups = 0;
}

/** Signal the processes of `pgid`, from a call or an interrupt, each through
 * its leader, zombie or not, as Linux
 * 6.12.115's __kill_pgrp_info does (kernel/signal.c:1478-1479). Only the
 * group of the lifetime `serial` is taken, as Linux walks one struct pid's
 * list, which stays empty once its group has ended. A process whose threads
 * have all ended and a kernel thread take nothing; a process's unfinished
 * forks get the signal (`signal_post_multi`). */
void tty_signal_group_locked(int pgid, uint64_t serial, int signo)
{
    process_t *p;
    struct k_siginfo info;

    if (pgid == 0) {
        return;
    }
    k_memset(&info, 0, sizeof(info));
    info.code = SI_KERNEL;
    pgrp_for_each(p, (uint32_t)pgid)
    {
        process_t *target = signal_process_target(p);

        if (target && target->pgrp_serial == serial) {
            signal_post_multi(target, signo, &info);
        }
    }
}

/** The list lock is held throughout, as Linux's kill_pgrp holds
 * `tasklist_lock`. */
void tty_signal_group(int pgid, uint64_t serial, int signo)
{
    uint32_t flags;

    if (pgid == 0) {
        return;
    }
    flags = tasklist_read_lock();
    tty_signal_group_locked(pgid, serial, signo);
    tasklist_read_unlock(flags);
}

/**
 * Leave an ISIG-recognized signal for the tty's foreground process group to
 * the end of the lock's hold (`tty_unlock`).
 *
 * The target is the foreground group, not current_proc, which (when input is
 * fed from an IRQ) may be an unrelated process, and not a single process: a ^C
 * reaches every member of the foreground group.
 */
static void tty_deliver_signal(struct tty *t, int signo)
{
    t->sig_due |= KSIG_BIT(signo);
    t->sig_pgid = t->fg_pgid;
    t->sig_serial = t->fg_serial;
}

uint32_t tty_fg_seen(const struct tty *t)
{
    return t->fg_pgid > 0 ? pid_nums_seen(&t->fg_nums, (uint32_t)t->fg_pgid) : 0;
}

uint32_t tty_fg_group(struct tty *t, uint64_t *serial)
{
    uint32_t flags = tty_lock(t), group = t->fg_pgid > 0 ? (uint32_t)t->fg_pgid : 0;

    *serial = t->fg_serial;
    tty_unlock(t, flags);
    return group;
}

int tty_is_ctty(const struct tty *t, const process_t *p)
{
    return t->sid != 0 && t->sid == (int)p->sid && !p->tg->tty_detached;
}

int tty_is_background(struct tty *t, int sid, int pgid, uint64_t serial)
{
    return t->sid != 0 && t->sid == sid && t->fg_pgid != 0 &&
           (t->fg_pgid != pgid || t->fg_serial != serial);
}

/**
 * A live thread of the user process numbered `pid`, as a member's
 * parent_pid names its parent, or NULL once every thread has ended. A
 * leader that has exited while its other threads run is a zombie, but the
 * process lives on and its children keep it as their parent, so any live
 * thread answers for it; every thread has the process's group and session.
 * The caller holds the list lock.
 */
static process_t *tty_live_process(uint32_t pid)
{
    const process_t *leader = get_process(pid);
    process_t *p;

    if (!leader || leader->pid != leader->tgid) {
        return NULL;
    }
    tgroup_for_each(p, leader->tg)
    {
        if (p->state != PROC_ZOMBIE && p->space_root != 0) {
            return p;
        }
    }
    return NULL;
}

/**
 * Whether process group `pgid` is orphaned, as Linux's
 * will_become_orphaned_pgrp: no live member has a parent in another group
 * of the same session. A member whose parent is init, or has gone, does not
 * count.
 */
static int tty_pgrp_orphaned(int pgid)
{
    process_t *p, *parent;
    uint32_t flags = tasklist_read_lock();
    int orphaned = 1;

    pgrp_for_each(p, (uint32_t)pgid)
    {
        if (p->state == PROC_ZOMBIE || p->space_root == 0 || p->parent_pid <= 1) {
            continue;
        }
        parent = tty_live_process(p->parent_pid);
        if (parent && (int)parent->pgid != pgid && parent->sid == p->sid) {
            orphaned = 0;
            break;
        }
    }
    tasklist_read_unlock(flags);
    return orphaned;
}

/**
 * Whether the calling process is in the background of `t`, its controlling
 * terminal. Another process's setpgid of the caller may be half seen, its
 * group's number without its lifetime, which reads as the background, never as
 * the foreground.
 */
static int tty_behind(struct tty *t, const process_t *self)
{
    uint32_t flags;
    int behind;

    if (!tty_is_ctty(t, self)) {
        return 0;
    }
    flags = tty_lock(t);
    behind = tty_is_background(t, (int)self->sid, (int)self->pgid, self->pgrp_serial);
    tty_unlock(t, flags);
    return behind;
}

/**
 * As Linux's __tty_check_change: when another group is in the foreground of the
 * terminal `t` that controls the caller's session, a SIGTTOU the caller blocks
 * or ignores lets the change go ahead and a SIGTTIN so treated is EIO; an
 * orphaned group, which no shell would continue, is EIO; otherwise the signal
 * goes to the caller's group and the call is EINTR, which the dispatcher
 * restarts once the group is continued.
 *
 * A process in the foreground, or on another terminal, needs the terminal's
 * lock alone. One that seems in the background is judged by its group's number
 * and lifetime read in one hold of the list lock, under which a setpgid changes
 * both, as Linux reads one struct pid.
 */
int tty_job_check(struct tty *t, int signo)
{
    process_t *self = current_proc;
    uint64_t serial;
    uint32_t flags;
    int sid, pgid, behind;

    if (!self || !tty_behind(t, self)) {
        return 0;
    }
    flags = tasklist_read_lock();
    sid = (int)self->sid;
    pgid = (int)self->pgid;
    serial = self->pgrp_serial;
    tasklist_read_unlock(flags);
    flags = tty_lock(t);
    behind = tty_is_background(t, sid, pgid, serial);
    tty_unlock(t, flags);
    if (!behind) {
        return 0;
    }
    if ((self->sig_blocked & KSIG_BIT(signo)) || self->sigacts[signo].handler == KSIG_IGN) {
        return signo == SIGTTIN ? -EIO : 0;
    }
    if (tty_pgrp_orphaned(pgid)) {
        return -EIO;
    }
    tty_signal_group(pgid, serial, signo);
    return -EINTR;
}

/**
 * The interrupt-side drain (console_service) drains the console only while
 * its sid is nonzero, and then delivers a signal to fg_pgid and fg_serial by
 * value, so a torn update (sid already set while fg_pgid is still 0) would
 * send a serial ^C or ^Z to group 0, which drops it. Under the lock the
 * stores are one step to that drain and to a master's write.
 */
void tty_set_owner(struct tty *t, int sid, int pgid, uint64_t serial)
{
    uint32_t flags = tty_lock(t);

    t->sid = sid;
    t->fg_pgid = pgid;
    t->fg_serial = serial;
    tty_unlock(t, flags);
    if (t == &console_tty && sid != 0 && serial_data_available()) {
        svc_timer_in(&console_timer, 1); /* what was typed for no session */
    }
}

void tty_set_session(struct tty *t, int sid, int pgid, uint64_t serial)
{
    tty_set_owner(t, sid, pgid, serial);
    pid_nums_set(&t->fg_nums, (uint32_t)pgid);
}

int tty_session_of(const struct tty *t)
{
    return *(const volatile int *)&t->sid;
}

void tty_set_foreground(struct tty *t, int pgid, uint64_t serial)
{
    uint32_t flags;

    flags = tty_lock(t);
    t->fg_pgid = pgid;
    t->fg_serial = serial;
    tty_unlock(t, flags);
    pid_nums_set(&t->fg_nums, (uint32_t)pgid);
}

void tty_resize(struct tty *t, const struct tty_winsize *ws)
{
    uint32_t flags = tty_lock(t);

    if (t->winsize.ws_row != ws->ws_row || t->winsize.ws_col != ws->ws_col ||
        t->winsize.ws_xpixel != ws->ws_xpixel || t->winsize.ws_ypixel != ws->ws_ypixel) {
        t->winsize = *ws;
        tty_deliver_signal(t, SIGWINCH);
    }
    tty_unlock(t, flags);
}

void tty_winsize_of(struct tty *t, struct tty_winsize *ws)
{
    uint32_t flags = tty_lock(t);

    *ws = t->winsize;
    tty_unlock(t, flags);
}

/** Linux 6.12's disassociate_ctty (drivers/tty/tty_jobctrl.c) for a pty,
 * and for any terminal on TIOCNOTTY. */
void tty_disassociate(struct tty *t, int on_exit)
{
    if (t->fg_pgid != 0) {
        tty_signal_group(t->fg_pgid, t->fg_serial, SIGHUP);
        if (!on_exit) {
            tty_signal_group(t->fg_pgid, t->fg_serial, SIGCONT);
        }
    }
    tty_set_session(t, 0, 0, 0);
}

/**
 * It holds for the login shell an init started (which calls setsid and claims
 * the console with TIOCSCTTY), for a program the kernel shell ran (for which
 * `exec_program` publishes the sid), and for any later leader that claimed
 * the console with TIOCSCTTY. It does not hold for a member of a job group in
 * the owning session, whose exit must leave the terminal to the shell.
 */
int tty_console_owned_by_leader(int sid, int pid)
{
    return console_tty.sid != 0 && console_tty.sid == sid && sid == pid;
}

/** Whether echo is held for `t`'s `echo_kick` and output runs. The lock is
 * held. */
static int tty_echo_due(const struct tty *t)
{
    return t->echo_kick && t->ldisc.echo_head != t->ldisc.echo_tail && !t->ldisc.stopped;
}

/** Call `echo_kick` while echo is held for it and output runs. The lock is
 * held. */
static void tty_echo_kick(struct tty *t)
{
    if (tty_echo_due(t)) {
        t->echo_kick(t);
    }
}

/**
 * Tell `flow` that output stopped or restarted, when `stopped` differs from
 * `was`, the discipline's state before; a restart wakes the writers and the
 * pollers for POLLOUT on `input_wq`, and the thread of a terminal whose echo
 * held waits for one (`echo_kick`), as Linux's VSTART leads to
 * process_echoes. The lock is held.
 */
static void tty_flow_changed(struct tty *t, int was)
{
    if (t->ldisc.stopped == was) {
        return;
    }
    if (t->flow) {
        t->flow(t, t->ldisc.stopped ? TTY_FLOW_STOP : TTY_FLOW_START);
    }
    if (!t->ldisc.stopped) {
        wq_wake(&t->input_wq, WQ_ROOM);
        tty_echo_kick(t);
    }
}

/** The bytes `t`'s sink can take now (`room`). */
static unsigned int tty_room(struct tty *t)
{
    return t->room ? t->room(t) : ~0u;
}

/** The most echo held `t`'s sink takes in one step: its room, and no more
 * than TTY_ECHO_BATCH where the echo is deferred (`echo_kick`). */
static unsigned int tty_echo_room(struct tty *t)
{
    unsigned int room = tty_room(t);

    return t->echo_kick && room > TTY_ECHO_BATCH ? TTY_ECHO_BATCH : room;
}

/** Give the echo held to the sink, unless output is stopped, as far as its
 * room allows, and tell `flow` when any went; where the echo is deferred
 * (`echo_kick`), wake the thread that writes it instead, since a wait's
 * predicate and an interrupt call this and a write to COM1 needs
 * interrupts on. The lock is held. */
static void tty_echo_out(struct tty *t)
{
    if (t->echo_kick) {
        tty_echo_kick(t);
    } else if (n_tty_echo_flush(&t->ldisc, t->sink, t->sink_ctx, tty_room(t)) > 0 && t->flow) {
        t->flow(t, TTY_FLOW_DATA);
    }
}

/* Where `tty_echo_batch` puts the echo it takes off the queue. */
struct tty_echo_buf {
    unsigned char *buf;
    int n;
};

/** The sink of `tty_echo_batch`'s take: keep `c` in the buffer `ctx`. */
static void tty_echo_keep(void *ctx, unsigned char c)
{
    struct tty_echo_buf *b = (struct tty_echo_buf *)ctx;

    b->buf[b->n++] = c;
}

/**
 * Give one batch of the echo held to the sink, unless output is stopped,
 * and return the bytes given. Where the echo is deferred (`echo_kick`), at
 * most TTY_ECHO_BATCH bytes are taken off the queue under the lock and
 * written without it, with interrupts on, so that COM1's receive interrupt is
 * served while they go, as Linux's process_echoes writes through the driver
 * under the tty's locks and not with interrupts masked; an interrupt adds echo
 * only behind them. Any other terminal's sink takes as much as its room
 * allows under the lock. Process context.
 */
static int tty_echo_batch(struct tty *t)
{
    unsigned char buf[TTY_ECHO_BATCH];
    struct tty_echo_buf b;
    uint32_t flags = tty_lock(t);
    int i;

    if (!t->echo_kick) {
        i = n_tty_echo_flush(&t->ldisc, t->sink, t->sink_ctx, tty_room(t));
        tty_unlock(t, flags);
        return i;
    }
    b.buf = buf;
    b.n = 0;
    (void)n_tty_echo_flush(&t->ldisc, tty_echo_keep, &b, tty_echo_room(t));
    tty_unlock(t, flags);
    for (i = 0; i < b.n; i++) {
        t->sink(t->sink_ctx, buf[i]);
    }
    return b.n;
}

/** The echo sink of a receive on a terminal whose sink has a `room`: the
 * sink while it has room for the byte, and the echo held otherwise, so that
 * echo waits for room as Linux's does and is never dropped. `ctx` is the
 * terminal. */
static void tty_room_sink(void *ctx, unsigned char c)
{
    struct tty *t = (struct tty *)ctx;

    if (t->room(t) > 0) {
        t->sink(t->sink_ctx, c);
    } else {
        n_tty_hold_echo(&t->ldisc, c);
    }
}

/**
 * Run `c` through the discipline as Linux's n_tty_receive_char_special and
 * isig: a signal is due to the foreground group, and without NOFLSH the output
 * queued is discarded before the signal character's echo; then a change of
 * output flow goes to `flow`. Where the echo is deferred (`echo_kick`), all
 * of it is held, as Linux's n_tty queues echo at receipt, and the thread
 * that writes it is woken; any other terminal's echo goes to its sink as
 * far as its room allows, the rest held, which then goes as far as the
 * room allows. From an interrupt as well.
 */
void tty_receive(struct tty *t, unsigned char c, int looked)
{
    n_tty_out_fn out = t->sink;
    void *ctx = t->sink_ctx;
    int was = t->ldisc.stopped;
    int signo = 0;

    if (t->room) {
        out = tty_room_sink;
        ctx = t;
    }
    t->ldisc.echo_defer = t->echo_kick != NULL;
    if (looked) {
        n_tty_receive_looked(&t->ldisc, c, out, ctx, &signo);
    } else {
        n_tty_receive(&t->ldisc, c, out, ctx, &signo);
    }
    if (signo != 0) {
        tty_deliver_signal(t, signo);
        if (!(t->ldisc.tio.c_lflag & NOFLSH) && t->flush) {
            t->flush(t, TTY_FLUSH_IN | TTY_FLUSH_OUT);
        }
    }
    t->ldisc.echo_defer = 0;
    if (t->echo_kick) {
        tty_echo_kick(t);
    } else {
        n_tty_echo_flush(&t->ldisc, t->sink, t->sink_ctx, tty_room(t));
    }
    tty_flow_changed(t, was);
}

void tty_input_wake(struct tty *t, unsigned int held)
{
    if (n_tty_held(&t->ldisc) < held) {
        wq_wake(t->space_wq, WQ_ROOM);
    }
    if (n_tty_readable(&t->ldisc)) {
        if (t->ready_us == 0) {
            t->ready_us = timer_now_us();
        }
        wq_wake(&t->input_wq, WQ_DATA);
    } else if (!(t->ldisc.tio.c_lflag & ICANON) && n_tty_inq(&t->ldisc) > 0) {
        /* Not readable to poll, but a read for fewer than VMIN bytes, or
         * one whose VTIME timer starts or restarts, needs to see it. */
        wq_wake(&t->input_wq, 0);
    }
}

void tty_input_char(struct tty *t, unsigned char c)
{
    uint32_t flags = tty_lock(t);
    unsigned int held = n_tty_held(&t->ldisc);

    tty_receive(t, c, 0);
    tty_input_wake(t, held);
    tty_unlock(t, flags);
}

void tty_input_bytes(struct tty *t, const char *bytes, unsigned int count)
{
    uint32_t flags = tty_lock(t);
    unsigned int held = n_tty_held(&t->ldisc);
    unsigned int i;

    for (i = 0; i < count; i++) {
        if (t->sig_due != 0) {
            tty_unlock(t, flags);
            flags = tty_lock(t);
        }
        tty_receive(t, (unsigned char)bytes[i], 0);
    }
    tty_input_wake(t, held);
    tty_unlock(t, flags);
}

int tty_lookahead(struct tty *t, unsigned char c, int echo)
{
    int was = t->ldisc.stopped;
    int changed = n_tty_lookahead(&t->ldisc, c);

    tty_flow_changed(t, was);
    if (echo && was && !t->ldisc.stopped) {
        tty_echo_out(t);
    }
    return changed;
}

/**
 * TCOOFF and TCOON set and clear `tco_stopped` around Linux's stop_tty and
 * start_tty; a TCOON does not give the echo held to the sink, which the next
 * input or write does, as on Linux, or the thread a terminal that defers its
 * echo wakes (`echo_kick`). TCIOFF and TCION give their character
 * to the sink without output processing, as the driver's write does, and
 * restart and stop output again around it when VSTOP stopped it, which a
 * pty's master in packet mode sees as TIOCPKT_START and TIOCPKT_STOP. Under
 * TCOOFF's stop, which start_tty does not lift, a sink with a `room`, a
 * pty's, takes nothing, as Linux's pty_write refuses while stopped, and the
 * console's screen and COM1 take the character, as Linux's con_write and
 * uart_send_xchar write through any stop; they may wait for the port, so the
 * lock is let go around them.
 */
int tty_tcflow(struct tty *t, int action)
{
    struct n_tty *ld = &t->ldisc;
    uint32_t flags;
    int was;
    unsigned char c;

    if (action < TTY_TCOOFF || action > TTY_TCION) {
        return -EINVAL;
    }
    flags = tty_lock(t);
    was = ld->stopped;
    if (action == TTY_TCOOFF && !ld->tco_stopped) {
        ld->tco_stopped = 1;
        n_tty_stop(ld);
    } else if (action == TTY_TCOON && ld->tco_stopped) {
        ld->tco_stopped = 0;
        n_tty_start(ld);
    } else if (action == TTY_TCIOFF || action == TTY_TCION) {
        c = ld->tio.c_cc[action == TTY_TCIOFF ? VSTOP : VSTART];
        if (c != 0 && (!ld->tco_stopped || !t->room)) {
            int lift = was && !ld->tco_stopped;

            if (lift && t->flow) {
                t->flow(t, TTY_FLOW_START);
            }
            if (t->room) {
                t->sink(t->sink_ctx, c);
            } else {
                tty_unlock(t, flags);
                t->sink(t->sink_ctx, c);
                flags = tty_lock(t);
                was = ld->stopped;
            }
            if (t->flow) {
                t->flow(t, TTY_FLOW_DATA);
            }
            if (lift && t->flow) {
                t->flow(t, TTY_FLOW_STOP);
            }
        }
    }
    tty_flow_changed(t, was);
    tty_unlock(t, flags);
    return 0;
}

/* A writer's wait for stopped output to restart. */
struct tty_out_wait {
    struct tty *t;
    /* the vhangups when the writer's description opened, or NULL for one
     * no hangup reaches */
    const uint32_t *opened;
};

/** Whether the writer's description of `w` is hung up. */
static int tty_out_hung(const struct tty_out_wait *w)
{
    return w->opened && tty_desc_hung(w->t, *w->opened);
}

/** The writer's wait predicate: drain the pump, then whether output runs
 * or the description has been hung up. */
static int tty_output_cond(void *arg)
{
    struct tty_out_wait *w = (struct tty_out_wait *)arg;
    uint32_t flags;
    int go;

    if (w->t->pump) {
        w->t->pump(w->t);
    }
    flags = tty_lock(w->t);
    go = !w->t->ldisc.stopped || tty_out_hung(w);
    tty_unlock(w->t, flags);
    return go;
}

int tty_wait_output(struct tty *t, int nonblock, const uint32_t *opened)
{
    struct tty_out_wait w;
    int go, rc;

    w.t = t;
    w.opened = opened;
    for (;;) {
        go = tty_output_cond(&w);
        if (tty_out_hung(&w)) {
            return -EIO;
        }
        if (go) {
            return 0;
        }
        if (nonblock) {
            return -EAGAIN;
        }
        rc = wq_wait_event(&t->input_wq, tty_output_cond, &w);
        if (rc != 0) {
            return rc;
        }
    }
}

/** A drain's wait predicate: whether the device of `w`'s terminal has
 * taken its output, or the drain's description has been hung up. */
static int tty_sent_cond(void *arg)
{
    struct tty_out_wait *w = (struct tty_out_wait *)arg;

    return tty_outq(w->t) == 0 || tty_out_hung(w);
}

int tty_wait_until_sent(struct tty *t, const uint32_t *opened)
{
    struct tty_out_wait w;
    int done, rc;

    w.t = t;
    w.opened = opened;
    for (;;) {
        done = tty_sent_cond(&w);
        if (tty_out_hung(&w)) {
            return -EIO;
        }
        if (done) {
            return 0;
        }
        rc = wq_wait_event(&t->input_wq, tty_sent_cond, &w);
        if (rc != 0) {
            return rc;
        }
    }
}

unsigned int tty_outq(struct tty *t)
{
    uint32_t flags = tty_lock(t);
    unsigned int n = t->outq ? t->outq(t) : 0u;

    tty_unlock(t, flags);
    return n;
}

int tty_tcsbrk(struct tty *t, const uint32_t *opened)
{
    int rc = t ? tty_wait_until_sent(t, opened) : 0;

    if (rc == -EINTR || (rc == 0 && signal_pending())) {
        current_proc->restart_kind = RESTART_NONE;
        return -EINTR;
    }
    return rc;
}

/** A writer's wait for the write lock: no write holds `w`'s terminal, or
 * the writer's description has been hung up. A look without the lock, which
 * the taker's own test follows. */
static int tty_unlocked_cond(void *arg)
{
    struct tty_out_wait *w = (struct tty_out_wait *)arg;

    return !w->t->writing || tty_out_hung(w);
}

int tty_write_lock(struct tty *t, int nonblock, const uint32_t *opened)
{
    struct tty_out_wait w;
    uint32_t flags;
    int hung, busy;

    w.t = t;
    w.opened = opened;
    for (;;) {
        flags = tty_lock(t);
        hung = tty_out_hung(&w);
        busy = t->writing;
        if (!hung) {
            t->writing = 1;
        }
        tty_unlock(t, flags);
        if (hung) {
            return -EIO;
        }
        if (!busy) {
            return 0;
        }
        if (nonblock) {
            return -EAGAIN;
        }
        if (wq_wait_event(&t->input_wq, tty_unlocked_cond, &w) != 0) {
            return -EINTR;
        }
    }
}

void tty_write_unlock(struct tty *t)
{
    uint32_t flags = tty_lock(t);

    t->writing = 0;
    wq_wake(&t->input_wq, WQ_ROOM);
    tty_unlock(t, flags);
}

/* A blocking read's wait: what it asks for, and its VTIME timer. */
struct tty_wait {
    struct tty *t;
    int count;            /* the bytes the read asks for */
    unsigned int pending; /* the bytes queued when the timer was last armed */
    uint64_t deadline;    /* the tick at which the timer runs out, while armed */
    int armed;            /* the timer runs */
    uint32_t vhangups;    /* the terminal's vhangups the read belongs to */
};

/** Whether a hangup since the read of `w` began has ended it. */
#define tty_wait_hung(w) ((w)->t->vhangups != (w)->vhangups)

/** What a read under way on `t` gives once a hangup has ended it: -EIO when the
 * other end of the pair has closed, and 0 for a vhangup, as Linux's
 * n_tty_wait_for_input looks at TTY_OTHER_CLOSED before tty_hung_up_p. */
static int tty_hung_read(const struct tty *t)
{
    return t->hungup ? -EIO : 0;
}

/** Whether the read's VTIME timer has run out. */
static int tty_wait_expired(const struct tty_wait *w)
{
    return w->armed && tick_count() >= w->deadline;
}

/** Whether the read can take its input, or its 0, now. The lock is held. */
static int tty_wait_ready(const struct tty_wait *w)
{
    return n_tty_read_ready(&w->t->ldisc, w->count, tty_wait_expired(w));
}

/**
 * The read-sleep predicate: report whether the wait ends: a hangup has
 * ended the read, which then drains nothing, since the input behind it is
 * the next session's; or, once the polled input source (if any) has been
 * drained into the discipline, the read can proceed, the master closed, or
 * the queue changed under a timer that restarts with each byte, which the
 * caller arms again. wq_wait_event calls this with interrupts off and the
 * reader on the queue before each sleep, so no waker comes unseen between
 * the serial drain, the test and the sleep.
 */
static int tty_wait_cond(void *arg)
{
    struct tty_wait *w = (struct tty_wait *)arg;
    struct tty *t = w->t;
    uint32_t flags;
    int go;

    if (tty_wait_hung(w)) {
        return 1;
    }
    if (t->pump) {
        t->pump(t);
    }
    flags = tty_lock(t);
    go = tty_wait_hung(w) || tty_wait_ready(w) || t->hungup ||
         (n_tty_read_timer(&t->ldisc) == N_TTY_TIMER_BYTE &&
          (unsigned int)n_tty_inq(&t->ldisc) != w->pending);
    tty_unlock(t, flags);
    return go;
}

/**
 * Arm the read's VTIME timer as `n_tty_read_timer` says, and the process's
 * `wakeup_tick` with it: with VMIN 0 once, from the read's start; with VMIN
 * above 0 from the last change of the queued bytes, while any are queued.
 * The lock is held, and there is a current process.
 */
static void tty_wait_arm(struct tty_wait *w)
{
    struct n_tty *ld = &w->t->ldisc;
    int timer = n_tty_read_timer(ld);
    unsigned int n = (unsigned int)n_tty_inq(ld);

    if (timer == N_TTY_TIMER_NONE || (timer == N_TTY_TIMER_BYTE && n == 0)) {
        w->armed = 0;
    } else if (!w->armed || (timer == N_TTY_TIMER_BYTE && n != w->pending)) {
        w->deadline = rtc_ticks_now() + MS_TO_TICKS(ld->tio.c_cc[VTIME] * TTY_VTIME_MS);
        w->armed = 1;
    }
    w->pending = n;
    current_proc->wakeup_tick = w->armed ? (w->deadline != 0 ? w->deadline : 1u) : 0;
}

/** Copy up to `count` bytes of readable input to `kbuf`, and record the
 * time since the input became readable (ready_us) in the console latency
 * span, LAT_CONSOLE, clearing ready_us so that the next span starts from
 * later input. The lock is held. */
static int tty_take(struct tty *t, unsigned char *kbuf, int count)
{
    int n = n_tty_read(&t->ldisc, kbuf, count);

    if (t->ready_us) {
        latency_span(LAT_CONSOLE, t->ready_us, timer_now_us());
        t->ready_us = 0;
    }
    return n;
}

static void tty_echo_serve(struct tty *t, uint32_t vhangups);

/**
 * After a wake the readiness test and the copy run in one hold of the lock,
 * so that neither an input IRQ nor another processor's write to the master
 * changes the queue mid-read. A hangup since
 * the read's description was opened, or since the read began, is tested
 * first, before each drain and each copy, so that a reader woken by it
 * returns 0 even when a later session's input is already queued, as Linux's
 * hung-up file reads end of file, or -EIO when it was the master's close
 * (`tty_hung_read`). Another reader
 * woken by the same line may have taken it, and a read of the empty queue
 * would then return 0, which means end of file; such a reader waits again.
 * A wait that ended for its timer to restart is armed and waits again too.
 * Every read that returns input or end of file, blocking or not, ends the
 * console latency span (`tty_take`), and on a terminal that defers its echo
 * first writes the echo held (`tty_echo_serve`), as Linux's n_tty_read
 * flushes echoes before it returns, so that a reader that exits at once
 * leaves no echo for its hangup to discard.
 *
 * A terminal with no pump whose input is there is read at once, in one hold.
 *
 * While the USB latency record is on, a reader about to park logs `latency:
 * reader waiting`, and a console reader arms the record, under the same
 * interrupt mask as its wait, so a key sent after that line cannot arrive
 * before the reader is on the queue. Every read that returns data or end of
 * file, on any tty, calls `usb_stamp_read`, the last of the record's four
 * stamps.
 */
int tty_read(struct tty *t, unsigned char *kbuf, int count, int nonblock, uint32_t opened)
{
    struct tty_wait w;
    int rc;
    int n;
    int hungup;
    uint32_t flags;

    if (count <= 0) {
        return 0;
    }
    w.t = t;
    w.count = count;
    w.pending = 0;
    w.deadline = 0;
    w.armed = 0;
    w.vhangups = opened;
    if (nonblock || !t->pump) {
        if (nonblock && tty_wait_hung(&w)) {
            return tty_hung_read(t);
        }
        if (t->pump) {
            t->pump(t);
        }
        flags = tty_lock(t);
        hungup = tty_wait_hung(&w);
        if (!hungup && tty_wait_ready(&w)) {
            n = tty_take(t, kbuf, count);
            tty_unlock(t, flags);
            tty_echo_serve(t, w.vhangups);
            usb_stamp_read();
            return n;
        }
        hungup = hungup || t->hungup;
        tty_unlock(t, flags);
        if (nonblock) {
            return hungup ? tty_hung_read(t) : -EAGAIN;
        }
    }
    for (;;) {
        flags = tty_lock(t);
        tty_wait_arm(&w);
        tty_unlock(t, flags);
        if (usb_stamp_recording()) {
            flags = kirq_save();
            rc = tty_wait_cond(&w);
            if (!rc && t == &console_tty) {
                usb_stamp_wait(current_proc->pid);
            }
            if (!rc) {
                klog(KLOG_INFO, "usb", "latency: reader waiting");
            }
            rc = wq_wait_event(&t->input_wq, tty_wait_cond, &w);
            kirq_restore(flags);
        } else {
            rc = wq_wait_event(&t->input_wq, tty_wait_cond, &w);
        }
        current_proc->wakeup_tick = 0;
        if (rc != 0) {
            return rc;
        }
        flags = tty_lock(t);
        hungup = tty_wait_hung(&w);
        if (!hungup && tty_wait_ready(&w)) {
            n = tty_take(t, kbuf, count);
            tty_unlock(t, flags);
            tty_echo_serve(t, w.vhangups);
            usb_stamp_read();
            return n;
        }
        hungup = hungup || t->hungup;
        tty_unlock(t, flags);
        if (hungup) {
            usb_stamp_read();
            return tty_hung_read(t);
        }
    }
}

int tty_read_rest(struct tty *t, unsigned char *kbuf, int count, uint32_t opened)
{
    uint32_t flags;
    int n = 0;

    if (count <= 0) {
        return 0;
    }
    flags = tty_lock(t);
    if (!tty_desc_hung(t, opened) && n_tty_line_open(&t->ldisc)) {
        n = n_tty_read(&t->ldisc, kbuf, count);
    }
    tty_unlock(t, flags);
    return n;
}

static void console_sink(void *ctx, unsigned char c);

/**
 * Give the screen's answers to the queries just written to the console to its
 * input, as a terminal on a wire sends them back, so the program that asked
 * for the device attributes or the cursor's position reads them as typed
 * bytes. They are fed here and not where the screen's parser makes them,
 * since the parser runs inside output and the discipline's echo writes
 * through it. The caller has the terminal's write lock (`tty_write_user`), so
 * that the answers come in the order of the queries.
 */
static void console_answer(struct tty *t)
{
    char buf[K_ANSWER_MAX];
    unsigned int n = k_take_answer(buf, sizeof(buf));

    if (n != 0) {
        tty_input_bytes(t, buf, n);
    }
}

/** Whether `t`'s sink has room for one byte of output at its largest: two
 * under OPOST, where `n_tty_output` makes ONLCR's CR LF of a newline, and
 * one for raw output. */
static int tty_output_fits(struct tty *t)
{
    return !t->room || t->room(t) >= ((t->ldisc.tio.c_oflag & OPOST) ? 2u : 1u);
}

/**
 * The echo held goes first, as Linux's n_tty_write begins with
 * process_echoes: as far as the sink's room allows, or one batch where the
 * echo is deferred (`tty_echo_batch`), whose writer gives the rest before
 * (`tty_write_user`); the bytes then go one at a time while output runs
 * and the sink has room: a VSTOP from the keyboard's interrupt stops the
 * console's write between two bytes, and echo that took room the caller
 * counted on makes the write short instead of dropping its bytes. The
 * console's settings are read for each byte without its lock, so that a change
 * beside the write takes effect between two bytes, or between the CR and the
 * LF of one.
 */
int tty_write(struct tty *t, const unsigned char *kbuf, int count)
{
    int i;

    if (t->room) {
        uint32_t flags = tty_lock(t);

        i = tty_write_held(t, kbuf, count);
        tty_unlock(t, flags);
        return i;
    }
    if (t->sink == console_sink) {
        console_write_begin();
    }
    (void)tty_echo_batch(t);
    for (i = 0; i < count && !t->ldisc.stopped && tty_output_fits(t); i++) {
        n_tty_output(&t->ldisc, kbuf[i], t->sink, t->sink_ctx);
    }
    if (t->sink == console_sink) {
        console_write_end();
        console_answer(t);
    }
    return i;
}

int tty_write_held(struct tty *t, const unsigned char *kbuf, int count)
{
    int i;

    (void)n_tty_echo_flush(&t->ldisc, t->sink, t->sink_ctx, tty_room(t));
    for (i = 0; i < count && !t->ldisc.stopped && tty_output_fits(t); i++) {
        n_tty_output(&t->ldisc, kbuf[i], t->sink, t->sink_ctx);
    }
    return i;
}

/** Give one batch of the echo held to the sink of `t`, which defers its
 * echo, inside a console write's bracket, then reach a service point, so
 * that a long echo lets other kernel work run between its batches; the
 * caller tests output's flow and its hangup again after it. */
static void tty_echo_step(struct tty *t)
{
    if (t->sink == console_sink) {
        console_write_begin();
    }
    (void)tty_echo_batch(t);
    if (t->sink == console_sink) {
        console_write_end();
    }
    sched_service_point();
}

/**
 * Write the echo held for `t`'s `echo_kick` a batch at a time with a
 * service point after each (`tty_echo_step`), while output runs and no
 * vhangup has come since `vhangups`, the count the read belongs to: the
 * echo behind a hangup is the next session's. Process context, interrupts
 * on, outside a wait's predicate, as a writer gives the echo first.
 */
static void tty_echo_serve(struct tty *t, uint32_t vhangups)
{
    uint32_t flags;
    int due;

    while (t->echo_kick) {
        flags = tty_lock(t);
        due = t->vhangups == vhangups && tty_echo_due(t);
        tty_unlock(t, flags);
        if (!due) {
            return;
        }
        tty_echo_step(t);
    }
}

int32_t tty_write_user(struct tty *t, const char __user *buf, uint32_t count, int nonblock,
                       const uint32_t *opened)
{
    unsigned char kbuf[256];
    uint32_t done = 0;

    while (done < count) {
        uint32_t chunk = count - done;
        uint32_t put = 0;

        if (chunk > sizeof(kbuf)) {
            chunk = sizeof(kbuf);
        }
        if (copy_from_user(kbuf, (const void __user *)(buf + done), chunk) != 0) {
            return (done > 0) ? (int32_t)done : -EFAULT;
        }
        for (;;) {
            uint32_t flags;
            int32_t rc;
            int due;

            if (opened && tty_desc_hung(t, *opened)) {
                return done + put > 0 ? (int32_t)(done + put) : -EIO;
            }
            flags = tty_lock(t);
            due = tty_echo_due(t);
            tty_unlock(t, flags);
            if (due) {
                tty_echo_step(t);
                continue;
            }
            put += (uint32_t)tty_write(t, kbuf + put, (int)(chunk - put));
            if (put == chunk) {
                break;
            }
            rc = tty_wait_output(t, nonblock, opened);
            if (rc < 0) {
                return done + put > 0 ? (int32_t)(done + put) : rc;
            }
        }
        done += chunk;
        sched_service_point();
    }
    return (int32_t)count;
}

/** Every poller waits on `input_wq`, which a hangup wakes, as Linux's
 * n_tty_poll waits on its queues whatever was asked: one that asks for no
 * events is still told of the hangup of its description. Drain the pump
 * for POLLIN, for POLLOUT on stopped output so that a VSTART from COM1
 * reaches the discipline, and for neither so that a poller waiting for
 * hangup alone also drains the ring after the interrupt's budget runs out
 * (`console_deliver`). A poller for POLLOUT alone skips the pump while
 * output runs. Report POLLOUT
 * while output runs and the write lock is free, as Linux's n_tty_poll
 * tests tty_is_writelocked. Releasing the lock wakes `input_wq`. */
short tty_poll(struct tty *t, short events, wait_queue_t **wq)
{
    short revents = 0;
    uint32_t flags;

    *wq = &t->input_wq;
    if (t->pump && ((events & POLLIN) || !(events & POLLOUT) || t->ldisc.stopped)) {
        t->pump(t);
    }
    flags = tty_lock(t);
    if ((events & POLLIN) && n_tty_readable(&t->ldisc)) {
        revents = POLLIN;
    }
    if ((events & POLLOUT) && !t->ldisc.stopped && !t->writing) {
        revents = (short)(revents | POLLOUT);
    }
    tty_unlock(t, flags);
    return revents;
}

short tty_console_desc_poll(const uint32_t *opened, int readable, short events, wait_queue_t **wq)
{
    short want = (short)(events & POLLOUT);

    if (opened && tty_desc_hung(&console_tty, *opened)) {
        return (short)TTY_HUNG_POLL;
    }
    if (readable) {
        want = (short)(want | (events & POLLIN));
    }
    return tty_poll(&console_tty, want, wq);
}

int tty_inq(struct tty *t)
{
    uint32_t flags;
    int n;

    if (t->pump) {
        t->pump(t);
    }
    flags = tty_lock(t);
    n = n_tty_inq(&t->ldisc);
    tty_unlock(t, flags);
    return n;
}

/** Whether `tio` has IXON with ^S and ^Q, the flow control a packet-mode
 * master is told of, as Linux's pty_set_termios tests it. */
static int tty_std_flow(const struct ktermios *tio)
{
    return (tio->c_iflag & IXON) && tio->c_cc[VSTOP] == 023 && tio->c_cc[VSTART] == 021;
}

/**
 * `tty_set_termios` with the lock held, so that neither an input IRQ feeding
 * the discipline nor a master's write nor a reader finds a half-written
 * termios. A switch out of canonical mode can make a partial
 * line readable, so a reader parked on the tty is woken when the discipline
 * reports something to read. The console's flush also empties the serial
 * ring: input taken from the port but not yet in the discipline is input
 * the program asked to discard. `flow` hears of a change of IXON with ^S
 * and ^Q before the restart that turning IXON off makes, which then gives
 * the echo held to the sink, the order of Linux's tty_set_termios, which
 * calls the driver's set_termios before the discipline's.
 */
static void tty_change_termios(struct tty *t, const struct ktermios *kt, int flush_input)
{
    int readable, was = t->ldisc.stopped;
    int old_flow = tty_std_flow(&t->ldisc.tio);

    if (flush_input) {
        if (t->pump) {
            serial_rx_flush();
        }
        n_tty_flush(&t->ldisc);
    }
    readable = n_tty_set_termios(&t->ldisc, kt);
    if (t->flow && old_flow != tty_std_flow(kt)) {
        t->flow(t, old_flow ? TTY_FLOW_NOSTOP : TTY_FLOW_DOSTOP);
    }
    tty_flow_changed(t, was);
    if (was && !t->ldisc.stopped) {
        tty_echo_out(t);
    }
    wq_wake(t->space_wq, WQ_ROOM);
    if (readable) {
        wq_wake(&t->input_wq, WQ_DATA);
    } else {
        /* A read blocked under the old VMIN or VTIME tests the new ones. */
        wq_wake(&t->input_wq, 0);
    }
    if (flush_input && t->flush) {
        t->flush(t, TTY_FLUSH_IN);
    }
}

void tty_set_termios(struct tty *t, const struct ktermios *kt, int flush_input)
{
    uint32_t flags = tty_lock(t);

    tty_change_termios(t, kt, flush_input);
    tty_unlock(t, flags);
}

void tty_termios_of(struct tty *t, struct ktermios *kt)
{
    uint32_t flags = tty_lock(t);

    *kt = t->ldisc.tio;
    tty_unlock(t, flags);
}

/** `tty_flush_input` with the lock held. */
static void tty_drop_input(struct tty *t)
{
    if (t->pump) {
        serial_rx_flush();
    }
    n_tty_flush(&t->ldisc);
    wq_wake(t->space_wq, WQ_ROOM);
}

void tty_flush_input(struct tty *t)
{
    uint32_t flags = tty_lock(t);

    tty_drop_input(t);
    tty_unlock(t, flags);
}

int tty_tcflush(struct tty *t, int which)
{
    uint32_t flags;

    if (which < 0 || which > 2) {
        return -EINVAL;
    }
    flags = tty_lock(t);
    if (which != 1) {
        tty_drop_input(t);
    }
    if (t->flush) {
        t->flush(t, (which != 1 ? TTY_FLUSH_IN : 0) | (which != 0 ? TTY_FLUSH_OUT : 0));
    }
    tty_unlock(t, flags);
    return 0;
}

/** What a hangup does once its signals are sent (`tty_vhangup`), in one hold
 * of the lock: an open beside it counts the hangup and finds the terminal
 * with no session and its default settings, or neither. With
 * `keep_ring` the discipline's input goes and the console's serial ring
 * keeps its bytes, which no session has read yet. */
static void tty_hang(struct tty *t, int keep_ring)
{
    struct ktermios kt;
    uint32_t flags;

    n_tty_default_termios(&kt);
    flags = tty_lock(t);
    t->sid = 0;
    t->fg_pgid = 0;
    t->fg_serial = 0;
    t->vhangups++;
    t->ldisc.echo_head = t->ldisc.echo_tail;
    if (keep_ring) {
        n_tty_flush(&t->ldisc);
    }
    tty_change_termios(t, &kt, !keep_ring);
    if (t->flush) {
        t->flush(t, TTY_FLUSH_HANGUP);
    }
    wq_wake_all(&t->input_wq);
    wq_wake(t->space_wq, WQ_ROOM);
    tty_unlock(t, flags);
    pid_nums_set(&t->fg_nums, 0);
}

/** The foreground group stays with the leader (`tty_old_pgid` in tgroup.h),
 * since the terminal has none after the hangup, as Linux's
 * tty_signal_session_leader keeps it. */
void tty_vhangup(struct tty *t)
{
    process_t *leader;
    uint32_t flags;

    if (t->sid != 0) {
        flags = tasklist_read_lock();
        leader = tty_live_process((uint32_t)t->sid);
        if (leader) {
            signal_post(leader, SIGHUP);
            signal_post(leader, SIGCONT);
            leader->tg->tty_old_pgid = t->fg_pgid;
            leader->tg->tty_old_serial = t->fg_serial;
        }
        tasklist_read_unlock(flags);
    }
    tty_hang(t, 0);
}

void tty_hung_leader_ends(struct tgroup *tg)
{
    int pgid = tg->tty_old_pgid;

    tg->tty_old_pgid = 0;
    tty_signal_group(pgid, tg->tty_old_serial, SIGHUP);
    tty_signal_group(pgid, tg->tty_old_serial, SIGCONT);
}

/** Whether the caller is the leader of the session `t` controls and is ending,
 * `t`'s other end among the descriptors it leaves. */
static int tty_leader_ends(const struct tty *t)
{
    return t->sid != 0 && t->sid == (int)current_proc->tgid && current_proc->futex_exit_state != 0;
}

/** The descriptions of `t` are hung up in the hold that marks the close, before
 * any signal, so that a reader woken by it, or a leader in its handler, finds
 * no terminal that still answers, as Linux's __tty_hangup changes the files'
 * operations first; no open comes between that and the hangup, without a
 * master. An ending leader gives the terminal up first, though its descriptors
 * close before `proc_session_end`, since Linux closes them after
 * disassociate_ctty (do_exit). */
void tty_other_closed(struct tty *t)
{
    uint32_t flags = tty_lock(t);

    t->hungup = 1;
    t->vhangups++;
    wq_wake_all(&t->input_wq);
    wq_wake(t->space_wq, WQ_ROOM);
    tty_unlock(t, flags);
    if (tty_leader_ends(t)) {
        tty_disassociate(t, 1);
    }
    tty_vhangup(t);
}

/** Linux 6.12's __tty_hangup with exit_session set: its
 * tty_signal_session_leader sends the foreground group SIGHUP alone. The
 * bytes of COM1's ring stay for the kernel's debug shell, which reads the
 * ring once no session holds the console, or for the next session. */
void tty_vhangup_session(struct tty *t)
{
    if (t->fg_pgid != 0) {
        tty_signal_group(t->fg_pgid, t->fg_serial, SIGHUP);
    }
    tty_hang(t, 1);
}

void tty_console_hold(void)
{
    uint32_t flags = tty_lock(&console_tty);
    int was = console_tty.ldisc.stopped;

    if (was) {
        n_tty_start(&console_tty.ldisc);
    } else {
        n_tty_stop(&console_tty.ldisc);
    }
    tty_flow_changed(&console_tty, was);
    tty_unlock(&console_tty, flags);
}

uint32_t tty_console_vhangups(void)
{
    return console_tty.vhangups;
}

/* the system console: the screen and COM1 */

/**
 * The console's output: the screen and the serial line together.
 *
 * A serial terminal mirrors what is on the screen. OPOST and ONLCR in the
 * discipline have already expanded '\n' to CR LF, so the raw console call is
 * the one to use: `console_putc` would expand it again. It goes through a
 * console call and not through the writers under it so the kernel log tracks
 * whether a program has left a line open on the terminal, and does not begin a
 * record in the middle of it.
 */
static void console_sink(void *ctx, unsigned char c)
{
    (void)ctx;
    console_putc_raw((char)c);
}

/** The console's change of output flow: a stop or a restart sets or clears
 * the Scroll Lock flag and its LED (`kd_scroll_lock`), as Linux's con_stop
 * and con_start, once the lock is let go (`tty_unlock`). */
static void console_flow(struct tty *t, int what)
{
    if (what & (TTY_FLOW_STOP | TTY_FLOW_START)) {
        t->led_due = 1;
    }
}

/** When the discipline has no room for a line, ordinary bytes wait in the
 * ring; a signal character behind them does not, since what it does first
 * is discard everything typed before it. The ring is searched for one, the
 * bytes before it are discarded as the character would have discarded them,
 * and it is fed. Under NOFLSH a signal character discards nothing and waits
 * its turn. Returns 1 when a byte was fed. The lock is held. */
static int console_signal_through(struct tty *t)
{
    const struct ktermios *tio = &t->ldisc.tio;
    unsigned char set[3];
    int at, ch, looked;

    if (!(tio->c_lflag & ISIG) || (tio->c_lflag & NOFLSH)) {
        return 0;
    }
    set[0] = tio->c_cc[VINTR];
    set[1] = tio->c_cc[VQUIT];
    set[2] = tio->c_cc[VSUSP];
    at = serial_rx_find(set, 3);
    if (at < 0) {
        return 0;
    }
    serial_rx_discard(at);
    t->ldisc.counters.flush_bytes += (unsigned int)at;
    looked = serial_rx_looked();
    ch = serial_rx_take();
    if (ch < 0) {
        return 0;
    }
    tty_receive(t, (unsigned char)ch, looked);
    return 1;
}

/** When the discipline has no room for a line, act on the VSTOP and VSTART
 * among the bytes that wait in the ring (`tty_lookahead`), so that a full
 * console still stops and restarts its output, as Linux's
 * n_tty_lookahead_flow_ctrl; a restart wakes the echo thread for the echo
 * held. The lock is held. */
static void console_lookahead(struct tty *t)
{
    unsigned char ahead[64];
    int n, i;

    if (!(t->ldisc.tio.c_iflag & IXON)) {
        return;
    }
    while ((n = serial_rx_lookahead(ahead, (int)sizeof(ahead))) > 0) {
        for (i = 0; i < n; i++) {
            tty_lookahead(t, ahead[i], 0);
        }
    }
}

/* The kernel termios is the 36-byte TCGETS/TCSETS ABI prefix (see n_tty.h).
 * The build fails if its size changes, since musl reads these 36 bytes as the
 * start of its own struct termios. */
typedef char ktermios_is_36_bytes[(sizeof(struct ktermios) == 36 && KNCCS == 19) ? 1 : -1];

struct tty console_tty;

/* Drains by console_pump and by console_pump_irq, for `/proc/console`; under
 * the console's lock. */
static uint32_t reader_drains, tick_drains;

/**
 * Whether COM1's bytes are kept out of the console's input, because its
 * keyboard is in K_RAW, K_MEDIUMRAW or K_OFF and the input holds key codes
 * alone (`kd_translates`), a DRM master's hold of K_OFF aside; the ring is
 * then emptied, its bytes discarded, so that none waits to be typed after
 * the mode ends. Interrupts off.
 */
static int console_serial_closed(void)
{
    if (kd_translates()) {
        return 0;
    }
    serial_rx_discard((int)serial_rx_pending());
    return 1;
}

/**
 * Drain the serial ring into the discipline, at most `budget` bytes, or
 * until it is empty with `budget` negative, each byte's echo held for a
 * thread (`echo_kick`); a full discipline stops the drain but still takes a
 * signal character from the ring (console_signal_through) and acts on the
 * VSTOP and VSTART behind it (console_lookahead). The readers are woken
 * once, at the end. A signal is posted before the bytes behind it are taken,
 * the lock let go for it. Nothing is drained while the keyboard's mode
 * closes the console to COM1 (`console_serial_closed`). `drains` counts the
 * call. Returns whether the budget ended it. From an interrupt as well.
 */
static int console_drain(struct tty *t, int budget, uint32_t *drains)
{
    uint32_t flags = tty_lock(t);
    unsigned int held = n_tty_held(&t->ldisc);
    int open = !console_serial_closed();
    int n, fed = 0;

    ++*drains;

    for (n = 0; open && (budget < 0 || n < budget); n++) {
        int ch, looked;

        if (t->sig_due != 0) {
            tty_unlock(t, flags);
            flags = tty_lock(t);
        }
        if (!n_tty_has_room(&t->ldisc)) {
            if (console_signal_through(t)) {
                fed = 1;
                continue;
            }
            console_lookahead(t);
            break;
        }
        looked = serial_rx_looked();
        ch = serial_rx_take();
        if (ch < 0) {
            break;
        }
        tty_receive(t, (unsigned char)ch, looked);
        fed = 1;
    }
    if (fed) {
        tty_input_wake(t, held);
    }
    tty_unlock(t, flags);
    return open && n == budget;
}

/**
 * The console's polled input source: drain the serial ring, which the port's
 * interrupt and timer fill, into the discipline, each byte's echo held
 * for the echo thread, since a wait's predicate calls this and a write to
 * COM1 needs interrupts on.
 *
 * Runs in thread context, from tty_wait_cond before each
 * read-sleep, from tty_output_cond, from tty_poll and from tty_inq. It goes
 * on until the ring is empty or the discipline is full.
 */
static void console_pump(struct tty *t)
{
    (void)console_drain(t, -1, &reader_drains);
}

/**
 * The interrupt-side drain, run from console_deliver: like console_pump,
 * but at most TTY_PUMP_BUDGET bytes per call, so a flood cannot hold the
 * interrupt off. Echo runs through console_sink to
 * serial_out, which busy-waits on the UART's transmit-holding register, so
 * the echo of each byte is held and the echo thread woken for it. A serial
 * ^C or ^Z reaches the foreground group at receipt. Returns whether the budget
 * ended the drain, so that the next is the timer's; a full discipline takes no
 * more until a reader, which drains the ring itself, has read.
 */
static int console_pump_irq(struct tty *t)
{
    return console_drain(t, TTY_PUMP_BUDGET, &tick_drains);
}

/* The console's echo thread waits here for echo held (`console_echo_kick`)
 * and for a hangup asked for (`tty_console_hangup_later`). */
static wait_queue_t echo_wq;

/* A hangup of the console that the echo thread is to make. */
static volatile int console_hangup_due;

/** The console's `echo_kick`: wake its echo thread. The lock is held, from an
 * interrupt as well. */
static void console_echo_kick(struct tty *t)
{
    (void)t;
    wq_wake_all(&echo_wq);
}

/** The echo thread's wait predicate: a hangup is asked for, or echo is
 * held and output runs. */
static int console_echo_due(void *arg)
{
    uint32_t flags = tty_lock(&console_tty);
    int due = console_hangup_due || tty_echo_due(&console_tty);

    (void)arg;
    tty_unlock(&console_tty, flags);
    return due;
}

void tty_console_hangup_later(void)
{
    console_hangup_due = 1;
    wq_wake_all(&echo_wq);
}

/** One pass of the echo thread: give one batch of the echo held to the
 * screen and COM1 with interrupts on, inside a console write's bracket, as
 * a write gives it, then reach a service point (`tty_echo_step`). */
static void console_echo_work(void)
{
    tty_echo_step(&console_tty);
}

#ifndef RACH2_HOSTTEST
static process_t *echo_thread;

/** The echo thread, kconsoled: sleep until a hangup is asked for, which it
 * makes, or echo is held and output runs, then write a batch of it, with a
 * service point after each, as Linux's worker calls cond_resched between
 * works; the wait's predicate tests output's flow and the echo held, which a
 * hangup discards, again after each. */
static void kconsoled(void)
{
    arch_irq_enable();
    for (;;) {
        (void)wq_wait_event_idle(&echo_wq, console_echo_due, NULL);
        if (console_hangup_due) {
            console_hangup_due = 0;
            mutex_lock(&tty_mutex);
            tty_vhangup(&console_tty);
            mutex_unlock(&tty_mutex);
        }
        console_echo_work();
    }
}

void tty_console_thread_start(void)
{
    process_t *p;
    uintptr_t base;
    uint32_t flags;

    if (echo_thread) {
        return;
    }
    flags = kirq_save();
    base = kstack_alloc();
    p = base ? alloc_process() : NULL;
    if (!p) {
        if (base) {
            kstack_free(base + KERNEL_STACK_SIZE);
        }
        kirq_restore(flags);
        klog(KLOG_ERR, "tty", "echo: refused: no record or stack for kconsoled");
        return;
    }
    p->kernel_stack = base + KERNEL_STACK_SIZE;
    p->space_root = 0;
    p->page_dir = NULL;
    p->parent_pid = 0;
    proc_set_comm(p, "kconsoled");
    setup_process_stack(p, kconsoled);
    echo_thread = p;
    sched_make_ready(p);
    kirq_restore(flags);
    klog(KLOG_DEBUG, "tty", "echo: kconsoled is pid %d", (int)p->pid);
}
#endif

static void console_service(void);
static void console_next(int more);

/** The serial driver's receive notify, run from the port's interrupt with
 * interrupts off once bytes are in the ring. It services the port, so a parked
 * reader learns of input at once and a session nobody reads for has its bytes
 * moved into the discipline at once. */
static void console_rx_notify(void)
{
    console_service();
}

void tty_console_init(void)
{
    unsigned int cols, rows;

    tty_init(&console_tty, console_sink, NULL);
    k_console_size(&cols, &rows);
    console_tty.winsize.ws_col = (uint16_t)cols;
    console_tty.winsize.ws_row = (uint16_t)rows;
    console_tty.pump = console_pump;
    console_tty.flow = console_flow;
    console_tty.echo_kick = console_echo_kick;
    wait_queue_init(&echo_wq);
    serial_set_rx_notify(console_rx_notify);
    blank_init();
    console_next(0);
}

void tty_console_counters(struct console_counters *out)
{
    struct serial_rx_counters rx;
    uint32_t flags = tty_lock(&console_tty);

    serial_rx_counters(&rx);
    out->uart_bytes = rx.bytes;
    out->uart_overruns = rx.overruns;
    out->irq_drains = rx.irq_services;
    out->irq_bytes = rx.irq_bytes;
    out->tick_drains = tick_drains;
    out->reader_drains = reader_drains;
    out->ring_full = rx.ring_full;
    out->ring_max = rx.ring_max;
    out->shell_bytes = rx.polled_bytes;
    out->ldisc = console_tty.ldisc.counters;
    tty_unlock(&console_tty, flags);
}

/* The ticks between two readings of the port by the timer while its receive
 * interrupt is enabled and its handler left the line high at its pass
 * limit (`serial_rx_line_high`), a fifth of a second. Linux reads an 8250
 * that has an interrupt from no timer; its backup timer only sends, for a
 * UART with the THRE bug (8250_core.c:269-275), and a port without an
 * interrupt is polled every uart_poll_timeout (8250_core.c:207-213). */
#define CONSOLE_BACKUP_TICKS MS_TO_TICKS(200)

/* The tick count of the next reading of a line left high: whole, so that no
 * quiet spell wraps it into the future, as Linux's timer arms from the
 * present; under the console's lock, since a 32-bit processor stores it in two
 * steps. */
static uint64_t read_at;

/** The ticks until the next reading of a line left high, 0 once it is due;
 * and when `take` is set and it is due, put the one after it a
 * CONSOLE_BACKUP_TICKS away. */
static uint32_t console_read_wait(int take)
{
    uint32_t flags = tty_lock(&console_tty);
    uint64_t now = tick_count();
    uint32_t wait = read_at > now ? (uint32_t)(read_at - now) : 0;

    if (take && wait == 0) {
        read_at = now + CONSOLE_BACKUP_TICKS;
    }
    tty_unlock(&console_tty, flags);
    return wait;
}

/** Start the console's timer for what no interrupt brings: the next tick for a
 * port without a receive interrupt, and for `more` bytes in the ring than one
 * drain takes; and the next reading of a line left high. */
static void console_next(int more)
{
    if (more || !serial_rx_irq_on()) {
        svc_timer_in(&console_timer, 1);
    } else if (serial_rx_line_high()) {
        svc_timer_in(&console_timer, console_read_wait(0));
    }
}

/**
 * When the ring holds bytes and a session owns the console, drain up to
 * TTY_PUMP_BUDGET of them into the discipline with their echo held for a
 * thread (console_pump_irq), whatever waits, as Linux's n_tty takes input
 * whoever waits; the drain wakes the readers its input concerns. While bytes
 * remain in the ring, past the budget or with no session, wake the queue,
 * whose readers, writers on stopped output and pollers drain them in their
 * own context (console_pump); with no session the ring is otherwise left to
 * the debug shell. No port access. Returns whether the ring holds more than the
 * budget, which another drain is to take a tick later.
 */
static int console_deliver(void)
{
    int more = 0;

    if (!serial_data_available() || console_serial_closed()) {
        return 0;
    }
    if (console_tty.sid != 0) {
        more = console_pump_irq(&console_tty);
    }
    sched_mb(); /* the bytes before the read of the queue (`wq_wait`) */
    if (!serial_data_available()) {
        return 0;
    }
    if (wq_active(&console_tty.input_wq)) {
        wq_wake(&console_tty.input_wq, WQ_ALL | WQ_TELL(WQ_DATA));
    }
    return more;
}

/**
 * Service the console's serial port from its interrupt, or the line that has
 * its place.
 *
 * The UART's bytes go to the ring first, so a port whose interrupt is not
 * enabled is read by a timer every tick (`console_run`); while it is enabled,
 * the interrupt takes them, and the timer reads the port, every
 * CONSOLE_BACKUP_TICKS, only while the handler has left the line high at its
 * pass limit: under KVM a reading is a port access that QEMU serves in its own
 * process, which waits for QEMU's main lock, some 200 us and up to 8 ms while a
 * virtio GPU works. While a session owns the console
 * the ring is then drained here, a budget at a time, whoever waits, with each
 * byte's echo held and the echo thread woken for it (console_pump_irq), so a
 * serial ^C/^Z reaches the foreground group at once and type-ahead waits in
 * the discipline; a reader, writer or poller parked on the console is woken,
 * and drains the rest in its own context (console_pump). With no session
 * the ring is left to the kernel debug shell, which polls it itself and
 * releases the console (tty_set_session 0) whenever it regains control.
 */
static void console_service(void)
{
    serial_rx_service(TTY_PUMP_BUDGET);
    console_next(console_deliver());
}

/** The function of `console_timer`: read the port when a reading is due and
 * drain the ring, as `console_service` describes. */
static void console_run(void)
{
    if (!serial_rx_irq_on() || (serial_rx_line_high() && console_read_wait(1) == 0)) {
        serial_rx_service(TTY_PUMP_BUDGET);
    }
    console_next(console_deliver());
}
