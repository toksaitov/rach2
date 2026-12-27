/*
 * What mm/kmap.c calls, for a host test that links it and has a `kmap_temp` of
 * its own: each mapping is that one, and a program's memory is the host's. A
 * test that watches or refuses one of them defines it itself, and its
 * definition is taken in place of the weak one here.
 */

#include "lib/kstring.h"
#include "mm/paging.h"
#include "mm/usercopy.h"

/** The test's mapping of the frame, or none when it refuses one. */
__attribute__((weak)) void *kmap_hold(uintptr_t phys)
{
    return kmap_temp(phys);
}

/** The test's mapping of the frame, which it does not refuse here. */
__attribute__((weak)) void *kmap_cpu(uintptr_t phys, uint32_t *flags)
{
    *flags = 0;
    return kmap_temp(phys);
}

/** Give back what `kmap_cpu` mapped. */
__attribute__((weak)) void kunmap_cpu(void *va, uint32_t flags)
{
    (void)flags;
    kunmap_temp(va);
}

/** Copy all `n` bytes to a program: 0. */
__attribute__((weak)) size_t copy_to_user_left(void __user *dst, const void *src, size_t n)
{
    k_memcpy((void __force *)dst, src, n);
    return 0;
}

/** Copy all `n` bytes from a program: 0. */
__attribute__((weak)) size_t copy_from_user_left(void *dst, const void __user *src, size_t n)
{
    k_memcpy(dst, (const void __force *)src, n);
    return 0;
}

/** Copy all `n` bytes, or zeros for no source, to a buffer: 0. */
__attribute__((weak)) size_t copy_to_buffer(void *dst, const void *src, size_t n, int fault)
{
    (void)fault;
    if (src) {
        k_memcpy(dst, src, n);
    } else {
        k_memset(dst, 0, n);
    }
    return 0;
}
