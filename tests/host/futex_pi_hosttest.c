/* PI futex operations on the real futex code over modeled user pages.
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c rach2/sys/tick.c
 * host-deps: rach2/sys/proc/pi_mutex.c rach2/sys/lib/rbtree.c
 * host-deps: tests/host/compat/mmap_lock_host.c
 * host-cflags: -Wno-int-to-pointer-cast -Wno-pointer-to-int-cast
 */
#define main ordinary_futex_rows
#include "futex_hosttest.c"
#undef main

static process_t owner, high, low;
static struct mm pi_mm;
static struct futex_q high_q, low_q;
static struct futex_pi_wait high_w, low_w;

/** Reset all queues and give four threads one address space. */
static void pi_reset(void)
{
    k_memset(_futex_hb, 0, sizeof(_futex_hb));
    k_memset(user, 0, sizeof(user));
    k_memset(&self, 0, sizeof(self));
    k_memset(&owner, 0, sizeof(owner));
    k_memset(&high, 0, sizeof(high));
    k_memset(&low, 0, sizeof(low));
    self.pid = 3;
    owner.pid = 5;
    high.pid = 7;
    low.pid = 8;
    self.mm = owner.mm = high.mm = low.mm = &pi_mm;
    self.page_dir = owner.page_dir = high.page_dir = low.page_dir = (page_dir_t *)16;
    self.state = owner.state = high.state = low.state = PROC_RUNNING;
    owner.next = &high;
    high.next = &low;
    named = &owner;
    cpu_table[0].current = &self;
    kernel_ticks = 100;
    pi_wait_errno = 0;
    tick_pending = slow_at = raced_at = waiters_at = 0;
    named_step = NULL;
}

/** Have a modeled sleeping task wait for the word at `addr`, as futex_lock_pi
 * starts the wait: what that answers, with the waiter on its bucket. */
static int pi_wait(process_t *task, struct futex_q *q, struct futex_pi_wait *w, uint32_t addr)
{
    struct pi_look l;
    uint32_t flags;
    int rc;

    k_memset(w, 0, sizeof(*w));
    pi_wait_init(q, w);
    q->task = task;
    l.addr = addr;
    l.key = key_of(addr);
    l.hb = futex_hash(&l.key);
    l.spare = kmalloc(sizeof(*l.spare));
    flags = futex_hb_lock(l.hb);
    rc = pi_attach(&l, task, 0);
    if (rc == 0) {
        q->key = l.key;
        q->pi = l.pi;
        futex_queue(q, l.hb);
        rc = pi_start(q, l.hb, flags, 0);
    } else {
        futex_hb_unlock(l.hb, flags);
    }
    kfree(l.spare);
    return rc;
}

/** Attach a modeled sleeping task and return its PI state. */
static struct futex_pi *pi_file(process_t *task, struct futex_q *q, struct futex_pi_wait *w,
                                uint32_t addr)
{
    CHECK(pi_wait(task, q, w, addr) == 0, "attach contended PI waiter");
    return q->pi;
}

/** Remove a synthetic waiter and its reference after its test. */
static void pi_unfile(struct futex_q *q)
{
    (void)pi_mutex_leave(&q->pi->mutex, &q->pw->w);
    (void)futex_unqueue_q(q);
    pi_put(q->pi);
}

