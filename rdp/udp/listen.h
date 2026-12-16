/*
 * listen.h: the UDP sockets that stand beside the RDP server's TCP ones.
 */

#ifndef RDP_UDP_LISTEN_H
#define RDP_UDP_LISTEN_H

#include "tcp.h"

/**
 * Bind a UDP socket on the address and port of each of the `n` TCP sockets
 * `tcp`, since a client sends its datagrams where it connected. Returns how
 * many were bound, in `fds`, or -errno when one could not be, with none left
 * open.
 */
int rdp_udp_listen(const int *tcp, int n, int fds[RDP_TCP_MAX_LISTEN]);

/** Give one end of a relay's pair room for a burst of datagrams. */
void rdp_udp_room(int fd);

#endif
