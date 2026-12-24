/* The nf_tables subsystem of NETLINK_NETFILTER. */
#ifndef _NFTABLES_H_
#define _NFTABLES_H_

#include "../../lib/kint.h"

struct netns;
struct socket;
struct genl_msg;
struct nlattr;

/** Read a nonempty terminated object name with no embedded NUL. */
const char *nft_name(const struct nlattr *attr);

/** Return whether two object names are equal. */
int nft_equal(const char *a, const char *b);

/** Append a network-order integer attribute to an nf_tables reply. */
void nft_put64(struct genl_msg *msg, unsigned attr, uint64_t n);
void nft_put32(struct genl_msg *msg, unsigned attr, uint32_t n);

/** Start an nf_tables reply using the nfgenmsg header. */
void nft_reply_begin(struct genl_msg *msg, unsigned type, uint8_t family, uint32_t seq,
                     uint16_t flags);

#define NFNL_SUBSYS_NFTABLES 10u

/** Answer one bounded nf_tables query. Mutations require a batch. The
 * caller has checked the sender's network namespace and CAP_NET_ADMIN, and has
 * the lock of the requests (`nfnl_lock`). */
int nft_request(struct socket *sock, uint32_t port, const uint8_t *req, unsigned len);

/** Apply the bounded messages between BATCH_BEGIN and BATCH_END as one
 * transaction. No change is visible on failure. Returns the result of
 * queueing the acknowledgements for the send. Called as `nft_request`. */
int nft_batch(struct socket *sock, uint32_t port, const uint8_t *begin, const uint8_t *end);

/** Free the ruleset of a namespace that has ended and through which no packet
 * goes any more, before its address is reused. Process context without
 * net_lock; takes the lock of the requests. */
void nft_ns_gone(const struct netns *ns);

/** Register the supported filter chain hooks during component startup. */
void nft_start(void);

#endif
