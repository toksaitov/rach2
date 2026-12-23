/* What compat/hrtimer_host.c gives a test beside the timers' own calls. */
#ifndef HRTIMER_HOST_H
#define HRTIMER_HOST_H

#include "../../../rach2/sys/hrtimer.h"

/** Run each started timer whose time has come by the test's
 * `rtc_monotonic_ns`, once, and return how many ran. */
int hrtimers_pass(void);

/** The nanoseconds until `timer` runs, 0 when it is due, or -1 when it is not
 * started. */
int64_t hrtimer_left(const struct hrtimer *timer);

#endif
