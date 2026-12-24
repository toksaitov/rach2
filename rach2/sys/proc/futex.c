/*
 * futex.c: futex(2), futex_waitv(2) and the futex2 calls, the robust lists,
 * and the part of a thread's end that concerns futexes, as futex.h and
 * futex.Readme.md describe them.
 */
#include "futex.h"

#include "ns.h"
#include "pi_mutex.h"
#include "process.h"
#include "sched.h"
#include "tgroup.h"
#include "../lib/kstring.h"
#include "wait_queue.h"
#include "../mm/mm.h"
#include "../mm/kheap.h"
#include "../fs/krffs.h"
#include "../lib/kerrno.h"
#include "../lib/kirq.h"
#include "../lib/refcount.h"
#include "../mm/filemap.h"
#include "../mm/paging.h"
#include "../mm/usercopy.h"
#include "../lib/spinlock.h"
#include "smp.h"
#include "../syscall.h"
#include "../syscall_internal.h"
#include "../rtc.h"
#include "../timer.h"

/* The operations of futex(2) and its flags, Linux's values; FUTEX_MATCH_ANY
 * is the bitset of a plain wait or wake, which meets every other. */
#define FUTEX_WAIT            0
#define FUTEX_WAKE            1
#define FUTEX_REQUEUE         3
#define FUTEX_CMP_REQUEUE     4
#define FUTEX_WAKE_OP         5
#define FUTEX_LOCK_PI         6
#define FUTEX_UNLOCK_PI       7
#define FUTEX_TRYLOCK_PI      8
#define FUTEX_WAIT_REQUEUE_PI 11
#define FUTEX_CMP_REQUEUE_PI  12
#define FUTEX_LOCK_PI2        13
#define FUTEX_WAIT_BITSET     9
#define FUTEX_WAKE_BITSET     10
#define FUTEX_PRIVATE_FLAG    128
#define FUTEX_CLOCK_REALTIME  256
#define FUTEX_MATCH_ANY       0xFFFFFFFFu

/* The futex2 flags, of each futex of futex_waitv and futex_requeue and of
 * futex_wake and futex_wait, Linux's FUTEX2_ values: the word's size, of
 * which only 32 bits is taken, and FUTEX2_PRIVATE, which is
 * FUTEX_PRIVATE_FLAG. Linux 6.12 takes no other, FUTEX2_NUMA (4) among
 * them. FUTEX_WAITV_MAX is the most futexes one call names. */
#define FUTEX2_SIZE_U32  0x02u
#define FUTEX2_SIZE_MASK 0x03u
#define FUTEX2_PRIVATE   0x80u
#define FUTEX2_VALID     (FUTEX2_SIZE_MASK | FUTEX2_PRIVATE)
#define FUTEX_WAITV_MAX  128u

/* The clocks a futex_waitv deadline is read on, Linux's clockid_t values. */
#define CLOCK_REALTIME  0
#define CLOCK_MONOTONIC 1

/* The bits of a robust futex's word beside the owner's thread id. */
#define FUTEX_WAITERS    0x80000000u
#define FUTEX_OWNER_DIED 0x40000000u
#define FUTEX_TID_MASK   0x3FFFFFFFu

/* Policy: the entries a thread's end walks on its robust list, Linux's
 * ROBUST_LIST_LIMIT; a longer list, or a loop in one, is left there. */
#define ROBUST_LIST_LIMIT 2048

/* The head of a robust list, as glibc lays it out: the first entry, the
 * distance from an entry to its futex word, and the entry being taken or
 * released when the thread ended, if any. An i386 call's list on x86-64 has
 * the head of 32-bit words, struct robust_head32 (futex.h). */
struct robust_head {
    uintptr_t next;
    long futex_offset;
    uintptr_t op_pending;
};

/* One futex of a futex_waitv call, as Linux's struct futex_waitv lays it
 * out, alike in both ABIs. */
struct futex_waitv {
    uint64_t val;      /* the value expected, which must fit the word */
    uint64_t uaddr;    /* the word's address */
    uint32_t flags;    /* FUTEX2_SIZE_U32, with FUTEX2_PRIVATE or without */
    uint32_t reserved; /* must be 0 */
};

/* Linux's struct __kernel_timespec, whose seconds are 64 bits in both ABIs. */
struct futex_timespec64 {
    int64_t tv_sec;
    int64_t tv_nsec;
};

/*
 * The name of a futex, equal for two words only when they are one, Linux's
 * union futex_key: the address space, by its page directory, and the word's
 * address; or for a word in a shared mapping the number of the pages mapped
 * (`filemap_id`) and the word's byte in them with FUTEX_AT_OBJECT, a bit that
 * no address of a word has, as Linux's FUT_OFF_INODE. The second name does not
 * change when the page goes to swap and comes back in another frame.
 */
struct futex_key {
    uint64_t object;
    uint64_t at;
};
#define FUTEX_AT_OBJECT 1u

/* Policy: the hash buckets waiters are filed in. A wake walks one bucket, so
 * the count bounds the walk and not the number of waiters. `_futex_hb`'s
 * initializer has this many entries. */
#define FUTEX_BUCKETS 64

/* What a waiting thread sleeps on: one record however many futexes it
 * waits on, so that a wake of any of them ends the sleep. */
struct futex_sleeper {
    int woken;       /* a wake marked one of its waiters */
    int timed;       /* the wait has a deadline */
    uint64_t target; /* the tick the sleep ends at, with `timed` */
    /* With `timed`, the time of the monotonic clock in nanoseconds since
     * boot at which the sleep ends, between ticks, before `target`; 0 for
     * one that ends at `target` alone (`futex_ns_of`). */
    int64_t ns;
    /* With `timed`, whether the deadline is the absolute time `at_sec` and
     * `at_nsec` of real time, and the clock's step count `target` was
     * counted at (`futex_rt_count`). */
    int rt;
    uint32_t steps;
    int64_t at_sec;
    uint32_t at_nsec;
};

struct futex_hb;
struct futex_pi;

/* What a waiter with priority inheritance has beside its `struct futex_q`: its
 * sleep, its wait for the mutex, and for one of FUTEX_WAIT_REQUEUE_PI the
 * mutex's futex, to which alone it may be moved. */
struct futex_pi_wait {
    struct futex_sleeper s;
    struct pi_waiter w;
    struct futex_key target;
};

/* A waiter filed on one futex, on its thread's kernel stack or in the
 * vector of a futex_waitv call while the thread sleeps. Its links, key and
 * marks change under the lock of the bucket that `hb` names. */
struct futex_q {
    struct futex_key key;
    uint32_t bitset; /* a wake's bitset must meet it */
    int woken;       /* a wake marked it and took it off its list */
    struct futex_sleeper *s;
    struct futex_q *next;
    /* The bucket whose list holds it, NULL while it is on none. A requeue
     * changes it to the bucket it moves the waiter to, holding both; a
     * wake sets it NULL after its last touch of the waiter and its
     * sleeper, so that the waiting thread, which may then return, reads it
     * without a lock (`futex_unqueue_q`), as Linux's lock_ptr. */
    struct futex_hb *volatile hb;
    process_t *task;
    struct futex_pi_wait *pw; /* NULL for an ordinary waiter */
    /* The mutex it waits for, with a reference that its thread drops, NULL
     * while it waits on a condition to be moved to it. */
    struct futex_pi *pi;
};

/* One futex of a wait, as the caller named it, and its waiter. */
struct futex_vec {
    uintptr_t addr; /* the word's user address, aligned to four bytes */
    uint32_t val;   /* the value the word must hold for the wait to sleep */
    int shared;     /* named as futex_key names a futex that may be shared */
    struct futex_q q;
};

/* A hash bucket, Linux's struct futex_hash_bucket (kernel/futex/futex.h:115):
 * the waiters of the keys that hash to it, the newest first, and the lock
 * over that list and its waiters, taken with interrupts off. A futex word is
 * read or exchanged under its bucket's lock, so a wake that follows a
 * store to the word finds the waiter that compared it. */
struct futex_hb {
    struct spinlock lock;
    struct futex_q *head;
    /* The threads whose waiters were taken off under the lock, which
     * `futex_hb_unlock` wakes once it is let go, as Linux's futex_wake wakes
     * its wake_q after (kernel/futex/waitwake.c:198-199), so that no other
     * caller of the bucket waits for the run queues' lock too; empty while
     * the lock is free. */
    struct wake_list wakes;
};

/* Every bucket's lock is of one class, keyed by `futex_hb_key`, as Linux's
 * spin_lock_init in futex_init makes them (kernel/futex/core.c:1202); two
 * are taken at once only in address order (`futex_hb_lock2`). */
#ifdef RACH2_LOCKDEP
static struct lockdep_key futex_hb_key;
#define FUTEX_HB_INIT                                 \
    {                                                 \
        {0, {"futex_hb", &futex_hb_key, 0, 0}}, NULL, \
        {                                             \
            NULL, NULL                                \
        }                                             \
    }
#else
#define FUTEX_HB_INIT  \
    {                  \
        {0}, NULL,     \
        {              \
            NULL, NULL \
        }              \
    }
#endif
#define FUTEX_HB_INIT4  FUTEX_HB_INIT, FUTEX_HB_INIT, FUTEX_HB_INIT, FUTEX_HB_INIT
#define FUTEX_HB_INIT16 FUTEX_HB_INIT4, FUTEX_HB_INIT4, FUTEX_HB_INIT4, FUTEX_HB_INIT4

static struct futex_hb _futex_hb[FUTEX_BUCKETS] = {FUTEX_HB_INIT16, FUTEX_HB_INIT16,
                                                   FUTEX_HB_INIT16, FUTEX_HB_INIT16};

/** The bucket the futex `key` is filed in. */
static struct futex_hb *futex_hash(const struct futex_key *key)
{
    uint64_t h = key->object ^ (key->object >> 4) ^ (key->at >> 2) ^ (key->at >> 12);

    return &_futex_hb[(uint32_t)h % FUTEX_BUCKETS];
}

/** Whether `a` and `b` name one futex. */
static int futex_match(const struct futex_key *a, const struct futex_key *b)
{
    return a->at == b->at && a->object == b->object;
}

/** Take `hb`'s lock with interrupts off; the flags `futex_hb_unlock` puts
 * back. */
static uint32_t futex_hb_lock(struct futex_hb *hb)
{
    return spin_lock_irqsave(&hb->lock);
}

/** Let `hb`'s lock go, with interrupts still off, and hand the threads to
 * wake over in `*wakes`. */
static void futex_hb_release(struct futex_hb *hb, struct wake_list *wakes)
{
    *wakes = hb->wakes;
    hb->wakes.first = hb->wakes.last = NULL;
    spin_unlock(&hb->lock);
}

/** Give back the lock and the flags `futex_hb_lock` took, and then wake the
 * threads whose waiters were taken off under it. */
static void futex_hb_unlock(struct futex_hb *hb, uint32_t flags)
{
    struct wake_list wakes;

    futex_hb_release(hb, &wakes);
    kirq_restore(flags);
    if (wakes.first) {
        sched_wake_list(&wakes);
    }
}

/**
 * Take the locks of two buckets, the one at the lower address first and the
 * other as the second of its class, or one lock when they are the same
 * bucket, as Linux's double_lock_hb (kernel/futex/futex.h:322), so that two
 * requeues in opposite directions cannot each hold the lock the other waits
 * for. The flags `futex_hb_unlock2` puts back.
 */
static uint32_t futex_hb_lock2(struct futex_hb *a, struct futex_hb *b)
{
    struct futex_hb *first = a < b ? a : b, *second = a < b ? b : a;
    uint32_t flags = futex_hb_lock(first);

    if (first != second) {
        spin_lock_nested(&second->lock, 1);
    }
    return flags;
}

/** Give back the locks and the flags `futex_hb_lock2` took of `a` and `b`,
 * and then wake the threads whose waiters were taken off under either. */
static void futex_hb_unlock2(struct futex_hb *a, struct futex_hb *b, uint32_t flags)
{
    struct wake_list wakes = {NULL, NULL}, more;

    if (a != b) {
        futex_hb_release(a, &wakes);
    }
    futex_hb_release(b, &more);
    kirq_restore(flags);
    sched_wake_list(&wakes);
    sched_wake_list(&more);
}

/* The ticks from now until the absolute time of `sec` seconds and `nsec`
 * nanoseconds, under a second, on the real-time clock, which goes on as the
 * ticks do, or on the monotonic clock without `realtime`; 0 when it has
 * passed. */
