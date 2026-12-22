/* Measure ready polls and empty receives on a connected IPv4 TCP socket. */
#define _GNU_SOURCE
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static atomic_int stop;
static atomic_int ready;

/** Report a failed operation and end the measurement. */
static void fail(const char *what)
{
    perror(what);
    exit(1);
}

/** Keep one other processor making calls on an independent socket. */
static void *other(void *unused)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr;
    socklen_t len;

    (void)unused;
    if (fd < 0)
        fail("socket");
    atomic_fetch_add(&ready, 1);
    while (!atomic_load(&stop)) {
        len = sizeof(addr);
        if (getsockname(fd, (struct sockaddr *)&addr, &len) < 0)
            fail("getsockname");
        syscall(SYS_getpid);
    }
    close(fd);
    return NULL;
}

/** Convert a monotonic time to seconds. */
static double seconds(struct timespec t)
{
    return t.tv_sec + t.tv_nsec / 1e9;
}

/** Convert a CPU time to seconds. */
static double cpu(struct timeval t)
{
    return t.tv_sec + t.tv_usec / 1e6;
}

/** Measure one loop of ready polls, empty receives or both. */
int main(int argc, char **argv)
{
    struct sockaddr_in addr = {0};
    socklen_t len = sizeof(addr);
    struct pollfd p;
    struct timespec first, last;
    struct rusage before, after;
    pthread_t threads[3];
    int listener, peer, fd, i, others;
    unsigned long n, k;
    char byte;

    if (argc != 4 || (strcmp(argv[1], "poll") && strcmp(argv[1], "recv") &&
        strcmp(argv[1], "pair"))) {
        fprintf(stderr, "usage: socket-calls poll|recv|pair iterations other-threads\n");
        return 2;
    }
    n = strtoul(argv[2], NULL, 10);
    others = atoi(argv[3]);
    if (!n || (others != 0 && others != 3))
        return 2;
    listener = socket(AF_INET, SOCK_STREAM, 0);
    fd = socket(AF_INET, SOCK_STREAM, 0);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (listener < 0 || fd < 0 || bind(listener, (struct sockaddr *)&addr, len) < 0 ||
        listen(listener, 1) < 0 || getsockname(listener, (struct sockaddr *)&addr, &len) < 0 ||
        connect(fd, (struct sockaddr *)&addr, len) < 0)
        fail("connect");
    peer = accept(listener, NULL, NULL);
    if (peer < 0)
        fail("accept");
    p.fd = fd;
    p.events = POLLOUT;
    for (i = 0; i < others; i++)
        if (pthread_create(&threads[i], NULL, other, NULL))
            fail("pthread_create");
    while (atomic_load(&ready) < others)
        sched_yield();
    pthread_setname_np(pthread_self(), "socket-study");
    if (getrusage(RUSAGE_THREAD, &before) || clock_gettime(CLOCK_MONOTONIC, &first))
        fail("clock");
    for (k = 0; k < n; k++) {
        if (strcmp(argv[1], "recv")) {
            if (syscall(SYS_poll, &p, 1, 1) != 1 || p.revents != POLLOUT)
                fail("poll");
        }
        if (strcmp(argv[1], "poll")) {
            if (syscall(SYS_recvfrom, fd, &byte, 1, MSG_DONTWAIT, NULL, NULL) != -1 ||
                errno != EAGAIN)
                fail("recvfrom");
        }
    }
    if (clock_gettime(CLOCK_MONOTONIC, &last) || getrusage(RUSAGE_THREAD, &after))
        fail("clock");
    atomic_store(&stop, 1);
    for (i = 0; i < others; i++)
        pthread_join(threads[i], NULL);
    printf("socket-study %s %d %lu elapsed %.6f user %.6f system %.6f\n",
           argv[1], others, n, seconds(last) - seconds(first),
           cpu(after.ru_utime) - cpu(before.ru_utime),
           cpu(after.ru_stime) - cpu(before.ru_stime));
    close(peer);
    close(fd);
    close(listener);
    return 0;
}
