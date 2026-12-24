/*
 * net: the files of /proc/net on a machine with interfaces, addresses, routes
 * and sockets: their texts; the times the big lock was taken for each in twenty
 * opens and reads; and a load, in which two processes read them while pairs of
 * interfaces are made, renamed, given addresses and removed, and sockets opened
 * and closed. Run as init; powers off.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <net/route.h>
#include <netinet/in.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Linux's netlink records, whose headers the static musl does not bring. */
struct nlmsghdr { unsigned int nlmsg_len; unsigned short nlmsg_type, nlmsg_flags; unsigned int nlmsg_seq, nlmsg_pid; };
struct nlmsgerr { int error; struct nlmsghdr msg; };
struct ifinfomsg { unsigned char ifi_family, pad; unsigned short ifi_type; int ifi_index; unsigned int ifi_flags, ifi_change; };
struct rtattr { unsigned short rta_len, rta_type; };
enum { NLMSG_ERROR = 2, RTM_NEWLINK = 16, RTM_DELLINK = 17, IFLA_IFNAME = 3, IFLA_LINKINFO = 18, NETLINK_ROUTE = 0,
       NLM_F_REQUEST = 1, NLM_F_ACK = 4, NLM_F_EXCL = 0x200, NLM_F_CREATE = 0x400 };
#define NLMSG_ALIGN(n) (((n) + 3u) & ~3u)
#define RTA_ALIGN(n)   NLMSG_ALIGN(n)
#define NLMSG_LENGTH(n) ((unsigned)(n) + 16u)
#define NLMSG_DATA(h)  ((void *)((char *)(h) + 16))
#define RTA_LENGTH(n)  ((unsigned)(n) + 4u)
#define RTA_DATA(a)    ((void *)((char *)(a) + 4))

static const char *const files[] = {"dev", "route", "if_inet6", "ipv6_route", "tcp", "tcp6", "udp", "udp6", "raw", "raw6",
    "unix", "packet", "snmp", "snmp6", "netstat", "sockstat", "softnet_stat", "stat/rt_cache", "stat/arp_cache", "arp", "wireless", 0};
static char text[1 << 17];
static volatile unsigned long *shared; /* 0 stop, 1 reads, 2 pairs, 3 sockets, 4 odd texts */
#define CALLS "/sys/kernel/debug/bkl/calls"

static int slurp(const char *name)
{
    char path[64];
    int fd, n, got = 0;

    snprintf(path, sizeof(path), "/proc/net/%s", name);
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        return -errno;
    }
    while ((n = (int)read(fd, text + got, sizeof(text) - 1 - (size_t)got)) > 0) {
        got += n;
    }
    text[got] = 0;
    close(fd);
    return n < 0 ? -errno : got;
}

/* ---- interfaces ---- */
static struct { struct nlmsghdr h; struct ifinfomsg i; char b[256]; } q;
static struct rtattr *put(int type, const void *data, int len)
{
    struct rtattr *a = (struct rtattr *)((char *)&q + NLMSG_ALIGN(q.h.nlmsg_len));

