/*
 * tcp.h: the RDP server's TCP sockets: the listeners, and the options of a
 * client's connection.
 */

#ifndef RDP_TCP_H
#define RDP_TCP_H

#include <stddef.h>
#include <stdint.h>

/* The most listening sockets one address can give: IPv6 and IPv4. */
#define RDP_TCP_MAX_LISTEN 4

/**
 * Listen on `addr`, a numeric address or NULL for every address of both
 * families, at `port`. Writes the sockets to fds[] and returns how many, or
 * -errno with a message on stderr.
 */
int rdp_tcp_listen(const char *addr, const char *port, int fds[RDP_TCP_MAX_LISTEN]);

/**
 * Set a client's connection for interactive use: no Nagle delay, and a
 * connection that stops answering is closed within about a minute, by
 * keepalive probes while it is idle and by TCP_USER_TIMEOUT while data waits.
 */
void rdp_tcp_tune(int fd);

/** Write the peer's address and port, as "ADDR:PORT", to `buf`. */
void rdp_tcp_peer(int fd, char *buf, size_t size);

/** The peer's address alone, an IPv4 one mapped into IPv6; zero if unknown. */
void rdp_tcp_address(int fd, uint8_t addr[16]);

/** The port a socket is bound to, which port 0 lets the kernel choose. */
int rdp_tcp_port(int fd);

/** Bytes written to the socket that the peer has not acknowledged, or -1. */
long rdp_tcp_unsent(int fd);

#endif
