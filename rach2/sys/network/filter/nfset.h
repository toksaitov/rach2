/* nftables sets and verdict maps owned by a table. */
#ifndef _NFSET_H_
#define _NFSET_H_

#include "nfexpr.h"

struct socket;

#define NFT_NEW_SET      9u
#define NFT_GET_SET      10u
#define NFT_DEL_SET      11u
#define NFT_NEW_SET_ELEM 12u
#define NFT_GET_SET_ELEM 13u
#define NFT_DEL_SET_ELEM 14u

struct nft_elem;

struct nft_set {
    struct nft_set *next;
    struct nft_elem *elements;
    uint64_t handle;
    uint32_t id; /* set identifier for the batch creating this set */
    unsigned key_len;
    unsigned flags;
    unsigned uses;      /* references from rules in the committed ruleset */
    uint8_t fields[16]; /* component lengths before 32-bit padding */
    unsigned nfields;
    char name[NFT_NAME_MAX];
    unsigned wire_len;
    uint8_t wire[1]; /* attributes from the creation request */
};

struct nft_set_count {
    unsigned sets, elements; /* totals in one network namespace */
};

/** Find a set by name, or else the one this batch made with the nonzero ID.
 * A set found by ID was created under the same name, if one is given: an
 * anonymous set's later requests repeat the template that named it. */
struct nft_set *nft_set_find(struct nft_set *sets, const char *name, uint32_t id);

/** Return whether this set maps keys to verdicts. */
int nft_set_map(const struct nft_set *set);

/** Visit each jump in a verdict map, returning the first visitor error. */
int nft_set_jumps(const struct nft_set *set, int (*visit)(void *, const char *), void *arg);

/** Look up a key. Return a verdict for a map hit or NULL otherwise.
 * For plain sets only the hit flag carries a result. */
const struct nft_verdict *nft_set_lookup(const struct nft_set *set, const uint8_t *key, int *hit);

/** Free all sets and elements in a list, reducing count if supplied. */
void nft_sets_free(struct nft_set *sets, struct nft_set_count *count);

/** Copy all sets. On failure, the caller owns any partial copy. */
int nft_sets_copy(struct nft_set **out, const struct nft_set *sets);

/** Drop unbound anonymous sets and clear the surviving sets' batch IDs. */
void nft_sets_commit(struct nft_set **list, struct nft_set_count *count);

/** Change the detached sets of one table. The caller has found the table
 * and supplies the next available handle for a creation. */
int nft_set_change(struct nft_set **list, struct nft_set_count *count, uint64_t handle,
                   const uint8_t *req, unsigned len);

struct nft_set_query {
    const uint8_t *req;
    unsigned len;
    const char *table;
    uint8_t family;
};

/** Queue the definitions or elements of the sets matching this query. One
 * that is not a dump names a table and a set, and for elements their keys,
 * of which a missing one is -ENOENT.
 * Return a negative errno, or the number of sets for which replies were
 * queued. The caller sends the multipart terminator. */
int nft_set_dump(struct socket *sock, uint32_t port, struct nft_set *list,
                 const struct nft_set_query *query);

#endif
