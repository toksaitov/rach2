/*
 * callstat.c: the counts of the kernel's entries and the samples of its time,
 * as callstat.h describes them.
 */

#include "callstat.h"

#include "mutex.h"
#include "percpu.h"
#include "process.h"
#include "sched.h"
#include "../arch/arch.h"
#include "../lib/kerrno.h"
#include "../lib/kirq.h"
#include "../lib/kstring.h"
#include "../lib/spinlock.h"
#include "../mm/kheap.h"
#include "../mm/usercopy.h"
#include "../timer.h"

/* The return addresses a sample's walk of the stack reads, the instruction
 * first. */
#define SAMPLE_PCS CALL_PROFILE_FRAMES

/* The probes an open-addressed table makes before it gives up. */
#define PROBES 32

/* The thread `calls` counts alone, which a write of `thread TID` or
 * `thread NAME` chooses (`callstat_calls_store`): FILTER_NONE counts every
 * thread, FILTER_TID the thread whose ID is `filter_tid` and FILTER_COMM
 * each thread whose name is `filter_comm`, as Wine names its command
 * thread `wined3d_cs` before a program's loop gives it an ID. */
#define FILTER_NONE 0
#define FILTER_TID  1
#define FILTER_COMM 2
static volatile int filter_kind;
static uint32_t filter_tid;
static char filter_comm[16];

/* The chosen thread's switches away while it could still run, by the
 * thread switched to (`callstat_switch`): those of a sched_yield, and the
 * others, the tick's, an interrupt's or a call's exit. A slot is the
 * incoming thread's from its first such switch until the counts are
 * zeroed; one that finds every slot taken counts in `switches_lost`. The
 * run queues' lock, under which every switch is noted, guards them. */
#define SWITCH_SLOTS 32
struct switch_count {
    uint32_t pid; /* the thread switched to, 0 for a free slot */
    char comm[16];
    uint32_t yields;
    uint32_t preempts;
};
static struct switch_count switches[SWITCH_SLOTS];
static uint32_t switches_lost;

/* The chosen thread's sleeps by the system call it slept in, any number
 * from CALL_SYSCALLS up and a sleep outside a call counted at CALL_SYSCALLS; a
 * sleep in an ioctl counts under its request's slot too (`ioctl_slot.blocks`).
 * Guarded as `switches`. */
static uint32_t blocks[CALL_SYSCALLS + 1];

/* A processor's own calls and their time in TSC cycles for each key, then for
 * each ioctl slot, then for each number of the i386 ABI on x86-64, whose
 * numbers name other calls than the native ones: 220 is i386's getdents64 and
 * x86-64's semtimedop. A read of `calls` sums them over the processors, as
 * Linux keeps per-processor counters (`percpu_counter`). The boot processor's
 * are static, since it counts before the heap is there. */
struct tally {
    uint64_t wall; /* from a system call's entry to its return */
    uint32_t calls;
};
#define TALLY_COMPAT (CALL_KEYS + CALL_IOCTL_SLOTS)
#define TALLIES      (TALLY_COMPAT + CALL_SYSCALLS)
static struct tally tally_boot[TALLIES];
static struct tally *tally[NR_CPUS] = {tally_boot};
/* The tallies' generation, which a write of `calls` moves on once it has
 * chosen the thread, and the one each processor's rows count in. A read adds
 * only the rows of the current generation, and a processor whose rows are
 * behind zeroes them before its next count, so no processor writes another's
 * rows, and a count that tested the filter in the old generation lands in rows
 * that no read adds. */
static volatile uint32_t tally_gen;
static volatile uint32_t tally_gens[NR_CPUS];

/* The ioctl requests by request number, open addressed; a slot once taken
 * keeps its request until boot, so a charge to it is never misplaced. A slot's
 * `used` is free, being claimed by the processor that will write its request,
 * or holding its request. */
