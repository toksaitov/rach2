/* Exercise generic netlink, its real socket queue and userspace link policy.
 * host-deps: rach2/sys/network/socket/genetlink.c rach2/sys/tick.c
 * host-deps: rach2/sys/network/socket/address.c rach2/sys/network/ip6/addr6.c
 * host-deps: rach2/sys/network/ip6/route6.c rach2/sys/network/route.c
 * host-deps: rach2/sys/network/rule.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/kheap_host.c
 * host-deps: rach2/sys/network/driver/netdev_room.c
 * host-deps: tests/host/compat/ip_tx_none.c
 * host-deps: rach2/sys/network/socket/sockfilter.c
 * host-deps: tests/host/compat/svctimer_host.c
 * host-deps: tests/host/compat/nd6_timer_none.c
 * host-deps: tests/host/compat/net_beside_none.c
 * host-deps: tests/host/compat/netdev_stats_host.c
 * host-deps: tests/host/compat/net_config_none.c
 */
#include "../../rach2/sys/network/socket/netlink.c"
#include "compat/svctimer_host.h"

extern int printf(const char *format, ...);
extern long kheap_host_fail_in;
extern void (*kheap_host_refusing)(void);

static process_t process;
struct percpu cpu_table[NR_CPUS] = {{.current = &process}};
volatile uint64_t kernel_ticks;
uint32_t net_ip_gateway;
static struct netdev card;
/* How many interfaces the model lists, 1, or 0 while its card is removed. */
static int cards = 1;
static int carrier = 1, privileged = 1, failures, lock_depth, completed, calls;
static int failed_dumps;
static int expire_after_snapshot, route_snapshot;
static uint8_t request[512], received[32768], storage[8192];

#define CHECK(x)                                                                   \
    do {                                                                           \
        if (!(x)) {                                                                \
            printf("genetlink-test: fail: line %u: %s\n", (unsigned)__LINE__, #x); \
            ++failures;                                                            \
        }                                                                          \
    } while (0)

/** Count nested network exclusion; no handler may run while it is held. */
uint32_t net_lock(void)
{
    return (uint32_t)lock_depth++;
}

/** Restore the preceding network exclusion depth. */
void net_unlock(uint32_t flags)
{
    CHECK(lock_depth == (int)flags + 1);
    lock_depth = (int)flags;
    if (!lock_depth && expire_after_snapshot && --expire_after_snapshot == 0) {
        card.naddr2 = 0;
        (void)netdev_addr4_room(&card, 0);
    }
}

/** The model has only the initial network namespace. */
int net_ns_seen(void)
{
    return 1;
}
/** Return the privilege chosen by the current row. */
int net_admin(void)
{
    return privileged;
}
/** The model exposes one Ethernet interface, unless it is removed. */
int netdev_listed(void)
{
    return cards;
}
/** The model's initial namespace sees the interfaces it lists. */
int netdev_seen_count(void)
{
    return cards;
}
/** Return the one interface at index zero. */
struct netdev *netdev_at(int n)
{
    if (route_snapshot)
        CHECK(lock_depth > 0);
    return n < cards ? &card : 0;
}
/** The model has only the first network namespace, NULL. */
const struct netns *net_ns_here(void)
{
    return 0;
}
/** The first namespace's interface `n`, as `netdev_at` gives it. */
struct netdev *netdev_seen_at(int n)
{
    return netdev_at(n);
}
/** The first namespace's interface of index `index`. */
struct netdev *netdev_seen_by_index(int index)
{
    int i;

    for (i = 0; i < netdev_seen_count(); i++) {
        if (netdev_at(i) && netdev_at(i)->index == index)
            return netdev_at(i);
    }
    return 0;
}
/** The first namespace's `lo`. */
struct netdev *netif_lo_of(const struct netns *ns)
{
    (void)ns;
    return netdev_loopback();
}
/** The model has no other namespace to move an interface to. */
int netdev_move(struct netdev *nd, const struct netns *to)
{
    (void)nd;
    (void)to;
    return -EINVAL;
}
/** The model has no other namespace to move an interface to. */
int netdev_move_ok(const struct netdev *nd, const struct netns *to)
{
    (void)nd;
    (void)to;
    return -EINVAL;
}
/** The model's bridge has its answer from `netdev_set_master`. */
int netdev_master_ok(const struct netdev *port, const struct netdev *master, const struct netns *to)
{
    (void)port;
    (void)master;
    (void)to;
    return 0;
}
/** The model's rename has its answer from `netdev_rename`. */
int netdev_rename_ok(const struct netdev *nd, const struct netns *to, const char *name,
                     uint32_t len)
{
    (void)nd;
    (void)to;
    (void)name;
    (void)len;
    return 0;
}
/** The model has no process or descriptor that names a namespace. */
int net_ns_named(int by_fd, uint32_t id, const struct netns **to)
{
    (void)by_fd;
    (void)id;
    (void)to;
    return -ESRCH;
}
/** Report the physical carrier independently of administrative state. */
int netdev_running(const struct netdev *nd)
{
    (void)nd;
    return carrier;
}
/** Validate the model interface's Ethernet MTU. */
int netdev_mtu_ok(const struct netdev *nd, uint32_t mtu)
{
    (void)nd;
    return mtu >= 68 && mtu <= 1500;
}
/** Store an MTU after the caller has checked it. */
int netdev_set_mtu(struct netdev *nd, uint32_t mtu)
{
    nd->mtu = mtu;
    return 0;
}
/** The first namespace, the model's only one. */
struct netns init_netns;
/** Every process of the model is in the first namespace. */
struct ns_common *ns_of(const process_t *p, int kind)
{
    (void)p;
    (void)kind;
    return &init_netns.c;
}
/** The model counts no namespace's references. */
void ns_put(struct ns_common *c)
{
    (void)c;
}
/** The model's requests act in its one namespace with no loan. */
int net_ns_lend(struct netns *ns)
{
    (void)ns;
    return 0;
}
/** End no loan; `net_ns_lend` makes none. */
void net_ns_return(void)
{}
/** The model has no bridge to join. */
int netdev_set_master(struct netdev *port, struct netdev *master)
{
    (void)port;
    (void)master;
    return -EOPNOTSUPP;
}
/** The model has no bridge to tell. */
void netdev_port_changed(struct netdev *port)
{
    (void)port;
}
/** The model registers no kind of link. */
const struct netdev_link_kind *netdev_link_kind_find(const char *name, uint32_t len)
{
    (void)name;
    (void)len;
    return 0;
}
static int rooms_refused, up_refused;

/** Room for an interface's IPv6 address, which `rooms_refused` more requests
 * do not find. */
int netconf_room6(struct netdev *nd)
{
    (void)nd;
    if (rooms_refused <= 0) {
        return 0;
    }
    rooms_refused--;
    process.call_refused = CALL_NO_FRAME;
    return call_refused_note(-ENOBUFS);
}
/** Store administrative state without altering carrier, or find no memory for
 * it once `up_refused` is set. */
int netconf_set_up(struct netdev *nd, int up)
{
    if (up_refused) {
        up_refused = 0;
        process.call_refused = CALL_NO_FRAME;
        return call_refused_note(-ENOBUFS);
    }
    nd->up = up;
    return 0;
}
/** Count a socket or registry wake by its kind. */
void wq_wake(wait_queue_t *wq, uint32_t kinds)
{
    unsigned i;

    for (i = 0; i < WQ_KINDS; ++i) {
        if (kinds & (1u << i)) {
            ++wq->wakes[i];
        }
    }
}
/** Count every kind of wake. */
void wq_wake_all(wait_queue_t *wq)
{
    wq_wake(wq, WQ_ALL);
}
/** Require synchronous dispatch to have released the family before removal. */
int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    CHECK(!lock_depth && cond(arg));
    return 0;
}
/** Return the model tick count. */
uint64_t tick_count(void)
{
    return kernel_ticks;
}
/** No IPv6 forwarding option is enabled in this model. */
int nd6_conf_get(int which, int key, int32_t *value)
{
    (void)which;
    (void)key;
    *value = 0;
    return 0;
}
/** No IPv4 forwarding option is enabled in this model. */
int netconf4_conf_get(int which, int key, int32_t *value)
{
    (void)which;
    (void)key;
    *value = 0;
    return 0;
}
/** Model arp_forget with no addresses, routes or sockets. */
int arp_forget(struct netdev *nd, uint32_t ip)
{
    (void)nd;
    (void)ip;
    return 0;
}

/** Model arp_set with no addresses, routes or sockets. */
int arp_set(struct netdev *nd, uint32_t ip, const uint8_t *mac, int permanent)
{
    (void)nd;
    (void)ip;
    (void)mac;
    (void)permanent;
    return 0;
}

/** Model arp_snapshot with no addresses, routes or sockets. */
int arp_snapshot(struct arp_row *out, int max)
{
    (void)out;
    (void)max;
    return 0;
}

/** The model has one card with IPv6 enabled, unless it is removed. */
int netdev_count(void)
{
    return cards;
}

/** IPv6 is enabled on the model card. */
int nd6_disabled(const struct netdev *nd)
{
    (void)nd;
    return 0;
}

/** Every router on the model link is reachable. */
int nd6_router_usable(struct netdev *nd, const uint8_t *addr)
{
    (void)nd;
    (void)addr;
    return 1;
}

