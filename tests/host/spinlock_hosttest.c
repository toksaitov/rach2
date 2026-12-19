/*
 * spinlock_hosttest.c: the kernel's spin lock of rach2/sys/lib/spinlock.c:
 * the order in which it hands the lock to its waiters, a try against its
 * waiters, a waiter that answers other processors' requests while it waits,
 * waits nested in a wait, and the test-and-set waiters under a hypervisor.
 *
 * host-deps: tests/host/compat/fiber_host.c
 * host-cflags: -DRACH2_HOST_CPU
 *
 * One host thread plays every processor. Each waiting processor is a call
 * on a stack of its own (fiber_host.c) that yields at every turn of a wait,
 * where the kernel's waiter calls `arch_relax`; the test plays processor 0,
 * resumes the waiters in an order each row chooses and sets `host_cpu`, the
 * processor `arch_cpu_id` names, before each. A row checks only what the
 * interface shows: which processor holds the lock in which order, what a
 * try returns, and what each waiter answered. Every row fails on the
 * test-and-set lock the kernel had before: its releaser takes the lock
 * again ahead of its waiters, a try takes it from them, the waiter resumed
 * first takes it, and a nested wait for the same lock spins. The first row
 * of the hypervisor's waiters fails on the queue, whose waiter that does not
 * run holds up the one that does; the rows of the claim fail on the bare
 * test-and-set lock the guest had before, whose waiter a processor that
 * takes the lock again at once passes over for good.
 */

#include "lib/spinlock.c"

#include "fiber_host.h"

extern int printf(const char *fmt, ...);
extern void abort(void);

unsigned int host_cpu;

/* Each processor's requests from others, as `smp_service` answers them:
 * a TLB request, the requests answered, and a function to run. */
static volatile int tlb_request[FIBERS];
static int answered[FIBERS];
static void (*call_fn[FIBERS])(void);

/* The processors the host has preempted, as KVM's steal-time record marks
 * them (`arch_cpu_preempted`). */
static int preempted[FIBERS];

/* While set, `trade_a` takes the lock again after each release; `trades`
 * counts its takes. */
static volatile int trading;
static unsigned int trades;

/* The order in which processors took a row's locks, and the panic a row
 * met, NULL for none. */
static int order_a[8], order_b[8];
static int taken_a, taken_b;
static const char *panicked;
static int fails;

static struct spinlock lock_a = SPINLOCK_INIT, lock_b = SPINLOCK_INIT;

/** Count a failed check and print `what`. */
static void check(int ok, const char *what)
{
    if (!ok) {
        printf("spinlock_hosttest: fail: %s\n", what);
        fails++;
    }
}

/* ---- what spinlock.c reaches outside itself ---- */

unsigned int arch_atomic_xchg(volatile unsigned int *p, unsigned int value)
{
    unsigned int was = *p;

    *p = value;
    return was;
}

unsigned int arch_atomic_cmpxchg(volatile unsigned int *p, unsigned int old, unsigned int value)
{
    unsigned int was = *p;

    if (was == old) {
        *p = value;
    }
    return was;
}

void arch_store_u8(volatile unsigned char *p, unsigned char value)
{
    *p = value;
}

void arch_store_u16(volatile unsigned short *p, unsigned short value)
{
    *p = value;
}

/** A turn of a wait: the waiter yields to the test. The test itself never
 * waits, since nothing would let it go on. */
void arch_relax(void)
{
    if (fiber_running() < 0) {
        printf("spinlock_hosttest: fail: the test's own processor waited\n");
        abort();
    }
    fiber_yield();
}

/** Answer this processor's TLB request and run its function, once each. */
void smp_service(void)
{
    void (*fn)(void) = call_fn[host_cpu];

    if (tlb_request[host_cpu]) {
        tlb_request[host_cpu] = 0;
        answered[host_cpu]++;
    }
    if (fn) {
        call_fn[host_cpu] = NULL;
        fn();
    }
}

