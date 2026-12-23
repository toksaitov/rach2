#ifndef _APICTIMER_H_
#define _APICTIMER_H_

#include "acpi.h"
#include "pit.h"

#include "../../lib/kint.h"

/*
 * apictimer: the local APIC's own inputs when the I/O APIC takes the
 * machine's lines: `LINT0` and `LINT1`, and the timer as the tick.
 *
 * The timer counts at a rate no register states, a divided bus clock, so it
 * is measured at boot against a counter whose rate is known: the HPET, the
 * ACPI PM timer when there is no HPET, or the 8254 when there is neither.
 * Everything here works on the running processor's own local APIC, so each
 * processor sets up its own.
 */

/**
 * Write this processor's `LINT0` and `LINT1`: each masked, but where the
 * MADT gives it as this processor's NMI input, which it then delivers with
 * the polarity the MADT says. Masking `LINT0` ends the 8259's interrupts,
 * which the firmware sends through it as external interrupts.
 */
void apic_lint_init(const struct acpi_info *a);

/* The tick's vector, the one the 8254's line 0 has through the 8259. */
#define APIC_TIMER_VECTOR 32

/**
 * Measure this processor's timer over 20 ms of the reference counter
 * (refclock.h), or, when there is none, over three waits of 20 ms on the
 * 8254 (`pit_wait_counts`), taking the lowest rate, with interrupts off and
 * the timer masked, and leave the timer stopped: its counts in one tick at
 * `hz` ticks a second, and the reference's name, or "pit", in `*against`.
 * 0 when the reference stopped, the timer did not count, or `hz` is 0.
 */
uint32_t apic_timer_calibrate(uint32_t hz, const char **against);

/** Start this processor's timer, periodic, raising `APIC_TIMER_VECTOR`
 * every `counts` counts, which is a tick at `hz`, with no time between
 * ticks armed. */
void apic_timer_start(uint32_t counts, uint32_t hz);

/** Enable one-shot events on the tick's vector after its rate is measured
 * as `counts` counts per tick. Zero leaves periodic mode alone. */
void apic_hr_init(uint32_t counts);

#define APIC_HR_TICK  1
#define APIC_HR_EVENT 2
#define APIC_HR_SLICE 4
#define APIC_HR_QUEUE 8

/** Classify a timer interrupt, and advance its deadlines: any of a scheduler
 * tick, an event, and the time of a timer in this processor's tree
 * (APIC_HR_QUEUE), and the end of the running thread's slice where neither
 * a tick nor an event comes with it (APIC_HR_SLICE). Zero acknowledges a
 * stale idle interrupt, or one raised before a hold-off (`apic_hr_leave`)
 * that has not ended, only. Other vectors return APIC_HR_TICK for normal
 * dispatch; so does periodic mode, with APIC_HR_QUEUE while a timer waits,
 * which each tick then looks at. Interrupts are off, before the router takes
 * the big lock. */
int apic_hr_entry(uint32_t vector);

/** End a timer interrupt of `vector` after its handlers, before the
 * return: at the third in a row that ends past the next expiry, hold the
 * timer off for as long as the three took, at most 100 ms, so that the code
 * they interrupted runs before the next. Interrupts are off. */
void apic_hr_leave(uint32_t vector);

/** Serve the event part of a local timer interrupt, with interrupts off
 * inside the router's IRQ context and without the big lock. */
void apic_hr_interrupt(isr_params_t *params);

/** Serve a local timer interrupt that is the end of a slice alone: the
 * scheduler charges the running thread and asks for a switch or arms the
 * next end (`sched_slice_rearm`), and nothing else is looked at, as Linux's
 * hrtick does (kernel/sched/core.c). In `apic_hr_interrupt`'s context. */
void apic_slice_interrupt(void);

/** Serve the timers of this processor's tree in a local timer interrupt
 * (`timer_queue_pass`), before its other parts, and program the next, unless
 * the timer is periodic. In `apic_hr_interrupt`'s context. */
void apic_queue_interrupt(void);

/** The shared tick and event vector, or zero before events are enabled. */
int apic_hr_vector(void);

/* The clock's counters under a tick that is not the 8259's: the APIC timer
 * itself, and the 8254 through the I/O APIC. */
extern const struct tick_counter apic_timer_counter;
extern const struct tick_counter apic_pit_counter;

#endif /* _APICTIMER_H_ */
