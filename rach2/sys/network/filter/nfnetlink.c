/* Frame and dispatch NETLINK_NETFILTER datagrams. */

#include "nfnetlink.h"
#include "nftables.h"
#include "../conntrack/conntrack.h"
#include "../core/byteorder.h"
#include "../driver/netdev.h"
#include "../socket/netlink.h"
#include "../socket/socket.h"
#include "../../lib/kerrno.h"
#include "../../proc/mutex.h"
#include "../../proc/ns.h"
#include "../../proc/process.h"

#define NLMSG_HEADER     16u
#define NFNL_BATCH_BEGIN 16u
#define NFNL_BATCH_END   17u
#define NFNL_SUBSYS_CT   1u

#ifdef RACH2_LOCKDEP
static struct mutex requests_lock = {0, -1, 0, {0}, LOCKDEP_MAP_STATIC("nfnl")};
#else
static struct mutex requests_lock = {0, -1, 0, {0}};
#endif

void nfnl_lock(void)
{
    mutex_lock(&requests_lock);
}

void nfnl_unlock(void)
{
    mutex_unlock(&requests_lock);
}

unsigned nfnl_word(const uint8_t *data)
{
    return (unsigned)data[0] | ((unsigned)data[1] << 8);
}

uint32_t nfnl_dword(const uint8_t *data)
{
    return (uint32_t)nfnl_word(data) | ((uint32_t)nfnl_word(data + 2) << 16);
}

/** Check all message boundaries before dispatch. The last message can
 * end with or without its alignment padding. */
static int nfnl_validate(const uint8_t *buf, unsigned len)
{
    while (len >= NLMSG_HEADER) {
        unsigned size = nfnl_dword(buf);
        unsigned aligned;

        if (size < NLMSG_HEADER || size > len) {
            return -EINVAL;
        }
        if (size == len) {
            return 0;
        }
        aligned = (size + 3u) & ~3u;
        if (aligned > len) {
            return -EINVAL;
        }
        buf += aligned;
        len -= aligned;
    }
    return len ? -EINVAL : 0;
}

/** Give one complete normal message to its subsystem. */
static int nfnl_message(struct socket *sock, uint32_t port, const uint8_t *req, unsigned size)
{
    unsigned subsystem = nfnl_word(req + 4) >> 8;

    if (!(nfnl_word(req + 6) & NFNL_F_REQUEST)) {
        return 0;
    }
    if (subsystem == NFNL_SUBSYS_CT) {
        return ctnetlink_request(sock, port, req, size);
    }
    if (subsystem == NFNL_SUBSYS_NFTABLES) {
        return nft_request(sock, port, req, size);
    }
    return netlink_ack(sock, req, -EOPNOTSUPP, NULL, 0);
}

/** Require a closed nftables transaction containing only its own requests.
 * The caller has checked all message lengths and padding. */
static int nfnl_batch(struct socket *sock, uint32_t port, const uint8_t *buf, unsigned len)
{
    unsigned size = nfnl_dword(buf);
    unsigned at = (size + 3u) & ~3u;

    if (size < NFNL_HEADER_SIZE || buf[17] || !(nfnl_word(buf + 6) & NFNL_F_REQUEST) ||
        read16be(buf + 18) != NFNL_SUBSYS_NFTABLES) {
        return netlink_ack(sock, buf, -EINVAL, NULL, 0);
    }
    while (at < len) {
        const uint8_t *req = buf + at;
        unsigned type = nfnl_word(req + 4);

        size = nfnl_dword(req);
        if (size < NFNL_HEADER_SIZE || !(nfnl_word(req + 6) & NFNL_F_REQUEST)) {
            return netlink_ack(sock, req, -EINVAL, NULL, 0);
        }
        if (type == NFNL_BATCH_END) {
            if (size != NFNL_HEADER_SIZE || size != len - at || req[17]) {
                return netlink_ack(sock, req, -EINVAL, NULL, 0);
            }
            return nft_batch(sock, port, buf, req);
        }
        if (type >> 8 != NFNL_SUBSYS_NFTABLES) {
            return netlink_ack(sock, req, -EOPNOTSUPP, NULL, 0);
        }
        at += (size + 3u) & ~3u;
    }
    return netlink_ack(sock, buf, -EINVAL, NULL, 0);
}

/** Answer the messages of a send whose lengths have been checked. The caller
 * has the lock of the requests. */
static int nfnl_messages(struct socket *sock, uint32_t port, const uint8_t *buf, unsigned len)
{
    int rc;

    if (nfnl_word(buf + 4) == NFNL_BATCH_BEGIN) {
        return nfnl_batch(sock, port, buf, len);
    }
    while (len) {
        unsigned size = nfnl_dword(buf);
        unsigned aligned = (size + 3u) & ~3u;

        rc = nfnl_message(sock, port, buf, size);
        if (rc || size == len) {
            return rc;
        }
        buf += aligned;
        len -= aligned;
    }
    return 0;
}

/** Answer an entire send, honoring socket namespace and capability. */
static int nfnl_receive(struct socket *sock, uint32_t port, const uint8_t *buf, unsigned len)
{
    const struct netns *ns = current_proc ? proc_netns(current_proc) : &init_netns;
    int rc = nfnl_validate(buf, len);

    if (rc || !len) {
        return rc;
    }
    if (sock->ns != (ns == &init_netns ? NULL : ns) || !net_admin()) {
        return netlink_ack(sock, buf, -EPERM, NULL, 0);
    }
    nfnl_lock();
    rc = nfnl_messages(sock, port, buf, len);
    nfnl_unlock();
    return rc;
}

void nfnetlink_start(void)
{
    static const struct netlink_proto protocol = {NETLINK_NETFILTER, nfnl_receive, NULL, 1};

    (void)netlink_register_proto(&protocol);
}
