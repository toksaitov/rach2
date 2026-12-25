/*
 * The architecture's atomic exchanges for a host test (arch/arch.h), over
 * the compiler's builtins, each a full barrier as the kernel's are.
 */

#include <stdint.h>

unsigned int arch_atomic_xchg(volatile unsigned int *p, unsigned int value);
unsigned int arch_atomic_cmpxchg(volatile unsigned int *p, unsigned int old, unsigned int value);
uintptr_t arch_atomic_xchg_ptr(volatile uintptr_t *p, uintptr_t value);
uintptr_t arch_atomic_cmpxchg_ptr(volatile uintptr_t *p, uintptr_t old, uintptr_t value);
void arch_store_u8(volatile unsigned char *p, unsigned char value);
void arch_store_u16(volatile unsigned short *p, unsigned short value);

/* What a test has run before each exchange of a word against its old value,
 * with the word's address, or NULL: a row puts there what another processor
 * does between a caller's look at the word and its exchange. */
extern void (*atomic_host_before)(volatile unsigned int *p);
void (*atomic_host_before)(volatile unsigned int *p);

/** Store `value` at `*p` and return what was there. */
unsigned int arch_atomic_xchg(volatile unsigned int *p, unsigned int value)
{
    return __atomic_exchange_n(p, value, __ATOMIC_SEQ_CST);
}

/** Store `value` at `*p` and return what was there, a word as wide as a
 * pointer. */
uintptr_t arch_atomic_xchg_ptr(volatile uintptr_t *p, uintptr_t value)
{
    return __atomic_exchange_n(p, value, __ATOMIC_SEQ_CST);
}

/** Store `value` at `*p` if `*p` is `old`, and return what was there. */
unsigned int arch_atomic_cmpxchg(volatile unsigned int *p, unsigned int old, unsigned int value)
{
    if (atomic_host_before) {
        atomic_host_before(p);
    }
    __atomic_compare_exchange_n(p, &old, value, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return old;
}

/** Store `value` at `*p` if `*p` is `old`, and return what was there, as
 * the kernel's exchange of a word as wide as a pointer does. */
uintptr_t arch_atomic_cmpxchg_ptr(volatile uintptr_t *p, uintptr_t old, uintptr_t value)
{
    __atomic_compare_exchange_n(p, &old, value, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return old;
}

/** Store `value` at the byte `*p`, a release. */
void arch_store_u8(volatile unsigned char *p, unsigned char value)
{
    __atomic_store_n(p, value, __ATOMIC_RELEASE);
}

/** Store `value` at the half-word `*p`, a release. */
void arch_store_u16(volatile unsigned short *p, unsigned short value)
{
    __atomic_store_n(p, value, __ATOMIC_RELEASE);
}
