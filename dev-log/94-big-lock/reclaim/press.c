/*
 * press.c: a shortage of memory with swap, and what it costs others. The
 * argument is WRITERS,SECONDS,PLAIN: so many programs write and read back a
 * mapping each, together twice the machine's memory, at random, with pages that
 * do not compress and so go to the disk unless PLAIN is 1; one more makes a short
 * call that takes the big lock where that is left (sysinfo) and one that touches
 * a page of its own and gives it back. Prints the calls each made and the longest
 * one, the pages moved, and the holds of the big lock by what began them.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/swap.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE 4096u

struct beside {
    unsigned long calls;
    uint64_t total, longest;
    unsigned long over_1ms, over_10ms;
};

static volatile struct {
    unsigned long wrong, rounds[16];
    struct beside sys, touch;
    int go, stop;
} *all;

static uint64_t ns(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static int plain;

static uint32_t any(uint32_t *seed, uint32_t n)
{
    *seed = *seed * 1103515245u + 12345u;
    return (*seed >> 8) % n;
}

/* Each page holds its number and the round it was last written in. */
static void writer(int id, uint32_t pages)
{
    uint32_t seed = (uint32_t)id * 7919u + 1u, i, page;
    uint32_t *seen = calloc(pages, sizeof(*seen));
    volatile uint32_t *m = mmap(NULL, (size_t)pages * PAGE, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    madvise((void *)m, (size_t)pages * PAGE, MADV_NOHUGEPAGE);
    while (!all->go) {
        usleep(1000);
    }
    for (i = 1; !all->stop; i++) {
        page = i <= pages ? i - 1u : any(&seed, pages);
        if (m[page * 1024u] != seen[page] || (seen[page] && m[page * 1024u + 1023u] != ~page)) {
            __sync_fetch_and_add(&all->wrong, 1);
        }
        if (!seen[page] && !plain) {
            uint32_t w;

            for (w = 1; w < 1023u; w++) {
                seed ^= seed << 13;
                seed ^= seed >> 17;
                seed ^= seed << 5;
                m[page * 1024u + w] = seed;
            }
        }
        seen[page] = i;
        m[page * 1024u] = i;
        m[page * 1024u + 1u + i % 1000u] = i;
        m[page * 1024u + 1023u] = ~page;
        all->rounds[id]++;
    }
}

static void took(volatile struct beside *b, uint64_t t)
{
    b->calls++;
    b->total += t;
    b->longest = t > b->longest ? t : b->longest;
    b->over_1ms += t > 1000000u;
    b->over_10ms += t > 10000000u;
}

static void beside(int touches)
{
    char *p = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    struct sysinfo si;
    uint64_t t;

    while (!all->go) {
        usleep(1000);
    }
    while (!all->stop) {
        t = ns();
        if (touches) {
            *(volatile char *)p = 1;
        } else {
            sysinfo(&si);
        }
        took(touches ? &all->touch : &all->sys, ns() - t);
        if (touches) {
            madvise(p, PAGE, MADV_DONTNEED);
        }
        usleep(100);
    }
}

static void show(const char *what, volatile struct beside *b)
{
    printf("press: %-6s %lu calls, mean %lu us, longest %lu us, over 1 ms %lu, over 10 ms %lu\n",
           what, b->calls, (unsigned long)(b->calls ? b->total / b->calls / 1000u : 0),
           (unsigned long)(b->longest / 1000u), b->over_1ms, b->over_10ms);
}

/* The lines of `path` that hold one of `words`, or every line of a hold. */
static void lines(const char *path, const char *const *words)
{
    char line[512];
    FILE *f = fopen(path, "r");
    int i;

    while (f && fgets(line, sizeof(line), f)) {
        if (!words) {
            char kind[16];
            unsigned long nr, calls, wall, holds = 0, held, waited;

            if (sscanf(line, "%15s %lu %lu %lu %lu %lu %lu", kind, &nr, &calls, &wall, &holds,
                       &held, &waited) == 7 && holds > 20) {
                printf("press: hold %s", line);
            }
            continue;
        }
        for (i = 0; words[i]; i++) {
            if (!strncmp(line, words[i], strlen(words[i]))) {
                printf("press: %s", line);
            }
        }
    }
    if (f) {
        fclose(f);
    }
}

int main(int argc, char **argv)
{
    static const char *const moved[] = {"pswpin", "pswpout", "pgsteal_", "pgscan_", "allocstall",
                                        "pageoutrun", "oom_kill", "zswpout", NULL};
    static const char *const every[] = {"", NULL};
    int writers = 3, seconds = 8, i, st;
    struct sysinfo si;
    uint32_t pages;
    unsigned long sum = 0;
    int fd;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1) {
        sscanf(argv[1], "%d,%d,%d", &writers, &seconds, &plain);
    }
    all = mmap(NULL, sizeof(*all), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (swapon("/dev/disk1", 0) != 0) {
        printf("press: swapon: %s\n", strerror(errno));
    }
    sysinfo(&si);
    pages = (uint32_t)((uint64_t)si.totalram * si.mem_unit * 2u / PAGE / (unsigned)writers);
    for (i = 0; i < writers + 2; i++) {
        if (fork() == 0) {
            if (i < writers) {
                writer(i, pages);
            } else {
                beside(i > writers);
            }
            _exit(0);
        }
    }
    sleep(1);
    fd = open("/sys/kernel/debug/bkl/calls", O_WRONLY);
    if (fd >= 0) {
        write(fd, "0", 1);
        close(fd);
    }
    all->go = 1;
    sleep((unsigned)seconds);
    lines("/sys/kernel/debug/bkl/calls", NULL);
    all->stop = 1;
    for (i = 0; i < writers + 2; i++) {
        wait(&st);
        if (st != 0) {
            printf("press: a program ended with 0x%x\n", st);
        }
    }
    for (i = 0; i < writers; i++) {
        sum += all->rounds[i];
    }
    printf("press: %d writers of %u pages: %lu pages written, %lu wrong\n", writers, pages, sum,
           all->wrong);
    show("sysinfo", &all->sys);
    show("touch", &all->touch);
    lines("/proc/vmstat", moved);
    lines("/sys/kernel/debug/mem_lock", every);
    lines("/sys/kernel/debug/reclaim", every);
    return 0;
}