    a->rta_type = (unsigned short)type;
    a->rta_len = (unsigned short)RTA_LENGTH(len);
    if (len) {
        memcpy(RTA_DATA(a), data, (size_t)len);
    }
    q.h.nlmsg_len = NLMSG_ALIGN(q.h.nlmsg_len) + RTA_ALIGN(a->rta_len);
    return a;
}
static int ask(int s)
{
    static char r[4096];
    struct nlmsghdr *h = (struct nlmsghdr *)r;

    if (send(s, &q, q.h.nlmsg_len, 0) < 0 || recv(s, r, sizeof(r), 0) < 0) {
        return -errno;
    }
    return h->nlmsg_type == NLMSG_ERROR ? ((struct nlmsgerr *)NLMSG_DATA(h))->error : 0;
}
static void head(int type, int flags)
{
    memset(&q, 0, sizeof(q));
    q.h.nlmsg_len = NLMSG_LENGTH(sizeof(q.i));
    q.h.nlmsg_type = (unsigned short)type;
    q.h.nlmsg_flags = (unsigned short)(NLM_F_REQUEST | NLM_F_ACK | flags);
}
static int pair_make(int s, const char *a, const char *b)
{
    struct rtattr *info, *data, *peer;
    struct ifinfomsg none = {0};
    char *end;

    head(RTM_NEWLINK, NLM_F_CREATE | NLM_F_EXCL);
    put(IFLA_IFNAME, a, (int)strlen(a) + 1);
    info = put(IFLA_LINKINFO, NULL, 0);
    put(1 /* IFLA_INFO_KIND */, "veth", 5);
    data = put(2 /* IFLA_INFO_DATA */, NULL, 0);
    peer = put(1 /* VETH_INFO_PEER */, &none, sizeof(none));
    put(IFLA_IFNAME, b, (int)strlen(b) + 1);
    end = (char *)&q + NLMSG_ALIGN(q.h.nlmsg_len);
    peer->rta_len = (unsigned short)(end - (char *)peer);
    data->rta_len = (unsigned short)(end - (char *)data);
    info->rta_len = (unsigned short)(end - (char *)info);
    return ask(s);
}
static int link_end(int s, const char *a)
{
    head(RTM_DELLINK, 0);
    put(IFLA_IFNAME, a, (int)strlen(a) + 1);
    return ask(s);
}
static int up(const char *name, const char *ip)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0), rc = 0;
    struct ifreq r;
    struct sockaddr_in *a = (struct sockaddr_in *)&r.ifr_addr;

    memset(&r, 0, sizeof(r));
    strcpy(r.ifr_name, name);
    if (ip) {
        a->sin_family = AF_INET;
        a->sin_addr.s_addr = inet_addr(ip);
        rc = ioctl(s, SIOCSIFADDR, &r);
        a->sin_addr.s_addr = inet_addr("255.255.255.0");
        rc |= ioctl(s, SIOCSIFNETMASK, &r);
    }
    r.ifr_flags = IFF_UP;
    rc |= ioctl(s, SIOCSIFFLAGS, &r);
    close(s);
    return rc;
}
static int add6(const char *name, const char *ip)
{
    struct { struct in6_addr a; unsigned int prefix; int index; } r;
    int s = socket(AF_INET6, SOCK_DGRAM, 0), rc;

    inet_pton(AF_INET6, ip, &r.a);
    r.prefix = 64;
    r.index = (int)if_nametoindex(name);
    rc = ioctl(s, SIOCSIFADDR, &r);
    close(s);
    return rc;
}
static void rename_to(const char *a, const char *b)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifreq r;

    memset(&r, 0, sizeof(r));
    strcpy(r.ifr_name, a);
    strcpy(r.ifr_newname, b);
    ioctl(s, SIOCSIFNAME, &r);
    close(s);
}

/* ---- the end of an interface beside a read of its address ---- */
static long ctl(long cmd, long a, long b, long c) { return syscall(SYS_prctl, 0x52414346L, cmd, a, b, c); }

static void forced(int off)
{
    int s = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE), st, early = 0;
    pid_t p, q;

    pair_make(s, "va0", "wb0");
    up("va0", "10.9.0.1");
    add6("va0", "fd00::1");
    shared[8] = 0;
    ctl(1, off, 0, 0);
    if ((q = fork()) == 0) {
        while (ctl(2, 0, 0, 0) != 1) {
        }
        link_end(s, "va0");
        shared[8] = 1;
        _exit(0);
    }
    if ((p = fork()) == 0) {
        ctl(1, off, 16, 1);
        slurp("if_inet6");
        _exit(0);
    }
    while (ctl(2, 0, 0, 0) != 1) {
    }
    while (ctl(2, 0, 0, 0) == 1 && !early) {
        early = shared[8] && ctl(2, 0, 0, 0) == 1;
    }
    ctl(3, 0, 0, 0);
    waitpid(p, &st, 0);
    waitpid(q, &st, 0);
    printf("net: if_inet6 beside the end of an interface, protection %s: the end %s, %s\n", off ? "off" : "on", early ? "went on" : "waited",
           ctl(4, 0, 0, 0) ? "WRONG, the reader went on with what was gone" : "right");
    ctl(1, 0, 0, 0);
}

