/*
 * socks.c: TCP over loopback as process 1 of a small guest, on Rach2 and on
 * Linux: streams whose bytes are checked, connections opened, accepted, closed
 * and reset beside each other, a listener that comes and goes, descriptors
 * shared by threads, vectors of two writers on one socket, a receive onto pages
 * of a file, a network namespace that ends under its sockets, a card, an
 * address and a route that go under traffic, datagrams that two readers of one
 * socket take, threads with a connection each, buffers that go during a call,
 * packet sockets on a card that goes, connections that find the accept queue
 * full, connections that a rule translates and datagrams that one counts,
 * descriptors closed under those who copy them, options judged by a namespace, a
 * card and a control group that go, netlink sockets asked, shared and closed, and
 * readers of /proc/net/tcp beside all of it.
 *
 * so.cases=LETTERS on the kernel's line picks the parts (`parts`), and
 * so.ms=N how long each runs. Ends with "socks: done, N faults".
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <net/ethernet.h>
#include <net/route.h>
#include <netinet/ip_icmp.h>
#include <netinet/tcp.h>
#include <netpacket/packet.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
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
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define THREADS 16

static volatile int stop;
static volatile long faults, counts[8];
static int ms = 2000;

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
        printf("socks: FAULT: %s\n", line);
}

static void count(int i)
{
    __sync_add_and_fetch(&counts[i], 1);
}

static struct sockaddr_in loop(int port)
{
    struct sockaddr_in a;

    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    return a;
}

/* A listener on `port`, or -1. */
static int listener(int port)
{
    struct sockaddr_in a = loop(port);
    int one = 1, fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);

    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (fd < 0 || bind(fd, (void *)&a, sizeof(a)) || listen(fd, 16)) {
        close(fd);
        return -1;
    }
    return fd;
}

static int shift; /* added to each stream's port, for a rule to take away */

static int dial(int port)
{
    struct sockaddr_in a = loop(port);
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);

    if (fd < 0) {
        fault("socket: %s", strerror(errno));
        return -1;
    }
    if (connect(fd, (void *)&a, sizeof(a))) {
        int e = errno;

        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

/* The byte at `at` of the stream `key`. */
static unsigned char at(unsigned key, uint32_t at)
{
    return (unsigned char)((at * 2654435761u + key) >> 21);
}

static void fill(unsigned char *b, unsigned key, uint32_t from, int n)
{
    for (int i = 0; i < n; i++)
        b[i] = at(key, from + i);
}

static int check(const unsigned char *b, unsigned key, uint32_t from, int n)
{
    for (int i = 0; i < n; i++)
        if (b[i] != at(key, from + i)) {
            fault("stream %u: byte %u is %02x and not %02x", key, from + i, b[i], at(key, from + i));
            return 0;
        }
    return 1;
}

/* ---- s: streams, both ways, checked ---- */

struct pair {
    int fd;
    unsigned key;
    uint32_t bytes;
};

static void *writer(void *arg)
{
    struct pair *p = arg;
    unsigned char b[9000];
    uint32_t sent = 0;

    while (sent < p->bytes) {
        int n = 1 + (int)((sent / 7) % sizeof(b)), done = 0;

        if ((uint32_t)n > p->bytes - sent)
            n = (int)(p->bytes - sent);
        fill(b, p->key, sent, n);
        while (done < n) {
            ssize_t w = send(p->fd, b + done, n - done, MSG_NOSIGNAL);

            if (w <= 0) {
                fault("stream %u: send at %u: %s", p->key, sent + done, strerror(errno));
                return 0;
            }
            done += (int)w;
        }
        sent += n;
    }
    shutdown(p->fd, SHUT_WR);
    return 0;
}

static void reader(struct pair *p)
{
    unsigned char b[7000], c[3000];
    uint32_t got = 0;

    for (;;) {
        struct iovec v[2] = {{b, sizeof(b)}, {c, sizeof(c)}};
        ssize_t n = got % 3 ? recv(p->fd, b, sizeof(b), 0) : readv(p->fd, v, 2);

        if (n < 0) {
            fault("stream %u: receive at %u: %s", p->key, got, strerror(errno));
            return;
        }
        if (n == 0)
            break;
        if (!check(b, p->key, got, n < (ssize_t)sizeof(b) ? (int)n : (int)sizeof(b)) ||
            (n > (ssize_t)sizeof(b) &&
             !check(c, p->key, got + sizeof(b), (int)(n - (ssize_t)sizeof(b)))))
            return;
        got += (uint32_t)n;
    }
    if (got != p->bytes)
        fault("stream %u: %u bytes of %u", p->key, got, p->bytes);
}

static void *end(void *arg)
{
    struct pair *in = arg, out = *in;
    pthread_t t;

    out.key ^= 1;
    pthread_create(&t, 0, writer, &out);
    reader(in);
    pthread_join(t, 0);
    close(in->fd);
    return 0;
}

static void *stream(void *arg)
{
    int i = (int)(intptr_t)arg, lfd = listener(5000 + i);
    unsigned key = 2;

    if (lfd < 0) {
        fault("listen %d: %s", 5000 + i, strerror(errno));
        return 0;
    }
    while (!stop) {
        struct pair a, b;
        pthread_t t;

        a.fd = dial(5000 + i + shift);
        b.fd = accept(lfd, 0, 0);
        if (a.fd < 0 || b.fd < 0) {
            fault("stream: %d %d: %s", a.fd, b.fd, strerror(errno));
            break;
        }
        key += 2;
        a.key = key + 1000 * i;
        b.key = a.key ^ 1;
        a.bytes = b.bytes = 200000 + key * 977 % 300000;
        pthread_create(&t, 0, end, &b);
        end(&a);
        pthread_join(t, 0);
        count(0);
        counts[1] += a.bytes / 1024 * 2;
    }
    close(lfd);
    return 0;
}

/* ---- c: connect, accept, close and reset beside each other ---- */

static int c_listen;

static void *acceptor(void *arg)
{
    unsigned n = (unsigned)(intptr_t)arg;

    while (!stop) {
        struct pollfd p = {c_listen, POLLIN, 0};
        char b[64];
        int fd;

        if (poll(&p, 1, 50) <= 0)
            continue;
        fd = accept4(c_listen, 0, 0, SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno != EAGAIN && errno != ECONNABORTED)
                fault("accept: %s", strerror(errno));
            continue;
        }
        count(1);
        n = n * 1103515245 + 12345;
        if (n >> 16 & 1)
            (void)!recv(fd, b, sizeof(b), n >> 17 & 1 ? MSG_DONTWAIT : 0);
        if (n >> 18 & 1)
            send(fd, b, sizeof(b), MSG_NOSIGNAL);
        if (n >> 19 & 1) {
            struct linger l = {1, 0};

            setsockopt(fd, SOL_SOCKET, SO_LINGER, &l, sizeof(l));
        }
        close(fd);
    }
    return 0;
}

static void *connector(void *arg)
{
    unsigned n = 77u * (unsigned)(intptr_t)arg + 5;

    while (!stop) {
        struct sockaddr_in a = loop(6000);
        int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), v;
        char b[600];

        n = n * 1103515245 + 12345;
        if (n >> 16 & 1)
            fcntl(fd, F_SETFL, O_NONBLOCK);
        if (connect(fd, (void *)&a, sizeof(a)) && errno != EINPROGRESS) {
            if (errno != ECONNREFUSED && errno != ECONNRESET && errno != EADDRNOTAVAIL)
                fault("connect: %s", strerror(errno));
            count(3);
            close(fd);
            continue;
        }
        count(2);
        if (n >> 17 & 1)
            send(fd, b, sizeof(b), MSG_NOSIGNAL);
        switch (n >> 18 & 7) {
        case 0: {
            struct linger l = {1, 0};

            setsockopt(fd, SOL_SOCKET, SO_LINGER, &l, sizeof(l));
            break;
        }
        case 1:
            shutdown(fd, SHUT_WR);
            (void)!recv(fd, b, sizeof(b), n >> 21 & 1 ? MSG_DONTWAIT : 0);
            break;
        case 2:
            shutdown(fd, SHUT_RDWR);
            break;
        case 3:
            v = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &v, sizeof(v));
            (void)!recv(fd, b, sizeof(b), MSG_DONTWAIT);
            break;
        default:
            break;
        }
        close(fd);
    }
    return 0;
}

/* ---- l: a listener that comes and goes under its connections ---- */

static void *churn(void *arg)
{
    (void)arg;
    while (!stop) {
        int fd = listener(6100), i;

        if (fd < 0) {
            if (errno != EADDRINUSE)
                fault("churn: %s", strerror(errno));
            continue;
        }
        fcntl(fd, F_SETFL, O_NONBLOCK);
        for (i = 0; i < 6; i++) {
            int c = accept(fd, 0, 0);

            if (c >= 0) {
                count(1);
                close(c);
            } else {
                usleep(100);
            }
        }
        if (counts[0] & 1)
            shutdown(fd, SHUT_RD);
        close(fd);
        count(0);
    }
    return 0;
}

static void *chaser(void *arg)
{
    char b[8];

    (void)arg;
    while (!stop) {
        int fd = dial(6100);

        if (fd < 0) {
            if (errno != ECONNREFUSED && errno != ECONNRESET && errno != EADDRNOTAVAIL)
                fault("chaser: %s", strerror(errno));
            count(3);
            continue;
        }
        count(2);
        (void)!recv(fd, b, sizeof(b), 0);
        close(fd);
    }
    return 0;
}

/* ---- p: /proc/net/tcp beside the connections ---- */

static void *proc_reader(void *arg)
{
    static const char *const names[] = {"/proc/net/tcp", "/proc/net/sockstat", "/proc/net/udp"};
    char b[4096];

    (void)arg;
    while (!stop) {
        for (int i = 0; i < 3; i++) {
            int fd = open(names[i], O_RDONLY);

            if (fd < 0) {
                fault("%s: %s", names[i], strerror(errno));
                return 0;
            }
            while (read(fd, b, sizeof(b)) > 0) {
            }
            close(fd);
        }
        count(4);
    }
    return 0;
}

/* ---- f: one socket in two threads: a receive or a send that waits while
 * the other shuts it down, and a close beside a packet ---- */

struct share {
    int fd;
    int how;
};

static void *waiter(void *arg)
{
    struct share *s = arg;
    char b[4096];
    ssize_t n;

    memset(b, 1, sizeof(b));
    if (s->how & 1)
        while ((n = send(s->fd, b, sizeof(b), MSG_NOSIGNAL)) > 0) {
        }
    else
        while ((n = recv(s->fd, b, sizeof(b), 0)) > 0) {
        }
    if (n < 0 && errno != EPIPE && errno != ECONNRESET && errno != ENOTCONN && errno != EBADF)
        fault("waiter %d: %s", s->how, strerror(errno));
    return 0;
}

/* A turn that took longer than 100 ms waited for a timer. */
static void slow_turn(int how, double t)
{
    static volatile long slow[16];
    long n = __sync_add_and_fetch(&slow[how & 15], 1);

    if (n <= 2)
        printf("socks: a turn of kind %d took %.0f ms\n", how & 15, t);
}

