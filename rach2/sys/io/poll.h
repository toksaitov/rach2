#ifndef _POLL_H_
#define _POLL_H_

#include "../lib/kint.h"

/*
 * I/O multiplexing: poll and select let a process wait on many descriptors
 * at once and learn which became ready. Each kind of descriptor answers
 * which of readable, writable, error and hangup is true now, and names the
 * wait queue whose wake means a change; the poll core scans the
 * descriptors and, when none is ready, waits on every one of those queues
 * until a wake, a signal or the timeout, then scans again.
 *
 * i386 has select, _newselect, poll, pselect6 and ppoll, and x86-64 has
 * poll, select (i386's _newselect), pselect6 and ppoll; every one reaches
 * the same core. pselect6 and ppoll also take a signal mask the wait runs
 * under. epoll waits through the core as well.
 */

/* poll(2) event bits (Linux values). POLLHUP/POLLERR/POLLNVAL are reported in
 * revents regardless of the requested events. */
#define POLLIN     0x001
#define POLLPRI    0x002
#define POLLOUT    0x004
#define POLLERR    0x008
#define POLLHUP    0x010
#define POLLNVAL   0x020
#define POLLRDNORM 0x040
#define POLLRDBAND 0x080
#define POLLWRNORM 0x100
#define POLLWRBAND 0x200
#define POLLMSG    0x400
#define POLLRDHUP  0x2000

/* The kinds of change (`wq_wake`) among the events `ev`, poll's or epoll's:
 * data for those of input, room for those of output, and a hangup, which
 * every wait watches with POLLERR and POLLHUP. A wake of none of them
 * reaches no waiter for these events, as Linux's `pollwake` and
 * `ep_poll_callback` pass over a wake whose key holds none of theirs
 * (fs/select.c:219-227, fs/eventpoll.c:1457). */
#define POLL_KINDS(ev)                                                                  \
    (WQ_HANGUP |                                                                        \
     (((ev) & (POLLIN | POLLPRI | POLLRDNORM | POLLRDBAND | POLLMSG)) ? WQ_DATA : 0u) | \
     (((ev) & (POLLOUT | POLLWRNORM | POLLWRBAND)) ? WQ_ROOM : 0u))

/* The struct pollfd of poll(2), as musl lays it out. */
struct kernel_pollfd {
    int fd;
    short events;
    short revents;
};

struct isr_params;
struct wait_queue;
struct fd_entry;
struct process;
struct tgroup;

/* Whom a kernel thread polls for, while its record's `poll_for` points here:
 * the answer of a signalfd depends on the poller, as Linux's does, which runs
 * io_uring's polls in the thread that made them. The caller keeps the process
 * `tg`; `thread` may have ended, so it is only compared with those of `tg`. */
struct poll_for {
    const struct process *thread;
    struct tgroup *tg;
};

/** The readiness of one descriptor: a subset of `events` for POLLIN and
 * POLLOUT, with POLLHUP and POLLERR always reported, and in `*wq` the wait
 * queue whose wake means look again, or NULL for a descriptor always ready. */
short poll_fd(struct fd_entry *e, short events, struct wait_queue **wq);

/** `poll_fd` for a caller that may hold a spinlock of an earlier row than the
 * object's own (epoll's set lock). */
short poll_fd_held(struct fd_entry *e, short events, struct wait_queue **wq);

/* A scan of what a wait watches, for `poll_wait`: it puts the wait queue of
 * each object in `wqs` and returns the count of those ready. */
typedef int (*poll_scan_fn)(void *ctx, struct wait_queue **wqs);

/* The kinds of wake (`POLL_KINDS`) that the object at the place `i` of the
 * scan is waited on for. */
typedef uint32_t (*poll_kinds_fn)(void *ctx, uint32_t i);

/* When a wait ends: once time since boot has reached `sec` and `nsec`, the
 * reading at the call and the timeout. The thread's timer wakes it then, by
 * the interrupt between ticks, at the latest the thread's slack later
 * (`poll_arm` in poll.c), as Linux's hrtimer ends the wait; or at the tick
 * `tick`, the first at or after that time, where no interrupt between ticks
 * is armed. A lost tick leaves the tick count behind that clock, and a wait
 * ended by its tick then lasts until the count catches up
 * (`deadline_passed`). */
struct poll_deadline {
    int set; /* nonzero for a finite timeout; 0 waits without one */
    uint64_t tick;
    int64_t sec; /* 0, with `nsec` 0, for a timeout ended by its tick alone */
    int64_t nsec;
};

/**
 * Wait until `scan` finds something ready, a signal arrives, or the deadline
 * `d` passes when it is set. `scan` runs with interrupts on, with `ctx` and
 * an array of `n` queues, into which it puts the wait queue of each object
 * it looked at, by the object's place, NULL for none. Of a queue's wakes only
 * those of the kinds that `kinds` gives for its place wake the thread, and
 * each one with a NULL `kinds`. Returns the ready
 * count, 0 at the deadline, -EINTR or -ENOMEM. A deadline moved to a later
 * tick stays moved in `d`. `wchan` is the sleep's name for /proc/PID/wchan,
 * a static string. Sleeps, so it is for system call context.
 */
int poll_wait(poll_scan_fn scan, poll_kinds_fn kinds, void *ctx, uint32_t n,
              struct poll_deadline *d, const char *wchan);