/* ---- the load ---- */
static void pairs(void)
{
    int s = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE), rc;

    while (!shared[0]) {
        rc = pair_make(s, "va0", "vb0");
        if (rc) {
            printf("net: a pair: %s\n", strerror(-rc));
            return;
        }
        up("va0", "10.9.0.1");
        up("vb0", "10.9.1.1");
        add6("va0", "fd00::1");
        up("va0", 0);
        rename_to("vb0", "another-name-x");
        shared[2]++;
        rc = link_end(s, "va0");
        if (rc) {
            printf("net: the end of a pair: %s\n", strerror(-rc));
        }
    }
}
static void sockets(void)
{
    static const int kind[][2] = {{AF_INET, SOCK_STREAM}, {AF_INET6, SOCK_STREAM}, {AF_INET, SOCK_DGRAM}, {AF_INET6, SOCK_DGRAM}, {AF_UNIX, SOCK_STREAM}};
    int fd[40], i;

    while (!shared[0]) {
        for (i = 0; i < 40; i++) {
            fd[i] = i % 8 == 7 ? socket(AF_INET, SOCK_RAW, 1) : socket(kind[i % 5][0], kind[i % 5][1], 0);
            if (kind[i % 5][1] == SOCK_STREAM && i % 8 != 7) {
                if (kind[i % 5][0] == AF_UNIX) {
                    struct sockaddr_un u = {AF_UNIX, ""};

                    snprintf(u.sun_path + 1, 20, "name-%d", i);
                    bind(fd[i], (void *)&u, sizeof(u));
                }
                listen(fd[i], 4);
            }
            shared[3]++;
        }
        for (i = 0; i < 40; i++) {
            close(fd[i]);
        }
    }
}
static void readers(void)
{
    int i, rc;
    char *p, *line;

    while (!shared[0]) {
        for (i = 0; files[i]; i++) {
            rc = slurp(files[i]);
            shared[1]++;
            if (rc < 0) {
                printf("net: %s: %s\n", files[i], strerror(-rc));
            }
            if (strcmp(files[i], "if_inet6") == 0) { /* each line names a whole interface */
                for (line = text; *line; line = p + 1) {
                    p = strchr(line, '\n');
                    *p = 0;
                    if (!strstr(line, " lo") && !strstr(line, "eth0") && !strstr(line, " va0") && !strstr(line, " vb0") &&
                        !strstr(line, " another-name-x") && shared[4]++ < 3) {
                        printf("net: odd line \"%s\"\n", line);
                    }
                }
            }
        }
    }
}

int main(int argc, char **argv)
{
    static void (*const what[])(void) = {readers, readers, pairs, sockets};
    int i, fd, n, st, un;
    char word[32], *at, *line;
    unsigned long long calls, wall, held;
    struct sockaddr_un u = {AF_UNIX, "/tmp/s"};
    long holds;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/proc", 0755), mkdir("/sys", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
    shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    printf("net: lo %d eth0 %d and %d\n", up("lo", 0), up("eth0", "10.0.2.15"), add6("eth0", "fd00:1::15"));
    un = socket(AF_UNIX, SOCK_STREAM, 0);
    bind(un, (void *)&u, sizeof(u));
    listen(un, 3);
    listen(socket(AF_INET, SOCK_STREAM, 0), 3);
    listen(socket(AF_INET6, SOCK_STREAM, 0), 3);
    socket(AF_INET, SOCK_RAW, 1);
    sleep(2);
    for (i = 0; files[i]; i++) {
        slurp(files[i]);
        for (line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
            printf("net text: %s: %s\n", files[i], line);
        }
    }
    fd = open(CALLS, O_RDWR);
    for (i = 0; files[i]; i++) {
        n = snprintf(word, sizeof(word), "thread %ld", syscall(SYS_gettid));
        if (pwrite(fd, word, (size_t)n, 0) != n) {
            printf("net: %s: %s\n", CALLS, strerror(errno));
            break;
        }
        for (n = 0; n < 20; n++) {
            slurp(files[i]);
        }
        lseek(fd, 0, SEEK_SET);
        n = (int)read(fd, text, sizeof(text) - 1);
        text[n > 0 ? n : 0] = 0;
        printf("net: %-14s", files[i]);
        for (line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
            long nr;

            if (sscanf(line, "syscall %ld %llu %llu %ld %llu", &nr, &calls, &wall, &holds, &held) == 5 && holds &&
                (nr == SYS_open || nr == SYS_read || nr == SYS_close)) {
                printf(" %s: %ld holds, %llu us", nr == SYS_open ? "open" : nr == SYS_read ? "read" : "close", holds, held);
            }
        }
        printf("\n");
    }
    if (ctl(2, 0, 0, 0) >= 0) { /* a kernel of hold.py */
        forced(16384);
        forced(0);
    }
    for (i = 0; i < 4; i++) {
        if (fork() == 0) {
            what[i]();
            _exit(0);
        }
    }
    sleep(8);
    shared[0] = 1;
    while (wait(&st) > 0) {
        if (!WIFEXITED(st)) {
            printf("net: a process ended by signal %d\n", WTERMSIG(st));
        }
    }
    printf("net: %lu reads beside %lu pairs of interfaces and %lu sockets, %lu odd lines\n", shared[1], shared[2], shared[3], shared[4]);
    printf("net: end\n");
    reboot(RB_POWER_OFF);
    return 0;
}
