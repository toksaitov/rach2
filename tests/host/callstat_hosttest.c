/**
 * Host test of proc/callstat.c: the counts of the kernel's entries that debugfs
 * shows as `calls`, and the samples of its time that it shows as `profile`.
 *
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/kheap_host.c tests/host/compat/spinlock_host.c
 * host-deps: tests/host/compat/kirq_none.c tests/host/compat/mutex_none.c
 * host-deps: tests/host/compat/atomic_host.c
 * host-cflags: -DRACH2_HOST_CPU
 *
 * callstat.c is included whole. The rows run it as processor 0 or 1
 * (`host_cpu`), whose current threads are the test's records, and read the
 * texts as a program reads the files. A cycle is a microsecond.
 *
 * The rows of `calls`: each processor counts in its own rows, which a read
 * sums; a call of the i386 ABI counts in that ABI's line too, a number past the
 * table in one line, a vector under its number, and an entry's mark nests; the
 * time from a call's entry to its return; an ioctl's request, whose slot stays
 * its own, and the calls that found none; a write that zeroes the counts and
 * chooses a thread by number or name, whose calls alone count from then on,
 * with its switches and its sleeps; and the writes refused.
 *
 * The rows of `profile`: nothing is sampled until a write of `kernel`; a sample
 * has the instruction and the callers on the thread's kernel stack, and stops
 * at a saved frame pointer above it, the user's value that the outermost
 * kernel frame holds; equal samples count in one line, under the entry the
 * thread is in; `kernel TID` samples one thread; and any other write ends the
 * samples and zeroes them.
 *
 * Returns 0 when every row passes, 1 otherwise.
 */

#include "proc/callstat.c"

#include <string.h>

extern long kheap_host_fail_in; /* of kheap_host.c: the allocation that fails */

extern int printf(const char *format, ...);

static int fails;

struct percpu cpu_table[NR_CPUS];
unsigned int host_cpu;

/* The threads the rows run: two of programs and a kernel thread's record. */
static process_t caller, other, worker;

/* The cycle counter, which the rows move. */
static uint64_t cycles_now;

/* What `isr_call_entry` answers: the key and request of the call a thread is
 * in the body of. */
static int body_key = -1;
static uint32_t body_cmd;

/** Count a failure and print `row` when `ok` is 0. */
static void check(int ok, const char *row)
{
    if (!ok) {
        printf("callstat-hosttest: fail: %s\n", row);
        fails++;
    }
}

/** `cycles_now`. */
uint64_t arch_cycles(void)
{
    return cycles_now;
}

/** A cycle is a microsecond. */
uint64_t timer_cycles_us(uint64_t cycles)
{
    return cycles;
}

/** What the row says the thread is in the body of. */
int isr_call_entry(const struct process *p, uint32_t *cmd)
{
    (void)p;
    *cmd = body_cmd;
    return body_key;
}

/** Nothing: the rows run one at a time, so no slot is being claimed. */
void arch_relax(void)
{}

/** The run queues' lock: one thread, so there is nothing to take; flags 0. */
uint32_t sched_lock_take(void)
{
    return 0;
}

/** Give back what `sched_lock_take` took: nothing here. */
void sched_lock_give(uint32_t flags)
{
    (void)flags;
}

/** Copy `n` bytes from `src`: the test's user memory is its own. */
int copy_from_user(void *dst, const void __user *src, size_t n)
{
    memcpy(dst, (const void *)src, n);
    return 0;
}

/* The text of the last read. */
static char text[65536];

/** Read `calls`, and tell whether a line of it begins with `line`. */
static int calls_have(const char *line)
{
    const char *at;

    text[callstat_calls_show(NULL, text, sizeof(text) - 1)] = '\0';
    at = strstr(text, line);
    return at && (at == text || at[-1] == '\n');
}

/** Read `profile`, and tell whether it has `part`. */
static int profile_has(const char *part)
{
    text[callstat_profile_show(NULL, text, sizeof(text) - 1)] = '\0';
    return strstr(text, part) != NULL;
}

/** Write `word` to `calls`; what the write returns. */
static int calls_write(const char *word)
{
    return callstat_calls_store(NULL, (const char __user *)word, (uint32_t)strlen(word));
}

/** Write `word` to `profile`; what the write returns. */
static int profile_write(const char *word)
{
    return callstat_profile_store(NULL, (const char __user *)word, (uint32_t)strlen(word));
}

/** Count one call of `nr` on processor `cpu`, begun at cycle `start`. */
static void call_on(int cpu, uint32_t nr, int compat, uint64_t start)
{
    host_cpu = (unsigned int)cpu;
    callstat_call(nr, compat, 0, start);
    host_cpu = 0;
}

