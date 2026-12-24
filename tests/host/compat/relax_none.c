/*
 * What a wait for another processor calls while it waits, for a host test in
 * which none is waited for: the processor's pause (arch/arch.h) and the look
 * at the other processors' requests (proc/smp.h).
 */
#include "../../../rach2/sys/arch/arch.h"
#include "../../../rach2/sys/proc/smp.h"

/** Pause: nothing to wait for. */
void arch_relax(void)
{}

/** Answer the other processors: there is none. */
void smp_service(void)
{}
