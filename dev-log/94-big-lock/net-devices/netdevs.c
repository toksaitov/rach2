/*
 * netdevs.c: network interfaces that come and go, are named anew and change
 * network namespaces, as process 1 of a small guest, beside those who read them
 * in /sys/class/net, /proc/net and /proc/sys/net, by the ioctls and by netlink,
 * and beside requests about them; and copies by sendfile and splice between
 * files, pipes and sockets, whose bytes are checked, one of them into a
 * descriptor that another thread gives to another socket; a bridge that goes
 * with its ports under frames; and the kernel's own ping.
 *
 * nd.cases=LETTERS on the kernel's line picks the parts (`parts`), and nd.ms=N
 * how long each runs. Ends with "netdevs: done, N faults".
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define THREADS 12
#define ROUTE   0
#define NEWLINK 16
#define DELLINK 17
#define GETLINK 18
#define NEWADDR 20
#define DELADDR 21
#define GETADDR 22
#define NEWROUTE 24
#define NEWNEIGH 28
#define GETNEIGH 30
#define DUMP    0x300
#define CREATE  0x400
#define ACK     4
#ifdef __x86_64__
#define PING_CALL 400
#else
#define PING_CALL 102
#endif

static volatile int stop;
static volatile long faults, counts[THREADS];
static int ms = 1000;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static void fault(const char *format, ...)
{
    char line[256];
    va_list ap;

    va_start(ap, format);
    vsnprintf(line, sizeof(line), format, ap);
    va_end(ap);
    if (__sync_add_and_fetch(&faults, 1) <= 40)
        printf("netdevs: FAULT: %s\n", line);
}

/* Whether `name` is one this program gives, or `lo`: anything else is a name
 * read from a record that is gone. */
static int known(const char *name)
{
    if (!strcmp(name, "lo"))
        return 1;
    return strlen(name) == 4 && strchr("vwtrmn", name[0]) && strchr("abx", name[1]) &&
           name[2] >= '0' && name[2] <= '9' && name[3] >= '0' && name[3] <= '9';
}

/* ---- requests ---- */

struct msg {
    uint32_t len;
    uint16_t type, flags;
    uint32_t seq, port;
    uint8_t body[480];
};

static __thread int nl = -1;
static __thread uint32_t seq;

static void begin(struct msg *m, int type, int flags, const void *head, int n)
{
    memset(m, 0, sizeof(*m));
    m->type = (uint16_t)type;
    m->flags = (uint16_t)(1 | flags);
    m->seq = ++seq;
    memcpy(m->body, head, (size_t)n);
    m->len = 16 + (uint32_t)n;
}

/* Append an attribute; its place, for `nest_end`. */
static uint32_t put(struct msg *m, int type, const void *data, int n)
{
    uint16_t h[2] = {(uint16_t)(4 + n), (uint16_t)type};
    uint32_t at = m->len;

    memcpy((uint8_t *)m + at, h, 4);
    if (n)
        memcpy((uint8_t *)m + at + 4, data, (size_t)n);
    m->len += 4 + (uint32_t)(n + 3 & ~3);
    return at;
}

static void nest_end(struct msg *m, uint32_t at)
{
    uint16_t n = (uint16_t)(m->len - at);

    memcpy((uint8_t *)m + at, &n, 2);
}

/* Send `m` and read its answer: the messages of a dump, or 0 for an
 * acknowledgement, or -1 with errno. */
static int ask(struct msg *m)
{
    static __thread uint8_t b[33000];
    struct timeval t = {5, 0};
    int found = 0, e;

    if (nl < 0) {
        nl = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, ROUTE);
        setsockopt(nl, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof(t));
    }
    if (send(nl, m, m->len, 0) != (ssize_t)m->len)
        return -1;
    for (;;) {
        ssize_t n = recv(nl, b, sizeof(b), 0), at;

        if (n <= 0) {
            fault("no answer to a request of type %d: %s", m->type, strerror(errno));
            return -1;
        }
        for (at = 0; at + 16 <= n;) {
            uint32_t len = *(uint32_t *)(b + at);
            uint16_t type = *(uint16_t *)(b + at + 4);

            if (len < 16 || (ssize_t)len > n - at || *(uint32_t *)(b + at + 8) != m->seq) {
                fault("a message of %u bytes in an answer of %ld", len, (long)n);
                return -1;
            }
            if (type == 3)
                return found;
            if (type == 2) {
                memcpy(&e, b + at + 16, 4);
                errno = -e;
                return e ? -1 : 0;
            }
            if (type == NEWLINK) { /* IFLA_IFNAME comes first */
                uint32_t a = 32;

                while (a + 4 <= len && *(uint16_t *)(b + at + a + 2) != 3)
                    a += *(uint16_t *)(b + at + a) + 3 & ~3u;
                if (a + 4 > len || !known((char *)b + at + a + 4))
                    fault("a link named %.16s", a + 4 > len ? "nothing" : (char *)b + at + a + 4);
            }
            found++;
            at += len + 3 & ~3u;
        }
    }
}

