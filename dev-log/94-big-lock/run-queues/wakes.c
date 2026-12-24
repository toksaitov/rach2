/*
 * wakes.c: as process 1 of a guest, the time of a wake and of a switch for one
 * group of processes, and for several that share nothing with each other.
 *
 * A group is a pair that hands a byte to and fro through two pipes, on two
 * processors or on one, or a process that forks, waits for the child and forks
 * again. Groups on processors of their own should each need the time of one.
 * ../timers-graphics/build.sh builds it.
 */

#define _GNU_SOURCE
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define GROUPS 8        /* at most so many at once */
#define RUN_US 700000   /* the length of a run */

/* What the groups share: how many are ready, whether they may begin and must
 * end, and the rounds each has made. */
struct shared {
    int ready, go;
    volatile int stop;
    long rounds[GROUPS];
};
static struct shared *shared;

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

/** Say that a group is ready and wait until all may begin. */
static void begin(void)
{
    __sync_fetch_and_add(&shared->ready, 1);
    while (!__sync_fetch_and_add(&shared->go, 0)) {
        usleep(1000);
    }
}

/** Group `me`: a byte to a child on processor `there` and back to `here`. */
static void pair(int me, int here, int there)
{
    int out[2], back[2];
    char byte = 0;

    if (pipe(out) != 0 || pipe(back) != 0) {
        _exit(1);
    }
    if (fork() == 0) {
        stay_on(there);
        close(out[1]);
        while (read(out[0], &byte, 1) == 1 && write(back[1], &byte, 1) == 1) {
        }
        _exit(0);
    }
    close(out[0]);
    stay_on(here);
    begin();
    while (!shared->stop && write(out[1], &byte, 1) == 1 && read(back[0], &byte, 1) == 1) {
        shared->rounds[me]++;
    }
    close(out[1]);
    wait(NULL);
}

static void two_processors(int me)
{
    pair(me, 2 * me, 2 * me + 1);
}

static void one_processor(int me)
{
    pair(me, me, me);
}

/** Group `me`: a child that ends at once, waited for, again and again. */
static void forks(int me)
{
    begin();
    while (!shared->stop) {
        if (fork() == 0) {
            _exit(0);
        }
        wait(NULL);
        shared->rounds[me]++;
    }
}

/** Run `groups` groups of a kind at once and print the time of a round, the
 * mean and that of the slowest group. */
static void run(const char *name, void (*group)(int me), int groups)
{
    long all = 0, least = -1;
    double took;
    int i;

    memset(shared, 0, sizeof(*shared));
    for (i = 0; i < groups; i++) {
        if (fork() == 0) {
            group(i);
            _exit(0);
        }
    }
    while (__sync_fetch_and_add(&shared->ready, 0) < groups) {
        usleep(1000);
    }
    usleep(20000);
    took = now();
    shared->go = 1;
    usleep(RUN_US);
    shared->stop = 1;
    took = now() - took;
    while (wait(NULL) > 0) {
    }
    for (i = 0; i < groups; i++) {
        all += shared->rounds[i];
        if (least < 0 || shared->rounds[i] < least) {
            least = shared->rounds[i];
        }
    }
    printf("wakes: %-32s %d at once: %7.2f us, the slowest %7.2f\n", name, groups,
           took * groups / all, took / least);
    fflush(stdout);
}

int main(void)
{
    int cpus = (int)sysconf(_SC_NPROCESSORS_ONLN), n;

    cpus = cpus > GROUPS ? GROUPS : cpus;
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    for (n = 1; 2 * n <= cpus; n *= 2) {
        run("there and back, two processors", two_processors, n);
    }
    for (n = 1; n <= cpus; n *= 2) {
        run("there and back, one processor", one_processor, n);
    }
    for (n = 1; n <= cpus; n *= 2) {
        run("fork, exit, wait", forks, n);
    }
    printf("wakes: done\n");
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