#define IOCTL_FREE  0u
#define IOCTL_CLAIM 1u
#define IOCTL_USED  2u
struct ioctl_slot {
    uint32_t cmd;
    volatile uint32_t used;
    uint32_t blocks; /* the chosen thread's sleeps in the request (`blocks`) */
};
static struct ioctl_slot ioctls[CALL_IOCTL_SLOTS];
static volatile uint32_t ioctls_lost; /* calls of a request no slot took */

/* The profile of the kernel's time: each sampled entry, instruction and
 * callers, open addressed, and the samples taken and lost, under
 * `profile_lock`. The table takes 768 KiB on x86-64, so it is there only
 * while the kernel is sampled: the write that starts the samples makes it and
 * the one that ends them frees it (`callstat_profile_store`). */
struct profile_slot {
    uintptr_t pc[CALL_PROFILE_FRAMES]; /* the instruction, then its callers, 0 past the chain */
    uint32_t entry;                    /* the process's entry: a key plus one, 0 for none */
    uint32_t cmd;                      /* the ioctl request for CALL_IOCTL, else 0 */
    uint32_t count;
};
static struct profile_slot *profile; /* CALL_PROFILE_SLOTS of them, or NULL */
static uint32_t profile_samples, profile_lost;
static struct spinlock profile_lock = SPINLOCK_INIT_NAMED("profile");
/* Set by a write of `kernel`: every tick in kernel mode samples, or those of
 * the thread `profile_tid`, when it is not 0. */
static volatile int profile_on;
static volatile uint32_t profile_tid;
/* Set while the profile is written out or zeroed, so that no tick changes the
 * table and totals meanwhile; a tick reads it under `profile_lock`.
 * `profile_mutex` is held for as long, so that one reader's end does not let
 * the ticks into another's text. */
static volatile int profile_held;
static struct mutex profile_mutex = MUTEX_INIT_NAMED("profile_mutex");

/** Whether `calls` counts what thread `p` does: every thread while none is
 * chosen, else the chosen one alone. */
static int filter_wants(const struct process *p)
{
    int i;

    if (filter_kind == FILTER_NONE) {
        return 1;
    }
    if (!p) {
        return 0;
    }
    if (filter_kind == FILTER_TID) {
        return p->pid == filter_tid;
    }
    for (i = 0; i < (int)sizeof(filter_comm) && filter_comm[i] == p->comm[i]; i++) {
        if (filter_comm[i] == '\0') {
            return 1;
        }
    }
    return i == (int)sizeof(filter_comm);
}

/** This processor's tallies of the current generation, zeroed when they
 * were of an older one, when `calls` counts thread `p` (`filter_wants`); NULL
 * when it does not or the processor has none. The generation is read before
 * the filter, which `callstat_calls_store` sets before it moves the generation
 * on, so a test of the old filter counts in the old generation. Interrupts are
 * off. */
static struct tally *tallies_for(const struct process *p)
{
    int c = arch_cpu_id();
    struct tally *t = tally[c];
    uint32_t gen = tally_gen;

    k_barrier();
    if (!t || !filter_wants(p)) {
        return NULL;
    }
    if (tally_gens[c] != gen) {
        k_memset(t, 0, sizeof(struct tally) * TALLIES);
        k_barrier();
        tally_gens[c] = gen;
    }
    return t;
}

void callstat_cpu_init(int cpu)
{
    tally[cpu] = kzalloc(sizeof(struct tally) * TALLIES);
}

uint32_t callstat_enter(uint32_t vector)
{
    struct process *p = current_proc;
    struct tally *t = tallies_for(p);
    uint32_t mark = 0;

    if (t) {
        t[CALL_SYSCALLS + (int)(vector & 0xffu)].calls++;
    }
    if (p) {
        mark = p->entry_vector;
        p->entry_vector = (vector & 0xffu) + 1u;
    }
    return mark;
}

void callstat_leave(uint32_t mark)
{
    if (current_proc) {
        current_proc->entry_vector = mark;
    }
}

