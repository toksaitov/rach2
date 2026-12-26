/**
 * Host test of proc/smp.c: the processors it interrupts to drop a page's
 * translation or give up an address space, to stop, and the start of the
 * others at boot.
 *
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/cred_first.c tests/host/compat/mutex_none.c
 * host-cflags: -DRACH2_HOST_CPU
 *
 * proc/smp.c is included whole and runs as processor 0, the caller; three
 * other processors are records of `cpu_table` that a row sets up. The
 * interprocessor interrupt is the test's: it counts the interrupts each
 * processor is sent and answers each request at once, as the processor's
 * `smp_service` would, so that the caller's wait ends.
 *
 * The rows: a processor that runs a thread of the directory is interrupted and
 * asked to drop the page; an idle processor that kept the directory loaded is
 * not interrupted and has it marked stale, which its next switch to a thread of
 * the directory answers by loading it again; a processor in another directory
 * is left alone; a drop of every translation is asked for with no lock held,
 * answered once for all who ask, and sent no second interrupt while an answer
 * is outstanding; and before the directory is freed, the idle processor that
 * kept it is interrupted and gives it up for the kernel's. A stop asks every
 * other processor and waits a second for one that does not stop, then sends it
 * an NMI, which the real `smp_stop_nmi` takes, run as that processor; each
 * processor that stops, by the interrupt's `smp_ipi` or by the NMI, runs
 * `k_panic_hook` before it marks itself stopped. A turn of a wait with
 * interrupts off (`smp_service`) takes a stop in a panic alone. A call
 * (`smp_call`) to the caller's own processor runs at once with interrupts off;
 * one to another processor runs in that processor's `smp_service`, whose slot
 * is cleared only after the function returns; and the wait for one ends when
 * the processor goes offline. A wait that spins `RELAX_BOUND` turns of
 * `arch_relax` has lost the test that ends it: the model fails the run and ends
 * the wait, instead of stalling the suite. At boot the wait for a started
 * processor ends at `CPU_ONLINE_WAIT_US`, and a processor that comes after it
 * stops, neither online nor counted.
 *
 * Returns 0 when every row passes, 1 otherwise.
 */

#include "proc/smp.c"
#include "compat/waketime_none.h"

#include <setjmp.h>
#include <string.h>

extern int printf(const char *format, ...);
extern void *calloc(unsigned long count, unsigned long size);
extern void *malloc(unsigned long size);
extern void free(void *ptr);

static int fails;

/** Count a failure and print `row` when `ok` is 0. */
static void check(int ok, const char *row)
{
    if (!ok) {
        printf("smp-hosttest: fail: %s\n", row);
        fails++;
    }
}

/* ---- what smp.c reaches outside itself ---- */

struct percpu cpu_table[NR_CPUS];
process_t *proc_idle;
page_dir_t *_kernel_dir;

/* The interrupts each processor was sent, the page of its last TLB
 * request, whether it takes a stop it is asked for, whether it goes offline
 * at the next interrupt instead of answering it, and the microseconds
 * waited. */
static int ipis[NR_CPUS];
static uintptr_t ipi_page[NR_CPUS];
static int takes_stop[NR_CPUS];
static int goes_offline[NR_CPUS];
static unsigned long waited_us;

/* The turns a wait may spin since the last interrupt sent before the model
 * ends it. Every request the model is sent is answered, or its processor
 * gone offline, before the sender's wait first looks, so a wait that spins
 * at all has lost the test that ends it. */
#define RELAX_BOUND 1000
static int relax_turns;

/* Whether the model's interrupts are off, which `kirq_save` and
 * `spin_lock_irqsave` set and their restores put back. */
static uint32_t irqs_off;

/** The host model runs no code a barrier must serialize. */
void arch_sync_core(void)
{}

/* The processor the code runs as, which `arch_cpu_id` gives. */
unsigned int host_cpu;

/* The NMIs sent to each processor, whether it takes one, and, for each
 * processor, how many times `k_panic_hook` ran there and whether it was
 * already marked stopped when it last did. */
static int nmis[NR_CPUS];
static int takes_nmi[NR_CPUS];
static int hooked[NR_CPUS];
static int hooked_late[NR_CPUS];

