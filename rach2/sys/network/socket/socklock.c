/* socklock.c: the lock of a socket (socklock.h). */

#include "socklock.h"

#include "../../lib/kirq.h"
#include "../../lib/kstd.h"
#include "../../panic.h"
#include "../../proc/percpu.h"
#include "../../proc/process.h"
#include "../../proc/sched.h"

/* The checker's notes of the socket taken and let go by a call. */
#ifdef RACH2_LOCKDEP
#define DEP_CALLER     ((uintptr_t)(const char *)__builtin_return_address(0))
#define DEP_ACQUIRE(l) lockdep_acquire(&(l)->dep, 0, LOCKDEP_SLEEPING, DEP_CALLER)
#define DEP_RELEASE(l) lockdep_release(&(l)->dep, DEP_CALLER)
#else
#define DEP_ACQUIRE(l) ((void)0)
#define DEP_RELEASE(l) ((void)0)
#endif

/* The packets `sock_unlock` works off before it offers the processor to
 * another thread, as Linux's __release_sock. */
#define SOCK_LATE_BATCH 16u

/** The record that stands for the caller: its thread's, or its processor's
 * before the first thread. */
static const void *sock_me(void)
{
    return current_proc ? (const void *)current_proc : (const void *)this_cpu();
}

void sock_lock_init_key(struct sock_lock *l,
                        void (*release)(struct sock_lock *l, unsigned int bits))
{
    l->slock.locked = 0;
    l->owned = 0;
    l->owner = NULL;
    wait_queue_init(&l->wq);
    l->late = l->late_last = NULL;
    l->late_bytes = 0;
    l->put_off = 0;
    l->release = release;
}

/** Take the socket `arg`, a `struct sock_lock`, when no call has it: 1 when
 * taken. The condition of a wait for it, so that the taking and the test are
 * one step under the spinlock. */
static int sock_own(void *arg)
{
    struct sock_lock *l = arg;
    uint32_t flags = spin_lock_irqsave(&l->slock);
    int free = !l->owned;

    if (free) {
        l->owned = 1;
        l->owner = sock_me();
    }
    spin_unlock_irqrestore(&l->slock, flags);
    return free;
}

void sock_lock(struct sock_lock *l)
{
    DEP_ACQUIRE(l);
    if (sock_own(l)) {
        return;
    }
    if (l->owner == sock_me()) {
        k_panic("socket: a thread takes a socket it has");
    }
    (void)wq_wait_event_nointr(&l->wq, sock_own, l);
}

/** Do the works of `list` in their order. */
static void sock_late_run(struct sock_lock *l, struct sock_late *list)
{
    unsigned int n = 0;

    while (list) {
        struct sock_late *next = list->next;

        list->next = NULL;
        list->run(l, list);
        list = next;
        if (++n % SOCK_LATE_BATCH == 0) {
            sched_give_way();
        }
    }
}

/** Nothing to hand over: `wq_wake_first` is asked for its wake alone. */
static void sock_wake_nothing(struct process *first, void *arg)
{
    (void)first;
    (void)arg;
}

/**
 * The queue's bytes go back to 0 only once it is found empty, so that a
 * sender that fills it as fast as it is emptied meets the limit, and the loop
 * ends (Linux's __release_sock). The wake comes under the spinlock: a sleeper
 * files itself before it tests `owned` under that lock, so either it finds
 * the socket free or it is on the queue here.
 */
void sock_unlock(struct sock_lock *l)
{
    uint32_t flags;

    if (!sock_lock_mine(l)) {
        k_panic("socket: a thread lets go a socket it does not have");
    }
    flags = spin_lock_irqsave(&l->slock);
    while (l->late || l->put_off) {
        struct sock_late *list = l->late;
        unsigned int bits = l->put_off;

        l->late = l->late_last = NULL;
        l->put_off = 0;
        spin_unlock_irqrestore(&l->slock, flags);
        sock_late_run(l, list);
        if (bits && l->release) {
            l->release(l, bits);
        }
        flags = spin_lock_irqsave(&l->slock);
    }
    l->late_bytes = 0;
    l->owner = NULL;
    l->owned = 0;
    DEP_RELEASE(l);
    if (wq_active(&l->wq)) {
        wq_wake_first(&l->wq, sock_wake_nothing, NULL);
    }
    spin_unlock_irqrestore(&l->slock, flags);
}

int sock_lock_mine(const struct sock_lock *l)
{
    return l->owned && l->owner == sock_me();
}

uint32_t sock_lock_spin(struct sock_lock *l)
{
    return spin_lock_irqsave(&l->slock);
}

uint32_t sock_lock_spin_nested(struct sock_lock *l)
{
    uint32_t flags = kirq_save();

    spin_lock_nested(&l->slock, 1);
    return flags;
}

void sock_unlock_spin(struct sock_lock *l, uint32_t flags)
{
    spin_unlock_irqrestore(&l->slock, flags);
}

int sock_owned(const struct sock_lock *l)
{
    return l->owned;
}

int sock_later(struct sock_lock *l, struct sock_late *late, uint32_t limit)
{
    if (l->late_bytes > limit) {
        return 0;
    }
    late->next = NULL;
    if (l->late_last) {
        l->late_last->next = late;
    } else {
        l->late = late;
    }
    l->late_last = late;
    l->late_bytes += late->bytes;
    return 1;
}

void sock_put_off(struct sock_lock *l, unsigned int bits)
{
    l->put_off |= bits;
}
