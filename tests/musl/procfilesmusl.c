/*
 * procfilesmusl.c: the installed programs that read the machine's /proc
 * files, and the thread names a program writes there.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include "../probe_report.h"

extern char **environ;
static int failures;

/** Report one row and remember whether it failed. */
static void check(const char *id, int held, const char *why)
{
    if (held) {
        report_pass(id);
    } else {
        report_fail(id, why);
        failures++;
    }
}

/** Run command, collect its output and report its exit status independently. */
static char *command(const char *id, const char *command)
{
    static char text[32768];
    size_t n = 0, got;
    char run[512];
    FILE *f;
    int status = -1, clean = 1;
    char *p;

    snprintf(run, sizeof(run), "%s 2>&1", command);
    f = popen(run, "r");
    text[0] = '\0';
    if (f != NULL) {
        while (n < sizeof(text) - 1 && (got = fread(text + n, 1, sizeof(text) - 1 - n, f)) > 0) {
            n += got;
        }
        text[n] = '\0';
        status = pclose(f);
    }
    for (p = text; p != NULL && *p != '\0'; p = strchr(p, '\n'), p = p == NULL ? NULL : p + 1) {
        char *end = strchr(p, '\n');
        char saved = end == NULL ? '\0' : *end;

        if (end != NULL) {
            *end = '\0';
        }
        if (strstr(p, "can't open") != NULL || strstr(p, "No such file") != NULL ||
            strstr(p, "not found") != NULL) {
            clean = 0;
        }
        if (end != NULL) {
            *end = saved;
        }
    }
    check(id,
          status >= 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0 && clean &&
              n < sizeof(text) - 1,
          "the command failed, lacked a file or wrote too much");
    printf("procfiles: %s:\n%s\n", id, text);
    return text;
}

/** Find the first line beginning with prefix. */
static char *line(char *text, const char *prefix)
{
    char *p = text;
    size_t n = strlen(prefix);

    while (*p != '\0') {
        if (strncmp(p, prefix, n) == 0) {
            return p + n;
        }
        p = strchr(p, '\n');
        if (p == NULL) {
            break;
        }
        p++;
    }
    return NULL;
}

/** Check the process list against this program and its parent shell. */
static void ps_rows(void)
{
    char *text, *p;
    int found, parent, pid;

    text = command("ps-status", "ps");
    found = parent = 0;
    for (p = text; p != NULL && *p != '\0'; p = strchr(p, '\n'), p = p == NULL ? NULL : p + 1) {
        if (sscanf(p, "%d", &pid) == 1) {
            if (pid == (int)getpid()) {
                found = 1;
            }
            if (pid == (int)getppid()) {
                parent = 1;
            }
        }
    }
    check("ps-self", found && parent, "ps did not list this program and its parent shell");
}

/** Check the root size and the memory total. */
static void space_rows(unsigned long image_kib)
{
    char *text, *p;
    unsigned long a, b, d;
    int found;
    char dev[32], root[32], path[32];

    text = command("df-status", "df /");
    found = 0;
    for (p = text; p != NULL && *p != '\0'; p = strchr(p, '\n'), p = p == NULL ? NULL : p + 1) {
        if (sscanf(p, "%31s %lu %lu %lu %31s %31s", dev, &a, &b, &d, path, root) == 6 &&
            strcmp(root, "/") == 0 && a == image_kib && image_kib != 0) {
            found = 1;
        }
    }
    check("df-size", found, "df did not give the image's independently known size");
    text = command("free-status", "free");
    p = line(text, "Mem:");
    check("free-memory", p != NULL && sscanf(p, "%lu %lu", &a, &b) == 2 && a > 0 && a >= b,
          "free gave no nonzero consistent memory total");
}

