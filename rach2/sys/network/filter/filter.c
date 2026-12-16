/*
 * filter.c: packet filtering's start at boot (component.h), where its netlink
 * protocol, its packet hooks and its sysctls, with those of connection
 * tracking and address translation are registered.
 */

#include "../../component.h"
#include "../conntrack/conntrack.h"
#include "nfnetlink.h"
#include "nftables.h"

/** Register the connection tracking hooks and netlink protocol at boot. */
void filter_start(void)
{
    ct_start();
    nft_start();
    nfnetlink_start();
}
