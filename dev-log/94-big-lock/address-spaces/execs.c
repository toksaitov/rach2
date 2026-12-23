/*
 * execs.c: as process 1 of a guest, the time from execve(2) to the new
 * program's main, for one process and for several that share nothing, and what a
 * process on another processor waits meanwhile.
 *
 * The program runs a copy of itself from an ext2 volume, or from the root where
 * the kernel has none, so that its text is in the page cache. The neighbour
 * calls umask(2) again and again, as spaces.c has it.
 * ../timers-graphics/build.sh builds it.
 */

#define _GNU_SOURCE
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define GROUPS 4      /* at most so many at once */
#define RUN_US 500000 /* the length of a run */
#define KEEP   9      /* the descriptor of what the processes share */
#define PAGE   4096ul

/* What the processes of a run share: how many are ready, whether they may begin
 * and must end; of each group the programs started, when it called execve, and
 * the microseconds from there to main; of the neighbour the calls, their
 * microseconds, the longest and those over 50. */
struct shared {
    int ready, go;
    volatile int stop;
    long rounds[GROUPS];
    double calls_at[GROUPS], took[GROUPS];
    long calls, slow;
    double called, longest;
};
static struct shared *shared;
static char *self; /* the program's path */
static char data[64 * PAGE] = {1}; /* pages of the file that a program may write */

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

/** Map what the processes share, which the descriptor KEEP names. */
static void share(void)
{
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED, KEEP, 0);
}

/** Say that a process is ready and wait until all may begin. */
static void begin(void)
{
    __sync_fetch_and_add(&shared->ready, 1);
    while (!__sync_fetch_and_add(&shared->go, 0)) {
        usleep(1000);
    }
}

/** Group `me`: a child that runs the program with `strings` arguments of 4,000
 * bytes, again and again. */
static void starts(int me, int strings)
{
    static char long_one[4001];
    char *argv[40], number[2];
    int i;

    stay_on(me);
    memset(long_one, 'a', 4000);
    number[0] = '0' + me;
    number[1] = 0;
    argv[0] = self;
    argv[1] = number;
    for (i = 0; i < strings; i++) {
        argv[2 + i] = long_one;
    }
    argv[2 + strings] = NULL;
    begin();
    while (!shared->stop) {
        if (vfork() == 0) {
            shared->calls_at[me] = now();
            execv(self, argv);
            _exit(1);
        }
        wait(NULL);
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

/** Run `groups` groups whose programs get `strings` long arguments, with
 * `beside` a neighbour on the last processor, and print the means. */
static void run(const char *name, int groups, int strings, int beside)
{
    double took = 0;
    long rounds = 0;
    int i;

    memset(shared, 0, sizeof(*shared));
    for (i = 0; i < groups + beside; i++) {
        if (fork() == 0) {
            if (i < groups) {
                starts(i, strings);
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
        took += shared->took[i];
    }
    printf("execs: %-20s %d at once:", name, groups);
    if (rounds > 0) {
        printf(" execve %7.1f us, %6ld programs;", took / rounds, rounds);
    }
    if (beside) {
        printf(" beside it a call %6.2f us, the longest %7.1f, over 50 us %ld of %ld",
               shared->called / shared->calls, shared->longest, shared->slow, shared->calls);
    }
    printf("\n");
    fflush(stdout);
}

/** Copy the file `from` to `to`, a program. 0, or -1. */
static int copy(const char *from, const char *to)
{
    static char buf[65536];
    int in = open(from, O_RDONLY), out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    ssize_t n = -1;

    while (in >= 0 && out >= 0 && (n = read(in, buf, sizeof(buf))) > 0) {
        if (write(out, buf, n) != n) {
            return -1;
        }
    }
    close(in);
    close(out);
    return n == 0 ? 0 : -1;
}

int main(int argc, char **argv)
{
    double t = now();
    int fd, me, n;

    if (argc > 1) {
        me = argv[1][0] - '0';
        share();
        shared->took[me] += t - shared->calls_at[me];
        shared->rounds[me]++;
        _exit(data[PAGE]);
    }
    mount("none", "/dev", "devtmpfs", 0, NULL);
    fd = open("/dev/console", O_RDWR);
    for (n = 0; n < 3 && fd >= 0; n++) {
        dup2(fd, n);
    }
    self = "/execs";
    if (mount("/dev/disk0", "/mnt", "ext2", 0, NULL) == 0) {
        self = "/mnt/execs";
    }
    fd = memfd_create("shared", 0);
    if (copy("/init", self) != 0 && copy("/sbin/init", self) != 0) {
        printf("execs: no copy of the program\n");
        fflush(stdout);
    }
    ftruncate(fd, sizeof(*shared));
    dup2(fd, KEEP);
    share();
    printf("execs: runs %s\n", self);
    run("nothing", 0, 0, 1);
    run("a small program", 1, 0, 1);
    run("128 KiB of arguments", 1, 32, 1);
    for (n = 1; n <= GROUPS; n *= 2) {
        run("a small program", n, 0, 0);
    }
    printf("execs: done\n");
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