/** Check uptime and each form of the kernel log. */
static void log_rows(void)
{
    char *text, *p;
    unsigned long a;
    int found;

    text = command("uptime-status", "uptime");
    p = strstr(text, "up ");
    check("uptime", p != NULL && sscanf(p + 3, "%lu", &a) == 1, "uptime gave no time");
    text = command("dmesg-status", "dmesg");
    p = strstr(text, "Rach2 Booting");
    check("dmesg-banner", p != NULL && (strchr(text, '\n') == NULL || p < strchr(text, '\n')),
          "the first boot record has no kernel banner");
    check("dmesg-console", strstr(text, "Type 'help'") == NULL,
          "dmesg included the debug shell's own output");
    text = command("raw-status", "dmesg -r");
    found = 0;
    for (p = text; *p != '\0'; p++) {
        if ((p == text || p[-1] == '\n') && p[0] == '<' && p[1] >= '0' && p[1] <= '9' &&
            p[2] == '>' && p[3] == '[') {
            found++;
        }
    }
    check("dmesg-records", found >= 20, "dmesg had fewer than twenty whole records");
    text = command("info-status", "dmesg -t -l info");
    check("dmesg-info", strncmp(text, "boot: Rach2 Booting", 19) == 0,
          "the info records retained a timestamp or lost the banner");
}

/** Check the route table against the actual gateway and subnet. */
static void route_rows(void)
{
    char *text, *p;

    text = command("route-status", "route -n");
    {
        int gateway = 0, subnet = 0;

        for (p = text; p != NULL && *p != '\0'; p = strchr(p, '\n'), p = p == NULL ? NULL : p + 1) {
            char destination[32], next[32], mask[32];

            if (sscanf(p, "%31s %31s %31s", destination, next, mask) == 3) {
                if (strcmp(destination, "0.0.0.0") == 0 && strcmp(next, "10.0.2.2") == 0) {
                    gateway = 1;
                }
                if (strcmp(destination, "10.0.2.0") == 0 && strcmp(mask, "255.255.255.0") == 0) {
                    subnet = 1;
                }
            }
        }
        check("route-default", gateway, "route lost the actual default gateway");
        check("route-subnet", subnet, "route lost the on-link subnet");
    }
}

/** Check the held connection, its neighbour and the interface state. */
static void socket_rows(void)
{
    char *text, *p;
    unsigned long a, b;
    int found;

    text = command("netstat-status", "netstat -tn 2>&1");
    found = 0;
    for (p = text; p != NULL && *p != '\0'; p = strchr(p, '\n'), p = p == NULL ? NULL : p + 1) {
        char local[64], remote[64], state[32];

        if (sscanf(p, "tcp %lu %lu %63s %63s %31s", &a, &b, local, remote, state) == 5 &&
            strncmp(remote, "10.0.2.2:", 9) == 0 && strcmp(state, "ESTABLISHED") == 0) {
            found = 1;
        }
    }
    check("netstat-peer", found, "netstat did not show the held host connection as established");
    text = command("arp-status", "arp -n");
    p = strstr(text, "(10.0.2.");
    check("arp-neighbour", p != NULL && strstr(p, " at ") != NULL && strstr(p, ":") != NULL,
          "arp had no resolved neighbour on the actual subnet");
    text = command("ifconfig-status", "ifconfig eth0");
    check("link-running", strstr(text, "RUNNING") != NULL, "the working interface is not RUNNING");
}

/** Bind `fd` to ::1 and return the port it has, or with `named` 0 return 0
 * without asking, since a raw socket has no name to give; -1 on failure. */
static int bind_loopback6(int fd, int named)
{
    struct sockaddr_in6 a;
    socklen_t n = sizeof(a);

    memset(&a, 0, sizeof(a));
    a.sin6_family = AF_INET6;
    a.sin6_addr = in6addr_loopback;
    if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        return -1;
    }
    if (!named) {
        return 0;
    }
    return getsockname(fd, (struct sockaddr *)&a, &n) == 0 ? ntohs(a.sin6_port) : -1;
}

/** Whether netstat's endpoint `at` is ::1 at `port`, with or without the
 * scope BusyBox prints for a raw row, whose scope id it leaves unset. */
static int loopback6_at(const char *at, const char *port)
{
    const char *colon = strrchr(at, ':');

    return strncmp(at, "::1", 3) == 0 && (at[3] == ':' || at[3] == '%') && colon != NULL &&
           strcmp(colon + 1, port) == 0;
}