struct ifi {
    uint8_t family, pad;
    uint16_t type;
    int index;
    uint32_t flags, change;
};

/* Make the pair `a` and `b`, up, `b` in the network namespace of the process
 * `pid` unless that is 0. */
static int pair_make(const char *a, const char *b, int pid)
{
    struct ifi i = {0, 0, 0, 0, 1, 1};
    struct msg m;
    uint32_t info, data, peer;

    begin(&m, NEWLINK, CREATE | 0x200 | ACK, &i, sizeof(i));
    put(&m, 3, a, (int)strlen(a) + 1);
    info = put(&m, 18, 0, 0);
    put(&m, 1, "veth", 5);
    data = put(&m, 2, 0, 0);
    peer = put(&m, 1, &i, sizeof(i));
    put(&m, 3, b, (int)strlen(b) + 1);
    if (pid)
        put(&m, 19, &pid, 4);
    nest_end(&m, peer);
    nest_end(&m, data);
    nest_end(&m, info);
    return ask(&m);
}

static int link_del(const char *name)
{
    struct ifi i = {0, 0, 0, 0, 0, 0};
    struct msg m;

    begin(&m, DELLINK, ACK, &i, sizeof(i));
    put(&m, 3, name, (int)strlen(name) + 1);
    return ask(&m);
}

/* Move the interface `index` to the network namespace of the process `pid`. */
static int link_move(int index, int pid)
{
    struct ifi i = {0, 0, 0, index, 0, 0};
    struct msg m;

    begin(&m, NEWLINK, ACK, &i, sizeof(i));
    put(&m, 19, &pid, 4);
    return ask(&m);
}

static int addr(int type, int index, uint32_t ip)
{
    struct {
        uint8_t family, prefix, flags, scope;
        int index;
    } a = {AF_INET, 24, 0, 0, index};
    struct msg m;

    ip = htonl(ip);
    begin(&m, type, ACK | (type == NEWADDR ? CREATE : 0), &a, sizeof(a));
    put(&m, 2, &ip, 4);
    put(&m, 1, &ip, 4);
    return ask(&m);
}

static int route(int index, uint32_t net)
{
    uint8_t r[12] = {AF_INET, 24, 0, 0, 254, 3, 253, 1};
    struct msg m;

    net = htonl(net);
    begin(&m, NEWROUTE, ACK | CREATE, r, sizeof(r));
    put(&m, 1, &net, 4);
    put(&m, 4, &index, 4);
    return ask(&m);
}

static int neigh(int index, uint32_t ip)
{
    struct {
        uint32_t family;
        int index;
        uint16_t state;
        uint8_t flags, type;
    } n = {AF_INET, index, 0x80, 0, 0};
    static const uint8_t mac[6] = {2, 0, 0, 0, 0, 9};
    struct msg m;

    ip = htonl(ip);
    begin(&m, NEWNEIGH, ACK | CREATE | 0x100, &n, sizeof(n));
    put(&m, 1, &ip, 4);
    put(&m, 2, mac, 6);
    return ask(&m);
}

static int dump(int type)
{
    struct ifi i = {0, 0, 0, 0, 0, 0};
    struct msg m;

    begin(&m, type, DUMP, &i, type == GETNEIGH ? 12 : sizeof(i));
    return ask(&m);
}

/* ---- those who change ---- */

static void *pairs(void *arg)
{
    int id = (int)(intptr_t)arg, turn = 0;
    char a[8], b[8];

    while (!stop) {
        snprintf(a, sizeof(a), "va%02d", id);
        snprintf(b, sizeof(b), "wb%02d", id);
        if (pair_make(a, b, 0) && errno != EEXIST) {
            fault("the pair %s: %s", a, strerror(errno));
            break;
        }
        addr(NEWADDR, (int)if_nametoindex(a), 0x0A140001u + ((uint32_t)id << 8));
        if (turn++ & 1)
            usleep(200);
        if (link_del(turn & 2 ? a : b) && errno != ENODEV) /* `asker` removes it too */
            fault("the end of %s: %s", a, strerror(errno));
        counts[id]++;
    }
    close(nl);
    nl = -1;
    return 0;
}

