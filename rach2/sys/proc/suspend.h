/*
 * suspend.h: suspend to idle, the sleep state Linux calls `freeze`.
 *
 * Writing `freeze` or `mem` to /sys/power/state holds every process but
 * the writer, which waits while the processors idle, and lets them go again
 * at a wake event: the clock's alarm or a key. Interrupts go on being
 * taken, and the clocks go on counting, since nothing of the machine is
 * powered down.
 */
#ifndef _SUSPEND_H_
#define _SUSPEND_H_

struct process;

/**
 * Suspend to idle until a wake event, as the current process. 0 at the
 * wake, -EBUSY while another suspend holds the processes, -EINTR when a
 * signal ends the wait.
 */
int suspend_to_idle(void);

/** Keep every suspend and every other shutdown out, for good: the caller stops
 * the machine and never gives the lock back, as Linux's reboot(2) holds
 * `system_transition_mutex` over its end (kernel/reboot.c). A second caller
 * sleeps for ever. Waits for the suspend in force to end. */
void suspend_shut(void);

/** Whether the scheduler may run `p` now: any process, but while a suspend
 * holds them only the one that suspended and the thread kept
 * (`suspend_keep`). */
int suspend_lets_run(const struct process *p);

/** Let the kernel thread `p` run while a suspend holds the processes: the USB
 * thread, which hands a key of a USB keyboard to the input layer, as Linux's
 * freezer passes over a thread that is not freezable. The one thread is named
 * once, when it is made, and never ends. */
void suspend_keep(const struct process *p);

/** A wake event: a suspend in force ends. Any context, without the big lock. */
void suspend_wake(void);

#endif /* _SUSPEND_H_ */