/** Connect `fd` to ::1 at `port`: 0, or -1. */
static int connect_loopback6(int fd, int port)
{
    struct sockaddr_in6 a;

    memset(&a, 0, sizeof(a));
    a.sin6_family = AF_INET6;
    a.sin6_addr = in6addr_loopback;
    a.sin6_port = htons((unsigned short)port);
    return fd < 0 ? -1 : connect(fd, (struct sockaddr *)&a, sizeof(a));
}

/**
 * Open on ::1 a TCP listener and a connection to it, a bound UDP socket and
 * one connected to it, and a raw ICMPv6 socket, and check that netstat
 * lists each from /proc/net/tcp6, udp6 and raw6. A raw socket here cannot
 * connect, and getsockname refuses it.
 */
static void ipv6_rows(void)
{
    int fd[5], tcp, udp, i;
    char *text, *p;
    char tcp_at[32], udp_at[32];
    int listening = 0, connected = 0, bound = 0, peered = 0, raw = 0;

    fd[0] = socket(AF_INET6, SOCK_STREAM, 0);
    fd[1] = socket(AF_INET6, SOCK_STREAM, 0);
    fd[2] = socket(AF_INET6, SOCK_DGRAM, 0);
    fd[3] = socket(AF_INET6, SOCK_DGRAM, 0);
    fd[4] = socket(AF_INET6, SOCK_RAW, IPPROTO_ICMPV6);
    tcp = bind_loopback6(fd[0], 1);
    udp = bind_loopback6(fd[2], 1);
    check("ipv6-sockets",
          tcp > 0 && udp > 0 && listen(fd[0], 1) == 0 && connect_loopback6(fd[1], tcp) == 0 &&
              connect_loopback6(fd[3], udp) == 0 && bind_loopback6(fd[4], 0) == 0,
          "the IPv6 sockets on ::1 could not be opened, bound or connected");
    snprintf(tcp_at, sizeof(tcp_at), "::1:%d", tcp);
    snprintf(udp_at, sizeof(udp_at), "::1:%d", udp);
    text = command("netstat6-status", "netstat -tuwan");
    for (p = text; p != NULL && *p != '\0'; p = strchr(p, '\n'), p = p == NULL ? NULL : p + 1) {
        char proto[16], local[64], remote[64], state[32];
        unsigned long a, b;
        int n = sscanf(p, "%15s %lu %lu %63s %63s %31s", proto, &a, &b, local, remote, state);

        if (n < 5) {
            continue;
        }
        if (n == 5) {
            state[0] = '\0';
        }
        if (strcmp(proto, "tcp") == 0) {
            listening |= strcmp(local, tcp_at) == 0 && strcmp(state, "LISTEN") == 0;
            connected |= strcmp(remote, tcp_at) == 0 && strcmp(state, "ESTABLISHED") == 0;
        } else if (strcmp(proto, "udp") == 0) {
            bound |= strcmp(local, udp_at) == 0 && strcmp(remote, ":::*") == 0;
            peered |= strcmp(remote, udp_at) == 0 && strcmp(state, "ESTABLISHED") == 0;
        } else if (strcmp(proto, "raw") == 0) {
            raw |= loopback6_at(local, "58");
        }
    }
    check("netstat-tcp6", listening && connected,
          "netstat did not list the IPv6 listener and its connection");
    check("netstat-udp6", bound && peered,
          "netstat did not list the bound and the connected IPv6 UDP socket");
    check("netstat-raw6", raw, "netstat did not list the raw ICMPv6 socket");
    for (i = 0; i < 5; i++) {
        if (fd[i] >= 0) {
            close(fd[i]);
        }
    }
}

/** Bind `fd` to a free port of the loopback of `family` and listen: the port,
 * or -1. */