static void *sharer(void *arg)
{
    int i = (int)(intptr_t)arg, lfd = listener(6200 + i), how = i;

    while (!stop) {
        struct share a, b;
        pthread_t ta, tb;

        a.fd = dial(6200 + i);
        b.fd = accept(lfd, 0, 0);
        if (a.fd < 0 || b.fd < 0) {
            fault("sharer: %d %d: %s", a.fd, b.fd, strerror(errno));
            break;
        }
        double t0 = now();

        how++;
        a.how = how & 1;
        b.how = how >> 1 & 1;
        pthread_create(&ta, 0, waiter, &a);
        pthread_create(&tb, 0, waiter, &b);
        if (how & 4)
            usleep(200);
        shutdown(a.fd, SHUT_RDWR);
        if (how & 8)
            shutdown(b.fd, SHUT_RDWR);
        else if (b.how) {
            struct linger l = {1, 0};

            setsockopt(a.fd, SOL_SOCKET, SO_LINGER, &l, sizeof(l));
        }
        pthread_join(ta, 0);
        close(a.fd);
        pthread_join(tb, 0);
        close(b.fd);
        count(0);
        if (now() - t0 > 100)
            slow_turn(how, now() - t0);
    }
    close(lfd);
    return 0;
}

/* ---- v: two writers' vectors on one socket, each of which must come whole ---- */

#define V_PARTS 8
#define V_PART  500

static int v_fd;
static pthread_barrier_t v_turn;

static void *vector(void *arg)
{
    char b[V_PART];
    struct iovec v[V_PARTS];
    int i;

    memset(b, 'a' + (int)(intptr_t)arg, sizeof(b));
    for (i = 0; i < V_PARTS; i++)
        v[i] = (struct iovec){b, sizeof(b)};
    for (;;) {
        pthread_barrier_wait(&v_turn);
        if (stop)
            return 0;
        if (writev(v_fd, v, V_PARTS) != V_PARTS * V_PART)
            fault("vector: %s", strerror(errno));
    }
}

