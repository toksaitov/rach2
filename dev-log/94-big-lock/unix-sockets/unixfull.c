/*
 * unixfull.c: process 1 of a guest: datagram writers that wait for room in a
 * full receiver, by poll, by epoll and asleep in a send, and what wakes them.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define WRITERS 4
#define EACH    20000

static int w, lost;
static long result;
static int error, took;

static long ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void nap(int n)
{
    struct timespec t;

    t.tv_sec = 0;
    t.tv_nsec = (long)n * 1000000;
    nanosleep(&t, NULL);
}

static int dgram(const char *bound, const char *to)
{
    struct sockaddr_un a;
    int s = socket(AF_UNIX, SOCK_DGRAM, 0), i;

    for (i = 0; i < 2; i++) {
        const char *name = i ? to : bound;

        if (!name) continue;
        memset(&a, 0, sizeof(a));
        a.sun_family = AF_UNIX;
        strcpy(a.sun_path + 1, name);
        if ((i ? connect : bind)(s, (struct sockaddr *)&a, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + strlen(name)))) {
            printf("full: FAIL: %s %s: %s\n", i ? "connect" : "bind", name, strerror(errno));
        }
    }
    return s;
}

static int fill(int s)
{
    int n = 0;

    while (send(s, "x", 1, MSG_DONTWAIT) == 1) n++;
    return n;
}

static int room(int s, int limit)
{
    struct pollfd p = {0};

    p.fd = s;
    p.events = POLLOUT;
    return poll(&p, 1, limit) == 1 && (p.revents & POLLOUT);
}

static void *poller(void *arg)
{
    long at = ms();

    (void)arg;
    result = room(w, 1000);
    took = (int)(ms() - at);
    return NULL;
}

static void *asleep(void *arg)
{
    long at = ms();

    (void)arg;
    result = send(w, "y", 1, MSG_NOSIGNAL);
    error = errno;
    took = (int)(ms() - at);
    return NULL;
}

static void row(const char *what, int good)
{
    printf("full: %-48s %s: result %ld after %d ms\n", what, good ? "ok" : "WRONG", result, took);
}

static void *writer(void *arg)
{
    int s = dgram(NULL, "many"), i = 0;

    (void)arg;
    while (i < EACH) {
        if (send(s, "z", 1, MSG_DONTWAIT) == 1) {
            i++;
        } else if (errno != EAGAIN) {
            printf("full: FAIL: send: %s\n", strerror(errno));
            break;
        } else if (!room(s, 3000)) {
            __sync_fetch_and_add(&lost, 1);
        }
    }
    close(s);
    return NULL;
}

/* On the lock checker's kernel, what it has to say. */
static void checker(void)
{
    static char b[8192];
    int fd = open("/proc/lockdep_stats", O_RDONLY);
    ssize_t n = fd < 0 ? 0 : read(fd, b, sizeof(b) - 1);

    if (n > 0) {
        b[n] = '\0';
        printf("checker:\n%s", b);
    }
    if (fd >= 0) close(fd);
}

int main(void)
{
    pthread_t t[WRITERS];
    struct epoll_event ev = {0}, got;
    int r, r2, ep, i, n;
    long at;
    char b;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    mount("proc", "/proc", "proc", 0, NULL);
    signal(SIGPIPE, SIG_IGN);
    r = dgram("one", NULL);
    r2 = dgram("two", NULL);
    w = dgram(NULL, "one");
    n = fill(w);
    printf("full: %d datagrams fill a receiver\n", n);
    result = room(w, 0);
    row("a poll at a full receiver finds no room", result == 0);

    pthread_create(&t[0], NULL, poller, NULL);
    nap(30);
    (void)!recv(r, &b, 1, 0);
    pthread_join(t[0], NULL);
    row("a receive wakes a poll", result == 1 && took < 500);

    fill(w);
    pthread_create(&t[0], NULL, asleep, NULL);
    nap(30);
    (void)!recv(r, &b, 1, 0);
    pthread_join(t[0], NULL);
    row("a receive wakes a send", result == 1 && took < 500);

    ep = epoll_create1(0);
    ev.events = EPOLLOUT | EPOLLET;
    epoll_ctl(ep, EPOLL_CTL_ADD, w, &ev);
    fill(w);
    while (epoll_wait(ep, &got, 1, 0) == 1) {
    }
    (void)!recv(r, &b, 1, 0);
    result = epoll_wait(ep, &got, 1, 500);
    row("a receive wakes an edge-triggered epoll", result == 1);
    close(ep);

    fill(w);
    pthread_create(&t[0], NULL, poller, NULL);
    nap(30);
    {
        struct sockaddr_un a;

        memset(&a, 0, sizeof(a));
        a.sun_family = AF_UNIX;
        strcpy(a.sun_path + 1, "two");
        connect(w, (struct sockaddr *)&a, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 4));
    }
    pthread_join(t[0], NULL);
    row("a connect to an empty receiver wakes a poll", result == 1 && took < 500);

    fill(w);
    pthread_create(&t[0], NULL, poller, NULL);
    nap(30);
    close(r2);
    pthread_join(t[0], NULL);
    row("the receiver's end wakes a poll", result == 1 && took < 500);
    result = send(w, "x", 1, MSG_NOSIGNAL);
    row("and the send after it is refused", result == -1 && errno == ECONNREFUSED);
    close(w);

    w = dgram(NULL, "one");
    fill(w);
    pthread_create(&t[0], NULL, asleep, NULL);
    nap(30);
    close(r);
    pthread_join(t[0], NULL);
    row("the receiver's end wakes a send", result == -1 && error == ECONNREFUSED && took < 500);
    close(w);

    r = dgram("many", NULL);
    at = ms();
    for (i = 0; i < WRITERS; i++) pthread_create(&t[i], NULL, writer, NULL);
    for (i = 0; i < WRITERS * EACH; i++) {
        if (recv(r, &b, 1, 0) != 1) break;
    }
    for (n = 0; n < WRITERS; n++) pthread_join(t[n], NULL);
    result = i;
    took = (int)(ms() - at);
    row("four writers that poll one receiver, no wake lost", i == WRITERS * EACH && lost == 0);
    if (lost) printf("full: %d wakes lost\n", lost);
    checker();
    puts("unixfull: done");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
