/* net.c: the init of a guest in which the network's calls of root and of a
 * user are refused memory, and what they return. The kernel's line sets the
 * load:
 *
 *   c.load=cache  two processes of root fill pipes, which takes the last
 *                 frames for moments while the file cache holds most of
 *                 memory; beside them three processes make calls, of root for
 *                 half of the time and then of the user 1000
 *   c.load=none   a process of root that may not be ended takes every frame
 *                 with pipes; then each call is made until it fails, and that
 *                 one is timed, and made again once the frames are back
 *   c.time=N      seconds of the first load, 16 unless given
 *
 * /dev/disk0 is the ext2 volume with the file big. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/ethernet.h>
#include <netinet/in.h>
#include <netpacket/packet.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { CONNECT, LISTEN, RAW, PACKET, GROUP, UDP, UDPLONG, UDP6, KINDS };
static const char *names[KINDS] = { "connect", "listen", "raw socket", "packet bind",
                                    "group join", "udp", "udp of 24000", "udp on IPv6" };

/* What one process that makes calls counts, which it alone writes. */
struct seen {
    volatile unsigned long calls[KINDS], failed[KINDS], lost[KINDS];
    volatile int error[KINDS];
    volatile double worst;
};
static struct seen *seen;
static volatile int *stop, *over;
static char cmd[4096], text[65536], block[1 << 16];
static struct sockaddr_in server, mine;
static struct sockaddr_in6 mine6;
static int in4, in6; /* the sockets that receive this process's datagrams */

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static int option(const char *name, int missing)
{
    char *p = strstr(cmd, name);

    return p ? atoi(p + strlen(name)) : missing;
}

static long field(const char *path, const char *name)
{
    size_t n = strlen(name);
    int fd = open(path, O_RDONLY);
    ssize_t got = fd < 0 ? 0 : read(fd, text, sizeof(text) - 1);
    char *p = text;

    text[got > 0 ? got : 0] = 0;
    close(fd);
    for (; p; p = strchr(p, '\n'), p = p ? p + 1 : NULL) {
        if (!strncmp(p, name, n) && (p[n] == ' ' || p[n] == ':')) {
            return strtol(p + n + 1, NULL, 10);
        }
    }
    return -1;
}

/* The datagrams for which a UDP socket's queue had no room or no memory, since
 * the start: RcvbufErrors, the fifth figure of the second line of "Udp:". */
static long dropped(void)
{
    int fd = open("/proc/net/snmp", O_RDONLY);
    ssize_t got = fd < 0 ? 0 : read(fd, text, sizeof(text) - 1);
    char *p;
    long n = -1;

    text[got > 0 ? got : 0] = 0;
    close(fd);
    p = strstr(text, "\nUdp: ");
    p = p ? strstr(p + 1, "\nUdp: ") : NULL;
    if (p) {
        sscanf(p, "\nUdp: %*d %*d %*d %*d %ld", &n);
    }
    return n;
}

/* Read `kib` of the file, from where the last read ended. */
static void fill(long kib)
{
    static int fd = -1;

    if (fd < 0) {
        fd = open("/tmp/mnt/big", O_RDONLY);
    }
    for (; kib > 0; kib -= 64) {
        if (read(fd, block, sizeof(block)) <= 0) {
            lseek(fd, 0, SEEK_SET);
        }
    }
}

/* The sockets that receive this process's datagrams, at ports of their own. */
static void receivers(void)
{
    socklen_t n = sizeof(mine);

    in4 = socket(AF_INET, SOCK_DGRAM, 0);
    mine.sin_family = AF_INET;
    mine.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(in4, (struct sockaddr *)&mine, n) != 0 || getsockname(in4, (struct sockaddr *)&mine, &n)) {
        perror("receiver");
    }
    in6 = socket(AF_INET6, SOCK_DGRAM, 0);
    mine6.sin6_family = AF_INET6;
    mine6.sin6_addr = in6addr_loopback;
    n = sizeof(mine6);
    if (bind(in6, (struct sockaddr *)&mine6, n) != 0 ||
        getsockname(in6, (struct sockaddr *)&mine6, &n)) {
        perror("receiver on IPv6");
    }
}

/* The socket a call of `kind` needs, made before it, or -1 with none. */
static int before(int kind)
{
    switch (kind) {
    case CONNECT:
    case LISTEN:
        return socket(AF_INET, SOCK_STREAM | (kind == CONNECT ? SOCK_NONBLOCK : 0), 0);
    case PACKET:
        return socket(AF_PACKET, SOCK_DGRAM, htons(ETH_P_ARP));
    case GROUP:
    case UDP6:
        return socket(AF_INET6, SOCK_DGRAM, 0);
    case UDP:
    case UDPLONG:
        return socket(AF_INET, SOCK_DGRAM, 0);
    default:
        return -1;
    }
}