/** Model ip6_source with no addresses, routes or sockets. */
int ip6_source(const struct netdev *out, const uint8_t *dst, uint8_t *src)
{
    (void)out;
    (void)dst;
    (void)src;
    return 0;
}

/** Model nd6_forget with no addresses, routes or sockets. */
int nd6_forget(struct netdev *nd, const uint8_t *addr)
{
    (void)nd;
    (void)addr;
    return 0;
}

/** Model nd6_set with no addresses, routes or sockets. */
int nd6_set(struct netdev *nd, const uint8_t *addr, const uint8_t *mac, int permanent)
{
    (void)nd;
    (void)addr;
    (void)mac;
    (void)permanent;
    return 0;
}

/** Model nd6_snapshot with no addresses, routes or sockets. */
int nd6_snapshot(struct nd6_row *out, int max)
{
    (void)out;
    (void)max;
    return 0;
}

/* The times an address was given a lifetime. */
static int lifetimes_started;

/** Count a start of the lifetimes' timer, which netconf.c has. */
void netconf_lifetimes_start(void)
{
    lifetimes_started++;
}

/** Allocate the fixture's one IPv4 address, reporting duplicate insertion. */
int netconf_add_address(struct netdev *nd, uint32_t ip, uint32_t mask, const uint32_t *peer,
                        uint8_t scope)
{
    if (nd->ip)
        return -EEXIST;
    nd->ip = ip;
    nd->mask = mask;
    nd->peer = peer ? *peer : 0;
    NETDEV_ADDR4(nd, 0).scope = scope;
    return 0;
}

/** Allocate the address record used by the netlink and route code. */
int netconf_insert_address6(struct netdev *nd, const uint8_t *addr, int prefix, int flags,
                            uint32_t valid, uint32_t preferred)
{
    struct netdev_addr6 *a;
    if (netdev_addr6_room(nd, nd->naddr6 + 1))
        return -ENOBUFS;
    a = &nd->addr6[nd->naddr6++];
    k_memset(a, 0, sizeof(*a));
    k_memcpy(a->addr, addr, 16);
    a->prefix = (uint8_t)prefix;
    a->flags = (uint8_t)flags;
    a->valid = valid;
    a->preferred = preferred;
    return 0;
}

/** Model netconf_del_address with no addresses, routes or sockets. */
int netconf_del_address(struct netdev *nd, uint32_t ip, uint32_t mask, const uint32_t *dst)
{
    (void)nd;
    (void)ip;
    (void)mask;
    (void)dst;
    return 0;
}

/** Model netconf_del_address6 with no addresses, routes or sockets. */
int netconf_del_address6(struct netdev *nd, const uint8_t *addr)
{
    struct netdev_addr6 *a = netdev_addr6_of(nd, addr);
    int i;
    if (!a)
        return -EADDRNOTAVAIL;
    i = (int)(a - nd->addr6);
    route6_address_removed(nd, i);
    for (; i + 1 < nd->naddr6; i++)
        nd->addr6[i] = nd->addr6[i + 1];
    nd->naddr6--;
    return 0;
}

/** Model netconf_set_gateway with no addresses, routes or sockets. */
int netconf_set_gateway(struct netdev *nd, uint32_t gw)
{
    (void)nd;
    (void)gw;
    return 0;
}

/** Model netdev_addr6_of with no addresses, routes or sockets. */
struct netdev_addr6 *netdev_addr6_of(struct netdev *nd, const uint8_t *addr)
{
    int i;
    for (i = 0; i < nd->naddr6; i++)
        if (ip6_equal(addr, nd->addr6[i].addr))
            return &nd->addr6[i];
    return 0;
}

/** Model netdev_first with no addresses, routes or sockets. */
struct netdev *netdev_first(void)
{
    return 0;
}

/** Model netdev_holds with no addresses, routes or sockets. */
int netdev_holds(const struct netdev *nd, uint32_t ip)
{
    (void)nd;
    (void)ip;
    return 0;
}

/** Model netdev_rename, which no request here reaches. */
int netdev_rename(struct netdev *nd, const char *name, uint32_t len)
{
    (void)nd;
    (void)name;
    (void)len;
    return -EOPNOTSUPP;
}

/** Model netdev_loopback with no addresses, routes or sockets. */
struct netdev *netdev_loopback(void)
{
    return 0;
}

/** Model netdev_on_link with no addresses, routes or sockets. */
int netdev_on_link(const struct netdev *nd, uint32_t ip)
{
    (void)nd;
    (void)ip;
    return 0;
}

/** Model netdev_owner6 with no addresses, routes or sockets. */
struct netdev *netdev_owner6(const uint8_t *addr)
{
    (void)addr;
    return 0;
}

/** The fixture can supply its one address as an explicit preferred source. */
int netdev_owns(uint32_t ip)
{
    return ip && card.ip == ip;
}

/** Match the fixture's single IPv4 address. */
int netconf_addr_find(const struct netdev *nd, uint32_t ip, uint32_t mask, const uint32_t *dst)
{
    return nd->ip == ip && nd->mask == mask && (!dst || (*dst & mask) == (ip & mask)) ? -1
                                                                                      : nd->naddr2;
}

/** Model netdev_source with no addresses, routes or sockets. */
uint32_t netdev_source(const struct netdev *nd, uint32_t hop, int scope)
{
    (void)nd;
    (void)hop;
    (void)scope;
    return 0;
}

/** Model netif_ns_lo_set_up with no addresses, routes or sockets. */
int netif_ns_lo_set_up(struct netdev *nd, int up)
{
    (void)nd;
    (void)up;
    return 0;
}

/** Model socket_snapshot with no addresses, routes or sockets. */
int socket_snapshot(int family, int type, struct socket_row **rows)
{
    (void)family;
    (void)type;
    *rows = 0;
    return 0;
}

/** Model tcp_snapshot with no addresses, routes or sockets. */
int tcp_snapshot(struct tcp_row **rows)
{
    *rows = 0;
    return 0;
}

/** Model tcp_state_to_linux with no addresses, routes or sockets. */
int tcp_state_to_linux(int state)
{
    (void)state;
    return 0;
}

/** Model unix_snapshot with no addresses, routes or sockets. */
int unix_snapshot(struct unix_row **rows)
{
    *rows = 0;
    return 0;
}

static const struct nla_policy policy[3] = {
    {GENL_NLA_UNSPEC, 0, 0}, {GENL_NLA_U32, 0, 0}, {GENL_NLA_STRING, 1, 16}};
static struct genl_multicast_group groups[40];
static int family_held;         /* the family's own lock is taken */
static unsigned family_holds;   /* its takes */
static unsigned family_forgets; /* the sockets whose close it heard of */

/** Take the family's lock: a sleeping one, so never under net_lock, and never
 * twice. */
static void hold_family(void)
{
    CHECK(!lock_depth && !family_held);
    family_held = 1;
    ++family_holds;
}

/** Give the family's lock back. */
static void drop_family(void)
{
    CHECK(!lock_depth && family_held);
    family_held = 0;
}

/** Hear of a closed socket, under the family's lock. */
static void forget_port(uint32_t portid)
{
    CHECK(!lock_depth && family_held && portid);
    ++family_forgets;
}

/** Echo a validated scalar through the real unicast path. */
static int echo(const struct genl_info *info)
{
    struct genl_msg msg;
    uint8_t buf[64];

    CHECK(!lock_depth && family_held && info->cmd == 1 && info->userhdr[0] == 0x5a);
    CHECK(info->attrs[1] && nla_get_u32(info->attrs[1]) == 0x12345678u);
    ++calls;
    genl_msg_init(&msg, buf, sizeof(buf));
    genl_msg_begin(&msg, info->family, 1, info->seq, 0, 0);
    nla_put_u32(&msg, 1, nla_get_u32(info->attrs[1]));
    genl_msg_end(&msg);
    return genl_reply(info, &msg);
}

/** Return two pages with a stable cursor, the second completing the dump. */
static int enumerate(struct genl_dump *dump, struct genl_msg *msg)
{
    CHECK(!lock_depth && family_held && dump->info.userhdr[0] == 0x5a);
    genl_msg_begin(msg, dump->info.family, 2, dump->info.seq, 0, 0);
    nla_put_u32(msg, 1, (uint32_t)dump->args[0]);
    genl_msg_end(msg);
    ++dump->args[0];
    return dump->args[0] < 2;
}

/** Count exactly one cleanup for each started dump. */
static void finish_dump(struct genl_dump *dump)
{
    CHECK(!lock_depth && family_held && dump->args[0] == 2);
    ++completed;
}

/** Reject a semantic error with a borrowed explanation and byte offset. */
static int reject(const struct genl_info *info)
{
    CHECK(family_held);
    *info->extack = "rejected test value";
    *info->bad_offset = 24;
    return -EINVAL;
}

/** Fail a started dump after the dispatcher has acquired its storage. */
static int failed_dump(struct genl_dump *dump, struct genl_msg *msg)
{
    (void)msg;
    CHECK(!lock_depth && family_held && dump->args[0] == 0);
    return -EIO;
}

/** Reject a callback that claims more output without advancing the dump. */
static int empty_dump(struct genl_dump *dump, struct genl_msg *msg)
{
    (void)dump;
    (void)msg;
    return 1;
}

/** Count cleanup of a failed or empty callback. */
static void failed_done(struct genl_dump *dump)
{
    CHECK(!lock_depth && family_held && dump->args[0] == 0);
    ++failed_dumps;
}