/** The counts of the calls and the vectors. */
static void row_calls(void)
{
    uint32_t outer, inner;

    call_on(0, 39, 0, 0);
    call_on(1, 39, 0, 0);
    call_on(1, 39, 0, 0);
    check(tally[0][39].calls == 1 && tally[1][39].calls == 2 && calls_have("syscall 39 3 0\n"),
          "each processor counts its calls, and a read sums them");
    call_on(1, 39, 1, 0);
    check(calls_have("syscall 39 4 0\n") && calls_have("ia32 39 1 0\n"),
          "a call of the i386 ABI counts under its number and in that ABI's own line");
    call_on(0, 5000, 1, 0);
    check(calls_have("syscall 512 1 0\n") && !calls_have("ia32 512"),
          "a number past the table counts in the line past the numbers");
    cycles_now = 100;
    call_on(0, 7, 0, 60);
    call_on(1, 7, 0, 75);
    check(calls_have("syscall 7 2 65\n"), "a call's time runs from its entry to its return");

    outer = callstat_enter(14);
    inner = callstat_enter(32);
    check(outer == 0 && inner == 15 && caller.entry_vector == 33,
          "an entry inside another marks the thread as in the inner one");
    callstat_leave(inner);
    check(caller.entry_vector == 15, "and its return puts the outer one's mark back");
    callstat_leave(outer);
    check(caller.entry_vector == 0 && calls_have("vector 14 1 0\n") &&
              calls_have("vector 32 1 0\n"),
          "each entry counts under its vector");
}

/** The chosen thread's switches and its sleeps in calls. */
static void row_switches(void)
{
    caller.state = PROC_READY;
    callstat_switch(&caller, &other, 1);
    callstat_switch(&caller, &other, 0);
    callstat_switch(&other, &caller, 1);
    check(calls_have("switch 42 1 1 second\n") && !calls_have("switch 41"),
          "a switch from the chosen thread counts by the thread switched to, a yield apart");
    caller.state = PROC_BLOCKED;
    caller.in_syscall = PROC_IN_CALL;
    caller.orig_nr = 202;
    body_key = 202;
    callstat_switch(&caller, &other, 0);
    caller.orig_nr = 16;
    body_key = CALL_IOCTL;
    body_cmd = 0xc0406469u;
    callstat_switch(&caller, &other, 0);
    caller.in_syscall = 0;
    callstat_switch(&caller, &other, 0);
    check(calls_have("block syscall 202 1\n") && calls_have("block syscall 16 1\n") &&
              calls_have("block ioctl 0xc0406469 1\n") && calls_have("block syscall 512 1\n"),
          "its sleeps count by system call, by ioctl request, and outside any");
    caller.state = PROC_READY;
    body_key = -1;
    body_cmd = 0;
}

/** The choice of a thread, and what a write zeroes and refuses. */
static void row_filter(void)
{
    check(calls_write("thread 41\n") == 10 && calls_have("thread 41\n") &&
              !calls_have("syscall ") && !calls_have("vector "),
          "a write zeroes the counts of every processor and chooses a thread");
    call_on(0, 39, 0, 0);
    call_on(1, 39, 0, 0);
    check(calls_have("syscall 39 1 0\n"), "whose calls alone count from then on");
    row_switches();
    check(calls_write("thread second") == 13 && calls_have("thread second\n") &&
              !calls_have("switch 42") && !calls_have("block "),
          "a thread is chosen by its name too, and the switches and sleeps begin again");
    call_on(0, 39, 0, 0);
    call_on(1, 39, 0, 0);
    call_on(1, 39, 0, 0);
    check(calls_have("syscall 39 2 0\n"), "and counts by it");
    check(calls_write("thread ") == -EINVAL && calls_write("thread sixteen-letters-") == -EINVAL &&
              calls_write("thread 2147483648") == -EINVAL && calls_have("syscall 39 2 0\n"),
          "a write with no name, a name too long or a number too large is refused and zeroes "
          "nothing");
    check(calls_write("0") == 1 && !calls_have("thread ") && !calls_have("syscall "),
          "any other write counts every thread again, from 0");
}

/** The slots of the ioctl requests, the last row of `calls`, since a slot stays
 * its request's. */