/** No hold of the big lock is measured here: the wait is not counted. */
void bkl_spin_begin(struct bkl_spin *s)
{
    s->tsc = 0;
    s->pmu = 0;
}

/** Nothing was counted to end. */
void bkl_spin_end(const struct bkl_spin *s)
{
    (void)s;
}

/** The host is no guest: waiters queue, except in `row_virt`, which sets
 * `q_virt` itself. */
int arch_spin_virt(void)
{
    return 0;
}

/** Whether the host has preempted processor `cpu`: a row sets it. */
int arch_cpu_preempted(int cpu)
{
    return cpu >= 0 && cpu < FIBERS && preempted[cpu];
}

uint32_t kirq_save(void)
{
    return 0;
}

void kirq_restore(uint32_t flags)
{
    (void)flags;
}

/** Note the panic and stop the processor that met it for good: the test
 * never resumes it again. */
void k_panic(const char *message)
{
    panicked = message;
    for (;;) {
        fiber_yield();
    }
}

/* ---- the processors ---- */

/** Take `lock_a` as processor `host_cpu`, note the order, hold it for a
 * turn and give it back. */
static void take_a(void)
{
    int cpu = (int)host_cpu;

    spin_lock(&lock_a);
    order_a[taken_a++] = cpu;
    fiber_yield();
    spin_unlock(&lock_a);
}

/** `take_a` for `lock_b`. */
static void take_b(void)
{
    int cpu = (int)host_cpu;

    spin_lock(&lock_b);
    order_b[taken_b++] = cpu;
    fiber_yield();
    spin_unlock(&lock_b);
}

/** Take `lock_a` as processor `host_cpu` while `trading` is set, holding it
 * for a turn each time and taking it again at once after each release, as a
 * processor whose threads wake each other through a pipe takes the run
 * queues' lock. */
static void trade_a(void)
{
    while (trading) {
        spin_lock(&lock_a);
        trades++;
        fiber_yield();
        spin_unlock(&lock_a);
    }
}

/** Start processor `cpu`'s call `fn`, which runs until its first turn. */
static void start(int cpu, void (*fn)(void))
{
    host_cpu = (unsigned int)cpu;
    check(fiber_start(cpu, fn) == 0, "a waiter took a held lock");
    host_cpu = 0;
}

/** Resume processor `cpu` for one turn: 1 when its call returned. */
static int turn(int cpu)
{
    int done;

    host_cpu = (unsigned int)cpu;
    done = fiber_resume(cpu);
    host_cpu = 0;
    return done;
}

/** Resume the live processors of `cpus`, `n` of them, a turn each in the
 * order given, until all have returned; a hundred rounds of turns with one
 * left is a waiter that never takes its lock. */
static void run(const int *cpus, int n)
{
    int round, i, live = n;

    for (round = 0; live > 0 && round < 100; round++) {
        for (i = 0, live = 0; i < n; i++) {
            if (fiber_live(cpus[i]) && !turn(cpus[i])) {
                live++;
            }
        }
    }
    check(live == 0, "a waiter never took its lock");
    for (i = 0; i < n; i++) {
        if (fiber_live(cpus[i])) {
            fiber_drop(cpus[i]);
        }
    }
}

/** Begin a row: no order noted and no request left. */
static void row_begin(void)
{
    int i;

    taken_a = taken_b = 0;
    lock_a.locked = lock_b.locked = 0;
    for (i = 0; i < FIBERS; i++) {
        tlb_request[i] = 0;
        answered[i] = 0;
        call_fn[i] = NULL;
        preempted[i] = 0;
    }
    panicked = NULL;
    trading = 0;
    trades = 0;
}

/* ---- the rows ---- */

/**
 * Three processors wait for the lock processor 0 holds, coming as 1, 2 and
 * 3. Processor 0 gives it back and tries it at once: the try fails, since
 * the lock is the first waiter's. The waiters, resumed last first, take it
 * as 1, 2 and 3, and it ends free.
 */
