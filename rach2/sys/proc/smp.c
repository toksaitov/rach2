/*
 * smp.c: the requests one processor leaves another, and the start of the
 * processors past the first, as smp.h describes them.
 */

#include "smp.h"

#include "callstat.h"
#include "process.h"
#include "sched.h"
#include "../cmdline.h"
#include "../fs/cpuinfo.h"
#include "../klog.h"
#include "../panic.h"
#include "../platform.h"
#include "../rtc.h"
#include "../irq.h"
#include "../lib/kirq.h"
#include "../lib/spinlock.h"
#include "../timer.h"
#include "../udelay.h"
#include "../vdso.h"
#include "../watchdog.h"
#include "../lib/kstring.h"
#include "../mm/kheap.h"
#include "../mm/paging.h"
#include "../mm/pressure.h"

/* One sender of requests at a time: a drop of some translations, a barrier,
 * a page directory to give up or a function to run. Each processor has one slot
 * of each kind, which a sender fills and waits for, so a second sender would
 * overwrite the first's request. A processor that waits for the lock
 * answers its own requests (`spin_lock`), so two senders do not wait on each
 * other. A drop of every user translation is counted instead, and takes no lock
 * (`smp_tlb_shootdown_spaces`). */
static struct spinlock ipi_lock = SPINLOCK_INIT_NAMED("ipi_lock");

/* The processors online, the boot processor counted (`smp_cpu_count`). */
static int cpus_online = 1;

/* 1 once the started processors may take interrupts and work
 * (`smp_let_go`). */
static volatile unsigned int cpus_let_go;

/* The shootdowns that reached another processor, the interrupts they sent,
 * and the processors they left to the hypervisor's flush (`smp_tlb_count`),
 * by the processor that sent them, which writes its own alone, with interrupts
 * off. */
static uint32_t tlb_counts[NR_CPUS][3];

/* The interrupts each processor sent, by kind (`smp_ipi_count`), each
 * written by its own processor alone. */
static uint32_t ipi_counts[NR_CPUS][SMP_IPI_KINDS];

static const char *const ipi_names[SMP_IPI_KINDS] = {"kick",  "tlb",  "kernel_tlb", "barrier",
                                                     "space", "call", "stop"};

/** Send processor `cpu` the interprocessor interrupt, counted under `kind`
 * on this processor. */
static void ipi_send(int cpu, int kind)
{
    ipi_counts[arch_cpu_id()][kind]++;
    platform_cpu_ipi(cpu);
}

/** Send each processor of the set `cpus` the interprocessor interrupt,
 * counted under `kind` once for each, in as few messages as the platform
 * allows (`platform_cpu_ipi_many`). */
static void ipi_send_many(uint64_t cpus, int kind)
{
    uint64_t left = cpus;

    if (cpus == 0) {
        return;
    }
    for (; left != 0; left &= left - 1u) {
        ipi_counts[arch_cpu_id()][kind]++;
    }
    platform_cpu_ipi_many(cpus);
}

uint32_t smp_ipi_count(int cpu, int kind)
{
    if (cpu < 0 || cpu >= NR_CPUS || kind < 0 || kind >= SMP_IPI_KINDS) {
        return 0;
    }
    return ipi_counts[cpu][kind];
}

const char *smp_ipi_name(int kind)
{
    return kind >= 0 && kind < SMP_IPI_KINDS ? ipi_names[kind] : "?";
}

int smp_cpu_count(void)
{
    return cpus_online;
}

int smp_serialized(void)
{
    if (k_panicking()) {
        return 1;
    }
    return !this_cpu()->in_nmi && cpus_online < 2;
}

