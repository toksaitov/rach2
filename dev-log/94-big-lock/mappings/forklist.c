/*
 * forklist.c: a file in memory is cut while a process that maps it forks:
 * forklist SECONDS. The first space of the file's list has left it, so its
 * place is free when the child joins. Once the cut has returned, neither the
 * parent nor the child may read a page past the new end: each such read is
 * SIGBUS, for pages of the file and for copies alike.
 */
#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define PAGES   8
#define BALLAST (48u << 20)
static sigjmp_buf out;

/** SIGBUS: back to the page that was read. */
static void bus(int s)
{
    (void)s;
    siglongjmp(out, 1);
}

/** The pages of `m` past the first that can still be read. */
static int seen(volatile char *m)
{
    int n = 0;
    volatile int i;
    for (i = 1; i < PAGES; i++)
        if (!sigsetjmp(out, 1)) {
            (void)m[i * 4096];
            n++;
        }
    return n;
}

/** The time in seconds. */
static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/** Wait for step `v`. */
static void upto(volatile int *step, int v)
{
    while (*step < v)
        ;
}

/** One round after another: the cutter leaves the list, the parent joins it
 * and forks, and the file is cut meanwhile. */
int main(int argc, char **argv)
{
    int left = argc > 1 ? atoi(argv[1]) : 10, rounds = 0, during = 0, badc = 0, badp = 0, st, i;
    volatile int *w =
        mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1,
             0); /* 0 the step, 1 cut begun, 2 cut done, 3 bad in children, 4 fork over */
    char *ballast = mmap(NULL, BALLAST, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    double end = now() + left;
    madvise(ballast, BALLAST, MADV_NOHUGEPAGE);
    memset(ballast, 1, BALLAST);
    signal(SIGBUS, bus);
    setvbuf(stdout, NULL, _IOLBF, 0);
    while (now() < end) {
        int fd = memfd_create("f", 0);
        pid_t cutter, child;
        char *m;
        ftruncate(fd, (PAGES + 1) * 4096);
        w[0] = w[1] = w[2] = w[4] = 0;
        cutter = fork();
        if (cutter == 0) {
            volatile int spin;
            char *h = mmap(NULL, 4096 * PAGES, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
            munmap(ballast, BALLAST);
            (void)*(volatile char *)h;
            w[0] = 1;
            upto(w, 2);
            munmap(h, 4096 * PAGES);
            ftruncate(fd, PAGES * 4096); /* this walk takes us off the list */
            w[0] = 3;
            upto(w, 4);
            for (spin = 0; spin < 20000 + rounds % 16 * 20000; spin++)
                ;
            w[1] = !w[4];
            ftruncate(fd, 4096);
            w[2] = 1;
            _exit(0);
        }
        upto(w, 1);
        m = mmap(NULL, 4096 * PAGES, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
        for (i = 0; i < PAGES; i++) {
            if (i % 2)
                m[i * 4096] = 7;
            else
                (void)*(volatile char *)(m + i * 4096);
        }
        w[0] = 2;
        upto(w, 3);
        w[0] = 4;
        child = fork();
        if (child == 0) {
            upto(w + 2, 1);
            w[3] += seen(m);
            _exit(0);
        }
        w[4] = 1;
        upto(w + 2, 1);
        badp += seen(m);
        waitpid(child, &st, 0);
        waitpid(cutter, &st, 0);
        badc = w[3];
        during += w[1];
        rounds++;
        munmap(m, 4096 * PAGES);
        close(fd);
    }
    printf("forklist: %d rounds, %d cut during the fork, pages past the end read: %d by children, "
           "%d by parents\nforklist: %s\n",
           rounds, during, badc, badp, badc || badp ? "BAD" : "OK");
    return badc || badp;
}