static const struct genl_ops operations[] = {{1, GENL_ADMIN_PERM, 0, echo, 0, 0},
                                             {2, 0, 0, 0, enumerate, finish_dump},
                                             {3, 0, 0, reject, 0, 0},
                                             {4, 0, 0, 0, failed_dump, failed_done},
                                             {5, 0, 0, 0, empty_dump, failed_done}};
static struct genl_family family = {"test_family", 0,          7,      1,  2, policy,
                                    operations,    5,          groups, 40, 0, forget_port,
                                    hold_family,   drop_family};

/** Build a request independently of generic message encoding. */
static void make_request(unsigned type, unsigned cmd, unsigned flags, unsigned len)
{
    k_memset(request, 0, sizeof(request));
    put32(request, len);
    put16(request + 4, (uint16_t)type);
    put16(request + 6, (uint16_t)(flags | 1u));
    put32(request + 8, 0x1234);
    put32(request + 12, 0xdeadbeef);
    request[16] = (uint8_t)cmd;
    request[17] = 7;
    request[20] = 0x5a;
}

/** Read one whole queued datagram, leaving no fragment behind. */
static int take(struct socket *sock)
{
    int n = netlink_pending(sock);

    CHECK(n > 0 && (unsigned)n <= sizeof(received));
    if (n <= 0 || (unsigned)n > sizeof(received)) {
        return 0;
    }
    CHECK(netlink_peek(sock, 0, received, sizeof(received)) == n);
    netlink_consume(sock);
    return n;
}

/** Empty a model socket's queue. */
static void drain(struct socket *sock)
{
    while (netlink_pending(sock) >= 0) {
        (void)take(sock);
    }
}

/** Exercise family discovery, callbacks, framing and extended errors. */
static void requests(struct socket *sock)
{
    const struct nlattr *attrs[8], *ops[6], *item[3], *mcast[41];
    struct genl_msg msg;
    unsigned offset, n;

    make_request(GENL_ID_CTRL, 3, 0, 36);
    k_memset(request + 20, 0, 16);
    put16(request + 20, 16);
    put16(request + 22, 2);
    k_memcpy(request + 24, "test_family", 12);
    CHECK(netlink_send(sock, request, 36) == 36);
    CHECK(take(sock) > 20 && get16(received + 4) == GENL_ID_CTRL);
    CHECK(get32(received + 8) == 0x1234 && received[16] == 1 && received[17] == 2);
    n = get32(received);
    CHECK(nla_parse(received + 20, n - 20, 0, 7, attrs, 0) == 0);
    CHECK(nla_get_u16(attrs[1]) == family.id && nla_get_u32(attrs[3]) == 7);
    CHECK(nla_get_u32(attrs[4]) == 1 && nla_get_u32(attrs[5]) == 2);
    CHECK(nla_parse_nested(attrs[6], 0, 5, ops, 0) == 0);
    CHECK(nla_parse_nested(ops[1], 0, 2, item, 0) == 0);
    CHECK(nla_get_u32(item[1]) == 1 && nla_get_u32(item[2]) == 11);
    CHECK(nla_parse_nested(attrs[7], 0, 40, mcast, 0) == 0);
    CHECK(nla_parse_nested(mcast[40], 0, 2, item, 0) == 0);
    CHECK(nla_get_u32(item[2]) == groups[39].id);

    make_request(GENL_ID_CTRL, 3, 0x300, 20);
    CHECK(netlink_send(sock, request, 20) == 20);
    CHECK(take(sock) > 20 && (get16(received + 6) & 2));
    CHECK(take(sock) > 20 && (get16(received + 6) & 2));
    CHECK(take(sock) == 20 && get16(received + 4) == 3);

    make_request(family.id, 1, 4, 32);
    put16(request + 24, 8);
    put16(request + 26, 1);
    put32(request + 28, 0x12345678);
    CHECK(netlink_send(sock, request, 32) == 32 && calls == 1);
    CHECK(take(sock) == 32 && get16(received + 4) == family.id &&
          get32(received + 12) == state_of(sock)->pid);
    CHECK(take(sock) == 36 && get16(received + 4) == 2 && get32(received + 16) == 0);
    CHECK(get16(received + 6) & 0x100);
    privileged = 0;
    CHECK(netlink_send(sock, request, 32) == 32 && calls == 1);
    CHECK(take(sock) == 52 && (int32_t)get32(received + 16) == -EPERM);
    privileged = 1;

    make_request(family.id, 2, 0x304, 24);
    CHECK(netlink_send(sock, request, 24) == 24 && completed == 1);
    CHECK(take(sock) == 32 && (get16(received + 6) & 2) && get32(received + 28) == 0);
    CHECK(take(sock) == 32 && (get16(received + 6) & 2) && get32(received + 28) == 1);
    CHECK(take(sock) == 20 && get16(received + 4) == 3 && get32(received + 16) == 0);
    CHECK(netlink_pending(sock) == -1);
    make_request(family.id, 4, 0x300, 24);
    CHECK(netlink_send(sock, request, 24) == 24 && failed_dumps == 1);
    CHECK(take(sock) == 20 && get16(received + 4) == 3 && (int32_t)get32(received + 16) == -EIO);
    make_request(family.id, 5, 0x300, 24);
    CHECK(netlink_send(sock, request, 24) == 24 && failed_dumps == 2);
    CHECK(take(sock) == 20 && (int32_t)get32(received + 16) == -EMSGSIZE);

    CHECK(netlink_setsockopt(sock, 11, 1, 4) == 0);
    make_request(family.id, 3, 0, 24);
    CHECK(netlink_send(sock, request, 24) == 24);
    n = (unsigned)take(sock);
    CHECK(n > 44 && get16(received + 6) == 0x200);
    CHECK(nla_parse(received + 44, n - 44, 0, 2, item, 0) == 0);
    CHECK(nla_get_u32(item[2]) == 24);
    CHECK(netlink_setsockopt(sock, 10, 1, 4) == 0);
    CHECK(netlink_send(sock, request, 24) == 24);
    n = (unsigned)take(sock);
    CHECK(n > 36 && get16(received + 6) == 0x300);
    CHECK(nla_parse(received + 36, n - 36, 0, 2, item, 0) == 0);
    CHECK(nla_get_u32(item[2]) == 24);

    make_request(family.id, 1, 0, 32);
    put16(request + 24, 6);
    put16(request + 26, 1);
    CHECK(netlink_send(sock, request, 32) == 32 && calls == 1);
    n = (unsigned)take(sock);
    CHECK((int32_t)get32(received + 16) == -EINVAL);
    CHECK(nla_parse(received + 36, n - 36, 0, 2, item, 0) == 0);
    CHECK(nla_get_u32(item[2]) == 24);

    genl_msg_init(&msg, storage + 1, 64);
    CHECK(nla_put_u64(&msg, 1, 0x0123456789abcdefULL) == 0);
    CHECK(nla_parse(storage + 1, msg.len, 0, 2, item, &offset) == 0);
    CHECK(nla_get_u64(item[1]) == 0x0123456789abcdefULL);
    CHECK(nla_put_u32(&msg, 1, 7) == 0);
    CHECK(nla_parse(storage + 1, msg.len, 0, 2, item, &offset) == 0);
    CHECK(item[1] && nla_get_u32(item[1]) == 7 && offset == 0);
    CHECK(nla_parse(storage + 1, msg.len - 1, 0, 2, item, &offset) == -EINVAL);
    CHECK(!item[0] && !item[1] && !item[2] && offset == 12);
    genl_msg_init(&msg, storage, 4);
    CHECK(nla_put_u32(&msg, 1, 1) == -EMSGSIZE && msg.len == 0);
    CHECK(nla_put_flag(&msg, 2) == -EMSGSIZE && msg.len == 0);
}

/** Check all recipients, memberships above 32 and a slow reader's overrun. */
static void multicast(struct socket *a, struct socket *b)
{
    struct genl_msg msg;
    unsigned i;

    CHECK(netlink_bind(a, 0, 1) == 0);
    CHECK(netlink_setsockopt(b, 1, 1, 4) == 0);
    {
        uint8_t name[12];

        netlink_name(b, name);
        CHECK(get32(name + 8) == 1);
    }
    CHECK(netlink_setsockopt(a, 1, (int)groups[39].id, 4) == 0);
    CHECK(netlink_setsockopt(b, 1, (int)groups[39].id, 4) == 0);
    CHECK(netlink_setsockopt(b, 1, 2000, 4) == -EINVAL);
    CHECK(netlink_setsockopt(b, 1, 1, 3) == -EINVAL);
    genl_msg_init(&msg, storage, sizeof(storage));
    genl_msg_begin(&msg, &family, 1, 0, 0, 0);
    genl_msg_end(&msg);
    CHECK(genl_multicast(&family, 0, &msg) == 0);
    CHECK(take(a) == 24 && take(b) == 24);
    CHECK(genl_multicast(&family, 39, &msg) == 0);
    CHECK(take(a) == 24 && take(b) == 24);
    CHECK(netlink_setsockopt(a, 2, (int)groups[39].id, 4) == 0);
    CHECK(genl_multicast(&family, 39, &msg) == 0);
    CHECK(netlink_pending(a) == -1 && take(b) == 24);
    CHECK(netlink_setsockopt(a, 1, (int)groups[39].id, 4) == 0);
    genl_msg_init(&msg, storage, sizeof(storage));
    genl_msg_begin(&msg, &family, 1, 0, 0, 0);
    nla_put(&msg, 1, received, 4000);
    genl_msg_end(&msg);
    for (i = 0; i < 16; ++i) {
        CHECK(genl_multicast(&family, 39, &msg) == 0);
        CHECK(take(a) == (int)msg.len);
    }
    CHECK(genl_multicast(&family, 39, &msg) == -ENOBUFS);
    CHECK(!a->so_error && b->so_error == ENOBUFS);
    CHECK(take(a) == (int)msg.len);
    CHECK(state_of(b)->queued == 16 * msg.len);
    drain(b);
    b->so_error = 0;
    CHECK(netlink_setsockopt(b, 2, (int)groups[39].id, 4) == 0);
    CHECK(netlink_setsockopt(a, 2, (int)groups[39].id, 4) == 0);
    CHECK(genl_multicast(&family, 39, &msg) == 0);
    CHECK(netlink_pending(a) == -1 && netlink_pending(b) == -1);
}