/** The slot of ioctl request `cmd` plus one, claimed for it when it has none,
 * or 0 when none of the slots its hash names is free or its own. A slot is
 * claimed by a compare-and-exchange and its request written before it is
 * marked used, so two processors never take one slot for two requests, and
 * a reader that finds a slot being claimed waits for its request. */
static int ioctl_slot(uint32_t cmd)
{
    uint32_t h = (cmd * 2654435761u) % CALL_IOCTL_SLOTS;
    int i;

    for (i = 0; i < PROBES; i++) {
        uint32_t slot = (h + (uint32_t)i) % CALL_IOCTL_SLOTS;
        struct ioctl_slot *s = &ioctls[slot];

        if (s->used == IOCTL_FREE &&
            arch_atomic_cmpxchg(&s->used, IOCTL_FREE, IOCTL_CLAIM) == IOCTL_FREE) {
            s->cmd = cmd;
            sched_mb();
            s->used = IOCTL_USED;
        }
        while (s->used == IOCTL_CLAIM) {
            arch_relax();
        }
        if (s->cmd == cmd) {
            return (int)slot + 1;
        }
    }
    return 0;
}

int callstat_ioctl(uint32_t cmd)
{
    int slot = ioctl_slot(cmd);
    uint32_t lost;

    if (slot == 0) {
        do {
            lost = ioctls_lost;
        } while (arch_atomic_cmpxchg(&ioctls_lost, lost, lost + 1u) != lost);
    }
    return slot;
}

void callstat_call(uint32_t nr, int compat, int ioctl, uint64_t start)
{
    uint64_t wall = start != 0 ? arch_cycles() - start : 0;
    struct tally *t = tallies_for(current_proc);
    int key = nr < CALL_SYSCALLS ? (int)nr : CALL_BIG;

    if (!t) {
        return;
    }
    t[key].calls++;
    t[key].wall += wall;
    if (compat && key < CALL_SYSCALLS) {
        t[TALLY_COMPAT + key].calls++;
        t[TALLY_COMPAT + key].wall += wall;
    }
    if (ioctl > 0) {
        t[CALL_KEYS + ioctl - 1].calls++;
        t[CALL_KEYS + ioctl - 1].wall += wall;
    }
}

/** The key plus one of the entry thread `p` is in, and its ioctl request in
 * `cmd`: the interrupt or exception it is in (`callstat_enter`), or the system
 * call whose body it is in (`isr_call_entry`); 0 for none. `p` is this
 * processor's current thread. */
static uint32_t entry_of(const struct process *p, uint32_t *cmd)
{
    *cmd = 0;
    if (!p) {
        return 0;
    }
    if (p->entry_vector != 0) {
        return CALL_SYSCALLS + p->entry_vector;
    }
    return p->in_syscall == PROC_IN_CALL ? (uint32_t)(isr_call_entry(p, cmd) + 1) : 0;
}

void callstat_switch(const struct process *old, const struct process *next, int yielded)
{
    struct switch_count *spare = NULL, *c = NULL;
    uint32_t cmd;
    int i, key;

    if (filter_kind == FILTER_NONE || !filter_wants(old)) {
        return;
    }
    if (old->state != PROC_READY) {
        key = (int)entry_of(old, &cmd) - 1;
        if (key == CALL_IOCTL) {
            i = ioctl_slot(cmd);
            if (i > 0) {
                ioctls[i - 1].blocks++;
            }
            key = old->orig_nr;
        }
        blocks[key >= 0 && key < CALL_SYSCALLS ? key : CALL_SYSCALLS]++;
        return;
    }
    for (i = 0; i < SWITCH_SLOTS; i++) {
        c = &switches[i];
        if (c->pid == next->pid) {
            break;
        }
        if (c->pid == 0 && !spare) {
            spare = c;
        }
    }
    if (i == SWITCH_SLOTS) {
        if (!spare) {
            switches_lost++;
            return;
        }
        c = spare;
        c->pid = next->pid;
        k_memcpy(c->comm, next->comm, sizeof(c->comm));
        c->comm[sizeof(c->comm) - 1] = '\0';
    }
    if (yielded) {
        c->yields++;
    } else {
        c->preempts++;
    }
}