static void vectors(void)
{
    static char b[2 * V_PARTS * V_PART];
    int lfd = listener(6400), c, i, one = 1;
    long turns = 0, mixed = 0;
    pthread_t t[2];
    double t0 = now();

    v_fd = dial(6400);
    c = accept(lfd, 0, 0);
    setsockopt(v_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    stop = 0;
    pthread_barrier_init(&v_turn, 0, 3);
    for (i = 0; i < 2; i++)
        pthread_create(&t[i], 0, vector, (void *)(intptr_t)i);
    while (now() - t0 < ms) {
        pthread_barrier_wait(&v_turn);
        if (recv(c, b, sizeof(b), MSG_WAITALL) != sizeof(b))
            fault("vectors: receive: %s", strerror(errno));
        for (i = 1; i < V_PARTS * V_PART && b[i] == b[0]; i++) {
        }
        turns++;
        mixed += i != V_PARTS * V_PART;
        count(0);
    }
    stop = 1;
    pthread_barrier_wait(&v_turn);
    for (i = 0; i < 2; i++)
        pthread_join(t[i], 0);
    if (mixed)
        fault("vectors: %ld of %ld turns mixed", mixed, turns);
    printf("socks: two writers' vectors: %ld turns, %ld mixed\n", turns, mixed);
    close(v_fd);
    close(c);
    close(lfd);
}

/* ---- p: a receive onto pages of a file that come from the disk meanwhile ---- */

#define P_BYTES (1024 * 1024)

static void *page_writer(void *arg)
{
    int fd = (int)(intptr_t)arg;
    static unsigned char b[P_BYTES];
    int done = 0;

    fill(b, 77, 0, P_BYTES);
    while (done < P_BYTES) {
        int n = P_BYTES - done < 700 ? P_BYTES - done : 700;
        ssize_t w = send(fd, b + done, n, MSG_NOSIGNAL);

        if (w <= 0) {
            fault("pages: send: %s", strerror(errno));
            break;
        }
        done += (int)w;
    }
    close(fd);
    return 0;
}

static void pages(void)
{
    static char zero[65536];
    int lfd = listener(6500), fd, i, a, c, got = 0, one = 1;
    char line[128], dev[40] = "/dev/";
    FILE *f;
    unsigned char *m;
    pthread_t t;
    ssize_t n;

    f = fopen("/proc/partitions", "r");
    while (f && fgets(line, sizeof(line), f))
        if (sscanf(line, "%*d %*d %*d %31s", dev + 5) == 1 && strncmp(dev + 5, "ram", 3))
            break;
    if (f)
        fclose(f);
    if (mount(dev, "/mnt", "ext2", 0, 0))
        fault("pages: mount of %s: %s", dev, strerror(errno));
    fd = open("/mnt/pages", O_RDWR | O_CREAT | O_TRUNC, 0600);
    for (i = 0; i < P_BYTES; i += sizeof(zero))
        if (write(fd, zero, sizeof(zero)) != sizeof(zero))
            fault("pages: write: %s", strerror(errno));
    close(fd);
    umount("/mnt");
    mount(dev, "/mnt", "ext2", 0, 0);
    fd = open("/mnt/pages", O_RDWR);
    m = mmap(0, P_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    a = dial(6500);
    c = accept(lfd, 0, 0);
    setsockopt(a, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    stop = 0;
    pthread_create(&t, 0, page_writer, (void *)(intptr_t)a);
    /* backwards by 64 KiB, so that no read ahead has brought the pages */
    while (got < P_BYTES) {
        int from = P_BYTES - 65536 - got / 65536 * 65536 + got % 65536;

        n = recv(c, m + from, 65536 - got % 65536, 0);
        if (n <= 0) {
            fault("pages: receive at %d: %s", got, n ? strerror(errno) : "end");
            break;
        }
        check(m + from, 77, got, (int)n);
        got += (int)n;
        count(0);
    }
    pthread_join(t, 0);
    printf("socks: pages of a file: %d bytes in %ld receives\n", got, counts[0]);
    close(c);
    close(lfd);
    munmap(m, P_BYTES);
    close(fd);
    unlink("/mnt/pages");
    umount("/mnt");
}

/* ---- n: a network namespace that ends under the calls on its sockets ---- */

static volatile int n_fd[2], n_errno;

static int lo_up(void)
{
    struct ifreq r;
    int rc, fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);

    memset(&r, 0, sizeof(r));
    strcpy(r.ifr_name, "lo");
    r.ifr_flags = IFF_UP | IFF_LOOPBACK | IFF_RUNNING;
    rc = ioctl(fd, SIOCSIFFLAGS, &r);
    close(fd);
    return rc;
}

/* A process of a namespace of its own, which ends with it, whose descriptors
 * are the load's. */
static int n_child(void *arg)
{
    (void)arg;
    if (unshare(CLONE_NEWNET) || lo_up()) {
        fault("namespace: %s", strerror(errno));
        return 1;
    }
    n_fd[0] = socket(AF_INET, SOCK_STREAM, 0);
    n_fd[1] = socket(AF_INET, SOCK_STREAM, 0);
    return 0;
}

static void *n_caller(void *arg)
{
    int i = (int)(intptr_t)arg;

    while (!stop) {
        struct sockaddr_in a = loop(6600);
        int fd = n_fd[i];

        if (fd < 0)
            continue;
        if (i == 0) {
            struct sockaddr_in any = {.sin_family = AF_INET};

            bind(fd, (void *)&any, sizeof(any));
            listen(fd, 4);
        } else {
            fcntl(fd, F_SETFL, O_NONBLOCK);
            if (connect(fd, (void *)&a, sizeof(a)) && errno != EINPROGRESS) {
                count(2);
                n_errno = errno;
            }
        }
        n_fd[i] = -1;
        count(i);
    }
    return 0;
}

static void namespaces(void)
{
    static char stack[65536] __attribute__((aligned(16)));
    pthread_t t[2];
    double t0 = now();
    long turns = 0;
    int i;

    stop = 0;
    n_fd[0] = n_fd[1] = -1;
    for (i = 0; i < 2; i++)
        pthread_create(&t[i], 0, n_caller, (void *)(intptr_t)i);
    while (now() - t0 < ms) {
        int st, a, pid = clone(n_child, stack + sizeof(stack), CLONE_VM | CLONE_FILES | SIGCHLD, 0);

        if (pid < 0 || waitpid(pid, &st, 0) != pid || st) {
            fault("namespace: child: %d %s", pid, strerror(errno));
            break;
        }
        while (n_fd[0] >= 0 || n_fd[1] >= 0)
            sched_yield();
        for (a = 3; a < 64; a++)
            close(a);
        turns++;
    }
    stop = 1;
    for (i = 0; i < 2; i++)
        pthread_join(t[i], 0);
    printf("socks: namespaces ended: %ld, connects refused %ld, the last by %s\n", turns, counts[2],
           n_errno ? strerror(n_errno) : "none");
}

/* ---- d: a card, its address and its route go and come under traffic ----
 *
 * The card is a TUN whose reader gives back each datagram with its two
 * addresses exchanged, so that a connection from 10.8.0.1 to 10.8.0.2 reaches
 * this machine's own listener, by the card both ways. */

static int d_tun = -1;
static pthread_mutex_t d_lock = PTHREAD_MUTEX_INITIALIZER;

static int d_ioctl(unsigned long op, uint32_t addr, int flags)
{
    struct ifreq r;
    struct sockaddr_in *a = (void *)&r.ifr_addr;
    int rc, fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);

    memset(&r, 0, sizeof(r));
    strcpy(r.ifr_name, "tun7");
    if (op == SIOCSIFFLAGS) {
        r.ifr_flags = (short)flags;
    } else {
        a->sin_family = AF_INET;
        a->sin_addr.s_addr = htonl(addr);
    }
    rc = ioctl(fd, op, &r);
    close(fd);
    return rc;
}

static int d_make(void)
{
    struct ifreq r;
    int fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC | O_NONBLOCK);

    memset(&r, 0, sizeof(r));
    strcpy(r.ifr_name, "tun7");
    r.ifr_flags = 0x1001; /* IFF_TUN | IFF_NO_PI */
    if (fd < 0 || ioctl(fd, 0x400454ca, &r) || d_ioctl(SIOCSIFADDR, 0x0A080001, 0) ||
        d_ioctl(SIOCSIFNETMASK, 0xFFFFFF00, 0) ||
        d_ioctl(SIOCSIFFLAGS, 0, IFF_UP | IFF_RUNNING | IFF_POINTOPOINT)) {
        fault("card: %d: %s", fd, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static void *mirror(void *arg)
{
    unsigned char b[2048], a[4];

    (void)arg;
    while (!stop) {
        ssize_t n = -1;

        pthread_mutex_lock(&d_lock);
        if (d_tun >= 0 && (n = read(d_tun, b, sizeof(b))) >= 20 && b[0] >> 4 == 4) {
            memcpy(a, b + 12, 4);
            memcpy(b + 12, b + 16, 4);
            memcpy(b + 16, a, 4);
            (void)!write(d_tun, b, n);
            count(1);
        }
        pthread_mutex_unlock(&d_lock);
        if (n < 0)
            usleep(20);
    }
    return 0;
}

static void *breaker(void *arg)
{
    unsigned n = 0;

    (void)arg;
    while (!stop) {
        usleep(3000);
        switch (n++ % 3) {
        case 0: /* the address, and the route it brought */
            d_ioctl(SIOCSIFADDR, 0, 0);
            usleep(300);
            d_ioctl(SIOCSIFADDR, 0x0A080001, 0);
            d_ioctl(SIOCSIFNETMASK, 0xFFFFFF00, 0);
            break;
        case 1: /* the link */
            d_ioctl(SIOCSIFFLAGS, 0, 0);
            usleep(300);
            d_ioctl(SIOCSIFFLAGS, 0, IFF_UP | IFF_RUNNING | IFF_POINTOPOINT);
            break;
        default: /* the card */
            pthread_mutex_lock(&d_lock);
            close(d_tun);
            d_tun = -1;
            pthread_mutex_unlock(&d_lock);
            usleep(300);
            pthread_mutex_lock(&d_lock);
            d_tun = d_make();
            pthread_mutex_unlock(&d_lock);
            break;
        }
        count(3);
    }
    return 0;
}

static void *caller(void *arg)
{
    struct sockaddr_in any = {.sin_family = AF_INET, .sin_port = htons(6700)};
    int i = (int)(intptr_t)arg, one = 1, lfd = -1;
    char b[3000];

    if (i == 0) {
        lfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (bind(lfd, (void *)&any, sizeof(any)) || listen(lfd, 16))
            fault("card: listen: %s", strerror(errno));
    }
    memset(b, i, sizeof(b));
    while (!stop) {
        struct sockaddr_in a = loop(6700);
        struct pollfd p;
        struct linger l = {1, 0};
        int fd, k;

        if (i == 0) {
            p.fd = lfd;
            p.events = POLLIN;
            if (poll(&p, 1, 20) <= 0 || (fd = accept4(lfd, 0, 0, SOCK_NONBLOCK)) < 0)
                continue;
            count(2);
        } else {
            a.sin_addr.s_addr = htonl(0x0A080002);
            fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
            if (connect(fd, (void *)&a, sizeof(a)) && errno != EINPROGRESS) {
                close(fd);
                usleep(50);
                continue;
            }
        }
        for (k = 0; k < 8; k++) {
            p.fd = fd;
            p.events = POLLIN | POLLOUT;
            if (poll(&p, 1, 5) <= 0)
                break;
            if (send(fd, b, sizeof(b), MSG_NOSIGNAL) < 0 && errno != EAGAIN)
                break;
            (void)!recv(fd, b, sizeof(b), 0);
        }
        setsockopt(fd, SOL_SOCKET, SO_LINGER, &l, sizeof(l));
        close(fd);
        count(0);
    }
    close(lfd);
    return 0;
}

static void *card(void *arg)
{
    int i = (int)(intptr_t)arg;

    return i == 0 ? mirror(0) : i == 1 ? breaker(0) : caller((void *)(intptr_t)(i - 2));
}

/* ---- g, a, k, h, u: what a packet's way reads goes away under it: a route
 * (g), the card's address (a), the card (k), a neighbour's address (h), and a
 * datagram socket that closes beside the datagrams for it (u) ----
 *
 * The card is a TAP device with two neighbours set by hand, and connections are
 * begun through it, each of which sends one SYN from its connect. */

static int w_tap = -1;
static const char w_kinds[] = "gakhu";
static volatile char w_kind;

static int w_ioctl(unsigned long op, void *r)
{
    int rc, fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);

    rc = ioctl(fd, op, r);
    close(fd);
    return rc;
}

static int w_card(unsigned long op, uint32_t addr, int flags)
{
    struct ifreq r;
    struct sockaddr_in *a = (void *)&r.ifr_addr;

    memset(&r, 0, sizeof(r));
    strcpy(r.ifr_name, "tap7");
    if (op == SIOCSIFFLAGS) {
        r.ifr_flags = (short)flags;
    } else {
        a->sin_family = AF_INET;
        a->sin_addr.s_addr = htonl(addr);
    }
    return w_ioctl(op, &r);
}

static int w_neighbour(int last)
{
    struct arpreq r;
    struct sockaddr_in *a = (void *)&r.arp_pa;

    memset(&r, 0, sizeof(r));
    a->sin_family = AF_INET;
    a->sin_addr.s_addr = htonl(0x0A090002);
    memset(r.arp_ha.sa_data, last, 6);
    r.arp_ha.sa_data[0] = 2;
    r.arp_ha.sa_family = 1; /* ARPHRD_ETHER */
    r.arp_flags = ATF_COM | ATF_PERM;
    strcpy(r.arp_dev, "tap7");
    return w_ioctl(SIOCSARP, &r);
}

static int w_route(int n, int del)
{
    struct rtentry r;
    struct sockaddr_in *dst = (void *)&r.rt_dst, *mask = (void *)&r.rt_genmask,
                       *gw = (void *)&r.rt_gateway;

    memset(&r, 0, sizeof(r));
    dst->sin_family = mask->sin_family = gw->sin_family = AF_INET;
    dst->sin_addr.s_addr = htonl(0x0A320000u + ((uint32_t)n << 8));
    mask->sin_addr.s_addr = htonl(0xFFFFFF00);
    gw->sin_addr.s_addr = htonl(0x0A090002);
    r.rt_flags = RTF_UP | RTF_GATEWAY;
    return w_ioctl(del ? SIOCDELRT : SIOCADDRT, &r);
}

/* Give the card a second address, or take it away, by rtnetlink: a request
 * for the address 10.10.0.1/24 as IFA_LOCAL, acknowledged. The C library has no
 * header for it. */
static int w_address(int del)
{
    struct {
        uint32_t len;
        uint16_t type, flags;
        uint32_t seq, pid;
        uint8_t family, prefix, ifa_flags, scope;
        uint32_t index;
        uint16_t rta_len, rta_type;
        uint32_t ip;
    } m = {sizeof(m), (uint16_t)(del ? 21 : 20), (uint16_t)(del ? 5 : 0x605), 1, 0, AF_INET, 24};
    struct sockaddr to = {AF_NETLINK};
    int32_t back[128] = {0}; /* a header of 16 bytes, then the error */
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, 0);

    m.index = if_nametoindex("tap7");
    m.rta_len = 8;
    m.rta_type = 2;
    m.ip = htonl(0x0A0A0001);
    if (sendto(fd, &m, sizeof(m), 0, &to, 12) < 0 || recv(fd, back, sizeof(back), 0) < 20)
        back[4] = -errno;
    close(fd);
    return back[4];
}

static int w_make(void)
{
    struct ifreq r;
    int fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC | O_NONBLOCK);

    memset(&r, 0, sizeof(r));
    strcpy(r.ifr_name, "tap7");
    r.ifr_flags = 0x1002; /* IFF_TAP | IFF_NO_PI */
    if (fd < 0 || ioctl(fd, 0x400454ca, &r) || w_card(SIOCSIFADDR, 0x0A090001, 0) ||
        w_card(SIOCSIFNETMASK, 0xFFFFFF00, 0) ||
        w_card(SIOCSIFFLAGS, 0, IFF_UP | IFF_RUNNING | IFF_BROADCAST) || w_neighbour(1)) {
        fault("tap: %d: %s", fd, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

/* Begin connections through the card, or for `u` send datagrams. */
static void *w_caller(void *arg)
{
    int i = (int)(intptr_t)arg, fd = -1;

    while (!stop) {
        struct sockaddr_in a = loop(6800);

        if (w_kind == 'u') {
            if (fd < 0)
                fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
            count(sendto(fd, "datagram", 8, 0, (void *)&a, sizeof(a)) == 8 ? 0 : 1);
            continue;
        }
        a.sin_addr.s_addr = htonl(w_kind == 'g' ? 0x0A320001u + ((uint32_t)i << 8) : 0x0A090002);
        fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        count(connect(fd, (void *)&a, sizeof(a)) && errno != EINPROGRESS ? 1 : 0);
        close(fd);
    }
    if (w_kind == 'u')
        close(fd);
    return 0;
}

static void *w_changer(void *arg)
{
    unsigned char b[2048];
    unsigned n = 0;

    while (!stop) {
        struct sockaddr_in a = loop(6800);
        int i, fd, one = 1;

        switch (w_kind) {
        case 'g': /* 40 routes make the table grow, and their going shrinks it */
            for (i = 0; i < 40; i++)
                if (w_route(i, n & 1))
                    fault("route %d: %s", i, strerror(errno));
            n++;
            break;
        case 'a':
            if ((i = w_address((int)(n++ & 1))) != 0)
                fault("address: %s", strerror(-i));
            break;
        case 'k':
            close(w_tap);
            w_tap = w_make();
            break;
        case 'h':
            w_neighbour((int)(++n & 0x7f));
            break;
        default:
            fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
            setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
            if (bind(fd, (void *)&a, sizeof(a)))
                fault("bind: %s", strerror(errno));
            for (i = 0; i < 4; i++)
                if (recv(fd, b, sizeof(b), 0) > 0 && memcmp(b, "datagram", 8))
                    fault("a datagram with other bytes");
            close(fd);
            break;
        }
        count(2);
        while (w_kind != 'u' && w_tap >= 0 && read(w_tap, b, sizeof(b)) > 0)
            count(3);
    }
    return arg;
}

/* ---- r: round trips of one byte, and a stream's rate ---- */

static void rate(void)
{
    static char b[65536];
    int lfd = listener(6300), one = 1, a = dial(6300), c = accept(lfd, 0, 0);
    double t0, t;
    long n = 0;
    pid_t p;

    setsockopt(a, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    p = fork();
    if (p == 0) {
        while (recv(c, b, 1, 0) == 1)
            send(c, b, 1, 0);
        _exit(0);
    }
    close(c);
    t0 = now();
    while ((t = now() - t0) < ms / 2) {
        send(a, b, 1, 0);
        if (recv(a, b, 1, 0) != 1) {
            fault("round trip: %s", strerror(errno));
            break;
        }
        n++;
    }
    close(a);
    printf("socks: round trips of a byte: %.2f us\n", t * 1e3 / (double)n);
    a = dial(6300);
    c = accept(lfd, 0, 0);
    p = fork();
    if (p == 0) {
        close(a);
        while (recv(c, b, sizeof(b), 0) > 0) {
        }
        _exit(0);
    }
    close(c);
    n = 0;
    t0 = now();
    while ((t = now() - t0) < ms / 2)
        n += send(a, b, sizeof(b), 0);
    close(a);
    printf("socks: a stream: %.0f MB/s\n", (double)n / 1e6 / (t / 1e3));
    close(lfd);
}

/* What the counters of the big lock say of the calls, one line a call that
 * held it, or nothing where there are none. */
static void calls(const char *when)
{
    char l[256];
    FILE *f = fopen("/sys/kernel/debug/bkl/calls", "r+");

    if (!f)
        return;
    while (*when && fgets(l, sizeof(l), f))
        printf("calls: %s: %s", when, l);
    fclose(f);
    if (!*when && (f = fopen("/sys/kernel/debug/bkl/calls", "w"))) {
        fputs("0\n", f);
        fclose(f);
    }
}

/* ---- t, b: a fixed number of round trips of one byte, and 100 MiB, so that
 * the count of the big lock's holds can be read for one of each ---- */

static void amount(int trips, long bytes)
{
    static char b[65536];
    int lfd = listener(6310), one = 1, a = dial(6310), c = accept(lfd, 0, 0), st;
    double t0;
    long n = 0, k;
    pid_t p;

    setsockopt(a, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    p = fork();
    if (p == 0) {
        close(a);
        if (trips)
            while (recv(c, b, 1, 0) == 1)
                send(c, b, 1, 0);
        else
            while ((k = recv(c, b, sizeof(b), 0)) > 0)
                n += k;
        _exit(!trips && n != bytes);
    }
    close(c);
    calls("");
    t0 = now();
    if (trips) {
        for (n = 0; n < trips; n++) {
            send(a, b, 1, 0);
            if (recv(a, b, 1, 0) != 1) {
                fault("round trip: %s", strerror(errno));
                break;
            }
        }
        t0 = now() - t0;
        printf("socks: %ld round trips: %.2f us each\n", n, t0 * 1e3 / (double)n);
        calls("trips");
        close(a);
    } else {
        for (n = 0; n < bytes; n += k)
            if ((k = send(a, b, bytes - n < 65536 ? bytes - n : 65536, 0)) <= 0) {
                fault("stream: %s", strerror(errno));
                break;
            }
        close(a);
    }
    waitpid(p, &st, 0);
    if (!trips) {
        t0 = now() - t0;
        printf("socks: %ld bytes: %.0f MB/s\n", n, (double)n / 1e6 / (t0 / 1e3));
        calls("stream");
    }
    if (st)
        fault("the reader ended with %d", st);
    close(lfd);
}

/* ---- i: round trips of datagrams on two connected sockets, of one byte by
 * send and recv and of 8000 by sendmsg and recvmsg ---- */

static int gram_socket(int port, int peer)
{
    struct sockaddr_in a = loop(port), b = loop(peer);
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);

    if (fd < 0 || bind(fd, (void *)&a, sizeof(a)) || connect(fd, (void *)&b, sizeof(b)))
        fault("datagram socket %d: %s", port, strerror(errno));
    return fd;
}

static ssize_t gram_msg(int fd, void *b, size_t n, int out)
{
    struct iovec v = {b, n};
    struct msghdr m;

    memset(&m, 0, sizeof(m));
    m.msg_iov = &v;
    m.msg_iovlen = 1;
    return out ? sendmsg(fd, &m, 0) : recvmsg(fd, &m, 0);
}

static void gram_trips(int trips)
{
    static char b[8000];
    int a = gram_socket(6900, 6901), c = gram_socket(6901, 6900), turn;
    pid_t p = fork();

    if (p == 0) {
        for (;;)
            if (recv(c, b, 1, MSG_PEEK | MSG_TRUNC) > 1)
                gram_msg(c, b, gram_msg(c, b, sizeof(b), 0), 1);
            else
                send(c, b, recv(c, b, 1, 0), 0);
    }
    for (turn = 0; turn < 2; turn++) {
        long n, bytes = turn ? (long)sizeof(b) : 1;
        double t;

        calls("");
        t = now();
        for (n = 0; n < trips; n++) {
            long sent = turn ? gram_msg(a, b, bytes, 1) : send(a, b, bytes, 0);
            long got = turn ? gram_msg(a, b, bytes, 0) : recv(a, b, bytes, 0);

            if (sent != bytes || got != bytes) {
                fault("datagram: %ld out, %ld back: %s", sent, got, strerror(errno));
                break;
            }
        }
        t = now() - t;
        printf("socks: %ld datagram trips of %ld: %.2f us each\n", n, bytes, t * 1e3 / (double)n);
        calls(turn ? "grams8k" : "grams");
    }
    kill(p, SIGKILL);
    waitpid(p, 0, 0);
    close(a);
    close(c);
}

/* ---- o: two senders and two readers on each of three datagram sockets, by
 * every call there is, each datagram checked and taken once, while a sixth
 * thread asks the sockets everything else ---- */

#define GRAMS 3
#define GRAM_SEQS (1u << 18)

struct gram {
    uint32_t key, seq, len;
};

static int o_in[GRAMS];
static volatile uint32_t o_seq[GRAMS];
static unsigned char o_taken[GRAMS][GRAM_SEQS / 8];

static struct sockaddr_in6 o_addr(int i)
{
    struct sockaddr_in6 a;

    memset(&a, 0, sizeof(a));
    a.sin6_family = AF_INET6;
    a.sin6_addr = in6addr_loopback;
    a.sin6_port = htons(6910 + i);
    return a;
}

static void *o_sender(void *arg)
{
    int self = (int)(intptr_t)arg, i = self % GRAMS, six = i == 1, kind = 0;
    struct sockaddr_in a4 = loop(6910 + i);
    struct sockaddr_in6 a6 = o_addr(i);
    void *a = six ? (void *)&a6 : (void *)&a4;
    socklen_t alen = six ? sizeof(a6) : sizeof(a4);
    int far = socket(six ? AF_INET6 : AF_INET, SOCK_DGRAM, 0);
    int near = socket(six ? AF_INET6 : AF_INET, SOCK_DGRAM, 0);
    unsigned char b[4000];

    if (connect(near, a, alen))
        fault("connect of a datagram socket: %s", strerror(errno));
    while (!stop) {
        struct gram g = {(uint32_t)i, __sync_fetch_and_add(&o_seq[i], 1), 0};
        struct iovec v[2];
        ssize_t n;

        if (g.seq >= GRAM_SEQS)
            break;
        g.len = sizeof(g) + (g.seq * 2654435761u >> 20) % (sizeof(b) - sizeof(g));
        memcpy(b, &g, sizeof(g));
        fill(b + sizeof(g), g.key + g.seq, 0, (int)(g.len - sizeof(g)));
        v[0].iov_base = b;
        v[0].iov_len = 7;
        v[1].iov_base = b + 7;
        v[1].iov_len = g.len - 7;
        switch (kind++ & 3) {
        case 0:
            n = sendto(far, b, g.len, 0, a, alen);
            break;
        case 1:
            n = write(near, b, g.len);
            break;
        case 2:
            n = writev(near, v, 2);
            break;
        default:
            n = gram_msg(near, b, g.len, 1);
            break;
        }
        if (n != (ssize_t)g.len && errno != ENOBUFS)
            fault("a send of %u gave %zd: %s", g.len, n, strerror(errno));
        count(0);
    }
    close(far);
    close(near);
    return 0;
}

static void *o_reader(void *arg)
{
    int i = (int)(intptr_t)arg % GRAMS, fd = o_in[i], kind = (int)(intptr_t)arg;
    unsigned char b[4000];

    while (!stop) {
        struct iovec v[2] = {{b, 5}, {b + 5, sizeof(b) - 5}};
        double t0 = now();
        int how = kind++ % 6;
        struct gram g;
        ssize_t n;

        n = how == 0   ? recv(fd, b, sizeof(b), 0)
            : how == 1 ? read(fd, b, sizeof(b))
            : how == 2 ? readv(fd, v, 2)
            : how == 3 ? gram_msg(fd, b, sizeof(b), 0)
            : how == 4 ? recvfrom(fd, b, sizeof(b), 0, 0, 0)
                       : recv(fd, b, sizeof(b), MSG_PEEK);
        if (n < 0) {
            if (errno != EAGAIN || now() - t0 < 90)
                fault("receive %d ended after %.1f ms: %s", how, now() - t0, strerror(errno));
            continue;
        }
        memcpy(&g, b, sizeof(g));
        if (n < (ssize_t)sizeof(g) || g.key != (uint32_t)i || g.len != n || g.seq >= GRAM_SEQS) {
            fault("receive %d on %d: %zd bytes, key %u seq %u len %u", how, i, n, g.key, g.seq,
                  g.len);
            continue;
        }
        check(b + sizeof(g), g.key + g.seq, 0, (int)(n - (ssize_t)sizeof(g)));
        if (how != 5 && (__sync_fetch_and_or(&o_taken[i][g.seq / 8], 1 << (g.seq & 7)) &
                         (1 << (g.seq & 7))))
            fault("datagram %u of %d came twice", g.seq, i);
        count(how == 5 ? 2 : 1);
    }
    return 0;
}

static void *o_asker(void *arg)
{
    int own = -1, turn = 0;

    while (!stop) {
        int fd = o_in[turn % GRAMS], n, one = 1;
        struct sockaddr_in a = loop(6920), none;
        struct sockaddr_storage at;
        socklen_t len = sizeof(at);
        struct pollfd p = {fd, POLLIN, 0};
        struct timeval t;

        getsockname(fd, (void *)&at, &len);
        if (((struct sockaddr_in *)&at)->sin_port != htons(6910 + turn % GRAMS))
            fault("the name of %d has another port", turn % GRAMS);
        ioctl(fd, FIONREAD, &n);
        ioctl(fd, 0x8906, &t); /* SIOCGSTAMP */
        len = sizeof(n);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &n, &len) || n)
            fault("SO_ERROR %d", n);
        setsockopt(fd, SOL_SOCKET, SO_TIMESTAMP, &one, sizeof(one));
        poll(&p, 1, 0);
        if (own < 0)
            own = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
        memset(&none, 0, sizeof(none));
        if (bind(own, (void *)&a, sizeof(a)) || connect(own, (void *)&a, sizeof(a)) ||
            send(own, "x", 1, 0) != 1 || connect(own, (void *)&none, sizeof(none)))
            fault("a socket of its own: %s", strerror(errno));
        shutdown(own, SHUT_RDWR);
        if (send(own, "x", 1, 0) != -1)
            fault("a send after its shutdown");
        close(own);
        own = -1;
        turn++;
        count(3);
    }
    return arg;
}

/* ---- m: a send from and a receive into a page that another thread takes
 * away and puts back ---- */

static char *m_page;

static void *m_taker(void *arg)
{
    while (!stop) {
        munmap(m_page, 4096);
        if (mmap(m_page, 4096, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_POPULATE, -1, 0) != m_page)
            fault("the page: %s", strerror(errno));
        count(3);
    }
    return arg;
}

static void *m_caller(void *arg)
{
    int i = (int)(intptr_t)arg, fd = gram_socket(6930 + i, 6930 + i);
    char b[1000];
    ssize_t n;

    memset(b, 'b', sizeof(b));
    while (!stop) {
        n = i & 1 ? send(fd, m_page, 1000, 0) : send(fd, b, 1000, 0);
        if (n != 1000 && errno != EFAULT)
            fault("a send: %zd: %s", n, strerror(errno));
        count(n == 1000 ? 0 : 1);
        n = i & 1 ? recv(fd, b, 1000, MSG_DONTWAIT) : recv(fd, m_page, 1000, MSG_DONTWAIT);
        if (n != 1000 && errno != EFAULT && errno != EAGAIN)
            fault("a receive: %zd: %s", n, strerror(errno));
        count(n == 1000 ? 2 : 1);
    }
    close(fd);
    return 0;
}

/* ---- y: what a thread sends to itself is there when the send returns, as a
 * connection is when its connect does ---- */

static void *y_caller(void *arg)
{
    int i = (int)(intptr_t)arg, fd = gram_socket(6940 + i, 6940 + i), lfd = listener(6950 + i);
    char b[8];

    fcntl(lfd, F_SETFL, O_NONBLOCK);
    while (!stop) {
        int a, c;

        count(0);
        if (send(fd, "x", 1, 0) == 1 && recv(fd, b, sizeof(b), MSG_DONTWAIT) != 1)
            count(1);
        if (count(0), (a = dial(6950 + i)) < 0)
            continue;
        if ((c = accept(lfd, 0, 0)) < 0)
            count(2);
        else {
            if (send(a, "x", 1, 0) == 1 && recv(c, b, sizeof(b), MSG_DONTWAIT) != 1)
                count(3);
            close(c);
        }
        close(a);
        while ((c = accept(lfd, 0, 0)) >= 0)
            close(c);
    }
    close(fd);
    close(lfd);
    return 0;
}

/* ---- e: a byte sent and received by one thread on a connection of its own,
 * with one, two and four such threads: how far the stack serves them side by
 * side ---- */

static void *e_caller(void *arg)
{
    int port = 6960 + (int)(intptr_t)arg, one = 1, lfd = listener(port), a = dial(port);
    int c = accept(lfd, 0, 0);
    char b[8];

    setsockopt(a, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    while (!stop) {
        if (send(a, "x", 1, 0) != 1 || recv(c, b, sizeof(b), 0) != 1) {
            fault("a byte to itself: %s", strerror(errno));
            break;
        }
        count((int)(intptr_t)arg);
    }
    close(a);
    close(c);
    close(lfd);
    return 0;
}

static void each(void)
{
    pthread_t t[4];
    int i, n;

    for (n = 1; n <= 4; n *= 2) {
        double t0 = now();

        memset((void *)counts, 0, sizeof(counts));
        stop = 0;
        for (i = 0; i < n; i++)
            pthread_create(&t[i], 0, e_caller, (void *)(intptr_t)i);
        usleep(ms * 1000);
        stop = 1;
        for (i = 0; i < n; i++)
            pthread_join(t[i], 0);
        printf("socks: %d side by side: %.0f bytes a ms\n", n,
               (double)(counts[0] + counts[1] + counts[2] + counts[3]) / (now() - t0));
    }
}

/* ---- q: packet sockets, a raw one and a ping's on a card that goes ---- */

static int q_index(void)
{
    struct ifreq r;
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), i;

    memset(&r, 0, sizeof(r));
    strcpy(r.ifr_name, "tap7");
    i = ioctl(fd, SIOCGIFINDEX, &r) ? 0 : r.ifr_ifindex;
    close(fd);
    return i;
}

static void *q_caller(void *arg)
{
    int i = (int)(intptr_t)arg, kind = i % 3;
    unsigned char b[2048];

    while (!stop) {
        struct sockaddr_ll l;
        struct sockaddr_in a = loop(0);
        struct sockaddr_storage from;
        socklen_t len = sizeof(from);
        struct icmphdr e;
        int fd, turn;

        memset(&l, 0, sizeof(l));
        l.sll_family = AF_PACKET;
        l.sll_protocol = htons(ETH_P_IP);
        l.sll_ifindex = q_index();
        l.sll_halen = 6;
        memset(l.sll_addr, 0xff, 6);
        memset(&e, 0, sizeof(e));
        e.type = ICMP_ECHO;
        if (kind == 0)
            fd = socket(AF_PACKET, SOCK_DGRAM, htons(ETH_P_IP));
        else
            fd = socket(AF_INET, kind == 1 ? SOCK_RAW : SOCK_DGRAM, IPPROTO_ICMP);
        if (fd < 0) {
            fault("socket of kind %d: %s", kind, strerror(errno));
            break;
        }
        if (kind == 0)
            bind(fd, (void *)&l, sizeof(l));
        else
            connect(fd, (void *)&a, sizeof(a));
        for (turn = 0; turn < 8; turn++) {
            ssize_t n;

            memcpy(b, &e, sizeof(e));
            n = kind == 0 ? sendto(fd, b, 100, 0, (void *)&l, sizeof(l))
                          : sendto(fd, b, 64, 0, (void *)&a, sizeof(a));
            count(n > 0 ? 0 : 1);
            getsockname(fd, (void *)&from, &len);
            n = recvfrom(fd, b, sizeof(b), MSG_DONTWAIT | (turn & 1 ? MSG_PEEK : 0), (void *)&from,
                         &len);
            if (n > 0 && from.ss_family != (kind == 0 ? AF_PACKET : AF_INET))
                fault("kind %d: a sender of family %d", kind, from.ss_family);
        }
        close(fd);
    }
    return 0;
}

static void *q_changer(void *arg)
{
    unsigned char b[2048];
    int turn = 0;

    while (!stop) {
        ssize_t n;

        while (w_tap >= 0 && (n = read(w_tap, b, sizeof(b))) > 0) {
            count(3);
            (void)!write(w_tap, b, (size_t)n); /* and back as an arrival */
            if (++turn % 64 == 0)
                break;
        }
        close(w_tap);
        w_tap = w_make();
        count(2);
    }
    return arg;
}

/* ---- x: four threads dial a listener that nobody accepts from, so that some
 * connections end their handshakes when its queue has just filled, and are
 * closed for it ---- */

#define X_THREADS 4
#define X_DIALS   6

static pthread_barrier_t x_turn;
static int x_last;

static void *x_dialer(void *arg)
{
    int i = (int)(intptr_t)arg, lfd = -1, fd[X_DIALS], k;
    char b;

    for (;;) {
        if (i == 0) {
            x_last = stop;
            if (!x_last && (lfd = listener(6970)) < 0)
                fault("listen: %s", strerror(errno));
        }
        pthread_barrier_wait(&x_turn);
        if (x_last)
            return 0;
        for (k = 0; k < X_DIALS; k++) {
            struct sockaddr_in a = loop(6970);

            fd[k] = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
            count(connect(fd[k], (void *)&a, sizeof(a)) && errno != EINPROGRESS ? 1 : 0);
        }
        pthread_barrier_wait(&x_turn);
        for (k = 0; k < X_DIALS; k++) {
            if (recv(fd[k], &b, 1, 0) == 0)
                count(2);
            close(fd[k]);
        }
        if (i == 0) {
            close(lfd);
            count(3);
        }
    }
}

/* ---- z: the streams of s and short connections, to ports that a rule turns
 * into the listeners' and from source ports that another chooses, and datagrams
 * that a third counts ---- */

#define Z_SHIFT 2000
/* A thread's connections. Each stays in the table for two minutes after its
 * end, and Rach2's table holds 2048 of a namespace. */
#define Z_DIALS 300

static unsigned char z_buf[4096];
static int z_len, z_at; /* bytes in z_buf, and where its last message starts */

/* Start a netlink message for nftables, or for the batch around several. */
static void z_message(int type, int flags)
{
    static uint32_t seq;
    int batch = type < 32;
    struct {
        uint32_t len;
        uint16_t type, flags;
        uint32_t seq, port;
        uint8_t family, version;
        uint16_t subsystem;
    } m = {20, (uint16_t)(batch ? type : 0xa00 | type - 32), (uint16_t)flags, ++seq, 0,
           batch ? 0 : AF_INET, 0, batch ? htons(10) : 0};

    memcpy(z_buf + (z_at = z_len), &m, sizeof(m));
    z_len += sizeof(m);
}

/* Add an attribute of `n` bytes, or of none, whose length z_shut sets. Returns
 * where it starts. */
static int z_put(int type, const void *data, int n)
{
    uint16_t head[2] = {(uint16_t)(n + 4), (uint16_t)type};
    int start = z_len;
    uint32_t len;

    memset(z_buf + z_len, 0, (size_t)(n + 7 & ~3));
    memcpy(z_buf + z_len, head, 4);
    if (n)
        memcpy(z_buf + z_len + 4, data, (size_t)n);
    z_len += n + 7 & ~3;
    len = (uint32_t)(z_len - z_at);
    memcpy(z_buf + z_at, &len, 4);
    return start;
}

static void z_shut(int start)
{
    uint16_t len = (uint16_t)(z_len - start);

    memcpy(z_buf + start, &len, 2);
    z_buf[start + 3] |= 0x80;
}

static void z_name(int type, const char *s)
{
    z_put(type, s, (int)strlen(s) + 1);
}

static void z_number(int type, uint32_t v)
{
    v = htonl(v);
    z_put(type, &v, 4);
}

/* A value of `n` bytes, as an immediate's or a comparison's data. */
static void z_value(int type, const void *data, int n)
{
    int start = z_put(type, 0, 0);

    z_put(1, data, n);
    z_shut(start);
}

/* A base chain of the table: at `hook`, 3 for what is sent from here and 4 for
 * what leaves. */
static void z_chain(const char *name, const char *type, int hook, int priority)
{
    int start;

    z_message(32 + 3, 0x401);
    z_name(1, "socks");
    z_name(3, name);
    start = z_put(4, 0, 0);
    z_number(1, (uint32_t)hook);
    z_number(2, (uint32_t)priority);
    z_shut(start);
    z_number(5, 1);
    z_name(7, type);
}

static int z_rule(const char *chain, int flags)
{
    z_message(32 + 6, 0xc01 | flags);
    z_name(1, "socks");
    z_name(2, chain);
    return z_put(4, 0, 0);
}

/* Open an expression's list member and its data. */
static int z_expr[2];

static void z_open(const char *name)
{
    z_expr[0] = z_put(1, 0, 0);
    z_name(1, name);
    z_expr[1] = z_put(2, 0, 0);
}

static void z_close(void)
{
    z_shut(z_expr[1]);
    z_shut(z_expr[0]);
}

/* Go on in the rule for what goes to `port` of `proto` alone. */
static void z_match(int proto, int port)
{
    unsigned char p = (unsigned char)proto;
    uint16_t n = htons(port);

    z_open("meta");
    z_number(1, 1);
    z_number(2, 16);
    z_close();
    z_open("cmp");
    z_number(1, 1);
    z_number(2, 0);
    z_value(3, &p, 1);
    z_close();
    z_open("payload");
    z_number(1, 1);
    z_number(2, 2);
    z_number(3, 2);
    z_number(4, 2);
    z_close();
    z_open("cmp");
    z_number(1, 1);
    z_number(2, 0);
    z_value(3, &n, 2);
    z_close();
}

static void z_load(int reg, int port)
{
    uint16_t n = htons(port);

    z_open("immediate");
    z_number(1, (uint32_t)reg);
    z_value(2, &n, 2);
    z_close();
}

/* Make the table `socks`: a port of a listener's plus Z_SHIFT becomes the
 * listener's, every connection leaves from a port that no program gets by
 * itself, and `count` counts the datagrams to port 7009. Returns the netlink
 * socket, or -1. */
static int z_make(void)
{
    static const int ports[] = {5000, 5001, 5002, 6000};
    int nl = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, 12), i, list, error = -1;
    unsigned char b[512];

    z_len = 0;
    z_message(16, 1);
    z_message(32 + 0, 0x401);
    z_name(1, "socks");
    z_chain("out", "nat", 3, -100);
    z_chain("post", "nat", 4, 100);
    z_chain("count", "filter", 3, 0);
    for (i = 0; i < 4; i++) {
        list = z_rule("out", 0);
        z_match(IPPROTO_TCP, ports[i] + Z_SHIFT);
        z_load(1, ports[i]);
        z_open("nat");
        z_number(1, 1);
        z_number(2, AF_INET);
        z_number(5, 1);
        z_close();
        z_shut(list);
    }
    list = z_rule("post", 0);
    z_load(1, 1024);
    z_load(2, 32767);
    z_open("masq");
    z_number(2, 1);
    z_number(3, 2);
    z_close();
    z_shut(list);
    list = z_rule("count", 4);
    z_match(IPPROTO_UDP, 7009);
    z_open("counter");
    z_close();
    z_shut(list);
    z_message(17, 1);
    if (nl >= 0 && send(nl, z_buf, (size_t)z_len, 0) == z_len && recv(nl, b, sizeof(b), 0) >= 36)
        memcpy(&error, b + 16, 4);
    if (error)
        fault("rules: %d: %s", error, strerror(error < 0 ? -error : errno));
    return nl;
}

/* The packets the rule of `count` has seen, or -1. */
static long z_counted(int nl)
{
    unsigned char b[8192], *p;
    ssize_t n;
    long v = 0;
    int i;

    z_len = 0;
    z_message(32 + 7, 0x301);
    z_name(1, "socks");
    z_name(2, "count");
    send(nl, z_buf, (size_t)z_len, 0);
    n = recv(nl, b, sizeof(b), 0);
    p = n > 0 ? memmem(b, (size_t)n, "counter", 8) : 0;
    if (!p || p + 36 > b + n)
        return -1;
    for (i = 28; i < 36; i++)
        v = v << 8 | p[i];
    return v;
}

static void *z_caller(void *arg)
{
    int i, a, b;
    char c;

    (void)arg;
    for (i = 0; i < Z_DIALS && !stop; i++) {
        double t = now();

        a = dial(6000 + Z_SHIFT);
        if (a < 0) {
            fault("a translated connection: %s", strerror(errno));
            return 0;
        }
        count(now() - t < 500 ? 0 : 1);
        b = accept(c_listen, 0, 0);
        if (send(a, "z", 1, MSG_NOSIGNAL) != 1 || recv(b, &c, 1, 0) != 1 || c != 'z')
            fault("a translated byte: %s", strerror(errno));
        close(a);
        close(b);
    }
    return 0;
}

static void *z_sender(void *arg)
{
    struct sockaddr_in a = loop(7009);
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);

    (void)arg;
    connect(fd, (void *)&a, sizeof(a));
    while (!stop)
        count(send(fd, "z", 1, 0) == 1 ? 0 : 1);
    close(fd);
    return 0;
}

