/*
 * holds.h: a count of the holders of a record, as Linux's refcount_t: whoever
 * keeps a pointer to the record holds it, and the last to let go frees it.
 */
#ifndef _HOLDS_H_
#define _HOLDS_H_

#include "../arch/arch.h"

/** Add a hold to the count `n` of a record that the caller holds already, or
 * that a lock of the caller's keeps in a table. */
static __inline__ void holds_get(volatile unsigned int *n)
{
    unsigned int old;

    do {
        old = *n;
    } while (arch_atomic_cmpxchg(n, old, old + 1u) != old);
}

/** Take a hold off the count `n`: 1 when it was the last, and the record is
 * the caller's to free, else 0, and then the caller reads the record no
 * more. */
static __inline__ int holds_put(volatile unsigned int *n)
{
    unsigned int old;

    do {
        old = *n;
    } while (arch_atomic_cmpxchg(n, old, old - 1u) != old);
    return old == 1u;
}

#endif /* _HOLDS_H_ */