/**
 * Stop this processor for good: leave VMX or SVM operation first
 * (`k_panic_hook`), stop the watchdog's counter, then mark it stopped,
 * which is what `smp_stop_others` waits for, and halt. Linux's
 * `smp_stop_nmi_callback` and `sysvec_reboot` call
 * `cpu_emergency_disable_virtualization` before `stop_this_cpu` in the same
 * order (arch/x86/kernel/smp.c:121-141), since a processor left in VMX
 * operation blocks INIT, and the restart that follows the stop may need it
 * (arch/x86/kernel/reboot.c:556-599). `stop_this_cpu` masks the counter's
 * APIC entry (`disable_local_APIC`, arch/x86/kernel/process.c:822), since
 * its NMI would wake the halt and the stopped processor, taking no ticks,
 * would be reported as a hard lockup.
 */
static void smp_stop_here(struct percpu *cpu)
{
    if (k_panic_hook) {
        k_panic_hook();
    }
    platform_pmu_disable();
    isr_cpu_offline();
    cpu->online = 0;
    cpu->stopped = 1;
    arch_stop();
}

/** Drop every user translation on this processor, whose record is `cpu`, once
 * for all who have asked for it (`tlb_ask`). The count is read before the load
 * of the space, which serializes, so that what an asker changed before it
 * counted is seen after it; and it is read again after a full barrier, since an
 * asker that found an answer outstanding has sent no interrupt. */
static void tlb_answer(struct percpu *cpu)
{
    unsigned int asked;

    while ((asked = cpu->tlb_asked) != cpu->tlb_done) {
        arch_space_load(arch_space_root());
        cpu->tlb_done = asked;
        sched_mb();
    }
}

/**
 * A stop is final, and only a panic's is taken here: this may be the wait for
 * a spinlock by a processor that holds another, or has its place in the
 * lock's queue, and the panic alone goes on past a lock that is never let go.
 * A power off's waits for the interrupt (`smp_ipi`). A TLB request is
 * answered by dropping the page's translation, or all of them, and then
 * clearing the word, which is what the sender waits for; the processor does
 * not go on with a translation it was asked to drop, since the sender frees
 * the page once it sees the word clear. A barrier request is answered by the
 * locked exchange that clears it, a full barrier, after a serializing
 * instruction when it asks for one. A function to run is answered by clearing
 * it after a full barrier, so the sender sees all the function wrote once it
 * sees the slot clear.
 * A turn of a wait with interrupts off is also the watchdog's
 * (`watchdog_wait`).
 */
void smp_service(void)
{
    struct percpu *cpu = this_cpu();

    watchdog_wait();

    if (cpu->stop_request && k_panicking()) {
        smp_stop_here(cpu);
    }
    if (cpu->tlb_request) {
        uintptr_t va = cpu->tlb_page;

        if (va == CPU_TLB_ALL) {
            arch_space_load(arch_space_root());
        } else {
            for (; va < cpu->tlb_end; va += PAGE_SIZE) {
                arch_tlb_flush_page(va);
            }
        }
        cpu->tlb_request = 0;
    }
    tlb_answer(cpu);
    if (cpu->barrier_request) {
        if (cpu->barrier_request == SMP_BARRIER_SYNC) {
            arch_sync_core();
        }
        (void)arch_atomic_xchg(&cpu->barrier_request, 0);
    }
    if (cpu->space_drop) {
        if (cpu->space == cpu->space_drop) {
            cpu->space = _kernel_dir;
            arch_space_load(get_page_dir_phys(_kernel_dir));
        }
        cpu->space_drop = NULL;
    }
    if (cpu->call_fn) {
        cpu->call_fn(cpu->call_arg);
        sched_mb();
        cpu->call_fn = NULL;
    }
}

/** A stop is taken here, as Linux's `sysvec_reboot` takes it: what the
 * interrupt came into had interrupts on, and so holds no spinlock that the
 * processor which goes on would wait for. */
void smp_ipi(void)
{
    struct percpu *cpu = this_cpu();

    if (cpu->stop_request) {
        smp_stop_here(cpu);
    }
    smp_service();
    vclock_watch_cpu();
}

void smp_kick(int cpu)
{
    if (cpu != (int)arch_cpu_id() && cpu_table[cpu].online &&
        arch_atomic_cmpxchg(&cpu_table[cpu].idle_poll, CPU_POLL_ON, CPU_POLL_KICKED) !=
            CPU_POLL_ON) {
        ipi_send(cpu, SMP_IPI_KICK);
    }
}