static void row_order(void)
{
    static const int back[3] = {3, 2, 1};

    row_begin();
    spin_lock(&lock_a);
    start(1, take_a);
    start(2, take_a);
    start(3, take_a);
    spin_unlock(&lock_a);
    if (spin_trylock(&lock_a)) {
        check(0, "order: the releaser took the lock again ahead of its waiters");
        spin_unlock(&lock_a);
    }
    run(back, 3);
    check(taken_a == 3 && order_a[0] == 1 && order_a[1] == 2 && order_a[2] == 3,
          "order: the waiters took the lock out of the order they came in");
    check(lock_a.locked == 0, "order: the lock is not free at the end");
}

/**
 * Two processors wait for the lock processor 0 holds. Once processor 0
 * gives it back, a try by processor 5 fails while the first waiter has not
 * yet run, while it holds the lock, and once it gave the lock back to a
 * second waiter that has not yet run. With no waiter left, a try takes the
 * free lock.
 */
static void row_trylock(void)
{
    static const int both[2] = {1, 2};

    row_begin();
    spin_lock(&lock_a);
    start(1, take_a);
    start(2, take_a);
    spin_unlock(&lock_a);
    host_cpu = 5;
    if (spin_trylock(&lock_a)) {
        check(0, "trylock: a try took the lock from the waiter it was given to");
        spin_unlock(&lock_a);
    }
    host_cpu = 0;
    check(turn(1) == 0 && taken_a == 1 && order_a[0] == 1,
          "trylock: the first waiter did not take the lock");
    host_cpu = 5;
    check(!spin_trylock(&lock_a), "trylock: a try took a held lock");
    host_cpu = 0;
    check(turn(1) == 1, "trylock: the first waiter did not give the lock back");
    host_cpu = 5;
    if (spin_trylock(&lock_a)) {
        check(0, "trylock: a try took the lock ahead of the waiter queued for it");
        spin_unlock(&lock_a);
    }
    host_cpu = 0;
    run(both, 2);
    check(taken_a == 2 && order_a[1] == 2, "trylock: the second waiter did not take the lock");
    check(spin_trylock(&lock_a), "trylock: a try did not take the free lock");
    spin_unlock(&lock_a);
}

/**
 * Three processors wait for the lock processor 0 holds: the first by its
 * pending bit, the second as the queue's head, the third behind it, on its
 * own place. Processor 0, as a holder that drops a translation on every
 * processor, asks each for an answer and has it answered before it gives
 * the lock back; the waiters keep their places and take it as 1, 2 and 3.
 */
static void row_tlb(void)
{
    static const int back[3] = {3, 2, 1};
    int cpu;

    row_begin();
    spin_lock(&lock_a);
    start(1, take_a);
    start(2, take_a);
    start(3, take_a);
    for (cpu = 1; cpu <= 3; cpu++) {
        tlb_request[cpu] = 1;
    }
    for (cpu = 3; cpu >= 1; cpu--) {
        check(turn(cpu) == 0, "tlb: a waiter took a held lock");
        check(tlb_request[cpu] == 0 && answered[cpu] == 1,
              "tlb: a waiter did not answer while it waited");
    }
    check(taken_a == 0, "tlb: a waiter took the lock its holder still holds");
    spin_unlock(&lock_a);
    run(back, 3);
    check(taken_a == 3 && order_a[0] == 1 && order_a[1] == 2 && order_a[2] == 3,
          "tlb: a waiter that answered lost its place");
}

/**
 * Processor 0 holds `lock_a` and `lock_b`; processor 4 waits for `lock_b`,
 * and processors 1, 2 and 3 for `lock_a`. Processors 2 and 3, while they
 * wait, are asked to run a function that takes `lock_b`, a wait at the
 * next level of each: they queue for `lock_b` behind processor 4, in the
 * order they came, and keep their places in `lock_a`'s queue. `lock_b`
 * goes to 4, 2 and 3, then `lock_a` to 1, 2 and 3.
 */
