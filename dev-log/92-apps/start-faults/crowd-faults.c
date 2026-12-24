/*
 * crowd-faults.c: the time of a page fault when four processors take them
 * at once, in one program or in four, as process 1 of a guest or by hand.
 *
 * Usage: crowd-faults [DIRECTORY]
 *
 * Each toucher maps its own region and touches each page once: new anonymous
 * memory, pages of a private file mapping that are in memory, read, and the
 * same pages stored to. Each row is the nanoseconds a page of one toucher,
 * the least and the middle of all passes: one toucher, four threads of one
 * program, four programs, and four threads beside whose faults a fifth maps
 * and unmaps memory of the same program. The `map` rows are the nanoseconds
 * in which a thread maps four pages, touches one and unmaps them: beside the
 * faults of each kind, alone, and with four threads that do the same. As
 * process 1 it mounts /dev/disk0, an ext2 volume, on /mnt and powers the
 * machine off at the end.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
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

#define PAGE       4096UL
#define PAGES      4096UL
#define BYTES      (PAGES * PAGE)
#define PASSES     24
#define MAP_ROUNDS 20000
#define TOUCHERS   4

enum { ANON, READ, STORE, KINDS };
enum { ONE, THREADS, PROGRAMS, MAPPER, CROWDS };

/** What the touchers share, in memory that every program of a row maps:
 * their barrier, the end of the mapper, and the times. */
struct shared {
    pthread_barrier_t start;
    atomic_int stop;
    double map_ns[TOUCHERS]; /* of one round of each mapper */
    double ns[TOUCHERS][PASSES];
};

static struct shared *shared;
static int kind, disk;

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

/** Toucher `arg`: map, wait for the others, touch, unmap, PASSES times. */
static void *touch(void *arg)
{
    long me = (long)arg;
    volatile unsigned char *p;
    unsigned int sum;
    unsigned long i;
    double t;
    int n;

    for (n = 0; n < PASSES; n++) {
        p = mmap(NULL, BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | (kind == ANON ? MAP_ANONYMOUS : 0),
                 kind == ANON ? -1 : disk, 0);
        if (p == MAP_FAILED) {
            fail("mmap");
        }
        (void)madvise((void *)p, BYTES, MADV_NOHUGEPAGE);
        sum = 0;
        pthread_barrier_wait(&shared->start);
        t = now();
        for (i = 0; i < BYTES; i += PAGE) {
            if (kind == READ) {
                sum += p[i];
            } else {
                p[i] = 1;
            }
        }
        shared->ns[me][n] = (now() - t) / PAGES;
        if (kind == READ && sum != PAGES) {
            fail("bad bytes");
        }
        pthread_barrier_wait(&shared->start);
        munmap((void *)p, BYTES);
    }
    return NULL;
}

/** Mapper `arg`: map, touch and unmap four pages until the end, or
 * MAP_ROUNDS times when no fault is timed. */
static void *mapper(void *arg)
{
    long rounds = 0, most = kind == KINDS ? MAP_ROUNDS : 0;
    double t = now();
    char *p;

    while (most ? rounds < most : !atomic_load(&shared->stop)) {
        p = mmap(NULL, 4 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            fail("mmap");
        }
        *p = 1;
        munmap(p, 4 * PAGE);
        rounds++;
    }
    shared->map_ns[(long)arg] = (now() - t) / rounds;
    return NULL;
}

/** Print the time of a round of the mapping with `threads` threads at it,
 * their mean. */
static void map_row(int threads)
{
    double sum = 0;
    pthread_t t[TOUCHERS];
    long i;

    kind = KINDS;
    for (i = 0; i < threads; i++) {
        if (pthread_create(&t[i], NULL, mapper, (void *)i) != 0) {
            fail("thread");
        }
    }
    for (i = 0; i < threads; i++) {
        pthread_join(t[i], NULL);
        sum += shared->map_ns[i];
    }
    printf("ROW %-10s %-8s least %6.0f middle %6.0f\n", "map", threads == 1 ? "alone" : "threads",
           sum / threads, sum / threads);
}

/** Print one row: the kind `k` with the crowd `crowd`. */
static void row(int k, int crowd)
{
    static const char *const kinds[] = {"anon", "file-read", "file-store"};
    static const char *const crowds[] = {"one", "threads", "programs", "mapper"};
    static double all[TOUCHERS * PASSES];
    int touchers = crowd == ONE ? 1 : TOUCHERS, i, n;
    pthread_barrierattr_t shares;
    pthread_t t[TOUCHERS], m;

    kind = k;
    pthread_barrierattr_init(&shares);
    pthread_barrierattr_setpshared(&shares, PTHREAD_PROCESS_SHARED);
    pthread_barrier_init(&shared->start, &shares, (unsigned)touchers);
    atomic_store(&shared->stop, 0);
    if (crowd == MAPPER) {
        pthread_create(&m, NULL, mapper, NULL);
    }
    for (i = 0; i < touchers; i++) {
        if (crowd == PROGRAMS) {
            if (fork() == 0) {
                (void)touch((void *)(long)i);
                _exit(0);
            }
        } else if (pthread_create(&t[i], NULL, touch, (void *)(long)i) != 0) {
            fail("thread");
        }
    }
    for (i = 0; i < touchers; i++) {
        if (crowd == PROGRAMS) {
            (void)wait(NULL);
        } else {
            pthread_join(t[i], NULL);
        }
    }
    atomic_store(&shared->stop, 1);
    if (crowd == MAPPER) {
        pthread_join(m, NULL);
    }
    for (i = 0; i < touchers; i++) {
        for (n = 0; n < PASSES; n++) {
            all[i * PASSES + n] = shared->ns[i][n];
        }
    }
    n = touchers * PASSES;
    qsort(all, (size_t)n, sizeof(all[0]), order);
    printf("ROW %-10s %-8s least %6.0f middle %6.0f\n", kinds[k], crowds[crowd], all[0], all[n / 2]);
    if (crowd == MAPPER) {
        printf("ROW %-10s %-8s least %6.0f middle %6.0f\n", "map", kinds[k], shared->map_ns[0],
               shared->map_ns[0]);
    }
}

int main(int argc, char **argv)
{
    static char page[PAGE];
    const char *top = argc > 1 ? argv[1] : "/mnt";
    char path[256];
    unsigned long n;
    int k, c;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (getpid() == 1) {
        mkdir(top, 0755);
        if (mount("/dev/disk0", top, "ext2", 0, "") != 0) {
            fail("mount");
        }
    }
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    snprintf(path, sizeof(path), "%s/crowd-faults.data", top);
    disk = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    memset(page, 1, sizeof(page));
    for (n = 0; n < PAGES; n++) {
        if (write(disk, page, PAGE) != (ssize_t)PAGE) {
            fail("write");
        }
    }
    if (fsync(disk) != 0) {
        fail("fsync");
    }
    close(disk);
    disk = open(path, O_RDONLY);
    if (disk < 0) {
        fail("open");
    }
    for (k = 0; k < KINDS; k++) {
        for (c = 0; c < CROWDS; c++) {
            row(k, c);
        }
    }
    map_row(1);
    map_row(TOUCHERS);
    close(disk);
    unlink(path);
    printf("crowd-faults: done\n");
    if (getpid() == 1) {
        sync();
        reboot(RB_POWER_OFF);
    }
    return 0;
}