/** Fill `out` with `pc` and the return addresses of the frames from `fp`,
 * 0 past the last. The kernel keeps frame pointers: each frame holds the
 * caller's frame pointer, then the return address. The walk reads only the
 * interrupted thread's kernel stack, the KERNEL_STACK_SIZE bytes below
 * `top`, and only upward, since the outermost kernel frame holds whatever
 * the user left in the frame pointer; a `top` of 0 records `pc` alone. */
static void sample_chain(uintptr_t out[SAMPLE_PCS], uintptr_t pc, uintptr_t fp, uintptr_t top)
{
    uintptr_t low = fp;
    int i;

    out[0] = pc;
    for (i = 1; i < SAMPLE_PCS; i++) {
        if (top < KERNEL_STACK_SIZE || fp < top - KERNEL_STACK_SIZE ||
            fp > top - 2 * sizeof(uintptr_t) || fp % sizeof(uintptr_t) != 0 || fp < low) {
            break;
        }
        out[i] = ((const uintptr_t *)fp)[1];
        low = fp + 2 * sizeof(uintptr_t);
        fp = ((const uintptr_t *)fp)[0];
    }
    for (; i < SAMPLE_PCS; i++) {
        out[i] = 0;
    }
}

/** Count the sample `chain` in the entry `entry`, the ioctl request `cmd`
 * for CALL_IOCTL, in the profile's table, which is there while the kernel is
 * sampled. `profile_lock` is held. */
static void profile_count(const uintptr_t chain[SAMPLE_PCS], uint32_t entry, uint32_t cmd)
{
    uintptr_t h;
    int i, f;

    profile_samples++;
    h = (uintptr_t)entry * 2654435761u ^ cmd;
    for (f = 0; f < CALL_PROFILE_FRAMES; f++) {
        h = h * 31u ^ (chain[f] >> 2);
    }
    for (i = 0; i < PROBES; i++) {
        struct profile_slot *s = &profile[(h + (uintptr_t)i) % CALL_PROFILE_SLOTS];

        if (s->count == 0) {
            k_memcpy(s->pc, chain, sizeof(s->pc));
            s->entry = entry;
            s->cmd = cmd;
        }
        f = 0;
        while (f < CALL_PROFILE_FRAMES && s->pc[f] == chain[f]) {
            f++;
        }
        if (f == CALL_PROFILE_FRAMES && s->entry == entry && s->cmd == cmd) {
            s->count++;
            return;
        }
    }
    profile_lost++;
}

/** Whether a tick now is to be sampled: samples are asked for, of every thread
 * or of the one that runs. A tick asks without `profile_lock` to skip the walk
 * of the frames, and again under it, since a write may have changed the answer
 * between the two. */
static int profile_wants(void)
{
    const struct process *p = current_proc;

    return profile_on && (profile_tid == 0 || (p && p->pid == profile_tid));
}

void callstat_sample(uintptr_t pc, uintptr_t fp)
{
    const struct process *p = current_proc;
    uintptr_t chain[SAMPLE_PCS];
    uint32_t entry, cmd;

    if (!profile_wants()) {
        return;
    }
    sample_chain(chain, pc, fp, p ? p->kernel_stack : 0);
    entry = entry_of(p, &cmd);
    spin_lock(&profile_lock);
    if (!profile_held && profile_wants()) {
        profile_count(chain, entry, cmd);
    }
    spin_unlock(&profile_lock);
}

/* A text being written into a buffer of `cap` bytes, `len` its whole length
 * so far, which may pass `cap`; what passes it is counted, not written. */
struct text {
    char *buf;
    uint32_t cap;
    uint32_t len;
};