/* A TAP that is named anew and goes with its descriptor. */
static void *taps(void *arg)
{
    int id = (int)(intptr_t)arg;

    while (!stop) {
        int fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC), s = socket(AF_INET, SOCK_DGRAM, 0);
        struct ifreq r;

        memset(&r, 0, sizeof(r));
        snprintf(r.ifr_name, sizeof(r.ifr_name), "ta%02d", id);
        r.ifr_flags = 0x1002; /* IFF_TAP | IFF_NO_PI */
        if (fd < 0 || ioctl(fd, 0x400454ca, &r)) {
            fault("a TAP: %s", strerror(errno));
            close(s);
            break;
        }
        ((struct sockaddr_in *)&r.ifr_addr)->sin_family = AF_INET;
        ((struct sockaddr_in *)&r.ifr_addr)->sin_addr.s_addr = htonl(0x0A150001u);
        ioctl(s, SIOCSIFADDR, &r);
        snprintf(r.ifr_newname, sizeof(r.ifr_newname), "rx%02d", id);
        if (ioctl(s, 0x8923, &r))
            fault("a name: %s", strerror(errno));
        usleep(100);
        close(fd);
        close(s);
        counts[id]++;
    }
    return 0;
}

/* ---- those who read ---- */

static int slurp(const char *path, char *b, int size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC), n;

    if (fd < 0)
        return -1;
    n = (int)read(fd, b, (size_t)size - 1);
    close(fd);
    b[n > 0 ? n : 0] = '\0';
    return n;
}

static void sys_read(void)
{
    static const char *const files[] = {"address", "operstate", "statistics/rx_bytes", "flags",
                                        "ifindex", "speed",     "statistics/tx_packets"};
    DIR *d = opendir("/sys/class/net");
    struct dirent *e;
    char path[320], b[512], name[32];
    unsigned i;

    while (d && (e = readdir(d))) {
        int index = 0;

        if (e->d_name[0] == '.')
            continue;
        if (!known(e->d_name)) {
            fault("/sys/class/net has %.16s", e->d_name);
            continue;
        }
        for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
            snprintf(path, sizeof(path), "/sys/class/net/%s/%s", e->d_name, files[i]);
            if (slurp(path, b, sizeof(b)) > 0 && b[strlen(b) - 1] != '\n')
                fault("%s: %.40s", path, b);
        }
        snprintf(path, sizeof(path), "/sys/class/net/%s/uevent", e->d_name);
        if (slurp(path, b, sizeof(b)) > 0 &&
            (sscanf(b, "INTERFACE=%31s\nIFINDEX=%d", name, &index) != 2 || !known(name) ||
             index < 1 || (name[0] != 'r' && strcmp(name, e->d_name))))
            fault("%s: %.60s", path, b);
    }
    if (d)
        closedir(d);
}

static void proc_read(void)
{
    static __thread char p[16384];
    char *line, *at, name[32];

    if (slurp("/proc/net/dev", p, sizeof(p)) > 0)
        for (line = strtok_r(p, "\n", &at); line; line = strtok_r(0, "\n", &at)) {
            unsigned long long v[16];

            if (strchr(line, '|'))
                continue;
            if (sscanf(line, " %31[^:]: %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu", name,
                       v, v + 1, v + 2, v + 3, v + 4, v + 5, v + 6, v + 7, v + 8, v + 9) != 11 ||
                !known(name))
                fault("/proc/net/dev: %.60s", line);
        }
    slurp("/proc/net/arp", p, sizeof(p));
    slurp("/proc/net/wireless", p, sizeof(p));
    slurp("/proc/net/stat/arp_cache", p, sizeof(p));
}

static void conf_read(const char *dir, const char *file)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    char path[320], b[64];
    int fd;

    while (d && (e = readdir(d))) {
        if (e->d_name[0] == '.')
            continue;
        if (!known(e->d_name) && strcmp(e->d_name, "all") && strcmp(e->d_name, "default"))
            fault("%s has %.16s", dir, e->d_name);
        snprintf(path, sizeof(path), "%s/%s/%s", dir, e->d_name, file);
        if (slurp(path, b, sizeof(b)) > 0 && b[strlen(b) - 1] != '\n')
            fault("%s: %.20s", path, b);
        if (e->d_name[0] != 'a' && (fd = open(path, O_WRONLY | O_CLOEXEC)) >= 0) {
            (void)!write(fd, "1\n", 2);
            close(fd);
        }
    }
    if (d)
        closedir(d);
}