static uint64_t futex_ticks_until(int64_t at_sec, uint32_t at_nsec, int realtime)
{
    int64_t sec;
    int64_t nsec;
    int64_t dsec;
    int32_t dnsec;
    uint32_t seconds32, ticks32;
    uint64_t total;

    if (realtime) {
        get_current_time(&sec, &nsec);
    } else {
        tick_now(&seconds32, &ticks32, &total);
        sec = seconds32;
        nsec = (int64_t)ticks32 * TICK_NS;
    }
    dsec = at_sec - sec;
    dnsec = (int32_t)at_nsec - (int32_t)nsec;
    if (dnsec < 0) {
        dnsec += 1000000000;
        dsec--;
    }
    if (dsec < 0 || (dsec == 0 && dnsec == 0)) {
        return 0;
    }
    return tick_span(dsec, (uint32_t)dnsec);
}

/**
 * The time `sec` seconds and `nsec` nanoseconds since boot as nanoseconds,
 * for a sleeper's `ns`: 1, a time already past, for one before boot, and 0,
 * a sleep that ends at its tick alone, for one that does not fit, as Linux
 * takes such a time as KTIME_MAX (include/linux/ktime.h:36-41).
 */
static int64_t futex_ns_of(int64_t sec, int64_t nsec)
{
    if (sec < 0) {
        return 1;
    }
    if (sec >= 9223372036ll) {
        return 0;
    }
    return sec * 1000000000ll + nsec > 0 ? sec * 1000000000ll + nsec : 1;
}

/**
 * The time of the monotonic clock `sec` seconds and `nsec` nanoseconds from
 * now, as `futex_ns_of` gives it, for a relative timeout, which Linux's
 * futex_init_timeout adds to ktime_get (kernel/futex/syscalls.c:175-186).
 * Seconds past what the sum can hold are 0 before the nanoseconds carry
 * into them, as Linux's timespec64_to_ktime and ktime_add_safe saturate at
 * KTIME_MAX; a timeout of LLONG_MAX seconds would otherwise overflow.
 */
static int64_t futex_ns_from_now(int64_t sec, int64_t nsec)
{
    int64_t now_sec, now_nsec;

    if (sec >= 9223372036ll) {
        return 0;
    }
    rtc_monotonic(&now_sec, &now_nsec);
    nsec += now_nsec;
    if (nsec >= 1000000000) {
        nsec -= 1000000000;
        sec++;
    }
    return sec > 9223372036ll - now_sec ? 0 : futex_ns_of(now_sec + sec, nsec);
}

/** Whether the monotonic clock has reached the time `s` ends at between
 * ticks, `ns`; never for a sleep that ends at its tick alone. */
static int futex_ns_come(const struct futex_sleeper *s)
{
    return s->timed && s->ns != 0 && rtc_monotonic_ns() >= s->ns;
}

/**
 * Whether `s`'s deadline has expired: the timer's pass found the monotonic
 * clock at its time `ns` when it woke the sleep, which the expiry record
 * `fired` (`wakeup_fired`) then names, or the clock has reached that time
 * with no step of real time since it was counted, the step count read after
 * the clock, which is then recorded the same way. The record holds across a
 * later step, which counts `ns` again, as Linux's hrtimer_wakeup clears the
 * sleeper's task and futex_wait then returns -ETIMEDOUT
 * (kernel/futex/waitwake.c). Called by the waiting thread.
 */
static int futex_fired(const struct futex_sleeper *s, int64_t fired)
{
    if (!s->timed || s->ns == 0) {
        return 0;
    }
    if (fired == s->ns) {
        return 1;
    }
    if (rtc_monotonic_ns() < s->ns || (s->rt && s->steps != rtc_step_count())) {
        return 0;
    }
    current_proc->wakeup_fired = s->ns;
    return 1;
}

/**
 * Name the futex at `uaddr` in `*key` (`struct futex_key`): by the address
 * space, or when it is `shared` and the word lies in a shared mapping, by the
 * pages mapped, so that every process that maps them names it alike, a
 * PTHREAD_PROCESS_SHARED mutex in /dev/shm among them. FUTEX_PRIVATE_FLAG says
 * that no other process maps the word. For `shared` the caller holds the
 * regions' lock to read. 0, or -EFAULT for a shared mapping of what is no
 * file's pages, a device's memory, as Linux's get_futex_key answers for a page
 * without a mapping (kernel/futex/core.c); bringing the page in changes
 * nothing about that.
 */
static int futex_key(uintptr_t uaddr, int shared, struct futex_key *key)
{
    const vma_t *r;

    key->object = (uintptr_t)current_proc->page_dir;
    key->at = uaddr;
    if (!shared || current_proc->mm == NULL) {
        return 0;
    }
    r = vm_find(&current_proc->mm->vm, uaddr);
    if (!r || r->type != VM_SHARED) {
        return 0;
    }
    key->object = filemap_id(r->file);
    key->at = (((uint64_t)r->pgoff << PAGE_SHIFT) + (uaddr - r->start)) | FUTEX_AT_OBJECT;
    return key->object != 0 ? 0 : -EFAULT;
}

/** Name the futex at `uaddr` as `futex_key` does, for a call that reads no
 * word: the regions' lock is held only while one that may be `shared` is
 * named. */
static int futex_name(uintptr_t uaddr, int shared, struct futex_key *key)
{
    struct mm *mm = shared ? current_proc->mm : NULL;
    int rc;

    if (mm) {
        mmap_read_lock(mm);
    }
    rc = futex_key(uaddr, shared, key);
    if (mm) {
        mmap_unlock(mm);
    }
    return rc;
}

/**
 * Make `s`'s deadline the absolute time `sec` and `nsec` of real time, and
 * count its tick and its time of the monotonic clock, real time less the
 * offset, as Linux's hrtimer subtracts its base's offset
 * (kernel/time/hrtimer.c:922), from the clock now; the ticks to it, 0 when
 * it has passed.
 * The step count is read before the clock, so that a setting between the
 * two readings leaves it behind and the wait counts again.
 */
static uint64_t futex_rt_deadline(struct futex_sleeper *s, int64_t sec, uint32_t nsec)
{
    uint64_t ticks;
    int64_t mono_sec;
    int32_t mono_nsec;

    s->rt = 1;
    s->at_sec = sec;
    s->at_nsec = nsec;
    s->steps = rtc_step_count();
    ticks = futex_ticks_until(sec, nsec, 1);
    s->target = ticks ? rtc_ticks_now() + ticks + 1u : tick_count();
    rtc_mono_of_real(sec, (int32_t)nsec, &mono_sec, &mono_nsec);
    s->ns = futex_ns_of(mono_sec, mono_nsec);
    return ticks;
}

/**
 * Count the tick of `s`'s deadline on real time again when the clock has
 * been stepped since it was counted, as Linux's clock_was_set retriggers the
 * hrtimer of a futex wait with FLAGS_CLOCKRT (kernel/futex/core.c:143-145,
 * kernel/time/hrtimer.c:951-987): a step forward past the time ends the
 * wait, and a step back keeps it waiting until the clock reaches the time;
 * and when its tick has come, since the clock read then may still be short
 * of the time, and Linux's hrtimer never expires before its clock reaches
 * its time. 1 when it counted again and the time is still to come, else 0.
 */
static int futex_rt_count(struct futex_sleeper *s)
{
    if (!s->rt || (s->steps == rtc_step_count() && tick_count() < s->target)) {
        return 0;
    }
    return futex_rt_deadline(s, s->at_sec, s->at_nsec) != 0;
}

/** The wait's condition: a waiter was woken, the deadline has come, by its
 * tick or by the monotonic clock (`futex_fired`), or the real-time clock
 * was set since a deadline on it was counted (`futex_rt_count`). */
static int futex_sleeper_done(void *arg)
{
    const struct futex_sleeper *s = (const struct futex_sleeper *)arg;

    return s->woken || (s->timed && tick_count() >= s->target) ||
           futex_fired(s, current_proc->wakeup_fired) || (s->rt && s->steps != rtc_step_count());
}

/** Sleep on `s` until `futex_sleeper_done`, a step of the real-time clock
 * waking the sleep too (`rt_steps`), and count a deadline on real time
 * again and sleep on while that leaves it to come. A deadline with a time
 * of the monotonic clock (`ns`) ends at that time, by the interrupt between
 * ticks, as Linux's hrtimer ends the wait (kernel/futex/waitwake.c:356-357),
 * and not at the tick; once it has (`futex_fired`), a step of real time
 * does not count it again, and a signal does not end the wait, as Linux's
 * futex_wait tests the timer before the signal. The expiry is judged by the
 * record the end of the timed wait reads under the thread's own lock
 * (`proc_wait_set`), since its timer on another processor may hold that lock
 * between its test of the time and its record of the expiry while a step
 * of the clock, which takes no such lock, lets the thread leave its wait;
 * in Linux the hrtimer's callback and clock_was_set's retrigger both run
 * under the clock base's lock, so a step never falls between a callback's
 * test and its wake. Returns as `wq_wait_event_as` does, and 0 for a
 * deadline that expired. */
static int futex_sleep(struct futex_sleeper *s, const char *wchan)
{
    int rc, fresh = 1;

    (void)futex_rt_count(s);
    for (;;) {
        proc_wait_set(s->timed ? (s->target != 0 ? s->target : 1u) : 0, s->timed ? s->ns : 0,
                      s->rt ? s->steps : 0, fresh);
        fresh = 0;
        rc = wq_wait_self(futex_sleeper_done, s, wchan);
        if (futex_fired(s, proc_wait_set(0, 0, 0, 0))) {
            return 0;
        }
        if (rc != 0 || s->woken || !futex_rt_count(s)) {
            return rc;
        }
    }
}

/** File `q` on the list of `hb`, whose lock the caller holds. */
static void futex_queue(struct futex_q *q, struct futex_hb *hb)
{
    q->next = hb->head;
    hb->head = q;
    q->hb = hb;
}

/** Take `q` off the list of its bucket, `q->hb`, whose lock the caller
 * holds; `q->hb` is left for the caller to change. */
static void futex_unlink(struct futex_q *q)
{
    struct futex_q **pp;

    for (pp = &q->hb->head; *pp; pp = &(*pp)->next) {
        if (*pp == q) {
            *pp = q->next;
            return;
        }
    }
}

/**
 * Take `q` off its bucket's list unless a wake has, as Linux's futex_unqueue
 * (kernel/futex/core.c:589): the bucket is read without a lock and read again
 * under it, since a requeue may have moved the waiter meanwhile, and a NULL
 * there means a wake took it off and is done with it. A waiter is taken off
 * so before its wait returns, since it lives in the waiting thread's memory.
 * 1 when this call took it off, 0 when a wake had.
 */
static int futex_unqueue_q(struct futex_q *q)
{
    struct futex_hb *hb;
    uint32_t flags;

    for (;;) {
        hb = q->hb;
        if (hb == NULL) {
            return 0;
        }
        flags = futex_hb_lock(hb);
        if (hb == q->hb) {
            break;
        }
        futex_hb_unlock(hb, flags);
    }
    futex_unlink(q);
    q->hb = NULL;
    futex_hb_unlock(hb, flags);
    return 1;
}

/**
 * Take the first `n` waiters of `v` off their lists, as Linux's
 * futex_unqueue_multiple (kernel/futex/waitwake.c:386): the index of the
 * last one a wake had marked, or -1 when none was.
 */
static int futex_unqueue(struct futex_vec *v, uint32_t n)
{
    uint32_t i;
    int last = -1;

    for (i = 0; i < n; i++) {
        (void)futex_unqueue_q(&v[i].q);
        if (v[i].q.woken) {
            last = (int)i;
        }
    }
    return last;
}

/**
 * Sleep on the `n` futexes of `v` while each word holds its value, until a
 * wake of any of them, the deadline `s` has, or a signal, as Linux's
 * futex_wait_multiple does. `s` has `timed` and `target` set, and `ticks`
 * is 0 for a deadline that had passed when the call began.
 *
 * Under the regions' lock held to read, each futex is named, and its word
 * read and its waiter filed under its bucket's lock, one word at a time, as
 * Linux's futex_wait_multiple_setup (kernel/futex/waitwake.c:414): a wake
 * after the comparison finds the waiter. The read does not fault; a word
 * whose page is not there takes every waiter filed so far off, lets the
 * lock go, brings the page in and starts again.
 *
 * `wchan` names the sleep for /proc/PID/wchan, as Linux's wchan names it:
 * `futex_wait_queue` for one futex and `futex_wait_multiple` for
 * futex_waitv, whose static `futex_sleep_multiple` has that one caller.
 *
 * Returns the index of the woken futex, the last of them when a wake marked
 * more than one, also when a word compared afterwards differs; -EAGAIN when
 * a word differs, -ETIMEDOUT at the deadline, -EINTR for a signal, or
 * -EFAULT for a word the process cannot read.
 */
