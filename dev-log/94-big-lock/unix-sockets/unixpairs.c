/*
 * unixpairs.c: process 1 of a guest: the time of a send and its receive on a
 * socket pair, by one thread and by eight that share nothing, and with a
 * thousand idle sockets beside them.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define TIMES 100000
static int type;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}

static void *speak(void *arg)
{
    int p[2], i;
    char b = 'x';

    (void)arg;
    if (socketpair(AF_UNIX, type, 0, p)) return NULL;
    for (i = 0; i < TIMES; i++) {
        if (send(p[0], &b, 1, 0) != 1 || recv(p[1], &b, 1, 0) != 1) {
            puts("unixpairs: FAIL");
            break;
        }
    }
    close(p[0]);
    close(p[1]);
    return NULL;
}

static double timed(int threads)
{
    pthread_t t[8];
    double at = now();
    int i;

    for (i = 0; i < threads; i++) pthread_create(&t[i], NULL, speak, NULL);
    for (i = 0; i < threads; i++) pthread_join(t[i], NULL);
    return (now() - at) / TIMES;
}

int main(void)
{
    static const int types[3] = {SOCK_STREAM, SOCK_DGRAM, SOCK_SEQPACKET};
    static const char *const names[3] = {"stream", "datagram", "seqpacket"};
    struct rlimit rl = {4096, 4096};
    int i, idle, k;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    mount("proc", "/proc", "proc", 0, NULL);
    setrlimit(RLIMIT_NOFILE, &rl);
    for (idle = 0; idle <= 1000; idle += 1000) {
        for (k = 0; k < idle; k++) (void)!socket(AF_UNIX, SOCK_STREAM, 0);
        for (i = 0; i < 3; i++) {
            double one, eight;

            type = types[i];
            one = timed(1);
            eight = timed(8);
            printf("pairs: %4d idle sockets, %-9s one thread %6.0f ns, eight threads %6.0f ns\n", idle, names[i], one, eight);
        }
    }
    puts("unixpairs: done");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