static void call_read(void)
{
    struct ifreq r[24];
    struct ifconf c;
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), i;

    c.ifc_len = sizeof(r);
    c.ifc_req = r;
    if (ioctl(s, SIOCGIFCONF, &c))
        fault("SIOCGIFCONF: %s", strerror(errno));
    for (i = 0; i < c.ifc_len / (int)sizeof(r[0]); i++) {
        if (!known(r[i].ifr_name))
            fault("SIOCGIFCONF has %.16s", r[i].ifr_name);
        ioctl(s, SIOCGIFFLAGS, &r[i]);
        ioctl(s, SIOCGIFHWADDR, &r[i]);
    }
    close(s);
    if (dump(GETLINK) < 1 || dump(GETADDR) < 0 || dump(GETNEIGH) < 0)
        fault("a dump: %s", strerror(errno));
}

static void *reader(void *arg)
{
    int id = (int)(intptr_t)arg, turn = id;

    while (!stop) {
        switch (turn++ % 5) {
        case 0:
            sys_read();
            break;
        case 1:
            proc_read();
            break;
        case 2:
            conf_read("/proc/sys/net/ipv6/conf", "forwarding");
            break;
        case 3:
            conf_read("/proc/sys/net/ipv4/conf", "promote_secondaries");
            break;
        default:
            call_read();
            break;
        }
        counts[id]++;
    }
    close(nl);
    nl = -1;
    return 0;
}

/* Requests about interfaces by their index, which another thread removes. */
static void *asker(void *arg)
{
    int id = (int)(intptr_t)arg;
    char name[8];
    unsigned turn = 0;

    while (!stop) {
        int k = (int)(turn++ & 1), index;

        snprintf(name, sizeof(name), turn & 2 ? "va%02d" : "wb%02d", k);
        index = (int)if_nametoindex(name);
        if (!index)
            continue;
        addr(NEWADDR, index, 0x0A160001u + (turn & 0xff00u));
        route(index, 0x0A170000u + (turn & 0xff00u));
        neigh(index, 0x0A160009u);
        addr(DELADDR, index, 0x0A160001u + (turn & 0xff00u));
        if (turn % 16 == 0)
            link_del(name);
        counts[id]++;
    }
    close(nl);
    nl = -1;
    return 0;
}

/* ---- namespaces ---- */

static volatile int child_pid[4];

static int lo_up(void)
{
    struct ifreq r;
    int rc, fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);

    memset(&r, 0, sizeof(r));
    strcpy(r.ifr_name, "lo");
    r.ifr_flags = IFF_UP;
    rc = ioctl(fd, SIOCSIFFLAGS, &r);
    close(fd);
    return rc;
}

/* A process in a network namespace of its own, which ends with it and with a
 * pair whose other end is in the first namespace, a pair whole inside and a
 * TAP. */
static void inside(int id)
{
    struct ifreq r;
    char a[8], b[8];
    int fd;

    nl = -1;
    lo_up();
    snprintf(a, sizeof(a), "ma%02d", id);
    snprintf(b, sizeof(b), "nb%02d", id);
    if (pair_make(a, b, 1) && errno != EEXIST) {
        printf("netdevs: FAULT: a pair out of a namespace: %s\n", strerror(errno));
        _exit(1);
    }
    pair_make("ma98", "nb98", 0);
    fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC);
    memset(&r, 0, sizeof(r));
    strcpy(r.ifr_name, "ta97");
    r.ifr_flags = 0x1002;
    if (fd >= 0)
        ioctl(fd, 0x400454ca, &r);
    addr(NEWADDR, (int)if_nametoindex("ma98"), 0x0A180001u);
    dump(GETLINK);
    proc_read();
    _exit(0);
}

static void *spaces(void *arg)
{
    int id = (int)(intptr_t)arg, st;

    while (!stop) {
        int pid = (int)syscall(SYS_clone, CLONE_NEWNET | SIGCHLD, 0, 0, 0, 0);

        if (pid == 0)
            inside(id);
        if (pid < 0) {
            fault("a namespace: %s", strerror(errno));
            break;
        }
        child_pid[id] = pid;
        if (waitpid(pid, &st, 0) != pid || st)
            fault("a namespace's process: %d, %x", pid, st);
        child_pid[id] = 0;
        counts[id]++;
    }
    return 0;
}