static int futex_sleep_on(struct futex_vec *v, uint32_t n, struct futex_sleeper *s, uint64_t ticks,
                          const char *wchan)
{
    struct mm *mm = current_proc->mm;
    uint32_t i, cur, flags;
    int rc, named = 0, woken;

    s->woken = 0;
    for (i = 0; i < n; i++) {
        v[i].q.hb = NULL;
        v[i].q.woken = 0;
    }
    if (mm == NULL) {
        return -EFAULT;
    }
    for (;;) {
        rc = 0;
        mmap_read_lock(mm);
        for (i = 0; i < n && rc == 0; i++) {
            struct futex_q *q = &v[i].q;
            struct futex_hb *hb;

            rc = named = futex_key(v[i].addr, v[i].shared, &q->key);
            if (rc != 0) {
                break;
            }
            q->pw = NULL;
            q->pi = NULL;
            q->task = current_proc;
            q->woken = 0;
            q->s = s;
            hb = futex_hash(&q->key);
            flags = futex_hb_lock(hb);
            rc = get_user_u32_nofault(&cur, v[i].addr);
            if (rc == 0 && cur != v[i].val) {
                rc = -EAGAIN;
            }
            if (rc == 0) {
                futex_queue(q, hb);
            }
            futex_hb_unlock(hb, flags);
            if (rc != 0) {
                break;
            }
        }
        mmap_unlock(mm);
        if (rc == 0) {
            break;
        }
        woken = futex_unqueue(v, i);
        if (woken >= 0) {
            return woken;
        }
        if (named != 0 || rc != -EFAULT || !vm_prefault_range(v[i].addr, sizeof(uint32_t), 0)) {
            return rc;
        }
    }
    if (futex_rt_count(s)) {
        ticks = 1u; /* a setting of the clock put the time ahead again */
    }
    if (s->timed && (ticks == 0 || tick_count() >= s->target || futex_ns_come(s))) {
        woken = futex_unqueue(v, n);
        return woken >= 0 ? woken : -ETIMEDOUT;
    }

    rc = futex_sleep(s, wchan);

    woken = futex_unqueue(v, n);
    if (woken >= 0) {
        return woken;
    }
    if (rc != 0) {
        return rc;
    }
    return -ETIMEDOUT;
}

static long futex_wait_restart(isr_params_t *params);

/**
 * Sleep on `uaddr` while it holds `val` until the deadline of `s`, with
 * `s->timed`, and file a wait a signal cut short for its restart, as
 * Linux's futex_wait does: without a deadline it stands for ERESTARTSYS,
 * which SA_RESTART restarts; with one, for ERESTART_RESTARTBLOCK, whose
 * restart (`futex_wait_restart`) sleeps on to the same tick and time and
 * which a handler ends with EINTR. `ticks` is 0 for a deadline that had
 * passed when the call began. Returns as `futex_wait` does.
 */
static int32_t futex_wait_until(uintptr_t uaddr, uint32_t val, uint32_t bitset, int flags_op,
                                struct futex_sleeper *s, uint64_t ticks)
{
    struct futex_vec v;
    uint64_t rem;
    int rc;

    v.addr = uaddr;
    v.val = val;
    v.shared = !(flags_op & FUTEX_PRIVATE_FLAG);
    v.q.bitset = bitset;
    rc = futex_sleep_on(&v, 1, s, ticks, "futex_wait_queue");
    if (rc == -EINTR && s->timed) {
        struct restart_block *b = &current_proc->restart;

        b->fn = futex_wait_restart;
        b->uaddr = uaddr;
        b->val = val;
        b->bitset = bitset;
        b->flags = flags_op;
        b->tick = s->target;
        if (s->rt) {
            b->sec = s->at_sec;
            b->nsec = (int64_t)s->at_nsec;
        } else {
            b->sec = (int64_t)tick_div64((uint64_t)s->ns, 1000000000u, &rem);
            b->nsec = (int64_t)rem;
        }
        current_proc->restart_kind = RESTART_BLOCK;
    }
    return rc > 0 ? 0 : rc;
}

/**
 * The resumption of a timed futex wait a signal that ran no handler cut
 * short (restart_syscall): the same word, value and bitset, to the same
 * deadline tick and time of the monotonic clock, kept as time since boot,
 * or with FUTEX_CLOCK_REALTIME to the same time of real time, with the
 * block cleared first, as Linux's futex_wait_restart clears it and keeps
 * the time and its clock.
 */
static long futex_wait_restart(isr_params_t *params)
{
    struct restart_block *b = &current_proc->restart;
    struct futex_sleeper s;
    uint64_t now = rtc_ticks_now();
    uint64_t ticks;

    (void)params;
    b->fn = NULL;
    s.timed = 1;
    s.rt = 0;
    s.target = b->tick;
    s.ns = 0;
    ticks = s.target > now ? s.target - now : 0;
    if (b->flags & FUTEX_CLOCK_REALTIME) {
        ticks = futex_rt_deadline(&s, b->sec, (uint32_t)b->nsec);
    } else if (b->sec != 0 || b->nsec != 0) {
        s.ns = futex_ns_of(b->sec, b->nsec);
    }
    return futex_wait_until(b->uaddr, b->val, b->bitset, (int)b->flags, &s, ticks);
}

/**
 * Sleep on `uaddr` while it holds `val`.
 *
 * `utime` is a relative timeout, or an absolute one with `absolute`, on the
 * monotonic clock or, with FUTEX_CLOCK_REALTIME in `flags_op`, on the
 * real-time clock; `flags_op` has FUTEX_PRIVATE_FLAG for a futex no other
 * process maps. The deadline's tick is fixed before the word's page is
 * brought in, so the time a fault sleeps counts against it, and a deadline
 * the fault outlasted ends the call. Returns 0 when woken, -EAGAIN when the
 * word differs, -ETIMEDOUT at the deadline, -EINTR for a signal, -EINVAL for
 * a timeout out of range and -EFAULT for an address or a timeout the process
 * cannot read.
 */
static int32_t futex_wait(uintptr_t uaddr, uint32_t val, const struct kernel_timespec __user *utime,
                          uint32_t bitset, int absolute, int flags_op)
{
    struct futex_sleeper s;
    struct kernel_timespec ts;
    uint64_t ticks = 0;

    s.timed = 0;
    s.target = 0;
    s.rt = 0;
    s.ns = 0;
    if (utime) {
        if (copy_from_user(&ts, utime, sizeof(ts)) != 0) {
            return -EFAULT;
        }
        if (sizeof(long) > 4u && in_compat_syscall()) {
            /* futex_time64's high word of the nanoseconds, which Linux
             * ignores for an i386 caller (get_timespec64). */
            ts.tv_nsec = (long)(uint32_t)ts.tv_nsec;
        }
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000) {
            return -EINVAL;
        }
        s.timed = 1;
        if (absolute && (flags_op & FUTEX_CLOCK_REALTIME)) {
            ticks = futex_rt_deadline(&s, ts.tv_sec, (uint32_t)ts.tv_nsec);
            return futex_wait_until(uaddr, val, bitset, flags_op, &s, ticks);
        }
        ticks = absolute ? futex_ticks_until(ts.tv_sec, (uint32_t)ts.tv_nsec, 0)
                         : tick_span(ts.tv_sec, (uint32_t)ts.tv_nsec);
        s.ns = absolute ? futex_ns_of(ts.tv_sec, ts.tv_nsec)
                        : futex_ns_from_now(ts.tv_sec, ts.tv_nsec);
        s.target = rtc_ticks_now() + ticks + 1u;
    }
    return futex_wait_until(uaddr, val, bitset, flags_op, &s, ticks);
}

/**
 * Linux's get_futex_key's checks of a futex's address `addr`: aligned to
 * four bytes, -EINVAL; in user space, as access_ok judges it, -EFAULT; and
 * for one that may be `shared`, its page brought in, -EFAULT when it
 * cannot be. 0 when it passes.
 */
static int futex_addr_check(uintptr_t addr, int shared)
{
    if ((addr & 3u) != 0) {
        return -EINVAL;
    }
    if (!user_span_ok(addr, sizeof(uint32_t))) {
        return -EFAULT;
    }
    if (shared && !vm_prefault_range(addr, sizeof(uint32_t), 0)) {
        return -EFAULT;
    }
    return 0;
}

/**
 * Wake the waiter `q`, which the caller has taken off the list of its
 * bucket, whose lock it holds: mark it and its sleeper, list its thread for
 * the bucket's unlock to wake, with a reference to the thread, and then set
 * its bucket NULL, as Linux's futex_wake_mark (kernel/futex/waitwake.c:
 * 109-134). The waiter and its sleeper are in the waiting thread's memory,
 * which it may free once it reads that NULL, so that store comes last, and
 * the thread may have gone on, slept elsewhere or ended before its wake,
 * which then finds it by the reference alone.
 */
static void futex_wake_one(struct futex_q *q)
{
    q->woken = 1;
    q->s->woken = 1;
    sched_wake_list_add(&q->hb->wakes, q->task);
    k_barrier();
    q->hb = NULL;
}

/**
 * Wake waiters of the futex `key`, filed in `hb`, whose lock the caller holds,
 * whose bitset meets `bitset`, as Linux's futex_wake walks its bucket: the
 * first is woken whatever `n` is, and the walk stops once the count reaches
 * `n`. A PI waiter, or one of FUTEX_WAIT_REQUEUE_PI, ends it with -EINVAL, the
 * waiters before it woken. The count, or -EINVAL.
 */
static int futex_wake_key(struct futex_hb *hb, const struct futex_key *key, int n, uint32_t bitset)
{
    struct futex_q **pp = &hb->head;
    int woken = 0;

    while (*pp) {
        struct futex_q *q = *pp;

        if (!futex_match(&q->key, key)) {
            pp = &q->next;
            continue;
        }
        if (q->pw) {
            return -EINVAL;
        }
        if ((q->bitset & bitset) == 0) {
            pp = &q->next;
            continue;
        }
        *pp = q->next;
        futex_wake_one(q);
        if (++woken >= n) {
            break;
        }
    }
    return woken;
}

/**
 * Wake up to `n` waiters on the futex at `uaddr` whose bitset meets
 * `bitset`, named as `futex_key` names it with `flags_op`, as Linux's
 * futex_wake (kernel/futex/waitwake.c:155): an `n` of 0 or less wakes one,
 * as Linux's FUTEX_WAKE does, but none with `strict`, futex_wake(2)'s
 * FLAGS_STRICT. The number woken; `futex_addr_check`'s errors, or -EINVAL
 * from `futex_wake_key`.
 */
static int futex_wake(uintptr_t uaddr, int n, uint32_t bitset, int flags_op, int strict)
{
    int shared = !(flags_op & FUTEX_PRIVATE_FLAG);
    struct futex_hb *hb;
    struct futex_key key;
    uint32_t flags;
    int rc;

    rc = futex_addr_check(uaddr, shared);
    if (rc != 0) {
        return rc;
    }
    if (strict && n == 0) {
        return 0;
    }
    rc = futex_name(uaddr, shared, &key);
    if (rc != 0) {
        return rc;
    }
    hb = futex_hash(&key);
    flags = futex_hb_lock(hb);
    rc = futex_wake_key(hb, &key, n, bitset);
    futex_hb_unlock(hb, flags);
    return rc;
}

/* The bits of futex_requeue's `shared`: its first futex, or its second,
 * may be shared. */
#define FUTEX_SHARED1 1u
#define FUTEX_SHARED2 2u

/* Two futexes a call names, their keys and their buckets. */
struct futex_pair {
    struct futex_key key1, key2;
    struct futex_hb *hb1, *hb2;
};

/**
 * Name the futexes at `addr1` and `addr2` into `f`, as `futex_key` names
 * each, the first as one that may be shared when `shared1` and the second
 * when `shared2`, and find their buckets. 0, or `futex_key`'s -EFAULT.
 */
static int futex_pair_name(struct futex_pair *f, uintptr_t addr1, int shared1, uintptr_t addr2,
                           int shared2)
{
    int rc = futex_key(addr1, shared1, &f->key1);

    if (rc == 0) {
        rc = futex_key(addr2, shared2, &f->key2);
    }
    if (rc == 0) {
        f->hb1 = futex_hash(&f->key1);
        f->hb2 = futex_hash(&f->key2);
    }
    return rc;
}

/** Compare the word at `addr` with `val` under its bucket's lock, without a
 * fault: 0 when it holds it, -EAGAIN when it does not, -EFAULT when it is
 * not there now. */
static int futex_cmp_word(uintptr_t addr, uint32_t val)
{
    uint32_t word;
    int rc = get_user_u32_nofault(&word, addr);

    return rc != 0 ? rc : word != val ? -EAGAIN : 0;
}

