/*
 * wlstress.c: radios that come and go through /dev/wsim while other threads
 * bring their interfaces up and down, scan and read through nl80211, turn the
 * switch and send, for ../sockets.md's mutex of the wireless stations. It
 * reports a thread that made nothing for 5 s, and at the end brings a new radio
 * up and scans with it.
 *
 * wlstress SECONDS, as root. Ends with "wlstress: result: done" or "stuck".
 */
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define THREADS 9
static volatile int stop, count[THREADS], errs[THREADS][140];
static volatile unsigned beat[THREADS];
static int family;
struct nl {
    int fd;
    unsigned seq;
};
static void put16(uint8_t *p, unsigned v)
{
    memcpy(p, &(uint16_t){v}, 2);
}
static void put32(uint8_t *p, unsigned v)
{
    memcpy(p, &(uint32_t){v}, 4);
}
static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
static void nap(unsigned *seed, int us)
{
    usleep(rand_r(seed) % us);
}
static int nl_open(struct nl *n)
{
    struct {
        uint16_t f, pad;
        uint32_t pid, g;
    } a = {16, 0, 0, 0};
    n->fd = socket(16, SOCK_RAW | SOCK_CLOEXEC, 16);
    n->seq = 1;
    return n->fd < 0 || bind(n->fd, (void *)&a, 12) ? -1 : 0;
}
/* Send one request and read its answers; the ack's errno, or 0. */
static int ask(struct nl *n, int type, int cmd, int dump, const uint8_t *attr, unsigned len,
               int *id)
{
    static __thread uint8_t b[65536];
    uint8_t q[512];
    unsigned m = 20 + len;
    memset(q, 0, sizeof q);
    put32(q, m);
    put16(q + 4, type);
    put16(q + 6, 1 | (dump ? 0x300 : 4));
    put32(q + 8, ++n->seq);
    q[16] = cmd;
    q[17] = 1;
    memcpy(q + 20, attr, len);
    if (send(n->fd, q, m, 0) < 0)
        return errno;
    for (;;) {
        int got = recv(n->fd, b, sizeof b, 0), o = 0;
        if (got < 0) {
            if (errno == EINTR || errno == ENOBUFS)
                continue;
            return errno;
        }
        while (o + 16 <= got) {
            uint32_t l;
            uint16_t t;
            int32_t e;
            memcpy(&l, b + o, 4);
            memcpy(&t, b + o + 4, 2);
            if (t == 2) {
                memcpy(&e, b + o + 16, 4);
                return -e;
            }
            if (t == 3)
                return 0;
            if (id) {
                unsigned p = o + 20;
                while (p + 4 <= o + l) {
                    uint16_t al, at;
                    memcpy(&al, b + p, 2);
                    memcpy(&at, b + p + 2, 2);
                    if (al < 4)
                        break;
                    if (at == 1)
                        memcpy(id, b + p + 4, 2);
                    p += (al + 3) & ~3u;
                }
            }
            o += (l + 3) & ~3u;
        }
    }
}
static unsigned a32(uint8_t *a, unsigned o, unsigned t, unsigned v)
{
    put16(a + o, 8);
    put16(a + o + 2, t);
    put32(a + o + 4, v);
    return o + 8;
}
static void tally(int me, int rc)
{
    count[me]++;
    beat[me]++;
    if (rc > 0 && rc < 140)
        errs[me][rc]++;
}
static int updown(int s, const char *name, int up)
{
    struct ifreq r;
    memset(&r, 0, sizeof r);
    strcpy(r.ifr_name, name);
    if (ioctl(s, SIOCGIFFLAGS, &r))
        return errno;
    if (up)
        r.ifr_flags |= IFF_UP;
    else
        r.ifr_flags &= ~IFF_UP;
    return ioctl(s, SIOCSIFFLAGS, &r) ? errno : 0;
}
/* The names and indexes of the wlan interfaces now, at most 4. */
static int wlans(struct ifreq *out)
{
    struct if_nameindex *l = if_nameindex(), *i;
    int n = 0;
    if (!l)
        return 0;
    for (i = l; i->if_index && n < 4; i++)
        if (!strncmp(i->if_name, "wlan", 4)) {
            strcpy(out[n].ifr_name, i->if_name);
            out[n++].ifr_ifindex = i->if_index;
        }
    if_freenameindex(l);
    return n;
}
/* 0, 1: a radio is opened, read for a while, answered and closed. */
static void *radio(void *arg)
{
    int me = (long)arg;
    unsigned seed = me + 1;
    uint8_t rec[4096];
    while (!stop) {
        int fd = open("/dev/wsim", O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            tally(me, errno);
            nap(&seed, 2000);
            continue;
        }
        double end = now() + (20000 + rand_r(&seed) % 80000) / 1e6;
        while (!stop && now() < end) {
            struct pollfd p = {fd, POLLIN, 0};
            if (poll(&p, 1, 5) > 0) {
                int n = read(fd, rec, sizeof rec);
                if (n > 0 && rand_r(&seed) % 2)
                    (void)!write(fd, rec, n);
            }
        }
        close(fd);
        tally(me, 0);
        nap(&seed, 1000);
    }
    return 0;
}
/* 2, 3: the interfaces go up and down. */
static void *flags(void *arg)
{
    int me = (long)arg, s = socket(AF_INET, SOCK_DGRAM, 0);
    unsigned seed = me + 7;
    struct ifreq w[4];
    while (!stop) {
        int n = wlans(w);
        if (n)
            tally(me, updown(s, w[rand_r(&seed) % n].ifr_name, rand_r(&seed) % 4 != 0));
        nap(&seed, 1500);
    }
    return 0;
}
/* 4, 5, 6: nl80211's requests. */
static void *requests(void *arg)
{
    int me = (long)arg;
    unsigned seed = me + 31;
    struct ifreq w[4];
    struct nl nl;
    uint8_t a[256];
    if (nl_open(&nl)) {
        perror("netlink");
        return 0;
    }
    while (!stop) {
        int n = wlans(w);
        unsigned o = 0, k = rand_r(&seed) % 9;
        if (!n) {
            nap(&seed, 1000);
            continue;
        }
        o = a32(a, o, 3, w[rand_r(&seed) % n].ifr_ifindex);
        if (k <= 3) {
            put16(a + o, 8);
            put16(a + o + 2, 45);
            put16(a + o + 4, 4);
            put16(a + o + 6, 1);
            o += 8;
            tally(me, ask(&nl, family, 33, 0, a, o, 0));
        } else if (k == 4)
            tally(me, ask(&nl, family, 32, 1, a, o, 0));
        else if (k == 5)
            tally(me, ask(&nl, family, 5, 1, a, 0, 0));
        else if (k == 6)
            tally(me, ask(&nl, family, 114, 0, a, o, 0));
        else if (k == 7) {
            put16(a + o, 6);
            put16(a + o + 2, 54);
            put16(a + o + 4, 3);
            put16(a + o + 6, 0);
            o += 8;
            tally(me, ask(&nl, family, 48, 0, a, o, 0));
        } else
            tally(me, ask(&nl, family, 1, 1, a, 0, 0));
    }
    return 0;
}
/* 7: the switch of every radio. */
static void *rfkill(void *arg)
{
    int me = (long)arg, fd = open("/dev/rfkill", O_RDWR | O_NONBLOCK);
    unsigned seed = me + 99;
    while (!stop) {
        uint8_t e[8] = {0, 0, 0, 0, 1, 3, rand_r(&seed) % 3 == 0, 0};
        tally(me, write(fd, e, 8) == 8 ? 0 : errno);
        while (read(fd, e, 8) > 0) {
        }
        nap(&seed, 20000);
    }
    {
        uint8_t e[8] = {0, 0, 0, 0, 1, 3, 0, 0};
        (void)!write(fd, e, 8);
    }
    return 0;
}
/* 8: EAPOL frames sent on whatever is there. */
static void *sender(void *arg)
{
    int me = (long)arg, p = socket(17, SOCK_RAW, 0x8e88);
    unsigned seed = me + 5;
    struct ifreq w[4];
    uint8_t f[64] = {2, 0, 0, 0, 0, 1, 2, 0, 0, 0, 0, 2, 0x88, 0x8e};
    while (!stop) {
        int n = wlans(w), i;
        struct {
            uint16_t f, proto;
            int32_t ifi;
            uint16_t h;
            uint8_t t, l, a[8];
        } to = {17, 0x8e88, 0, 0, 0, 6, {2, 0, 0, 0, 0, 1}};
        if (n) {
            to.ifi = w[rand_r(&seed) % n].ifr_ifindex;
            for (i = 0; i < 20; i++)
                tally(me, sendto(p, f, 64, 0, (void *)&to, sizeof to) < 0 ? errno : 0);
        }
        nap(&seed, 500);
    }
    return 0;
}
static void show(const char *path, const char *want, int most)
{
    char l[400];
    FILE *f = fopen(path, "r");
    if (!f) {
        printf("wlstress: no %s\n", path);
        return;
    }
    while (most && fgets(l, sizeof l, f))
        if (!want || strstr(l, want)) {
            printf("%s: %s", path, l);
            most--;
        }
    fclose(f);
}
int main(int argc, char **argv)
{
    void *(*fn[THREADS])(void *) = {radio,    radio,    flags,  flags, requests,
                                    requests, requests, rfkill, sender};
    double secs = argc > 1 ? atof(argv[1]) : 10, end;
    pthread_t t[THREADS];
    long i;
    int e, stuck = 0;
    unsigned last[THREADS];
    struct nl nl;
    uint8_t a[64];
    setvbuf(stdout, 0, _IOLBF, 0);
    nl_open(&nl);
    put16(a, 12);
    put16(a + 2, 2);
    memcpy(a + 4, "nl80211", 8);
    e = ask(&nl, 16, 3, 0, a, 12, &family);
    printf("wlstress: family %d error %d\n", family, e);
    show("/sys/kernel/debug/bkl/calls", "kwlan", 9);
    for (i = 0; i < THREADS; i++)
        pthread_create(&t[i], 0, fn[i], (void *)i);
    end = now() + secs;
    while (now() < end) {
        for (i = 0; i < THREADS; i++)
            last[i] = beat[i];
        sleep(5);
        for (i = 0; i < THREADS; i++)
            if (beat[i] == last[i]) {
                printf("wlstress: thread %ld made nothing for 5 s\n", i);
                stuck++;
            }
    }
    stop = 1;
    if (!stuck)
        for (i = 0; i < THREADS; i++)
            pthread_join(t[i], 0);
    for (i = 0; i < THREADS; i++) {
        printf("wlstress: thread %ld: %d calls", i, count[i]);
        for (e = 1; e < 140; e++)
            if (errs[i][e])
                printf(" %s:%d", strerror(e), errs[i][e]);
        printf("\n");
    }
    /* and it still works: a new radio comes up and scans */
    if (!stuck) {
        int fd = open("/dev/wsim", O_RDWR | O_NONBLOCK), s = socket(AF_INET, SOCK_DGRAM, 0), n, u,
            sc;
        struct ifreq w[4];
        unsigned o;
        n = wlans(w);
        u = n ? updown(s, w[0].ifr_name, 1) : -1;
        o = a32(a, 0, 3, n ? w[0].ifr_ifindex : 0);
        put16(a + o, 8);
        put16(a + o + 2, 45);
        put16(a + o + 4, 4);
        put16(a + o + 6, 1);
        o += 8;
        sc = ask(&nl, family, 33, 0, a, o, 0);
        sleep(4);
        {
            uint8_t rec[4096];
            int frames = 0;
            while (read(fd, rec, sizeof rec) > 0)
                frames++;
            printf("wlstress: after: %d radio, up %d, scan %d, %d frames sent\n", n, u, sc, frames);
        }
        close(fd);
    }
    show("/sys/kernel/debug/bkl/calls", "kwlan", 9);
    show("/sys/kernel/debug/bkl/calls", 0, 1);
    show("/proc/lockdep", "wlan", 20);
    show("/proc/lockdep_stats", 0, 30);
    printf("wlstress: result: %s\n", stuck ? "stuck" : "done");
    return stuck != 0;
}