static int listen_loopback(int fd, int family)
{
    struct sockaddr_in6 a6;
    struct sockaddr_in a;
    struct sockaddr *at = (struct sockaddr *)&a;
    socklen_t len = sizeof(a);

    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    memset(&a6, 0, sizeof(a6));
    a6.sin6_family = AF_INET6;
    a6.sin6_addr = in6addr_loopback;
    if (family == AF_INET6) {
        at = (struct sockaddr *)&a6;
        len = sizeof(a6);
    }
    if (fd < 0 || bind(fd, at, len) != 0 || listen(fd, 1) != 0 || getsockname(fd, at, &len) != 0) {
        return -1;
    }
    return ntohs(family == AF_INET6 ? a6.sin6_port : a.sin_port);
}

/** Count the listeners in the table `path`, 0 when it cannot be read, and
 * set `*found` when one of them is at `port`. */
static int listeners(const char *path, int port, int *found)
{
    char line[512];
    unsigned at, state;
    int n = 0;
    FILE *f = fopen(path, "r");

    *found = 0;
    while (f != NULL && fgets(line, sizeof(line), f) != NULL) {
        if (sscanf(line, " %*d: %*[0-9A-F]:%4x %*[0-9A-F]:%*4x %2x", &at, &state) == 2 &&
            state == 0x0a) {
            n++;
            *found |= (int)at == port;
        }
    }
    if (f != NULL) {
        fclose(f);
    }
    return n;
}

/* The parts of <linux/netlink.h>, <linux/sock_diag.h> and
 * <linux/inet_diag.h> that a dump of the TCP listeners takes. */
#define NETLINK_SOCK_DIAG   4
#define SOCK_DIAG_BY_FAMILY 20
#define NLM_F_ROOT_REQUEST  0x301 /* NLM_F_REQUEST | NLM_F_DUMP */
#define NLMSG_DONE          3
#define TCPF_LISTEN         (1u << 10)
struct diag_request {
    unsigned len;
    unsigned short type, flags;
    unsigned seq, pid;
    unsigned char family, protocol, ext, pad;
    unsigned states;
    unsigned short sport, dport;
    unsigned src[4], dst[4], interface, cookie[2];
};

/** Count the TCP listeners of `family` that a dump asked of the
 * NETLINK_SOCK_DIAG socket `nl` gives, or -1 when it fails, and set `*found`
 * when one of them is at `port`. */
static int diag_listeners(int nl, int family, int port, int *found)
{
    static unsigned buf[8192];
    struct diag_request r;
    int n = 0;

    *found = 0;
    memset(&r, 0, sizeof(r));
    r.len = sizeof(r);
    r.type = SOCK_DIAG_BY_FAMILY;
    r.flags = NLM_F_ROOT_REQUEST;
    r.family = (unsigned char)family;
    r.protocol = IPPROTO_TCP;
    r.states = TCPF_LISTEN;
    if (send(nl, &r, sizeof(r), 0) != (ssize_t)sizeof(r)) {
        return -1;
    }
    for (;;) {
        ssize_t got = recv(nl, buf, sizeof(buf), 0);
        size_t at = 0;

        if (got <= 0) {
            return -1;
        }
        while (at + 16 <= (size_t)got) {
            const unsigned char *m = (const unsigned char *)buf + at;
            unsigned len;
            unsigned short type;

            memcpy(&len, m, sizeof(len));
            memcpy(&type, m + 4, sizeof(type));
            if (type == NLMSG_DONE) {
                return n;
            }
            /* struct inet_diag_msg: four bytes, then the local port. */
            if (type != SOCK_DIAG_BY_FAMILY || len < 16 + 6) {
                return -1;
            }
            n++;
            *found |= (m[16 + 4] << 8 | m[16 + 5]) == port;
            at += (len + 3u) & ~3u;
        }
    }
}

/* What `netns_rows` reads the listeners by: the two tables of /proc/net and
 * the socket diagnosis's dump of each family. */
#define NS_VIEWS 4
static const char *const ns_tables[2] = {"/proc/net/tcp", "/proc/net/tcp6"};
static const char *const ns_rows[NS_VIEWS] = {"proc-tcp-netns", "proc-tcp6-netns", "diag-tcp-netns",
                                              "diag-tcp6-netns"};

