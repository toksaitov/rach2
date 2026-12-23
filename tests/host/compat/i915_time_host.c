/* The i915 fixtures advance a millisecond clock independently of HZ. */
#include "../../../rach2/sys/rtc.h"
#include "../../../rach2/sys/proc/smp.h"
#include "../../../rach2/sys/timer.h"

/** Read the fixtures' explicit millisecond count as monotonic nanoseconds. */
int64_t rtc_monotonic_ns(void)
{
    return (int64_t)kernel_ticks * 1000000u;
}

/** No cycles are counted, but where the test counts them. */
__attribute__((weak)) uint64_t arch_cycles(void)
{
    return 0;
}

/** Nothing is charged. */
__attribute__((weak)) uint64_t bkl_tick_charge(int part, uint64_t start)
{
    (void)part;
    return start;
}