/**
 * Wake up to `nr_wake` waiters of `f`'s first futex and move up to
 * `nr_requeue` more to its second, under both buckets' locks, as Linux's
 * requeue_futex moves one (kernel/futex/requeue.c:76): a moved waiter takes
 * the second key and, when the buckets differ, the second bucket. The
 * waiters woken and moved are counted in `*count`. 0, or -EINVAL for a PI
 * waiter or one of FUTEX_WAIT_REQUEUE_PI, which stops the walk.
 */
static int futex_requeue_walk(const struct futex_pair *f, int nr_wake, int nr_requeue, int *count)
{
    struct futex_q **pp = &f->hb1->head;

    while (*pp && *count - nr_wake < nr_requeue) {
        struct futex_q *q = *pp;

        if (!futex_match(&q->key, &f->key1)) {
            pp = &q->next;
            continue;
        }
        if (q->pw) {
            return -EINVAL;
        }
        if (++*count <= nr_wake) {
            *pp = q->next;
            futex_wake_one(q);
            continue;
        }
        q->key = f->key2;
        if (f->hb1 == f->hb2) {
            pp = &q->next;
        } else {
            *pp = q->next;
            futex_queue(q, f->hb2);
        }
    }
    return 0;
}

/**
 * Wake up to `nr_wake` waiters of the futex at `addr1` and move up to
 * `nr_requeue` more to the futex at `addr2`, as Linux's futex_requeue
 * without PI (kernel/futex/requeue.c:380): each address named as
 * `futex_key` names it, as one that may be shared when `shared` has its
 * FUTEX_SHARED1 or FUTEX_SHARED2 bit, and with `cmp` only while the word at
 * `addr1` holds `*cmp`, which is read under both buckets' locks. The
 * waiters woken and moved; -EINVAL for a negative count, then
 * `futex_addr_check`'s errors for each address, -EFAULT for a word that
 * cannot be read, -EAGAIN when it differs, and -EINVAL for a PI waiter or
 * one of FUTEX_WAIT_REQUEUE_PI, which stops the walk. A moved waiter keeps
 * its sleeper, so a wake of the second futex ends its wait, and its wait
 * takes it off the second futex's list when it ends otherwise. A fault
 * comes before the walk, with no waiter touched, and the call starts again
 * once the words are in.
 */
static int futex_requeue(uintptr_t addr1, uintptr_t addr2, unsigned int shared, int nr_wake,
                         int nr_requeue, const uint32_t *cmp)
{
    int shared1 = (shared & FUTEX_SHARED1) != 0, shared2 = (shared & FUTEX_SHARED2) != 0;
    struct mm *mm = current_proc->mm;
    struct futex_pair f;
    uint32_t flags;
    int rc, named, count;

    if (nr_wake < 0 || nr_requeue < 0) {
        return -EINVAL;
    }
    rc = futex_addr_check(addr1, shared1);
    if (rc == 0) {
        rc = futex_addr_check(addr2, shared2);
    }
    if (rc != 0) {
        return rc;
    }
    if (!cmp && !shared1 && !shared2) {
        mm = NULL;
    } else if (mm == NULL) {
        return -EFAULT;
    }
    for (;;) {
        count = 0;
        if (mm) {
            mmap_read_lock(mm);
        }
        rc = named = futex_pair_name(&f, addr1, shared1, addr2, shared2);
        if (rc == 0) {
            flags = futex_hb_lock2(f.hb1, f.hb2);
            rc = cmp ? futex_cmp_word(addr1, *cmp) : 0;
            if (rc == 0) {
                rc = futex_requeue_walk(&f, nr_wake, nr_requeue, &count);
            }
            futex_hb_unlock2(f.hb1, f.hb2, flags);
        }
        if (mm) {
            mmap_unlock(mm);
        }
        if (named != 0 || rc != -EFAULT || !vm_prefault_range(addr1, sizeof(uint32_t), 0)) {
            break;
        }
    }
    return rc != 0 ? rc : count;
}

/* FUTEX_WAKE_OP's operations on the second word and its comparisons, the
 * fields of its encoded argument, Linux's values. */
#define FUTEX_OP_SET         0
#define FUTEX_OP_ADD         1
#define FUTEX_OP_OR          2
#define FUTEX_OP_ANDN        3
#define FUTEX_OP_XOR         4
#define FUTEX_OP_OPARG_SHIFT 8
#define FUTEX_OP_CMP_EQ      0
#define FUTEX_OP_CMP_NE      1
#define FUTEX_OP_CMP_LT      2
#define FUTEX_OP_CMP_LE      3
#define FUTEX_OP_CMP_GT      4
#define FUTEX_OP_CMP_GE      5

/** The 12-bit field of `v` at bit `at`, sign-extended, as Linux's
 * sign_extend32 takes FUTEX_WAKE_OP's argument and comparand. */
static int32_t futex_op_field(uint32_t v, int at)
{
    int32_t f = (int32_t)((v >> at) & 0xFFFu);

    return f >= 0x800 ? f - 0x1000 : f;
}

/**
 * Apply FUTEX_WAKE_OP's encoded `op` to the word at `addr`, under the
 * regions' lock and a bucket's lock, as Linux's futex_atomic_op_inuser
 * (kernel/futex/waitwake.c:203): the operation on its argument, shifted into
 * a bit with FUTEX_OP_OPARG_SHIFT (a shift past 31 taken modulo 32), in one
 * compare-and-exchange that does not fault, and then the comparison of the
 * old value. 1 or 0, the comparison; -ENOSYS for an unknown operation,
 * which leaves the word, or comparison, which does not; -EFAULT, with the
 * word as it was, for a page that is not there or not writable now, which
 * the caller brings in with its locks let go.
 */
static int futex_op(uintptr_t addr, uint32_t op)
{
    uint32_t kind = (op >> 28) & 7u, cmp = (op >> 24) & 15u;
    int32_t oparg = futex_op_field(op, 12), cmparg = futex_op_field(op, 0);
    uint32_t old, value, seen;
    int32_t was;

    if (op & ((uint32_t)FUTEX_OP_OPARG_SHIFT << 28)) {
        oparg = (int32_t)((uint32_t)1 << (oparg & 31));
    }
    if (kind > FUTEX_OP_XOR) {
        return -ENOSYS;
    }
    do {
        if (get_user_u32_nofault(&old, addr) != 0) {
            return -EFAULT;
        }
        value = kind == FUTEX_OP_SET    ? (uint32_t)oparg
                : kind == FUTEX_OP_ADD  ? old + (uint32_t)oparg
                : kind == FUTEX_OP_OR   ? old | (uint32_t)oparg
                : kind == FUTEX_OP_ANDN ? old & ~(uint32_t)oparg
                                        : old ^ (uint32_t)oparg;
        if (cmpxchg_user_u32_nofault(addr, old, value, &seen) != 0) {
            return -EFAULT;
        }
    } while (seen != old);
    was = (int32_t)old;
    switch (cmp) {
    case FUTEX_OP_CMP_EQ:
        return was == cmparg;
    case FUTEX_OP_CMP_NE:
        return was != cmparg;
    case FUTEX_OP_CMP_LT:
        return was < cmparg;
    case FUTEX_OP_CMP_GE:
        return was >= cmparg;
    case FUTEX_OP_CMP_LE:
        return was <= cmparg;
    case FUTEX_OP_CMP_GT:
        return was > cmparg;
    default:
        return -ENOSYS;
    }
}

/**
 * FUTEX_WAKE_OP, as Linux's futex_wake_op (kernel/futex/waitwake.c:253):
 * under both buckets' locks, change the word at `addr2` by `op`
 * (`futex_op`), wake up to `nr_wake` waiters of `addr1`, and, when the
 * comparison of the second word's old value holds, up to `nr_wake2` of
 * `addr2`, each walk waking one at least. A second word that is not there
 * is brought in with the locks let go, and the call starts again. The
 * waiters woken; `futex_addr_check`'s errors for either address, -EFAULT for
 * a second word that cannot be written, `futex_op`'s -ENOSYS, or -EINVAL for
 * a PI waiter.
 */
static int futex_wake_op(uintptr_t addr1, uintptr_t addr2, int nr_wake, int nr_wake2, uint32_t op,
                         int shared)
{
    struct mm *mm = current_proc->mm;
    struct futex_pair f;
    uint32_t flags;
    int rc, named, cond, more;

    rc = futex_addr_check(addr1, shared);
    if (rc == 0) {
        rc = futex_addr_check(addr2, shared);
    }
    if (rc != 0) {
        return rc;
    }
    if (mm == NULL) {
        return -EFAULT;
    }
    do {
        mmap_read_lock(mm);
        rc = named = futex_pair_name(&f, addr1, shared, addr2, shared);
        if (rc == 0) {
            flags = futex_hb_lock2(f.hb1, f.hb2);
            rc = cond = futex_op(addr2, op);
            if (cond >= 0) {
                rc = futex_wake_key(f.hb1, &f.key1, nr_wake, FUTEX_MATCH_ANY);
            }
            if (cond > 0 && rc >= 0) {
                more = futex_wake_key(f.hb2, &f.key2, nr_wake2, FUTEX_MATCH_ANY);
                rc = more < 0 ? more : rc + more;
            }
            futex_hb_unlock2(f.hb1, f.hb2, flags);
        }
        mmap_unlock(mm);
    } while (named == 0 && rc == -EFAULT && vm_prefault_range(addr2, sizeof(uint32_t), 1));
    return rc;
}

/*
 * A contended PI futex, Linux's futex_pi_state with its pi_mutex. The waiters
 * filed on the futex lead to it and each has a reference, which its thread
 * drops once it has left the bucket, so a state that a waiter on a bucket
 * leads to lives while the bucket's lock is held. An owner's end finds it on
 * the owner's list (`pi_held`).
 *
 * The locks are Linux's (kernel/futex/pi.c): a bucket's, over which waiter is
 * filed on which futex and leads to which state; then the mutex's `wait_lock`,
 * over the owner, the waiters, `died` and the word's agreement with them; then
 * a thread's `pi_lock`, over what it owns and what it waits for.
 */
struct futex_pi {
    struct pi_mutex mutex;
    struct futex_key key;
    volatile unsigned int refs;
    /* The last owner ended, and the word does not name the new one, which
     * writes it in its own mapping (`pi_fixup`). */
    int died;
};

/* A PI futex that a call takes or moves waiters to, under its bucket's lock
 * (`pi_attach`). */
struct pi_look {
    uintptr_t addr; /* the word's */
    struct futex_key key;
    struct futex_hb *hb;
    struct futex_pi *spare; /* memory for a state, had before the locks */
    struct futex_pi *pi;    /* the state found or made, with a reference */
    uint32_t tid;           /* with -EBUSY, who is releasing its futexes */
};

/* Where a taker waits for an owner that is releasing its futexes to be done
 * (`pi_owner_ready`). */
static wait_queue_t pi_exit_queue;

/** Drop a waiter's reference to `pi`, or none for NULL. The last one takes the
 * state from its owner, which can then unlock its word in user space alone; no
 * waiter is left by then. The caller holds no `wait_lock` and no `pi_lock`. */
static void pi_put(struct futex_pi *pi)
{
    uint32_t flags;

    if (!pi || !ref_put(&pi->refs)) {
        return;
    }
    flags = spin_lock_irqsave(&pi->mutex.wait_lock);
    (void)pi_mutex_pass(&pi->mutex);
    spin_unlock_irqrestore(&pi->mutex.wait_lock, flags);
    kfree(pi);
}

/** Make the spare memory of `l` the state of its futex, which `owner` has, in
 * `l->pi` with one reference. The caller holds the bucket's lock and the
 * `pi_lock` of `owner`. */
static void pi_new(struct pi_look *l, process_t *owner)
{
    struct futex_pi *pi = l->spare;

    l->spare = NULL;
    l->pi = pi;
    pi->key = l->key;
    pi->refs = 1;
    pi->died = 0;
    pi_mutex_init_owned(&pi->mutex, owner);
}

/** Take the mutex of `pi` from its owner, give it to the first waiter, if any,
 * and list that one's thread in `*wakes`, under the `wait_lock`. The waiter
 * is in its thread's memory, which stays until the thread has had the lock
 * too (`pi_mutex_leave`). */
static void pi_give(struct futex_pi *pi, struct wake_list *wakes)
{
    struct pi_waiter *w = pi_mutex_pass(&pi->mutex);

    if (w) {
        rb_entry(w, struct futex_pi_wait, w)->s.woken = 1;
        sched_wake_list_add(wakes, w->task);
    }
}

/** File a waiter of FUTEX_WAIT_REQUEUE_PI on `hb`, whose lock the caller holds,
 * by priority, FIFO among equal ones, the order a requeue moves them in. */
