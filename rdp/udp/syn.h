/*
 * syn.h: the first datagram of an RDP-UDP connection ([MS-RDPEUDP]), which
 * names the RDP connection it belongs to.
 */

#ifndef RDP_UDP_SYN_H
#define RDP_UDP_SYN_H

#include <stddef.h>
#include <stdint.h>

/* The largest datagram a client may send: FreeRDP's tunnel takes no more. */
#define RDP_UDP_MAX_DATAGRAM 2304

/**
 * Take the cookie hash from a client's SYN. Returns 1 with `hash` filled, or
 * 0 when the datagram is no SYN of protocol version 3 or is cut short.
 */
int rdp_udp_syn_hash(const uint8_t *data, size_t len, uint8_t hash[32]);

#endif
