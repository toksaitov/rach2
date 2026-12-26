/*
 * netconf.c: each interface's IPv4 configuration, as netconf.h describes it,
 * parsed from the boot line and changed at run time through the interface
 * ioctls and netlink, and its IPv6 addresses.
 *
 * The parser is strict, so that the address configured is the one the
 * operator wrote: `010.0.0.1` is refused rather than read as 10 or as 8, a
 * quartet over 255 is refused rather than truncated, and a trailing
 * character is refused rather than ignored. A refused boot-line option
 * leaves the machine on the network it already had, and is logged.
 */

#include "netconf.h"
#include "net.h"
#include "driver/netdev.h"
#include "arp/arp.h"
#include "ip/ip.h"
#include "ip6/ip6.h"
#include "ip6/nd6.h"
#include "ip6/route6.h"
#include "../svctimer.h"
#include "../cmdline.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../mm/kheap.h"
#include "../proc/refusal.h"
#include "../timer.h"

/* The first interface's configuration, the SLIRP network until the boot line
 * or a program gives another. */
uint32_t net_ip_addr = NET_IP_ADDR_DEFAULT;
uint32_t net_ip_mask = NET_IP_MASK_DEFAULT;
uint32_t net_ip_gateway = NET_IP_GATEWAY_DEFAULT;

/**
 * Read one two-digit hexadecimal byte, advancing `*s` past it.
 *
 * @return 1 on success, 0 on anything that is not two hexadecimal digits.
 */
static int parse_hex_byte(const char **s, uint8_t *out)
{
    const char *p = *s;
    uint32_t v = 0;
    int i;

    for (i = 0; i < 2; i++) {
        char c = p[i];
        int d;

        if (c >= '0' && c <= '9') {
            d = c - '0';
        } else if (c >= 'a' && c <= 'f') {
            d = c - 'a' + 10;
        } else if (c >= 'A' && c <= 'F') {
            d = c - 'A' + 10;
        } else {
            return 0;
        }
        v = (v << 4) | (uint32_t)d;
    }
    *out = (uint8_t)v;
    *s = p + 2;
    return 1;
}

/**
 * Read a hardware address, six hexadecimal bytes separated by colons.
 *
 * @return 1 on success with the six bytes in `out`, 0 on anything else.
 */
static int parse_mac(const char **s, uint8_t *out)
{
    int i;

    for (i = 0; i < 6; i++) {
        if (i != 0) {
            if (**s != ':') {
                return 0;
            }
            (*s)++;
        }
        if (!parse_hex_byte(s, &out[i])) {
            return 0;
        }
    }
    return 1;
}