/* One call of `kind` on `*fd`, the `n`th of its kind: 0 or its errno. */
static int call(int kind, int *fd, int n)
{
    struct sockaddr_ll link = { AF_PACKET };
    struct ipv6_mreq group;
    size_t len = kind == UDPLONG ? 24000 : 1000;
    int bad;

    switch (kind) {
    case CONNECT:
        bad = connect(*fd, (struct sockaddr *)&server, sizeof(server));
        bad = bad && errno != EINPROGRESS;
        break;
    case LISTEN:
        bad = listen(*fd, 1);
        break;
    case RAW:
        *fd = socket(AF_INET, getuid() ? SOCK_DGRAM : SOCK_RAW, getuid() ? IPPROTO_ICMP : 253);
        bad = *fd < 0;
        break;
    case PACKET:
        link.sll_ifindex = 1;
        link.sll_protocol = htons(ETH_P_ARP);
        bad = bind(*fd, (struct sockaddr *)&link, sizeof(link));
        break;
    case GROUP:
        memset(&group, 0, sizeof(group));
        group.ipv6mr_multiaddr.s6_addr[0] = 0xff;
        group.ipv6mr_multiaddr.s6_addr[1] = 0x05;
        group.ipv6mr_multiaddr.s6_addr[12] = (unsigned char)getpid();
        group.ipv6mr_multiaddr.s6_addr[14] = (unsigned char)(n >> 8);
        group.ipv6mr_multiaddr.s6_addr[15] = (unsigned char)n;
        group.ipv6mr_interface = 1;
        bad = setsockopt(*fd, IPPROTO_IPV6, IPV6_JOIN_GROUP, &group, sizeof(group));
        break;
    case UDP6:
        bad = sendto(*fd, block, len, 0, (struct sockaddr *)&mine6, sizeof(mine6)) != (ssize_t)len;
        break;
    default:
        bad = sendto(*fd, block, len, 0, (struct sockaddr *)&mine, sizeof(mine)) != (ssize_t)len;
        break;
    }
    return bad ? errno : 0;
}

/* Whether the datagram just sent does not come: the send promises none, so
 * this is counted beside the failures. */
static int lost(int kind)
{
    struct pollfd p = { kind == UDP6 ? in6 : in4, POLLIN, 0 };

    if (poll(&p, 1, 200) <= 0) {
        return 1;
    }
    return recv(p.fd, text, sizeof(text), MSG_DONTWAIT) < 0;
}

/* Calls of each kind that `uid` may make until `*stop`, 8 at a time of a kind,
 * whose sockets are then closed. */
static void caller(struct seen *s, uid_t uid)
{
    int kind, i, fd[8], error;
    double t;

    receivers();
    if (uid != 0 && (setgid(uid) != 0 || setuid(uid) != 0)) {
        _exit(1);
    }
    for (kind = 0; !*stop; kind = (kind + 1) % KINDS) {
        if (kind == PACKET && uid != 0) {
            continue;
        }
        for (i = 0; i < 8; i++) {
            fd[i] = before(kind);
        }
        for (i = 0; i < 8; i++) {
            if (fd[i] < 0 && kind != RAW) {
                continue;
            }
            t = now();
            error = call(kind, &fd[i], i);
            t = now() - t;
            s->worst = t > s->worst ? t : s->worst;
            s->calls[kind]++;
            if (error) {
                s->failed[kind]++;
                s->error[kind] = error;
            } else if (kind >= UDP) {
                s->lost[kind] += (unsigned long)lost(kind);
            }
        }
        for (i = 0; i < 8; i++) {
            close(fd[i]);
        }
    }
    _exit(0);
}

/* Fill 12 MiB of pipes and let them go, again and again, until `*stop`. */
static void filler(void)
{
    struct rlimit files = { 100000, 100000 };
    int kib, fd[2], at;
    static int held[1024];

    setrlimit(RLIMIT_NOFILE, &files);
    while (!*stop) {
        for (at = 0, kib = 0; kib < 12288 && at + 2 <= 1024 && !*stop; kib += 64) {
            if (pipe2(fd, O_NONBLOCK) != 0) {
                break;
            }
            held[at++] = fd[0];
            held[at++] = fd[1];
            if (write(fd[1], block, sizeof(block)) < 0) {
                break;
            }
        }
        while (at > 0) {
            close(held[--at]);
        }
    }
    _exit(0);
}