void smp_kick_many(uint64_t cpus)
{
    uint64_t send = 0;
    int c;

    for (c = 0; cpus != 0; c++, cpus >>= 1) {
        if ((cpus & 1u) && c != (int)arch_cpu_id() && cpu_table[c].online &&
            arch_atomic_cmpxchg(&cpu_table[c].idle_poll, CPU_POLL_ON, CPU_POLL_KICKED) !=
                CPU_POLL_ON) {
            send |= (uint64_t)1 << c;
        }
    }
    ipi_send_many(send, SMP_IPI_KICK);
}

/** Leave processor `c` a request to drop the translations of [`start`,
 * `end`), or every one for CPU_TLB_ALL, for an interrupt the caller sends;
 * `ipi_lock` is held. */
static void tlb_request(int c, uintptr_t start, uintptr_t end)
{
    struct percpu *other = &cpu_table[c];

    other->tlb_page = start;
    other->tlb_end = end;
    other->tlb_request = 1;
}

/** Wait until every processor sent a TLB request has answered it,
 * answering this one's own meanwhile; `ipi_lock` is held. */
static void tlb_wait(void)
{
    int c;

    for (c = 0; c < NR_CPUS; c++) {
        while (cpu_table[c].tlb_request && cpu_table[c].online) {
            smp_service();
            arch_relax();
        }
    }
}

/**
 * Whether processor `c` has to be asked to drop translations of the `n` spaces
 * of `dirs`, or with `n` -1 of whatever it runs: 1 when it has, 0 when it runs
 * none of them, is this one or not online, or was marked to load its space
 * again, and -1 when the hypervisor flushes its TLB. The caller has passed a
 * full barrier since it changed the entries, which orders the changes before
 * the reads of the processor's `space` and `current` here: a processor that
 * loads a space after the read does so with a write of CR3, which serializes,
 * and its walks see the new entries.
 *
 * A processor whose thread has no address space, an idle task or a kernel
 * thread that kept the space loaded, is not interrupted: it is marked to
 * load the space again at its next switch to one of its threads
 * (`space_stale`), as Linux skips a processor in lazy TLB mode. The switch
 * may come meanwhile, so the mark is a handshake: the mark, a full
 * barrier, and a second read of that processor's `current`, against the
 * switch's store of `current`, its full barrier (the exchange in `schedule`,
 * since letting the run queues' lock go is a plain store and orders nothing
 * here), and its read of the mark (`switch_space`, context.c). Either the
 * switch sees the mark and loads the space again, or the second read sees
 * the new thread and the processor is interrupted. This spares an idle
 * processor a wake for each page that `fork` or `munmap` changes in a
 * process that last ran there.
 *
 * A processor the hypervisor has preempted is not interrupted either when
 * the hypervisor takes a mark to flush its TLB before it runs again
 * (`arch_cpu_tlb_deferred`), as Linux's kvm_flush_tlb_multi leaves such a
 * vCPU out of the flush (arch/x86/kernel/kvm.c): the interrupt would wait
 * for the host to run that processor, and its flush would come no sooner.
 *
 * The record of the processor's current thread is read with interrupts off,
 * a read section of RCU, so it stays until the caller lets them on.
 */
static int tlb_reaches(int c, const struct page_dir *const *dirs, int n)
{
    struct percpu *other = &cpu_table[c];
    int d;

    if (c == (int)arch_cpu_id() || !other->online) {
        return 0;
    }
    for (d = 0; d < n && other->space != dirs[d]; d++) {
    }
    if (n > 0 && d == n) {
        return 0;
    }
    if (n > 0 && other->current->space_root == 0) {
        other->space_stale = 1;
        sched_mb();
        if (other->current->space_root == 0) {
            return 0;
        }
    }
    return arch_cpu_tlb_deferred(c) ? -1 : 1;
}

