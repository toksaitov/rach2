/*
 * turns: eight processes on four processors that map, write, share, free and
 * give back pages at once, and what memory they leave behind. The argument is
 * the turns of all and the MiB each process keeps besides and reads through
 * now and then, "100000,0"; with more than memory holds, the guest needs a
 * swap disk. Every page carries the number of its turn and is looked at before
 * it goes, so a frame that two had at once shows. At the end the free memory,
 * the heap, the pages of programs and the charge of the load's group are set
 * against those after a first round of a tenth as many turns. On a kernel with
 * hold.py's holds the page lists are walked too.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PROCS 8
#define PAGE  4096
#define MOST  96 /* pages of a turn */

static volatile long *bad; /* pages that held what they should not */
static int me, dir;
static unsigned long seed;

static unsigned int rnd(unsigned int n)
{
    seed = seed * 1103515245u + 12345u;
    return (unsigned int)(seed >> 16) % n;
}

static char *map(int n, int flags, int fd)
{
    char *p = mmap(NULL, (size_t)n * PAGE, PROT_READ | PROT_WRITE, flags, fd, 0);

    if (p == MAP_FAILED) {
        printf("turns: mmap: %s\n", strerror(errno));
        _exit(1);
    }
    return p;
}

/* Write `tag` at both ends of each page from `from`, and see that it is there. */
static void put(char *p, int from, int n, unsigned int tag)
{
    int i;

    for (i = from; i < n; i++) {
        *(volatile unsigned int *)(void *)(p + (size_t)i * PAGE) = tag + (unsigned int)i;
        *(volatile unsigned int *)(void *)(p + (size_t)i * PAGE + PAGE - 4) = tag + (unsigned int)i;
    }
}

static void see(const char *p, int from, int n, unsigned int tag)
{
    int i;

    for (i = from; i < n; i++) {
        if (*(const volatile unsigned int *)(const void *)(p + (size_t)i * PAGE) != tag + (unsigned int)i ||
            *(const volatile unsigned int *)(const void *)(p + (size_t)i * PAGE + PAGE - 4) !=
                tag + (unsigned int)i) {
            __sync_fetch_and_add(bad, 1);
        }
    }
}

/* See that every page from `from` reads as zeros, as a new one must. */
static void clean(const char *p, int from, int n)
{
    int i, j;

    for (i = from; i < n; i++) {
        const unsigned long *w = (const unsigned long *)(const void *)(p + (size_t)i * PAGE);

        for (j = 0; j < (int)(PAGE / sizeof(*w)) && w[j] == 0; j++) {
        }
        if (j < (int)(PAGE / sizeof(*w))) {
            __sync_fetch_and_add(bad, 1);
        }
    }
}

struct job {
    char *p;
    int n;
    unsigned int tag;
};

/* A thread that frees on its own processor what another took. */
static void *far(void *arg)
{
    struct job *j = arg;
    cpu_set_t s;

    CPU_ZERO(&s);
    CPU_SET(rnd(4), &s);
    sched_setaffinity(0, sizeof(s), &s);
    see(j->p, 0, j->n, j->tag);
    munmap(j->p, (size_t)j->n * PAGE);
    return NULL;
}

static void turn(unsigned int tag)
{
    int n = 1 + (int)rnd(MOST), st, fd, half = n / 2;
    unsigned int kind = rnd(16);
    char name[32], *p;

    if (kind < 6) { /* a private mapping, a part of it given back */
        p = map(n, MAP_PRIVATE | MAP_ANONYMOUS, -1);
        clean(p, 0, n);
        put(p, 0, n, tag);
        madvise(p, (size_t)half * PAGE, MADV_DONTNEED);
        clean(p, 0, half);
        put(p, 0, half, tag);
        see(p, 0, n, tag);
        munmap(p, (size_t)n * PAGE);
    } else if (kind < 8) { /* copies on write */
        p = map(n, MAP_PRIVATE | MAP_ANONYMOUS, -1);
        put(p, 0, n, tag);
        if (fork() == 0) {
            put(p, half, n, tag + 1000);
            see(p, 0, half, tag);
            see(p, half, n, tag + 1000);
            _exit(0);
        }
        put(p, 0, half, tag + 2000);
        see(p, half, n, tag);
        wait(&st);
        see(p, 0, half, tag + 2000);
        munmap(p, (size_t)n * PAGE);
    } else if (kind < 11) { /* a file, in memory or on the disk, cut short */
        sprintf(name, "%s/t%d", kind == 8 ? "/mnt" : "/tmp", me);
        fd = open(name, O_CREAT | O_RDWR | O_TRUNC, 0600);
        if (fd < 0 || ftruncate(fd, (off_t)n * PAGE) != 0) {
            printf("turns: %s: %s\n", name, strerror(errno));
            _exit(1);
        }
        p = map(n, MAP_SHARED, fd);
        put(p, 0, n, tag);
        see(p, 0, n, tag);
        ftruncate(fd, (off_t)half * PAGE);
        see(p, 0, half, tag);
        munmap(p, (size_t)n * PAGE);
        close(fd);
        unlink(name);
    } else if (kind < 14) { /* freed on another processor */
        struct job j;
        pthread_t t;

        p = map(n, MAP_PRIVATE | MAP_ANONYMOUS, -1);
        put(p, 0, n, tag);
        j.p = p;
        j.n = n;
        j.tag = tag;
        if (pthread_create(&t, NULL, far, &j) != 0) {
            far(&j);
        } else {
            pthread_join(t, NULL);
        }
    } else { /* locked in memory, and a huge page now and then */
        n = kind == 15 && rnd(8) == 0 ? 1024 : n;
        p = map(n, MAP_PRIVATE | MAP_ANONYMOUS, -1);
        if (kind == 14) {
            mlock(p, (size_t)n * PAGE);
        }
        put(p, 0, n, tag);
        see(p, 0, n, tag);
        munmap(p, (size_t)n * PAGE);
    }
}