/** Whether the attribute `attr` holds the string `name` with its NUL. */
static int has_name(const struct nlattr *attr, const char *name)
{
    unsigned i, n = (unsigned)k_strlen(name) + 1;

    if (!attr || nla_len(attr) != n) {
        return 0;
    }
    for (i = 0; i < n && nla_data(attr)[i] == (uint8_t)name[i]; ++i) {
    }
    return i == n;
}

/** Check one queued event of nlctrl: command `cmd`, of the family `name`. */
static void ctrl_event_is(struct socket *sock, unsigned cmd, const char *name)
{
    const struct nlattr *attrs[8];
    unsigned n = (unsigned)take(sock);

    CHECK(n > 20 && get16(received + 4) == GENL_ID_CTRL && received[16] == cmd);
    CHECK(get16(received + 6) == 0 && get32(received + 8) == 0);
    CHECK(nla_parse(received + 20, n - 20, 0, 7, attrs, 0) == 0 && attrs[2] != 0);
    CHECK(has_name(attrs[2], name));
}

/** nlctrl's group notify, 16 as on Linux, which NetworkManager joins: no
 * family's group takes its number, nlctrl's description names it, and a
 * member hears a family come and go, with its groups. */
static void ctrl_notify(struct socket *sock)
{
    static struct genl_multicast_group other_groups[1] = {{"other_group", 0}};
    static struct genl_family other = {"other_family", 0, 1, 0, 1, 0, operations, 1,
                                       other_groups,   1, 0, 0};
    const struct nlattr *attrs[8], *mcast[3], *item[3];
    unsigned i, n;

    for (i = 0; i < 40; ++i) {
        CHECK(groups[i].id != GENL_ID_CTRL);
    }
    make_request(GENL_ID_CTRL, 3, 0, 32);
    put16(request + 20, 11);
    put16(request + 22, 2);
    k_memcpy(request + 24, "nlctrl", 7);
    CHECK(netlink_send(sock, request, 32) == 32);
    n = (unsigned)take(sock);
    CHECK(n > 20 && nla_parse(received + 20, n - 20, 0, 7, attrs, 0) == 0 && attrs[7] != 0);
    CHECK(attrs[7] && nla_parse_nested(attrs[7], 0, 2, mcast, 0) == 0 && mcast[1] != 0);
    CHECK(mcast[1] && nla_parse_nested(mcast[1], 0, 2, item, 0) == 0);
    CHECK(mcast[1] && has_name(item[1], "notify"));
    CHECK(mcast[1] && nla_get_u32(item[2]) == GENL_ID_CTRL);
    CHECK(netlink_setsockopt(sock, 1, GENL_ID_CTRL, 4) == 0);
    CHECK(genl_register_family(&other) == 0);
    ctrl_event_is(sock, 1, "other_family");
    ctrl_event_is(sock, 7, "other_family");
    CHECK(nla_parse(received + 20, get32(received) - 20, 0, 7, attrs, 0) == 0);
    CHECK(attrs[7] && nla_parse_nested(attrs[7], 0, 2, mcast, 0) == 0);
    CHECK(mcast[1] && nla_parse_nested(mcast[1], 0, 2, item, 0) == 0);
    CHECK(mcast[1] && nla_get_u32(item[2]) == other_groups[0].id);
    CHECK(netlink_pending(sock) == -1);
    genl_unregister_family(&other);
    ctrl_event_is(sock, 8, "other_family");
    ctrl_event_is(sock, 2, "other_family");
    CHECK(netlink_pending(sock) == -1 && !other.id);
    CHECK(netlink_setsockopt(sock, 2, GENL_ID_CTRL, 4) == 0);
}

/** Read the two link policy attributes from a real RTM_NEWLINK response. */
static void check_link(struct socket *sock, unsigned mode, unsigned oper, int running)
{
    const struct nlattr *attrs[24];
    unsigned n = (unsigned)take(sock);

    CHECK(get16(received + 4) == 16 && n > 32);
    CHECK(nla_parse(received + 32, n - 32, 0, 23, attrs, 0) == 0);
    CHECK(nla_get_u8(attrs[16]) == oper && nla_get_u8(attrs[17]) == mode);
    CHECK(((get32(received + 24) & IFF_RUNNING) != 0) == running);
}

/** Exercise the supplicant's dormant/up transitions and route notifications. */
static void link_policy_test(struct socket *route, struct socket *watch)
{
    CHECK(netlink_bind(watch, 0, 1) == 0);
    make_request(19, 0, 4, 48);
    k_memset(request + 16, 0, 32);
    put32(request + 20, 1);
    put16(request + 32, 5);
    put16(request + 34, 17);
    request[36] = 1;
    put16(request + 40, 5);
    put16(request + 42, 16);
    request[44] = 5;
    CHECK(netlink_send(route, request, 48) == 48);
    CHECK(take(route) == 36 && get32(received + 16) == 0);
    check_link(watch, 1, 5, 0);
    request[44] = 6;
    CHECK(netlink_send(route, request, 48) == 48);
    CHECK(take(route) == 36 && get32(received + 16) == 0);
    check_link(watch, 1, 6, 1);
    carrier = 0;
    kernel_ticks += MS_TO_TICKS(100);
    CHECK(svc_timers_pass() == 1);
    check_link(watch, 1, 2, 0);
    carrier = 1;
    kernel_ticks += 1000;
    CHECK(svc_timers_pass() == 1);
    check_link(watch, 1, 5, 0);
    request[36] = 0;
    request[44] = 9;
    CHECK(netlink_send(route, request, 48) == 48);
    CHECK(take(route) == 36 && (int32_t)get32(received + 16) == -EINVAL);
    CHECK(netlink_pending(watch) == -1);
    request[44] = 6;
    CHECK(netlink_send(route, request, 48) == 48);
    (void)take(route);
    check_link(watch, 0, 6, 1);
}

/** Check that the link group hears RTM_DELLINK when the card is removed. */
static void link_gone_test(struct socket *watch)
{
    unsigned n;

    cards = 0;
    kernel_ticks += 1000;
    CHECK(svc_timers_pass() == 1);
    n = (unsigned)take(watch);
    CHECK(n > 32 && get16(received + 4) == 17);
    CHECK((int)get32(received + 20) == card.index);
    CHECK((get32(received + 24) & IFF_UP) == 0);
    CHECK(netlink_pending(watch) == -1);
    cards = 1;
    kernel_ticks += 1000;
    CHECK(svc_timers_pass() == 1);
    n = (unsigned)take(watch);
    CHECK(n > 32 && get16(received + 4) == 16);
    drain(watch);
}

/** Check that the comparison's timer ends with the last listener, and that
 * the next one to join starts it. */
static void watch_stops_test(struct socket *watch)
{
    CHECK(svc_timer_left(&watch_timer) == MS_TO_TICKS(100));
    CHECK(netlink_setsockopt(watch, NETLINK_DROP_MEMBERSHIP, 1, 4) == 0);
    kernel_ticks += MS_TO_TICKS(100);
    CHECK(svc_timers_pass() == 1 && !watching);
    CHECK(svc_timer_left(&watch_timer) == -1);
    CHECK(netlink_setsockopt(watch, NETLINK_ADD_MEMBERSHIP, 1, 4) == 0 && watching);
    CHECK(svc_timer_left(&watch_timer) == MS_TO_TICKS(100));
    kernel_ticks += MS_TO_TICKS(100);
    CHECK(svc_timers_pass() == 1 && netlink_pending(watch) == -1);
}

/** Load the 64-bit word at `p`, in the host's order as netlink's are. */
static uint64_t get64(const uint8_t *p)
{
    return (uint64_t)get32(p) | (uint64_t)get32(p + 4) << 32;
}

/**
 * Ask for the link by its index with counts past 2^32 and read them back:
 * whole in IFLA_STATS64, each eight bytes at its place in `struct
 * rtnl_link_stats64`, and their low halves in IFLA_STATS, as Linux truncates
 * them there.
 */