/** The virtualization cleanup, as vmx.c's: count it on this processor. */
static void hook(void)
{
    hooked[host_cpu]++;
    hooked_late[host_cpu] = cpu_table[host_cpu].stopped;
}

void (*k_panic_hook)(void) = hook;

/* Where a processor that stops goes on the host: back to the row. */
static jmp_buf stopped;

/** Jump back to the row, as the processor that stops. */
void arch_stop(void)
{
    longjmp(stopped, 1);
}

/** Run `fn` as processor `cpu`, returning when it returns or stops. */
static void run_as(int cpu, int (*fn)(void))
{
    unsigned int was = host_cpu;

    host_cpu = (unsigned int)cpu;
    if (setjmp(stopped) == 0) {
        (void)fn();
    }
    host_cpu = was;
}

/** `smp_service`, for `run_as`. */
static int service(void)
{
    smp_service();
    return 0;
}

/** `smp_ipi`, for `run_as`. */
static int interrupt(void)
{
    smp_ipi();
    return 0;
}

static int panicking; /* a processor has begun a panic (`row_stop_in_wait`) */

/** Whether a processor has begun a panic. */
int k_panicking(void)
{
    return panicking;
}

/** No device message is pending in this stop model. */
void isr_cpu_offline(void)
{}

/** Nothing: no row reads the counts of a processor's calls. */
void callstat_cpu_init(int cpu)
{
    (void)cpu;
}

/** Stop the model's local performance counter. */
void platform_pmu_disable(void)
{}

/** No TSC is watched in this model (`smp_ipi`). */
void vclock_watch_cpu(void)
{}

/** Count an NMI sent to `cpu` and, when `takes_nmi` says it takes one, run
 * the real stop handler there; one that does not stays stuck. */
void platform_cpu_nmi(int cpu)
{
    nmis[cpu]++;
    if (takes_nmi[cpu]) {
        run_as(cpu, smp_stop_nmi);
    }
}

static int ipi_locked;     /* `ipi_lock` was held as an interrupt was sent */
static int late_ipi;       /* a processor whose interrupt is still to come, or 0 */
static int loads[NR_CPUS]; /* the loads of its space, each a drop of all translations */
/* The processor that asks for a drop during the next load, or 0, and the
 * interrupts it has to send. */
static int asks_in_load;
static uint64_t asked_send;

/** Count an interrupt sent to `cpu` and answer its requests at once: a
 * stop, when `takes_stop` says so, a function to run and a drop of every
 * translation, by the real `smp_ipi` run there; a page to drop, and a
 * directory to give up for the kernel's, as `smp_service` would. When
 * `goes_offline` says so, the processor goes offline instead and answers
 * nothing. */
void platform_cpu_ipi(int cpu)
{
    struct percpu *c = &cpu_table[cpu];

    ipis[cpu]++;
    relax_turns = 0;
    ipi_locked |= ipi_lock.locked != 0;
    if (goes_offline[cpu]) {
        c->online = 0;
        return;
    }
    if ((c->stop_request && takes_stop[cpu]) || c->call_fn || c->tlb_asked != c->tlb_done) {
        run_as(cpu, interrupt);
        return;
    }
    if (c->tlb_request) {
        ipi_page[cpu] = c->tlb_page;
        c->tlb_request = 0;
    }
    if (c->space_drop) {
        if (c->space == c->space_drop) {
            c->space = _kernel_dir;
        }
        c->space_drop = NULL;
    }
}

/** Interrupt each processor of the set as `platform_cpu_ipi` does one. */
void platform_cpu_ipi_many(uint64_t cpus)
{
    int c;

    for (c = 0; cpus != 0; c++, cpus >>= 1) {
        if (cpus & 1u) {
            platform_cpu_ipi(c);
        }
    }
}

/** The host model has no watchdog. */
void watchdog_wait(void)
{}

/* The processors the platform has, and the entry of the one the late row
 * starts, which reaches its first C only after the boot's wait. */
static int cpu_count = 1;
static void (*late_entry)(int cpu);

/** `cpu_count`, whatever `limit`. */
int platform_cpu_count(int limit)
{
    (void)limit;
    return cpu_count;
}

/** Nothing: the test maps no temporary slot. */
void paging_temp_split(unsigned int cpus)
{
    (void)cpus;
}