/** Basic Linux PI operation results and word transitions. */
static void pi_basic_rows(void)
{
    pi_reset();
    CHECK(futex_lock_pi(32, NULL, FUTEX_LOCK_PI | FUTEX_PRIVATE_FLAG, 0) == 0,
          "LOCK_PI acquires a zero word");
    CHECK(word_at(32) == 3, "acquisition publishes owner TID");
    CHECK(futex_lock_pi(32, NULL, FUTEX_TRYLOCK_PI | FUTEX_PRIVATE_FLAG, 1) == -EDEADLK,
          "recursive trylock is EDEADLK");
    CHECK(futex_unlock_pi(32, FUTEX_PRIVATE_FLAG) == 0 && word_at(32) == 0,
          "uncontended unlock clears the word");
    CHECK(futex_unlock_pi(32, FUTEX_PRIVATE_FLAG) == -EPERM, "unowned unlock is EPERM");
    word_set(32, 99);
    CHECK(futex_lock_pi(32, NULL, FUTEX_PRIVATE_FLAG, 1) == -ESRCH, "a missing owner is ESRCH");
    word_set(32, owner.pid);
    CHECK(futex_lock_pi(32, NULL, FUTEX_PRIVATE_FLAG, 1) == -EAGAIN, "contended trylock is EAGAIN");
    CHECK((word_at(32) & FUTEX_WAITERS) != 0, "failed trylock sets WAITERS");
    CHECK(futex_lock_pi(32, NULL, FUTEX_PRIVATE_FLAG, 0) == -ETIMEDOUT,
          "modeled wait returns its timeout");
    CHECK(!heap_blocks && !self.pi_blocked && !owner.pi_held, "timeout removes PI state");
    word_set(32, FUTEX_OWNER_DIED);
    CHECK(futex_lock_pi(32, NULL, FUTEX_PRIVATE_FLAG, 0) == 0 &&
              word_at(32) == (3 | FUTEX_OWNER_DIED),
          "takeover preserves OWNER_DIED");
    CHECK(futex_unlock_pi(32, FUTEX_PRIVATE_FLAG) == 0, "unlock takeover");
    word_set(32, 0);
    raced_at = 32;
    CHECK(futex_lock_pi(32, NULL, FUTEX_PRIVATE_FLAG, 0) == 0,
          "LOCK_PI retries an atomic exchange race");
    CHECK(futex_unlock_pi(32, FUTEX_PRIVATE_FLAG) == 0, "unlock raced acquisition");
}

/** Deadline parsing, fault and interrupted acquisition errors. */
static void pi_error_rows(void)
{
    struct kernel_timespec ts;

    pi_reset();
    word_set(32, owner.pid);
    CHECK(futex_lock_pi(1020, NULL, FUTEX_PRIVATE_FLAG, 0) == 0, "last aligned word is accessible");
    CHECK(futex_unlock_pi(1020, FUTEX_PRIVATE_FLAG) == 0, "unlock last aligned word");
    CHECK(futex_lock_pi(1024, NULL, FUTEX_PRIVATE_FLAG, 0) == -EFAULT, "PI read fault");
    CHECK(futex_unlock_pi(1024, FUTEX_PRIVATE_FLAG) == -EFAULT, "PI unlock fault");
    ts.tv_sec = -1;
    ts.tv_nsec = 0;
    k_memcpy(user + 64, &ts, sizeof(ts));
    CHECK(futex_lock_pi(32, (const struct kernel_timespec *)64, FUTEX_PRIVATE_FLAG, 0) == -EINVAL,
          "negative PI timeout");
    pi_wait_errno = -EINTR;
    self.restart_kind = RESTART_SYS;
    CHECK(futex_lock_pi(32, NULL, FUTEX_PRIVATE_FLAG, 0) == -EINTR &&
              self.restart_kind == RESTART_NOINTR,
          "PI signal requests unconditional restart");
    CHECK(!self.pi_blocked && !heap_blocks && !owner.pi_priority,
          "interruption removes waiter and donation");
    pi_wait_errno = 0;
    owner.futex_exit_state = 2;
    CHECK(futex_lock_pi(32, NULL, FUTEX_PRIVATE_FLAG, 0) == -ESRCH,
          "an owner that finished futex cleanup is ESRCH");
}

