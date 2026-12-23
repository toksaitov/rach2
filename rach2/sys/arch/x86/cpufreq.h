/* /sys/devices/system/cpu/cpufreq, the rates a processor states (cpufreq.c). */
#ifndef _CPUFREQ_H_
#define _CPUFREQ_H_

#include "../../lib/kint.h"

/* The rates of a processor, in kHz. */
struct cpufreq_rates {
    uint32_t min;
    uint32_t max; /* the highest turbo rate where turbo is on */
};

/**
 * Read the rates the running processor states into `*r`, as Linux's
 * intel_pstate computes them: 1, or 0, `*r` unchanged, for a processor that
 * states none. `tsc_khz` is the TSC's rate, which the stated highest rate
 * without turbo must equal within a hundredth, since the registers count in
 * units of 100 MHz only from Sandy Bridge on.
 */
int cpufreq_read(uint32_t tsc_khz, struct cpufreq_rates *r);

/**
 * Make /sys/devices/system/cpu/cpufreq/policyN and the link cpuN/cpufreq to
 * it for each processor online, all taken to be like the running one; none
 * where `cpufreq_read` finds no rates, as Linux has none without a cpufreq
 * driver. Called by `platform_cpus_started` once the processors are
 * started; a failure is logged.
 */
void cpufreq_start(void);

#endif /* _CPUFREQ_H_ */