/* ---- w: descriptors of a stream closed under those who share them ---- */

#define W_SLOTS 2

static volatile int w_open[W_SLOTS];

/* Send the descriptor `fd` over the local socket `pair` and take it back: the
 * one received, or -1. */
static int w_passed(const int *pair, int fd)
{
    char c = 0, room[CMSG_SPACE(sizeof(int))] = "";
    struct iovec v = {&c, 1};
    struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = room,
                       .msg_controllen = sizeof(room)};
    struct cmsghdr *h = CMSG_FIRSTHDR(&m);

    h->cmsg_level = SOL_SOCKET;
    h->cmsg_type = SCM_RIGHTS;
    h->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(h), &fd, sizeof(fd));
    if (sendmsg(pair[0], &m, 0) != 1 || recvmsg(pair[1], &m, MSG_CMSG_CLOEXEC) != 1)
        return -1;
    h = CMSG_FIRSTHDR(&m);
    if (!h || h->cmsg_type != SCM_RIGHTS)
        return -1;
    memcpy(&fd, CMSG_DATA(h), sizeof(fd));
    return fd;
}

/* Share a descriptor another thread is about to close, in one of five ways. */
static void *w_sharer(void *arg)
{
    int kind = (int)(intptr_t)arg - W_SLOTS, turn = 0, pair[2];
    int self = (int)syscall(SYS_pidfd_open, getpid(), 0);

    socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair);
    while (!stop) {
        char path[32], name[64];
        int fd = w_open[turn++ % W_SLOTS], got = -1, pid, st;

        if (fd < 0)
            continue;
        switch (kind) {
        case 0:
            got = fcntl(fd, F_DUPFD_CLOEXEC, 100);
            break;
        case 1:
            got = (int)syscall(SYS_pidfd_getfd, self, fd, 0);
            break;
        case 2:
            got = w_passed(pair, fd);
            break;
        case 3:
            snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
            count(readlink(path, name, sizeof(name)) > 0 ? 2 : 3);
            break;
        default:
            pid = fork();
            if (pid == 0)
                _exit(0);
            if (pid < 0 || waitpid(pid, &st, 0) != pid)
                fault("fork beside a close: %s", strerror(errno));
            count(2);
        }
        if (got >= 0) {
            close(got);
            count(2);
        } else if (kind < 3) {
            count(3);
        }
    }
    close(self);
    close(pair[0]);
    close(pair[1]);
    return 0;
}