/** Count a shootdown that asked `sent` processors and left `deferred` to the
 * hypervisor, if it reached any. With interrupts off. */
static void tlb_count(int sent, int deferred)
{
    uint32_t *counts = tlb_counts[arch_cpu_id()];

    if (sent + deferred > 0) {
        counts[0]++;
        counts[1] += (uint32_t)sent;
        counts[2] += (uint32_t)deferred;
    }
}

/**
 * A processor that runs the space of `dir` is in user mode, in the kernel with
 * interrupts on, or spinning with them off and answering requests: each
 * answers. While this one waits it answers its own requests. The exchange that
 * takes `ipi_lock` is the full barrier `tlb_reaches` wants.
 */
void smp_tlb_shootdown(const struct page_dir *dir, uintptr_t start, uintptr_t end)
{
    uint32_t flags;
    uint64_t send = 0;
    int c, r, sent = 0, deferred = 0;

    if (start == CPU_TLB_ALL) {
        smp_tlb_shootdown_spaces(&dir, 1);
        return;
    }
    if (cpus_online < 2) {
        return;
    }
    flags = spin_lock_irqsave(&ipi_lock);
    for (c = 0; c < NR_CPUS; c++) {
        r = tlb_reaches(c, &dir, 1);
        if (r > 0) {
            tlb_request(c, start, end);
            send |= (uint64_t)1 << c;
        }
        sent += r > 0;
        deferred += r < 0;
    }
    ipi_send_many(send, SMP_IPI_TLB);
    tlb_count(sent, deferred);
    tlb_wait();
    spin_unlock_irqrestore(&ipi_lock, flags);
}

/** Ask processor `c` to drop every user translation: the number of the request,
 * which the `tlb_done` of its record reaches or passes with the answer. The bit
 * of `c` is set in `*send` for an interrupt unless an answer was outstanding:
 * whoever asked for that one sends an interrupt, or `tlb_answer` is under way
 * and reads the count again. With interrupts off until the caller has sent. */
static unsigned int tlb_ask(int c, uint64_t *send)
{
    struct percpu *other = &cpu_table[c];
    unsigned int was, seen = other->tlb_asked;

    while ((was = arch_atomic_cmpxchg(&other->tlb_asked, seen, seen + 1u)) != seen) {
        seen = was;
    }
    if (other->tlb_done == seen) {
        *send |= (uint64_t)1 << c;
    }
    return seen + 1u;
}

/**
 * Any number of processors do this at once, as in Linux, where each has its own
 * requests and a processor behind by several flushes makes one for them all
 * (flush_tlb_func, arch/x86/mm/tlb.c): the processors that reclaim flush for
 * every batch of 32 pages each, and with one lock from the request to the last
 * answer they spent most of their time in the wait for it. A processor answers
 * as in `smp_tlb_shootdown`, this one too while it waits.
 */
void smp_tlb_shootdown_spaces(const struct page_dir *const *dirs, int n)
{
    unsigned int number[NR_CPUS];
    uint32_t flags;
    uint64_t send = 0, asked = 0;
    int c, r, sent = 0, deferred = 0;

    if (cpus_online < 2 || n == 0) {
        return;
    }
    flags = kirq_save();
    sched_mb();
    for (c = 0; c < NR_CPUS; c++) {
        r = tlb_reaches(c, dirs, n);
        if (r > 0) {
            number[c] = tlb_ask(c, &send);
            asked |= (uint64_t)1 << c;
        }
        sent += r > 0;
        deferred += r < 0;
    }
    ipi_send_many(send, SMP_IPI_TLB);
    tlb_count(sent, deferred);
    for (c = 0; asked != 0; c++, asked >>= 1) {
        while ((asked & 1u) && (int)(cpu_table[c].tlb_done - number[c]) < 0 &&
               cpu_table[c].online) {
            smp_service();
            arch_relax();
        }
    }
    kirq_restore(flags);
}

/* The most pages a kernel flush drops one at a time; a longer range drops
 * every translation, as Linux's tlb_single_page_flush_ceiling bounds
 * `flush_tlb_kernel_range` (arch/x86/mm/tlb.c:998, 1109-1125). */