/** Donation, ordered handoff, chain propagation and cycle detection. */
static void pi_priority_rows(void)
{
    struct futex_pi *pi;
    struct futex_q chain_q, cycle_q;
    struct futex_pi_wait chain_w, cycle_w;

    pi_reset();
    low.rt_priority = 20;
    high.rt_priority = 80;
    word_set(32, owner.pid);
    pi = pi_file(&low, &low_q, &low_w, 32);
    (void)pi_file(&high, &high_q, &high_w, 32);
    CHECK(owner.pi_priority == 80, "owner runs at top waiter's priority");
    CHECK(owner.rt_priority == 0, "donation leaves the base priority unchanged");
    word_set(36, self.pid);
    (void)pi_file(&owner, &chain_q, &chain_w, 36);
    CHECK(self.pi_priority == 80, "priority crosses a blocked-owner chain");
    CHECK(pi_wait(&self, &cycle_q, &cycle_w, 32) == -EDEADLK,
          "a cycle across two locks is EDEADLK");
    CHECK(!self.pi_blocked && owner.pi_priority == 80, "and leaves no wait and no donation");
    pi_unfile(&cycle_q);
    low.rt_priority = 90;
    pi_mutex_adjust(&low);
    CHECK(owner.pi_priority == 90 && self.pi_priority == 90, "a new priority goes along the chain");
    low.rt_priority = 20;
    pi_mutex_adjust(&low);
    CHECK(owner.pi_priority == 80 && self.pi_priority == 80, "and is taken back along it");
    pi_unfile(&chain_q);
    CHECK(self.pi_priority == 0, "removing a chain removes its donation");
    cpu_table[0].current = &owner;
    CHECK(futex_wake(32, 1, FUTEX_MATCH_ANY, FUTEX_PRIVATE_FLAG, 0) == -EINVAL,
          "ordinary wake refuses a PI waiter");
    CHECK(futex_unlock_pi(32, FUTEX_PRIVATE_FLAG) == 0, "contended owner unlocks");
    CHECK(high_w.s.woken && !low_w.s.woken && pi->mutex.owner == &high,
          "handoff selects highest priority ahead of FIFO order");
    CHECK(word_at(32) == (FUTEX_WAITERS | high.pid), "handoff publishes owner and WAITERS");
    CHECK(owner.pi_priority == 0, "unlock restores old owner's priority");
    cpu_table[0].current = &high;
    pi_unfile(&high_q);
    CHECK(futex_unlock_pi(32, FUTEX_PRIVATE_FLAG) == 0, "second handoff");
    cpu_table[0].current = &low;
    pi_unfile(&low_q);
    CHECK(futex_unlock_pi(32, FUTEX_PRIVATE_FLAG) == 0 && !heap_blocks,
          "last owner unlocks without retained state");
}

/** An owner of two PI locks, each with a priority-80 waiter, keeps 80 when
 * one lock's last waiter leaves and when it hands the other off: it is
 * never given less on the way, as Linux's rt_mutex_setprio leaves a task
 * whose priority does not change on its queue. */
static void pi_two_lock_rows(void)
{
    struct futex_pi *pi;

    pi_reset();
    high.rt_priority = 80;
    low.rt_priority = 80;
    word_set(32, owner.pid);
    word_set(36, owner.pid);
    pi = pi_file(&high, &high_q, &high_w, 32);
    (void)pi_file(&low, &low_q, &low_w, 36);
    CHECK(owner.pi_priority == 80, "two held locks donate 80");
    prio_watch = &owner;
    prio_watch_low = 255;
    pi_unfile(&low_q);
    CHECK(owner.pi_priority == 80 && prio_watch_low == 80,
          "a lock's last waiter leaving keeps another lock's donation throughout");
    (void)pi_file(&low, &low_q, &low_w, 36);
    prio_watch_low = 255;
    cpu_table[0].current = &owner;
    CHECK(futex_unlock_pi(32, FUTEX_PRIVATE_FLAG) == 0 && pi->mutex.owner == &high,
          "owner of two locks hands one off");
    CHECK(owner.pi_priority == 80 && prio_watch_low == 80,
          "a handoff keeps another lock's donation throughout");
    prio_watch = NULL;
    pi_unfile(&low_q);
    CHECK(owner.pi_priority == 0, "the last donation's end deboosts the owner");
    CHECK(futex_unlock_pi(36, FUTEX_PRIVATE_FLAG) == 0, "owner unlocks the second lock");
    cpu_table[0].current = &high;
    pi_unfile(&high_q);
    CHECK(futex_unlock_pi(32, FUTEX_PRIVATE_FLAG) == 0 && !heap_blocks,
          "two-lock rows release all state");
}