static void futex_enqueue(struct futex_q *q, struct futex_hb *hb)
{
    struct futex_q **pp = &hb->head;

    while (*pp) {
        struct futex_q *at = *pp;

        if (futex_match(&at->key, &q->key) && sched_priority(q->task) > sched_priority(at->task)) {
            break;
        }
        pp = &at->next;
    }
    q->next = *pp;
    *pp = q;
    q->hb = hb;
}

/** A waiter filed on the PI futex `key` into `*filed`, or NULL for none, under
 * the lock of its bucket `hb`: 0, or -EINVAL when a waiter of another kind is
 * filed there, which leads to no state. */
static int pi_filed(const struct futex_hb *hb, const struct futex_key *key, struct futex_q **filed)
{
    struct futex_q *q;

    *filed = NULL;
    for (q = hb->head; q; q = q->next) {
        if (futex_match(&q->key, key)) {
            if (!q->pi) {
                return -EINVAL;
            }
            *filed = q;
        }
    }
    return 0;
}

/** Whether the word `word` agrees with the owner of `pi`, under its
 * `wait_lock`, by the table before Linux's attach_to_pi_state
 * (kernel/futex/pi.c): it names the owner; or it names none and says that an
 * owner died, whether another has the mutex by now or not. */
static int pi_word_agrees(const struct futex_pi *pi, uint32_t word)
{
    const process_t *owner = pi->mutex.owner;
    uint32_t tid = word & FUTEX_TID_MASK;

    if (tid == 0) {
        return (word & FUTEX_OWNER_DIED) != 0;
    }
    return owner && tid == pid_seen_by(current_proc, owner->pid);
}

/** Make `pi`, which a waiter on the futex of `l` leads to, the state found,
 * with one more reference, when the word, read as `word` before, is still that
 * and agrees with it: 0; -EAGAIN when it changed; -EINVAL when it does not
 * agree; -EFAULT. */
static int pi_attach_state(struct pi_look *l, uint32_t word, struct futex_pi *pi)
{
    uint32_t now;
    int rc;

    spin_lock(&pi->mutex.wait_lock);
    rc = get_user_u32_nofault(&now, l->addr);
    if (rc == 0 && now != word) {
        rc = -EAGAIN;
    } else if (rc == 0 && !pi_word_agrees(pi, word)) {
        rc = -EINVAL;
    }
    if (rc == 0) {
        ref_get(&pi->refs);
        l->pi = pi;
    }
    spin_unlock(&pi->mutex.wait_lock);
    return rc;
}

/** The answer for a word, read as `word`, whose owner is not there or has
 * released its futexes: -EAGAIN when the word at `addr` has changed since,
 * which the owner's end did on its way, or -ESRCH for a word that names a
 * thread that never had it or left it, as Linux's handle_exit_race; -EFAULT. */
static int pi_exit_race(uintptr_t addr, uint32_t word)
{
    uint32_t now;

    if (get_user_u32_nofault(&now, addr) != 0) {
        return -EFAULT;
    }
    return now != word ? -EAGAIN : -ESRCH;
}

/**
 * Make a state for the futex of `l` with the owner that its word, read as
 * `word`, names. Whether the thread is ending is asked and the state put on its
 * list in one hold of its `pi_lock`, under which it is marked as ending too, so
 * that either this finds the end or the end finds the state, as in Linux's
 * attach_to_pi_owner. 0; -EBUSY for a thread that is releasing its futexes,
 * whose id `l->tid` then has; -EPERM for a kernel thread; or as `pi_exit_race`.
 */
static int pi_attach_owner(struct pi_look *l, uint32_t word)
{
    process_t *p = proc_named_ref(word & FUTEX_TID_MASK);
    uint32_t flags;
    int rc = 0;

    if (!p) {
        return pi_exit_race(l->addr, word);
    }
    flags = spin_lock_irqsave(&p->pi_lock);
    if (p->futex_exit_state == 1) {
        l->tid = word & FUTEX_TID_MASK;
        rc = -EBUSY;
    } else if (p->futex_exit_state != 0 || p->state == PROC_ZOMBIE || p->state == PROC_UNUSED) {
        rc = pi_exit_race(l->addr, word);
    } else if (!p->mm) {
        rc = -EPERM;
    } else {
        pi_new(l, p);
    }
    spin_unlock_irqrestore(&p->pi_lock, flags);
    proc_ref_put(p);
    return rc;
}

/**
 * Acquire the PI futex of `l` for `task` if it is free, or else find or make
 * the state to wait on, in `l->pi` with a reference, as Linux's
 * futex_lock_pi_atomic. The caller holds the regions' lock to read and the
 * bucket's lock; the word is read and exchanged without a fault. With `force`,
 * for a requeue, an acquired futex gets a state too, with `task` its owner, and
 * its word FUTEX_WAITERS.
 *
 * 1 when acquired and 0 for a state to wait on. -EAGAIN when the word changed
 * under the call, which starts again with its locks let go; -EFAULT for a word
 * not there now, which the caller brings in the same way; -EBUSY as
 * `pi_attach_owner`; -EDEADLK for a futex of `task`'s own; -EINVAL for a waiter
 * of another kind or a word that does not agree with the state; -EPERM, -ESRCH.
 */
static int pi_attach(struct pi_look *l, process_t *task, int force)
{
    uint32_t word, seen, value, own = pid_seen_by(current_proc, task->pid);
    struct futex_q *filed;
    int rc;

    if (get_user_u32_nofault(&word, l->addr) != 0) {
        return -EFAULT;
    }
    if ((word & FUTEX_TID_MASK) == own) {
        return -EDEADLK;
    }
    rc = pi_filed(l->hb, &l->key, &filed);
    if (rc != 0) {
        return rc;
    }
    if (filed) {
        return pi_attach_state(l, word, filed->pi);
    }
    value = (word & FUTEX_TID_MASK) != 0
                ? word | FUTEX_WAITERS
                : own | (word & FUTEX_OWNER_DIED) | (force ? FUTEX_WAITERS : 0);
    if (cmpxchg_user_u32_nofault(l->addr, word, value, &seen) != 0) {
        return -EFAULT;
    }
    if (seen != word) {
        return -EAGAIN;
    }
    if ((word & FUTEX_TID_MASK) != 0) {
        return pi_attach_owner(l, value);
    }
    if (force) {
        /* `task` sleeps in its call or makes this one, so it is not ending. */
        uint32_t flags = spin_lock_irqsave(&task->pi_lock);

        pi_new(l, task);
        spin_unlock_irqrestore(&task->pi_lock, flags);
    }
    return 1;
}

/** Parse a PI wait's absolute deadline before any word fault can sleep. */
static int pi_deadline(struct futex_sleeper *s, const struct kernel_timespec __user *utime,
                       int realtime)
{
    struct kernel_timespec ts;
    uint64_t ticks;

    s->timed = utime != NULL;
    s->rt = 0;
    s->ns = 0;
    s->woken = 0;
    if (!utime) {
        s->target = 0;
        return 0;
    }
    if (copy_from_user(&ts, utime, sizeof(ts)) != 0) {
        return -EFAULT;
    }
    if (sizeof(long) > 4u && in_compat_syscall()) {
        ts.tv_nsec = (long)(uint32_t)ts.tv_nsec;
    }
    if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000) {
        return -EINVAL;
    }
    if (realtime) {
        (void)futex_rt_deadline(s, ts.tv_sec, (uint32_t)ts.tv_nsec);
        return 0;
    }
    ticks = futex_ticks_until(ts.tv_sec, (uint32_t)ts.tv_nsec, 0);
    s->target = ticks ? rtc_ticks_now() + ticks + 1u : tick_count();
    s->ns = futex_ns_of(ts.tv_sec, ts.tv_nsec);
    return 0;
}

/** Make `q` and `pw`, whose sleep has its deadline, a waiter of the calling
 * thread filed nowhere yet. */
static void pi_wait_init(struct futex_q *q, struct futex_pi_wait *pw)
{
    k_memset(q, 0, sizeof(*q));
    pi_waiter_init(&pw->w);
    q->task = current_proc;
    q->bitset = FUTEX_MATCH_ANY;
    q->s = &pw->s;
    q->pw = pw;
}

/**
 * Write the caller, which was given the mutex of `pi` by an owner's end, into
 * the word at `addr` of its own mapping, with FUTEX_OWNER_DIED, as Linux's
 * fixup_pi_state_owner: the owner's address space may be gone, or its word may
 * not have been on a robust list. A word that is not there is brought in with
 * the locks let go. 0 or -EFAULT.
 */
static int pi_fixup(uintptr_t addr, struct futex_pi *pi)
{
    uint32_t word, seen = 0, flags;
    uint32_t value =
        pid_seen_by(current_proc, current_proc->pid) | FUTEX_WAITERS | FUTEX_OWNER_DIED;
    struct mm *mm = current_proc->mm;
    int rc;

    for (;;) {
        mmap_read_lock(mm);
        flags = spin_lock_irqsave(&pi->mutex.wait_lock);
        do {
            rc = get_user_u32_nofault(&word, addr);
            if (rc == 0) {
                rc = cmpxchg_user_u32_nofault(addr, word, value, &seen);
            }
        } while (rc == 0 && seen != word);
        if (rc == 0) {
            pi->died = 0;
        }
        spin_unlock_irqrestore(&pi->mutex.wait_lock, flags);
        mmap_unlock(mm);
        if (rc == 0 || !vm_prefault_range(addr, sizeof(word), 1)) {
            return rc;
        }
    }
}

/** End the sleep of `q` for its mutex, which `futex_sleep` answered with `rc`:
 * 1 when the caller was given the mutex, which wins over a deadline or a signal
 * that came at the same time; else -ETIMEDOUT or -EINTR, with the wait and what
 * it gave the owner taken back. */
static int pi_wait_end(const struct futex_q *q, int rc)
{
    if (!pi_mutex_leave(&q->pi->mutex, &q->pw->w)) {
        return 1;
    }
    return rc != 0 ? rc : -ETIMEDOUT;
}

/**
 * Finish the call of the waiter `q`, whose mutex the caller owns when `rc` is 1
 * and does not wait for any longer when it is an error: 0 or the error. An
 * owner that died is repaired in the word at `addr` before the waiter leaves
 * its bucket, so that until then another taker finds the state there and not a
 * word without an owner. When the word cannot be written, the mutex goes to the
 * next waiter, which repairs it in its own mapping.
 */
static int pi_finish(struct futex_q *q, uintptr_t addr, int rc)
{
    struct wake_list wakes = {NULL, NULL};
    struct futex_pi *pi = q->pi;
    uint32_t flags;

    if (rc == 1) {
        /* Set by who gave the mutex, under the lock that this has had since. */
        rc = pi->died ? pi_fixup(addr, pi) : 0;
        if (rc != 0) {
            flags = spin_lock_irqsave(&pi->mutex.wait_lock);
            pi_give(pi, &wakes);
            spin_unlock_irqrestore(&pi->mutex.wait_lock, flags);
        }
    }
    (void)futex_unqueue_q(q);
    pi_put(pi);
    sched_wake_list(&wakes);
    return rc;
}

/** Whether a named owner has finished releasing its futexes. A PID lookup
 * each time avoids retaining a process record across a sleep or reap. */
static int pi_owner_ready(void *arg)
{
    const process_t *p;
    int ready;

    rcu_read_lock();
    p = proc_named(*(uint32_t *)arg);
    ready = !p || p->futex_exit_state != 1;
    rcu_read_unlock();
    return ready;
}

/**
 * Start the wait of `q`, filed on `hb` just now, for its mutex, and let both
 * locks go. The mutex's lock is taken before the bucket's is let go, so an
 * unlock that finds the waiter on the bucket finds it among the mutex's too
 * (`pi_unlock_word`). As `pi_mutex_start`, or -EAGAIN with `trylock` for a
 * mutex that has an owner.
 */
static int pi_start(struct futex_q *q, struct futex_hb *hb, uint32_t flags, int trylock)
{
    struct pi_mutex *m = &q->pi->mutex;

    spin_lock(&m->wait_lock);
    spin_unlock(&hb->lock); /* it has no wakes to make */
    if (trylock && m->owner) {
        spin_unlock_irqrestore(&m->wait_lock, flags);
        return -EAGAIN;
    }
    return pi_mutex_start(m, &q->pw->w, q->task, flags);
}

/** Lock a PI futex, with an absolute real-time deadline for LOCK_PI or
 * the selected clock for LOCK_PI2, as Linux's futex_lock_pi
 * (kernel/futex/pi.c): the word is read and exchanged under the regions' lock
 * and its bucket's lock, and brought in with both let go when it is not there.
 * TRYLOCK never sleeps but for an owner that is releasing its futexes. */