static void stats_test(struct socket *route)
{
    static const uint64_t want[8] = {
        0x100000001ull, 0x200000002ull, 0x123456789ull, 5000000000ull, 7, 0, 0x300000003ull, 9};
    const struct nlattr *attrs[24];
    const uint8_t *s32, *s64;
    unsigned n, i;

    card.rx_packets = want[0];
    card.tx_packets = want[1];
    card.rx_bytes = want[2];
    card.tx_bytes = want[3];
    card.rx_errors = want[4];
    card.rx_dropped = want[6];
    card.tx_dropped = want[7];
    make_request(18, 0, 0, 32);
    k_memset(request + 16, 0, 16);
    put32(request + 20, 1);
    CHECK(netlink_send(route, request, 32) == 32);
    n = (unsigned)take(route);
    CHECK(get16(received + 4) == 16 && n > 32);
    CHECK(nla_parse(received + 32, n - 32, 0, 23, attrs, 0) == 0);
    CHECK(attrs[7] && get16((const uint8_t *)attrs[7]) == 4 + 96);
    CHECK(attrs[23] && get16((const uint8_t *)attrs[23]) == 4 + 200);
    if (!attrs[7] || !attrs[23]) {
        return;
    }
    s32 = (const uint8_t *)attrs[7] + 4;
    s64 = (const uint8_t *)attrs[23] + 4;
    for (i = 0; i < 8; i++) {
        CHECK(get64(s64 + 8 * i) == want[i]);
        CHECK(get32(s32 + 4 * i) == (uint32_t)want[i]);
    }
    for (i = 8; i < 25; i++) {
        CHECK(get64(s64 + 8 * i) == 0);
    }
    CHECK(netlink_pending(route) == -1);
}

/** Exercise netlink's local and peer selectors and extended address flags. */
static void peer_address(void)
{
    uint8_t local[16] = {0x20, 1}, peer[16] = {0x30, 1};
    struct nl_build b = {0};
    uint8_t *ifa = msg_start(&b, request, RTM_NEWADDR, 0, 8);
    uint32_t body;
    ifa[0] = AF_INET6;
    ifa[1] = 64;
    put32(ifa + 4, (uint32_t)card.index);
    msg_attr(request, IFA_LOCAL, local, 16);
    msg_attr(request, IFA_ADDRESS, peer, 16);
    msg_attr32(request, IFA_FLAGS, IFA_F_NOPREFIXROUTE | NETDEV_A6_NODAD);
    msg_attr32(request, IFA_RT_PRIORITY, 57);
    body = get32(request) - NLMSG_HDRLEN;
    CHECK(addr_change(request, RTM_NEWADDR, NLM_F_EXCL, body) == 0);
    CHECK(card.naddr6 == 1 && ip6_equal(card.addr6[0].peer, peer));
    CHECK(card.addr6[0].metric == 57 && card.addr6[0].noprefix);
    CHECK(addr_change(request, RTM_NEWADDR, NLM_F_EXCL, body) == -EEXIST);
    CHECK(addr_change(request, RTM_NEWADDR, NLM_F_REPLACE, body) == 0);
    CHECK(card.addr6[0].noprefix);
    ifa[1] = 128;
    CHECK(addr_change(request, RTM_DELADDR, 0, body) == -EADDRNOTAVAIL && card.naddr6 == 1);
    ifa[1] = 64;
    CHECK(addr_change(request, RTM_DELADDR, 0, body) == 0 && !card.naddr6);
}

/** Submit a /64 address change with a metric and valid lifetime. */
static void prefix_address(int host, int replace, unsigned flags, uint32_t metric, uint32_t life)
{
    uint8_t local[16] = {0x20, 1}, cache[16] = {0};
    struct nl_build b = {0};
    uint8_t *ifa = msg_start(&b, request, RTM_NEWADDR, 0, 8);
    local[15] = (uint8_t)host;
    ifa[0] = AF_INET6;
    ifa[1] = 64;
    put32(ifa + 4, (uint32_t)card.index);
    msg_attr(request, IFA_LOCAL, local, 16);
    msg_attr32(request, IFA_FLAGS, NETDEV_A6_NODAD | flags);
    msg_attr32(request, IFA_RT_PRIORITY, metric);
    put32(cache, life);
    put32(cache + 4, life);
    msg_attr(request, IFA_CACHEINFO, cache, sizeof(cache));
    CHECK(!addr_change(request, RTM_NEWADDR, replace ? NLM_F_REPLACE : NLM_F_EXCL,
                       get32(request) - NLMSG_HDRLEN));
}

/** Count every direct route for the test subnet and metric in the dump. */
static int prefix_rows(uint32_t metric, uint32_t proto, uint32_t expires)
{
    uint8_t dst[16] = {0x20, 1};
    struct route6_row r;
    int n, count = 0;
    for (n = 0; route6_at(n, &r); n++)
        if (r.ifindex == card.index && !r.local && r.plen == 64 && r.metric == metric &&
            ip6_equal(r.dst, dst) && ip6_is_unspecified(r.gw)) {
            CHECK(r.proto == proto && r.expires == expires);
            count++;
        }
    return count;
}

/** End a row with an empty interface and routing table. */
static void clear_addresses(void)
{
    while (card.naddr6)
        CHECK(!netconf_del_address6(&card, card.addr6[0].addr));
    route6_forget(&card, -1);
    route6_pass();
}

/** Modify the actual route left by an explicit replacement. */
static void replace_address_prefix(void)
{
    struct route6_row r = {0};
    r.dst[0] = 0x20;
    r.dst[1] = 1;
    r.plen = 64;
    r.metric = 256;
    r.proto = 99;
    prefix_address(1, 0, 0, 256, NETDEV_LIFETIME_FOREVER);
    CHECK(!route6_change_row(&card, &r, 0, 1));
    CHECK(prefix_rows(256, 99, 0) == 1);
    prefix_address(1, 1, IFA_F_NOPREFIXROUTE, 0, NETDEV_LIFETIME_FOREVER);
    CHECK(!prefix_rows(256, 99, 0));
    prefix_address(1, 1, 0, 0, NETDEV_LIFETIME_FOREVER);
    CHECK(!route6_change_row(&card, &r, 0, 1));
    prefix_address(1, 1, 0, 0, 20);
    CHECK(prefix_rows(256, 99, 20) == 1);
    prefix_address(1, 1, 0, 0, NETDEV_LIFETIME_FOREVER);
    prefix_address(1, 1, 0, 512, NETDEV_LIFETIME_FOREVER);
    CHECK(!prefix_rows(256, 99, 0) && prefix_rows(512, ROUTE6_PROTO_KERNEL, 0) == 1);
    clear_addresses();
}

/** Use the last addition's deadline, even after that address is deleted. */
static void shared_deadline(void)
{
    struct route6_row r;
    uint8_t dst[16] = {0x20, 1};
    prefix_address(1, 0, 0, 256, 100);
    prefix_address(2, 0, 0, 512, 60);
    kernel_ticks += TICK_HZ;
    prefix_address(3, 0, 0, 256, 10);
    CHECK(prefix_rows(256, ROUTE6_PROTO_KERNEL, 10) == 1);
    CHECK(!netconf_del_address6(&card, card.addr6[2].addr));
    CHECK(prefix_rows(256, ROUTE6_PROTO_KERNEL, 10) == 1);
    kernel_ticks += 10 * TICK_HZ;
    route6_pass();
    CHECK(!prefix_rows(256, ROUTE6_PROTO_KERNEL, 0) && card.naddr6 == 2);
    CHECK(route6_resolve(dst, card.index, &r) == &card && r.metric == 512 && r.expires == 49);
    clear_addresses();
}

/** A permanent route takes the longest remaining deadline on cleanup only. */
static void permanent_prefix(void)
{
    prefix_address(1, 0, 0, 256, 10);
    prefix_address(2, 0, 0, 256, NETDEV_LIFETIME_FOREVER);
    prefix_address(3, 0, 0, 256, 80);
    prefix_address(4, 0, 0, 256, 12);
    CHECK(prefix_rows(256, ROUTE6_PROTO_KERNEL, 0) == 1);
    prefix_address(2, 1, IFA_F_NOPREFIXROUTE, 0, NETDEV_LIFETIME_FOREVER);
    CHECK(prefix_rows(256, ROUTE6_PROTO_KERNEL, 80) == 1);
    prefix_address(3, 1, IFA_F_NOPREFIXROUTE, 0, 5);
    CHECK(prefix_rows(256, ROUTE6_PROTO_KERNEL, 80) == 1);
    prefix_address(4, 1, 0, 256, 7);
    CHECK(prefix_rows(256, ROUTE6_PROTO_KERNEL, 7) == 1);
    prefix_address(4, 1, 0, 512, 9);
    CHECK(prefix_rows(256, ROUTE6_PROTO_KERNEL, 7) == 1 &&
          prefix_rows(512, ROUTE6_PROTO_KERNEL, 9) == 1);
    clear_addresses();
}

/** A replacement selects the lowest direct metric across shared addresses. */
static void lowest_prefix(void)
{
    prefix_address(1, 0, 0, 128, NETDEV_LIFETIME_FOREVER);
    prefix_address(2, 0, 0, 256, NETDEV_LIFETIME_FOREVER);
    prefix_address(2, 1, 0, 512, NETDEV_LIFETIME_FOREVER);
    CHECK(!prefix_rows(128, ROUTE6_PROTO_KERNEL, 0) &&
          prefix_rows(256, ROUTE6_PROTO_KERNEL, 0) == 1 &&
          prefix_rows(512, ROUTE6_PROTO_KERNEL, 0) == 1);
    prefix_address(2, 1, IFA_F_NOPREFIXROUTE, 0, NETDEV_LIFETIME_FOREVER);
    CHECK(prefix_rows(256, ROUTE6_PROTO_KERNEL, 0) == 1);
    clear_addresses();
}