#define KERNEL_FLUSH_PAGES 33u

void smp_kernel_flush(uintptr_t start, uintptr_t end)
{
    int me = (int)arch_cpu_id();
    int c;
    uint32_t flags;
    uint64_t send = 0;

    if (cpus_online < 2) {
        return;
    }
    if (start != CPU_TLB_ALL && end - start > (uintptr_t)KERNEL_FLUSH_PAGES * PAGE_SIZE) {
        start = CPU_TLB_ALL;
    }
    flags = spin_lock_irqsave(&ipi_lock);
    for (c = 0; c < NR_CPUS; c++) {
        if (c != me && cpu_table[c].online) {
            tlb_request(c, start, end);
            send |= (uint64_t)1 << c;
        }
    }
    ipi_send_many(send, SMP_IPI_KERNEL_TLB);
    tlb_wait();
    spin_unlock_irqrestore(&ipi_lock, flags);
}

uint32_t smp_tlb_count(int which)
{
    uint32_t sum = 0;
    int c;

    for (c = 0; which >= 0 && which <= 2 && c < NR_CPUS; c++) {
        sum += tlb_counts[c][which];
    }
    return sum;
}

void smp_barrier(uint64_t cpus, int sync_core)
{
    int me = (int)arch_cpu_id();
    uint32_t flags = spin_lock_irqsave(&ipi_lock);
    int c;

    for (c = 0; c < NR_CPUS; c++) {
        if (c != me && (cpus & ((uint64_t)1 << c)) && cpu_table[c].online) {
            cpu_table[c].barrier_request = sync_core ? SMP_BARRIER_SYNC : SMP_BARRIER;
            ipi_send(c, SMP_IPI_BARRIER);
        }
    }
    for (c = 0; c < NR_CPUS; c++) {
        while (cpu_table[c].barrier_request && cpu_table[c].online) {
            smp_service();
            arch_relax();
        }
    }
    spin_unlock_irqrestore(&ipi_lock, flags);
}

void smp_space_release(const struct page_dir *dir)
{
    int me = (int)arch_cpu_id();
    uint32_t flags;
    int c;

    if (cpus_online < 2) {
        return;
    }
    flags = spin_lock_irqsave(&ipi_lock);
    for (c = 0; c < NR_CPUS; c++) {
        if (c != me && cpu_table[c].online && cpu_table[c].space == dir) {
            cpu_table[c].space_drop = dir;
            ipi_send(c, SMP_IPI_SPACE);
        }
    }
    for (c = 0; c < NR_CPUS; c++) {
        while (cpu_table[c].space_drop && cpu_table[c].online) {
            smp_service();
            arch_relax();
        }
    }
    spin_unlock_irqrestore(&ipi_lock, flags);
}

void smp_call(int cpu, void (*fn)(void *), void *arg)
{
    uint32_t flags;

    if (cpu == (int)arch_cpu_id()) {
        flags = kirq_save();
        fn(arg);
        kirq_restore(flags);
        return;
    }
    if (cpu < 0 || cpu >= NR_CPUS) {
        return;
    }
    flags = spin_lock_irqsave(&ipi_lock);
    if (cpu_table[cpu].online) {
        cpu_table[cpu].call_arg = arg;
        cpu_table[cpu].call_fn = fn;
        ipi_send(cpu, SMP_IPI_CALL);
        while (cpu_table[cpu].call_fn && cpu_table[cpu].online) {
            smp_service();
            arch_relax();
        }
    }
    spin_unlock_irqrestore(&ipi_lock, flags);
}

void smp_kernel_mapping_changed(void)
{
    smp_kernel_flush(CPU_TLB_ALL, 0);
}

/* How long a stop waits for the processors asked to take it by the
 * interprocessor interrupt, which one with its interrupts off takes when it
 * next turns them on, having let its spinlocks go, or, in a panic, when it
 * spins in a lock; and then for those sent the NMI, as Linux's
 * `native_stop_other_cpus` waits (arch/x86/kernel/smp.c). */
