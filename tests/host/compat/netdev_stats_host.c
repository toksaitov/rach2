/* The counts of an interface (`netdev_stats_read`, network/driver/netdev.h) for
 * a host test without netdev.c, whose interfaces are cards. */
#include "../../../rach2/sys/network/driver/netdev.h"
#include "../../../rach2/sys/network/net.h"

/** Copy the counts of `nd` inside a bracket of the test's `net_lock`. */
void netdev_stats_read(const struct netdev *nd, struct netdev_stats *out)
{
    uint32_t flags = net_lock();

    out->rx_packets = nd->rx_packets;
    out->rx_bytes = nd->rx_bytes;
    out->rx_errors = nd->rx_errors;
    out->rx_dropped = nd->rx_dropped;
    out->tx_packets = nd->tx_packets;
    out->tx_bytes = nd->tx_bytes;
    out->tx_dropped = nd->tx_dropped;
    net_unlock(flags);
}