/**
 * Wait on the one queue `wq` until `ready(ctx)` is true, a signal arrives,
 * or the deadline `d` passes when it is set, for epoll_wait, as Linux's
 * `ep_poll` sleeps on the set's own queue (fs/eventpoll.c:2161-2283).
 * `ready` runs with interrupts on and the thread's record on `wq`, which is
 * exclusive: a wake of `wq` wakes one sleeping waiter of the exclusive
 * ones, as Linux's `__add_wait_queue_exclusive` there. Returns 1 once
 * `ready` is true, 0 at the deadline, or -EINTR. Sleeps.
 */
int poll_wait_queue(struct wait_queue *wq, int (*ready)(void *ctx), void *ctx,
                    struct poll_deadline *d, const char *wchan);

/** In `d`, the deadline of a timeout of `timeout_ms` milliseconds: the first
 * tick at or after its end, and its end by time since boot. A negative
 * timeout has none. */
void poll_ms_deadline(int timeout_ms, struct poll_deadline *d);

/** In `d`, the deadline of a timeout of `sec` seconds and `nsec`
 * nanoseconds, neither negative and `nsec` under a second, as
 * `poll_ms_deadline` gives one: epoll_pwait2's, which Linux keeps to the
 * nanosecond. */
void poll_ts_deadline(int64_t sec, uint32_t nsec, struct poll_deadline *d);

/** Install the signal mask a wait runs under, from the user set `umask` of
 * `size` bytes, or nothing for a `umask` of 0. Returns 0, -EINVAL for a size
 * that is not 8, or -EFAULT. */
int32_t poll_mask_set(uintptr_t umask, uint32_t size);

/** Return `ret`, the wait's result, after putting back the mask
 * `poll_mask_set` replaced, unless `ret` is -EINTR: the delivery of the
 * signal puts the mask back after its handler. */
int32_t poll_mask_done(int32_t ret);

/* The forms of a timeout `poll_put_left` writes: a timeval's microseconds
 * in place of nanoseconds, and two 64-bit words in place of two 32-bit. */
#define POLL_LEFT_USEC 1
#define POLL_LEFT_WIDE 2

/**
 * End a select, pselect6 or ppoll whose result is `ret` and whose deadline
 * is `d`, as Linux's poll_select_finish does: the time left goes back to
 * the caller's timeout at `ut`, in the form `form`, unless `ut` is 0, the
 * timeout `zero`, or the process's personality has STICKY_TIMEOUTS. A wait
 * a signal ended stands for ERESTARTNOHAND, so a signal that runs no
 * handler restarts it with the time left; when that time cannot be written
 * it gives EINTR in every case instead. A failed write changes no other
 * result. Returns `ret`.
 */
int32_t poll_finish(int32_t ret, uintptr_t ut, const struct poll_deadline *d, int form, int zero);

/** The write of `poll_finish`: `sec` seconds and `nsec` nanoseconds left,
 * to the timeout at `ut` in the form `form`, with the same exceptions and
 * the same EINTR when it cannot be written. The i386 calls on x86-64 use
 * it for their own timeout, after the native call wrote the time left to
 * the copy it was given. Returns `ret`. */
int32_t poll_left_out(int32_t ret, uintptr_t ut, int form, int zero, int64_t sec, int64_t nsec);

/** poll(2) takes the user array of struct pollfd, its length and a timeout
 * in milliseconds, negative for none. Returns the count of entries with
 * events, 0 at the timeout, -EINVAL for more than 1024 entries and more than
 * the caller's soft RLIMIT_NOFILE,
 * -EFAULT, -EINTR or -ENOMEM. A signal that runs no handler resumes the
 * wait to its first deadline through restart_syscall, as Linux's does, and
 * a handler gives EINTR. */
long sys_poll(struct isr_params *params);

/** ppoll(2) takes the array and its length, the address of a timespec of
 * longs or 0 for none, and a signal mask and its size, the mask the wait
 * runs under. Returns as poll does, or -EINVAL for a timespec out of range
 * or a mask size that is not 8. The time left goes back to the timespec,
 * and a signal that runs no handler restarts the call with it
 * (`poll_finish`). */
long sys_ppoll(struct isr_params *params);

/**
 * _newselect(2), x86-64's select, takes the count of descriptors, the
 * addresses of the read, write and exception fd_sets, each 0 for none, and
 * the address of a timeval, 0 for none. i386's old select takes the address
 * of those five, Linux's struct sel_arg_struct. Returns the count of bits
 * set in the sets written back, 0 at the timeout, -EBADF for a set bit of a
 * descriptor that is not open or was opened with O_PATH, -EINVAL for a
 * negative count or a timeval whose normalized seconds or fraction are
 * negative, -EFAULT, -EINTR or -ENOMEM. The time left goes back to the
 * timeval, and a signal that runs no handler restarts the call with it
 * (`poll_finish`).
 */
long sys_select(struct isr_params *params);
long sys__newselect(struct isr_params *params);

/** pselect6(2) takes _newselect's arguments with the address of a timespec
 * of longs in place of the timeval, and as a sixth the address of a pair,
 * the address of a signal mask and its size, the mask the wait runs under.
 * Returns as _newselect does, with -EINVAL for a timespec out of range or a
 * mask size that is not 8. */
long sys_pselect6(struct isr_params *params);

#endif /* _POLL_H_ */