#define STOP_WAIT_US     1000000u
#define STOP_NMI_WAIT_US 10000u

/** Whether a processor of those `asked` marks has not yet stopped. */
static int stop_pending(const int *asked)
{
    int c;

    for (c = 0; c < NR_CPUS; c++) {
        if (asked[c] && !cpu_table[c].stopped) {
            return 1;
        }
    }
    return 0;
}

/**
 * The stop is Linux's: the interrupt to every other processor, a second's
 * wait for all, then a non-maskable interrupt to each still running, which
 * reaches one spinning with its interrupts off (`smp_stop_nmi`), and 10 ms
 * more; a processor stuck past both, as one whose APIC no longer answers, is
 * left. Nothing is logged: a processor that did not stop may hold the log's
 * lock.
 */
void smp_stop_others(void)
{
    int me = (int)arch_cpu_id();
    int c, asked[NR_CPUS];
    uint32_t waited;

    for (c = 0; c < NR_CPUS; c++) {
        asked[c] = c != me && cpu_table[c].online;
        if (asked[c]) {
            cpu_table[c].stop_request = 1;
            cpu_table[c].online = 0;
            ipi_send(c, SMP_IPI_STOP);
        }
    }
    for (waited = 0; stop_pending(asked) && waited < STOP_WAIT_US; waited += 10u) {
        k_udelay(10);
    }
    if (!stop_pending(asked)) {
        return;
    }
    for (c = 0; c < NR_CPUS; c++) {
        if (asked[c] && !cpu_table[c].stopped) {
            platform_cpu_nmi(c);
        }
    }
    for (waited = 0; stop_pending(asked) && waited < STOP_NMI_WAIT_US; waited += 10u) {
        k_udelay(10);
    }
}

int smp_stop_nmi(void)
{
    struct percpu *cpu = this_cpu();

    if (!cpu->stop_request) {
        return 0;
    }
    smp_stop_here(cpu);
    return 1;
}

/**
 * The idle task of processor `cpu`, or NULL when the heap has no room.
 *
 * The scheduler runs it when nothing else may run there (sched.c). It is
 * off the process list, so no call names it and no reaper frees it, and it
 * is never freed. It has a kernel stack of its own with a guard below it,
 * the kernel's page directory, number 0 and the credentials of root, and
 * process 0's thread group, file system record and descriptor table, so
 * that code which reads the current process's finds them. It runs only on
 * `cpu`, and its floating-point area is never used: the switch leaves the
 * registers alone around it (`sched_idle_loop`).
 */
static process_t *smp_idle_task(int cpu)
{
    process_t *p = kzalloc(sizeof(*p));
    void *stack;

    if (!p) {
        return NULL;
    }
    stack = kalloc_guarded(KERNEL_STACK_SIZE / PAGE_SIZE);
    if (!stack) {
        kfree(p);
        return NULL;
    }
    k_memset(stack, 0, KERNEL_STACK_SIZE);
    spin_lock_init(&p->alloc_lock, "alloc_lock");
    spin_lock_init(&p->pi_lock, "p->pi_lock");
    p->kernel_stack = (uintptr_t)stack + KERNEL_STACK_SIZE;
    p->state = PROC_RUNNING;
    k_memcpy(p->comm, "idle", 5);
    if (proc_idle) {
        p->tg = proc_idle->tg;
        p->sigacts = proc_idle->sigacts;
        p->fs = proc_idle->fs;
        p->fds = proc_idle->fds;
        p->pidns = proc_idle->pidns;
        p->nsset = proc_idle->nsset;
        k_memcpy(p->rlim, proc_idle->rlim, sizeof(p->rlim));
    }
    p->cred = cred_get(proc_idle ? proc_idle->cred : &init_cred);
    p->waiter.proc = p;
    p->cpu = cpu;
    p->affinity = (uint64_t)1 << cpu;
    return p;
}