/** Read view `v`, a dump on `nl`, for `ports`' listener of its family. */
static int ns_view(int v, int nl, const int *ports, int *found)
{
    if (v < 2) {
        return listeners(ns_tables[v], ports[v], found);
    }
    return diag_listeners(nl, v == 2 ? AF_INET : AF_INET6, ports[v - 2], found);
}

/** Listen on both loopbacks, setting `ports`; 0, or -1. */
static int ns_listen(int *fd, int *ports)
{
    fd[0] = socket(AF_INET, SOCK_STREAM, 0);
    fd[1] = socket(AF_INET6, SOCK_STREAM, 0);
    ports[0] = listen_loopback(fd[0], AF_INET);
    ports[1] = listen_loopback(fd[1], AF_INET6);
    return ports[0] < 0 || ports[1] < 0 ? -1 : 0;
}

/**
 * The child of `netns_rows`, in a new network namespace with the loopback
 * up: listen there, write the ports and then a byte for each view, 1 when it
 * lists the child's own listener alone, and one for the dump on the parent's
 * socket `old`, 1 when it lists the parent's and not the child's; then wait
 * for `done` to close, with the listeners open.
 */
static void netns_child(int old, const int *mine, int up, int done)
{
    int s, nl, v, n, found, other, fd[2], theirs[2];
    struct ifreq ifr;
    char held[NS_VIEWS + 1];

    if (unshare(CLONE_NEWNET) != 0) {
        _exit(2);
    }
    s = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&ifr, 0, sizeof(ifr));
    strcpy(ifr.ifr_name, "lo");
    ifr.ifr_flags = IFF_UP;
    if (ioctl(s, SIOCSIFFLAGS, &ifr) != 0 || ns_listen(fd, theirs) != 0) {
        _exit(3);
    }
    nl = socket(AF_NETLINK, SOCK_RAW, NETLINK_SOCK_DIAG);
    for (v = 0; v < NS_VIEWS; v++) {
        n = ns_view(v, nl, theirs, &found);
        ns_view(v, nl, mine, &other);
        held[v] = n == 1 && found && (!other || mine[v % 2] == theirs[v % 2]);
    }
    ns_view(2, old, mine, &found);
    ns_view(2, old, theirs, &other);
    held[NS_VIEWS] = found && (!other || mine[0] == theirs[0]);
    if (write(up, theirs, sizeof(theirs)) != (ssize_t)sizeof(theirs) ||
        write(up, held, sizeof(held)) != (ssize_t)sizeof(held) || read(done, held, 1) != 0) {
        _exit(4);
    }
    _exit(0);
}

/**
 * Check that the tables of /proc/net and the socket diagnosis list the TCP
 * listeners of one network namespace: to a child in a new one its own alone,
 * and to the parent its own and not the child's. The tables go by the
 * reader's namespace, and a dump by its socket's, as in Linux: the parent's
 * socket gives the child the parent's listeners.
 */
static void netns_rows(void)
{
    int v, n, nl, found, other, fd[2], mine[2], theirs[2] = {-1, -1}, up[2], done[2];
    char held[NS_VIEWS + 1] = {0};
    pid_t pid;

    nl = socket(AF_NETLINK, SOCK_RAW, NETLINK_SOCK_DIAG);
    if (nl < 0 || ns_listen(fd, mine) != 0 || pipe(up) != 0 || pipe(done) != 0) {
        check(ns_rows[0], 0, "no listeners, diagnosis socket or pipes to begin with");
        return;
    }
    pid = fork();
    if (pid == 0) {
        close(up[0]);
        close(done[1]);
        close(fd[0]);
        close(fd[1]);
        netns_child(nl, mine, up[1], done[0]);
    }
    close(up[1]);
    close(done[0]);
    n = pid > 0 && read(up[0], theirs, sizeof(theirs)) == (ssize_t)sizeof(theirs) &&
        read(up[0], held, sizeof(held)) == (ssize_t)sizeof(held);
    for (v = 0; v < NS_VIEWS; v++) {
        ns_view(v, nl, mine, &found);
        ns_view(v, nl, theirs, &other);
        check(ns_rows[v], n && held[v] && found && (!other || mine[v % 2] == theirs[v % 2]),
              held[v] ? "the first namespace did not list its own listeners alone"
                      : "the new namespace did not list its own listener alone");
    }
    check(
        "diag-socket-netns", n && held[NS_VIEWS],
        "a dump on a socket of the first namespace, asked from another, did not list the first's");
    close(done[1]);
    if (pid > 0) {
        waitpid(pid, NULL, 0);
    }
    close(up[0]);
    close(nl);
    close(fd[0]);
    close(fd[1]);
}