/* Close one end of a connection by its only descriptor: the other end is told
 * so once every copy the sharers made has gone, and never sooner than a byte
 * sent before. */
static void *w_closer(void *arg)
{
    int i = (int)(intptr_t)arg, lfd = listener(5100 + i);

    while (!stop) {
        int fd = dial(5100 + i), peer = accept4(lfd, 0, 0, SOCK_CLOEXEC);
        struct pollfd p = {peer, POLLIN, 0};
        char b[4];

        if (fd < 0 || peer < 0) {
            fault("a pair to close: %s", strerror(errno));
            break;
        }
        w_open[i] = fd;
        send(fd, "w", 1, MSG_NOSIGNAL);
        if (counts[0] & 1)
            sched_yield();
        w_open[i] = -1;
        if (close(fd))
            fault("a close: %s", strerror(errno));
        if (recv(peer, b, 1, 0) != 1 || poll(&p, 1, 5000) != 1 || recv(peer, b, 1, 0) != 0)
            fault("the peer of a closed stream was not told: %s", strerror(errno));
        close(peer);
        count(0);
    }
    close(lfd);
    return 0;
}

/* The sockets in use by /proc/net/sockstat. */
static int w_used(void)
{
    FILE *f = fopen("/proc/net/sockstat", "r");
    int n = -1;

    if (f) {
        (void)!fscanf(f, "sockets: used %d", &n);
        fclose(f);
    }
    return n;
}

