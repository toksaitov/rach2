/*
 * switch-cost.c: what the kernel's own code and data take from the
 * translations a processor holds, as process 1 of a guest or by hand.
 *
 * Each row is the nanoseconds of one round, the least and the middle of
 * nine: a call that does nothing, calls that run through more of the
 * kernel, two processes on one processor that pass a byte to and fro, and
 * the same with each of them reading one word of each of 256 pages in every
 * turn, as a program goes on with its own data after a switch.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TURNS 9
#define PAGES 256

static volatile unsigned sink;
static char *pages;

/** The monotonic clock in nanoseconds. */
static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e9 + t.tv_nsec;
}

/** Read one word of each of the first `n` pages, a different line in each. */
static void touch(int n)
{
    int i;

    for (i = 0; i < n; i++) {
        sink += *(unsigned *)(pages + i * 4096L + i % 64 * 64);
    }
}

/** Order two doubles, for qsort. */
static int by_size(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;

    return x < y ? -1 : x > y;
}

/** Print the row `name` of the times `t`. */
static void row(const char *name, double *t)
{
    qsort(t, TURNS, sizeof(*t), by_size);
    printf("COST %-16s least %8.0f middle %8.0f ns\n", name, t[0], t[TURNS / 2]);
    fflush(stdout);
}

/** `rounds` rounds of a few calls, by `kind`, with `n` pages read in each. */
static void calls(const char *name, int kind, int n, int rounds)
{
    double t[TURNS], from;
    struct stat st;
    char b[64];
    int i, j, fd = open("/tmp/a", O_RDWR | O_CREAT, 0600);

    if (fd < 0 || write(fd, b, sizeof(b)) < 0) {
        perror("switch-cost: /tmp/a");
        return;
    }
    for (i = 0; i < TURNS; i++) {
        from = now();
        for (j = 0; j < rounds; j++) {
            if (kind == 0) {
                syscall(SYS_getppid);
            } else {
                int f = open("/tmp/a", O_RDONLY);

                fstat(f, &st);
                sink += pread(f, b, sizeof(b), 0);
                close(f);
                stat("/sbin/init", &st);
            }
            touch(n);
        }
        t[i] = (now() - from) / rounds;
    }
    close(fd);
    row(name, t);
}

/** Two processes that pass a byte to and fro through pipes, `n` pages read
 * by each in its turn. */
static void pair(const char *name, int n, int rounds)
{
    int to[2], back[2], i, j;
    double t[TURNS], from;
    char c = 0;
    pid_t pid;

    if (pipe(to) || pipe(back)) {
        perror("switch-cost: pipe");
        return;
    }
    pid = fork();
    if (pid == 0) {
        close(to[1]);
        while (read(to[0], &c, 1) == 1) {
            touch(n);
            if (write(back[1], &c, 1) != 1) {
                break;
            }
        }
        _exit(0);
    }
    for (i = 0; i < TURNS; i++) {
        from = now();
        for (j = 0; j < rounds; j++) {
            if (write(to[1], &c, 1) != 1 || read(back[0], &c, 1) != 1) {
                perror("switch-cost: pass");
                break;
            }
            touch(n);
        }
        t[i] = (now() - from) / rounds;
    }
    close(to[1]);
    close(to[0]);
    close(back[0]);
    close(back[1]);
    waitpid(pid, NULL, 0);
    row(name, t);
}

int main(void)
{
    cpu_set_t one;

    CPU_ZERO(&one);
    CPU_SET(1, &one);
    if (sched_setaffinity(0, sizeof(one), &one)) {
        perror("switch-cost: affinity");
    }
    pages = mmap(NULL, PAGES * 4096L, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memset(pages, 1, PAGES * 4096L);
    calls("call", 0, 0, 20000);
    calls("call-pages", 0, PAGES, 4000);
    calls("files", 1, 0, 4000);
    calls("files-pages", 1, PAGES, 2000);
    pair("switch", 0, 4000);
    pair("switch-pages", PAGES, 2000);
    printf("switch-cost: done\n");
    fflush(stdout);
    if (getpid() == 1) {
        reboot(RB_POWER_OFF);
    }
    return 0;
}
