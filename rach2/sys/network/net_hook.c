/*
 * net_hook.c: the lists of the packet hooks (net_hook.h) for each family and
 * point, in priority order, and the run of one list.
 */

#include "net_hook.h"
#include "../lib/kerrno.h"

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