static int futex_lock_pi(uintptr_t addr, const struct kernel_timespec __user *utime, int op,
                         int trylock)
{
    struct mm *mm = current_proc->mm;
    struct futex_pi_wait pw;
    struct futex_q q;
    struct pi_look l;
    uint32_t flags;
    int rc;

    rc = pi_deadline(&pw.s, trylock ? NULL : utime,
                     (op & FUTEX_CLOCK_REALTIME) || (op & 127) == FUTEX_LOCK_PI);
    if (rc != 0) {
        return rc;
    }
    if (mm == NULL) {
        return -EFAULT;
    }
    l.addr = addr;
    l.spare = (struct futex_pi *)kmalloc(sizeof(*l.spare));
    if (!l.spare) {
        return -ENOMEM;
    }
    pi_wait_init(&q, &pw);
    for (;;) {
        mmap_read_lock(mm);
        rc = futex_key(addr, !(op & FUTEX_PRIVATE_FLAG), &l.key);
        if (rc != 0) {
            mmap_unlock(mm);
            break;
        }
        l.hb = futex_hash(&l.key);
        flags = futex_hb_lock(l.hb);
        rc = pi_attach(&l, current_proc, 0);
        if (rc == 0) {
            q.key = l.key;
            q.pi = l.pi;
            futex_queue(&q, l.hb);
            rc = pi_start(&q, l.hb, flags, trylock);
            mmap_unlock(mm);
            kfree(l.spare);
            if (rc == 0) {
                /* rt_mutex_slowlock_block is __sched, skipped */
                rc = pi_wait_end(&q, futex_sleep(&pw.s, "futex_lock_pi"));
            }
            if (rc == -EINTR) {
                current_proc->restart_kind = RESTART_NOINTR;
            }
            return pi_finish(&q, addr, rc);
        }
        futex_hb_unlock(l.hb, flags);
        mmap_unlock(mm);
        if (rc == -EBUSY) {
            (void)wq_wait_event_nointr(&pi_exit_queue, pi_owner_ready, &l.tid);
        } else if (rc != -EAGAIN &&
                   (rc != -EFAULT || !vm_prefault_range(addr, sizeof(uint32_t), 1))) {
            break;
        }
    }
    kfree(l.spare);
    return rc == 1 ? 0 : rc;
}

/**
 * UNLOCK_PI's step under the regions' lock and the lock of the bucket `hb` of
 * the futex `key`: when the word at `addr` names the caller, write the first
 * waiter's id with FUTEX_WAITERS and give it the mutex, its thread listed in
 * `*wakes`, or write 0 with no waiter. A waiter on the bucket whose mutex has
 * none is on its way out: it is taken off here, as Linux's futex_unlock_pi
 * does, so that no taker finds the state of a word that is free.
 *
 * 0; 1 when a waiter set FUTEX_WAITERS after the word was read, and the call
 * starts again; -EPERM for a word of another owner; -EINVAL for a waiter of
 * another kind, a state of another owner or a word changed otherwise; -EAGAIN
 * for a word without waiters that changed, as Linux returns it; or -EFAULT for
 * a word not there or not writable now.
 */
static int pi_unlock_word(uintptr_t addr, struct futex_hb *hb, const struct futex_key *key,
                          struct wake_list *wakes)
{
    uint32_t word, seen;
    int rc = get_user_u32_nofault(&word, addr);

    if (rc != 0) {
        return rc;
    }
    if ((word & FUTEX_TID_MASK) != pid_seen_by(current_proc, current_proc->pid)) {
        return -EPERM;
    }
    for (;;) {
        struct pi_waiter *w = NULL;
        struct futex_q *filed;
        struct pi_mutex *m;

        rc = pi_filed(hb, key, &filed);
        if (rc != 0) {
            return rc;
        }
        if (!filed) {
            break;
        }
        m = &filed->pi->mutex;
        spin_lock(&m->wait_lock);
        if (m->owner != current_proc) {
            rc = -EINVAL;
        } else if ((w = pi_mutex_first(m)) != NULL) {
            rc = cmpxchg_user_u32_nofault(
                addr, word, FUTEX_WAITERS | pid_seen_by(current_proc, w->task->pid), &seen);
            if (rc == 0 && seen == word) {
                pi_give(filed->pi, wakes);
            } else if (rc == 0) {
                rc = (seen & FUTEX_TID_MASK) == word ? 1 : -EINVAL;
            }
        }
        spin_unlock(&m->wait_lock);
        if (rc != 0 || w) {
            return rc;
        }
        futex_unlink(filed);
        filed->hb = NULL;
    }
    rc = cmpxchg_user_u32_nofault(addr, word, 0, &seen);
    return rc == 0 && seen != word ? -EAGAIN : rc;
}

/** Unlock a PI word only for its owner, passing it to the first waiter with
 * WAITERS still set, or atomically clearing it when no waiter remains,
 * as Linux's futex_unlock_pi (kernel/futex/pi.c). */
static int futex_unlock_pi(uintptr_t addr, int op)
{
    struct wake_list wakes = {NULL, NULL};
    struct mm *mm = current_proc->mm;
    struct futex_hb *hb;
    struct futex_key key;
    uint32_t flags;
    int rc;

    if (mm == NULL) {
        return -EFAULT;
    }
    do {
        mmap_read_lock(mm);
        rc = futex_key(addr, !(op & FUTEX_PRIVATE_FLAG), &key);
        if (rc != 0) {
            mmap_unlock(mm);
            return rc;
        }
        hb = futex_hash(&key);
        flags = futex_hb_lock(hb);
        rc = pi_unlock_word(addr, hb, &key, &wakes);
        futex_hb_unlock(hb, flags);
        mmap_unlock(mm);
        sched_wake_list(&wakes);
    } while (rc == 1 || (rc == -EFAULT && vm_prefault_range(addr, sizeof(uint32_t), 1)));
    return rc;
}

/** After its sleep, whether the waiter `q` of FUTEX_WAIT_REQUEUE_PI was moved
 * to its mutex. One that was not is taken off the condition's bucket. A requeue
 * holds the lock of the bucket the waiter is on from before it looks at it
 * until it has moved it, so this finds either all of the move or none. */
static int pi_moved(struct futex_q *q)
{
    struct futex_hb *hb;
    uint32_t flags;
    int moved;

    for (;;) {
        hb = q->hb;
        flags = futex_hb_lock(hb);
        if (hb == q->hb) {
            break;
        }
        futex_hb_unlock(hb, flags);
    }
    moved = q->pi != NULL;
    if (!moved) {
        futex_unlink(q);
        q->hb = NULL;
    }
    futex_hb_unlock(hb, flags);
    return moved;
}

/** Wait on a condition word to be requeued to a distinct PI mutex, as Linux's
 * futex_wait_requeue_pi (kernel/futex/requeue.c): the condition word is
 * compared and the waiter filed under its bucket's lock. */
static int futex_wait_requeue_pi(uintptr_t addr, uint32_t val,
                                 const struct kernel_timespec __user *utime, uintptr_t addr2,
                                 int op)
{
    struct mm *mm = current_proc->mm;
    struct futex_pi_wait pw;
    struct futex_q q;
    struct futex_hb *hb;
    uint32_t flags;
    int rc, named, shared = !(op & FUTEX_PRIVATE_FLAG);

    if ((addr2 & 3u) || addr == addr2) {
        return -EINVAL;
    }
    rc = pi_deadline(&pw.s, utime, (op & FUTEX_CLOCK_REALTIME) != 0);
    if (rc != 0) {
        return rc;
    }
    if (mm == NULL || !vm_prefault_range(addr2, sizeof(uint32_t), 1)) {
        return -EFAULT;
    }
    pi_wait_init(&q, &pw);
    do {
        mmap_read_lock(mm);
        rc = futex_key(addr, shared, &q.key);
        if (rc == 0) {
            rc = futex_key(addr2, shared, &pw.target);
        }
        if (rc == 0 && futex_match(&q.key, &pw.target)) {
            rc = -EINVAL;
        }
        named = rc;
        if (rc == 0) {
            hb = futex_hash(&q.key);
            flags = futex_hb_lock(hb);
            rc = futex_cmp_word(addr, val);
            if (rc == 0) {
                futex_enqueue(&q, hb);
            }
            futex_hb_unlock(hb, flags);
        }
        mmap_unlock(mm);
    } while (named == 0 && rc == -EFAULT && vm_prefault_range(addr, sizeof(uint32_t), 0));
    if (rc != 0) {
        return rc;
    }
    /* Linux's requeue moves the waiter without a wake, so it stays in
     * futex_wait_queue's schedule(); an unlock hands the mutex over here,
     * so the waiter never blocks again in rt_mutex_wait_proxy_lock. */
    rc = futex_sleep(&pw.s, "futex_wait_queue");
    if (pi_moved(&q)) {
        rc = pi_wait_end(&q, rc);
        return pi_finish(&q, addr2, rc == -EINTR ? -EAGAIN : rc);
    }
    if (rc == -EINTR) {
        current_proc->restart_kind = RESTART_NOINTR;
    }
    return rc != 0 ? rc : -ETIMEDOUT;
}

/** Move the condition waiter `q` to the futex and the bucket of its mutex `pi`,
 * `f`'s second, whose locks the caller holds both of, and start its wait there,
 * or wake it when it owns the mutex, which `owns` says it does already. 0, or
 * -EDEADLK with the waiter left on the condition. */
static int pi_requeue_one(struct futex_q *q, struct futex_pi *pi, const struct futex_pair *f,
                          int owns)
{
    uint32_t flags;
    int rc = 1;

    ref_get(&pi->refs);
    q->pi = pi;
    if (!owns) {
        flags = spin_lock_irqsave(&pi->mutex.wait_lock);
        rc = pi_mutex_start(&pi->mutex, &q->pw->w, q->task, flags);
        if (rc < 0) {
            q->pi = NULL;
            pi_put(pi);
            return rc;
        }
    }
    futex_unlink(q);
    q->key = f->key2;
    futex_queue(q, f->hb2);
    if (rc == 1) {
        q->s->woken = 1;
        sched_wake_list_add(&f->hb2->wakes, q->task);
    }
    return 0;
}

/**
 * Move up to `nr_requeue` + 1 condition waiters of `f`'s first futex to the PI
 * mutex of `l`, `f`'s second, under both buckets' locks, counting them in
 * `*count`. The first finds, makes or acquires the mutex's state (`pi_attach`,
 * whose errors this returns with none moved), with a reference that the caller
 * drops, and the others follow it. 0; -EINVAL for a waiter of another kind or
 * one that asked for another mutex; or -EDEADLK.
 */
static int pi_requeue_walk(const struct futex_pair *f, struct pi_look *l, uint32_t nr_requeue,
                           int *count)
{
    struct futex_q *q, *next;
    int rc;

    for (q = f->hb1->head; q; q = next) {
        next = q->next;
        if (!futex_match(&q->key, &f->key1)) {
            continue;
        }
        if (!q->pw || q->pi || !futex_match(&q->pw->target, &f->key2)) {
            return -EINVAL;
        }
        rc = l->pi ? 0 : pi_attach(l, q->task, 1);
        if (rc >= 0) {
            rc = pi_requeue_one(q, l->pi, f, rc);
        }
        if (rc != 0) {
            return rc;
        }
        if ((uint32_t)(++*count - 1) == nr_requeue) {
            break;
        }
    }
    return 0;
}

/** Compare a condition word and move up to nr_requeue + 1 waiters to its
 * PI mutex, under both buckets' locks, as Linux's futex_requeue with PI
 * (kernel/futex/requeue.c). The first waiter may acquire it immediately; val
 * must be 1. A word that is not there is brought in with the locks let go, a
 * mutex's word that changed is read again and an owner that is releasing its
 * futexes waited for, each of which can happen only before the first waiter
 * moves. */
