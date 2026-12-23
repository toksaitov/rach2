/*
 * unixnames.c: process 1 of a guest: the time of what finds a Unix socket by
 * its name or its number, with no other socket and with a thousand idle ones,
 * by one thread and by eight; and that a name has one owner at a time.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define TIMES 4000

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}

static socklen_t address(struct sockaddr_un *a, const char *name, int hidden)
{
    memset(a, 0, sizeof(*a));
    a->sun_family = AF_UNIX;
    strcpy(a->sun_path + hidden, name);
    return (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(name) + 1);
}

static void bad(const char *what)
{
    printf("names: FAIL: %s: %s\n", what, strerror(errno));
}

static void make(int me)
{
    (void)me;
    close(socket(AF_UNIX, SOCK_STREAM, 0));
}

static void name(int me)
{
    struct sockaddr_un a;
    char n[16];
    socklen_t len;
    int s = socket(AF_UNIX, SOCK_STREAM, 0);

    snprintf(n, sizeof(n), "name%d", me);
    len = address(&a, n, 1);
    if (bind(s, (struct sockaddr *)&a, len)) bad("bind");
    close(s);
}

static int hidden, servers[8];

static void reach(int me)
{
    struct sockaddr_un a;
    char n[32];
    socklen_t len;
    int c = socket(AF_UNIX, SOCK_STREAM, 0), s;

    snprintf(n, sizeof(n), "/tmp/server%d", me);
    len = address(&a, n, hidden);
    if (connect(c, (struct sockaddr *)&a, len)) bad("connect");
    s = accept(servers[me], NULL, NULL);
    if (s < 0) bad("accept");
    close(s);
    close(c);
}

static void (*work)(int);
static void *many(void *arg)
{
    int i;

    for (i = 0; i < TIMES; i++) work((int)(size_t)arg);
    return NULL;
}

static double timed(void (*fn)(int), int threads)
{
    pthread_t t[8];
    double at;
    int i;

    work = fn;
    at = now();
    for (i = 0; i < threads; i++) pthread_create(&t[i], NULL, many, (void *)(size_t)i);
    for (i = 0; i < threads; i++) pthread_join(t[i], NULL);
    return (now() - at) / TIMES;
}

static void serve(int at)
{
    struct sockaddr_un a;
    char n[32];
    int i;

    hidden = at;
    for (i = 0; i < 8; i++) {
        socklen_t len;

        snprintf(n, sizeof(n), "/tmp/server%d", i);
        unlink(n);
        len = address(&a, n, at);
        servers[i] = socket(AF_UNIX, SOCK_STREAM, 0);
        if (bind(servers[i], (struct sockaddr *)&a, len) || listen(servers[i], 4)) bad("listen");
    }
}

static volatile int owner[2], twice, taken;
static void *contend(void *arg)
{
    struct sockaddr_un a;
    int i, k, s;

    for (i = 0; i < 20000; i++) {
        k = (i + (int)(size_t)arg) & 1;
        s = socket(AF_UNIX, SOCK_DGRAM, 0);
        if (bind(s, (struct sockaddr *)&a, address(&a, k ? "one" : "two", 1)) == 0) {
            if (__sync_fetch_and_add(&owner[k], 1) != 0) __sync_fetch_and_add(&twice, 1);
            __sync_fetch_and_add(&taken, 1);
            __sync_fetch_and_sub(&owner[k], 1);
        } else if (errno != EADDRINUSE) {
            bad("contended bind");
        }
        close(s);
    }
    return NULL;
}

int main(void)
{
    struct rlimit rl = {4096, 4096};
    pthread_t t[8];
    int idle, k, i;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    mount("proc", "/proc", "proc", 0, NULL);
    setrlimit(RLIMIT_NOFILE, &rl);
    for (idle = 0; idle <= 1000; idle += 1000) {
        for (k = 0; k < idle; k++) (void)!socket(AF_UNIX, SOCK_STREAM, 0);
        printf("names: %4d idle: make and close         %6.0f ns, by eight %6.0f\n", idle, timed(make, 1), timed(make, 8));
        printf("names: %4d idle: bind a hidden name     %6.0f ns, by eight %6.0f\n", idle, timed(name, 1), timed(name, 8));
        serve(1);
        printf("names: %4d idle: reach a hidden name    %6.0f ns, by eight %6.0f\n", idle, timed(reach, 1), timed(reach, 8));
        for (i = 0; i < 8; i++) close(servers[i]);
        serve(0);
        printf("names: %4d idle: reach a path           %6.0f ns, by eight %6.0f\n", idle, timed(reach, 1), timed(reach, 8));
        for (i = 0; i < 8; i++) close(servers[i]);
    }
    for (i = 0; i < 8; i++) pthread_create(&t[i], NULL, contend, (void *)(size_t)i);
    for (i = 0; i < 8; i++) pthread_join(t[i], NULL);
    printf("names: eight threads and two names: %d binds, %d times two owners: %s\n", taken, twice, twice ? "WRONG" : "ok");
    puts("unixnames: done");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
