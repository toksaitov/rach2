/* handed.c: the init of a guest that counts the datagrams that are lost where
 * they are delivered, on a kernel made with handed.patch, which with
 * handed.refuse on its line refuses each request for more than 256 bytes that
 * the delivery of a datagram or a frame makes:
 *
 *   lo      UDP between two sockets of the machine, on IPv4 and IPv6
 *   bridge  between two network namespaces that a bridge joins by veths, and
 *           from one of them to the machine
 *   first   between the namespaces when the sender forgot the station address of
 *           the other, so that each datagram waits for it, on IPv4 and IPv6
 *   route   between two namespaces that the machine routes between
 *   tapout  from a namespace by the bridge to a TAP, whose frames are read
 *   tapin   frames written to that TAP, for the machine and for a namespace
 *   tun     datagrams written to a TUN, for the machine
 *
 * It prints what each lost and how many bytes were wrong, and turns the guest
 * off. The calls of netlink are those of tests/musl/bridgemusl.c. */
#define main bridge_main
#include "../../../tests/musl/bridgemusl.c"
#undef main

#include <linux/if_tun.h>
#include <poll.h>
#include <sys/mount.h>
#include <sys/reboot.h>

#define ROUNDS 20

static const unsigned char mac_tap[6] = {2, 0x92, 0, 0, 0, 0x51};
static unsigned char data[65536], got[65536];

/* The neighbour that `rounds` has its interface forget before each send, by the
 * netlink socket `nl`; none while that is 0. */
static struct {
    int nl, index;
    unsigned char family, addr[16];
} forgotten;

/** Forget the neighbour `forgotten` names, if any. */
static void forget(void)
{
    unsigned char ndm[12] = {0};
    struct req r;

    if (forgotten.nl) {
        ndm[0] = forgotten.family;
        memcpy(ndm + 4, &forgotten.index, 4);
        req_start(&r, 29 /* RTM_DELNEIGH */, 0, ndm, sizeof(ndm));
        req_attr(&r, 1 /* NDA_DST */, forgotten.addr, forgotten.family == AF_INET ? 4 : 16);
        req_ask(forgotten.nl, &r);
    }
}

/** A datagram socket of the namespace `ns` bound to `ip`:`port`. */
static int bound(int ns, const char *ip, int port)
{
    int s = udp_bound(ns, ip, port), room = 1 << 20;

    setsockopt(s, SOL_SOCKET, SO_RCVBUF, &room, sizeof(room));
    if (s < 0) {
        printf("HANDED no socket %s: %s\n", ip, strerror(errno));
    }
    return s;
}

/** Wait for a datagram on `s`, at most 100 ms, and judge its `len` bytes of
 * round `r`: 0, 1 for none, 2 for wrong bytes. */
static int judged(int s, int len, int r)
{
    struct pollfd p = {s, POLLIN, 0};
    int i, n;

    if (poll(&p, 1, 100) <= 0) {
        return 1;
    }
    n = (int)recv(s, got, sizeof(got), MSG_DONTWAIT);
    if (n < 0) {
        return 1;
    }
    for (i = 0; i < n && got[i] == (unsigned char)(i * 7 + r); i++) {
    }
    return i == len && n == len ? 0 : 2;
}

/** Send rounds of `len` bytes from `from` to `to` at the address of `a`, and
 * print what was lost. */
static void rounds(const char *what, int from, int to, const void *a, unsigned alen, int len)
{
    int r, i, j, lost = 0, wrong = 0, failed = 0;

    for (r = 0; r < ROUNDS; r++) {
        for (i = 0; i < len; i++) {
            data[i] = (unsigned char)(i * 7 + r);
        }
        forget();
        if (sendto(from, data, (size_t)len, 0, a, alen) != len) {
            failed++;
            continue;
        }
        j = judged(to, len, r);
        lost += j == 1;
        wrong += j == 2;
    }
    printf("HANDED %s %d bytes: %d of %d lost, %d wrong, %d sends failed\n", what, len, lost,
           ROUNDS, wrong, failed);
}

/** `rounds` on IPv4 to `ip`:`port`. */
static void rounds4(const char *what, int from, int to, const char *ip, int port, int len)
{
    struct sockaddr_in a = {0};

    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)port);
    inet_pton(AF_INET, ip, &a.sin_addr);
    rounds(what, from, to, &a, sizeof(a), len);
}