/** Append the character `c` to `t`. */
static void text_ch(struct text *t, char c)
{
    if (t->len < t->cap) {
        t->buf[t->len] = c;
    }
    t->len++;
}

/** Append the string `s` to `t`. */
static void text_str(struct text *t, const char *s)
{
    while (*s) {
        text_ch(t, *s++);
    }
}

/** Append `v` to `t` in decimal, by subtracting powers of ten, since i686's
 * kernel has no 64-bit division (no libgcc). */
static void text_dec(struct text *t, uint64_t v)
{
    uint64_t powers[20];
    int n, digit, shown = 0;

    powers[0] = 1u;
    for (n = 1; n < 20; n++) {
        powers[n] = powers[n - 1] * 10u;
    }
    for (n = 19; n >= 0; n--) {
        for (digit = 0; v >= powers[n]; digit++) {
            v -= powers[n];
        }
        if (digit != 0 || shown || n == 0) {
            text_ch(t, (char)('0' + digit));
            shown = 1;
        }
    }
}

/** Append `v` to `t` as `0x` and its hex digits, without leading zeros. */
static void text_hex(struct text *t, uint64_t v)
{
    char digits[16];
    int n = 0;

    do {
        digits[n++] = "0123456789abcdef"[v & 0xfu];
        v >>= 4;
    } while (v != 0);
    text_str(t, "0x");
    while (n > 0) {
        text_ch(t, digits[--n]);
    }
}

/** Append the line of `kind`, `number` (in hex for `hex`) and the sum of the
 * processors' calls and time, in microseconds, at `row` of their tallies;
 * nothing when it counts nothing. */
static void text_count(struct text *t, const char *kind, uint64_t number, int hex, int row)
{
    uint64_t wall = 0;
    uint32_t calls = 0;
    int cpu;

    for (cpu = 0; cpu < NR_CPUS; cpu++) {
        if (tally[cpu] && tally_gens[cpu] == tally_gen) {
            calls += tally[cpu][row].calls;
            wall += tally[cpu][row].wall;
        }
    }
    if (calls == 0) {
        return;
    }
    text_str(t, kind);
    text_ch(t, ' ');
    if (hex) {
        text_hex(t, number);
    } else {
        text_dec(t, number);
    }
    text_ch(t, ' ');
    text_dec(t, calls);
    text_ch(t, ' ');
    text_dec(t, timer_cycles_us(wall));
    text_ch(t, '\n');
}

/** Append the chosen thread's lines: `thread` with its ID or name, its
 * switches away by the thread switched to, and its sleeps by system call
 * and by ioctl request. */
static void text_filter(struct text *t)
{
    int i;

    text_str(t, "thread ");
    if (filter_kind == FILTER_TID) {
        text_dec(t, filter_tid);
    } else {
        text_str(t, filter_comm);
    }
    text_ch(t, '\n');
    for (i = 0; i < SWITCH_SLOTS; i++) {
        if (switches[i].pid != 0) {
            text_str(t, "switch ");
            text_dec(t, switches[i].pid);
            text_ch(t, ' ');
            text_dec(t, switches[i].yields);
            text_ch(t, ' ');
            text_dec(t, switches[i].preempts);
            text_ch(t, ' ');
            text_str(t, switches[i].comm);
            text_ch(t, '\n');
        }
    }
    text_str(t, "switch_lost ");
    text_dec(t, switches_lost);
    text_ch(t, '\n');
    for (i = 0; i <= CALL_SYSCALLS; i++) {
        if (blocks[i] != 0) {
            text_str(t, "block syscall ");
            text_dec(t, (uint64_t)i);
            text_ch(t, ' ');
            text_dec(t, blocks[i]);
            text_ch(t, '\n');
        }
    }
    for (i = 0; i < CALL_IOCTL_SLOTS; i++) {
        if (ioctls[i].used == IOCTL_USED && ioctls[i].blocks != 0) {
            text_str(t, "block ioctl ");
            text_hex(t, ioctls[i].cmd);
            text_ch(t, ' ');
            text_dec(t, ioctls[i].blocks);
            text_ch(t, '\n');
        }
    }
}