/** Keep `entry` in `late_entry` for the row to call after the wait; 0. */
int platform_cpu_start(int cpu, uintptr_t stack_top, void (*entry)(int cpu))
{
    (void)cpu;
    (void)stack_top;
    late_entry = entry;
    return 0;
}

/** The host's calloc. */
void *kzalloc(size_t size)
{
    return calloc(1, size);
}

/** The host's free. */
void kfree(void *p)
{
    free(p);
}

/* The idle tasks' stacks, which the kernel keeps for good and records only
 * by their tops, one past the end; kept here so that the test can give them
 * back at its end and LeakSanitizer does not take them for lost. */
static void *guarded[NR_CPUS * 2];
static int nguarded;

/** `count` zeroed pages from the host heap, kept in `guarded`. */
void *kalloc_guarded(uint32_t count)
{
    void *p = calloc(count, PAGE_SIZE);

    if (p && nguarded < (int)(sizeof(guarded) / sizeof(guarded[0]))) {
        guarded[nguarded++] = p;
    }
    return p;
}

/** 0: the command line has no values. */
int kcmdline_option(const char *key, int *out)
{
    (void)key;
    (void)out;
    return 0;
}

/** Nothing: no idle task runs. */
void setup_process_stack(process_t *proc, void (*entry_point)(void))
{
    (void)proc;
    (void)entry_point;
}

/** Nothing: no row reads a processor's accounted time. */
void sched_account_start(void)
{}

/** Nothing: no row places a wake. */
void sched_cache_join(uint64_t shared, uint64_t core)
{
    (void)shared;
    (void)core;
}

/** The processor alone: no row reads the cache's sharing. */
uint64_t cpuinfo_llc_shared(int cpu)
{
    return (uint64_t)1 << cpu;
}

/** The processor alone: no row reads the topology. */
uint64_t cpuinfo_siblings(int cpu, int level)
{
    (void)level;
    return (uint64_t)1 << cpu;
}

/** Nothing: no idle task runs. */
void sched_idle_loop(void)
{}

/** Add `usec` to the time waited, without waiting. */
void k_udelay(uint32_t usec)
{
    waited_us += usec;
}

/** Zero: no hypervisor here flushes a preempted processor's TLB. */
int arch_cpu_tlb_deferred(int cpu)
{
    (void)cpu;
    return 0;
}

/** Nothing: no row reads the log. */
void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)level;
    (void)subsystem;
    (void)format;
}

/** Print `str` and count a failure. */
void k_panic(const char *str)
{
    printf("smp-hosttest: panic: %s\n", str);
    fails++;
}

/** 0: the directories have no physical address. */
uintptr_t get_page_dir_phys(page_dir_t *dir)
{
    (void)dir;
    return 0;
}

/** Exchange `*p` and `value` on the host's one thread; the old value. */
unsigned int arch_atomic_xchg(volatile unsigned int *p, unsigned int value)
{
    unsigned int old = *p;

    *p = value;
    return old;
}

/**
 * Count a turn of a wait for another processor and, past `RELAX_BOUND`
 * turns, count a failure and end the wait: every processor but the one
 * running is marked offline and its requests cleared, so that a wait that
 * lost its test of `online`, or whose processor never clears its slot,
 * fails the row instead of stalling the suite, which sets no time limit.
 * Linux's CSD lock debugging reports a call whose wait passes its bound in
 * the same way (`csd_lock_wait_toolong`, kernel/smp.c:229-312, 318-331).
 * Before that, the interrupt that `late_ipi` holds back arrives.
 */
void arch_relax(void)
{
    int c = late_ipi;

    if (c != 0) {
        late_ipi = 0;
        platform_cpu_ipi(c);
    }
    if (++relax_turns <= RELAX_BOUND) {
        return;
    }
    check(0, "a wait for another processor ends without the model's bound");
    for (c = 0; c < NR_CPUS; c++) {
        if ((unsigned int)c != host_cpu) {
            cpu_table[c].online = 0;
            cpu_table[c].call_fn = NULL;
            cpu_table[c].tlb_request = 0;
            cpu_table[c].tlb_done = cpu_table[c].tlb_asked;
            cpu_table[c].barrier_request = 0;
            cpu_table[c].space_drop = NULL;
        }
    }
    relax_turns = 0;
}

