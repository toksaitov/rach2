/* refcount.h: the counts of an object's holders, which any processor changes
 * without a lock, as Linux's refcount_t (include/linux/refcount.h). */
#ifndef _REFCOUNT_H_
#define _REFCOUNT_H_

#ifndef RACH2_HOSTTEST
#include "../arch/arch.h"
#endif

/*
 * A count is a word of its object, 1 in a new one, for its maker. A holder
 * takes one more for another (`ref_get`); a lookup that found the object
 * under a lock or in a grace period takes one only while the count is not 0
 * (`ref_get_live`), since the last holder may be freeing it; and the caller
 * whose `ref_put` answers 1 was the last and frees the object. Each is one
 * locked operation and a full barrier, so whoever frees the object sees
 * every store the other holders made to it before they let go.
 */

/** Replace `*w` with `value` if it holds `old`, in one step and as a full
 * barrier: the value `*w` held. A host test, which links no
 * arch_atomic_cmpxchg, has the compiler's own. */
static __inline__ unsigned int ref_cmpxchg(volatile unsigned int *w, unsigned int old,
                                           unsigned int value)
{
#ifdef RACH2_HOSTTEST
    return __sync_val_compare_and_swap(w, old, value);
#else
    return arch_atomic_cmpxchg(w, old, value);
#endif
}

/** Add `delta` to the count `*w`: the count it held before. */
static __inline__ unsigned int ref_add(volatile unsigned int *w, unsigned int delta)
{
    unsigned int old;

    do {
        old = *w;
    } while (ref_cmpxchg(w, old, old + delta) != old);
    return old;
}

/** Take one more hold, for a caller that has one or whose lock keeps the
 * last from going. */
static __inline__ void ref_get(volatile unsigned int *w)
{
    (void)ref_add(w, 1u);
}

/** Take a hold unless the last has gone: 1 when taken, or 0. */
static __inline__ int ref_get_live(volatile unsigned int *w)
{
    unsigned int old;

    do {
        old = *w;
        if (old == 0) {
            return 0;
        }
    } while (ref_cmpxchg(w, old, old + 1u) != old);
    return 1;
}

/** Drop a hold: 1 when it was the last, whose caller frees the object. */
static __inline__ int ref_put(volatile unsigned int *w)
{
    return ref_add(w, ~0u) == 1u;
}

/** Drop a hold that is not the last: 1 when dropped, or 0 with the count as
 * it is, for a caller that must do more for the last one. */
static __inline__ int ref_put_unless_last(volatile unsigned int *w)
{
    unsigned int old;

    do {
        old = *w;
        if (old < 2u) {
            return 0;
        }
    } while (ref_cmpxchg(w, old, old - 1u) != old);
    return 1;
}

#endif /* _REFCOUNT_H_ */