static void row_ioctls(void)
{
    int a = callstat_ioctl(0xc0406469u), b = callstat_ioctl(0x80086401u), lost = 0;
    uint32_t cmd;

    check(a > 0 && b > 0 && a != b && callstat_ioctl(0xc0406469u) == a,
          "an ioctl request keeps its slot, and another takes a second");
    callstat_call(16, 0, a, 0);
    callstat_call(16, 0, b, 0);
    callstat_call(16, 0, a, 0);
    check(calls_have("syscall 16 3 0\n") && calls_have("ioctl 0xc0406469 2 0\n") &&
              calls_have("ioctl 0x80086401 1 0\n") && calls_have("ioctl_lost 0\n"),
          "an ioctl counts under its number and its request");
    for (cmd = 1; cmd <= 4 * CALL_IOCTL_SLOTS; cmd++) {
        lost += callstat_ioctl(cmd) == 0;
    }
    check(lost > 0 && callstat_ioctl(0xc0406469u) == a && (int)ioctls_lost == lost,
          "a request that finds no slot is counted as lost, and the slots stay their requests'");
}

/* A kernel stack with room above its top, where the user's frame pointer
 * leads, and the word there that the walk must not read. */
#define STACK_WORDS (KERNEL_STACK_SIZE / sizeof(uintptr_t))
static uintptr_t stack_model[STACK_WORDS + 4];
#define ABOVE_SECRET 0x5ec2e7u

/** The samples: which are taken, what one holds and how they are counted. */
static void row_profile(void)
{
    uintptr_t *k = stack_model, fp = (uintptr_t)&k[STACK_WORDS - 8];

    k[STACK_WORDS - 8] = (uintptr_t)&k[STACK_WORDS - 4];
    k[STACK_WORDS - 7] = 0x1111u;
    k[STACK_WORDS - 4] = (uintptr_t)&k[STACK_WORDS + 2];
    k[STACK_WORDS - 3] = 0x2222u;
    k[STACK_WORDS + 3] = ABOVE_SECRET;
    caller.kernel_stack = (uintptr_t)&k[STACK_WORDS];
    callstat_sample(0xaaau, fp);
    check(profile_has("samples 0\nlost 0\n"), "nothing is sampled before a write asks for it");

    kheap_host_fail_in = 1;
    check(profile_write("kernel\n") == -ENOMEM && !profile_on,
          "a start without memory for the table fails and starts nothing");
    kheap_host_fail_in = 0;
    check(profile_write("kernel\n") == 7, "a write of kernel starts the samples");
    callstat_sample(0xaaau, fp);
    callstat_sample(0xaaau, fp);
    check(profile_has("samples 2\nlost 0\nkernel 0 0xaaa 0x1111 0x2222 0x0 2\n"),
          "a sample has the callers on the kernel stack, none above it, and equal ones count once");
    caller.entry_vector = 33;
    callstat_sample(0xbbbu, 0);
    caller.entry_vector = 0;
    caller.in_syscall = PROC_IN_CALL;
    body_key = 3;
    callstat_sample(0xcccu, 0);
    body_key = CALL_IOCTL;
    body_cmd = 0xc0406469u;
    callstat_sample(0xdddu, 0);
    caller.in_syscall = 0;
    body_key = -1;
    body_cmd = 0;
    check(profile_has("\nvector 32 0xbbb 0x0 0x0 0x0 1\n") &&
              profile_has("\nsyscall 3 0xccc 0x0 0x0 0x0 1\n") &&
              profile_has("\nioctl 0xc0406469 0xddd 0x0 0x0 0x0 1\n") && profile_has("samples 5\n"),
          "each under the vector, the call or the request the thread is in");

    check(profile_write("kernel 43") == 9 && profile_has("samples 0\n"),
          "a write that names a thread zeroes the samples");
    callstat_sample(0xaaau, fp);
    cpu_table[0].current = &worker;
    callstat_sample(0xeeeu, 0);
    cpu_table[0].current = &caller;
    check(profile_has("samples 1\nlost 0\nkernel 0 0xeee "), "and samples that thread alone");
    check(profile_write("kernel 2147483648") == -EINVAL && profile_has("samples 1\n"),
          "a number too large is refused and changes nothing");
    check(profile_write("0") == 1 && profile_has("samples 0\n"), "any other write zeroes them");
    check(profile == NULL, "and frees the table");
    callstat_sample(0xaaau, fp);
    check(profile_has("samples 0\n"), "and ends them");
}

/** Run every row; 0 when each passes, 1 otherwise. */
int main(void)
{
    caller.pid = 41;
    memcpy(caller.comm, "first", 6);
    other.pid = 42;
    memcpy(other.comm, "second", 7);
    worker.pid = 43;
    memcpy(worker.comm, "worker", 7);
    cpu_table[0].current = &caller;
    cpu_table[1].current = &other;
    callstat_cpu_init(1);

    row_calls();
    row_filter();
    row_ioctls();
    row_profile();

    kfree(tally[1]);
    if (fails) {
        printf("callstat-hosttest: result: fail: %d rows\n", fails);
        return 1;
    }
    printf("callstat-hosttest: result: pass\n");
    return 0;
}