/* ---- j: options judged by a namespace, a card and a group that go ---- */

static volatile int j_fd = -1;

/* A socket of a network namespace whose owner is a user namespace of its own,
 * both of which end with this process. */
static int j_child(void *arg)
{
    (void)arg;
    if (unshare(CLONE_NEWUSER | CLONE_NEWNET))
        return 1;
    j_fd = socket(AF_INET, SOCK_DGRAM, 0);
    return 0;
}

static void *j_namespaces(void *arg)
{
    static char stack[65536] __attribute__((aligned(16)));

    while (!stop) {
        int st, fd, pid = clone(j_child, stack + sizeof(stack), CLONE_VM | CLONE_FILES | SIGCHLD, 0);

        if (pid < 0 || waitpid(pid, &st, 0) != pid || st) {
            fault("a user namespace: %s", strerror(errno));
            break;
        }
        fd = j_fd;
        j_fd = -1;
        usleep(200);
        close(fd);
        count(1);
    }
    return arg;
}

static void *j_cards(void *arg)
{
    while (!stop) {
        int fd = w_make();

        usleep(300);
        close(fd);
        count(1);
    }
    return arg;
}

/* Move this process from one control group to another and remove the first. */
static void *j_groups(void *arg)
{
    int turn = 0;

    while (!stop) {
        char dir[2][32], path[64];
        int fd;

        snprintf(dir[0], sizeof(dir[0]), "/mnt/j%d", turn);
        snprintf(dir[1], sizeof(dir[1]), "/mnt/j%d", ++turn);
        snprintf(path, sizeof(path), "%s/cgroup.procs", dir[1]);
        if (mkdir(dir[1], 0755) || (fd = open(path, O_WRONLY)) < 0 || write(fd, "0", 1) != 1) {
            fault("a move to %s: %s", dir[1], strerror(errno));
            break;
        }
        close(fd);
        if (turn > 1 && rmdir(dir[0]) && !stop) /* a thread that ends stays behind */
            fault("rmdir %s: %s", dir[0], strerror(errno));
        count(1);
    }
    return arg;
}

static void *j_caller(void *arg)
{
    int kind = (int)(intptr_t)arg % 3;

    while (!stop) {
        int one = 1, seven = 7, fd = j_fd, own;
        char name[IFNAMSIZ] = "tap7";
        socklen_t n = sizeof(name);

        if (kind == 0 && fd >= 0) {
            /* root of the first user namespace may, whatever became of these */
            if ((setsockopt(fd, SOL_SOCKET, SO_MARK, &one, sizeof(one)) ||
                 setsockopt(fd, SOL_SOCKET, SO_PRIORITY, &seven, sizeof(seven))) &&
                errno != EBADF && errno != ENOTSOCK)
                fault("a mark: %s", strerror(errno));
            count(0);
        } else if (kind == 1) {
            own = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
            if (!setsockopt(own, SOL_SOCKET, SO_BINDTODEVICE, name, 5)) {
                memset(name, 0, sizeof(name));
                if (!getsockopt(own, SOL_SOCKET, SO_BINDTODEVICE, name, &n)
                        ? n != 5 || strcmp(name, "tap7")
                        : errno != ENODEV)
                    fault("bound to %.15s, %u bytes: %s", name, n, strerror(errno));
                count(2);
            } else if (errno != ENODEV) {
                fault("bind to a card: %s", strerror(errno));
            }
            close(own);
            count(0);
        } else if (kind == 2) {
            own = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
            if (own < 0)
                fault("socket: %s", strerror(errno));
            close(own);
            count(0);
        }
    }
    return 0;
}

/* ---- N: netlink sockets: lookups as a C library makes them, one socket
 * shared by those who ask, read and set options, uevents passed on, a first
 * bind beside a join, namespaces that end, and dumps as addresses change ---- */

#define N_ROUTE   0
#define N_DIAG    4
#define N_UEVENT  15
#define N_GENERIC 16
#define N_ADDRS   8

struct n_head {
    uint32_t len;
    uint16_t type, flags;
    uint32_t seq, port;
};

struct n_name {
    uint16_t family, pad;
    uint32_t port, groups;
};

static int n_socket(int protocol, uint32_t groups, struct n_name *me)
{
    struct n_name a = {AF_NETLINK, 0, 0, groups};
    struct timeval t = {2, 0};
    socklen_t len = sizeof(*me);
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, protocol);

    if (fd < 0 || bind(fd, (void *)&a, sizeof(a)) || getsockname(fd, (void *)me, &len) ||
        len != sizeof(*me) || !me->port || me->groups != groups)
        fault("a netlink socket of %d: port %u: %s", protocol, me->port, strerror(errno));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof(t));
    return fd;
}

/* Send the request `type` with `n` bytes of body on `fd`; 0, or -1. */
static int n_ask(int fd, int type, int flags, uint32_t seq, const void *body, int n)
{
    struct {
        struct n_head h;
        uint8_t body[128];
    } m;

    memset(&m, 0, sizeof(m));
    m.h.len = (uint32_t)(sizeof(m.h) + n);
    m.h.type = (uint16_t)type;
    m.h.flags = (uint16_t)(1 | flags);
    m.h.seq = seq;
    memcpy(m.body, body, (size_t)n);
    return send(fd, &m, m.h.len, 0) == (ssize_t)m.h.len ? 0 : -1;
}

/* Read the answer `seq` to its end, by a peek for each length when `peek`: the
 * messages of `type` in it, or -1. An error message ends one too. */
static int n_answer(int fd, uint32_t seq, uint32_t port, int type, int peek)
{
    static __thread uint8_t b[33000], was[33000];
    int found = 0, k;

    for (;;) {
        ssize_t at, n, n0 = 0;

        if (peek) {
            n0 = recv(fd, was, sizeof(was), MSG_PEEK | MSG_TRUNC);
            if (n0 <= 0)
                return -1;
        }
        n = recv(fd, b, sizeof(b), 0);
        if (n <= 0)
            return -1;
        if (peek && (n != n0 || memcmp(b, was, (size_t)n)))
            fault("a peek of %ld bytes and a read of %ld differ", (long)n0, (long)n);
        for (at = 0; at + 16 <= n;) {
            struct n_head h;

            memcpy(&h, b + at, sizeof(h));
            if (h.len < 16 || (ssize_t)h.len > n - at) {
                fault("a message of %u bytes at %ld of %ld", h.len, (long)at, (long)n);
                return -1;
            }
            if (h.seq != seq || h.port != port)
                fault("an answer to %u at %u, and %u at %u asked", h.seq, h.port, seq, port);
            if (h.type == 3)
                return found;
            if (h.type == 2) {
                memcpy(&k, b + at + 16, 4);
                errno = -k;
                return -1;
            }
            found += h.type == type;
            at += h.len + 3 & ~3u;
        }
    }
}

