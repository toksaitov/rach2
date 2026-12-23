/*
 * net_hook.c: the lists of the packet hooks (net_hook.h) for each family and
 * point, in priority order, the run of one list, and the call of the policy
 * of a socket's cgroup.
 */

#include "net_hook.h"
#include "core/byteorder.h"
#include "socket/socket.h"
#include "../lib/kdef.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"

/* The hooks of each family and point, the lowest priority first; written
 * only at boot. */
static struct net_hook_ops *net_hooks[NET_HOOK_FAMILIES][NET_HOOK_POINTS];

int net_hook_register(struct net_hook_ops *ops)
{
    struct net_hook_ops **at;

    if (!ops || !ops->fn || ops->family < 0 || ops->family >= NET_HOOK_FAMILIES || ops->point < 0 ||
        ops->point >= NET_HOOK_POINTS) {
        return -EINVAL;
    }
    for (at = &net_hooks[ops->family][ops->point]; *at; at = &(*at)->next) {
        if (*at == ops) {
            return -EINVAL;
        }
    }
    at = &net_hooks[ops->family][ops->point];
    while (*at && (*at)->priority <= ops->priority) {
        at = &(*at)->next;
    }
    ops->next = *at;
    *at = ops;
    return 0;
}

int net_hook_any(int family, int point)
{
    return net_hooks[family][point] != 0;
}

int net_hook_run(int family, int point, struct net_pkt *pkt)
{
    const struct net_hook_ops *ops;
    int verdict;

    for (ops = net_hooks[family][point]; ops; ops = ops->next) {
        verdict = ops->fn(ops->priv, pkt, point);
        if (verdict != NET_ACCEPT) {
            return verdict;
        }
    }
    return NET_ACCEPT;
}

/* The policy of a socket's cgroup, or NULL. A packet's way reads it once,
 * since another processor may clear it meanwhile. */
static net_group_fn volatile net_group_policy;

void net_group_set(net_group_fn fn)
{
    net_group_policy = fn;
}

/** Describe to the policy, in `pkt`, the packet of protocol `proto` from
 * `src` to `dst` with the `len` bytes at `data` after its IP header. */
static void group_pkt(struct net_group_pkt *pkt, net_addr_t src, net_addr_t dst, uint8_t proto,
                      const uint8_t *data, uint32_t len)
{
    k_memset(pkt, 0, sizeof(*pkt));
    if (dst.family == AF_INET6) {
        pkt->hdr_len = 40;
        pkt->protocol = 0x86DD;
        pkt->hdr[0] = 0x60;
        write16be(pkt->hdr + 4, (uint16_t)len);
        pkt->hdr[6] = proto;
        k_memcpy(pkt->hdr + 8, src.v6, sizeof(src.v6));
        k_memcpy(pkt->hdr + 24, dst.v6, sizeof(dst.v6));
    } else {
        pkt->hdr_len = 20;
        pkt->protocol = 0x0800;
        pkt->hdr[0] = 0x45;
        write16be(pkt->hdr + 2, (uint16_t)(20u + len));
        pkt->hdr[9] = proto;
        write32be(pkt->hdr + 12, src.v4);
        write32be(pkt->hdr + 16, dst.v4);
    }
    pkt->data = data;
    pkt->len = len;
}

int net_group_refuses_tx(struct cgroup *group, net_addr_t src, net_addr_t dst, uint8_t proto,
                         const uint8_t *data, uint32_t len)
{
    net_group_fn policy = net_group_policy;
    struct net_group_pkt pkt;

    if (!group || !policy) {
        return 0;
    }
    group_pkt(&pkt, src, dst, proto, data, len);
    return !policy(group, 1, &pkt);
}

int net_group_refuses_rx(struct cgroup *group, net_addr_t src, net_addr_t dst, uint8_t proto,
                         const uint8_t *data, uint32_t len)
{
    net_group_fn policy = net_group_policy;
    struct net_group_pkt pkt;

    if (!group || !policy) {
        return 0;
    }
    group_pkt(&pkt, src, dst, proto, data, len);
    return !policy(group, 0, &pkt);
}
