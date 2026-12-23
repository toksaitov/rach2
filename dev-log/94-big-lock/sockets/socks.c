/*
 * socks.c: TCP over loopback as process 1 of a small guest, on Rach2 and on
 * Linux: streams whose bytes are checked, connections opened, accepted, closed
 * and reset beside each other, a listener that comes and goes, descriptors
 * shared by threads, vectors of two writers on one socket, a receive onto pages
 * of a file, a network namespace that ends under its sockets, a card, an
 * address and a route that go under traffic, and readers of /proc/net/tcp
 * beside all of it.
 *
 * so.cases=LETTERS on the kernel's line picks the parts (`parts`), and
 * so.ms=N how long each runs. Ends with "socks: done, N faults".
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/tcp.h>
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

        a.fd = dial(5000 + i);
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
    case 'r':
        rate();
        break;
    default:
        break;
    }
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
        sscanf(p, "so.cases=%31[a-z]", cases);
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
        calls(cases);
        printf("socks: part %c: %.0f ms\n", *p, now() - t0);
    }
    printf("socks: done, %ld faults\n", faults);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