/** The pair of `host` in the first namespace and `name` in `ns`, up, with
 * `name`'s address `ip`. */
static void pair(const char *host, const unsigned char *hmac, const char *name,
                 const unsigned char *mac, int ns, int nl, const char *ip)
{
    struct end h = {host, 0, hmac, -1}, p = {name, 0, mac, ns};

    if (veth_add(nl_first, &h, &p) != 0 || link_up(nl_first, host) != 0 || link_up(nl, name) != 0 ||
        addr_add(nl, name, ip) != 0) {
        printf("HANDED no pair %s: %s\n", host, strerror(errno));
    }
}

/** A datagram socket of IPv6 of the namespace `ns`, bound to `text`:`port`, an
 * address that `name` there is given by `nl`. */
static int bound6(int ns, int nl, const char *name, const char *text, int port,
                  struct sockaddr_in6 *a)
{
    unsigned char ifa[8] = {AF_INET6, 64, 2 /* IFA_F_NODAD */};
    int s, room = 1 << 20, index = link_index(nl, name);
    struct req r;

    memset(a, 0, sizeof(*a));
    a->sin6_family = AF_INET6;
    a->sin6_port = htons((unsigned short)port);
    inet_pton(AF_INET6, text, &a->sin6_addr);
    memcpy(ifa + 4, &index, 4);
    req_start(&r, RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL, ifa, sizeof(ifa));
    req_attr(&r, IFA_ADDRESS, &a->sin6_addr, 16);
    if (req_ask(nl, &r) != 0) {
        printf("HANDED no address %s: %s\n", text, strerror(errno));
    }
    enter(ns);
    s = socket(AF_INET6, SOCK_DGRAM, 0);
    if (bind(s, (struct sockaddr *)a, sizeof(*a)) != 0) {
        printf("HANDED no socket %s: %s\n", text, strerror(errno));
    }
    enter(first);
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, &room, sizeof(room));
    return s;
}

/** A default route of `nl`'s namespace by `gw`. */
static void route_by(int nl, const char *gw)
{
    unsigned char rtm[12] = {AF_INET, 0, 0, 0, 254, 3, 0, 1}, a[4];
    struct req r;

    inet_pton(AF_INET, gw, a);
    req_start(&r, 24 /* RTM_NEWROUTE */, NLM_F_CREATE | NLM_F_EXCL, rtm, sizeof(rtm));
    req_attr(&r, 5 /* RTA_GATEWAY */, a, 4);
    if (req_ask(nl, &r) != 0) {
        printf("HANDED no route by %s: %s\n", gw, strerror(errno));
    }
}

/** The checksum of `len` bytes at `p`. */
static unsigned short sum(const unsigned char *p, int len)
{
    unsigned s = 0;
    int i;

    for (i = 0; i < len; i += 2) {
        s += (unsigned)p[i] << 8 | p[i + 1];
    }
    while (s >> 16) {
        s = (s & 0xffff) + (s >> 16);
    }
    return (unsigned short)~s;
}

/** An IPv4 datagram of UDP with `len` bytes of round `r`, at `p`. */
static int datagram(unsigned char *p, const char *src, const char *dst, int port, int len, int r)
{
    unsigned short c;
    int i;

    memset(p, 0, 28);
    p[0] = 0x45;
    p[2] = (unsigned char)((len + 28) >> 8);
    p[3] = (unsigned char)(len + 28);
    p[8] = 64;
    p[9] = 17;
    inet_pton(AF_INET, src, p + 12);
    inet_pton(AF_INET, dst, p + 16);
    c = sum(p, 20);
    p[10] = (unsigned char)(c >> 8);
    p[11] = (unsigned char)c;
    p[20] = 9;
    p[22] = (unsigned char)(port >> 8);
    p[23] = (unsigned char)port;
    p[24] = (unsigned char)((len + 8) >> 8);
    p[25] = (unsigned char)(len + 8);
    for (i = 0; i < len; i++) {
        p[28 + i] = (unsigned char)(i * 7 + r);
    }
    return len + 28;
}

