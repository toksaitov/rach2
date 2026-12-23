/*
 * kirq.c: the interrupt flag saved and restored around a short region, as
 * ../../lib/kirq.h describes: read from the pushed flags register, and set or
 * cleared by its own instruction.
 *
 * On x86-64 the flags register is RFLAGS, pushed whole; its upper half is
 * reserved and zero, so the 32 bits kept are all of it.
 */

#include "../../lib/kirq.h"
#include "../../lib/lockdep.h"

#define EFLAGS_IF 0x200u /* interrupts are on */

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

/** Only the interrupt flag is put back, by `sti` or `cli`, since `popf` takes
 * several times as long, as Linux's `arch_local_irq_restore` does since 5.12.
 * The other flags are the compiler's to lose at a call, and the direction flag
 * is clear at each. In the lock-order checker's build, the checker hears when
 * interrupts come on, with them still off (lib/lockdep.h). */
void kirq_restore(uint32_t flags)
{
#ifdef RACH2_LOCKDEP
    if ((flags & EFLAGS_IF) != 0 && !kirq_enabled()) {
        lockdep_irqs_on((uintptr_t)(const char *)__builtin_return_address(0));
    }
#endif
    if (flags & EFLAGS_IF) {
        __asm__ __volatile__("sti" : : : "memory");
    } else {
        __asm__ __volatile__("cli" : : : "memory");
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
    return (flags & EFLAGS_IF) != 0;
}