static int futex_cmp_requeue_pi(uintptr_t addr, uint32_t val, uint32_t nr_requeue, uintptr_t addr2,
                                uint32_t cmp, int op)
{
    struct mm *mm = current_proc->mm;
    struct futex_pair f;
    struct pi_look l;
    uint32_t flags;
    int rc, again, count, shared = !(op & FUTEX_PRIVATE_FLAG);

    if (val != 1 || addr == addr2 || (addr2 & 3u) || nr_requeue > 0x7FFFFFFFu) {
        return -EINVAL;
    }
    if (mm == NULL) {
        return -EFAULT;
    }
    l.addr = addr2;
    l.spare = (struct futex_pi *)kmalloc(sizeof(*l.spare));
    if (!l.spare) {
        return -ENOMEM;
    }
    do {
        again = count = 0;
        l.pi = NULL;
        mmap_read_lock(mm);
        rc = futex_pair_name(&f, addr, shared, addr2, shared);
        if (rc == 0 && futex_match(&f.key1, &f.key2)) {
            rc = -EINVAL;
        }
        if (rc != 0) {
            mmap_unlock(mm);
            break;
        }
        flags = futex_hb_lock2(f.hb1, f.hb2);
        rc = futex_cmp_word(addr, cmp);
        if (rc == 0) {
            l.key = f.key2;
            l.hb = f.hb2;
            rc = pi_requeue_walk(&f, &l, nr_requeue, &count);
            again = rc == -EAGAIN || rc == -EBUSY;
        }
        futex_hb_unlock2(f.hb1, f.hb2, flags);
        mmap_unlock(mm);
        pi_put(l.pi);
        if (rc == -EBUSY) {
            (void)wq_wait_event_nointr(&pi_exit_queue, pi_owner_ready, &l.tid);
        } else if (rc == -EFAULT) {
            again = vm_prefault_range(addr, sizeof(uint32_t), 0) &&
                    vm_prefault_range(addr2, sizeof(uint32_t), 1);
        }
    } while (again);
    kfree(l.spare);
    return rc < 0 ? rc : count;
}

/**
 * Give every contended PI mutex of the ending thread `p`, the caller, to its
 * first waiter, as Linux's exit_pi_state_list. Robust-list cleanup has already
 * marked accessible words; the new owners write themselves into them before
 * they return from their waits. No mutex joins the list any more, since the
 * thread is marked as ending. A state whose last waiter has just dropped it is
 * on the list still, until that waiter has taken it off with the locks this
 * loop leaves free meanwhile.
 */
static void pi_exit(process_t *p)
{
    struct wake_list wakes = {NULL, NULL};
    struct futex_pi *pi;
    uint32_t flags;
    int live;

    for (;;) {
        flags = spin_lock_irqsave(&p->pi_lock);
        pi = p->pi_held ? rb_entry(p->pi_held, struct futex_pi, mutex) : NULL;
        live = pi && ref_get_live(&pi->refs);
        spin_unlock_irqrestore(&p->pi_lock, flags);
        if (!pi) {
            break;
        }
        if (!live) {
            continue;
        }
        flags = spin_lock_irqsave(&pi->mutex.wait_lock);
        if (pi->mutex.owner == p) {
            pi->died = 1;
            pi_give(pi, &wakes);
        }
        spin_unlock_irqrestore(&pi->mutex.wait_lock, flags);
        pi_put(pi);
    }
    sched_wake_list(&wakes);
}

/**
 * Release the robust futex whose word is at `uaddr` if thread `tid` holds
 * it, as Linux's `handle_futex_death` does (kernel/futex/core.c:662): the
 * word keeps its waiters bit, gains FUTEX_OWNER_DIED in place of the id,
 * and one waiter is woken, so the next owner learns from EOWNERDEAD that
 * the state the lock guarded may be half made. A word that cannot be read
 * or written is left.
 *
 * With `pending`, the word is that of the ordinary futex the thread was
 * taking or giving back when it ended. When that word has no owner, the
 * thread ended after an unlock stored it and before the unlock's wake, or
 * after a wake and before it took the lock; either way a wake is owed. One
 * waiter is woken, and the word is left as it is, since FUTEX_OWNER_DIED in
 * it would tell the next owner of a death that left the lock's state whole.
 *
 * The word's page is made present and writable first, and the word is then
 * read, compared and written under the regions' lock with no fault between,
 * so no sleep comes between the read and the write. A waiter that set
 * FUTEX_WAITERS during such a sleep would have its bit written over and
 * would not be woken. The word is read in one load and written in one
 * compare-and-exchange, read again when it changed meanwhile, as Linux's
 * does: a thread on another processor may take the lock or set
 * FUTEX_WAITERS between the two, and a write of its bytes one at a time
 * would let it see a word that is neither. A page that went meanwhile is
 * brought in again.
 */
static void robust_release(uintptr_t uaddr, uint32_t tid, int pending, int pi)
{
    struct mm *mm = current_proc->mm;
    uint32_t word, died, seen;
    int rc, wake = 0;

    if ((uaddr & 3u) != 0 || mm == NULL || !vm_prefault_range(uaddr, sizeof(word), 1)) {
        return;
    }
    for (;;) {
        mmap_read_lock(mm);
        while ((rc = get_user_u32_nofault(&word, uaddr)) == 0) {
            if (pending && (word & FUTEX_TID_MASK) == 0) {
                wake = 1;
                break;
            }
            if ((word & FUTEX_TID_MASK) != tid) {
                break;
            }
            died = (word & FUTEX_WAITERS) | FUTEX_OWNER_DIED;
            rc = cmpxchg_user_u32_nofault(uaddr, word, died, &seen);
            if (rc != 0) {
                break;
            }
            if (seen == word) {
                wake = (died & FUTEX_WAITERS) != 0;
                break;
            }
        }
        mmap_unlock(mm);
        if (rc != -EFAULT || !vm_prefault_range(uaddr, sizeof(word), 1)) {
            break;
        }
    }
    if (wake && !pi) {
        (void)futex_wake(uaddr, 1, FUTEX_MATCH_ANY, 0, 0);
    }
}

/** Read the robust list's pointer at `u` into `*v`: a native word, or with
 * `narrow` a 32-bit one, zero-extended as Linux's compat_ptr. 0 or
 * -EFAULT. */
static int robust_ptr(uintptr_t u, int narrow, uintptr_t *v)
{
    uint32_t w;

    if (!narrow) {
        return copy_from_user(v, (const void __user *)u, sizeof(*v)) != 0 ? -EFAULT : 0;
    }
    if (copy_from_user(&w, (const void __user *)u, sizeof(w)) != 0) {
        return -EFAULT;
    }
    *v = w;
    return 0;
}

/** The futex word of the robust list entry `entry` with the list's
 * `offset`, cut to 32 bits for a list of `narrow` words. */
static uintptr_t robust_uaddr(uintptr_t entry, long offset, int narrow)
{
    uintptr_t u = entry + (uintptr_t)offset;

    if (narrow) {
        u &= 0xFFFFFFFFu;
    }
    return u;
}

/**
 * Walk the robust list at `list` of the current thread `p`, which is ending
 * or committing an execve, and release each futex on it that the thread
 * still holds, then the one it was taking or giving back, a waiter of which
 * is also woken when it has no owner and is not a priority-inheritance
 * futex. The list is circular through its head; the low bit of an entry
 * marks a priority-inheritance futex and is not part of the address. With
 * `narrow` the list is an i386 call's, of 32-bit words, and an entry's word
 * is its address plus the offset cut to 32 bits, as Linux's
 * `compat_exit_robust_list` finds it.
 */
static void robust_walk(process_t *p, uintptr_t list, int narrow)
{
    struct robust_head head;
    uintptr_t entry, pending;
    int left = ROBUST_LIST_LIMIT;
    int pi_entry;

    if (narrow) {
        struct robust_head32 h32;

        if (copy_from_user(&h32, (const void __user *)list, sizeof(h32)) != 0) {
            return;
        }
        head.next = h32.next;
        head.futex_offset = h32.futex_offset;
        head.op_pending = h32.op_pending;
    } else if (copy_from_user(&head, (const void __user *)list, sizeof(head)) != 0) {
        return;
    }
    pi_entry = (int)(head.next & 1u);
    entry = head.next & ~(uintptr_t)1;
    pending = head.op_pending & ~(uintptr_t)1;
    while (entry != list && entry != 0 && left-- > 0) {
        uintptr_t next;

        if (robust_ptr(entry, narrow, &next) != 0) {
            break;
        }
        if (entry != pending) {
            robust_release(robust_uaddr(entry, head.futex_offset, narrow), pid_seen_by(p, p->pid),
                           0, pi_entry);
        }
        pi_entry = (int)(next & 1u);
        entry = next & ~(uintptr_t)1;
    }
    if (pending != 0) {
        robust_release(robust_uaddr(pending, head.futex_offset, narrow), pid_seen_by(p, p->pid),
                       (head.op_pending & 1u) == 0, (head.op_pending & 1u) != 0);
    }
}

/**
 * In the order of Linux's futex_cleanup (kernel/futex/core.c): the robust
 * lists first, by the same steps as another thread's unlock and wake, and then
 * the PI states. The mark comes before both, under the thread's `pi_lock`, so
 * that no PI operation makes the thread an owner after it (`pi_attach_owner`),
 * and a list found empty then stays so.
 */
void proc_thread_gone(process_t *p)
{
    uint32_t zero = 0, flags = spin_lock_irqsave(&p->pi_lock);

    p->futex_exit_state = 1;
    spin_unlock_irqrestore(&p->pi_lock, flags);
    if (p->robust_list != 0) {
        robust_walk(p, p->robust_list, 0);
    }
    if (p->compat_robust_list != 0) {
        robust_walk(p, p->compat_robust_list, 1);
    }
    if (p->pi_held) {
        pi_exit(p);
    }
    p->futex_exit_state = 2;
    wq_wake_all(&pi_exit_queue);
    p->robust_list = 0;
    p->compat_robust_list = 0;
    if (p->clear_child_tid != 0 && p->mm != NULL && p->mm->users > 1 &&
        copy_to_user((void __user *)p->clear_child_tid, &zero, sizeof(zero)) == 0) {
        (void)futex_wake(p->clear_child_tid, 1, FUTEX_MATCH_ANY, 0, 0);
    }
    p->clear_child_tid = 0;
}

long sys_set_robust_list(isr_params_t *params)
{
    if (!current_proc) {
        return -ESRCH;
    }
    if (sizeof(long) > 4u && in_compat_syscall()) {
        if (SC_ARG(params, 1) != sizeof(struct robust_head32)) {
            return -EINVAL;
        }
        current_proc->compat_robust_list = SC_ARG(params, 0);
        return 0;
    }
    if (SC_ARG(params, 1) != sizeof(struct robust_head)) {
        return -EINVAL;
    }
    current_proc->robust_list = SC_ARG(params, 0);
    current_proc->robust_len = (uint32_t)SC_ARG(params, 1);
    return 0;
}

/** Whether the caller may read where thread `t` keeps its robust list: one of
 * its own process, a caller holding CAP_SYS_PTRACE, or one whose effective
 * user id is `t`'s real or effective one and that is permitted each
 * capability `t` is. */
static int robust_list_may_read(const process_t *t)
{
    const struct cred *me = current_proc->cred, *c;
    int own;

    if (t->tg == current_proc->tg || proc_capable(current_proc, CAP_SYS_PTRACE)) {
        return 1;
    }
    rcu_read_lock();
    c = proc_cred(t);
    own = (me->euid == c->ruid || me->euid == c->euid) && cred_caps_cover(me, c, 0);
    rcu_read_unlock();
    return own;
}

/** The head of the robust list, in `*head` the native one and in `*head32`
 * the i386 one, of the thread the caller names `pid`, itself for 0: 0,
 * -ESRCH for none, -EPERM, or -EINTR for a wait that a SIGKILL ended. The
 * rights are judged and the head is read with the thread's process kept
 * from an exec, as Linux's futex_get_robust_list_common does, so that the
 * address is one of the program they were judged on. */
static int32_t robust_list_of(uint32_t pid, uintptr_t *head, uint32_t *head32)
{
    process_t *t;
    int32_t rc;

    if (pid == 0) {
        *head = current_proc->robust_list;
        *head32 = (uint32_t)current_proc->compat_robust_list;
        return 0;
    }
    t = proc_named_ref(pid);
    if (t == NULL) {
        return -ESRCH;
    }
    rc = proc_exec_read_lock(t);
    if (rc == 0) {
        if (t->state == PROC_ZOMBIE || t->state == PROC_UNUSED) {
            rc = -ESRCH;
        } else if (!robust_list_may_read(t)) {
            rc = -EPERM;
        } else {
            *head = t->robust_list;
            *head32 = (uint32_t)t->compat_robust_list;
        }
        proc_exec_read_unlock(t);
    }
    proc_ref_put(t);
    return rc;
}

/**
 * The head is read from the thread's record before anything is copied out: a
 * copy may sleep to bring the caller's page in, and the thread may end and
 * its record be freed meanwhile.
 */