/* Interfaces moved to a namespace as its last process ends. */
static void *mover(void *arg)
{
    int id = (int)(intptr_t)arg, turn = 0;
    long moved = 0;

    while (!stop) {
        int pid = child_pid[turn++ & 1], index;

        if (!pid)
            continue;
        if (pair_make("va50", "wb50", 0)) {
            if (errno != EEXIST)
                fault("a pair to move: %s", strerror(errno));
        }
        index = (int)if_nametoindex("va50");
        if (index && !link_move(index, pid))
            moved++;
        link_del("wb50");
        link_del("va50");
        counts[id]++;
    }
    printf("netdevs: moved %ld of %ld\n", moved, counts[id]);
    close(nl);
    nl = -1;
    return 0;
}

/* ---- copies ---- */

#define BYTES 262144
static int source;

static unsigned char byte(uint32_t at)
{
    return (unsigned char)(at * 7 + (at >> 8) * 13);
}

static int tcp_pair(int fd[2])
{
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t n = sizeof(a);
    int l = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);

    if (bind(l, (void *)&a, sizeof(a)) || listen(l, 1) || getsockname(l, (void *)&a, &n))
        return -1;
    fd[0] = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (connect(fd[0], (void *)&a, sizeof(a)))
        return -1;
    fd[1] = accept(l, 0, 0);
    close(l);
    return fd[1] < 0 ? -1 : 0;
}

struct copy {
    int fd, how;
};

/* Send the source whole: by sendfile, or by a pipe and splice. */
static void *sender(void *arg)
{
    struct copy *c = arg;
    off_t off = 0;
    loff_t at = 0;
    int p[2];

    if (!c->how) {
        while (off < BYTES)
            if (sendfile(c->fd, source, &off, (size_t)(BYTES - off)) <= 0) {
                fault("sendfile at %ld: %s", (long)off, strerror(errno));
                break;
            }
    } else {
        pipe2(p, O_CLOEXEC);
        while (at < BYTES) {
            ssize_t n = splice(source, &at, p[1], 0, 65536, 0), k;

            for (; n > 0; n -= k)
                if ((k = splice(p[0], 0, c->fd, 0, (size_t)n, 0)) <= 0) {
                    fault("splice to a socket at %ld: %s", (long)at, strerror(errno));
                    at = BYTES;
                    break;
                }
        }
        close(p[0]);
        close(p[1]);
    }
    shutdown(c->fd, SHUT_WR);
    return 0;
}

static void *copies(void *arg)
{
    int id = (int)(intptr_t)arg, turn = id;
    static unsigned char room[THREADS][65536];
    unsigned char *b = room[id];

    while (!stop) {
        struct copy c;
        uint32_t at = 0;
        pthread_t t;
        ssize_t n, i;
        int fd[2], p[2], by_pipe = turn >> 1 & 1;

        if (turn >> 2 & 1 ? socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fd) : tcp_pair(fd)) {
            fault("a pair of sockets: %s", strerror(errno));
            break;
        }
        pipe2(p, O_CLOEXEC);
        c.fd = fd[0];
        c.how = turn & 1;
        pthread_create(&t, 0, sender, &c);
        for (;;) {
            n = by_pipe ? splice(fd[1], 0, p[1], 0, 65536, 0) : read(fd[1], b, 65536);
            if (n <= 0)
                break;
            if (by_pipe) {
                ssize_t got = 0, k;

                while (got < n && (k = read(p[0], b + got, (size_t)(n - got))) > 0)
                    got += k;
            }
            for (i = 0; i < n && b[i] == byte(at + (uint32_t)i); i++) {
            }
            if (i < n) {
                fault("byte %u of a copy of kind %d is wrong", at + (uint32_t)i, turn & 7);
                break;
            }
            at += (uint32_t)n;
        }
        pthread_join(t, 0);
        if (at != BYTES)
            fault("a copy of kind %d gave %u bytes: %s", turn & 7, at, strerror(errno));
        close(fd[0]);
        close(fd[1]);
        close(p[0]);
        close(p[1]);
        counts[id]++;
        turn++;
    }
    return 0;
}

static int swapped = -1;

/* Copies to a descriptor that `swapper` gives to one socket and another. */
static void *into(void *arg)
{
    int id = (int)(intptr_t)arg;

    while (!stop) {
        off_t off = 0;

        if (sendfile(swapped, source, &off, 8192) < 0 && errno != EBADF && errno != EPIPE &&
            errno != EINVAL && errno != EAGAIN && errno != ECONNRESET)
            fault("sendfile to a descriptor that goes: %s", strerror(errno));
        counts[id]++;
    }
    return 0;
}