/** Compare and exchange `*p` on the host's one thread; the old value. */
unsigned int arch_atomic_cmpxchg(volatile unsigned int *p, unsigned int old, unsigned int value)
{
    unsigned int was = *p;

    if (was == old) {
        *p = value;
    }
    return was;
}

/** 0: the host has no translation root. */
uintptr_t arch_space_root(void)
{
    return 0;
}

/** Count the load, which drops every translation of the processor that runs,
 * and have processor `asks_in_load` ask it for another meanwhile, once. */
void arch_space_load(uintptr_t root)
{
    unsigned int was = host_cpu;
    int asker = asks_in_load;

    (void)root;
    loads[host_cpu]++;
    if (asker != 0) {
        asks_in_load = 0;
        host_cpu = (unsigned int)asker;
        (void)tlb_ask((int)was, &asked_send);
        host_cpu = was;
    }
}

/** Nothing: the host has no TLB. */
void arch_tlb_flush_page(uintptr_t va)
{
    (void)va;
}

/* The global tick a started processor's accounting begins from. */
volatile uint64_t kernel_ticks;

/** Turn the model's interrupts off; whether they were. */
uint32_t kirq_save(void)
{
    uint32_t was = irqs_off;

    irqs_off = 1;
    return was;
}

/** Put the model's interrupts back as `flags` says. */
void kirq_restore(uint32_t flags)
{
    irqs_off = flags;
}

/* ---- the rows ---- */

/* Three directories, which smp.c only compares, so any distinct addresses
 * serve. */
static long dirs[3];
#define KERNEL_DIR ((page_dir_t *)&dirs[0])
#define DIR_A      ((page_dir_t *)&dirs[1])
#define DIR_B      ((page_dir_t *)&dirs[2])

static process_t self, idle2, user_a, user_b;

/** Put processor `c` online in `dir`, running `p`. */
static void place(int c, page_dir_t *dir, process_t *p)
{
    cpu_table[c].online = 1;
    cpu_table[c].space = dir;
    cpu_table[c].current = p;
    cpu_table[c].space_stale = 0;
    ipis[c] = 0;
    ipi_page[c] = 0;
}

/** Put the four processors as `main` does, with no request made and nothing
 * counted. */
static void place_all(void)
{
    place(0, DIR_A, &self);
    place(1, DIR_A, &user_a);
    place(2, DIR_A, &idle2);
    place(3, DIR_B, &user_b);
    k_memset(loads, 0, sizeof(loads));
    ipi_locked = 0;
}

/** A drop of every translation, by its two counts at each processor. */
static void row_spaces(void)
{
    const struct page_dir *both[2];
    uint32_t shot, sent;

    both[0] = DIR_A;
    both[1] = DIR_B;
    place_all();
    shot = smp_tlb_count(0);
    sent = smp_tlb_count(1);
    irqs_off = 0;
    smp_tlb_shootdown_spaces(both, 2);
    check(ipis[1] == 1 && ipis[3] == 1 && loads[1] == 1 && loads[3] == 1 && !irqs_off,
          "each processor that runs one of a batch's spaces drops every translation");
    check(ipis[2] == 0 && cpu_table[2].space_stale && ipis[0] == 0 && loads[0] == 0,
          "an idle one is marked, and the caller asks itself nothing");
    check(!ipi_locked && smp_tlb_count(0) == shot + 1u && smp_tlb_count(1) == sent + 2u,
          "no lock is held meanwhile, and one shootdown counted with two interrupts");
    smp_tlb_shootdown(DIR_B, CPU_TLB_ALL, 0);
    check(ipis[3] == 2 && ipis[1] == 1 && !ipi_locked, "nor for all the pages of one space");
    smp_tlb_shootdown_spaces(both, -1);
    check(ipis[1] == 2 && ipis[2] == 1 && ipis[3] == 3 && loads[2] == 1,
          "with every space each processor online is asked, an idle one too");

    place_all();
    asked_send = 0;
    asks_in_load = 3;
    smp_tlb_shootdown_spaces(both, 1);
    check(ipis[1] == 1 && asked_send == 0 && loads[1] == 2 &&
              cpu_table[1].tlb_done == cpu_table[1].tlb_asked,
          "one asked during a drop sends no interrupt and is answered by a second drop");

    place_all();
    (void)tlb_ask(1, &asked_send);
    check(asked_send == (uint64_t)1 << 1, "one that finds nothing outstanding sends one");
    late_ipi = 1;
    smp_tlb_shootdown_spaces(both, 1);
    check(ipis[1] == 1 && loads[1] == 1 && cpu_table[1].tlb_done == cpu_table[1].tlb_asked,
          "and who asks before that arrives waits for it, with one drop for the two");

    place_all();
    cpu_table[1].tlb_asked = cpu_table[1].tlb_done = ~0u;
    (void)tlb_ask(1, &asked_send);
    late_ipi = 1;
    smp_tlb_shootdown_spaces(both, 1);
    check(ipis[1] == 1 && loads[1] == 1 && cpu_table[1].tlb_done == 1, "also as the counts wrap");
    goes_offline[1] = 1;
    smp_tlb_shootdown_spaces(both, 1);
    check(ipis[1] == 2 && loads[1] == 1 && !irqs_off,
          "the wait for a processor that goes offline ends");
    goes_offline[1] = 0;
    cpu_table[1].tlb_asked = cpu_table[1].tlb_done;
}

