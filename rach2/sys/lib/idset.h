/* idset.h: a set of small numbers that grows, a bit for each. */

#ifndef _IDSET_H_
#define _IDSET_H_

#include "kint.h"
#include "rcu.h"

/* The words of a set for its numbers from 32, never changed in length. */
struct idset_more {
    struct rcu_head rcu; /* first, so that the callback's head is the block */
    uint32_t words;
    uint32_t bits[1]; /* `words` of them */
};

/*
 * A set of small numbers that grows: a bit for each, the numbers under 32 in
 * a word of the set itself and the others in a block of words from the heap,
 * which a longer one replaces as a number above it is added. A zeroed set is
 * empty and needs no allocation; one that has had a number of 32 or more added
 * must be freed with `idset_free`. A block goes a grace period after it is
 * replaced or freed, so `idset_has` may be asked in an RCU read section beside
 * a change, and answers as before it or after it. The mount namespaces' ids are
 * kept in sets of this kind (proc/ns.h).
 */
struct idset {
    uint32_t low;            /* the numbers 0 to 31 */
    struct idset_more *more; /* those from 32, or NULL */
    uint32_t count;          /* the numbers in the set */
};

/** Whether `id` is in `s`. */
int idset_has(const struct idset *s, uint32_t id);

/** Whether `a` and `b` have the same numbers. In an RCU read section beside a
 * change of either the answer may be wrong. */
int idset_same(const struct idset *a, const struct idset *b);

/** Add `id` to `s`: 0, or -ENOMEM when its word cannot be had, which
 * leaves `s` as it was. */
int idset_add(struct idset *s, uint32_t id);

/** Take `id` out of `s`, which keeps its block. */
void idset_del(struct idset *s, uint32_t id);

/** The lowest number not in `s`. */
uint32_t idset_first_free(const struct idset *s);

/** Empty `s` and free its block. */
void idset_free(struct idset *s);

#endif /* _IDSET_H_ */