static void *swapper(void *arg)
{
    int id = (int)(intptr_t)arg;

    while (!stop) {
        int fd[2], tty = open("/dev/null", O_WRONLY | O_CLOEXEC);
        static char b[65536];

        if (!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, fd)) {
            dup2(fd[0], swapped);
            while (read(fd[1], b, sizeof(b)) > 0) {
            }
            dup2(tty, swapped);
            close(fd[0]);
            close(fd[1]);
        }
        close(tty);
        counts[id]++;
    }
    return 0;
}

/* ---- a bridge, and the kernel's ping ---- */

/* An interface of the kind `kind`, up. */
static int link_make(const char *name, const char *kind)
{
    struct ifi i = {0, 0, 0, 0, 1, 1};
    struct msg m;
    uint32_t info;

    begin(&m, NEWLINK, CREATE | 0x200 | ACK, &i, sizeof(i));
    put(&m, 3, name, (int)strlen(name) + 1);
    info = put(&m, 18, 0, 0);
    put(&m, 1, kind, (int)strlen(kind) + 1);
    nest_end(&m, info);
    return ask(&m);
}

/* Give the interface `index` the bridge `master`, or none for 0. */
static int enslave(int index, int master)
{
    struct ifi i = {0, 0, 0, index, 0, 0};
    struct msg m;

    begin(&m, NEWLINK, ACK, &i, sizeof(i));
    put(&m, 10, &master, 4);
    return ask(&m);
}

/* A bridge with the ends of two pairs as its ports, which goes with them in
 * and out, before them and after one. */
static void *bridges(void *arg)
{
    int id = (int)(intptr_t)arg, turn = 0, br;

    while (!stop) {
        if (link_make("va60", "bridge") || pair_make("va61", "wb61", 0) ||
            pair_make("va62", "wb62", 0)) {
            fault("a bridge or its pairs: %s", strerror(errno));
            break;
        }
        br = (int)if_nametoindex("va60");
        if (enslave((int)if_nametoindex("wb61"), br) || enslave((int)if_nametoindex("wb62"), br))
            fault("a port: %s", strerror(errno));
        addr(NEWADDR, br, 0x0A190001u);
        usleep(2000);
        if (turn % 3 == 0)
            enslave((int)if_nametoindex("wb61"), 0);
        if (turn % 3 == 1)
            link_del("va61");
        if (link_del("va60"))
            fault("the end of the bridge: %s", strerror(errno));
        if (turn % 3 != 1)
            link_del("va61");
        link_del("va62");
        turn++;
        counts[id]++;
    }
    close(nl);
    nl = -1;
    return 0;
}

/* Broadcast frames into the ends that are no ports, which the bridge floods. */
static void *frames(void *arg)
{
    int id = (int)(intptr_t)arg, fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, htons(0x88b5));
    unsigned char f[128] = {255, 255, 255, 255, 255, 255, 2, 0, 0, 0, 0, 1, 0x88, 0xb5};
    char name[8];

    if (fd < 0)
        fault("a packet socket: %s", strerror(errno));
    snprintf(name, sizeof(name), "va%02d", 60 + id);
    f[11] = (unsigned char)id;
    while (!stop && fd >= 0) {
        struct sockaddr_ll {
            uint16_t family, protocol;
            int index;
            uint16_t type;
            uint8_t kind, len, addr[8];
        } to = {AF_PACKET, htons(0x88b5), (int)if_nametoindex(name), 0, 0, 6, {0}};
        unsigned char b[256];
        int i;

        for (i = 0; to.index && i < 64; i++)
            if (sendto(fd, f, sizeof(f), 0, (void *)&to, sizeof(to)) == (ssize_t)sizeof(f))
                counts[id]++;
        while (recv(fd, b, sizeof(b), MSG_DONTWAIT) > 0) {
        }
    }
    close(fd);
    return 0;
}

/* The kernel's ping of the loopback (tests/pingcall.h), of a size of its own
 * for each thread, so that a reply given to another shows. */
static void *pings(void *arg)
{
    int id = (int)(intptr_t)arg;
    long bytes = 100 + 40 * id, was = 0, n = 0;

    while (!stop) {
        long a[3] = {INADDR_LOOPBACK, bytes, 64}, r = syscall(PING_CALL, 0x1001, a);

        if (r < 0) {
            was = errno;
            n++;
        } else if ((r & 0xffff) != bytes + 8 || r >> 16 != 64)
            fault("a ping of %ld bytes answered %lx", bytes, r);
        else
            counts[id]++;
    }
    if (n)
        printf("netdevs: %ld pings of %ld bytes refused: %s\n", n, bytes, strerror((int)was));
    return 0;
}