static void row_nested(void)
{
    static const int all[4] = {4, 3, 2, 1};

    row_begin();
    spin_lock(&lock_a);
    spin_lock(&lock_b);
    start(4, take_b);
    start(1, take_a);
    start(2, take_a);
    start(3, take_a);
    call_fn[2] = take_b;
    call_fn[3] = take_b;
    check(turn(2) == 0 && call_fn[2] == NULL, "nested: processor 2 did not run its function");
    check(turn(3) == 0 && call_fn[3] == NULL, "nested: processor 3 did not run its function");
    check(taken_b == 0, "nested: a nested wait took a held lock");
    check(turn(4) == 0 && turn(3) == 0 && turn(2) == 0, "nested: a waiter took a held lock");
    spin_unlock(&lock_b);
    check(turn(3) == 0 && turn(2) == 0 && turn(4) == 0,
          "nested: a waiter returned with a lock held");
    check(taken_b == 1 && order_b[0] == 4, "nested: lock_b did not go to its first waiter");
    check(taken_a == 0, "nested: a waiter took lock_a while processor 0 holds it");
    spin_unlock(&lock_a);
    run(all, 4);
    check(taken_b == 3 && order_b[0] == 4 && order_b[1] == 2 && order_b[2] == 3,
          "nested: lock_b's nested waiters took it out of the order they came in");
    check(taken_a == 3 && order_a[0] == 1 && order_a[1] == 2 && order_a[2] == 3,
          "nested: lock_a's waiters lost their places to the nested waits");
    check(lock_a.locked == 0 && lock_b.locked == 0, "nested: a lock is not free at the end");
}

/** Take `lock_a` again from inside the wait for it. */
static void take_a_again(void)
{
    spin_lock(&lock_a);
    spin_unlock(&lock_a);
}

/**
 * Processor 7 waits for `lock_a`, and inside its wait is asked to run a
 * function that takes `lock_a` again: the queue would never reach that
 * wait, which is behind the outer one, so it stops with a panic. Processor
 * 7 is not resumed again. The test-and-set lock waited instead, which in
 * this model is the lock taken once the holder gives it back.
 */
static void row_same(void)
{
    row_begin();
    spin_lock(&lock_a);
    start(7, take_a);
    call_fn[7] = take_a_again;
    (void)turn(7);
    (void)turn(7);
    check(panicked != NULL, "same: a nested wait for the lock its own wait is for did not panic");
    fiber_drop(7);
    lock_a.locked = 0;
}

/**
 * Under a hypervisor waiters take the lock by test-and-set. Processors 1
 * and 2 wait for the lock processor 0 holds, coming in that order;
 * processor 1's turn never comes, as when the host preempted it, so
 * processor 2 takes the lock once processor 0 gives it back, then
 * processor 1 once 2 has. Each answers a TLB request while it waits.
 */
static void row_virt(void)
{
    static const int one[1] = {1};

    row_begin();
    q_virt = 1;
    spin_lock(&lock_a);
    start(1, take_a);
    start(2, take_a);
    tlb_request[1] = tlb_request[2] = 1;
    check(turn(2) == 0 && turn(1) == 0 && answered[1] == 1 && answered[2] == 1,
          "virt: a waiter did not answer while it waited");
    spin_unlock(&lock_a);
    check(turn(2) == 0 && taken_a == 1 && order_a[0] == 2,
          "virt: a waiter that runs did not take the lock ahead of one that does not");
    check(turn(2) == 1, "virt: the waiter did not give the lock back");
    run(one, 1);
    check(taken_a == 2 && order_a[1] == 1 && lock_a.locked == 0,
          "virt: the other waiter did not take the lock after it");
    q_virt = 0;
}

/**
 * Under a hypervisor, processor 1 takes `lock_a` and takes it again at once
 * after each release, and processor 3 waits for it, resumed only while 1
 * holds it, so that a bare test-and-set never lets 3 find it free. Return
 * the rounds of turns it took until 1 gave the lock back and left it to
 * 3's claim instead of taking it again, 0 when it never did. Both are left
 * in their waits, 3 with its claim standing and 1 leaving the free lock to
 * it.
 */
