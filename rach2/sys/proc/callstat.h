/*
 * callstat.h: the counts of the kernel's entries, by system call, ioctl
 * request and vector, and the samples of the kernel's time, which debugfs
 * shows as `calls` and `profile`.
 */
#ifndef _CALLSTAT_H_
#define _CALLSTAT_H_

#include "../lib/kint.h"
#include "../lib/kuser.h"

struct process;

/* The keys of the entries: a system call's number below CALL_SYSCALLS, then
 * each vector's, then one for the system calls numbered past the first range,
 * and the profile's key for an ioctl, which keeps its request beside it. */
#define CALL_SYSCALLS 512
#define CALL_BIG      (CALL_SYSCALLS + 256)
#define CALL_KEYS     (CALL_BIG + 1)
#define CALL_IOCTL    CALL_KEYS

/* The ioctl requests the counts keep apart, the slots of the profile, and the
 * frames a sample of it keeps: the instruction and three callers. */
#define CALL_IOCTL_SLOTS    256
#define CALL_PROFILE_SLOTS  16384
#define CALL_PROFILE_FRAMES 4

/** Give processor `cpu` counts of its own, before it starts; one without them,
 * for want of memory, does not count. */
void callstat_cpu_init(int cpu);

/** Count the interrupt or exception by `vector` and mark the current process,
 * if any, as in it, which the profile's samples name. Returns the mark it
 * replaced, for `callstat_leave`. Interrupts are off. */
uint32_t callstat_enter(uint32_t vector);

/** Put back the mark `callstat_enter` replaced, on the same process, which
 * keeps its mark while it sleeps and has it on any processor. */
void callstat_leave(uint32_t mark);

/** Return the slot of ioctl request `cmd` plus one, for `callstat_call`, or 0
 * when every slot its hash names holds another request. Any processor may call
 * it. */
int callstat_ioctl(uint32_t cmd);

/** Count the system call `nr` that ends now, and the same again as an i386
 * call on x86-64 for `compat` set and, for `ioctl` above 0, under that
 * request's slot. With the cycle account on (`sched_cycle_account`) its time
 * counts too, from `start`, the cycle count at its entry, to now, its sleeps
 * among it; a `start` of 0 counts the call alone. Interrupts are off. */
void callstat_call(uint32_t nr, int compat, int ioctl, uint64_t start);

/**
 * Note a switch from `old`, this processor's current thread, to `next` when
 * `old` is the thread the counts are of alone (`callstat_calls_store`): one
 * that leaves `old` ready, under the thread switched to, as a yield's for
 * `yielded` and as a preemption's otherwise, and a sleep under the system call
 * `old` sleeps in, and its ioctl request. Called by `schedule` with the run
 * queues' lock held and interrupts off, before `next` is made current; nothing
 * while no thread is chosen.
 */
void callstat_switch(const struct process *old, const struct process *next, int yielded);

/** Sample the kernel's time from the tick, which found this processor in
 * kernel mode at `pc`, with the frame pointer `fp`, which gives its callers,
 * in the current process's entry: nothing until a write of `profile` asks for
 * samples (`callstat_profile_store`). The tick calls it for any kernel-mode
 * frame but an idle halt. Interrupts are off. */
void callstat_sample(uintptr_t pc, uintptr_t fp);

/**
 * The entry key of the system call thread `p` is in the body of, from its
 * number (`orig_nr`) and frame: CALL_IOCTL for an ioctl of either ABI, with its
 * request in `cmd`, else the call's key, `cmd` 0; -1 for none. Defined by the
 * architecture (arch/x86/isr.c).
 */
int isr_call_entry(const struct process *p, uint32_t *cmd);

/** Write the counts as debugfs's `calls` shows them, as far as `cap` bytes at
 * `buf` go, and return the whole text's length: for each system call, vector
 * and ioctl request with any count, the calls and their time from entry to
 * return in microseconds, then the chosen thread's switches and sleeps. */
int32_t callstat_calls_show(void *data, char *buf, uint32_t cap);

/**
 * Zero the counts, keeping the requests in their slots, and choose the thread
 * they count from now on: the thread whose ID is TID for a write of
 * `thread TID`, each thread named NAME for `thread NAME`, a name of up to 15
 * bytes that is not all digits, and every thread for any other write; a name of
 * digits alone is a TID, and -EINVAL past 2147483647. `len`, or -EINVAL for a
 * `thread` write with no name or one too long. Takes the run queues' lock,
 * under which switches are noted; the processors' counts start again at their
 * next count in a new generation.
 */
int32_t callstat_calls_store(void *data, const char __user *buf, uint32_t len);

/** Write the profile as debugfs's `profile` shows it: the samples, those a
 * full table lost, and for each entry, instruction and three callers sampled,
 * its count. No tick samples while the text is written, so that the slots'
 * counts and `lost` sum to `samples`. May sleep. */
int32_t callstat_profile_show(void *data, char *buf, uint32_t cap);

/** Zero the profile and return `len`. A write that begins with `kernel` has
 * every tick in kernel mode sampled from now on, or, with a thread's ID after a
 * space, those in that thread; any other write ends the samples. A thread ID
 * above 2147483647, or one cut off by the 24 bytes read, fails with -EINVAL and
 * a start without the memory for the table with -ENOMEM, and both change
 * nothing. No tick samples while the table is zeroed. May sleep. */
int32_t callstat_profile_store(void *data, const char __user *buf, uint32_t len);

#endif /* _CALLSTAT_H_ */