/**
 * A stop asks every other processor: processor 1 takes the interrupt, 2
 * does not and takes the NMI, and 3 takes neither. Each that stops runs
 * the virtualization cleanup before it is marked stopped.
 */
static void row_stop(void)
{
    takes_stop[1] = 1;
    takes_nmi[2] = 1;
    waited_us = 0;
    smp_stop_others();
    check(cpu_table[1].stop_request && cpu_table[2].stop_request && cpu_table[3].stop_request &&
              !cpu_table[0].stop_request,
          "a stop asks every other processor");
    check(waited_us == 1010000ul,
          "and waits a second for those that do not take it and 10 ms after their NMIs");
    check(nmis[2] == 1 && nmis[3] == 1 && nmis[1] == 0 && nmis[0] == 0,
          "an NMI goes to each processor that did not take the stop, and to no other");
    check(cpu_table[1].stopped && cpu_table[2].stopped && !cpu_table[3].stopped,
          "the interrupt stops one processor, the NMI another, and a third takes neither");
    check(hooked[1] == 1 && hooked[2] == 1 && !hooked_late[1] && !hooked_late[2],
          "each leaves VMX operation before it is marked stopped");
    check(hooked[0] == 0 && hooked[3] == 0,
          "and neither the caller nor the stuck processor runs the hook");
}

/**
 * A processor asked to stop while it waits with interrupts off, as for a
 * spinlock while it holds another, goes on waiting, and stops at a turn of
 * the wait only once a processor has begun a panic. Processor 3, which
 * `row_stop` left running with its stop asked, is the one that waits.
 */
static void row_stop_in_wait(void)
{
    struct percpu *c = &cpu_table[3];

    run_as(3, service);
    check(c->stop_request && !c->stopped && hooked[3] == 0,
          "a turn of a wait with interrupts off does not take a power off's stop");
    panicking = 1;
    run_as(3, service);
    panicking = 0;
    check(c->stopped && hooked[3] == 1 && !hooked_late[3], "and takes a panic's");
}

/* What the last function `smp_call` ran saw: the processor, its argument,
 * whether interrupts were off and whether its slot still named it, and
 * how many times it ran. */
static struct {
    unsigned int cpu;
    void *arg;
    uint32_t irqs_off;
    int slot_set;
    int runs;
} called;

/** The function the call rows run: record what it sees in `called`. */
static void record_call(void *arg)
{
    called.cpu = host_cpu;
    called.arg = arg;
    called.irqs_off = irqs_off;
    called.slot_set = cpu_table[host_cpu].call_fn == record_call;
    called.runs++;
}

/**
 * `smp_call`: on the caller's own processor the function runs at once with
 * interrupts off, and they come back on after; on another processor it
 * runs in that processor's `smp_service`, whose slot still names it while
 * it runs and is clear once the wait ends; and the wait ends, with the
 * function not run, when the processor goes offline instead of answering.
 */