static unsigned int claim_by_3(void)
{
    unsigned int round, before;

    row_begin();
    q_virt = 1;
    trading = 1;
    start(1, trade_a);
    start(3, take_a);
    for (round = 1; round <= 4u * Q_CLAIM_AFTER; round++) {
        before = trades;
        (void)turn(1);
        if (trades == before) {
            return round;
        }
        (void)turn(3);
    }
    return 0;
}

/** End a row of the claim: stop the trade, run processors 1 and 3 to their
 * ends, and check that the lock ends free with no claim left in it. */
static void claim_end(const char *what)
{
    static const int both[2] = {3, 1};

    trading = 0;
    run(both, 2);
    check(lock_a.locked == 0, what);
    q_virt = 0;
}

/**
 * Processor 3, passed over by processor 1 for Q_CLAIM_AFTER turns, claims
 * the lock, and 1 leaves it free to the claim. A try by processor 5 fails
 * while the claim stands. At its next turn 3 takes the lock, and 1 waits for
 * it while 3 holds it.
 */
static void row_virt_claim(void)
{
    unsigned int rounds = claim_by_3(), before = trades;

    check(rounds > Q_CLAIM_AFTER,
          "virt claim: a waiter passed over by a processor that takes the lock again at once "
          "was not left the lock after its turns");
    host_cpu = 5;
    if (spin_trylock(&lock_a)) {
        check(0, "virt claim: a try took the free lock ahead of its claimant");
        spin_unlock(&lock_a);
    }
    host_cpu = 0;
    check(turn(3) == 0 && taken_a == 1 && order_a[0] == 3,
          "virt claim: the claimant did not take the free lock at its turn");
    check(turn(1) == 0 && trades == before,
          "virt claim: a waiter took the lock its claimant holds");
    claim_end("virt claim: the lock is not free at the end, or a claim was left in it");
}

/**
 * Processor 3 claims the lock and its turn never comes again, as when its
 * processor stops while the host does not say so. Processor 1 leaves the
 * free lock to the claim until it has done so Q_PASS_AFTER times, then takes
 * it with the claim left standing; 3, resumed at last, takes it after 1.
 */
static void row_virt_pass(void)
{
    unsigned int n, before;

    check(claim_by_3() > Q_CLAIM_AFTER, "virt pass: the waiter did not claim the lock");
    before = trades;
    for (n = 0; n < Q_PASS_AFTER + 2u && trades == before; n++) {
        (void)turn(1);
    }
    check(trades == before + 1 && n >= Q_PASS_AFTER / 2u,
          "virt pass: a waiter did not leave the free lock to a claim for long, or took it "
          "only at the end of its turns");
    check(taken_a == 0, "virt pass: the claimant took the lock without its turn");
    claim_end("virt pass: the claimant did not take the lock after the waiter that passed it");
    check(taken_a == 1 && order_a[0] == 3, "virt pass: the claimant never took the lock");
}

/**
 * Processor 3 claims the lock and the host preempts it. Processor 1 takes
 * the free lock at its next turn, with the claim left standing, and 3,
 * running again, takes it after 1.
 */
static void row_virt_preempted(void)
{
    unsigned int before;

    check(claim_by_3() > Q_CLAIM_AFTER, "virt preempted: the waiter did not claim the lock");
    preempted[3] = 1;
    before = trades;
    check(turn(1) == 0 && trades == before + 1,
          "virt preempted: a waiter left the free lock to a claimant the host preempted");
    preempted[3] = 0;
    claim_end("virt preempted: the lock is not free at the end, or a claim was left in it");
    check(taken_a == 1 && order_a[0] == 3, "virt preempted: the claimant never took the lock");
}

int main(void)
{
    q_virt = 0;
    row_order();
    row_trylock();
    row_tlb();
    row_nested();
    row_same();
    row_virt();
    row_virt_claim();
    row_virt_pass();
    row_virt_preempted();
    if (fails) {
        printf("spinlock_hosttest: %d failed\n", fails);
        return fails > 255 ? 255 : fails;
    }
    printf("spinlock_hosttest: ok\n");
    return 0;
}