int32_t callstat_calls_show(void *data, char *buf, uint32_t cap)
{
    struct text t;
    int key;

    (void)data;
    t.buf = buf;
    t.cap = cap;
    t.len = 0;
    text_str(&t, "kind number calls wall_us\n");
    for (key = 0; key < CALL_SYSCALLS; key++) {
        text_count(&t, "syscall", (uint64_t)key, 0, key);
    }
    text_count(&t, "syscall", CALL_SYSCALLS, 0, CALL_BIG);
    for (key = CALL_SYSCALLS; key < CALL_BIG; key++) {
        text_count(&t, "vector", (uint64_t)(key - CALL_SYSCALLS), 0, key);
    }
    for (key = 0; key < CALL_SYSCALLS; key++) {
        text_count(&t, "ia32", (uint64_t)key, 0, TALLY_COMPAT + key);
    }
    for (key = 0; key < CALL_IOCTL_SLOTS; key++) {
        if (ioctls[key].used == IOCTL_USED) {
            text_count(&t, "ioctl", ioctls[key].cmd, 1, CALL_KEYS + key);
        }
    }
    text_str(&t, "ioctl_lost ");
    text_dec(&t, ioctls_lost);
    text_ch(&t, '\n');
    if (filter_kind != FILTER_NONE) {
        text_filter(&t);
    }
    return (int32_t)t.len;
}

int32_t callstat_calls_store(void *data, const char __user *buf, uint32_t len)
{
    static const char thread[7] = {'t', 'h', 'r', 'e', 'a', 'd', ' '};
    char word[32];
    uint32_t n = len < sizeof(word) ? len : sizeof(word), i, tid = 0, digit;
    int kind = FILTER_NONE, digits = 1;
    uint32_t flags;

    (void)data;
    if (n >= sizeof(thread) && copy_from_user(word, buf, n) == 0) {
        for (i = 0; i < sizeof(thread) && word[i] == thread[i]; i++) {
        }
        kind = i == sizeof(thread) ? FILTER_COMM : FILTER_NONE;
    }
    if (kind != FILTER_NONE) {
        if (n == sizeof(word) && n < len) {
            return -EINVAL;
        }
        while (n > sizeof(thread) && (word[n - 1] == '\n' || word[n - 1] == ' ')) {
            n--;
        }
        if (n == sizeof(thread) || n - sizeof(thread) >= sizeof(filter_comm)) {
            return -EINVAL;
        }
        for (i = sizeof(thread); digits && i < n; i++) {
            digits = word[i] >= '0' && word[i] <= '9';
        }
        for (i = sizeof(thread); digits && i < n; i++) {
            digit = (uint32_t)(word[i] - '0');
            if (tid > (0x7fffffffu - digit) / 10u) {
                return -EINVAL;
            }
            tid = tid * 10u + digit;
        }
        if (digits) {
            kind = FILTER_TID;
        }
    }
    flags = sched_lock_take();
    filter_kind = FILTER_NONE;
    for (i = 0; i < CALL_IOCTL_SLOTS; i++) {
        ioctls[i].blocks = 0;
    }
    ioctls_lost = 0;
    k_memset(switches, 0, sizeof(switches));
    switches_lost = 0;
    k_memset(blocks, 0, sizeof(blocks));
    k_memset(filter_comm, 0, sizeof(filter_comm));
    if (kind == FILTER_COMM) {
        k_memcpy(filter_comm, word + sizeof(thread), n - sizeof(thread));
    }
    filter_tid = tid;
    filter_kind = kind;
    k_barrier();
    tally_gen++;
    sched_lock_give(flags);
    return (int32_t)len;
}

/** Append a profile slot's entry, as `calls` names one: `syscall` and
 * its number, `vector` and its number, `ioctl` and its request in hex, or
 * `kernel 0` for a process in none, such as a kernel thread. */