/** Check the network table field count and traffic counters. */
static void netdev_rows(void)
{
    char *text, *p;
    unsigned long long fields[17];
    unsigned i;
    int found;

    text = command("netdev-status", "cat /proc/net/dev");
    p = strstr(text, "eth0:");
    found = 0;
    if (p != NULL) {
        p += 5;
        for (i = 0; i < 17; i++) {
            char *end;

            while (*p == ' ' || *p == '\t') {
                p++;
            }
            if (*p < '0' || *p > '9') {
                break;
            }
            fields[i] = strtoull(p, &end, 10);
            p = end;
        }
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        found = i == 16 && *p == '\n' && fields[0] > 0 && fields[8] > 0;
    }
    check("netdev-counters", found,
          "eth0 lacks sixteen numeric fields or traffic in both directions");
}

/** Check the timer vector and the sum of the vector counts. */
static void interrupt_rows(void)
{
    char *text, *p;
    unsigned long a, b, total = 0, timer = 0, intr = 0;
    int found;
    char path[32], name[32];

    text = command("interrupts-status", "cat /proc/interrupts");
    found = 0;
    for (p = text; p != NULL && *p != '\0'; p = strchr(p, '\n'), p = p == NULL ? NULL : p + 1) {
        char *q, *end;

        /* The vector is right-aligned after spaces, as Linux writes it. */
        for (q = p; *q == ' '; q++) {
        }
        if (*q < '0' || *q > '9') {
            continue;
        }
        a = strtoul(q, &q, 10);
        if (*q++ != ':') {
            continue;
        }
        b = 0;
        for (;;) {
            unsigned long count;

            while (*q == ' ') {
                q++;
            }
            if (*q < '0' || *q > '9') {
                break;
            }
            count = strtoul(q, &end, 10);
            b += count;
            q = end;
        }
        total += b;
        if (sscanf(q, "%31s %31s", path, name) == 2 && a == 32 && strcmp(path, "LAPIC") == 0 &&
            strcmp(name, "timer") == 0) {
            timer = b;
            found = 1;
        }
    }
    check("timer", found && timer > 0, "vector 32 has no counted LAPIC timer");
    text = command("stat-status", "cat /proc/stat");
    p = line(text, "intr ");
    check("interrupt-total",
          p != NULL && sscanf(p, "%lu", &intr) == 1 && total >= timer && intr >= total,
          "the interrupt total is below the vector sum");
}

/* The threads Wine named in step 8's run, each through its own comm. */
#define NAMED_THREADS 183

static pthread_mutex_t gate_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gate_cond = PTHREAD_COND_INITIALIZER;
static int gate_open, tids_known;
static pid_t thread_tids[NAMED_THREADS];

/** A named thread: publish its id, then wait until the names are read. */
static void *named_thread(void *arg)
{
    int slot = (int)(long)arg;

    pthread_mutex_lock(&gate_lock);
    thread_tids[slot] = (pid_t)syscall(SYS_gettid);
    tids_known++;
    pthread_cond_broadcast(&gate_cond);
    while (!gate_open) {
        pthread_cond_wait(&gate_cond, &gate_lock);
    }
    pthread_mutex_unlock(&gate_lock);
    return NULL;
}

/** Write `len` bytes of `name` to the comm of thread `tid` of this process:
 * what write returns, or -errno. */