/* What getaddrinfo does for a name, and a dump of the families and of the TCP
 * sockets, each on a socket of its own, with a second one open beside it. */
static void *n_lookup(void *arg)
{
    uint32_t seq = 1000 * (uint32_t)(intptr_t)arg;

    while (!stop) {
        struct n_name me, other;
        uint8_t body[56] = {0};
        int kind = (int)(++seq % 3), n;
        int fd = n_socket(kind == 0 ? N_ROUTE : kind == 1 ? N_GENERIC : N_DIAG, 0, &me);
        int two = n_socket(kind == 0 ? N_ROUTE : kind == 1 ? N_GENERIC : N_DIAG, 0, &other);

        if (me.port == other.port)
            fault("two sockets have port %u", me.port);
        if (kind == 0) { /* RTM_GETADDR, RTM_NEWADDR */
            n = n_ask(fd, 22, 0x300, seq, body, 1) ? -1 : n_answer(fd, seq, me.port, 20, seq & 1);
        } else if (kind == 1) { /* CTRL_CMD_GETFAMILY, version 2 */
            body[0] = 3;
            body[1] = 2;
            n = n_ask(fd, 16, 0x300, seq, body, 4) ? -1 : n_answer(fd, seq, me.port, 16, seq & 1);
        } else { /* inet_diag_req_v2 of every state */
            body[0] = AF_INET;
            body[1] = IPPROTO_TCP;
            memset(body + 4, 0xff, 4);
            n = n_ask(fd, 20, 0x300, seq, body, 56) ? -1
                                                    : n_answer(fd, seq, me.port, 20, seq & 1);
        }
        if (n < (kind == 2 ? 0 : 1))
            fault("a dump of kind %d found %d: %s", kind, n, strerror(errno));
        count(0);
        close(two);
        close(fd);
    }
    return 0;
}

static int n_one;
static volatile long n_asked, n_got;

/* One socket: each request is answered once, whichever thread reads it. */
static void *n_shared(void *arg)
{
    int kind = (int)(intptr_t)arg;
    uint8_t b[8192], link[16] = {0};
    struct n_name me;
    socklen_t len = sizeof(me);
    uint32_t group = 1, words[2];
    int turn = 0, k;

    link[4] = 1; /* lo's index */
    getsockname(n_one, (void *)&me, &len);
    while (!stop || (kind >= 2 && kind < 4)) {
        if (kind < 2) { /* RTM_GETLINK */
            if (n_asked - n_got > 200) {
                sched_yield();
                continue;
            }
            __sync_add_and_fetch(&n_asked, 1);
            if (n_ask(n_one, 18, 0, 7, link, 16))
                fault("a request on a shared socket: %s", strerror(errno));
            count(0);
        } else if (kind < 4) {
            struct n_head h;
            ssize_t n = recv(n_one, b, sizeof(b), 0);

            if (n < 0 && errno == EAGAIN && stop)
                break;
            if (n < 16) {
                if (n >= 0 || (errno != ENOBUFS && errno != EAGAIN))
                    fault("a read of a shared socket: %ld: %s", (long)n, strerror(errno));
                continue;
            }
            memcpy(&h, b, sizeof(h));
            if (h.seq == 0)
                continue; /* a notification */
            if (h.seq != 7 || h.type != 16 || h.port != me.port || h.len != (uint32_t)n)
                fault("an answer of type %u, seq %u, %u of %ld bytes", h.type, h.seq, h.len,
                      (long)n);
            __sync_add_and_fetch(&n_got, 1);
            count(1);
        } else {
            struct {
                uint16_t code;
                uint8_t jt, jf;
                uint32_t k;
            } all = {6, 0, 0, 0xffffffff};
            struct {
                uint16_t n;
                void *f;
            } prog = {1, &all};
            int size = 60000 + turn % 100;

            k = turn++ & 1 ? 1 : 2; /* join or leave */
            len = sizeof(words);
            words[0] = 0; /* with no group nothing is written */
            if (setsockopt(n_one, 270, k, &group, 4) ||
                getsockopt(n_one, 270, 9, words, &len) ||
                setsockopt(n_one, SOL_SOCKET, SO_RCVBUF, &size, 4) ||
                setsockopt(n_one, SOL_SOCKET, 26, &prog, sizeof(prog)) ||
                setsockopt(n_one, SOL_SOCKET, 27, &size, 4))
                fault("an option of a shared socket: %s", strerror(errno));
            if ((words[0] & 1) != (k == 1))
                fault("groups %x after %s", words[0], k == 1 ? "a join" : "a leave");
            count(2);
        }
    }
    return 0;
}

#define N_UE 2

static int n_ue[N_UE];
static volatile long n_sent, n_taken[N_UE], n_lost;

/* udevd's part: each uevent goes to group 2, with its sender's port and turn. */
static void *n_uevents(void *arg)
{
    struct n_name me, to = {AF_NETLINK, 0, 0, 2};
    uint32_t m[64] = {0};
    int fd = n_socket(N_UEVENT, 0, &me);

    while (!stop) {
        if (n_sent * N_UE - n_taken[0] - n_taken[1] - n_lost > 300) {
            sched_yield();
            continue;
        }
        m[0] = me.port;
        m[1]++;
        __sync_add_and_fetch(&n_sent, 1);
        if (sendto(fd, m, sizeof(m), 0, (void *)&to, sizeof(to)) != sizeof(m))
            fault("a uevent: %s", strerror(errno));
        count(0);
    }
    close(fd);
    return arg;
}

/* Two readers of one of its listeners: the sender's address and ids are those
 * of the datagram they come with. */
static void *n_monitor(void *arg)
{
    int i = ((int)(intptr_t)arg - 2) % N_UE;

    for (;;) {
        char room[64];
        uint32_t m[64];
        struct n_name from;
        struct iovec v = {m, sizeof(m)};
        struct msghdr h = {.msg_name = &from, .msg_namelen = sizeof(from), .msg_iov = &v,
                           .msg_iovlen = 1, .msg_control = room, .msg_controllen = sizeof(room)};
        struct cmsghdr *c;
        ssize_t n = recvmsg(n_ue[i], &h, 0);

        if (n < 0 && errno == EAGAIN && stop)
            return 0;
        if (n < 0 && errno == ENOBUFS)
            __sync_add_and_fetch(&n_lost, 1);
        if (n < 0)
            continue;
        c = CMSG_FIRSTHDR(&h);
        if (n != sizeof(m) || from.port != m[0] || from.groups != 2)
            fault("a uevent of %ld bytes from %x is said to be from %x, groups %x", (long)n, m[0],
                  from.port, from.groups);
        if (!c || c->cmsg_type != 2 || *(int *)(void *)CMSG_DATA(c) != getpid())
            fault("a uevent without its sender's ids");
        __sync_add_and_fetch(&n_taken[i], 1);
        count(1);
    }
}

static pthread_barrier_t n_turn;
static int n_new, n_last;

/* One thread joins a group as another gives the socket its port, by asking for
 * its name or by a first request. */
static void *n_binder(void *arg)
{
    int first = !arg, turn = 0;
    uint32_t group = 5;
    uint8_t link[16] = {0, 0, 0, 0, 1};

    for (;;) {
        struct n_name me;
        socklen_t len = sizeof(me);

        if (first) {
            n_last = stop;
            n_new = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, N_ROUTE);
        }
        pthread_barrier_wait(&n_turn);
        if (n_last) {
            if (first)
                close(n_new);
            return 0;
        }
        if (!first)
            setsockopt(n_new, 270, 1, &group, 4);
        else if (++turn & 1)
            getsockname(n_new, (void *)&me, &len);
        else if (n_ask(n_new, 18, 0, 1, link, 16))
            fault("a request before a bind: %s", strerror(errno));
        pthread_barrier_wait(&n_turn);
        if (first) {
            getsockname(n_new, (void *)&me, &len);
            if (!me.port || me.groups != 16)
                fault("a join beside the first bind: port %u, groups %x", me.port, me.groups);
            close(n_new);
            count(0);
        }
        pthread_barrier_wait(&n_turn);
    }
}

/* A netlink socket of a network namespace of its own, which then has no other
 * holder. */
static int n_child2(void *arg)
{
    if (unshare(CLONE_NEWNET))
        return 1;
    *(int *)arg = socket(AF_NETLINK, SOCK_RAW, N_ROUTE);
    return 0;
}

static void *n_spaces(void *arg)
{
    char *stack = malloc(65536);

    while (!stop) {
        struct n_name me;
        socklen_t len = sizeof(me);
        struct timeval t = {2, 0};
        uint8_t body[16] = {0};
        int fd = -1, st, k, n;
        int pid = clone(n_child2, (void *)((uintptr_t)(stack + 65536) & ~15ul),
                        CLONE_VM | CLONE_FILES | SIGCHLD, &fd);

        if (pid < 0 || waitpid(pid, &st, 0) != pid || st || fd < 0) {
            fault("a network namespace: %s", strerror(errno));
            break;
        }
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof(t));
        getsockname(fd, (void *)&me, &len);
        for (k = 1; k <= 8; k++) { /* RTM_GETLINK: its lo alone */
            n = n_ask(fd, 18, 0x300, (uint32_t)k, body, 16)
                    ? -1
                    : n_answer(fd, (uint32_t)k, me.port, 16, 0);
            if (n != 1)
                fault("a namespace has %d links: %s", n, strerror(errno));
            count(0);
        }
        close(fd);
        count(1);
    }
    free(stack);
    return arg;
}

static int n_card, n_full; /* and the addresses there are with none away */

/* Add or remove 10.8.0.`i`/32 on the card. */
static int n_address(int fd, uint32_t port, int i, int del)
{
    struct {
        uint8_t family, prefix, flags, scope;
        uint32_t index;
        uint16_t len, type;
        uint8_t ip[4];
    } m = {AF_INET, 32, 0, 0, (uint32_t)n_card, 8, 2, {10, 8, 0, (uint8_t)i}};

    if (n_ask(fd, del ? 21 : 20, del ? 4 : 0x604, 9, &m, sizeof(m)))
        return -1;
    errno = 0;
    (void)n_answer(fd, 9, port, 0, 0);
    return errno ? -1 : 0;
}

/* Eight addresses, of which one at a time is away: a dump that finds two too
 * few missed one that was there throughout. */
static void *n_addresses(void *arg)
{
    struct n_name me;
    int fd = n_socket(N_ROUTE, 0, &me), i = 0;

    while (!stop) {
        i = i % N_ADDRS + 1;
        if (n_address(fd, me.port, i, 1) || n_address(fd, me.port, i, 0))
            fault("address %d away and back: %s", i, strerror(errno));
        count(1);
    }
    close(fd);
    return arg;
}

static void *n_dumper(void *arg)
{
    struct n_name me;
    uint8_t family = AF_INET;
    uint32_t seq = 100;
    int fd = n_socket(N_ROUTE, 0, &me);

    while (!stop) {
        int n = n_ask(fd, 22, 0x300, ++seq, &family, 1) ? -1 : n_answer(fd, seq, me.port, 20, 0);

        if (n != n_full && n != n_full - 1)
            fault("a dump found %d addresses of %d or one less", n, n_full);
        count(0);
    }
    close(fd);
    return arg;
}

/* ---- the parts ---- */

