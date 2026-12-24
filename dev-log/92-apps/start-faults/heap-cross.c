/*
 * heap-cross.c: whether a page the kernel's heap gave back and took again is
 * the same page to every processor, as process 1 of a guest or by hand.
 *
 * Two pairs of processes, each process on a processor of its own, pass
 * datagrams of 9 to 40 pages through UNIX sockets for five seconds. The
 * kernel keeps each in a run of heap pages that the sender's processor
 * writes and the receiver's reads and frees, so runs are unmapped and mapped
 * to other frames all the time. Each page of a datagram has its number: a
 * processor that kept an old translation reads another's.
 */
#define _GNU_SOURCE
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE  4096
#define LEAST 9
#define MOST  40

static unsigned long room[MOST * PAGE / sizeof(unsigned long)];

/** The monotonic clock in whole seconds. */
static long seconds(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec;
}

/** Run this process on processor `cpu` alone. */
static void only(int cpu)
{
    cpu_set_t one;

    CPU_ZERO(&one);
    CPU_SET(cpu, &one);
    if (sched_setaffinity(0, sizeof(one), &one)) {
        perror("heap-cross: affinity");
    }
}

/** Send datagrams from `fd` for five seconds, then an empty one. */
static int sender(int fd, int pair)
{
    unsigned long n;
    long end = seconds() + 5;
    unsigned i, pages, words = PAGE / sizeof(room[0]);

    for (n = 1; seconds() < end; n++) {
        pages = LEAST + (unsigned)(n * 7) % (MOST - LEAST + 1);
        for (i = 0; i < pages * words; i += 64) {
            room[i] = n << 16 | (unsigned long)pair << 15 | i / 64;
        }
        if (send(fd, room, pages * PAGE, 0) != (ssize_t)(pages * PAGE)) {
            perror("heap-cross: send");
            return 1;
        }
    }
    return send(fd, room, 0, 0) != 0;
}

/** Check each datagram that comes to `fd` and print what was found. */
static int receiver(int fd, int pair)
{
    unsigned long n, bad = 0, bytes = 0;
    unsigned i;
    ssize_t got;

    for (n = 1; (got = recv(fd, room, sizeof(room), 0)) > 0; n++) {
        unsigned pages = LEAST + (unsigned)(n * 7) % (MOST - LEAST + 1);

        bad += got != (ssize_t)(pages * PAGE);
        for (i = 0; i < (unsigned)got / sizeof(room[0]); i += 64) {
            bad += room[i] != (n << 16 | (unsigned long)pair << 15 | i / 64);
        }
        bytes += (unsigned long)got;
    }
    printf("heap-cross: pair %d: %lu datagrams, %lu MiB, %lu wrong words: %s\n", pair, n - 1,
           bytes >> 20, bad, bad || got < 0 ? "FAILED" : "ok");
    fflush(stdout);
    return bad != 0;
}

int main(void)
{
    int pair, side, fd[2], size = 1 << 20;

    for (pair = 0; pair < 2; pair++) {
        if (socketpair(AF_UNIX, SOCK_DGRAM, 0, fd)) {
            perror("heap-cross: socketpair");
            break;
        }
        setsockopt(fd[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
        for (side = 0; side < 2; side++) {
            if (fork() == 0) {
                only(pair * 2 + side);
                close(fd[!side]);
                _exit(side ? receiver(fd[1], pair) : sender(fd[0], pair));
            }
        }
        close(fd[0]);
        close(fd[1]);
    }
    while (wait(NULL) > 0) {
    }
    printf("heap-cross: done\n");
    fflush(stdout);
    if (getpid() == 1) {
        reboot(RB_POWER_OFF);
    }
    return 0;
}