static void text_entry(struct text *t, uint32_t entry, uint32_t cmd)
{
    int key = (int)entry - 1;

    if (entry == 0) {
        text_str(t, "kernel 0");
    } else if (key == CALL_IOCTL) {
        text_str(t, "ioctl ");
        text_hex(t, cmd);
    } else if (key < CALL_SYSCALLS || key == CALL_BIG) {
        text_str(t, "syscall ");
        text_dec(t, (uint64_t)(key < CALL_SYSCALLS ? key : CALL_SYSCALLS));
    } else {
        text_str(t, "vector ");
        text_dec(t, (uint64_t)(key - CALL_SYSCALLS));
    }
}

/** Hold every tick off the profile's table while `on`, and let them back
 * when not: the flag is set under `profile_lock`, so a tick counting a
 * sample when it is set finishes before this returns. `profile_mutex` is
 * held. */
static void profile_hold(int on)
{
    uint32_t flags = spin_lock_irqsave(&profile_lock);

    profile_held = on;
    spin_unlock_irqrestore(&profile_lock, flags);
}

int32_t callstat_profile_show(void *data, char *buf, uint32_t cap)
{
    struct text t;
    int i, f;

    (void)data;
    t.buf = buf;
    t.cap = cap;
    t.len = 0;
    mutex_lock(&profile_mutex);
    profile_hold(1);
    text_str(&t, "samples ");
    text_dec(&t, profile_samples);
    text_str(&t, "\nlost ");
    text_dec(&t, profile_lost);
    text_ch(&t, '\n');
    for (i = 0; profile && i < CALL_PROFILE_SLOTS; i++) {
        if (profile[i].count != 0) {
            text_entry(&t, profile[i].entry, profile[i].cmd);
            for (f = 0; f < CALL_PROFILE_FRAMES; f++) {
                text_ch(&t, ' ');
                text_hex(&t, profile[i].pc[f]);
            }
            text_ch(&t, ' ');
            text_dec(&t, profile[i].count);
            text_ch(&t, '\n');
        }
    }
    profile_hold(0);
    mutex_unlock(&profile_mutex);
    return (int32_t)t.len;
}

int32_t callstat_profile_store(void *data, const char __user *buf, uint32_t len)
{
    static const char kernel[6] = {'k', 'e', 'r', 'n', 'e', 'l'};
    char word[24];
    struct profile_slot *fresh = NULL, *old = NULL;
    uint32_t i, n, digit, tid = 0;
    int whole;

    (void)data;
    n = len < sizeof(word) ? len : sizeof(word);
    whole = n >= sizeof(kernel) && copy_from_user(word, buf, n) == 0;
    for (i = 0; whole && i < sizeof(kernel); i++) {
        whole = word[i] == kernel[i];
    }
    for (; whole && i < n && word[i] == ' '; i++) {
    }
    for (; whole && i < n && word[i] >= '0' && word[i] <= '9'; i++) {
        digit = (uint32_t)(word[i] - '0');
        if (tid > (0x7fffffffu - digit) / 10u) {
            return -EINVAL;
        }
        tid = tid * 10u + digit;
    }
    if (whole && i == n && n < len) {
        return -EINVAL;
    }
    mutex_lock(&profile_mutex);
    if (whole && !profile) {
        fresh = kzalloc(CALL_PROFILE_SLOTS * sizeof(*fresh));
        if (!fresh) {
            mutex_unlock(&profile_mutex);
            return -ENOMEM;
        }
    }
    profile_hold(1);
    if (fresh) {
        profile = fresh;
    } else if (whole) {
        k_memset(profile, 0, CALL_PROFILE_SLOTS * sizeof(*profile));
    } else {
        old = profile;
        profile = NULL;
    }
    profile_samples = 0;
    profile_lost = 0;
    profile_tid = tid;
    profile_on = whole;
    profile_hold(0);
    mutex_unlock(&profile_mutex);
    kfree(old);
    return (int32_t)len;
}
