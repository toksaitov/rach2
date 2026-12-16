/* The nf_tables subsystem of NETLINK_NETFILTER. */
#ifndef _NFTABLES_H_
#define _NFTABLES_H_

#include "../../lib/kint.h"

struct netns;
struct socket;

#define NFNL_SUBSYS_NFTABLES 10u

/** Answer one bounded nf_tables query. Mutations require a batch. The
 * caller has checked the sender's network namespace and CAP_NET_ADMIN. */
int nft_request(struct socket *sock, uint32_t port, const uint8_t *req, unsigned len);

/** Apply the bounded messages between BATCH_BEGIN and BATCH_END as one
 * transaction. No change is visible on failure. Returns the result of
 * queueing the acknowledgements for the send. */
int nft_batch(struct socket *sock, uint32_t port, const uint8_t *begin, const uint8_t *end);

/** Free a namespace's ruleset under net_lock before its address is reused. */
void nft_ns_gone(const struct netns *ns);

/** Register the supported filter chain hooks during component startup. */
void nft_start(void);

#endif