/** An interface of /dev/net/tun of `flags`. */
static int tuntap(const char *name, int flags)
{
    struct ifreq ifr = {0};
    int fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK);

    strcpy(ifr.ifr_name, name);
    ifr.ifr_flags = (short)(flags | IFF_NO_PI);
    if (fd < 0 || ioctl(fd, TUNSETIFF, &ifr) != 0 || link_up(nl_first, name) != 0) {
        printf("HANDED no %s: %s\n", name, strerror(errno));
    }
    return fd;
}

/** Write rounds of datagrams of `len` bytes to `fd`, behind an Ethernet header
 * to `mac` unless that is NULL, and count what `to` is given. */
static void written(const char *what, int fd, const unsigned char *mac, const char *src,
                    const char *dst, int to, int port, int len)
{
    int r, j, n, lost = 0, wrong = 0, failed = 0, at = mac ? 14 : 0;

    for (r = 0; r < ROUNDS; r++) {
        if (mac) {
            memcpy(data, mac, 6);
            memcpy(data + 6, mac_tap, 6);
            data[12] = 8;
            data[13] = 0;
        }
        n = at + datagram(data + at, src, dst, port, len, r);
        if (write(fd, data, (size_t)n) != n) {
            failed++;
            continue;
        }
        j = judged(to, len, r);
        lost += j == 1;
        wrong += j == 2;
    }
    printf("HANDED %s %d bytes: %d of %d lost, %d wrong, %d writes failed\n", what, len, lost,
           ROUNDS, wrong, failed);
}

/** Send datagrams from `from` to a neighbour behind the TAP `fd` and count the
 * frames it gives. */
static void read_out(int from, int fd, const char *ip, int len)
{
    struct pollfd p = {fd, POLLIN, 0};
    struct sockaddr_in a = {0};
    int r, n, came, lost = 0;

    a.sin_family = AF_INET;
    a.sin_port = htons(99);
    inet_pton(AF_INET, ip, &a.sin_addr);
    while (read(fd, got, sizeof(got)) > 0) {
    }
    for (r = 0; r < ROUNDS; r++) {
        sendto(from, data, (size_t)len, 0, (struct sockaddr *)&a, sizeof(a));
        for (came = 0; !came && poll(&p, 1, 100) > 0;) {
            n = (int)read(fd, got, sizeof(got));
            came = n == len + 42 && got[12] == 8 && got[13] == 0;
        }
        lost += !came;
    }
    printf("HANDED tapout %d bytes: %d of %d lost\n", len, lost, ROUNDS);
}

