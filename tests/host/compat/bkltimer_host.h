/* What compat/bkltimer_host.c gives a test beside the timers' own calls. */
#ifndef BKLTIMER_HOST_H
#define BKLTIMER_HOST_H

#include "../../../rach2/sys/bkltimer.h"

/** Run each started timer whose time has come by the tick count, once, and
 * return how many ran. */
int bkl_timers_pass(void);

/** The ticks until `t` runs, 0 when it is due, or -1 when it is not started. */
int64_t bkl_timer_left(const struct bkl_timer *t);

#endif
