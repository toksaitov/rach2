/* The connection tuples and state used by packet filters and translation. */
#ifndef _CONNTRACK_H_
#define _CONNTRACK_H_

#include "../../lib/kint.h"

struct net_pkt;
struct netns;
struct socket;

/* The bits returned by nftables' ct state expression. */
#define CT_INVALID     1u
#define CT_ESTABLISHED 2u
#define CT_RELATED     4u
#define CT_NEW         8u
#define CT_UNTRACKED   64u

/* A directional key. Addresses are in wire order, with twelve zero bytes
 * after an IPv4 address. Echo uses the source port for its identifier and
 * keeps the message type in icmp_type. Ports are in host order. */
struct ct_tuple {
    uint8_t src[16];
    uint8_t dst[16];
    uint16_t sport;
    uint16_t dport;
    uint8_t family; /* NET_HOOK_IPV4 or NET_HOOK_IPV6 */
    uint8_t proto;
    uint8_t icmp_type;
};

struct ct_packet {
    struct ct_tuple tuple;
    uint32_t offset; /* first byte of the transport header */
    uint32_t len;    /* transport header and data, in bytes */
};

#define CT_NAT_DST 1u
#define CT_NAT_SRC 2u

struct ct_path {
    struct ct_tuple tuple; /* original tuple, or saved key for a translated packet */
    uint8_t *rewrite;      /* owned by the packet path and freed before it returns */
    uint32_t room;         /* bytes allocated for rewrite */
    unsigned nat;          /* CT_NAT_* bindings chosen on this packet */
    int keyed;             /* tuple names an already confirmed connection */
    int looped;            /* receive from the backlog, after output translation */
    uint32_t mark;
    int marked; /* a mark awaiting confirmation with a new connection */
};

struct ct_row {
    struct ct_tuple tuple[2]; /* original, then reply */
    uint32_t id;
    uint32_t mark;
    uint32_t status;  /* Linux's IPS_ bits */
    uint32_t seconds; /* time left, rounded up */
};

/** Find IPv4 or IPv6's upper-layer header in a datagram or a bounded quote
 * of one. Returns 1 with the addresses, protocol, offset and length set,
 * 0 for a fragment, or -EINVAL for a malformed header. */
int ct_packet_header(struct ct_packet *out, const uint8_t *data, uint32_t len, int quote);

/** Read the ports or echo identifier. For a quote, only the first bytes of
 * the transport header need be present. Returns 1, 0 for another protocol
 * or a non-echo ICMP message, or -EINVAL for an ill-formed one. */
int ct_packet_tuple(struct ct_packet *p, const uint8_t *data, int quote);

/** Check the transport checksum of a whole TCP, UDP or ICMP datagram.
 * Returns 1 when it is valid or omitted as UDP over IPv4 allows. */
int ct_packet_valid(const struct ct_packet *p, const uint8_t *data);

/** Fill the reply key for the original key in `tuple`; the two may alias. */
void ct_tuple_reverse(struct ct_tuple *reply, const struct ct_tuple *tuple);

/** Return the connection state and, if requested, its mark. The mark of
 * a packet without a connection is zero. The caller holds net_lock. */
unsigned ct_state(const struct net_pkt *pkt, uint32_t *mark);

/** Set the connection's mark, on this packet or its confirmed entry. The caller
 * holds net_lock. */
void ct_set_mark(const struct net_pkt *pkt, uint32_t mark);

struct ct_nat_range {
    const uint8_t *address; /* wire-order address, or NULL to keep it */
    uint16_t first, last;   /* inclusive host-order ports */
    int ports;              /* whether first and last were specified */
};

/** Apply a confirmed NAT mapping. Return 1 to skip new NAT rules, 0 for
 * a new connection, or a negative errno if a rewrite failed. */
int ct_nat_replay(struct net_pkt *pkt, int source);

/** Choose a binding for a new flow. The final hook confirms it after
 * filtering. Return 1 on success, 0 when inapplicable, or a negative errno. */
int ct_nat_bind(struct net_pkt *pkt, int source, const struct ct_nat_range *range);

/** Return whether any live flow may require NAT at this hook. */
int ct_nat_active(void);

/** Copy the live connections of one namespace and address family.
 * Family -1 takes both. On success the caller owns *rows (NULL for an
 * empty table) and receives its count. Returns -ENOMEM on allocation
 * failure. Process context with the big lock held. */
int ct_snapshot(const struct netns *ns, int family, struct ct_row **rows);

/** Remove one connection matching the directional tuple and *id, or of any
 * ID with a NULL id. Return 0 or -ENOENT. The caller holds net_lock. */
int ct_delete(const struct netns *ns, const struct ct_tuple *tuple, const uint32_t *id);

/** Remove every connection belonging to the namespace under net_lock. */
void ct_ns_gone(const struct netns *ns);

/** Reap a bounded part of the table. Called under net_lock on a timer tick. */
void ct_tick(void);

/** Register the connection confirmation hooks at boot. */
void ct_start(void);

/** Answer one bounded ctnetlink message. The transport has checked the
 * sender's privilege and namespace. Returns 0 or a reply queue error. */
int ctnetlink_request(struct socket *sock, uint32_t portid, const uint8_t *req, unsigned len);

#endif
