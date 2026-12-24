/*
 * smp.c: the big lock, the requests one processor leaves another, and the
 * start of the processors past the first, as smp.h describes them.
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

/* The big lock's word: 1 while a processor holds it. Which one does is in
 * the records: the one whose `bkl_depth` is above 0. */
static volatile unsigned int bkl_word;

/* The processor that has waited long enough to go next, as its number plus
 * one, 0 for none (`bkl_acquire`). */
static volatile unsigned int bkl_claim;

/* A loan of the big lock (`bkl_lend`): the borrowing processor's number plus
 * one, with BKL_LENT_TAKEN set once it holds the lock, or 0 for none. The
 * word stays set through a loan, so no other processor takes the lock
 * between the lender's hold and the borrower's, or between the borrower's
 * and the lender's again. */
static volatile unsigned int bkl_lent;
#define BKL_LENT_TAKEN 0x80000000u

/* The spins after which a waiter claims the big lock, and the times a waiter
 * sees the lock free and unclaimed by it before it passes over the claim. The
 * second covers a claimant that does not run, since under a hypervisor a
 * virtual processor can be off the machine. */
#define BKL_CLAIM_AFTER 4096u
#define BKL_PASS_AFTER  (1u << 16)

/* One sender of requests at a time: a TLB request, a barrier, a page
 * directory to give up or a function to run. Each processor has one slot of
 * each kind, which a sender fills and waits for, so a second sender would
 * overwrite the first's request. A processor that waits for the lock
 * answers its own requests (`spin_lock`), so two senders do not wait on each
 * other. */
static struct spinlock ipi_lock = SPINLOCK_INIT_NAMED("ipi_lock");

/* The processors online, the boot processor counted (`smp_cpu_count`). */
static int cpus_online = 1;

/* 1 once the started processors may take interrupts and work
 * (`smp_let_go`). */
static volatile unsigned int cpus_let_go;

/* The shootdowns that reached another processor, the interrupts they sent,
 * and the processors they left to the hypervisor's flush (`smp_tlb_count`);
 * written under `ipi_lock`. */
static uint32_t tlb_counts[3];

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

/**
 * Spin until the big lock is free and take it, answering this processor's
 * requests meanwhile, since the holder may be waiting for the answer to its
 * own. Interrupts are off.
 *
 * An exchange alone favours the processor that last had the lock's cache
 * line, such as the holder's hyperthread, and can pass over the others for
 * seconds, while a process queued on a spinning processor waits as long. So a
 * waiter past `BKL_CLAIM_AFTER` spins claims the lock, and the others leave it
 * to the claimant.
 *
 * A lock that is free, unclaimed and not lent is taken at once, with no wait
 * to account and so no reading of the clock, as Linux's queued_spin_lock
 * takes a free lock with one exchange and leaves the rest to its slow path
 * (include/asm-generic/qspinlock.h:107-114): under QEMU's emulator the two
 * readings cost more than the rest of the take.
 */
static void bkl_acquire(struct percpu *cpu)
{
    unsigned int me = (unsigned int)arch_cpu_id() + 1u;
    uint32_t spins = 0, passed = 0;

    if (!bkl_word && !bkl_claim && bkl_lent != me && arch_atomic_xchg(&bkl_word, 1u) == 0) {
        return;
    }
    cpu->bkl_waiting = 1;
    for (;;) {
        unsigned int claim = bkl_claim;

        if (bkl_lent == me && arch_atomic_cmpxchg(&bkl_lent, me, me | BKL_LENT_TAKEN) == me) {
            break; /* lent: the word is the lender's, and stays set */
        }
        if (!bkl_word && (claim == 0 || claim == me || ++passed >= BKL_PASS_AFTER) &&
            arch_atomic_xchg(&bkl_word, 1u) == 0) {
            break;
        }
        smp_service();
        (void)smp_stop_nmi(); /* a stop, since no spinlock is held here */
        arch_relax();
        if (spins < BKL_CLAIM_AFTER) {
            spins++;
        } else if (claim == 0) {
            (void)arch_atomic_cmpxchg(&bkl_claim, 0u, me);
        }
    }
    if (bkl_claim == me) {
        (void)arch_atomic_cmpxchg(&bkl_claim, me, 0u);
    }
    cpu->bkl_waiting = 0;
}