static void load(long turns, int keep)
{
    int i, st, wrong = 0;
    long t;

    for (i = 0; i < PROCS; i++) {
        if (fork() == 0) {
            int n = keep * 256;
            char *p = n ? map(n, MAP_PRIVATE | MAP_ANONYMOUS, -1) : NULL;

            me = i;
            seed = (unsigned long)(turns + i * 7919);
            put(p, 0, n, 0x4B000000u);
            for (t = 0; t < turns / PROCS; t++) {
                turn(0x10000000u * (unsigned int)(1 + i) + (unsigned int)t * 4096u);
                if (n) {
                    int at = (int)rnd((unsigned int)n - 64);

                    see(p, at, at + 64, 0x4B000000u);
                }
            }
            see(p, 0, n, 0x4B000000u);
            _exit(0);
        }
    }
    for (i = 0; i < PROCS; i++) {
        wait(&st);
        wrong |= st;
    }
    if (wrong) {
        printf("turns: a process ended with status 0x%x\n", wrong);
        ++*bad;
    }
}

static const char *const keys[] = {"MemFree:", "HeapPages:", "HeapUsed:", "Shmem:", "Buffers:", "Cached:",
                                   "Active:", "Inactive:", "Unevictable:", "SwapFree:", "RmapRecords:"};
#define KEYS (int)(sizeof(keys) / sizeof(keys[0]))

static long text_of(const char *path, char *text, int size)
{
    int fd = open(path, O_RDONLY);
    long n = fd >= 0 ? (long)read(fd, text, (size_t)size - 1) : -1;

    text[n > 0 ? n : 0] = '\0';
    close(fd);
    return n;
}

/* The figures once nothing waits for a grace period, and the group's charge. */
static void figures(long *v)
{
    struct timespec ms = {0, 20000000};
    static char text[8192];
    const char *at;
    int i, tries;

    sync();
    for (tries = 0; tries < 200; tries++) {
        nanosleep(&ms, NULL);
        text_of("/proc/meminfo", text, sizeof(text));
        at = strstr(text, "RcuPending:");
        if (at && strtol(at + 11, NULL, 10) == 0) {
            break;
        }
    }
    for (i = 0; i < KEYS; i++) {
        at = strstr(text, keys[i]);
        v[i] = at ? strtol(at + strlen(keys[i]), NULL, 10) : -1;
    }
    v[KEYS] = text_of("/sys/fs/cgroup/load/memory.current", text, sizeof(text)) > 0
                  ? strtol(text, NULL, 10) / 1024
                  : -1;
}

int main(int argc, char **argv)
{
    long turns = argc > 1 ? atol(argv[1]) : 100000, before[KEYS + 1], now[KEYS + 1], lists;
    int keep = argc > 1 && strchr(argv[1], ',') ? atoi(strchr(argv[1], ',') + 1) : 0, i, st, fd;
    struct timespec a, b;

    setvbuf(stdout, NULL, _IOLBF, 0);
    bad = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0 ||
        mount("cgroup2", "/sys/fs/cgroup", "cgroup2", 0, NULL) != 0) {
        printf("turns: mount: %s\n", strerror(errno));
    }
    if (keep && syscall(SYS_swapon, "/dev/disk1", 0) != 0) {
        printf("turns: swapon: %s\n", strerror(errno));
    }
    fd = open("/sys/fs/cgroup/cgroup.subtree_control", O_WRONLY);
    write(fd, "+memory", 7);
    close(fd);
    mkdir("/sys/fs/cgroup/load", 0755);
    for (i = 0; i < 2; i++) {
        clock_gettime(CLOCK_MONOTONIC, &a);
        if (fork() == 0) {
            fd = open("/sys/fs/cgroup/load/cgroup.procs", O_WRONLY);
            if (write(fd, "0", 1) != 1) {
                printf("turns: the group: %s\n", strerror(errno));
            }
            close(fd);
            load(i ? turns : turns / 10, keep);
            _exit(0);
        }
        wait(&st);
        clock_gettime(CLOCK_MONOTONIC, &b);
        figures(i ? now : before);
    }
    printf("turns: %ld turns in %ld ms, %d MiB kept by each of %d\n", turns,
           (long)(b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000, keep, PROCS);
    for (i = 0; i <= KEYS; i++) {
        printf("turns: %-14s %8ld before, %8ld after, %+ld\n", i < KEYS ? keys[i] : "the group, KiB",
               before[i], now[i], now[i] - before[i]);
    }
    lists = prctl(0x52414346, 8L, 0L, 0L, 0L);
    if (lists >= 0) {
        printf("turns: frames the page lists have wrong: %ld\n", lists);
    }
    printf("turns: pages that held what they should not: %ld\n", *bad);
    return 0;
}
