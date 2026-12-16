/* The send context of ip.c (`ip_tx_here`, network/ip/ip.h) for a host test
 * that links the routing without the IPv4 layer: one context, with no
 * namespace and no packet mark. */
#include "../../../rach2/sys/network/ip/ip.h"

/** The one context, for a test of one thread. */
struct ip_tx_context *ip_tx_here(void)
{
    static struct ip_tx_context here;

    return &here;
}
