/*
 * kirq.c: the interrupt flag saved and restored around a short region, as
 * ../../lib/kirq.h describes.
 *
 * On x86-64 the flags register is RFLAGS, pushed whole; its upper half is
 * reserved and zero, so the 32 bits kept are all of it.
 */

#include "../../lib/kirq.h"
#include "../../lib/lockdep.h"

uint32_t kirq_save(void)
{
#if defined(__x86_64__)
    unsigned long flags;

    __asm__ __volatile__("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    return (uint32_t)flags;
#else
    uint32_t flags;

    __asm__ __volatile__("pushfl; popl %0; cli" : "=r"(flags) : : "memory");
    return flags;
#endif
}

/** By `sti` or `cli` as the flag kept says, and not by a pop of the whole
 * register, which made an open and its close some 70 ns longer: no other flag
 * changes in such a region. Linux has done so since 5.12
 * (`arch_local_irq_restore`). In the lock-order checker's build, the checker
 * hears when interrupts come on, with them still off (lib/lockdep.h). */
void kirq_restore(uint32_t flags)
{
#ifdef RACH2_LOCKDEP
    if ((flags & 0x200u) != 0 && !kirq_enabled()) {
        lockdep_irqs_on((uintptr_t)(const char *)__builtin_return_address(0));
    }
#endif
    if (flags & 0x200u) { /* EFLAGS.IF */
        __asm__ __volatile__("sti" : : : "memory", "cc");
    } else {
        __asm__ __volatile__("cli" : : : "memory", "cc");
    }
}

int kirq_enabled(void)
{
#if defined(__x86_64__)
    unsigned long flags;

    __asm__ __volatile__("pushfq; popq %0" : "=r"(flags) : : "memory");
#else
    uint32_t flags;

    __asm__ __volatile__("pushfl; popl %0" : "=r"(flags) : : "memory");
#endif
    return (flags & 0x200u) != 0; /* EFLAGS.IF */
}