static long comm_write(pid_t tid, const char *name, size_t len)
{
    char path[64];
    long n;
    int fd;

    snprintf(path, sizeof(path), "/proc/self/task/%d/comm", (int)tid);
    fd = open(path, O_WRONLY);
    if (fd < 0) {
        return -errno;
    }
    n = write(fd, name, len);
    n = n < 0 ? -errno : n;
    close(fd);
    return n;
}

/** Read the comm of thread `tid` into `out` of `cap` bytes: its length, or
 * -1. */
static int comm_read(pid_t tid, char *out, size_t cap)
{
    char path[64];
    ssize_t n;
    int fd;

    snprintf(path, sizeof(path), "/proc/%d/task/%d/comm", (int)getpid(), (int)tid);
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    n = read(fd, out, cap - 1);
    close(fd);
    if (n < 0) {
        return -1;
    }
    out[n] = '\0';
    return (int)n;
}

/**
 * Name NAMED_THREADS threads through /proc/self/task/TID/comm, as Wine does
 * for each thread it makes, and read every name back; then check Linux's
 * rules of the write: 15 bytes kept of a longer name, all of the count
 * taken, and EINVAL for a thread of another process.
 */
static void thread_name_rows(void)
{
    pthread_t threads[NAMED_THREADS];
    int made = 0, named = 0, read_back = 0, i;
    char name[32], got[32];
    long n;
    int fd;

    for (i = 0; i < NAMED_THREADS; i++) {
        if (pthread_create(&threads[i], NULL, named_thread, (void *)(long)i) != 0) {
            break;
        }
        made++;
    }
    pthread_mutex_lock(&gate_lock);
    while (tids_known < made) {
        pthread_cond_wait(&gate_cond, &gate_lock);
    }
    pthread_mutex_unlock(&gate_lock);
    for (i = 0; i < made; i++) {
        snprintf(name, sizeof(name), "wine-%03d", i);
        if (comm_write(thread_tids[i], name, strlen(name)) == (long)strlen(name)) {
            named++;
        }
    }
    for (i = 0; i < made; i++) {
        snprintf(name, sizeof(name), "wine-%03d\n", i);
        if (comm_read(thread_tids[i], got, sizeof(got)) > 0 && strcmp(got, name) == 0) {
            read_back++;
        }
    }
    printf("procfiles: threads: %d made, %d named, %d read back\n", made, named, read_back);
    check("thread-names", made == NAMED_THREADS && named == made && read_back == made,
          "a thread's comm did not take or give back its name");
    n = made > 0 ? comm_write(thread_tids[0], "a-name-of-twenty-bytes", 22) : -1;
    check("thread-name-count", n == 22, "the write did not take all of its count");
    check("thread-name-cut",
          made > 0 && comm_read(thread_tids[0], got, sizeof(got)) == 16 &&
              strcmp(got, "a-name-of-twent\n") == 0,
          "a long name was not cut to 15 bytes");
    snprintf(name, sizeof(name), "/proc/%d/comm", (int)getppid());
    fd = open(name, O_WRONLY);
    n = fd < 0 ? -errno : write(fd, "other", 5);
    n = n < 0 && fd >= 0 ? -errno : n;
    if (fd >= 0) {
        close(fd);
    }
    check("thread-name-other", n == -EINVAL || n == -EACCES,
          "a write renamed a thread of another process");
    pthread_mutex_lock(&gate_lock);
    gate_open = 1;
    pthread_cond_broadcast(&gate_cond);
    pthread_mutex_unlock(&gate_lock);
    for (i = 0; i < made; i++) {
        pthread_join(threads[i], NULL);
    }
}

/** Run the applet rows with the independently known root size in KiB. */
int main(int argc, char **argv)
{
    unsigned long image_kib = argc == 2 ? strtoul(argv[1], NULL, 10) : 0;

    report_begin(report_case(environ, "machine.procfiles.applets"));
    ps_rows();
    space_rows(image_kib);
    log_rows();
    route_rows();
    socket_rows();
    ipv6_rows();
    netns_rows();
    netdev_rows();
    interrupt_rows();
    thread_name_rows();
    report_end();
    return failures != 0;
}