/** An advertised on-link prefix and a manual address share one FIB entry,
 * which stays the router's: an advertisement of lifetime 0 removes it. */
static void advertised_prefix(void)
{
    uint8_t dst[16] = {0x20, 1};
    route6_learn(&card, dst, 64, 0, 256, 100);
    prefix_address(1, 0, 0, 256, 10);
    CHECK(prefix_rows(256, ROUTE6_PROTO_KERNEL, 10) == 1);
    route6_learn(&card, dst, 64, 0, 256, 0);
    CHECK(!prefix_rows(256, ROUTE6_PROTO_KERNEL, 0));
    route6_learn(&card, dst, 64, 0, 256, 22);
    CHECK(prefix_rows(256, ROUTE6_PROTO_KERNEL, 22) == 1);
    clear_addresses();
}

/** Submit an IPv4 address request with the given prefix metric. */
static void metric_address4(int replace, uint32_t metric)
{
    struct nl_build b = {0};
    uint16_t flags = replace ? NLM_F_REPLACE : NLM_F_EXCL;
    uint8_t *ifa = msg_start(&b, request, RTM_NEWADDR, flags, 8);
    ifa[0] = AF_INET;
    ifa[1] = 24;
    put32(ifa + 4, (uint32_t)card.index);
    msg_attr_ip(request, IFA_LOCAL, 0xc0000201u);
    msg_attr32(request, IFA_RT_PRIORITY, metric);
    CHECK(!addr_change(request, RTM_NEWADDR, flags, get32(request) - NLMSG_HDRLEN));
}

/** Distinguish omitted IPv4 attributes from zero addresses on the wire. */
static void zero_address4(void)
{
    struct nl_build b = {0};
    uint8_t *ifa = msg_start(&b, request, RTM_NEWADDR, 0, 8);
    uint32_t body;
    ifa[0] = AF_INET;
    ifa[1] = 24;
    put32(ifa + 4, (uint32_t)card.index);
    msg_attr_ip(request, IFA_ADDRESS, 0xc0000201u);
    body = get32(request) - NLMSG_HDRLEN;
    CHECK(addr_change(request, RTM_NEWADDR, 0, body) == -EINVAL);
    msg_attr_ip(request, IFA_LOCAL, 0);
    body = get32(request) - NLMSG_HDRLEN;
    CHECK(!addr_change(request, RTM_NEWADDR, 0, body) && !card.ip);
    CHECK(addr_change(request, RTM_DELADDR, 0, body) == -EADDRNOTAVAIL);
}

/** Change the address metric after replacing its route with each protocol. */
static void replaced_metric4(uint32_t old_metric, uint8_t proto)
{
    struct netdev_rt row, r = {0};
    int n, old = 0, fresh = 0;
    metric_address4(0, old_metric);
    r.dst = card.ip & card.mask;
    r.mask = card.mask;
    r.prefsrc = card.ip;
    r.proto = proto;
    r.scope = RT_SCOPE_LINK;
    r.metric = old_metric;
    CHECK(!netdev_route_change(&card, &r, 0, 1));
    metric_address4(1, 84);
    for (n = 0; netdev_route_at(n, &row); n++) {
        if (row.metric == old_metric && row.proto == proto)
            old++;
        if (row.metric == 84 && row.proto == 2)
            fresh++;
    }
    CHECK(old == (proto != 2));
    CHECK(fresh == (old_metric != 0 || proto == 2));
    netdev_route_flush(&card, 1);
    card.ip = card.mask = 0;
    k_memset(&card.addr4_first, 0, sizeof(card.addr4_first));
}

/** Expire the last extra address between copying its row and formatting
 * it. Main and local route scans must also hold the network lock. */
static void ipv4_snapshots(void)
{
    static struct nl_build b;
    struct netdev_rt row;
    const uint8_t *msg;
    uint32_t first;

    b.len = 0;
    b.cap = sizeof(b.buf);
    card.ip = 0xc0000201u;
    card.mask = 0xffffff00u;
    CHECK(netdev_addr4_room(&card, 1) == 0);
    card.naddr2 = 1;
    card.ip2[0] = 0xc6336401u;
    card.mask2[0] = card.mask;
    card.peer2[0] = 0;
    k_memset(&NETDEV_ADDR4(&card, 1), 0, sizeof(card.addr4_first));
    route_snapshot = 1;
    CHECK(netdev_route_at(1, &row) && row.dst == 0xc6336400u);
    CHECK(netdev_local_route_at(0, &row) && row.dst == card.ip);
    route_snapshot = 0;
    expire_after_snapshot = 2;
    addr_msgs(&b, &card);
    first = get32(b.buf);
    msg = b.buf + first;
    CHECK(!expire_after_snapshot && !card.ip2 && first < b.len &&
          req_ip(msg, get32(msg) - NLMSG_HDRLEN, 8, IFA_LOCAL) == 0xc6336401u);
    expire_after_snapshot = 0;
    netdev_addr_free(&card);
    card.ip = card.mask = 0;
}

/** The close of a generic socket tells the family once, under its lock. */
static void close_told(void)
{
    struct socket c;
    unsigned holds;

    k_memset(&c, 0, sizeof(c));
    CHECK(netlink_open(&c, NETLINK_GENERIC) == 0 && netlink_bind(&c, 99, 0) == 0);
    holds = family_holds;
    CHECK(!family_forgets);
    netlink_close(&c);
    CHECK(family_forgets == 1 && family_holds == holds + 1 && !family_held);
}

static int waits, waits_left;

/** Count a call's wait for memory, which ends with some while `waits_left`
 * lasts and must hold neither the network's lock, the configuration's nor a
 * family's. */
int mem_call_wait(uint64_t *since)
{
    (void)since;
    CHECK(!lock_depth && !family_held);
    CHECK((process.call_refused & CALL_KIND) == CALL_NO_FRAME);
    net_config_lock();
    net_config_unlock();
    waits++;
    return waits_left-- > 0;
}

/** Mark the call as one that found no frame. */
static void mark_refused(void)
{
    process.call_refused = CALL_NO_FRAME;
}

/** The IPv4 rules at the priorities from 5000 on. */
static int rules_added(void)
{
    struct net_rule r;
    int i, n = 0;

    for (i = 0; net_rule_at(0, AF_INET, i, &r); i++) {
        n += r.priority >= 5000u && r.priority < 32766u;
    }
    return n;
}

/** Put in `at` a request to add or delete the rule of `priority`, and return
 * its length. */
static uint32_t rule_request(uint8_t *at, int add, uint32_t priority)
{
    struct nl_build b = {0};
    uint8_t *frh;

    b.seq = priority;
    frh = msg_start(&b, at, add ? RTM_NEWRULE : RTM_DELRULE,
                    NLM_F_REQUEST | NLM_F_ACK | (add ? NLM_F_CREATE | NLM_F_EXCL : 0), 12);
    frh[0] = AF_INET;
    frh[4] = 100;
    frh[7] = 1;
    msg_attr32(at, FRA_PRIORITY, priority);
    return get32(at);
}

/** Take an acknowledgement of the request `seq` with `error` off the queue. */
static void acked(struct socket *route, uint32_t seq, int error)
{
    CHECK(take(route) == 36 && get32(received + 8) == seq &&
          (int32_t)get32(received + 16) == error);
}

/** Send the two requests that add the rules 6000 and 6001, the `fail`th
 * allocation refused, and `left` waits that end with memory. */
static int32_t two_rules(struct socket *route, long fail, int left)
{
    static uint8_t both[2 * NL_MSG_MAX];
    uint32_t len = rule_request(both, 1, 6000);

    len += rule_request(both + len, 1, 6001);
    process.call_refused = 0;
    waits = 0;
    waits_left = left;
    kheap_host_fail_in = fail;
    return netlink_send(route, both, len);
}

/** Delete the rule of `priority`, which is there. */
static void rule_gone(struct socket *route, uint32_t priority)
{
    uint32_t len = rule_request(request, 0, priority);

    CHECK(netlink_send(route, request, len) == (int32_t)len);
    acked(route, priority, 0);
}

/** Send a dump of the IPv4 rules, the `fail`th allocation refused, and count
 * its rules and its ends. */
static int32_t rules_dump(struct socket *route, long fail, int left, int *found, int *ends)
{
    struct nl_build b = {0};
    uint8_t *body = msg_start(&b, request, 34, NLM_F_REQUEST | NLM_F_DUMP, 12);
    uint32_t len = get32(request), at;
    int32_t rc;
    int n;

    body[0] = AF_INET;
    waits = *found = *ends = 0;
    waits_left = left;
    kheap_host_fail_in = fail;
    rc = netlink_send(route, request, len);
    kheap_host_fail_in = 0;
    while (netlink_pending(route) >= 0) {
        n = take(route);
        for (at = 0; at < (uint32_t)n; at += get32(received + at)) {
            *found += get16(received + at + 4) == RTM_NEWRULE;
            *ends += get16(received + at + 4) == NLMSG_DONE;
        }
    }
    return rc == (int32_t)len ? 0 : rc;
}