static void row_call(void)
{
    int arg;

    k_memset(&called, 0, sizeof(called));
    irqs_off = 0;
    smp_call(0, record_call, &arg);
    check(called.runs == 1 && called.cpu == 0 && called.arg == &arg && called.irqs_off,
          "a call to the caller's own processor runs there at once with interrupts off");
    check(!irqs_off && ipis[0] == 0,
          "and interrupts come back on after it, with no interrupt sent");

    k_memset(&called, 0, sizeof(called));
    cpu_table[2].online = 1;
    ipis[2] = 0;
    smp_call(2, record_call, &arg);
    check(called.runs == 1 && called.cpu == 2 && called.arg == &arg && called.slot_set &&
              ipis[2] == 1,
          "a call to another processor runs in its smp_service, its slot set until it returns");
    check(cpu_table[2].call_fn == NULL && !irqs_off && !ipi_lock.locked,
          "and the slot is clear when the wait ends, interrupts on and the lock let go");

    k_memset(&called, 0, sizeof(called));
    cpu_table[3].online = 1;
    goes_offline[3] = 1;
    ipis[3] = 0;
    smp_call(3, record_call, &arg);
    check(called.runs == 0 && ipis[3] == 1 && !irqs_off && !ipi_lock.locked,
          "the wait for a processor that goes offline ends, the function not run there");
    goes_offline[3] = 0;
    cpu_table[3].call_fn = NULL;
    cpu_table[2].online = 0;
}

/** Take `lock` with interrupts off: one thread, so nothing waits. */
uint32_t spin_lock_irqsave(struct spinlock *lock)
{
    lock->locked = 1;
    return kirq_save();
}

/** Give `lock` back and put interrupts back as `flags` says. */
void spin_unlock_irqrestore(struct spinlock *lock, uint32_t flags)
{
    lock->locked = 0;
    kirq_restore(flags);
}

/** Run every row; 0 when each passes, 1 otherwise. */
int main(void)
{
    _kernel_dir = KERNEL_DIR;
    user_a.space_root = 0x1000;
    user_a.page_dir = DIR_A;
    user_b.space_root = 0x2000;
    user_b.page_dir = DIR_B;
    self.space_root = 0x1000;
    self.page_dir = DIR_A;
    cpus_online = 4;
    place(0, DIR_A, &self);
    place(1, DIR_A, &user_a);
    place(2, DIR_A, &idle2);
    place(3, DIR_B, &user_b);

    smp_tlb_shootdown(DIR_A, 0x400000u, 0x401000u);
    check(ipis[1] == 1 && ipi_page[1] == 0x400000u && !cpu_table[1].space_stale,
          "a processor that runs a thread of the directory is interrupted to drop the page");
    check(ipis[2] == 0 && cpu_table[2].space_stale,
          "an idle processor that kept the directory is not interrupted and has it marked stale");
    check(ipis[3] == 0 && !cpu_table[3].space_stale,
          "a processor in another directory is left alone");
    check(ipis[0] == 0, "the caller does not interrupt itself");

    place(1, DIR_B, &user_b);
    smp_space_release(DIR_A);
    check(
        ipis[2] == 1 && cpu_table[2].space == KERNEL_DIR,
        "before a directory is freed, an idle processor that kept it gives it up for the kernel's");
    check(ipis[1] == 0 && ipis[3] == 0 && cpu_table[1].space == DIR_B,
          "a release leaves processors in other directories alone");

    row_spaces();
    place_all();

    row_stop();
    row_stop_in_wait();

    k_memset(cpu_table, 0, sizeof(cpu_table));
    cpus_online = 1;
    cpu_count = 2;
    waited_us = 0;
    smp_start();
    check(waited_us == CPU_ONLINE_WAIT_US && cpus_online == 1 && late_entry,
          "the boot waits for a started processor and counts none that did not come");
    if (late_entry && setjmp(stopped) == 0) {
        late_entry(1);
    }
    check(!cpu_table[1].online && cpu_table[1].admit == CPU_REFUSED && cpus_online == 1,
          "and one that comes after the wait stops, neither online nor counted");
    row_call();

    while (nguarded > 0) {
        free(guarded[--nguarded]);
    }
    if (fails) {
        printf("smp-hosttest: result: fail: %d rows\n", fails);
        return 1;
    }
    printf("smp-hosttest: result: pass\n");
    return 0;
}
