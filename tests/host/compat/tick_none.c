/* The kernel's tick for a host test in which no time passes (timer.h). */
#include "../../../rach2/sys/timer.h"

/** The ticks since the start: none. */
uint64_t tick_count(void)
{
    return 0;
}
