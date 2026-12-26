/* netonce.c: the network's calls that ask for small records, each a few times
 * over, for a kernel that refuses each request for memory once (loop a's trial
 * kernel of #7242, whose own log says what the call then returned). It says by
 * itself what a call that succeeded has lost: an interface's IPv6 address, the
 * address's route, or a datagram to this machine. eth0 is a card. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/route.h>
#include <netinet/in.h>
#include <netpacket/packet.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define TIMES 24

struct in6_ifreq6 {
    struct in6_addr addr;
    unsigned prefixlen;
    int ifindex;
};

static int inet, inet6;
static int failed, index0;

static void check(const char *what, int rc)
{
    if (rc < 0) {
        printf("NETONCE %s: %s\n", what, strerror(errno));
        failed++;
    }
}

/* How many lines of the file at `path` name eth0 and hold `word`. */
static int lines(const char *path, const char *word)
{
    char line[256];
    FILE *f = fopen(path, "re");
    int n = 0;

    while (f && fgets(line, sizeof(line), f)) {
        n += strstr(line, "eth0") && strstr(line, word);
    }
    if (f) {
        fclose(f);
    }
    return n;
}

static void conf(const char *name, const char *value)
{
    char path[96];
    int fd;

    snprintf(path, sizeof(path), "/proc/sys/net/ipv6/conf/eth0/%s", name);
    fd = open(path, O_WRONLY);
    check(name, fd < 0 ? -1 : (int)write(fd, value, strlen(value)));
    close(fd);
}

static void up(int on)
{
    struct ifreq r;

    memset(&r, 0, sizeof(r));
    strcpy(r.ifr_name, "eth0");
    check("SIOCGIFFLAGS", ioctl(inet, SIOCGIFFLAGS, &r));
    r.ifr_flags = (short)(on ? r.ifr_flags | IFF_UP : r.ifr_flags & ~IFF_UP);
    check(on ? "SIOCSIFFLAGS up" : "SIOCSIFFLAGS down", ioctl(inet, SIOCSIFFLAGS, &r));
}

/* What eth0 must have once it is up or has IPv6 again. */
static void whole(const char *after)
{
    if (lines("/proc/net/if_inet6", "fe80") != 1) {
        printf("NETONCE after %s eth0 has no address\n", after);
        failed++;
    }
}

static void sockets(int k)
{
    struct sockaddr_in a = { AF_INET }, b = { AF_INET };
    struct sockaddr_ll link = { AF_PACKET };
    struct ipv6_mreq group;
    static char block[40000];
    socklen_t n = sizeof(a);
    int s, c, r;
    struct pollfd p;

    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    s = socket(AF_INET, SOCK_STREAM, 0);
    check("listen", listen(s, 4));
    check("getsockname", getsockname(s, (struct sockaddr *)&a, &n));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    c = socket(AF_INET, SOCK_STREAM, 0);
    check("connect", connect(c, (struct sockaddr *)&a, sizeof(a)));
    close(c);
    close(s);

    s = socket(AF_INET, SOCK_RAW, 253);
    check("raw socket", s);
    close(s);
    s = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);
    check("ping socket", s);
    close(s);
    s = socket(AF_INET6, SOCK_RAW, 253);
    check("raw socket on IPv6", s);
    close(s);
    s = socket(AF_PACKET, SOCK_DGRAM, htons(ETH_P_ARP));
    link.sll_ifindex = index0;
    link.sll_protocol = htons(ETH_P_ARP);
    check("packet bind", bind(s, (struct sockaddr *)&link, sizeof(link)));
    close(s);

    r = socket(AF_INET, SOCK_DGRAM, 0);
    b.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    check("bind to port 0", bind(r, (struct sockaddr *)&b, sizeof(b)));
    n = sizeof(b);
    getsockname(r, (struct sockaddr *)&b, &n);
    for (c = 0; c < 3; c++) {
        size_t len = c == 0 ? 100 : c == 1 ? 3000 : sizeof(block);

        s = socket(AF_INET, SOCK_DGRAM, 0);
        check("sendto", (int)sendto(s, block, len, 0, (struct sockaddr *)&b, sizeof(b)));
        p.fd = r;
        p.events = POLLIN;
        if (poll(&p, 1, 300) != 1 || recv(r, block, sizeof(block), 0) != (ssize_t)len) {
            printf("NETONCE a datagram of %d bytes is lost\n", (int)len);
        }
        close(s);
    }
    s = socket(AF_INET, SOCK_DGRAM, 0);
    check("connect of UDP", connect(s, (struct sockaddr *)&b, sizeof(b)));
    close(s);
    close(r);
    /* to a neighbour that has not answered, whole and in fragments */
    b.sin_addr.s_addr = htonl(0x0A000200u + 100u + (unsigned)k);
    s = socket(AF_INET, SOCK_DGRAM, 0);
    check("sendto a neighbour", (int)sendto(s, block, 100, 0, (struct sockaddr *)&b, sizeof(b)));
    check("sendto a neighbour in fragments",
          (int)sendto(s, block, 5000, 0, (struct sockaddr *)&b, sizeof(b)));
    close(s);
    s = socket(AF_INET6, SOCK_DGRAM, 0);
    memset(&group, 0, sizeof(group));
    group.ipv6mr_multiaddr.s6_addr[0] = 0xff;
    group.ipv6mr_multiaddr.s6_addr[1] = 0x05;
    group.ipv6mr_interface = (unsigned)index0;
    for (c = 0; c < 8; c++) {
        group.ipv6mr_multiaddr.s6_addr[15] = (unsigned char)(c + 1);
        check("group join", setsockopt(s, IPPROTO_IPV6, IPV6_JOIN_GROUP, &group, sizeof(group)));
    }
    close(s);
}