/* The calls of `uid` beside the fillers for `seconds`. */
static void cache(uid_t uid, int seconds)
{
    pid_t pids[5];
    unsigned long calls, failed, gone;
    long cached, least = 1 << 30, drops = dropped();
    int i, k, st;
    double end, worst = 0;

    memset(seen, 0, 5 * sizeof(*seen));
    *stop = 0;
    fill(field("/proc/meminfo", "MemTotal"));
    for (i = 0; i < 5; i++) {
        pids[i] = fork();
        if (pids[i] == 0) {
            if (i < 2) {
                filler();
            }
            caller(&seen[i], uid);
        }
    }
    for (end = now() + seconds; now() < end;) {
        fill(4096);
        cached = field("/proc/meminfo", "Cached");
        least = cached < least ? cached : least;
        usleep(5000);
    }
    *stop = 1;
    for (i = 0; i < 5; i++) {
        waitpid(pids[i], &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st)) {
            printf("NET process %d ended by %d\n", i, st);
        }
        worst = seen[i].worst > worst ? seen[i].worst : worst;
    }
    for (k = 0; k < KINDS; k++) {
        calls = failed = gone = 0;
        st = 0;
        for (i = 2; i < 5; i++) {
            calls += seen[i].calls[k];
            failed += seen[i].failed[k];
            gone += seen[i].lost[k];
            st = seen[i].error[k] ? seen[i].error[k] : st;
        }
        if (calls) {
            printf("NET %s, %s: %lu calls, %lu failed%s%s", uid ? "user" : "root", names[k], calls,
                   failed, failed ? ": " : "", failed ? strerror(st) : "");
            printf(k >= UDP ? ", %lu lost\n" : "\n", gone);
        }
    }
    printf("NET %s: longest %.2f s, cached never below %ld KiB, oom_kill %ld\n", uid ? "user" : "root",
           worst, least, field("/proc/vmstat", "oom_kill"));
    printf("NET %s: %ld datagrams dropped at the receiver's queue\n", uid ? "user" : "root",
           dropped() - drops);
}

/* Take every frame, then time the call of each kind that finds none. The
 * sockets are made before, and what a call made is kept, so that the next one
 * needs memory of its own. */
static void none(void)
{
    enum { EACH = 160 };
    static int fd[KINDS][EACH], held[200000];
    struct rlimit files = { 200000, 200000 };
    int k, i, at = 0, error, p[2];
    int adj = open("/proc/self/oom_score_adj", O_WRONLY);
    double t = 0;

    if (write(adj, "-1000", 5) < 0) {
        perror("oom_score_adj");
    }
    setrlimit(RLIMIT_NOFILE, &files);
    receivers();
    for (k = 0; k < KINDS; k++) {
        for (i = 0; i < EACH; i++) {
            fd[k][i] = before(k);
        }
    }
    mlockall(MCL_CURRENT);
    for (;;) {
        t = now();
        if (pipe2(p, O_NONBLOCK) != 0) {
            break;
        }
        held[at++] = p[0];
        held[at++] = p[1];
        t = now();
        if (write(p[1], block, sizeof(block)) < 0) {
            break;
        }
    }
    printf("NET memory is used up: %s after %.2f s, %d MiB in pipes\n", strerror(errno), now() - t,
           at / 32);
    for (k = 0; k < KINDS; k++) {
        for (error = 0, i = 0; i < EACH && !error; i++) {
            t = now();
            error = call(k, &fd[k][i], i);
            t = now() - t;
        }
        printf("NET %s with none to be had: %s after %.2f s, %d made before\n", names[k],
               error ? strerror(error) : "made", t, i - 1);
        fflush(stdout);
    }
    while (at > 0) {
        close(held[--at]);
    }
    for (k = 0; k < KINDS; k++) {
        i = before(k);
        error = call(k, &i, EACH);
        printf("NET %s with the frames back: %s\n", names[k], error ? strerror(error) : "made");
    }
}

int main(void)
{
    socklen_t n = sizeof(server);
    int fd;

    mkdir("/proc", 0755);
    mkdir("/tmp", 01777);
    mkdir("/tmp/mnt", 0755);
    if (access("/proc/cmdline", R_OK) != 0) {
        mount("proc", "/proc", "proc", 0, NULL);
    }
    field("/proc/cmdline", "none");
    memcpy(cmd, text, sizeof(cmd) - 1);
    seen = mmap(NULL, 1u << 16, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    stop = (volatile int *)(seen + 8);
    if (mount("/dev/disk0", "/tmp/mnt", "ext2", 0, NULL) != 0) {
        perror("mount");
    }
    fd = open("/proc/sys/net/ipv4/ping_group_range", O_WRONLY);
    if (fd < 0 || write(fd, "0 2147483647", 12) < 0) {
        perror("ping_group_range");
    }
    close(fd);
    fd = socket(AF_INET, SOCK_STREAM, 0);
    server.sin_family = AF_INET;
    server.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&server, n) != 0 || listen(fd, 1) != 0 ||
        getsockname(fd, (struct sockaddr *)&server, &n) != 0) {
        perror("server");
    }
    printf("NET memory %ld MiB\n", field("/proc/meminfo", "MemTotal") / 1024);
    fflush(stdout);
    if (strstr(cmd, "c.load=none")) {
        none();
    } else {
        cache(0, option("c.time=", 16) / 2);
        cache(1000, option("c.time=", 16) / 2);
    }
    printf("NET end\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    for (;;) {
        pause();
    }
}
