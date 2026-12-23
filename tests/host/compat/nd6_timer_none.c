/* The timer of neighbour discovery for a host test without nd6.c: it keeps
 * the soonest deadline set, which a test may take as the time of its next
 * pass, and runs nothing. */
#include "nd6_timer_none.h"

#include "../../../rach2/sys/network/ip6/nd6.h"
#include "../../../rach2/sys/timer.h"

int nd6_timer_set;
uint32_t nd6_timer_tick;

/** Keep `tick` when it is the soonest, the next tick's at the earliest. */
void nd6_by(uint32_t tick)
{
    uint32_t now = (uint32_t)kernel_ticks;

    if ((int32_t)(tick - now) < 1) {
        tick = now + 1;
    }
    if (!nd6_timer_set || (int32_t)(tick - nd6_timer_tick) < 0) {
        nd6_timer_set = 1;
        nd6_timer_tick = tick;
    }
}

/** The same for a whole count, of which these tests set only near ones. */
void nd6_by_count(uint64_t tick)
{
    nd6_by(tick > kernel_ticks ? (uint32_t)tick : (uint32_t)kernel_ticks);
}

/** A look at the links is a pass at the next tick. */
void nd6_link_changed(void)
{
    nd6_by_count(0);
}
