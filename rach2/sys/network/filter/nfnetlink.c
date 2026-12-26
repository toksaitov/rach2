/* Frame and dispatch NETLINK_NETFILTER datagrams. */

#include "nfnetlink.h"
#include "nftables.h"
#include "../conntrack/conntrack.h"
#include "../core/byteorder.h"
#include "../driver/netdev.h"
#include "../socket/netlink.h"
#include "../socket/socket.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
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

/** Carry out one complete normal message, `r`, in its subsystem, as
 * `netlink_answer` has it done, with the lock of the requests. */
static int nfnl_message(struct netlink_request *r)
{
    unsigned subsystem = nfnl_word(r->req + 4) >> 8;
    int rc = -EOPNOTSUPP;

    if (!(nfnl_word(r->req + 6) & NFNL_F_REQUEST)) {
        return 0;
    }
    nfnl_lock();
    if (subsystem == NFNL_SUBSYS_CT) {
        rc = ctnetlink_request(r);
    } else if (subsystem == NFNL_SUBSYS_NFTABLES) {
        rc = nft_request(r);
    }
    nfnl_unlock();
    return rc;
}

/** Require a closed nftables transaction containing only its own requests, the
 * whole send `r`, and carry it out as one request. The caller has checked all
 * message lengths and padding. */
static int nfnl_batch(struct netlink_request *r)
{
    const uint8_t *begin = r->req;
    unsigned size = nfnl_dword(begin);
    unsigned at = (size + 3u) & ~3u;
    int rc;

    if (size < NFNL_HEADER_SIZE || begin[17] || !(nfnl_word(begin + 6) & NFNL_F_REQUEST) ||
        read16be(begin + 18) != NFNL_SUBSYS_NFTABLES) {
        return -EINVAL;
    }
    while (at < r->len) {
        const uint8_t *req = begin + at;
        unsigned type = nfnl_word(req + 4);

        size = nfnl_dword(req);
        r->failed = req;
        if (size < NFNL_HEADER_SIZE || !(nfnl_word(req + 6) & NFNL_F_REQUEST)) {
            return -EINVAL;
        }
        if (type == NFNL_BATCH_END) {
            if (size != NFNL_HEADER_SIZE || size != r->len - at || req[17]) {
                return -EINVAL;
            }
            nfnl_lock();
            rc = nft_batch(r, req);
            nfnl_unlock();
            return rc;
        }
        if (type >> 8 != NFNL_SUBSYS_NFTABLES) {
            return -EOPNOTSUPP;
        }
        at += (size + 3u) & ~3u;
    }
    r->failed = begin;
    return -EINVAL;
}

/** Refuse a send whose sender may not make it. */
static int nfnl_denied(struct netlink_request *r)
{
    (void)r;
    return -EPERM;
}

/** Answer an entire send, honoring socket namespace and capability: a batch as
 * one request, else each message as one, which may wait for memory with the
 * messages before it done. */
static int nfnl_receive(struct socket *sock, uint32_t port, const uint8_t *buf, unsigned len)
{
    const struct netns *ns = current_proc ? proc_netns(current_proc) : &init_netns;
    struct netlink_request r;
    int rc = nfnl_validate(buf, len);

    if (rc || !len) {
        return rc;
    }
    k_memset(&r, 0, sizeof(r));
    r.sock = sock;
    r.portid = port;
    r.req = buf;
    r.len = len;
    if (sock->ns != (ns == &init_netns ? NULL : ns) || !net_admin()) {
        return netlink_answer(&r, nfnl_denied);
    }
    if (nfnl_word(buf + 4) == NFNL_BATCH_BEGIN) {
        return netlink_answer(&r, nfnl_batch);
    }
    while (len) {
        unsigned aligned;

        r.req = buf;
        r.len = nfnl_dword(buf);
        aligned = (r.len + 3u) & ~3u;
        rc = netlink_answer(&r, nfnl_message);
        if (rc || r.len == len) {
            return rc;
        }
        buf += aligned;
        len -= aligned;
    }
    return 0;
}

void nfnetlink_start(void)
{
    static const struct netlink_proto protocol = {NETLINK_NETFILTER, nfnl_receive, NULL, 1};

    (void)netlink_register_proto(&protocol);
}