void bkl_enter(void)
{
    uint32_t flags = kirq_save();
    struct percpu *cpu = this_cpu();

    if (cpu->bkl_depth == 0) {
        lockdep_bkl_acquire((uintptr_t)(const char *)__builtin_return_address(0));
        bkl_acquire(cpu);
    }
    cpu->bkl_depth++;
    kirq_restore(flags);
}

int bkl_held(void)
{
    uint32_t flags = kirq_save();
    int held = this_cpu()->bkl_depth > 0;

    kirq_restore(flags);
    return held;
}

/**
 * Whether the running thread may spin for a sleeping lock (`sched_spin_on`):
 * it holds no big lock, or no other processor has claimed it and processor
 * `cpu`, whose thread holds the sleeping lock, is not waiting for it, which
 * that processor marks before its wait (`bkl_acquire`). With `cpu` -1 only
 * the claim counts. A spinner that holds the big lock otherwise keeps it
 * from the thread it waits for, and from every processor that claims it.
 */
int bkl_spin_ok(int cpu)
{
    if (!bkl_held()) {
        return 1;
    }
    return bkl_claim == 0 && (cpu < 0 || cpu >= NR_CPUS || !cpu_table[cpu].bkl_waiting);
}

int bkl_try_enter(void)
{
    struct percpu *cpu = this_cpu();

    if (cpu->bkl_depth == 0) {
        if (bkl_word || bkl_claim != 0 || arch_atomic_xchg(&bkl_word, 1u) != 0) {
            return 0;
        }
    }
    cpu->bkl_depth++;
    return 1;
}

/** Let go of the lock this processor holds: give a loan back to its lender,
 * whose word stays set, or clear the word. Interrupts are off. */
static void bkl_release(void)
{
    unsigned int me = (unsigned int)arch_cpu_id() + 1u;

    if (bkl_lent == (me | BKL_LENT_TAKEN)) {
        (void)arch_atomic_xchg(&bkl_lent, 0u);
    } else {
        (void)arch_atomic_xchg(&bkl_word, 0u);
    }
}

void bkl_exit(void)
{
    uint32_t flags = kirq_save();
    struct percpu *cpu = this_cpu();

    if (cpu->bkl_depth <= 0) {
        k_panic("bkl: an exit from the kernel without its entry");
    }
    if (--cpu->bkl_depth == 0) {
        bkl_release();
    }
    kirq_restore(flags);
}

/** The word of frame records `bkl_frame_push` keeps for this processor's
 * entry under way; interrupts are off. */
static uint32_t *bkl_frame_word(void)
{
    struct percpu *cpu = this_cpu();

    return cpu->current ? &cpu->current->bkl_frames : &cpu->bkl_frames;
}

void bkl_frame_push(int locked)
{
    uint32_t *w = bkl_frame_word();

    *w = (*w << 1) | (locked ? 1u : 0u);
}

int bkl_frame_pop(void)
{
    uint32_t *w = bkl_frame_word();
    int locked = (int)(*w & 1u);

    *w >>= 1;
    return locked;
}

int bkl_frame_top(void)
{
    return (int)(*bkl_frame_word() & 1u);
}

int bkl_drop(void)
{
    struct percpu *cpu = this_cpu();
    int depth = cpu->bkl_depth;

    if (depth > 0) {
        cpu->bkl_depth = 0;
        bkl_release();
    }
    return depth;
}

void bkl_take(int depth)
{
    struct percpu *cpu = this_cpu();

    if (depth > 0) {
        lockdep_bkl_acquire((uintptr_t)(const char *)__builtin_return_address(0));
        bkl_acquire(cpu);
        cpu->bkl_depth = depth;
    }
}

int bkl_pause(void)
{
    uint32_t flags;
    int depth;

    if (!kirq_enabled() || in_interrupt()) {
        return 0;
    }
    flags = kirq_save();
    depth = bkl_drop();
    kirq_restore(flags);
    return depth;
}

void bkl_resume(int depth)
{
    uint32_t flags;

    if (depth > 0) {
        flags = kirq_save();
        bkl_take(depth);
        kirq_restore(flags);
    }
}

void bkl_yield(void)
{
    struct percpu *cpu = this_cpu();
    unsigned int claim = bkl_claim;

    if (cpu->bkl_depth > 0 && claim != 0 && claim != (unsigned int)arch_cpu_id() + 1u) {
        bkl_take(bkl_drop());
    }
}