/* ---- the big lock ---- */

#define CALLS "/sys/kernel/debug/bkl/calls"

/* Do `what` twenty times and print the calls that held the big lock for it, as
 * the kernel charges them to this thread: the call's row and its holds. */
static void held(const char *name, void (*what)(void))
{
    static char text[1 << 17];
    int fd = open(CALLS, O_RDWR | O_CLOEXEC), i;
    long got = 0, n, sum = 0;
    char word[32], *line, *at;

    n = snprintf(word, sizeof(word), "thread %ld", syscall(SYS_gettid));
    if (fd < 0 || pwrite(fd, word, (size_t)n, 0) != n) {
        fault("%s: %s", CALLS, strerror(errno));
        close(fd);
        return;
    }
    for (i = 0; i < 20; i++)
        what();
    close(fd);
    fd = open(CALLS, O_RDONLY | O_CLOEXEC);
    while ((n = read(fd, text + got, sizeof(text) - 1 - (size_t)got)) > 0)
        got += n;
    close(fd);
    text[got] = '\0';
    printf("netdevs: holds: %s:", name);
    for (line = strtok_r(text, "\n", &at); line; line = strtok_r(0, "\n", &at)) {
        char kind[16], key[24];
        long long calls, wall, holds;

        if (sscanf(line, "%15s %23s %lld %lld %lld", kind, key, &calls, &wall, &holds) == 5 && holds) {
            printf(" %s %s %lld", kind, key, holds);
            sum += (long)holds;
        }
    }
    printf("%s\n", sum ? "" : " none");
}

static void do_nothing(void) {}

static void do_links(void)
{
    int i;

    if (pair_make("va70", "wb70", 0))
        fault("a pair: %s", strerror(errno));
    i = (int)if_nametoindex("va70");
    addr(NEWADDR, i, 0x0A1A0001u);
    route(i, 0x0A1B0000u);
    neigh(i, 0x0A1A0009u);
    dump(GETLINK);
    dump(GETADDR);
    dump(GETNEIGH);
    addr(DELADDR, i, 0x0A1A0001u);
    link_del("va70");
}

static void do_calls(void)
{
    struct ifreq r;
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);

    memset(&r, 0, sizeof(r));
    strcpy(r.ifr_name, "lo");
    ioctl(s, SIOCGIFFLAGS, &r);
    ioctl(s, SIOCSIFFLAGS, &r);
    ioctl(s, SIOCGIFMTU, &r);
    ioctl(s, SIOCGIFINDEX, &r);
    close(s);
}

static void do_files(void)
{
    sys_read();
    proc_read();
    conf_read("/proc/sys/net/ipv6/conf", "forwarding");
    conf_read("/proc/sys/net/ipv4/conf", "promote_secondaries");
}

static int ends[2];

static void do_copies(void)
{
    static char b[16384];
    off_t off = 0;
    loff_t at = 0;
    int p[2];

    pipe2(p, O_CLOEXEC);
    if (sendfile(ends[0], source, &off, 4096) != 4096 || read(ends[1], b, 4096) != 4096 ||
        splice(source, &at, p[1], 0, 4096, 0) != 4096 || splice(p[0], 0, ends[0], 0, 4096, 0) != 4096 ||
        splice(ends[1], 0, p[1], 0, 4096, 0) != 4096 || read(p[0], b, 4096) != 4096)
        fault("a copy: %s", strerror(errno));
    close(p[0]);
    close(p[1]);
}

static void do_ping(void)
{
    long a[3] = {INADDR_LOOPBACK, 64, 64};

    syscall(PING_CALL, 0x1001, a);
}

static void do_bridge(void)
{
    if (link_make("va71", "bridge") || pair_make("va72", "wb72", 0) ||
        enslave((int)if_nametoindex("wb72"), (int)if_nametoindex("va71")) || link_del("va71") || link_del("va72"))
        fault("a bridge: %s", strerror(errno));
}

/* Sockets of routing, of netfilter and of generic netlink, bound and closed. */
static void do_sockets(void)
{
    static const int protocols[] = {ROUTE, 12, 16};
    struct {
        uint16_t family, pad;
        uint32_t port, groups;
    } a = {AF_NETLINK, 0, 0, 0};
    int i;

    for (i = 0; i < 3; i++) {
        int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, protocols[i]);

        if (fd < 0 || bind(fd, (void *)&a, sizeof(a)))
            fault("a netlink socket: %s", strerror(errno));
        close(fd);
    }
}

