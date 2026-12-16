/* Decode and evaluate the expressions carried in an nftables rule. */
#ifndef _NFEXPR_H_
#define _NFEXPR_H_

struct net_pkt;
struct nlattr;
struct nft_program;

#define NFT_VERDICT_NEXT   (-1)
#define NFT_VERDICT_RETURN (-5)

/** Validate and compile a bounded list of rule expressions. On success
 * the caller owns the program. Return 0 or a negative errno. */
int nft_program_new(const struct nlattr *list, struct nft_program **out);

/** Make an independent copy, or return NULL on allocation failure. */
struct nft_program *nft_program_copy(const struct nft_program *p);

/** Run one rule under net_lock. Return NET_ACCEPT, NET_DROP, or
 * NFT_VERDICT_RETURN to stop the chain, or NFT_VERDICT_NEXT to continue. */
int nft_program_run(const struct nft_program *p, const struct net_pkt *pkt, unsigned family);

#endif