/** Ask that the card take the MTU `mtu` and come up. */
static void card_up(struct socket *route, uint32_t mtu, int left)
{
    struct nl_build b = {0};
    uint8_t *ifi = msg_start(&b, request, RTM_SETLINK, NLM_F_REQUEST | NLM_F_ACK, 16);

    put32(ifi + 4, (uint32_t)card.index);
    put32(ifi + 8, IFF_UP);
    put32(ifi + 12, IFF_UP);
    msg_attr32(request, IFLA_MTU, mtu);
    card.up = 0;
    waits = 0;
    waits_left = left;
    CHECK(netlink_send(route, request, get32(request)) == (int32_t)get32(request));
}

/** An interface that is to come up with no room for its address: the request
 * waits before it changes anything, and one refused after its MTU was set is
 * not run again. */
static void refused_links(struct socket *route)
{
    int had = cards;

    cards = 1;
    rooms_refused = 1;
    card_up(route, 1400, 1);
    acked(route, 0, 0);
    CHECK(waits == 1 && card.up && card.mtu == 1400);
    rooms_refused = 1;
    card_up(route, 1300, 0);
    acked(route, 0, -ENOBUFS);
    CHECK(waits == 1 && !card.up && card.mtu == 1400);
    up_refused = 1;
    card_up(route, 1300, 1);
    acked(route, 0, -ENOBUFS);
    CHECK(!waits && !up_refused && !card.up && card.mtu == 1300);
    card.up = 1;
    card.mtu = 1500;
    process.call_refused = 0;
    cards = had;
}

/** Refuse the next allocation too, and mark the call. */
static void refuse_on(void)
{
    kheap_host_fail_in = 1;
    mark_refused();
}

/** Send the `len` bytes of `request` on the generic socket, the `fail`th
 * allocation refused and `left` waits ending with memory. */
static int32_t generic_send(struct socket *generic, unsigned len, long fail, int left)
{
    int32_t rc;

    process.call_refused = 0;
    waits = 0;
    waits_left = left;
    kheap_host_fail_in = fail;
    rc = netlink_send(generic, request, len);
    CHECK(!process.call_refused && !state_of(generic)->open);
    return rc;
}

/** Make two requests in one send that echo a number and ask to be
 * acknowledged; the length of both. */
static unsigned two_echoes(void)
{
    make_request(family.id, 1, 4, 32);
    put16(request + 24, 8);
    put16(request + 26, 1);
    put32(request + 28, 0x12345678);
    k_memcpy(request + 32, request, 32);
    return 64;
}

/** Take `n` whole answers of `two_echoes`, a reply and its acknowledgement
 * each, and no more. */
static void echoed(struct socket *generic, int n)
{
    while (n--) {
        CHECK(take(generic) == 32 && get16(received + 4) == family.id);
        CHECK(take(generic) == 36 && get32(received + 16) == 0);
    }
    CHECK(netlink_pending(generic) == -1);
}

/** Generic requests refused memory at each allocation in turn: with memory
 * after a wait each is answered once and whole, and one that is done only has
 * its acknowledgement asked for again; without, the refused one alone has
 * ENOMEM in its answer, or, when that finds no memory either, nothing. */
static void refused_generic(struct socket *generic)
{
    unsigned len = two_echoes();
    long fail;
    int before, n;

    drain(generic);
    kheap_host_refusing = mark_refused;
    for (fail = 1;; fail++) {
        before = calls;
        CHECK(generic_send(generic, len, fail, 1) == (int32_t)len);
        echoed(generic, 2);
        if (kheap_host_fail_in) {
            break;
        }
        /* Each has its attributes, its reply, and two for the last message. */
        CHECK(waits == 1 && calls == before + 2 + ((fail - 1) % 4 == 1));
    }
    CHECK(fail == 9 && waits == 0);
    before = calls;
    CHECK(generic_send(generic, len, 6, 0) == (int32_t)len && calls == before + 2);
    CHECK(take(generic) == 32 && take(generic) == 36 && get32(received + 16) == 0);
    CHECK(take(generic) == 36 && (int32_t)get32(received + 16) == -ENOMEM);
    CHECK(netlink_pending(generic) == -1);
    CHECK(generic_send(generic, len, 7, 0) == -ENOMEM && waits == 1);
    echoed(generic, 1);
    kheap_host_refusing = refuse_on;
    CHECK(generic_send(generic, len, 1, 0) == -ENOMEM && netlink_pending(generic) == -1);
    kheap_host_refusing = mark_refused;
    for (fail = 1;; fail++) { /* a dump of the families, then one of a family's own */
        make_request(GENL_ID_CTRL, 3, NLM_F_DUMP, 20);
        CHECK(generic_send(generic, 20, fail, 1) == 20 && waits == !kheap_host_fail_in);
        for (n = 0; netlink_pending(generic) >= 0; n++) {
            (void)take(generic);
        }
        CHECK(n == 3 && get16(received + 4) == NLMSG_DONE);
        if (kheap_host_fail_in) {
            break;
        }
    }
    CHECK(fail == 6); /* the attributes, the buffer and three datagrams */
    completed = 0;
    make_request(family.id, 2, NLM_F_DUMP, 24);
    CHECK(generic_send(generic, 24, 4, 1) == 24 && waits == 1 && completed == 2);
    CHECK(take(generic) == 32 && get32(received + 28) == 0);
    CHECK(take(generic) == 32 && get32(received + 28) == 1);
    CHECK(take(generic) == 20 && netlink_pending(generic) == -1);
    completed = 1;
    kheap_host_fail_in = 0;
    kheap_host_refusing = 0;
}

/** A dump of a hundred rules and more that is refused memory for its second
 * datagram: it comes whole after a wait, or not at all. */
static void refused_dump(struct socket *route)
{
    int all, found, ends;
    uint32_t p;

    for (p = 6100; p < 6200; p++) {
        uint32_t len = rule_request(request, 1, p);

        CHECK(netlink_send(route, request, len) == (int32_t)len);
        acked(route, p, 0);
    }
    CHECK(rules_dump(route, 0, 0, &all, &ends) == 0 && all >= 111 && ends == 1);
    CHECK(rules_dump(route, 3, 1, &found, &ends) == 0 && found == all && ends == 1 && waits == 1);
    CHECK(rules_dump(route, 3, 0, &found, &ends) == -ENOMEM && !found && !ends);
    CHECK(waits == 1 && !process.call_refused);
    for (p = 6100; p < 6200; p++) {
        rule_gone(route, p);
    }
}

/** Requests that are refused memory at each allocation in turn. With memory
 * after a wait each is carried out once, the one refused alone running again,
 * and answered once; without, the refused addition has ENOBUFS, and an answer
 * for which there is no memory ends the send with ENOMEM, unmarked, since the
 * dispatcher would run it from its start. */
static void refused_requests(struct socket *route, struct socket *generic)
{
    uint32_t p;
    long fail;
    int32_t rc;

    drain(route);
    for (p = 5000; p < 5011; p++) { /* with the first five, all the static room */
        uint32_t len = rule_request(request, 1, p);

        CHECK(netlink_send(route, request, len) == (int32_t)len);
        acked(route, p, 0);
    }
    kheap_host_refusing = mark_refused;
    CHECK(two_rules(route, 1, 1) == -ENOMEM && process.call_refused && !waits);
    CHECK(rules_added() == 11 && netlink_pending(route) == -1);
    for (fail = 2;; fail++) {
        rc = two_rules(route, fail, 1);
        if (kheap_host_fail_in) {
            break;
        }
        CHECK(rc > 0 && waits == 1 && rules_added() == 13);
        acked(route, 6000, 0);
        acked(route, 6001, 0);
        rule_gone(route, 6000);
        rule_gone(route, 6001);
    }
    CHECK(fail == 5 && waits == 0); /* the larger array and two answers */
    kheap_host_fail_in = 0;
    drain(route);
    rule_gone(route, 6000);
    rule_gone(route, 6001);
    CHECK(two_rules(route, 2, 0) > 0 && waits == 1 && rules_added() == 12);
    acked(route, 6000, -ENOBUFS);
    acked(route, 6001, 0);
    rule_gone(route, 6001);
    CHECK(two_rules(route, 3, 0) == -ENOMEM && waits == 1 && !process.call_refused);
    CHECK(rules_added() == 12 && netlink_pending(route) == -1);
    rule_gone(route, 6000);
    refused_dump(route);
    for (p = 5000; p < 5011; p++) {
        rule_gone(route, p);
    }
    CHECK(rules_added() == 0 && netlink_pending(route) == -1);
    kheap_host_refusing = 0;
    refused_generic(generic);
    refused_links(route);
}

#define LATE_GROUP 20 /* a group nothing in the model sends to */

/** Send the notice `n`, 100 bytes, to the group of `late_notices`. */
static int notice(unsigned n)
{
    static uint8_t msg[100];

    put32(msg, sizeof(msg));
    put32(msg + 8, n);
    return group_send(NETLINK_ROUTE, LATE_GROUP, msg, sizeof(msg));
}

/** Check that `sock` has the notices from `first` to `last` and no more. */
static void heard(struct socket *sock, unsigned first, unsigned last)
{
    for (; first <= last; first++) {
        CHECK(take(sock) == 100 && get32(received + 8) == first);
    }
    CHECK(netlink_pending(sock) == -1);
}