static void *holds(void *arg)
{
    mount("debug", "/sys/kernel/debug", "debugfs", 0, 0);
    held("nothing", do_nothing);
    held("a pair, its address, route and neighbour, three dumps", do_links);
    held("the ioctls of an interface", do_calls);
    held("the files, read and written", do_files);
    tcp_pair(ends);
    held("copies with a socket of TCP", do_copies);
    close(ends[0]);
    close(ends[1]);
    socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends);
    held("copies with an AF_UNIX socket", do_copies);
    held("the kernel's ping", do_ping);
    held("a bridge with a port", do_bridge);
    held("netlink sockets, bound and closed", do_sockets);
    close(nl);
    nl = -1;
    if (unshare(CLONE_NEWNET))
        fault("a namespace: %s", strerror(errno));
    held("the first in a namespace of its own", do_links);
    held("the sockets there", do_sockets);
    return arg;
}

/* ---- the parts ---- */

struct part {
    char letter;
    const char *name;
    void *(*f[THREADS])(void *);
};

static const struct part parts[] = {
    {'e', "interfaces that go beside their readers",
     {pairs, pairs, taps, reader, reader, reader, reader, reader}},
    {'u', "requests beside an interface's end", {pairs, pairs, asker, asker, asker, reader}},
    {'n', "namespaces that end with interfaces",
     {spaces, spaces, mover, reader, reader, reader, reader}},
    {'b', "a bridge that goes under frames", {bridges, frames, frames, reader, reader}},
    {'g', "the kernel's ping, beside pairs", {pings, pings, pings, pings, pairs, reader}},
    {'h', "the calls that hold the big lock", {holds}},
    {'t', "a TAP alone", {taps}},
    {'s', "namespaces alone", {spaces}},
    {'p', "a pair alone", {pairs}},
    {'c', "copies to and from sockets", {copies, copies, copies, copies, into, into, swapper}},
};

static void run(const struct part *p)
{
    pthread_t t[THREADS];
    double t0 = now();
    int i, n;

    memset((void *)counts, 0, sizeof(counts));
    stop = 0;
    for (n = 0; n < THREADS && p->f[n]; n++)
        pthread_create(&t[n], 0, p->f[n], (void *)(intptr_t)n);
    usleep((useconds_t)ms * 1000);
    stop = 1;
    for (i = 0; i < n; i++)
        pthread_join(t[i], 0);
    printf("netdevs: %s:", p->name);
    for (i = 0; i < n; i++)
        printf(" %ld", counts[i]);
    printf(", %.0f ms\n", now() - t0);
}

static void *watch(void *arg)
{
    long was, is;
    int i;

    for (is = -1;;) {
        was = is;
        sleep(15);
        for (is = 0, i = 0; i < THREADS; i++)
            is += counts[i];
        if (was == is) {
            printf("netdevs: FAULT: nothing moved for 15 s\n");
            reboot(RB_POWER_OFF);
        }
    }
    return arg;
}

int main(void)
{
    char line[1024] = "", cases[16] = "eunc", *p;
    unsigned char b[4096];
    pthread_t t;
    unsigned i;
    int fd;

    mount("proc", "/proc", "proc", 0, 0);
    mount("sys", "/sys", "sysfs", 0, 0);
    mount("dev", "/dev", "devtmpfs", 0, 0);
    mount("tmp", "/tmp", "tmpfs", 0, 0);
    setvbuf(stdout, 0, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);
    fd = open("/proc/cmdline", O_RDONLY);
    (void)!read(fd, line, sizeof(line) - 1);
    close(fd);
    if ((p = strstr(line, "nd.cases=")))
        sscanf(p, "nd.cases=%15[a-z]", cases);
    if ((p = strstr(line, "nd.ms=")))
        ms = atoi(p + 6);
    lo_up();
    source = open("/tmp/source", O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    for (i = 0; i < BYTES; i++) {
        b[i % sizeof(b)] = byte(i);
        if (i % sizeof(b) == sizeof(b) - 1)
            (void)!write(source, b, sizeof(b));
    }
    swapped = open("/dev/null", O_WRONLY | O_CLOEXEC);
    pthread_create(&t, 0, watch, 0);
    for (p = cases; *p; p++)
        for (i = 0; i < sizeof(parts) / sizeof(parts[0]); i++)
            if (parts[i].letter == *p)
                run(&parts[i]);
    printf("netdevs: done, %ld faults\n", faults);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