int bkl_lend(int cpu, const struct process *thread)
{
    unsigned int to = (unsigned int)cpu + 1u, lent;
    struct percpu *them;

    if (this_cpu()->bkl_depth <= 0 || cpu < 0 || cpu >= NR_CPUS || cpu == (int)arch_cpu_id()) {
        return 0;
    }
    them = &cpu_table[cpu];
    if (!them->bkl_waiting || them->current != thread ||
        arch_atomic_cmpxchg(&bkl_lent, 0u, to) != 0u) {
        return 0;
    }
    for (;;) {
        lent = bkl_lent;
        if (lent == 0u) {
            return 1; /* given back */
        }
        if (lent == to && !them->bkl_waiting && arch_atomic_cmpxchg(&bkl_lent, to, 0u) == to) {
            return 0; /* withdrawn: it stopped waiting before it took the loan */
        }
        smp_service();
        arch_relax();
    }
}

int smp_cpu_count(void)
{
    return cpus_online;
}

int smp_serialized(void)
{
    struct percpu *cpu = this_cpu();

    if (k_panicking()) {
        return 1;
    }
    return !cpu->in_nmi && (cpu->bkl_depth > 0 || cpus_online < 2);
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
 * A processor that runs one of the `n` spaces of `dirs` is in user mode, in
 * the kernel with interrupts on, or spinning with them off and answering
 * requests: each answers. While this one waits it answers its own requests.
 * Taking `ipi_lock`, whose exchange is a full barrier, orders the caller's
 * changes to the entries before the reads of each processor's `space` and
 * `current`: a processor that loads a space after
 * the read does so with a write of CR3, which serializes, and its walks see
 * the new entries. With `n` -1 every processor online but this one is asked,
 * whatever it runs.
 *
 * A processor whose thread has no address space, an idle task or a kernel
 * thread that kept the space loaded, is not interrupted: it is marked to
 * load the space again at its next switch to one of its threads
 * (`space_stale`), as Linux skips a processor in lazy TLB mode. The switch
 * no longer holds the big lock, so the mark is a handshake: the mark, a full
 * barrier, and a second read of that processor's `current`, against the
 * switch's store of `current`, the full barrier of letting the run queues'
 * lock go, and its read of the mark (`switch_space`, context.c). Either the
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
 * The records of other processors' current threads are read with
 * interrupts off, a read section of RCU, so a record read here stays until
 * the scan ends, whether or not the caller holds the big lock, as a fault's
 * copy-on-write break does not.
 */
static void tlb_shoot(const struct page_dir *const *dirs, int n, uintptr_t start, uintptr_t end)
{
    int me = (int)arch_cpu_id();
    int c, d, sent = 0, deferred = 0;
    uint32_t flags;
    uint64_t send = 0;

    if (cpus_online < 2 || n == 0) {
        return;
    }
    flags = spin_lock_irqsave(&ipi_lock);
    for (c = 0; c < NR_CPUS; c++) {
        struct percpu *other = &cpu_table[c];

        if (c == me || !other->online) {
            continue;
        }
        for (d = 0; d < n && other->space != dirs[d]; d++) {
        }
        if (n > 0 && d == n) {
            continue;
        }
        if (n > 0 && other->current->space_root == 0) {
            other->space_stale = 1;
            sched_mb();
            if (other->current->space_root == 0) {
                continue;
            }
        }
        if (arch_cpu_tlb_deferred(c)) {
            deferred++;
            continue;
        }
        tlb_request(c, start, end);
        send |= (uint64_t)1 << c;
        sent++;
    }
    ipi_send_many(send, SMP_IPI_TLB);
    if (sent + deferred > 0) {
        tlb_counts[0]++;
        tlb_counts[1] += (uint32_t)sent;
        tlb_counts[2] += (uint32_t)deferred;
    }
    tlb_wait();
    spin_unlock_irqrestore(&ipi_lock, flags);
}

/** `tlb_shoot` for the pages [`start`, `end`) of one space. */
void smp_tlb_shootdown(const struct page_dir *dir, uintptr_t start, uintptr_t end)
{
    tlb_shoot(&dir, 1, start, end);
}

void smp_tlb_shootdown_spaces(const struct page_dir *const *dirs, int n)
{
    tlb_shoot(dirs, n, CPU_TLB_ALL, 0);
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
    return which >= 0 && which <= 2 ? tlb_counts[which] : 0;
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
 * registers alone around it. It holds no big lock (`sched_idle_loop`).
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
    p->bkl_depth = 0;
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