/* Datagrams on IPv6: to a neighbour that has not answered and to ::1. */
static void six(int k)
{
    struct sockaddr_in6 a6 = { AF_INET6 };
    static char block[5000];
    int s;

    a6.sin6_port = htons(9);
    a6.sin6_scope_id = (unsigned)index0;
    a6.sin6_addr.s6_addr[0] = 0xfe;
    a6.sin6_addr.s6_addr[1] = 0x80;
    a6.sin6_addr.s6_addr[15] = (unsigned char)(k + 1);
    s = socket(AF_INET6, SOCK_DGRAM, 0);
    check("sendto a neighbour on IPv6",
          (int)sendto(s, block, 100, 0, (struct sockaddr *)&a6, sizeof(a6)));
    check("sendto a neighbour on IPv6 in fragments",
          (int)sendto(s, block, 5000, 0, (struct sockaddr *)&a6, sizeof(a6)));
    a6.sin6_scope_id = 0;
    a6.sin6_addr = in6addr_loopback;
    check("sendto on IPv6", (int)sendto(s, block, 5000, 0, (struct sockaddr *)&a6, sizeof(a6)));
    close(s);
}

static void routes(void)
{
    struct rtentry rt;
    struct in6_ifreq6 r6;
    struct sockaddr_in *sin;
    int i, op, bad = 0;

    for (op = 0; op < 2; op++) {
        for (i = 0; i < 100; i++) {
            memset(&rt, 0, sizeof(rt));
            sin = (struct sockaddr_in *)&rt.rt_dst;
            sin->sin_family = AF_INET;
            sin->sin_addr.s_addr = htonl(0xC0A80000u + ((unsigned)i << 8));
            sin = (struct sockaddr_in *)&rt.rt_genmask;
            sin->sin_family = AF_INET;
            sin->sin_addr.s_addr = htonl(0xFFFFFF00u);
            ((struct sockaddr_in *)&rt.rt_gateway)->sin_family = AF_INET;
            rt.rt_dev = "eth0";
            rt.rt_flags = RTF_UP;
            check(op ? "SIOCDELRT" : "SIOCADDRT", ioctl(inet, op ? SIOCDELRT : SIOCADDRT, &rt));
        }
    }
    for (op = 0; op < 2; op++) {
        for (i = 0; i < 100; i++) {
            memset(&r6, 0, sizeof(r6));
            r6.addr.s6_addr[0] = 0xfd;
            r6.addr.s6_addr[7] = (unsigned char)(i + 1);
            r6.addr.s6_addr[15] = 1;
            r6.prefixlen = 64;
            r6.ifindex = index0;
            check(op ? "SIOCDIFADDR on IPv6" : "SIOCSIFADDR on IPv6",
                  ioctl(inet6, op ? SIOCDIFADDR : SIOCSIFADDR, &r6));
            if (!op && !bad && lines("/proc/net/ipv6_route", "fd000000000000") < i + 1) {
                printf("NETONCE address %d of eth0 has no route\n", i + 1);
                failed++;
                bad = 1;
            }
        }
    }
}

int main(void)
{
    int k;

    inet = socket(AF_INET, SOCK_DGRAM, 0);
    inet6 = socket(AF_INET6, SOCK_DGRAM, 0);
    index0 = (int)if_nametoindex("eth0");
    for (k = 0; k < TIMES; k++) {
        up(0);
        up(1);
        whole("SIOCSIFFLAGS");
        conf("disable_ipv6", "1\n");
        conf("disable_ipv6", "0\n");
        whole("disable_ipv6");
        conf("forwarding", "1\n");
        conf("forwarding", "0\n");
        sockets(k);
    }
    sleep(2); /* until eth0's address has passed duplicate detection */
    for (k = 0; k < 8; k++) {
        six(k);
    }
    routes();
    printf("NETONCE end: %d failed\n", failed);
    return 0;
}
