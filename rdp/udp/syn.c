/*
 * syn.c: reading the cookie hash from the first datagram of an RDP-UDP
 * connection.
 */

#include <string.h>

#include "syn.h"

/* A SYN is padded to the sender's MTU, at least this ([MS-RDPEUDP] 3.1.5.1.1). */
#define MIN_MTU 1132

/* RDPUDP_FEC_HEADER.uFlags, 2.2.2.1. */
#define FLAG_SYN            0x0001
#define FLAG_ACK            0x0004
#define FLAG_CORRELATION_ID 0x0800
#define FLAG_SYNEX          0x1000

#define SYNEX_VERSION_VALID 0x0001 /* RDPUDP_SYNDATAEX_PAYLOAD.uSynExFlags, 2.2.2.9 */
#define VERSION_3           0x0101

#define FEC_HEADER  8  /* RDPUDP_FEC_HEADER */
#define SYNDATA     8  /* RDPUDP_SYNDATA_PAYLOAD, 2.2.2.5 */
#define CORRELATION 32 /* RDPUDP_CORRELATION_ID_PAYLOAD, 2.2.2.8 */

/** A 16-bit field; the headers of this version are big-endian. */
static unsigned be16(const uint8_t *p)
{
    return (unsigned)p[0] << 8 | p[1];
}

int rdp_udp_syn_hash(const uint8_t *data, size_t len, uint8_t hash[32])
{
    static const uint8_t no_source_ack[4] = {0xff, 0xff, 0xff, 0xff};
    const uint8_t *p = data + FEC_HEADER + SYNDATA;
    unsigned flags;

    /* Every offset below is within the shortest SYN. */
    if (len < MIN_MTU || memcmp(data, no_source_ack, sizeof(no_source_ack)) != 0)
        return 0;
    flags = be16(data + 6);
    if (!(flags & FLAG_SYN) || (flags & FLAG_ACK) || !(flags & FLAG_SYNEX))
        return 0;
    if (flags & FLAG_CORRELATION_ID)
        p += CORRELATION;
    if (!(be16(p) & SYNEX_VERSION_VALID) || be16(p + 2) != VERSION_3)
        return 0;
    memcpy(hash, p + 4, 32);
    return 1;
}
