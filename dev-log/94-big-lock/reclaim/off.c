/*
 * off.c: swapoff while another program makes a short call. The argument is
 * SHARED,PRIVATE,BALLAST in MiB: the program writes the first two, one process
 * more writes the third so that they go to swap and ends, and swapoff on
 * /dev/disk1 reads them back beside a program that calls sysinfo. Prints what
 * was in swap, the time of the swapoff, that program's calls and the pages that
 * came back wrong.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/swap.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE  4096u
#define WORDS (PAGE / sizeof(uint32_t))

static volatile struct {
    int go, stop;
    unsigned long calls, over;
    uint64_t total, longest;
} *all;

static uint64_t ns(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

/** Fill, or with `look` compare, `n` pages at `m` with words that `seed` gives
 * and that do not compress. Returns the pages that differ. */
static unsigned long fill(uint32_t *m, uint32_t n, uint32_t seed, int look)
{
    unsigned long wrong = 0;
    uint32_t i, w;

    for (i = 0; i < n; i++) {
        uint32_t x = (seed + i) * 2654435761u | 1u;
        int bad = 0;

        for (w = 0; w < WORDS; w++) {
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
            if (!look) {
                m[i * WORDS + w] = x;
            } else {
                bad |= m[i * WORDS + w] != x;
            }
        }
        wrong += (unsigned long)bad;
    }
    return wrong;
}

static uint32_t *map(uint32_t pages, int flags)
{
    void *p = mmap(NULL, (size_t)pages * PAGE, PROT_READ | PROT_WRITE, flags | MAP_ANONYMOUS, -1, 0);

    if (p == MAP_FAILED) {
        printf("off: mmap: %s\n", strerror(errno));
        exit(1);
    }
    return p;
}

/** Write /mnt/area, a file of 256 pages with the header of a swap area. */
static void area_file(void)
{
    static char page[PAGE];
    int fd, i;
    unsigned int *head = (unsigned int *)(void *)(page + 1024);

    if (mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0) {
        printf("off: /mnt: %s\n", strerror(errno));
    }
    fd = open("/mnt/area", O_RDWR | O_CREAT | O_TRUNC, 0600);
    head[0] = 1;
    head[1] = 255;
    memcpy(page + PAGE - 10, "SWAPSPACE2", 10);
    for (i = 0; i < 256; i++) {
        if (write(fd, page, PAGE) != PAGE) {
            printf("off: /mnt/area: %s\n", strerror(errno));
        }
        memset(page, 0, PAGE);
    }
    fsync(fd);
    close(fd);
}

int main(int argc, char **argv)
{
    unsigned int shared = 70, private = 60, ballast = 170;
    uint32_t *s, *p;
    struct sysinfo si;
    uint64_t t;
    unsigned long wrong;
    int rc;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1) {
        sscanf(argv[1], "%u,%u,%u", &shared, &private, &ballast);
    }
    all = (void *)map(1, MAP_SHARED);
    area_file();
    if (swapon("/dev/disk1", 0) != 0) {
        printf("off: swapon: %s\n", strerror(errno));
    }
    s = map(shared * 256u, MAP_SHARED);
    p = map(private * 256u, MAP_PRIVATE);
    fill(s, shared * 256u, 1u, 0);
    fill(p, private * 256u, 1000003u, 0);
    if (fork() == 0) {
        fill(map(ballast * 256u, MAP_PRIVATE), ballast * 256u, 7u, 0);
        _exit(0);
    }
    wait(NULL);
    if (fork() == 0) {
        while (!all->stop) {
            struct sysinfo x;

            t = ns();
            sysinfo(&x);
            t = ns() - t;
            if (all->go) {
                all->calls++;
                all->total += t;
                all->over += t > 1000000u;
                all->longest = t > all->longest ? t : all->longest;
            }
            usleep(100);
        }
        _exit(0);
    }
    if (fork() == 0) {
        while (!all->go) {
        }
        usleep(100000);
        t = ns();
        rc = swapon("/mnt/area", 0);
        t = ns() - t;
        printf("off: a swapon beside it %d in %lu us, the swapoff %s\n", rc, (unsigned long)(t / 1000u),
               all->go ? "still under way" : "over");
        _exit(0);
    }
    usleep(200000);
    sysinfo(&si);
    all->go = 1;
    t = ns();
    rc = swapoff("/dev/disk1");
    t = ns() - t;
    all->go = 0;
    all->stop = 1;
    printf("off: %lu MiB in swap, swapoff %d in %lu ms\n",
           (unsigned long)((uint64_t)(si.totalswap - si.freeswap) * si.mem_unit >> 20), rc,
           (unsigned long)(t / 1000000u));
    wait(NULL);
    wait(NULL);
    printf("off: sysinfo %lu calls, mean %lu us, longest %lu us, over 1 ms %lu\n", all->calls,
           (unsigned long)(all->calls ? all->total / all->calls / 1000u : 0),
           (unsigned long)(all->longest / 1000u), all->over);
    wrong = fill(s, shared * 256u, 1u, 1);
    printf("off: %lu shared and %lu private pages wrong\n", wrong, fill(p, private * 256u, 1000003u, 1));
    return 0;
}
