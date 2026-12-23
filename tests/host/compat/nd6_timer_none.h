/* What compat/nd6_timer_none.c gives a test. */
#ifndef ND6_TIMER_NONE_H
#define ND6_TIMER_NONE_H

#include "../../../rach2/sys/lib/kint.h"

/* Whether a deadline is set, which the test clears when it makes the pass,
 * and the low half of its tick. */
extern int nd6_timer_set;
extern uint32_t nd6_timer_tick;

#endif