/** Whether two hardware addresses are the same. */
static int mac_equal(const uint8_t *a, const uint8_t *b)
{
    int i;

    for (i = 0; i < 6; i++) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

/**
 * `rach2.ifaddr=52:54:00:12:34:57,10.0.3.5/24` gives that card that address,
 * and a gateway may follow after another comma. A card found in another
 * order on the next boot still takes the address the operator meant for it.
 * The address and prefix are copied out to the comma before they are parsed,
 * since `netconf_parse_cidr` reads a whole string. The configuration is
 * written into the card's record directly, without what `addr_replace`
 * drops, since this runs at boot, before any program has opened a socket.
 */
void netconf_apply_by_mac(void)
{
    char value[80];
    int n;
    int count = kcmdline_count("rach2.ifaddr");

    for (n = 0; n < count; n++) {
        const char *p = value;
        uint8_t mac[6];
        uint32_t ip = 0, mask = 0, gw = 0;
        struct netdev *nd = 0;
        int i;

        if (!kcmdline_value_nth("rach2.ifaddr", n, value, (unsigned int)sizeof(value))) {
            klog(KLOG_WARN, "net", "ifaddr: value too long");
            continue;
        }
        if (!parse_mac(&p, mac) || *p != ',') {
            klog(KLOG_WARN, "net", "ifaddr: %s: not a hardware address", value);
            continue;
        }
        p++;
        {
            char cidr[24];
            int c = 0;

            while (p[c] != '\0' && p[c] != ',' && c < (int)sizeof(cidr) - 1) {
                cidr[c] = p[c];
                c++;
            }
            cidr[c] = '\0';
            p += c;
            if (!netconf_parse_cidr(cidr, &ip, &mask)) {
                klog(KLOG_WARN, "net", "ifaddr: %s: not an address and prefix", value);
                continue;
            }
        }
        if (*p == ',') {
            p++;
            if (!netconf_parse_addr(p, &gw)) {
                klog(KLOG_WARN, "net", "ifaddr: %s: not a gateway", value);
                continue;
            }
            if (!netconf_gateway_ok(gw, ip, mask)) {
                klog(KLOG_WARN, "net", "ifaddr: %s: the gateway is not on that subnet", value);
                continue;
            }
        }
        for (i = 0; i < netdev_count(); i++) {
            if (mac_equal(netdev_at(i)->mac, mac)) {
                nd = netdev_at(i);
                break;
            }
        }
        if (!nd) {
            klog(KLOG_WARN, "net", "ifaddr: %s: no card of this machine has that address", value);
            continue;
        }
        nd->ip = ip;
        nd->mask = mask;
        nd->gateway = gw;
        if (nd == netdev_first()) {
            net_ip_addr = ip;
            net_ip_mask = mask;
            net_ip_gateway = gw;
        }
        klog(KLOG_INFO, "net", "%s: configured by its station address", nd->name);
    }
}

void netconf_publish(void)
{
    struct netdev *nd = netdev_first();

    if (nd) {
        nd->ip = net_ip_addr;
        nd->mask = net_ip_mask;
        nd->gateway = net_ip_gateway;
    }
}

/**
 * Read one decimal quartet, 0 to 255, advancing `*s` past it.
 *
 * A leading zero on a multi-digit number is refused: it reads as octal in
 * enough other places that the same text would mean two different addresses to
 * two readers.
 *
 * @return 1 on success, 0 on a malformed or out-of-range quartet.
 */
static int parse_quartet(const char **s, uint32_t *out)
{
    const char *p = *s;
    uint32_t v = 0;
    int digits = 0;

    if (*p < '0' || *p > '9') {
        return 0;
    }
    if (*p == '0' && p[1] >= '0' && p[1] <= '9') {
        return 0;
    }
    while (*p >= '0' && *p <= '9') {
        v = v * 10u + (uint32_t)(*p - '0');
        if (v > 255u) {
            return 0;
        }
        p++;
        digits++;
        if (digits > 3) {
            return 0;
        }
    }
    *s = p;
    *out = v;
    return 1;
}

/**
 * Read `A.B.C.D`, advancing `*s` past it, without judging the result.
 *
 * @return 1 on a well-formed dotted quad, 0 otherwise.
 */
static int parse_quad(const char **s, uint32_t *ip)
{
    uint32_t part[4];
    int i;

    for (i = 0; i < 4; i++) {
        if (i > 0) {
            if (**s != '.') {
                return 0;
            }
            (*s)++;
        }
        if (!parse_quartet(s, &part[i])) {
            return 0;
        }
    }
    *ip = (part[0] << 24) | (part[1] << 16) | (part[2] << 8) | part[3];
    return 1;
}

int netconf_address_is_impossible(uint32_t ip)
{
    uint32_t top = ip >> 24;

    return top == 0u || top == 127u || top >= 224u;
}

int netconf_parse_addr(const char *s, uint32_t *ip)
{
    uint32_t v;

    if (!parse_quad(&s, &v) || *s != '\0') {
        return 0;
    }
    if (netconf_address_is_impossible(v)) {
        return 0;
    }
    *ip = v;
    return 1;
}

/** Whether `ip` is a host of its subnet under the contiguous `mask`: any
 * address of a /31 or /32, and of a wider subnet one that is neither its
 * network nor its broadcast address. */
static int is_host(uint32_t ip, uint32_t mask)
{
    return !NETDEV_MASK_HAS_BROADCAST(mask) || (ip != (ip & mask) && ip != (ip | ~mask));
}

int netconf_parse_cidr(const char *s, uint32_t *ip, uint32_t *mask)
{
    uint32_t v, prefix, m;

    if (!parse_quad(&s, &v)) {
        return 0;
    }
    if (*s != '/') {
        return 0;
    }
    s++;
    if (!parse_quartet(&s, &prefix) || *s != '\0') {
        return 0;
    }
    if (prefix < 1u || prefix > 32u) {
        return 0;
    }
    m = (uint32_t)(0xFFFFFFFFu << (32u - prefix));
    if (netconf_address_is_impossible(v) || !is_host(v, m)) {
        return 0;
    }
    *ip = v;
    *mask = m;
    return 1;
}

int netconf_gateway_ok(uint32_t gw, uint32_t ip, uint32_t mask)
{
    if (netconf_address_is_impossible(gw)) {
        return 0;
    }
    if ((gw & mask) != (ip & mask)) {
        return 0;
    }
    if (gw == ip) {
        return 0;
    }
    return is_host(gw, mask);
}

int netconf_apply(const char **why)
{
    char value[40];
    uint32_t ip = 0, mask = 0, gw = 0;
    int have_ip, have_gw;

    *why = "";
    have_ip = kcmdline_count("rach2.ip") > 0;
    have_gw = kcmdline_count("rach2.gateway") > 0;

    if (!have_ip && !have_gw) {
        return NETCONF_DEFAULT;
    }
    if (kcmdline_count("rach2.ip") > 1 || kcmdline_count("rach2.gateway") > 1) {
        *why = "the address was given more than once";
        return NETCONF_REFUSED;
    }
    if (!have_ip) {
        *why = "a gateway was given with no address to reach it from";
        return NETCONF_REFUSED;
    }
    if (!kcmdline_value("rach2.ip", value, (unsigned int)sizeof(value))) {
        *why = "the address is longer than an address can be";
        return NETCONF_REFUSED;
    }
    if (value[0] == 'n' && value[1] == 'o' && value[2] == 'n' && value[3] == 'e' &&
        value[4] == '\0') {
        if (have_gw) {
            *why = "a gateway was given with no address to reach it from";
            return NETCONF_REFUSED;
        }
        net_ip_addr = 0;
        net_ip_mask = 0;
        net_ip_gateway = 0;
        netconf_publish();
        return NETCONF_NONE;
    }
    if (!netconf_parse_cidr(value, &ip, &mask)) {
        *why = "the address is not a usable A.B.C.D/prefix";
        return NETCONF_REFUSED;
    }
    if (have_gw) {
        if (!kcmdline_value("rach2.gateway", value, (unsigned int)sizeof(value))) {
            *why = "the gateway is longer than an address can be";
            return NETCONF_REFUSED;
        }
        if (!netconf_parse_addr(value, &gw)) {
            *why = "the gateway is not a usable A.B.C.D";
            return NETCONF_REFUSED;
        }
        if (!netconf_gateway_ok(gw, ip, mask)) {
            *why = "the gateway is not a host on the given subnet";
            return NETCONF_REFUSED;
        }
    }

    net_ip_addr = ip;
    net_ip_mask = mask;
    net_ip_gateway = gw;
    netconf_publish();
    return NETCONF_APPLIED;
}

/** Append `v`, 0 to 255, to `out` and return how many characters that took. */
static int put_quartet(char *out, uint32_t v)
{
    int n = 0;

    if (v >= 100u) {
        out[n++] = (char)('0' + (v / 100u));
    }
    if (v >= 10u) {
        out[n++] = (char)('0' + ((v / 10u) % 10u));
    }
    out[n++] = (char)('0' + (v % 10u));
    return n;
}

void netconf_format(uint32_t ip, char *out)
{
    int n = 0;
    int i;

    for (i = 3; i >= 0; i--) {
        n += put_quartet(out + n, (ip >> (i * 8)) & 0xFFu);
        if (i > 0) {
            out[n++] = '.';
        }
    }
    out[n] = '\0';
}

int netconf_prefix_of(uint32_t mask)
{
    int n = 0;

    while (mask & 0x80000000u) {
        n++;
        mask <<= 1;
    }
    return n;
}

int netconf_is_broadcast(uint32_t ip)
{
    return netdev_is_broadcast(ip);
}

/** Whether `mask` is a run of ones followed by a run of zeros. */
static int mask_ok(uint32_t mask)
{
    uint32_t inverted = ~mask;

    return (inverted & (inverted + 1u)) == 0u;
}

uint32_t netconf_broadcast(void)
{
    if (net_ip_addr == 0 || !NETDEV_MASK_HAS_BROADCAST(net_ip_mask)) {
        return 0xFFFFFFFFu;
    }
    return net_ip_addr | ~net_ip_mask;
}

/**
 * The classful mask an address implies, for the moment between being given an
 * address and being given a mask: 255.0.0.0 below 128, 0/8 among them,
 * 255.255.0.0 below 192, 255.255.255.0 below 224, a host mask from 240 up,
 * and none for 0.0.0.0 and 255.255.255.255, as Linux's inet_abc_len gives
 * them. The caller refuses multicast, 224/4, before asking.
 *
 * `ifconfig eth0 A.B.C.D` is one ioctl and `netmask M.M.M.M` is the next, so
 * there is a moment with an address and no mask, and a machine that refused to
 * hold it could never be configured at all: the mask ioctl would have no
 * address to judge against and the address ioctl no mask. Linux fills the gap
 * the same way, with the class of the first byte.
 */
static uint32_t classful_mask(uint32_t ip)
{
    uint32_t top = ip >> 24;

    if (!ip || ip == 0xffffffffu)
        return 0;
    if (top >= 240)
        return 0xffffffffu;
    if (top < 128u) {
        return 0xFF000000u;
    }
    if (top < 192u) {
        return 0xFFFF0000u;
    }
    return 0xFFFFFF00u;
}

/** Return whether `nd` is the first interface. */
static int is_machine(const struct netdev *nd)
{
    return nd != 0 && nd == netdev_first();
}

/**
 * Put `ip`, `mask` and `peer` in force on `nd` as its first address, and
 * leave its gateway and added routes alone.
 *
 * A change, a new address or a new mask under an address, is logged, drops the
 * ARP mappings of the interface but the permanent ones (of every interface, for
 * the first) and the datagrams waiting for them; a TCP connection from the old
 * address is kept (`tcp_ip_tx`). The first interface's address and mask are
 * copied to `net_ip_addr` and `net_ip_mask`. The caller holds `net_lock`.
 */
static void addr_install(struct netdev *nd, uint32_t ip, uint32_t mask, uint32_t peer)
{
    uint32_t old = nd->ip;
    uint32_t old_mask = nd->mask;
    uint32_t old_peer = nd->peer;

    nd->ip = ip;
    nd->mask = mask;
    nd->peer = peer;
    if (is_machine(nd)) {
        net_ip_addr = ip;
        net_ip_mask = mask;
    }

    if (ip != old || (ip != 0 && (mask != old_mask || peer != old_peer))) {
        char addr[16];

        if (ip != 0) {
            netconf_format(ip, addr);
            klog(KLOG_INFO, "net", "%s: IPv4 %s/%d", nd->name, addr, netconf_prefix_of(mask));
        } else {
            klog(KLOG_INFO, "net", "%s: IPv4 none", nd->name);
        }
        if (is_machine(nd)) {
            arp_flush();
        } else {
            arp_forget_dev(nd);
        }
    }
}

/** Erase the extra address at slot i and slide the following slots up. */
static void addr_erase_extra(struct netdev *nd, int i)
{
    for (; i + 1 < nd->naddr2; i++) {
        nd->ip2[i] = nd->ip2[i + 1];
        nd->mask2[i] = nd->mask2[i + 1];
        nd->peer2[i] = nd->peer2[i + 1];
        NETDEV_ADDR4(nd, i + 1) = NETDEV_ADDR4(nd, i + 2);
    }
    nd->naddr2--;
}

/* The IPv4 settings of `all`, of `default` and of each slot's interface,
 * whose index and namespace `conf4_index` and `conf4_ns_at` keep; `set` has
 * a bit for each key written to the interface itself. */
struct conf4 {
    int32_t v[NETCONF4_CONF_KEYS];
    uint32_t set;
};

/* The `all` and `default` of one network namespace, as Linux keeps them in
 * each namespace's devconf_all and devconf_dflt, and the settings of its own
 * `lo`, which holds no slot: the first namespace's in `conf4_first`, each
 * other's on the list `conf4_others` from its start (`netconf_ns_start`) to
 * its end. */
struct conf4_ns {
    const struct netns *ns;
    struct conf4 all, dflt, lo;
    struct conf4_ns *next;
};

static struct conf4_ns conf4_first, *conf4_others;
static struct conf4 conf4_ifs[NETDEV_MAX + 1];
static int conf4_index[NETDEV_MAX + 1];
static const struct netns *conf4_ns_at[NETDEV_MAX + 1];

/** The `all` and `default` of the network namespace `ns`, NULL for the
 * first; NULL for one whose start found no memory for them. */
static struct conf4_ns *conf4_ns_of(const struct netns *ns)
{
    struct conf4_ns *c;

    if (!ns) {
        return &conf4_first;
    }
    for (c = conf4_others; c && c->ns != ns; c = c->next) {
    }
    return c;
}

int netconf_ns_start(const struct netns *ns)
{
    struct conf4_ns *c = kmalloc(sizeof(*c));

    if (!c) {
        return -ENOBUFS;
    }
    c->ns = ns;
    c->all = conf4_first.all;
    c->dflt = conf4_first.dflt;
    c->lo = c->dflt;
    c->lo.set = 0;
    c->next = conf4_others;
    conf4_others = c;
    return 0;
}

void netconf_ns_gone(const struct netns *ns)
{
    struct conf4_ns **at, *c;

    for (at = &conf4_others; (c = *at) != 0; at = &c->next) {
        if (c->ns == ns) {
            *at = c->next;
            kfree(c);
            return;
        }
    }
}

/** Make the settings of slot `slot` afresh for `nd` from its namespace's
 * `default`. Packets on several processors may find them another's at once: the
 * first makes them under `net_link_lock`, and the slot's names, which
 * `conf4_of` compares, are written last, the index after the namespace. */
static void conf4_afresh(int slot, const struct netdev *nd)
{
    uint32_t lock = net_link_enter();
    const struct conf4_ns *ns;

    if (conf4_index[slot] != nd->index || conf4_ns_at[slot] != nd->ns) {
        conf4_index[slot] = 0;
        k_barrier();
        ns = conf4_ns_of(nd->ns);
        if (ns) {
            conf4_ifs[slot] = ns->dflt;
        } else {
            k_memset(&conf4_ifs[slot], 0, sizeof(conf4_ifs[slot]));
        }
        conf4_ifs[slot].set = 0;
        conf4_ns_at[slot] = nd->ns;
        k_barrier();
        conf4_index[slot] = nd->index;
    }
    net_link_leave(lock);
}

/** The settings of `nd`, its namespace's `default`'s for an interface new to
 * its slot or come from another namespace, as Linux makes an in_device
 * afresh after a move, and its namespace's for a namespace's own `lo`; NULL
 * for NULL or a slot past the table. */
static struct conf4 *conf4_of(const struct netdev *nd)
{
    int slot = netdev_slot(nd) - 1;
    struct conf4_ns *ns;

    if (nd && nd->loopback && nd->ns) {
        ns = conf4_ns_of(nd->ns);
        return ns ? &ns->lo : 0;
    }
    if (!nd || slot < 0 || slot > NETDEV_MAX) {
        return 0;
    }
    if (conf4_index[slot] != nd->index || conf4_ns_at[slot] != nd->ns) {
        conf4_afresh(slot, nd);
    }
    return &conf4_ifs[slot];
}

/** The `n`th interface of the network namespace `ns`, for `n` from -1 to
 * below `netdev_listed()`: for -1 the namespace's own `lo`, which the list
 * leaves out, when `ns` is not the first, then those the list holds; NULL
 * for one of another namespace. */
static struct netdev *conf4_nth(const struct netns *ns, int n)
{
    struct netdev *nd = n < 0 ? (ns ? netif_lo_of(ns) : 0) : netdev_at(n);

    return nd && nd->ns == ns ? nd : 0;
}

/** The settings `which` names in the caller's network namespace, or NULL
 * for no interface of that index there. */
static struct conf4 *conf4_which(int which)
{
    struct conf4_ns *ns = conf4_ns_of(net_ns_here());

    if (which == NETCONF4_CONF_ALL) {
        return ns ? &ns->all : 0;
    }
    if (which == NETCONF4_CONF_DEFAULT) {
        return ns ? &ns->dflt : 0;
    }
    return which >= 1 ? conf4_of(netdev_seen_by_index(which)) : 0;
}

int netconf4_conf_get(int which, int key, int32_t *value)
{
    struct conf4 *c;
    uint32_t lock;

    if (key < 0 || key >= NETCONF4_CONF_KEYS) {
        return -EINVAL;
    }
    lock = net_enter();
    c = conf4_which(which);
    if (c) {
        *value = c->v[key];
    }
    net_unlock(lock);
    return c ? 0 : -ENODEV;
}

/**
 * A write of `all`'s forwarding that changes it is Linux's
 * inet_forward_change: `default` and every interface of the namespace take
 * the value. A write of `default`'s forwarding reaches no interface, as
 * devinet_sysctl_forward leaves them, and a write of another setting of
 * `default` reaches each interface whose own value was never written.
 */
int netconf4_conf_set(int which, int key, int32_t value)
{
    const struct netns *here = net_ns_here();
    struct conf4 *c;
    uint32_t lock;
    int32_t old;
    int i;

    if (key < 0 || key >= NETCONF4_CONF_KEYS) {
        return -EINVAL;
    }
    net_config_lock();
    lock = net_lock();
    c = conf4_which(which);
    if (!c) {
        net_unlock(lock);
        net_config_unlock();
        return -ENODEV;
    }
    old = c->v[key];
    c->v[key] = value;
    c->set |= 1u << key;
    if (key == NETCONF4_FORWARDING && which == NETCONF4_CONF_ALL && old != value) {
        conf4_ns_of(here)->dflt.v[key] = value;
        for (i = -1; i < netdev_listed(); i++) {
            struct conf4 *d = conf4_of(conf4_nth(here, i));

            if (d) {
                d->v[key] = value;
                d->set |= 1u << key;
            }
        }
    } else if (which == NETCONF4_CONF_DEFAULT && key != NETCONF4_FORWARDING) {
        for (i = -1; i < netdev_listed(); i++) {
            struct conf4 *d = conf4_of(conf4_nth(here, i));

            if (d && !(d->set & (1u << key))) {
                d->v[key] = value;
            }
        }
    }
    net_unlock(lock);
    net_config_unlock();
    return 0;
}

int netconf4_forwarding(const struct netdev *nd)
{
    const struct conf4 *c = conf4_of(nd);

    return c && c->v[NETCONF4_FORWARDING] != 0;
}

/** Whether a primary of `nd` that goes promotes its first secondary:
 * promote_secondaries not 0 on `nd` or in `all`. */
static int promotes(const struct netdev *nd)
{
    const struct conf4 *c = conf4_of(nd);
    const struct conf4_ns *ns = conf4_ns_of(nd->ns);

    return (ns && ns->all.v[NETCONF4_PROMOTE_SECONDARIES]) ||
           (c && c->v[NETCONF4_PROMOTE_SECONDARIES]);
}

/**
 * Move the secondary at extra slot `s`, the first of the departing primary
 * `a`'s subnet, to where Linux's __inet_del_ifa puts the address it
 * promotes: after the last primary between them whose scope is `a`'s or
 * narrower, or right after `a`, which its caller then removes. The slots
 * between move down one.
 */
static void addr_promote(struct netdev *nd, int a, int s)
{
    uint32_t ip = nd->ip2[s], mask = nd->mask2[s], peer = nd->peer2[s];
    struct addr4_routes opts = NETDEV_ADDR4(nd, s + 1);
    int k, t = a;

    for (k = a + 1; k < s; k++) {
        if (!netdev_secondary(nd, k) &&
            NETDEV_ADDR4(nd, k + 1).scope >= NETDEV_ADDR4(nd, a + 1).scope) {
            t = k;
        }
    }
    for (k = s; k > t + 1; k--) {
        nd->ip2[k] = nd->ip2[k - 1];
        nd->mask2[k] = nd->mask2[k - 1];
        nd->peer2[k] = nd->peer2[k - 1];
        NETDEV_ADDR4(nd, k + 1) = NETDEV_ADDR4(nd, k);
    }
    nd->ip2[t + 1] = ip;
    nd->mask2[t + 1] = mask;
    nd->peer2[t + 1] = peer;
    NETDEV_ADDR4(nd, t + 2) = opts;
}

/** Deal with the same-subnet secondaries of a departing primary: promote
 * the first when `promotes` says so, else delete them all. */
static void addr_remove_aliases(struct netdev *nd, int a)
{
    uint32_t mask = a < 0 ? nd->mask : nd->mask2[a];
    uint32_t prefix = netdev_addr_dst(nd, a) & mask;
    int i;
    if (netdev_secondary(nd, a))
        return;
    if (promotes(nd)) {
        for (i = a + 1; i < nd->naddr2; i++) {
            if (nd->mask2[i] == mask && (netdev_addr_dst(nd, i) & mask) == prefix) {
                addr_promote(nd, a, i);
                return;
            }
        }
        return;
    }
    for (i = nd->naddr2 - 1; i > a; i--) {
        if (nd->mask2[i] == mask && (netdev_addr_dst(nd, i) & mask) == prefix) {
            uint32_t old = nd->ip2[i];
            addr_erase_extra(nd, i);
            netdev_route_lost_source(nd->ns, old);
        }
    }
}

/** Apply the removal of the first address before reinsertion.
 * All lookups during this interval run under the caller's network lock. */
static void addr_unlink(struct netdev *nd)
{
    uint32_t old = nd->ip;
    addr_remove_aliases(nd, -1);
    nd->ip = 0;
    netdev_route_lost_source(nd->ns, old);
    nd->ip = old;
    if (!nd->naddr2)
        netdev_route_flush(nd, 1);
}

/** The slot matching the local address `ip` and destination prefix
 * `*dst`/`mask`. A zero ip or null dst omits that match. The first slot
 * is -1, and `nd->naddr2` means no match. The caller holds net_lock. */
int netconf_addr_find(const struct netdev *nd, uint32_t ip, uint32_t mask, const uint32_t *dst)
{
    int i;

    for (i = -1; i < nd->naddr2; i++) {
        uint32_t local = i < 0 ? nd->ip : nd->ip2[i];
        uint32_t m = i < 0 ? nd->mask : nd->mask2[i];

        if (local && (!ip || ip == local) &&
            (!dst || (m == mask && (netdev_addr_dst(nd, i) & m) == (*dst & m)))) {
            break;
        }
    }
    return i;
}

/** Move the address preceding extra slot i into it, including its options. */
static void addr_shift_right(struct netdev *nd, int i)
{
    nd->ip2[i] = i ? nd->ip2[i - 1] : nd->ip;
    nd->mask2[i] = i ? nd->mask2[i - 1] : nd->mask;
    nd->peer2[i] = i ? nd->peer2[i - 1] : nd->peer;
    NETDEV_ADDR4(nd, i + 1) = NETDEV_ADDR4(nd, i);
}

/** Insert among primaries by scope, or append a same-scope secondary.
 * The caller holds net_lock and supplies the attributes of this address. */
static int addr_insert(struct netdev *nd, uint32_t ip, uint32_t mask, uint32_t peer,
                       const struct addr4_routes *opts)
{
    uint32_t dst = peer || opts->zero_peer ? peer : ip;
    int i = -1;
    if (nd->ip) {
        int primary = netconf_addr_find(nd, 0, mask, &dst);
        i = nd->naddr2;
        if (netconf_addr_find(nd, ip, mask, &dst) < i)
            return -EEXIST;
        if (primary < i && NETDEV_ADDR4(nd, primary + 1).scope != opts->scope)
            return -EINVAL;
        if (netdev_addr4_room(nd, nd->naddr2 + 1))
            return -ENOBUFS;
        if (primary == i)
            while (i >= 0 &&
                   (netdev_secondary(nd, i - 1) || NETDEV_ADDR4(nd, i).scope < opts->scope))
                addr_shift_right(nd, i--);
        nd->naddr2++;
    }
    NETDEV_ADDR4(nd, i + 1) = *opts;
    if (i < 0)
        addr_install(nd, ip, mask, peer);
    else {
        nd->ip2[i] = ip;
        nd->mask2[i] = mask;
        nd->peer2[i] = peer;
    }
    return 0;
}

/** Remove the first address and reinsert its replacement among survivors.
 * Zero stops after removal. Return the insertion error under net_lock. */
static int addr_replace(struct netdev *nd, uint32_t ip, uint32_t mask, uint32_t peer,
                        struct addr4_routes opts)
{
    int rc = 0;

    opts.deleted = 0;
    if (nd->ip)
        addr_unlink(nd);
    if (!nd->naddr2) {
        if (!ip)
            k_memset(&opts, 0, sizeof(opts));
        NETDEV_ADDR4(nd, 0) = opts;
        addr_install(nd, ip, mask, peer);
    } else {
        NETDEV_ADDR4(nd, 0) = NETDEV_ADDR4(nd, 1);
        addr_install(nd, nd->ip2[0], nd->mask2[0], nd->peer2[0]);
        addr_erase_extra(nd, 0);
        /* The removed primary made room for its replacement. */
        if (ip)
            rc = addr_insert(nd, ip, mask, peer, &opts);
    }
    (void)netdev_addr4_room(nd, 0);
    return rc;
}

int netconf_add_address(struct netdev *nd, uint32_t ip, uint32_t mask, const uint32_t *peer,
                        uint8_t scope)
{
    uint32_t flags;
    struct addr4_routes opts = {0};
    int rc;

    net_assert_config();
    if (!ip || !mask_ok(mask))
        return -EINVAL;
    flags = net_lock();
    opts.zero_peer = peer && !*peer;
    opts.scope = scope;
    rc = addr_insert(nd, ip, mask, peer && *peer != ip ? *peer : 0, &opts);
    if (!rc && nd->naddr2) {
        char text[16];
        netconf_format(ip, text);
        klog(KLOG_INFO, "net", "%s: IPv4 %s/%d added", nd->name, text, netconf_prefix_of(mask));
    }
    net_unlock(flags);
    return rc;
}

int netconf_del_address(struct netdev *nd, uint32_t ip, uint32_t mask, const uint32_t *dst)
{
    uint32_t flags = net_lock();
    int i = netconf_addr_find(nd, ip, mask, dst);

    if (i == nd->naddr2) {
        net_unlock(flags);
        return -EADDRNOTAVAIL;
    }
    if (i < 0) {
        addr_replace(nd, 0, 0, 0, NETDEV_ADDR4(nd, 0));
    } else {
        uint32_t old = nd->ip2[i];
        addr_remove_aliases(nd, i);
        addr_erase_extra(nd, i);
        netdev_route_lost_source(nd->ns, old);
        (void)netdev_addr4_room(nd, 0);
    }
    net_unlock(flags);
    return 0;
}

/** The earlier of the ticks `next` and `at`, of which 0 is no time. */
static uint64_t sooner(uint64_t next, uint64_t at)
{
    return at != 0 && (next == 0 || at < next) ? at : next;
}

uint64_t netconf_expire_addresses(uint64_t now)
{
    uint64_t next = 0;
    int i, a;
    for (i = 0; i < netdev_count(); i++) {
        struct netdev *nd = netdev_at(i);
        for (a = nd->naddr2 - 1; a >= -1; a--) {
            struct addr4_routes *opts = &NETDEV_ADDR4(nd, a + 1);
            uint32_t ip = a < 0 ? nd->ip : nd->ip2[a];
            if (opts->valid_until && now >= opts->valid_until) {
                uint32_t mask = a < 0 ? nd->mask : nd->mask2[a];
                uint32_t dst = netdev_addr_dst(nd, a);
                netconf_del_address(nd, ip, mask, &dst);
                continue;
            }
            if (opts->preferred_until && now >= opts->preferred_until) {
                opts->deprecated = 1;
            } else {
                next = sooner(next, opts->preferred_until);
            }
            next = sooner(next, opts->valid_until);
        }
    }
    return next;
}

static void lifetimes_run(void);
static struct svc_timer lifetimes = NET_TIMER_INIT(lifetimes_run);

/** End the lifetimes that are over, and wait for the next. */
static void lifetimes_run(void)
{
    uint64_t next = netconf_expire_addresses(tick_count());

    if (next != 0) {
        svc_timer_tick(&lifetimes, next);
    }
}

void netconf_lifetimes_start(void)
{
    svc_timer_in(&lifetimes, 1);
}

/** Set the first IPv4 address with its ioctl default mask or an explicit mask.
 * Zero removes the address. Repeating it preserves a mask set separately. */
int netconf_set_address(struct netdev *nd, uint32_t ip, uint32_t mask)
{
    uint32_t lock;
    struct addr4_routes opts;
    int rc = 0;

    net_assert_config();
    if (!nd)
        return -ENODEV;
    if ((ip >> 28) == 14 || !mask_ok(mask))
        return -EINVAL;
    lock = net_lock();
    opts = NETDEV_ADDR4(nd, 0);
    if (ip != nd->ip) {
        if (!ip || !nd->ip)
            k_memset(&opts, 0, sizeof(opts));
        opts.given_broadcast = opts.deprecated = opts.zero_peer = 0;
        opts.scope = IP_IS_LOOPBACK(ip) ? NETDEV_SCOPE_HOST : 0;
        opts.updated = (uint32_t)TICKS_TO_CLOCK(tick_count());
        if (!opts.created)
            opts.created = opts.updated;
        opts.valid_until = opts.preferred_until = 0;
        if (!mask && ip)
            mask = nd->l3 ? 0xffffffffu : classful_mask(ip);
        rc = addr_replace(nd, ip, mask, 0, opts);
    } else if (ip && mask && mask != nd->mask)
        rc = addr_replace(nd, ip, mask, nd->peer, opts);
    net_unlock(lock);
    return rc;
}

/** Replace the first IPv4 address's mask, preserving a custom broadcast.
 * A rejected mask leaves the address and every route in force. */
int netconf_set_netmask(struct netdev *nd, uint32_t mask)
{
    uint32_t lock, brd;
    int rc = 0;

    net_assert_config();
    if (!nd)
        return -ENODEV;
    lock = net_lock();
    if (!nd->ip)
        rc = -EADDRNOTAVAIL;
    else if (!mask_ok(mask))
        rc = -EINVAL;
    else if (mask != nd->mask) {
        struct addr4_routes opts = NETDEV_ADDR4(nd, 0);
        brd = netdev_addr_brd(nd, -1);
        if (!nd->l3 && !nd->loopback && mask < 0xfffffffeu && brd == (nd->ip | ~nd->mask))
            brd = nd->ip | ~mask;
        opts.given_broadcast = 1;
        opts.broadcast = brd;
        rc = addr_replace(nd, nd->ip, mask, nd->peer, opts);
    }
    net_unlock(lock);
    return rc;
}

int netconf_set_peer(struct netdev *nd, uint32_t peer)
{
    uint32_t flags = net_lock();
    int rc = 0;

    net_assert_config();
    if (nd->ip == 0) {
        rc = -EADDRNOTAVAIL;
    } else if ((peer >> 28) == 14) {
        rc = -EINVAL;
    } else if (peer != netdev_addr_dst(nd, -1)) {
        struct addr4_routes opts = NETDEV_ADDR4(nd, 0);
        opts.zero_peer = !peer;
        rc = addr_replace(nd, nd->ip, nd->mask, peer == nd->ip ? 0 : peer, opts);
    }
    net_unlock(flags);
    return rc;
}

int netconf_set_broadcast(struct netdev *nd, uint32_t addr)
{
    uint32_t flags = net_lock();
    int rc = 0;

    net_assert_config();
    if (!nd->ip) {
        net_unlock(flags);
        return -EADDRNOTAVAIL;
    }
    if (addr != netdev_addr_brd(nd, -1)) {
        struct addr4_routes opts = NETDEV_ADDR4(nd, 0);
        opts.given_broadcast = 1;
        opts.broadcast = addr;
        rc = addr_replace(nd, nd->ip, nd->mask, nd->peer, opts);
    }
    net_unlock(flags);
    return rc;
}

/** Set `nd`'s default gateway after checking that the interface reaches it. */
int netconf_set_gateway(struct netdev *nd, uint32_t gw)
{
    uint32_t flags;
    int rc = 0;

    net_assert_config();
    if (!nd) {
        return -ENODEV;
    }

    flags = net_lock();
    if (gw == 0) {
        nd->gateway = 0;
    } else if (!netdev_gateway_reachable(nd, gw) || netdev_owns(gw)) {
        rc = -EINVAL;
    } else {
        nd->gateway = gw;
    }
    if (is_machine(nd)) {
        net_ip_gateway = nd->gateway;
    }
    net_unlock(flags);
    return rc;
}

int netconf_room6(struct netdev *nd)
{
    uint32_t lock = net_lock();
    int rc = netdev_addr6_room(nd, nd->naddr6 + 1);

    if (rc == 0) {
        rc = netdev_group6_room(nd, 3);
    }
    if (rc == 0) {
        rc = route6_room(2);
    }
    net_unlock(lock);
    return rc;
}

/**
 * A card's address joins its solicited-node group, which neighbour
 * discovery asks for it on, and is tentative until duplicate detection
 * passes (`nd6_dad_start`), unless it is NETDEV_A6_NODAD; `lo` and an
 * interface of IP datagrams (`l3`) have no link to be asked on, and join
 * none, as Linux's addrconf_join_solict skips IFF_LOOPBACK and IFF_NOARP.
 * A preferred lifetime of 0 makes the address deprecated from the start.
 */
int netconf_insert_address6(struct netdev *nd, const uint8_t *addr, int prefix, int flags,
                            uint32_t valid, uint32_t preferred)
{
    struct netdev_addr6 *a;
    uint8_t group[IP6_ADDR_LEN];
    uint32_t lock;
    char text[40];
    int rc = 0;

    if (!nd) {
        return -ENODEV;
    }
    if (nd6_disabled(nd)) {
        return -EACCES;
    }
    if (prefix < 0 || prefix > 128 || preferred > valid || valid == 0 || ip6_is_unspecified(addr) ||
        ip6_is_multicast(addr) || ip6_is_v4mapped(addr) ||
        (ip6_is_loopback(addr) && !nd->loopback)) {
        return -EINVAL;
    }
    lock = net_lock();
    if (netdev_addr6_of(nd, addr)) {
        rc = -EEXIST;
    } else if (netconf_room6(nd) != 0) {
        rc = -ENOBUFS;
    } else if (!nd->loopback && !nd->l3) {
        ip6_solicited_node(addr, group);
        rc = netdev_join6(nd, group);
    }
    if (rc != 0) {
        net_unlock(lock);
        return rc;
    }
    a = &nd->addr6[nd->naddr6++];
    k_memset(a, 0, sizeof(*a));
    k_memcpy(a->addr, addr, IP6_ADDR_LEN);
    a->prefix = (uint8_t)prefix;
    a->scope = (uint8_t)ip6_scope(addr);
    a->solicited = (uint8_t)(!nd->loopback && !nd->l3);
    a->flags = (uint8_t)(flags & (NETDEV_A6_NODAD | NETDEV_A6_PERMANENT));
    if (preferred == 0) {
        a->flags |= NETDEV_A6_DEPRECATED;
    }
    a->proto = nd->loopback ? NETDEV_PROTO_KERNEL_LO : NETDEV_PROTO_UNSPEC;
    a->valid = valid;
    a->preferred = preferred;
    a->since = tick_count();
    a->dad_count = 0;
    a->regen = 0;
    if (!nd->loopback && !nd->l3 && !(flags & NETDEV_A6_NODAD)) {
        a->flags |= NETDEV_A6_TENTATIVE;
        nd6_dad_start(a);
    }
    nd6_by_count(0);
    net_unlock(lock);
    ip6_format(addr, text);
    klog(KLOG_INFO, "net", "%s: IPv6 %s/%d added", nd->name, text, prefix);
    return 0;
}

int netconf_add_address6(struct netdev *nd, const uint8_t *addr, int prefix, int flags,
                         uint32_t valid, uint32_t preferred)
{
    uint32_t lock = net_lock();
    int rc = netconf_insert_address6(nd, addr, prefix, flags, valid, preferred);
    if (!rc)
        route6_address_update(nd, 0, netdev_addr6_of(nd, addr));
    net_unlock(lock);
    return rc;
}

int netconf_del_address6(struct netdev *nd, const uint8_t *addr)
{
    struct netdev_addr6 *a;
    uint8_t group[IP6_ADDR_LEN];
    uint32_t lock;
    char text[40];
    int i;

    if (!nd) {
        return -ENODEV;
    }
    lock = net_lock();
    a = netdev_addr6_of(nd, addr);
    if (!a) {
        net_unlock(lock);
        return -EADDRNOTAVAIL;
    }
    if (a->solicited) {
        ip6_solicited_node(addr, group);
        netdev_leave6(nd, group);
    }
    ip6_format(addr, text);
    route6_address_removed(nd, (int)(a - nd->addr6));
    for (i = (int)(a - nd->addr6); i + 1 < nd->naddr6; i++) {
        nd->addr6[i] = nd->addr6[i + 1];
    }
    nd->naddr6--;
    (void)netdev_addr6_room(nd, 0);
    net_unlock(lock);
    klog(KLOG_INFO, "net", "%s: IPv6 %s removed", nd->name, text);
    return 0;
}

/**
 * The interface identifier is the modified EUI-64 of the station address
 * (RFC 4291, appendix A): ff:fe in its middle and the universal bit
 * inverted, or on an interface of IP datagrams, which has none, a random
 * one (`nd6_random_link_local`). Only an interface without one gets
 * it. An interface with IPv6 disabled gets nothing.
 */
static void link_local_up(struct netdev *nd)
{
    uint8_t ll[IP6_ADDR_LEN];
    struct netdev_addr6 *a;
    uint32_t lock;

    if (nd6_disabled(nd)) {
        return;
    }
    k_memset(ll, 0, sizeof(ll));
    ll[0] = 0xfe;
    ll[1] = 0x80;
    ll[8] = (uint8_t)(nd->mac[0] ^ 0x02);
    ll[9] = nd->mac[1];
    ll[10] = nd->mac[2];
    ll[11] = 0xff;
    ll[12] = 0xfe;
    ll[13] = nd->mac[3];
    ll[14] = nd->mac[4];
    ll[15] = nd->mac[5];
    lock = net_lock();
    if (nd->l3) {
        nd6_random_link_local(nd, ll);
    }
    if (!netdev_member6(nd, ip6_all_nodes)) {
        netdev_join6(nd, ip6_all_nodes);
    }
    if (!netdev_addr6_of(nd, ll) &&
        netconf_add_address6(nd, ll, 64, NETDEV_A6_PERMANENT, NETDEV_LIFETIME_FOREVER,
                             NETDEV_LIFETIME_FOREVER) == 0) {
        a = netdev_addr6_of(nd, ll);
        a->proto = NETDEV_PROTO_KERNEL_LL;
    }
    net_unlock(lock);
}

/** Room for the address of an interface that comes up is made before anything
 * changes. The driver hears of the change next and may refuse it; neighbour
 * discovery then starts on a card that comes up and forgets what it learned
 * on one that goes down. */
int netconf_set_up(struct netdev *nd, int up)
{
    int was = nd->up, rc;
    uint32_t flags;

    net_assert_config();
    up = up ? 1 : 0;
    if (up && !nd->loopback && !nd6_disabled(nd) && netconf_room6(nd) != 0) {
        return -ENOBUFS;
    }
    if (up != was && nd->ops && nd->ops->set_up) {
        rc = nd->ops->set_up(nd->dev, up);
        if (rc) {
            return rc;
        }
    }
    flags = net_lock();
    nd->up = up;
    if (was && !up) {
        netdev_route_flush(nd, 0);
    }
    net_unlock(flags);
    if (up != was) {
        netdev_carrier_changed(nd);
    }
    if (nd->up && !nd->loopback) {
        if (!was) {
            int a;

            flags = net_lock();
            for (a = 0; a <= nd->naddr2; a++)
                NETDEV_ADDR4(nd, a).deleted = 0;
            net_unlock(flags);
        }
        link_local_up(nd);
        nd6_if_up(nd);
    } else if (was && !nd->loopback) {
        nd6_if_down(nd);
    }
    return 0;
}