long sys_get_robust_list(isr_params_t *params)
{
    uintptr_t head;
    uint32_t head32;
    unsigned long len = sizeof(struct robust_head);
    int32_t rc;

    if (!current_proc) {
        return -ESRCH;
    }
    rc = robust_list_of((uint32_t)SC_ARG(params, 0), &head, &head32);
    if (rc != 0) {
        return rc;
    }
    if (sizeof(long) > 4u && in_compat_syscall()) {
        uint32_t w[2];

        w[0] = head32;
        w[1] = sizeof(struct robust_head32);
        if (copy_to_user((void __user *)SC_ARG(params, 2), &w[1], sizeof(w[1])) != 0 ||
            copy_to_user((void __user *)SC_ARG(params, 1), &w[0], sizeof(w[0])) != 0) {
            return -EFAULT;
        }
        return 0;
    }
    if (copy_to_user((void __user *)SC_ARG(params, 1), &head, sizeof(head)) != 0 ||
        copy_to_user((void __user *)SC_ARG(params, 2), &len, sizeof(len)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/** Run the PI operation `cmd` of the futex call `params`. */
static long futex_pi_call(isr_params_t *params, int cmd)
{
    uintptr_t uaddr = SC_ARG(params, 0);
    int op = (int)SC_ARG(params, 1);
    uint32_t val = (uint32_t)SC_ARG(params, 2);
    const struct kernel_timespec __user *utime =
        (const struct kernel_timespec __user *)SC_ARG(params, 3);

    switch (cmd) {
    case FUTEX_UNLOCK_PI:
        return futex_unlock_pi(uaddr, op);
    case FUTEX_WAIT_REQUEUE_PI:
        return futex_wait_requeue_pi(uaddr, val, utime, SC_ARG(params, 4), op);
    case FUTEX_CMP_REQUEUE_PI:
        return futex_cmp_requeue_pi(uaddr, val, (uint32_t)SC_ARG(params, 3), SC_ARG(params, 4),
                                    (uint32_t)SC_ARG(params, 5), op);
    default:
        return futex_lock_pi(uaddr, utime, op, cmd == FUTEX_TRYLOCK_PI);
    }
}

long sys_futex(isr_params_t *params)
{
    uintptr_t uaddr = SC_ARG(params, 0);
    int op = (int)SC_ARG(params, 1);
    uint32_t val = (uint32_t)SC_ARG(params, 2);
    const struct kernel_timespec __user *utime =
        (const struct kernel_timespec __user *)SC_ARG(params, 3);
    uint32_t val3 = (uint32_t)SC_ARG(params, 5);
    int cmd = op & ~(FUTEX_PRIVATE_FLAG | FUTEX_CLOCK_REALTIME);

    if (!current_proc) {
        return -ESRCH;
    }
    if ((op & FUTEX_CLOCK_REALTIME) && cmd != FUTEX_WAIT_BITSET && cmd != FUTEX_WAIT_REQUEUE_PI &&
        cmd != FUTEX_LOCK_PI2) {
        return -ENOSYS;
    }
    if ((uaddr & 3u) != 0) {
        return -EINVAL;
    }
    switch (cmd) {
    case FUTEX_LOCK_PI:
    case FUTEX_LOCK_PI2:
    case FUTEX_TRYLOCK_PI:
    case FUTEX_UNLOCK_PI:
    case FUTEX_WAIT_REQUEUE_PI:
    case FUTEX_CMP_REQUEUE_PI:
        return futex_pi_call(params, cmd);
    case FUTEX_WAIT:
        return futex_wait(uaddr, val, utime, FUTEX_MATCH_ANY, 0, op);
    case FUTEX_WAIT_BITSET:
        if (val3 == 0) {
            return -EINVAL;
        }
        return futex_wait(uaddr, val, utime, val3, 1, op);
    case FUTEX_WAKE:
        return futex_wake(uaddr, (int)val, FUTEX_MATCH_ANY, op, 0);
    case FUTEX_WAKE_BITSET:
        if (val3 == 0) {
            return -EINVAL;
        }
        return futex_wake(uaddr, (int)val, val3, op, 0);
    case FUTEX_REQUEUE:
    case FUTEX_CMP_REQUEUE:
        return futex_requeue(
            uaddr, SC_ARG(params, 4), (op & FUTEX_PRIVATE_FLAG) ? 0 : FUTEX_SHARED1 | FUTEX_SHARED2,
            (int)val, (int)SC_ARG(params, 3), cmd == FUTEX_CMP_REQUEUE ? &val3 : NULL);
    case FUTEX_WAKE_OP:
        return futex_wake_op(uaddr, SC_ARG(params, 4), (int)val, (int)SC_ARG(params, 3), val3,
                             !(op & FUTEX_PRIVATE_FLAG));
    default:
        return -ENOSYS;
    }
}

/**
 * The futex2 flags `flags` of a word, as Linux's futex2_to_flags and
 * futex_flags_valid take them: a flag Linux 6.12 does not know, FUTEX2_NUMA
 * among them, or a size other than 32 bits, -EINVAL. 0 when they pass.
 */
static int futex2_flags_check(uint32_t flags)
{
    if ((flags & ~FUTEX2_VALID) != 0 || (flags & FUTEX2_SIZE_MASK) != FUTEX2_SIZE_U32) {
        return -EINVAL;
    }
    return 0;
}

/** Whether `v`, a value or mask of a 32-bit futex2 word, fits it, as
 * Linux's futex_validate_input requires; an i386 caller's always does. */
static int futex2_fits(uint64_t v)
{
    return (v >> 32) == 0;
}

/**
 * Read a futex2 call's absolute timeout at `utime`, on clock `clockid`,
 * into the deadline of `s`, and its ticks from now into `*ticks`, as
 * Linux's futex2_setup_timeout: none for a NULL `utime`; -EINVAL for a
 * clock other than CLOCK_REALTIME and CLOCK_MONOTONIC; -EFAULT; and
 * -EINVAL for negative seconds or nanoseconds outside 0 to 999999999, the
 * high word of a 32-bit caller's nanoseconds ignored, as get_timespec64
 * ignores it. The deadline's tick is fixed before any page is brought in,
 * so a fault's sleep counts against it.
 */
static int futex2_deadline(const struct futex_timespec64 __user *utime, int32_t clockid,
                           struct futex_sleeper *s, uint64_t *ticks)
{
    struct futex_timespec64 ts;

    s->timed = 0;
    s->target = 0;
    s->rt = 0;
    s->ns = 0;
    *ticks = 0;
    if (utime) {
        if (clockid != CLOCK_REALTIME && clockid != CLOCK_MONOTONIC) {
            return -EINVAL;
        }
        if (copy_from_user(&ts, utime, sizeof(ts)) != 0) {
            return -EFAULT;
        }
        if (sizeof(long) == 4u || in_compat_syscall()) {
            ts.tv_nsec = (int64_t)(uint32_t)ts.tv_nsec;
        }
        if (ts.tv_sec < 0 || (uint64_t)ts.tv_nsec >= 1000000000u) {
            return -EINVAL;
        }
        s->timed = 1;
        if (clockid == CLOCK_REALTIME) {
            *ticks = futex_rt_deadline(s, ts.tv_sec, (uint32_t)ts.tv_nsec);
            return 0;
        }
        *ticks = futex_ticks_until(ts.tv_sec, (uint32_t)ts.tv_nsec, 0);
        s->ns = futex_ns_of(ts.tv_sec, ts.tv_nsec);
        s->target = rtc_ticks_now() + *ticks + 1u;
    }
    return 0;
}

long sys_futex_wake(isr_params_t *params)
{
    uintptr_t uaddr = SC_ARG(params, 0);
    unsigned long mask = SC_ARG(params, 1);
    uint32_t flags = (uint32_t)SC_ARG(params, 3);
    int rc;

    if (!current_proc) {
        return -ESRCH;
    }
    rc = futex2_flags_check(flags);
    if (rc != 0) {
        return rc;
    }
    if (!futex2_fits(mask) || (uint32_t)mask == 0) {
        return -EINVAL;
    }
    return futex_wake(uaddr, (int)SC_ARG(params, 2), (uint32_t)mask,
                      (flags & FUTEX2_PRIVATE) ? FUTEX_PRIVATE_FLAG : 0, 1);
}

long sys_futex_wait(isr_params_t *params)
{
    uintptr_t uaddr = SC_ARG(params, 0);
    unsigned long val = SC_ARG(params, 1);
    unsigned long mask = SC_ARG(params, 2);
    uint32_t flags = (uint32_t)SC_ARG(params, 3);
    const struct futex_timespec64 __user *utime =
        (const struct futex_timespec64 __user *)SC_ARG(params, 4);
    struct futex_sleeper s;
    struct futex_vec v;
    uint64_t ticks;
    int rc;

    if (!current_proc) {
        return -ESRCH;
    }
    rc = futex2_flags_check(flags);
    if (rc != 0) {
        return rc;
    }
    if (!futex2_fits(val) || !futex2_fits(mask)) {
        return -EINVAL;
    }
    rc = futex2_deadline(utime, (int32_t)SC_ARG(params, 5), &s, &ticks);
    if (rc != 0) {
        return rc;
    }
    if ((uint32_t)mask == 0 || (uaddr & 3u) != 0) {
        return -EINVAL;
    }
    if (!user_span_ok(uaddr, sizeof(uint32_t))) {
        return -EFAULT;
    }
    v.addr = uaddr;
    v.val = (uint32_t)val;
    v.shared = (flags & FUTEX2_PRIVATE) == 0;
    v.q.bitset = (uint32_t)mask;
    rc = futex_sleep_on(&v, 1, &s, ticks, "futex_wait_queue");
    return rc > 0 ? 0 : rc;
}

/**
 * Read the `nr` struct futex_waitv at `uw` into `v`, as Linux's
 * futex_parse_waitv: -EFAULT for one that cannot be read; -EINVAL for one
 * with flags Linux does not know or a size other than 32 bits
 * (`futex2_flags_check`), a reserved word not 0, or a value that does not
 * fit 32 bits.
 */
static int futex2_parse(const struct futex_waitv __user *uw, uint32_t nr, struct futex_vec *v)
{
    struct futex_waitv w;
    uint32_t i;

    for (i = 0; i < nr; i++) {
        if (copy_from_user(&w, &uw[i], sizeof(w)) != 0) {
            return -EFAULT;
        }
        if ((w.flags & ~FUTEX2_VALID) != 0 || w.reserved != 0 || futex2_flags_check(w.flags) != 0 ||
            !futex2_fits(w.val)) {
            return -EINVAL;
        }
        v[i].addr = (uintptr_t)w.uaddr;
        v[i].val = (uint32_t)w.val;
        v[i].shared = (w.flags & FUTEX2_PRIVATE) == 0;
        v[i].q.bitset = FUTEX_MATCH_ANY;
    }
    return 0;
}

long sys_futex_requeue(isr_params_t *params)
{
    const struct futex_waitv __user *uw = (const struct futex_waitv __user *)SC_ARG(params, 0);
    struct futex_vec v[2];
    int rc;

    if (!current_proc) {
        return -ESRCH;
    }
    if ((uint32_t)SC_ARG(params, 1) != 0 || uw == NULL) {
        return -EINVAL;
    }
    rc = futex2_parse(uw, 2, v);
    if (rc != 0) {
        return rc;
    }
    if (v[0].shared != v[1].shared) {
        return -EINVAL;
    }
    return futex_requeue(v[0].addr, v[1].addr,
                         (v[0].shared ? FUTEX_SHARED1 : 0) | (v[1].shared ? FUTEX_SHARED2 : 0),
                         (int)SC_ARG(params, 2), (int)SC_ARG(params, 3), &v[0].val);
}

long sys_futex_waitv(isr_params_t *params)
{
    const struct futex_waitv __user *uw = (const struct futex_waitv __user *)SC_ARG(params, 0);
    uint32_t nr = (uint32_t)SC_ARG(params, 1);
    const struct futex_timespec64 __user *utime =
        (const struct futex_timespec64 __user *)SC_ARG(params, 3);
    struct futex_sleeper s;
    struct futex_vec *v;
    uint64_t ticks;
    uint32_t i;
    int rc;

    if (!current_proc) {
        return -ESRCH;
    }
    if ((uint32_t)SC_ARG(params, 2) != 0 || nr == 0 || nr > FUTEX_WAITV_MAX || uw == NULL) {
        return -EINVAL;
    }
    rc = futex2_deadline(utime, (int32_t)SC_ARG(params, 4), &s, &ticks);
    if (rc != 0) {
        return rc;
    }
    v = (struct futex_vec *)kmalloc(nr * sizeof(*v));
    if (v == NULL) {
        return -ENOMEM;
    }
    rc = futex2_parse(uw, nr, v);
    for (i = 0; i < nr && rc == 0; i++) {
        if ((v[i].addr & 3u) != 0) {
            rc = -EINVAL;
        } else if (!user_span_ok(v[i].addr, sizeof(uint32_t))) {
            rc = -EFAULT;
        }
    }
    if (rc == 0) {
        rc = futex_sleep_on(v, nr, &s, ticks, "futex_wait_multiple");
    }
    kfree(v);
    return rc;
}