/**
 * A started processor's first C, on its idle task's stack with interrupts
 * off: it is online at once, so that the boot processor goes on to the next,
 * and takes interrupts and work once the boot has made every processor's
 * state (`smp_let_go`), answering the others' requests meanwhile, as Linux's
 * cpuhp_ap_sync_alive has it wait for the boot (kernel/cpu.c:387-403). One that
 * comes after the boot gave up waiting for it finds its `admit` CPU_REFUSED
 * (`smp_start`) and stops: online and uncounted, it would miss the
 * shootdowns, which are skipped while one processor is counted.
 */
static void smp_cpu_main(int cpu)
{
    struct percpu *self = &cpu_table[cpu];

    self->current = self->idle;
    self->idle->on_cpu = 1;
    self->space = _kernel_dir;
    if (arch_atomic_cmpxchg(&self->admit, CPU_STARTING, CPU_ADMITTED) != CPU_STARTING) {
        arch_stop();
    }
    sched_account_start();
    self->online = 1;
    sched_cache_join(cpuinfo_llc_shared(cpu), cpuinfo_siblings(cpu, CPUINFO_CORE));
    while (!cpus_let_go) {
        smp_service();
        arch_relax();
    }
    sched_idle_loop();
}

void smp_let_go(void)
{
    (void)arch_atomic_xchg(&cpus_let_go, 1u);
}

/* How long the boot waits for a started processor to be online, in
 * microseconds, after the platform has seen it reach its entry. */
#define CPU_ONLINE_WAIT_US 100000

/**
 * The boot processor's idle task is made first, since scheduling needs one on
 * every processor: a process that blocks or ends leaves for it when nothing
 * else is ready. Its stack is laid out for a first switch into
 * `sched_idle_loop`; a started processor runs its own from its start.
 * `maxcpus=N` limits the processors to N, as Linux's does, each occurrence
 * read in turn as its get_option reads it (`kcmdline_option`) into its
 * unsigned setup_max_cpus, so the last that stores a value sets N, and a
 * negative N is no limit; 0 and 1 both mean the boot processor alone.
 * A processor that does not answer is reported, and the next is still
 * tried. The boot admits a processor or refuses it in one
 * compare-and-exchange of its `admit`, which the processor makes too as
 * it comes online, so that one coming as the wait ends is either counted or
 * stopped, never online and uncounted.
 */
void smp_start(void)
{
    int limit = NR_CPUS, max;
    int n, cpu, waited;

    cpu_table[0].idle = smp_idle_task(0);
    if (!cpu_table[0].idle) {
        k_panic("smp: no idle task for the boot processor");
    }
    setup_process_stack(cpu_table[0].idle, sched_idle_loop);
    cpu_table[0].online = 1;
    if (kcmdline_option("maxcpus", &max)) {
        limit = (unsigned int)max > NR_CPUS ? NR_CPUS : max < 1 ? 1 : max;
    }
    n = platform_cpu_count(limit);
    paging_temp_split((unsigned int)n);
    for (cpu = 1; cpu < n; cpu++) {
        struct percpu *c = &cpu_table[cpu];

        c->idle = smp_idle_task(cpu);
        if (!c->idle) {
            klog(KLOG_WARN, "smp", "cpu%d: no idle task; not started", cpu);
            break;
        }
        callstat_cpu_init(cpu);
        if (platform_cpu_start(cpu, c->idle->kernel_stack, smp_cpu_main) != 0) {
            klog(KLOG_WARN, "smp", "cpu%d: did not start", cpu);
            continue;
        }
        for (waited = 0; c->admit == CPU_STARTING && waited < CPU_ONLINE_WAIT_US; waited += 10) {
            k_udelay(10);
        }
        if (arch_atomic_cmpxchg(&c->admit, CPU_STARTING, CPU_REFUSED) != CPU_ADMITTED) {
            klog(KLOG_WARN, "smp", "cpu%d: started, never online", cpu);
            continue;
        }
        cpus_online++;
    }
    klog(KLOG_INFO, "smp", "processors: %d online of %d", cpus_online, n);
}
