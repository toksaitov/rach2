/*
 * spaces.c: as process 1 of a guest, the time to copy an address space in fork
 * and to free one at its end, for one process and for several that share
 * nothing, and what a process on another processor waits meanwhile.
 *
 * The neighbour calls umask(2) again and again, which does nothing but take the
 * big lock on Rach2 where it still does, and keeps the time of each call.
 * ../timers-graphics/build.sh builds it.
 */

#define _GNU_SOURCE
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define GROUPS 4      /* at most so many at once */
#define RUN_US 500000 /* the length of a run */
#define PAGE   4096ul
#define MIB    (1024ul * 1024)

/* What the processes of a run share: how many are ready, whether they may begin
 * and must end; of each group the rounds, when its child began to end, and the
 * microseconds in fork and from that end's begin to the end of the wait; of the
 * neighbour the calls, their microseconds, the longest and those over 50. */
struct shared {
    int ready, go;
    volatile int stop;
    long rounds[GROUPS];
    double leaves[GROUPS], copy[GROUPS], end[GROUPS];
    long calls, slow;
    double called, longest;
};
static struct shared *shared;
static size_t own; /* the bytes of its own each group has */
static int huge;   /* whether in huge pages */
static int filled; /* whether the child fills them, and not the parent */

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

/** Keep the calling process on processor `cpu`. */
static void stay_on(int cpu)
{
    cpu_set_t set;

    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    sched_setaffinity(0, sizeof(set), &set);
}

/** Say that a process is ready and wait until all may begin. */
static void begin(void)
{
    __sync_fetch_and_add(&shared->ready, 1);
    while (!__sync_fetch_and_add(&shared->go, 0)) {
        usleep(1000);
    }
}

/** Write a byte into each page of [p, p + own). */
static void fill(char *p)
{
    size_t i;

    for (i = 0; i < own; i += PAGE) {
        p[i] = 1;
    }
}

/** Group `me`: a child that ends at once, waited for, again and again. */
static void forks(int me)
{
    char *p = mmap(NULL, own + 2 * MIB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    double t0, t1;

    stay_on(me);
    p = (char *)(((unsigned long)p + 2 * MIB - 1) & ~(2 * MIB - 1));
    madvise(p, own, huge ? MADV_HUGEPAGE : MADV_NOHUGEPAGE);
    if (!filled) {
        fill(p);
    }
    begin();
    while (!shared->stop) {
        t0 = now();
        if (fork() == 0) {
            if (filled) {
                fill(p);
            }
            shared->leaves[me] = now();
            _exit(0);
        }
        t1 = now();
        wait(NULL);
        shared->copy[me] += t1 - t0;
        shared->end[me] += now() - shared->leaves[me];
        shared->rounds[me]++;
    }
}

/** The neighbour, on processor `cpu`. */
static void neighbour(int cpu)
{
    double t0, t1;

    stay_on(cpu);
    begin();
    t0 = now();
    while (!shared->stop) {
        umask(022);
        t1 = now();
        shared->calls++;
        shared->called += t1 - t0;
        shared->longest = t1 - t0 > shared->longest ? t1 - t0 : shared->longest;
        shared->slow += t1 - t0 > 50;
        t0 = now();
    }
}

/** Run `groups` groups, each with `mib` MiB of its own, and with `beside` a
 * neighbour on the last processor, and print the means. */
static void run(const char *name, int groups, size_t mib, int beside)
{
    double copy = 0, end = 0;
    long rounds = 0;
    int i;

    memset(shared, 0, sizeof(*shared));
    own = mib * MIB;
    for (i = 0; i < groups + beside; i++) {
        if (fork() == 0) {
            if (i < groups) {
                forks(i);
            } else {
                neighbour(3);
            }
            _exit(0);
        }
    }
    while (__sync_fetch_and_add(&shared->ready, 0) < groups + beside) {
        usleep(1000);
    }
    usleep(20000);
    shared->go = 1;
    usleep(RUN_US);
    shared->stop = 1;
    while (wait(NULL) > 0) {
    }
    for (i = 0; i < groups; i++) {
        rounds += shared->rounds[i];
        copy += shared->copy[i];
        end += shared->end[i];
    }
    printf("spaces: %-34s %2d MiB, %d at once:", name, (int)mib, groups);
    if (rounds > 0) {
        printf(" fork %8.1f us, the end %8.1f;", copy / rounds, end / rounds);
    }
    if (beside) {
        printf(" beside it a call %6.2f us, the longest %7.1f, over 50 us %ld of %ld",
               shared->called / shared->calls, shared->longest, shared->slow, shared->calls);
    }
    printf("\n");
    fflush(stdout);
}

int main(void)
{
    int n;

    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    run("nothing", 0, 0, 1);
    run("the parent's pages", 1, 64, 1);
    huge = 1;
    run("the parent's, in huge pages", 1, 64, 1);
    huge = 0;
    filled = 1;
    run("the child's own pages", 1, 64, 1);
    filled = 0;
    for (n = 1; n <= GROUPS; n *= 2) {
        run("the parent's pages", n, 4, 0);
    }
    filled = 1;
    for (n = 1; n <= GROUPS; n *= 2) {
        run("the child's own pages", n, 4, 0);
    }
    filled = 0;
    for (n = 1; n <= GROUPS; n *= 2) {
        run("a small program", n, 0, 0);
    }
    printf("spaces: done\n");
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
