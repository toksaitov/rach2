/* start-kinds.c: the time of each kind of page fault a program's start makes,
 * alone and beside threads that switch and make calls.
 *
 * Usage: start-kinds DIRECTORY [PASSES]
 *
 * As process 1 it mounts /dev/disk0, an ext2 volume, on /mnt, uses it as the
 * directory, and powers the machine off at the end. For each kind it prints
 * the pages a pass touches, the faults it took, and the least and the middle
 * nanoseconds a page of all passes. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define PAGE  4096UL
#define PAGES 2048UL
#define BYTES (PAGES * PAGE)
#define MOST  400

static atomic_int stop;
static int disk = -1;

/** End the measurement with the failed call's name. */
static void fail(const char *what)
{
    perror(what);
    if (getpid() == 1) {
        reboot(RB_POWER_OFF);
    }
    exit(1);
}

/** The monotonic clock in nanoseconds. */
static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e9 + t.tv_nsec;
}

/** Order two doubles. */
static int order(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;

    return x < y ? -1 : x > y;
}

/** One side of a pair that passes a byte to and fro, a switch each. */
static void *pair(void *arg)
{
    int *fd = arg;
    char c = 0;

    while (!atomic_load(&stop)) {
        if (write(fd[1], &c, 1) != 1 || read(fd[0], &c, 1) != 1) {
            break;
        }
    }
    close(fd[1]);
    return NULL;
}

/** A thread that makes calls that take the big lock. */
static void *caller(void *arg)
{
    struct stat st;

    while (!atomic_load(&stop)) {
        (void)!stat(arg, &st);
        (void)umask(022);
    }
    return NULL;
}

/** A file of BYTES bytes of ones in memory, or an empty one. */
static int memory(int full)
{
    static char page[PAGE];
    int fd = memfd_create("kinds", 0);
    unsigned long i;

    memset(page, 1, sizeof(page));
    if (fd < 0 || ftruncate(fd, BYTES) != 0) {
        fail("memfd");
    }
    for (i = 0; full && i < PAGES; i++) {
        if (write(fd, page, PAGE) != (ssize_t)PAGE) {
            fail("write");
        }
    }
    return fd;
}

/** Touch each page of a new mapping once; the nanoseconds a page. */
static double pass(const char *kind)
{
    int store = !strcmp(kind, "anon") || !strcmp(kind, "shm-store") || !strcmp(kind, "private-store");
    int shm = !strncmp(kind, "shm", 3), fd = -1, flags = MAP_PRIVATE;
    volatile unsigned char *p, *kept = NULL;
    unsigned int sum = 0;
    unsigned long i;
    double t;

    if (shm) {
        fd = memory(!store);
        flags = MAP_SHARED;
    } else if (!strcmp(kind, "anon")) {
        flags |= MAP_ANONYMOUS;
    } else {
        fd = disk;
    }
    if (!strcmp(kind, "file-again") || !strcmp(kind, "private-store")) {
        kept = mmap(NULL, BYTES, PROT_READ, MAP_PRIVATE | MAP_POPULATE, fd, 0);
        if (kept == MAP_FAILED) {
            fail("mmap");
        }
    }
    p = mmap(NULL, BYTES, PROT_READ | PROT_WRITE, flags, fd, 0);
    if (p == MAP_FAILED) {
        fail("mmap");
    }
    (void)madvise((void *)p, BYTES, MADV_NOHUGEPAGE);
    t = now();
    if (store) {
        for (i = 0; i < BYTES; i += PAGE) {
            p[i] = 1;
        }
    } else {
        for (i = 0; i < BYTES; i += PAGE) {
            sum += p[i];
        }
    }
    t = now() - t;
    if (!store && sum != PAGES) {
        printf("start-kinds: %s: bad bytes: %u\n", kind, sum);
        fail("sum");
    }
    munmap((void *)p, BYTES);
    if (kept) {
        munmap((void *)kept, BYTES);
    }
    if (shm) {
        close(fd);
    }
    return t / PAGES;
}

/** Run every kind `passes` times, in turn. */
static void rows(const char *beside, int passes)
{
    static const char *const kinds[] = {"file-first", "file-again", "private-store",
                                        "anon",       "shm-read",   "shm-store"};
    static double t[6][MOST];
    struct rusage a, b;
    long faults[6];
    int i, k;

    for (i = 0; i < passes; i++) {
        for (k = 0; k < 6; k++) {
            getrusage(RUSAGE_SELF, &a);
            t[k][i] = pass(kinds[k]);
            getrusage(RUSAGE_SELF, &b);
            faults[k] = b.ru_minflt - a.ru_minflt;
        }
    }
    for (k = 0; k < 6; k++) {
        qsort(t[k], passes, sizeof(double), order);
        printf("KIND %-6s %-13s pages %lu faults %ld least %.0f middle %.0f\n", beside, kinds[k], PAGES,
               faults[k], t[k][0], t[k][passes / 2]);
    }
}

int main(int argc, char **argv)
{
    static char buf[PAGE];
    const char *top = argc > 1 ? argv[1] : "/mnt";
    int passes = argc > 2 ? atoi(argv[2]) : 60, ab[2], ba[2], one[2], two[2], i;
    char path[256];
    pthread_t t[3];
    unsigned long n;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (getpid() == 1) {
        top = "/mnt";
        mkdir(top, 0755);
        if (mount("/dev/disk0", top, "ext2", 0, "") != 0) {
            fail("mount");
        }
    }
    if (passes > MOST) {
        passes = MOST;
    }
    snprintf(path, sizeof(path), "%s/start-kinds.data", top);
    disk = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    memset(buf, 1, sizeof(buf));
    for (n = 0; n < PAGES; n++) {
        if (write(disk, buf, PAGE) != (ssize_t)PAGE) {
            fail("write");
        }
    }
    if (fsync(disk) != 0) {
        fail("fsync");
    }
    close(disk);
    disk = open(path, O_RDONLY);
    for (n = 0; n < PAGES; n++) {
        if (pread(disk, buf, PAGE, n * PAGE) != (ssize_t)PAGE) {
            fail("read");
        }
    }
    rows("alone", passes);
    if (pipe(ab) != 0 || pipe(ba) != 0) {
        fail("pipe");
    }
    one[0] = ba[0], one[1] = ab[1], two[0] = ab[0], two[1] = ba[1];
    pthread_create(&t[0], NULL, pair, one);
    pthread_create(&t[1], NULL, pair, two);
    pthread_create(&t[2], NULL, caller, path);
    rows("beside", passes);
    atomic_store(&stop, 1);
    for (i = 0; i < 3; i++) {
        pthread_join(t[i], NULL);
    }
    unlink(path);
    printf("start-kinds: done\n");
    if (getpid() == 1) {
        sync();
        reboot(RB_POWER_OFF);
    }
    return 0;
}