/** Refuse every allocation from the `fail`th on, or none for 0. */
static void short_from(long fail)
{
    kheap_host_refusing = fail ? refuse_on : 0;
    kheap_host_fail_in = fail;
}

/** Run the timer of the late notices after `ms`. */
static void late_after(unsigned ms)
{
    kernel_ticks += MS_TO_TICKS(ms);
    (void)svc_timers_pass();
}

/** A uevent sent while the room of late notices is full: nothing is sent when
 * its sender can wait, and it comes after those kept once there is room. */
static void late_uevent(struct socket *monitor)
{
    static const uint8_t event[200] = "add@/devices/model";

    CHECK(netlink_uevent(event, sizeof(event), 1) == -EAGAIN && !monitor->so_error);
    short_from(0);
    late_after(20);
    CHECK(netlink_uevent(event, sizeof(event), 1) == 0);
    CHECK(take(monitor) == (int)sizeof(event) && received[0] == event[0]);
    short_from(1);
    CHECK(netlink_uevent(event, sizeof(event), 1) == 0 && netlink_pending(monitor) == -1);
    short_from(0);
    late_after(20);
    CHECK(take(monitor) == (int)sizeof(event) && netlink_pending(monitor) == -1 && !late_used);
}

/** Two listeners of a group, for which memory is short: what one has not got
 * it gets later, in order, however long there is none, and it is told ENOBUFS
 * when the room of late notices is full, or at once at its own bound. */
static void late_notices(void)
{
    struct socket one, two, monitor;
    unsigned n, kept;

    k_memset(&one, 0, sizeof(one));
    k_memset(&two, 0, sizeof(two));
    CHECK(netlink_open(&one, NETLINK_ROUTE) == 0 && netlink_open(&two, NETLINK_ROUTE) == 0);
    CHECK(netlink_bind(&one, 0, GROUP_BIT(LATE_GROUP)) == 0);
    CHECK(netlink_bind(&two, 0, GROUP_BIT(LATE_GROUP)) == 0);
    CHECK(notice(1) == 0 && !late_used);
    short_from(2); /* the socket made last is asked for first */
    CHECK(notice(2) == 0 && late_used);
    short_from(0);
    CHECK(notice(3) == 0);
    heard(&two, 1, 3);
    CHECK(netlink_pending(&one) == 100 && one.rq.count == 1);
    short_from(1);
    late_after(20);
    CHECK(one.rq.count == 1 && svc_timer_left(&late_timer) == MS_TO_TICKS(20));
    short_from(2);
    late_after(20); /* one of the two */
    CHECK(one.rq.count == 2 && late_used);
    short_from(0);
    late_after(20);
    heard(&one, 1, 3);
    CHECK(!late_used && svc_timer_left(&late_timer) == -1 && !one.so_error && !two.so_error);
    short_from(1);
    CHECK(notice(4) == 0);
    late_after(4000);
    late_after(60000);
    CHECK(!one.so_error && !two.so_error && late_used);
    short_from(0);
    late_after(20);
    heard(&one, 4, 4);
    heard(&two, 4, 4);
    CHECK(!one.so_error && !two.so_error && !late_used && svc_timer_left(&late_timer) == -1);
    k_memset(&monitor, 0, sizeof(monitor));
    CHECK(netlink_open(&monitor, NETLINK_KOBJECT_UEVENT) == 0);
    CHECK(netlink_bind(&monitor, 0, 1) == 0);
    short_from(1);
    for (n = 5; notice(n) == 0; n++) {
    }
    kept = LATE_BYTES / late_size(100);
    CHECK(n == 5 + kept && one.so_error == ENOBUFS && two.so_error == ENOBUFS);
    netlink_close(&two); /* one that is owed some */
    late_uevent(&monitor);
    netlink_close(&monitor);
    heard(&one, 5, n - 1);
    CHECK(!late_used);
    one.so_error = 0;
    one.sockflags |= SOCK_F_RCVBUF;
    one.rcvbuf = 150;
    CHECK(notice(1) == 0 && notice(2) == -ENOBUFS && one.so_error == ENOBUFS && !late_used);
    heard(&one, 1, 1);
    one.sockflags = 0;
    one.so_error = 0;
    k_memset(request, 0, 100);
    put32(request + 8, 7);
    short_from(1); /* an event for one port */
    CHECK(netlink_proto_unicast(NETLINK_ROUTE, state_of(&one)->pid, request, 100) == 0);
    CHECK(netlink_proto_unicast(NETLINK_ROUTE, 0, request, 100) == -ECONNREFUSED);
    CHECK(late_used && netlink_pending(&one) == -1);
    short_from(0);
    CHECK(notice(8) == 0);
    late_after(20);
    heard(&one, 7, 8);
    CHECK(!late_used && !one.so_error);
    netlink_close(&one);
}

/** A send to two monitors of uevents gives both the datagram or, when the
 * second copy finds no memory, neither, and is marked to run again. */
static void uevent_copies(void)
{
    static const uint8_t event[] = "add@/devices/model";
    struct nl_dest to = {0, 2, 1, {7, 8, 9}};
    struct socket from, one, two;
    int32_t cred[3];

    k_memset(&from, 0, sizeof(from));
    k_memset(&one, 0, sizeof(one));
    k_memset(&two, 0, sizeof(two));
    CHECK(netlink_open(&from, NETLINK_KOBJECT_UEVENT) == 0);
    CHECK(netlink_open(&one, NETLINK_KOBJECT_UEVENT) == 0 && netlink_bind(&one, 0, 2) == 0);
    CHECK(netlink_open(&two, NETLINK_KOBJECT_UEVENT) == 0 && netlink_bind(&two, 0, 2) == 0);
    CHECK(netlink_bind(&from, 0, 0) == 0);
    process.call_refused = 0;
    short_from(2);
    CHECK(netlink_send_to(&from, event, sizeof(event), &to) == -ENOMEM && process.call_refused);
    short_from(0);
    CHECK(netlink_pending(&one) == -1 && netlink_pending(&two) == -1);
    CHECK(netlink_send_to(&from, event, sizeof(event), &to) == (int32_t)sizeof(event));
    CHECK(take(&one) == (int)sizeof(event) && received[0] == event[0]);
    CHECK(netlink_last_sender(&one, cred) == state_of(&from)->pid && cred[2] == 9);
    CHECK(take(&two) == (int)sizeof(event) && netlink_last_group(&two) == 2);
    CHECK(!one.so_error && !two.so_error);
    process.call_refused = 0;
    netlink_close(&from);
    netlink_close(&one);
    netlink_close(&two);
}

/** Register a family and run every row, releasing all sockets and storage. */
int main(void)
{
    struct socket a, b, route, watch;
    struct genl_family duplicate;
    char names[40][8];
    unsigned i, old_id;

    process.tgid = 77;
    card.index = 1;
    card.up = 1;
    card.mtu = 1500;
    k_memcpy(card.name, "eth0", 5);
    k_memset(&a, 0, sizeof(a));
    k_memset(&b, 0, sizeof(b));
    k_memset(&route, 0, sizeof(route));
    k_memset(&watch, 0, sizeof(watch));
    for (i = 0; i < 40; ++i) {
        names[i][0] = 'g';
        names[i][1] = (char)('0' + i / 10);
        names[i][2] = (char)('0' + i % 10);
        names[i][3] = 0;
        groups[i].name = names[i];
    }
    CHECK(genl_register_family(&family) == 0 && family.id >= 0x13);
    duplicate = family;
    duplicate.id = 0;
    CHECK(genl_register_family(&duplicate) == -EEXIST && duplicate.id == 0);
    CHECK(netlink_open(&a, NETLINK_GENERIC) == 0 && netlink_open(&b, NETLINK_GENERIC) == 0);
    CHECK(netlink_open(&route, NETLINK_ROUTE) == 0 && netlink_open(&watch, NETLINK_ROUTE) == 0);
    CHECK(netlink_bind(&a, 77, 0) == 0 && netlink_bind(&route, 77, 0) == 0);
    CHECK(netlink_bind(&b, 77, 0) == -EADDRINUSE);
    zero_address4();
    ipv4_snapshots();
    replaced_metric4(42, 2);
    replaced_metric4(42, 99);
    replaced_metric4(0, 2);
    replaced_metric4(0, 99);
    peer_address();
    replace_address_prefix();
    shared_deadline();
    permanent_prefix();
    lowest_prefix();
    advertised_prefix();
    requests(&a);
    multicast(&a, &b);
    ctrl_notify(&a);
    link_policy_test(&route, &watch);
    drain(&watch);
    link_gone_test(&watch);
    watch_stops_test(&watch);
    stats_test(&route);
    refused_requests(&route, &a);
    late_notices();
    uevent_copies();
    close_told();
    old_id = family.id;
    genl_unregister_family(&family);
    CHECK(!family.id && !groups[39].id);
    make_request(old_id, 1, 0, 24);
    CHECK(netlink_send(&a, request, 24) == 24);
    CHECK(take(&a) > 36 && (int32_t)get32(received + 16) == -ENOENT);
    CHECK(netlink_setsockopt(&a, 1, 40, 4) == -EINVAL);
    genl_unregister_family(&family);
    netlink_close(&a);
    netlink_close(&b);
    netlink_close(&route);
    netlink_close(&watch);
    CHECK(!states && !lock_depth && completed == 1);
    printf("genetlink-test: result: %s\n", failures ? "failed" : "passed");
    return failures != 0;
}