/** A dying owner transfers the lock; the waiter repairs its own mapping. */
static void pi_death_rows(void)
{
    struct futex_pi *pi;

    pi_reset();
    word_set(32, owner.pid);
    pi = pi_file(&self, &high_q, &high_w, 32);
    cpu_table[0].current = &owner;
    proc_thread_gone(&owner);
    CHECK(high_w.s.woken && pi->mutex.owner == &self && pi->died && !owner.pi_held,
          "exit transfers a contended lock even without a robust list");
    cpu_table[0].current = &self;
    CHECK(pi_fixup(32, pi) == 0 && word_at(32) == (3 | FUTEX_WAITERS | FUTEX_OWNER_DIED),
          "new owner repairs OWNER_DIED through its mapping");
    pi_unfile(&high_q);
    CHECK(futex_unlock_pi(32, FUTEX_PRIVATE_FLAG) == 0, "unlock dead owner's lock");
}

/** The owner's end on another processor, seen between a taker's exchange and
 * its look for the owner: the word is released and the thread is done. */
static void owner_done(void)
{
    word_set(32, FUTEX_WAITERS | FUTEX_OWNER_DIED);
    owner.futex_exit_state = 2;
}

/** A taker that finds its owner gone reads the word again: it takes a word that
 * the end released, and ESRCH is for one that still names the thread. */
static void pi_end_rows(void)
{
    pi_reset();
    word_set(32, owner.pid);
    named_step = owner_done;
    CHECK(futex_lock_pi(32, NULL, FUTEX_PRIVATE_FLAG, 0) == 0 &&
              word_at(32) == (3 | FUTEX_OWNER_DIED),
          "an owner that ends under the call leaves its lock to the caller");
    CHECK(futex_unlock_pi(32, FUTEX_PRIVATE_FLAG) == 0, "unlock an ended owner's lock");
}

/** A waiter whose wait has ended and that is on the bucket still: the owner's
 * unlock takes it off, so that the free word has no state, and the owner's end
 * leaves its state to the next taker. */
static void pi_left_rows(void)
{
    struct futex_pi *pi;

    pi_reset();
    word_set(32, owner.pid);
    pi = pi_file(&high, &high_q, &high_w, 32);
    CHECK(pi_mutex_leave(&pi->mutex, &high_w.w) == 1, "a waiter leaves");
    cpu_table[0].current = &owner;
    CHECK(futex_unlock_pi(32, FUTEX_PRIVATE_FLAG) == 0 && word_at(32) == 0 && !high_q.hb,
          "an unlock takes a waiter that has left off the bucket");
    cpu_table[0].current = &self;
    CHECK(futex_lock_pi(32, NULL, FUTEX_PRIVATE_FLAG, 0) == 0 && word_at(32) == 3,
          "and the word is free for the next taker");
    CHECK(futex_unlock_pi(32, FUTEX_PRIVATE_FLAG) == 0, "unlock after a waiter left");
    pi_unfile(&high_q);

    word_set(32, owner.pid);
    pi = pi_file(&high, &high_q, &high_w, 32);
    CHECK(pi_mutex_leave(&pi->mutex, &high_w.w) == 1, "a waiter leaves again");
    owner.futex_exit_state = 1;
    pi_exit(&owner);
    word_set(32, FUTEX_WAITERS | FUTEX_OWNER_DIED);
    CHECK(!pi->mutex.owner && !owner.pi_held, "an end with no waiter leaves no owner");
    CHECK(futex_lock_pi(32, NULL, FUTEX_PRIVATE_FLAG, 0) == 0 &&
              word_at(32) == (3 | FUTEX_WAITERS | FUTEX_OWNER_DIED) && pi->mutex.owner == &self,
          "a taker has the state that an end left without an owner");
    CHECK(futex_unlock_pi(32, FUTEX_PRIVATE_FLAG) == 0, "unlock a state left by an end");
    pi_unfile(&high_q);
    CHECK(!heap_blocks && !self.pi_held, "and nothing of it stays");
}

