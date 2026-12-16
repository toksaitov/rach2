/*
 * choice.c: the choice between TCP and UDP for a client's next connection.
 *
 * A path is a user and the address the client connects from: a Tailscale
 * address is one path, and each connection measures it as it is then, direct
 * or relayed. The first connection on a path tries UDP, the next one TCP when
 * the first went well, and after both have been measured the cheaper one is
 * taken. A measurement counts for a day, after which its transport is tried
 * again. A tunnel that fails keeps the path on TCP for a minute, and twice as
 * long with each failure after it, up to an hour.
 */

#include <string.h>

#include "choice.h"

#define PATHS      64
#define MIN_FRAMES 30 /* a report of fewer says too little */
#define FRESH_MS   (24LL * 3600 * 1000)
#define HOLD_MS    60000LL
#define HOLD_MAX   (3600LL * 1000)
/* The transport in use is left only for one that is this much cheaper, so
 * that two alike do not change places at every connection. */
#define BETTER 0.8

/** What is known of one transport on a path. */
struct measured {
    int known;
    double cost; /* ms, smoothed over the connections */
    long long at;
};

/** One user's client at one address. */
struct path {
    int used;
    uid_t uid;
    uint8_t addr[16];
    long long seen;
    struct measured by[2]; /* 0 TCP, 1 UDP */
    int last;              /* the transport of the last report */
    int fails;             /* tunnels lost one after another */
    long long failed_at;
};

static struct path paths[PATHS];

/** The path's place, or the one longest unused made new for it. */
static struct path *find_path(uid_t uid, const uint8_t addr[16], long long now)
{
    struct path *p = &paths[0];
    int i;

    for (i = 0; i < PATHS; i++)
        if (paths[i].used && paths[i].uid == uid && memcmp(paths[i].addr, addr, 16) == 0) {
            paths[i].seen = now;
            return &paths[i];
        }
    for (i = 0; i < PATHS; i++) {
        if (!paths[i].used) {
            p = &paths[i];
            break;
        }
        if (paths[i].seen < p->seen)
            p = &paths[i];
    }
    memset(p, 0, sizeof(*p));
    p->used = 1;
    p->uid = uid;
    memcpy(p->addr, addr, 16);
    p->seen = now;
    return p;
}

/** How long a path stays on TCP after its last failure. */
static long long hold(const struct path *p)
{
    long long h = HOLD_MS;
    int i;

    for (i = 1; i < p->fails && h < HOLD_MAX; i++)
        h *= 2;
    return h < HOLD_MAX ? h : HOLD_MAX;
}

int rdp_choice_offer(uid_t uid, const uint8_t addr[16], long long now, const char **why)
{
    struct path *p = find_path(uid, addr, now);
    int tcp = p->by[0].known && now - p->by[0].at < FRESH_MS;
    int udp = p->by[1].known && now - p->by[1].at < FRESH_MS;

    if (p->fails && now - p->failed_at < hold(p)) {
        *why = "a tunnel failed on this path";
        return 0;
    }
    if (!udp) {
        *why = "UDP is not measured on this path";
        return 1;
    }
    if (!tcp) {
        *why = "TCP is not measured on this path";
        return 0;
    }
    if (p->last ? p->by[0].cost < BETTER * p->by[1].cost
                : p->by[1].cost >= BETTER * p->by[0].cost) {
        *why = "TCP measured no worse on this path";
        return 0;
    }
    *why = "UDP measured no worse on this path";
    return 1;
}

double rdp_choice_cost(const struct rdp_msg_path *m)
{
    /* One frame in a hundred late, or a hundredth of the time held back,
     * weighs as much as 10 ms on every frame. */
    return (double)m->delay_ms + (double)m->late_pm + (double)m->blocked_pm;
}

void rdp_choice_report(uid_t uid, const uint8_t addr[16], long long now,
                       const struct rdp_msg_path *m)
{
    struct path *p = find_path(uid, addr, now);
    struct measured *t = &p->by[m->udp != 0];
    double cost = rdp_choice_cost(m);

    if (m->failed) {
        p->fails++;
        p->failed_at = now;
        return;
    }
    if (m->frames < MIN_FRAMES)
        return;
    if (m->udp)
        p->fails = 0;
    t->cost = t->known && now - t->at < FRESH_MS ? (t->cost + cost) / 2 : cost;
    t->known = 1;
    t->at = now;
    p->last = m->udp != 0;
}
