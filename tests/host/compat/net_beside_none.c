/* What packets have beside each other (network/net.h) for a host test whose
 * one thread is the only processor in the stack: a bracket beside the others
 * is one of the test's own `net_lock`, what lies behind the cards is always
 * free, and all counts are the first processor's. */
#include "../../../rach2/sys/network/net.h"
#include "../../../rach2/sys/network/ip6/ip6.h"
#include "../../../rach2/sys/proc/percpu.h"

/* Weak, for a test that takes in the file of the kernel that has one. */
__attribute__((weak)) union net_mib_cpu net_mib_cpus[NR_CPUS];
__attribute__((weak)) union net_mib6_cpu net_mib6_cpus[NR_CPUS];

/** Add the counts, as net_core.c does. */
void net_counts_add(uint32_t *to, const uint32_t *from, uint32_t n)
{
    while (n-- != 0) {
        to[n] += from[n];
    }
}

/** The test's bracket, since no other processor is in one. */
uint32_t net_enter(void)
{
    return net_lock();
}

/** 1: no other processor is in the stack. */
int net_alone(void)
{
    return 1;
}

/** Nothing: no other processor sends by a card. */
void net_link_lock(void)
{}

/** Nothing, as `net_link_lock` took nothing. */
void net_link_unlock(void)
{}

/** The test's bracket, as `net_enter`. */
uint32_t net_link_enter(void)
{
    return net_enter();
}

/** End the bracket of `net_link_enter`. */
void net_link_leave(uint32_t flags)
{
    net_unlock(flags);
}