/** Transfer the current condition waiter while the modeled wait sleeps. */
static void requeue_step(void)
{
    CHECK(futex_cmp_requeue_pi(64, 1, 0, 32, 9, FUTEX_PRIVATE_FLAG) == 1,
          "requeue acquires a free PI mutex for the waiter");
}

/** The requeue pairing, comparison and error paths. */
static void pi_requeue_rows(void)
{
    pi_reset();
    word_set(64, 9);
    CHECK(futex_cmp_requeue_pi(64, 0, 0, 32, 9, FUTEX_PRIVATE_FLAG) == -EINVAL,
          "requeue requires exactly one wake");
    CHECK(futex_cmp_requeue_pi(64, 1, 0, 32, 8, FUTEX_PRIVATE_FLAG) == -EAGAIN,
          "requeue compares the source word");
    CHECK(futex_wait_requeue_pi(64, 9, NULL, 64, FUTEX_PRIVATE_FLAG) == -EINVAL,
          "requeue source and target must differ");
    pi_wait_step = requeue_step;
    CHECK(futex_wait_requeue_pi(64, 9, NULL, 32, FUTEX_PRIVATE_FLAG) == 0,
          "WAIT_REQUEUE_PI returns owning the target");
    CHECK(word_at(32) == (3 | FUTEX_WAITERS) && !heap_blocks, "requeue ownership and cleanup");
    CHECK(futex_unlock_pi(32, FUTEX_PRIVATE_FLAG) == 0, "unlock requeued mutex");
    waiter_file(64);
    CHECK(futex_cmp_requeue_pi(64, 1, 0, 32, 9, FUTEX_PRIVATE_FLAG) == -EINVAL,
          "requeue refuses ordinary waiters");
    waiter_unfile();
}

/** The first requeue acquisition selects the source's top-priority waiter. */
static void pi_requeue_priority_rows(void)
{
    struct futex_pi_wait *w;
    struct futex_q *q;
    int i;

    pi_reset();
    high.rt_priority = 80;
    low.rt_priority = 20;
    word_set(64, 9);
    for (i = 0; i < 2; i++) {
        q = i ? &high_q : &low_q;
        w = i ? &high_w : &low_w;
        k_memset(w, 0, sizeof(*w));
        pi_wait_init(q, w);
        q->task = i ? &high : &low;
        q->key = key_of(64);
        w->target = key_of(32);
        futex_enqueue(q, bucket_of(64));
    }
    CHECK(futex_cmp_requeue_pi(64, 1, 1, 32, 9, FUTEX_PRIVATE_FLAG) == 2,
          "requeue transfers one acquisition and one blocked waiter");
    CHECK(high_w.s.woken && !low_w.s.woken && high_q.pi->mutex.owner == &high,
          "requeue acquisition selects priority before arrival order");
    cpu_table[0].current = &high;
    pi_unfile(&high_q);
    CHECK(futex_unlock_pi(32, FUTEX_PRIVATE_FLAG) == 0 && low_w.s.woken,
          "requeue target hands off to the remaining waiter");
    cpu_table[0].current = &low;
    pi_unfile(&low_q);
    CHECK(futex_unlock_pi(32, FUTEX_PRIVATE_FLAG) == 0 && !heap_blocks,
          "multi-waiter requeue releases all state");
}

/** Run the PI rows alone; ordinary futex rows have their own executable. */
int main(void)
{
    pi_basic_rows();
    pi_error_rows();
    pi_priority_rows();
    pi_two_lock_rows();
    pi_death_rows();
    pi_end_rows();
    pi_left_rows();
    pi_requeue_rows();
    pi_requeue_priority_rows();
    CHECK(!heap_blocks, "all PI state released");
    if (!failures) {
        printf("futex-pi-test: pass\n");
    }
    return failures != 0;
}
