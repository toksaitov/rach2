/* Change a tracked datagram's address and transport fields on the wire. */
#ifndef _NAT_H_
#define _NAT_H_

#include "../../lib/kint.h"

struct ct_packet;
struct ct_tuple;
struct net_pkt;

/** Rewrite a whole datagram to the given tuple and fix its checksums.
 * Return 0 or a negative errno. The packet's path owns the changed copy. */
int nat_rewrite(struct net_pkt *pkt, const struct ct_packet *from, const struct ct_tuple *to);

/** Change one end of a related ICMP error's quote and the corresponding
 * outer address. Source manipulation of the error changes the quoted
 * destination; destination manipulation changes the quoted source. */
int nat_error(struct net_pkt *pkt, const struct ct_packet *outer, const struct ct_tuple *tuple,
              int source);

/** Select the address a masqueraded packet uses on its outgoing link. */
int nat_source(const struct net_pkt *pkt, uint8_t *addr);

#endif
