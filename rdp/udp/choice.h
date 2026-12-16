/*
 * choice.h: whether a client is offered UDP, from what its earlier
 * connections measured on the same path.
 */

#ifndef RDP_UDP_CHOICE_H
#define RDP_UDP_CHOICE_H

#include <stdint.h>
#include <sys/types.h>

#include "proto.h"

/**
 * Whether to offer UDP to `uid`'s client at `addr`, an IPv6 address or a
 * mapped IPv4 one, at `now`, milliseconds of the monotonic clock. Returns 1
 * to offer it; *why says in either case what decided, for the log.
 */
int rdp_choice_offer(uid_t uid, const uint8_t addr[16], long long now, const char **why);

/** Take what a connection of that client measured or lost. */
void rdp_choice_report(uid_t uid, const uint8_t addr[16], long long now,
                       const struct rdp_msg_path *m);

/** What a report's delay, lateness and backlog cost the user, in ms. */
double rdp_choice_cost(const struct rdp_msg_path *m);

#endif