static void run(const char *name, int n, void *(*f)(void *), int m, void *(*g)(void *))
{
    pthread_t t[THREADS + 1];
    int i;

    memset((void *)counts, 0, sizeof(counts));
    stop = 0;
    for (i = 0; i < n + m; i++)
        pthread_create(&t[i], 0, i < n ? f : g, (void *)(intptr_t)i);
    pthread_create(&t[i], 0, proc_reader, 0);
    usleep(ms * 1000);
    stop = 1;
    if (f == acceptor) {
        usleep(100000);
        shutdown(c_listen, SHUT_RD);
    }
    for (i = 0; i <= n + m; i++)
        pthread_join(t[i], 0);
    printf("socks: %s: %ld %ld %ld %ld, proc %ld\n", name, counts[0], counts[1], counts[2],
           counts[3], counts[4]);
}

static void ways(char kind)
{
    static const char *const names[] = {
        "a route that goes: sent, refused, changes, frames",
        "an address that goes: sent, refused, changes, frames",
        "a card that goes: sent, refused, changes, frames",
        "a neighbour that changes: sent, refused, changes, frames",
        "a datagram socket that closes: sent, refused, closes, -"};

    w_kind = kind;
    if (kind != 'u')
        w_tap = w_make();
    run(names[strchr(w_kinds, kind) - w_kinds], 3, w_caller, kind == 'u' ? 2 : 1, w_changer);
    if (w_tap >= 0)
        close(w_tap);
    w_tap = -1;
}

static void closes(void)
{
    int i, was = w_used(), is;

    for (i = 0; i < W_SLOTS; i++)
        w_open[i] = -1;
    run("closes under sharers: closed, -, shared, too late", W_SLOTS, w_closer, 5, w_sharer);
    for (i = 0; (is = w_used()) != was && i < 50; i++)
        usleep(100000);
    printf("socks: sockets in use: %d, then %d\n", was, is);
    if (is != was)
        fault("%d sockets are in use, and %d were", is, was);
}

static void options(void)
{
    j_fd = -1;
    run("options as a namespace ends: judged, namespaces", 3, j_caller, 1, j_namespaces);
    run("options as a card goes: judged, cards, bound", 3, j_caller, 1, j_cards);
    if (mount("none", "/mnt", "cgroup2", 0, 0)) {
        fault("cgroup2: %s", strerror(errno));
        return;
    }
    run("sockets as a group goes: made, groups", 3, j_caller, 1, j_groups);
}

static void netlink(void)
{
    struct timeval t = {0, 300000};
    struct n_name me;
    int i, on = 1;

    run("netlink lookups", 4, n_lookup, 0, 0);
    n_asked = n_got = 0;
    n_one = n_socket(N_ROUTE, 0, &me);
    setsockopt(n_one, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof(t));
    run("a shared netlink socket: asked, answered, options", 5, n_shared, 0, 0);
    close(n_one);
    if (n_asked != n_got)
        fault("%ld requests had %ld answers", n_asked, n_got);
    n_sent = n_lost = 0;
    for (i = 0; i < N_UE; i++) {
        n_taken[i] = 0;
        n_ue[i] = n_socket(N_UEVENT, 2, &me);
        setsockopt(n_ue[i], SOL_SOCKET, SO_RCVTIMEO, &t, sizeof(t));
        setsockopt(n_ue[i], SOL_SOCKET, SO_PASSCRED, &on, sizeof(on));
    }
    run("uevents passed on: sent, taken", 2, n_uevents, 2 * N_UE, n_monitor);
    for (i = 0; i < N_UE; i++) {
        close(n_ue[i]);
        if (!n_lost && n_taken[i] != n_sent)
            fault("%ld uevents, and a listener took %ld", n_sent, n_taken[i]);
    }
    pthread_barrier_init(&n_turn, 0, 2);
    run("joins beside the first bind", 2, n_binder, 0, 0);
    w_tap = w_make();
    n_card = q_index();
    run("sockets of namespaces that end: dumps, ends", 4, n_spaces, 0, 0);
    close(w_tap);
    w_tap = w_make();
    n_card = q_index();
    i = n_socket(N_ROUTE, 0, &me);
    for (on = 1; on <= N_ADDRS; on++)
        if (n_address(i, me.port, on, 0))
            fault("address %d: %s", on, strerror(errno));
    n_full = n_ask(i, 22, 0x300, 50, "\2", 1) ? -1 : n_answer(i, 50, me.port, 20, 0);
    if (n_full <= N_ADDRS)
        fault("%d addresses of %d", n_full, N_ADDRS + 1);
    close(i);
    run("dumps as addresses change: dumps, changes", 3, n_dumper, 1, n_addresses);
    close(w_tap);
    w_tap = -1;
}

static void grams(void)
{
    struct timeval t = {0, 100000};
    pthread_t r[2 * GRAMS + 1];
    int i;

    for (i = 0; i < GRAMS; i++) {
        struct sockaddr_in a4 = loop(6910 + i);
        struct sockaddr_in6 a6 = o_addr(i);
        int six = i == 1;

        o_seq[i] = 0;
        o_in[i] = socket(six ? AF_INET6 : AF_INET, SOCK_DGRAM, 0);
        if (bind(o_in[i], six ? (void *)&a6 : (void *)&a4, six ? sizeof(a6) : sizeof(a4)))
            fault("bind of %d: %s", i, strerror(errno));
        setsockopt(o_in[i], SOL_SOCKET, SO_RCVTIMEO, &t, sizeof(t));
    }
    memset(o_taken, 0, sizeof(o_taken));
    stop = 0;
    for (i = 0; i < 2 * GRAMS; i++)
        pthread_create(&r[i], 0, o_reader, (void *)(intptr_t)i);
    pthread_create(&r[i], 0, o_asker, 0);
    run("datagrams: sent, taken, peeked, asked", 2 * GRAMS, o_sender, 0, 0);
    for (i = 0; i <= 2 * GRAMS; i++)
        pthread_join(r[i], 0);
    for (i = 0; i < GRAMS; i++)
        close(o_in[i]);
}

/* TCP's counters of loss and waits, since the start. */
static void netstat(void)
{
    static const char *const want[] = {"TCPTimeouts", "TCPBacklogDrop", "TCPSynRetrans",
                                       "TCPFastRetrans", "TCPAbortOnData", "TCPAbortOnTimeout"};
    static char l[2][8192];
    FILE *f = fopen("/proc/net/netstat", "r");

    while (f && fgets(l[0], sizeof(l[0]), f) && fgets(l[1], sizeof(l[1]), f)) {
        char *n, *v, *ns, *vs;

        for (n = strtok_r(l[0], " \n", &ns), v = strtok_r(l[1], " \n", &vs); n && v;
             n = strtok_r(0, " \n", &ns), v = strtok_r(0, " \n", &vs))
            for (int i = 0; i < 6; i++)
                if (!strcmp(n, want[i]))
                    printf("socks: %s %s\n", n, v);
    }
    if (f)
        fclose(f);
}

static void part(char c)
{
    switch (c) {
    case 's':
        run("streams, KB", 3, stream, 0, 0);
        break;
    case 'c':
        c_listen = listener(6000);
        fcntl(c_listen, F_SETFL, O_NONBLOCK);
        run("connect and close, -, accepted, connected, refused", 3, acceptor, 5, connector);
        close(c_listen);
        break;
    case 'l':
        run("listeners, accepted, connected, refused", 1, churn, 4, chaser);
        break;
    case 'f':
        run("shared sockets", 4, sharer, 0, 0);
        netstat();
        break;
    case 'v':
        vectors();
        break;
    case 'p':
        memset((void *)counts, 0, sizeof(counts));
        pages();
        break;
    case 'n':
        memset((void *)counts, 0, sizeof(counts));
        namespaces();
        break;
    case 'd':
        d_tun = d_make();
        run("a card that goes: connections, datagrams, accepted, breaks", 6, card, 0, 0);
        close(d_tun);
        break;
    case 'g':
    case 'a':
    case 'k':
    case 'h':
    case 'u':
        ways(c);
        break;
    case 'r':
        rate();
        break;
    case 't':
        amount(10000, 0);
        break;
    case 'b':
        amount(0, 100L << 20);
        break;
    case 'i':
        gram_trips(10000);
        break;
    case 'o':
        grams();
        break;
    case 'm':
        m_page = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        run("a buffer that goes: sent, failed, received, changes", 4, m_caller, 1, m_taker);
        break;
    case 'y':
        run("sent to itself: tries, no datagram, no connection, no byte", 4, y_caller, 0, 0);
        if (counts[1] || counts[2] || counts[3])
            fault("what a thread sent to itself was not there");
        break;
    case 'e':
        each();
        break;
    case 'x':
        pthread_barrier_init(&x_turn, 0, X_THREADS);
        run("a full accept queue: begun, refused, closed for it, listeners", X_THREADS, x_dialer, 0,
            0);
        break;
    case 'z': {
        struct sockaddr_in a = loop(7009);
        int nl = z_make(), fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        long n;

        shift = Z_SHIFT;
        run("translated streams, KB", 3, stream, 0, 0);
        shift = 0;
        c_listen = listener(6000);
        run("translated connections: made, late", 4, z_caller, 0, 0);
        close(c_listen);
        bind(fd, (void *)&a, sizeof(a));
        run("counted datagrams: sent, refused", 4, z_sender, 0, 0);
        n = z_counted(nl);
        printf("socks: counted: %ld\n", n);
        if (n < counts[0] || n > counts[0] + counts[1])
            fault("a rule counted %ld datagrams of %ld", n, counts[0]);
        close(fd);
        close(nl);
        break;
    }
    case 'w':
        closes();
        break;
    case 'j':
        options();
        break;
    case 'N':
        netlink();
        break;
    case 'q':
        w_tap = w_make();
        run("packet sockets on a card that goes: sent, refused, changes, frames", 6, q_caller, 1,
            q_changer);
        close(w_tap);
        w_tap = -1;
        break;
    default:
        break;
    }
}

static void *watch(void *arg)
{
    (void)arg;
    for (;;) {
        long was = counts[0] + counts[1] + counts[2] + counts[3] + counts[4];

        sleep(20);
        if (was == counts[0] + counts[1] + counts[2] + counts[3] + counts[4] && !stop) {
            printf("socks: FAULT: nothing moved for 20 s\n");
            reboot(RB_POWER_OFF);
        }
    }
}

int main(void)
{
    char line[1024] = "", cases[32] = "sclfr", *p;
    struct ifreq r;
    pthread_t t;
    int fd;

    mount("proc", "/proc", "proc", 0, 0);
    mount("sys", "/sys", "sysfs", 0, 0);
    mount("debugfs", "/sys/kernel/debug", "debugfs", 0, 0);
    mount("dev", "/dev", "devtmpfs", 0, 0);
    setvbuf(stdout, 0, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);
    fd = open("/proc/cmdline", O_RDONLY);
    (void)!read(fd, line, sizeof(line) - 1);
    close(fd);
    if ((p = strstr(line, "so.cases=")))
        sscanf(p, "so.cases=%31[a-zA-Z]", cases);
    if ((p = strstr(line, "so.ms=")))
        ms = atoi(p + 6);
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&r, 0, sizeof(r));
    strcpy(r.ifr_name, "lo");
    r.ifr_flags = IFF_UP | IFF_LOOPBACK | IFF_RUNNING;
    ioctl(fd, SIOCSIFFLAGS, &r);
    close(fd);
    pthread_create(&t, 0, watch, 0);
    for (p = cases; *p; p++) {
        double t0 = now();

        calls("");
        part(*p);
        if (*p != 't' && *p != 'b' && *p != 'i')
            calls(cases);
        printf("socks: part %c: %.0f ms\n", *p, now() - t0);
    }
    printf("socks: done, %ld faults\n", faults);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
