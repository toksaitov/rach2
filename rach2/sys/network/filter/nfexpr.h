/* Decode and evaluate the expressions carried in an nftables rule. */
#ifndef _NFEXPR_H_
#define _NFEXPR_H_

#include "../../lib/kint.h"

struct net_pkt;
struct nlattr;
struct nft_program;
struct nft_set;
struct genl_msg;

#define NFT_NAME_MAX 256u
#define NFT_NREG     64u

struct nft_verdict {
    int code;
    char chain[NFT_NAME_MAX]; /* a regular chain in the rule's table for jump */
};

#define NFT_VERDICT_NEXT   (-1)
#define NFT_VERDICT_JUMP   (-3)
#define NFT_VERDICT_RETURN (-5)

/** Validate and compile a bounded list of rule expressions. On success
 * the caller owns the program. Return 0 or a negative errno. */
int nft_program_new(const struct nlattr *list, struct nft_set *sets, struct nft_program **out);

/** Take one more ruleset reference, keeping counters shared across batches. */
void nft_program_hold(struct nft_program *p);

/** Release a ruleset reference and free the program if it was last. */
void nft_program_put(struct nft_program *p);

/** Copy a nested data value. Return its size or -EINVAL. */
int nft_value_read(const struct nlattr *attr, uint8_t *out);

/** Decode a verdict value and, for a jump, its target chain. */
int nft_verdict_read(const struct nlattr *attr, struct nft_verdict *out);

/** Visit a program's jump targets. Return the first visitor error. */
int nft_program_jumps(const struct nft_program *p, struct nft_set *sets,
                      int (*visit)(void *, const char *), void *arg);

/** Whether the program asks about a packet's connection or changes it: its
 * state or mark, or a translation. */
int nft_program_tracks(const struct nft_program *p);

/** Return the CT_NAT_* manipulations requested by the program. */
unsigned nft_program_nat(const struct nft_program *p);

/** Append the rule's original expressions with the current counter values. */
void nft_program_dump(const struct nft_program *p, struct genl_msg *msg, unsigned type,
                      const uint8_t *wire);

/** Run one rule inside a bracket. A jump also supplies a chain name. */
int nft_program_run(struct nft_program *p, struct nft_set *sets, struct net_pkt *pkt,
                    unsigned family, int point, const char **jump);

#endif
