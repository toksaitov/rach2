/*
 * unixmake.c: process 1 of a guest: eight threads and then eight processes
 * that make and close Unix sockets, with the big lock's share of the time.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TIMES 20000
#define CALLS "/sys/kernel/debug/bkl/calls"

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}

static void *many(void *arg)
{
    int i;

    for (i = 0; i < TIMES; i++) close(socket(AF_UNIX, SOCK_STREAM, 0));
    return arg;
}

static void zero(void)
{
    int fd = open(CALLS, O_WRONLY);

    (void)!write(fd, "0", 1);
    close(fd);
}

static void shares(const char *who, double ns)
{
    static char text[262144];
    size_t len = 0;
    ssize_t got;
    char *p;
    unsigned long long calls, wall, holds, held, waited;
    int fd = open(CALLS, O_RDONLY);

    while ((got = read(fd, text + len, sizeof(text) - 1 - len)) > 0) len += (size_t)got;
    close(fd);
    text[len] = '\0';
    p = strstr(text, "\nsyscall 41 ");
    if (p && sscanf(p, "\nsyscall 41 %llu %llu %llu %llu %llu", &calls, &wall, &holds, &held, &waited) == 5) {
        printf("make: eight %s: %6.0f ns each round; of a socket() the big lock is held %5.0f ns and waited for %6.0f ns\n", who,
               ns, (double)held * 1000 / (double)calls, (double)waited * 1000 / (double)calls);
    }
}

int main(void)
{
    pthread_t t[8];
    double at;
    int i;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sys", "/sys", "sysfs", 0, NULL);
    mount("debug", "/sys/kernel/debug", "debugfs", 0, NULL);
    zero();
    at = now();
    for (i = 0; i < 8; i++) pthread_create(&t[i], NULL, many, NULL);
    for (i = 0; i < 8; i++) pthread_join(t[i], NULL);
    shares("threads", (now() - at) / TIMES);
    zero();
    at = now();
    for (i = 0; i < 8; i++) {
        if (fork() == 0) {
            many(NULL);
            _exit(0);
        }
    }
    while (wait(NULL) > 0) {
    }
    shares("processes", (now() - at) / TIMES);
    puts("unixmake: done");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
