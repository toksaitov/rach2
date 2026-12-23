/*
 * socklock.h: the lock of a socket, which a call holds while it sleeps and
 * which no packet waits for, as Linux's lock_sock (net/core/sock.c, 6.18).
 */
#ifndef _SOCKLOCK_H_
#define _SOCKLOCK_H_

#include "../../lib/kint.h"
#include "../../lib/lockdep.h"
#include "../../lib/spinlock.h"
#include "../../proc/wait_queue.h"

/*
 * A socket is changed by two kinds of code: the calls of programs, which
 * sleep, and what arrives, a packet or the end of a timer, which cannot.
 * One lock serves both. Its spinlock, `slock`, is held for a few
 * instructions by a call and for the whole of its work by an arrival:
 *
 *   - A call takes the socket by `sock_lock`, which waits until no other
 *     call has it, sets `owned` under the spinlock and lets the spinlock go.
 *     It may then sleep, fault on a user's page and take any lock that a
 *     sleeping lock may stand over, until `sock_unlock`.
 *   - An arrival takes the spinlock (`sock_lock_spin`) and asks
 *     `sock_owned`. When no call has the socket it does its work there, under
 *     the spinlock. When one has, it leaves the work to that call: a packet
 *     on the queue (`sock_later`), anything else as a bit (`sock_put_off`).
 *   - `sock_unlock` does what was left, and only then lets the socket go.
 *
 * So whoever reads or writes what the lock guards holds the spinlock with
 * `owned` 0, or is the call that `owned` stands for (`sock_lock_mine`).
 *
 * The order: a listener's before its child's, by `sock_lock_spin_nested`; a
 * lock that covers a table of sockets after a socket's. What finds a socket
 * in a table holds it there by a count, lets the table go and takes the
 * socket, and then looks again whether it is still the one it wanted.
 */

struct sock_lock;

/* A piece of work left to the call that has the socket, in a record of the
 * one who leaves it. */
struct sock_late {
    struct sock_late *next;
    /* Do the work and free the record: called by the call that has the
     * socket, with no spinlock held, so that it may sleep. */
    void (*run)(struct sock_lock *l, struct sock_late *late);
    uint32_t bytes; /* what it holds of the heap, for the queue's limit */
};

struct sock_lock {
    struct spinlock slock;
    volatile int owned;         /* a call has the socket; under `slock` */
    const void *volatile owner; /* that call's thread, for the checks */
    wait_queue_t wq;            /* the calls that wait for the socket */
    /* What was left meanwhile, in the order it came, its bytes, and the bits
     * of `sock_put_off`; under `slock`. */
    struct sock_late *late, *late_last;
    uint32_t late_bytes;
    unsigned int put_off;
    /* Does what the bits `bits` stand for, as `run` above; NULL for a socket
     * nobody leaves any. Linux's `release_cb`. */
    void (*release)(struct sock_lock *l, unsigned int bits);
#ifdef RACH2_LOCKDEP
    struct lockdep_map dep; /* stands for "a call has the socket" */
#endif
};

/** Make `l` the free lock of a new socket, with `release` for the bits of
 * `sock_put_off` or NULL. The locks made at one place are of one class for
 * the lock checker, named `name`, a string constant. */
#ifdef RACH2_LOCKDEP
#define sock_lock_init(l, name, release)                                   \
    do {                                                                   \
        static struct lockdep_key sock_key_, sock_spin_key_;               \
        sock_lock_init_key((l), (release));                                \
        lockdep_init_map(&(l)->slock.dep, "slock-" name, &sock_spin_key_); \
        lockdep_init_map(&(l)->dep, "sk_lock-" name, &sock_key_);          \
    } while (0)
#else
#define sock_lock_init(l, name, release) sock_lock_init_key((l), (release))
#endif

/** `sock_lock_init` but for the checker's classes. */
void sock_lock_init_key(struct sock_lock *l,
                        void (*release)(struct sock_lock *l, unsigned int bits));

/**
 * Take the socket for a call, sleeping while another call has it; a signal
 * does not end the wait, as in Linux's lock_sock. The caller may sleep,
 * holds no spinlock and does not have the socket already. It may hold the
 * big lock, which a sleep gives up, and may take it while it has the socket.
 */
void sock_lock(struct sock_lock *l);

/**
 * Let the socket go, after the work that was left while the caller had it.
 * That work may sleep and may change whatever the lock guards. The caller
 * keeps the record of `l` alive past this call.
 */
void sock_unlock(struct sock_lock *l);

/** Whether the running thread has the socket. */
int sock_lock_mine(const struct sock_lock *l);

/** Take the spinlock of `l`, with interrupts off, and return the flags for
 * `sock_unlock_spin`. What the lock guards is the caller's only when
 * `sock_owned` then says 0. Any context; Linux's bh_lock_sock. */
uint32_t sock_lock_spin(struct sock_lock *l);

/** `sock_lock_spin` for the lock of a child under its listener's. */
uint32_t sock_lock_spin_nested(struct sock_lock *l);

/** Let the spinlock of `l` go. */
void sock_unlock_spin(struct sock_lock *l, uint32_t flags);

/** Whether a call has the socket. The spinlock is held. */
int sock_owned(const struct sock_lock *l);

/**
 * Leave `late` to the call that has the socket: 1, or 0 when the queue holds
 * more than `limit` bytes already, and then `late` stays the caller's, who
 * drops the packet as Linux's sk_add_backlog has it dropped. The spinlock is
 * held and `sock_owned` said yes.
 */
int sock_later(struct sock_lock *l, struct sock_late *late, uint32_t limit);

/** Have the call that has the socket do what the bits `bits` stand for in
 * `release`, once, however often it is asked. The spinlock is held and
 * `sock_owned` said yes. */
void sock_put_off(struct sock_lock *l, unsigned int bits);

#endif /* _SOCKLOCK_H_ */