int main(void)
{
    static const int sizes[] = {100, 1400, 24000, 65507};
    struct sockaddr_in6 six = {0};
    unsigned char arp[28] = {0, 1, 8, 0, 6, 4, 0, 2}, frame[42];
    int i, a, b, c, h, s, t, tap, tun, room = 1 << 20;

    mount("proc", "/proc", "proc", 0, 0);
    first = open("/proc/self/ns/net", O_RDONLY);
    nl_first = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    make_ns(&c1, &nl_c1);
    make_ns(&c2, &nl_c2);
    link_up(nl_first, "lo");
    s = open("/proc/sys/net/ipv4/ip_forward", O_WRONLY);
    write(s, "1", 1);
    close(s);

    a = bound(first, "127.0.0.1", 91);
    b = bound(first, "127.0.0.1", 92);
    for (i = 0; i < 4; i++) {
        rounds4("lo", a, b, "127.0.0.1", 92, sizes[i]);
    }
    six.sin6_family = AF_INET6;
    six.sin6_port = htons(93);
    six.sin6_addr.s6_addr[15] = 1;
    s = socket(AF_INET6, SOCK_DGRAM, 0);
    bind(s, (struct sockaddr *)&six, sizeof(six));
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, &room, sizeof(room));
    rounds("lo of IPv6", s, s, &six, sizeof(six), 24000);
    rounds("lo of IPv6, in fragments,", s, s, &six, sizeof(six), 65527);

    bridge_add(nl_first, "br0", 0);
    link_up(nl_first, "br0");
    pair("bh1", mac_h1, "bc1", mac_c1, c1, nl_c1, "10.92.0.2");
    pair("bh2", mac_h2, "bc2", mac_c2, c2, nl_c2, "10.92.0.3");
    link_master(nl_first, "bh1", link_index(nl_first, "br0"));
    link_master(nl_first, "bh2", link_index(nl_first, "br0"));
    addr_add(nl_first, "br0", "10.92.0.1");
    a = bound(c1, "10.92.0.2", 91);
    b = bound(c2, "10.92.0.3", 92);
    h = bound(first, "10.92.0.1", 92);
    for (i = 0; i < 4; i++) {
        rounds4("bridge", a, b, "10.92.0.3", 92, sizes[i]);
        rounds4("bridge to the machine", a, h, "10.92.0.1", 92, sizes[i]);
    }

    forgotten.nl = nl_c1;
    forgotten.index = link_index(nl_c1, "bc1");
    forgotten.family = AF_INET;
    inet_pton(AF_INET, "10.92.0.3", forgotten.addr);
    for (i = 0; i < 4; i++) {
        rounds4("first", a, b, "10.92.0.3", 92, sizes[i]);
    }
    s = bound6(c1, nl_c1, "bc1", "fd92::2", 93, &six);
    t = bound6(c2, nl_c2, "bc2", "fd92::3", 93, &six);
    forgotten.nl = 0;
    rounds("bridge of IPv6", s, t, &six, sizeof(six), 1400);
    rounds("bridge of IPv6", s, t, &six, sizeof(six), 24000);
    forgotten.nl = nl_c1;
    forgotten.family = AF_INET6;
    memcpy(forgotten.addr, &six.sin6_addr, 16);
    rounds("first of IPv6", s, t, &six, sizeof(six), 1400);
    rounds("first of IPv6", s, t, &six, sizeof(six), 24000);
    forgotten.nl = 0;

    pair("rh1", mac_h3, "rc1", mac_c3, c1, nl_c1, "10.93.1.2");
    addr_add(nl_first, "rh1", "10.93.1.1");
    pair("rh2", mac_br, "rc2", mac_c3, c2, nl_c2, "10.93.2.2");
    addr_add(nl_first, "rh2", "10.93.2.1");
    route_by(nl_c1, "10.93.1.1");
    route_by(nl_c2, "10.93.2.1");
    c = bound(c1, "10.93.1.2", 94);
    t = bound(c2, "10.93.2.2", 94);
    for (i = 0; i < 4; i++) {
        rounds4("route", c, t, "10.93.2.2", 94, sizes[i]);
    }

    tap = tuntap("tap0", IFF_TAP);
    link_master(nl_first, "tap0", link_index(nl_first, "br0"));
    /* an ARP reply that gives C1 the address of 10.92.0.9 behind the TAP */
    memcpy(frame, mac_c1, 6);
    memcpy(frame + 6, mac_tap, 6);
    frame[12] = 8;
    frame[13] = 6;
    memcpy(arp + 8, mac_tap, 6);
    inet_pton(AF_INET, "10.92.0.9", arp + 14);
    memcpy(arp + 18, mac_c1, 6);
    inet_pton(AF_INET, "10.92.0.2", arp + 24);
    memcpy(frame + 14, arp, 28);
    udp_send(a, "10.92.0.9", 99, 1);
    write(tap, frame, 42);
    read_out(a, tap, "10.92.0.9", 100);
    read_out(a, tap, "10.92.0.9", 1400);
    {
        struct link br;

        link_get(nl_first, "br0", &br);
        written("tapin to the machine", tap, br.mac, "10.92.0.9", "10.92.0.1", h, 92, 100);
        written("tapin to the machine", tap, br.mac, "10.92.0.9", "10.92.0.1", h, 92, 1400);
    }
    written("tapin to a namespace", tap, mac_c2, "10.92.0.9", "10.92.0.3", b, 92, 100);
    written("tapin to a namespace", tap, mac_c2, "10.92.0.9", "10.92.0.3", b, 92, 1400);

    tun = tuntap("tun0", IFF_TUN);
    addr_add(nl_first, "tun0", "10.94.0.1");
    s = bound(first, "10.94.0.1", 95);
    written("tun to the machine", tun, NULL, "10.94.0.9", "10.94.0.1", s, 95, 100);
    written("tun to the machine", tun, NULL, "10.94.0.9", "10.94.0.1", s, 95, 1400);
    printf("HANDED end\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
