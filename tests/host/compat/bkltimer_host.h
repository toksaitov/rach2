/* What compat/bkltimer_host.c gives a test beside the timers' own calls. */
#ifndef BKLTIMER_HOST_H
#define BKLTIMER_HOST_H

#include "../../../rach2/sys/bkltimer.h"

/** Run each started timer whose time has come by the tick count, once, and
 * return how many ran: the work alone for a timer of the network's or of
 * locks of its own (`own_timer_event`), and its function for any other. */
int bkl_timers_pass(void);

/** The function of a timer of the network's (network/net.h). */
void net_timer_event(struct hrtimer *timer);

/** The function of one whose work is done beside other packets. */
void net_timer_event_beside(struct hrtimer *timer);

/** What a pass runs after the work of a timer of the network's, as the
 * kernel's `net_timer_event` and `net_timer_event_beside` drain the loopback
 * backlog, or NULL. */
extern void (*bkl_host_net_drain)(void);

/** The ticks until `t` runs, 0 when it is due, or -1 when it is not started. */
int64_t bkl_timer_left(const struct bkl_timer *t);

#endif
