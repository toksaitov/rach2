/*
 * holes.c: what a mapping without an address costs in a space of many
 * regions, as /sbin/init of a guest: pairs of mmap and munmap of one page
 * and, between them, of 3 MiB, which only a wide hole takes, with the
 * regions the searches looked at; a page taken from the middle of a region
 * and given back; and the addresses a fixed list of random calls gets, as a
 * sum to compare between kernels.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <time.h>
#include <unistd.h>

#define PG 4096ul
#define SLOTS 4096
#define CALLS 200000

static int failures;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

/** The value of vm_gap_steps in /proc/stat. */
static unsigned steps(void)
{
    static char b[65536];
    int fd = open("/proc/stat", O_RDONLY);
    size_t n = 0;
    ssize_t k;
    char *p;

    while (fd >= 0 && (k = read(fd, b + n, sizeof(b) - 1 - n)) > 0) {
        n += (size_t)k;
    }
    close(fd);
    b[n] = 0;
    p = strstr(b, "vm_gap_steps ");
    return p ? (unsigned)strtoul(p + 13, NULL, 10) : 0;
}

static char *map(size_t len, int prot)
{
    char *p = mmap(NULL, len, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);

    if (p == MAP_FAILED) {
        failures++;
        printf("FAIL mmap of %zu: %s\n", len, strerror(errno));
    }
    return p;
}

/** Time the calls in a space with `regions` regions more, a page of no
 * access between each two and a hole of one page after every eighth. */
static void times(int regions)
{
    size_t len = (size_t)regions * 2 * PG;
    char *base = map(len, PROT_NONE), *p, *q;
    unsigned s;
    double t;
    int i, n = 4000;

    for (i = 0; i < regions; i += 2) {
        mprotect(base + i * 2 * PG, PG, PROT_READ);
        if (i % 16 == 0) {
            munmap(base + (i * 2 + 2) * PG, PG);
        }
    }
    for (i = 0; i < regions / 16 + 8; i++) {
        map(PG, i & 1 ? PROT_READ : PROT_NONE); /* fill the small holes */
    }
    s = steps();
    t = now();
    for (i = 0; i < n; i++) {
        p = map(PG, PROT_READ | PROT_EXEC);
        q = map(768 * PG, PROT_NONE);
        munmap(p, PG);
        munmap(q, 768 * PG);
    }
    t = now() - t;
    printf("ROW %d regions: %.2f us for a pair of mmap and munmap, %.1f regions a search\n", regions,
           t / n / 2, (double)(steps() - s) / n / 2);
    t = now();
    for (i = 0; i < n; i++) {
        p = base + (size_t)(i * 37 % (regions / 2)) * 4 * PG;
        munmap(p, PG);
        if (mmap(p, PG, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != p) {
            failures++;
        }
    }
    printf("ROW %d regions: %.2f us for a page taken out and put back\n", regions, (now() - t) / n);
    munmap(base, len);
}

/** A fixed list of random mmap and munmap; the sum is of every address the
 * calls got, from the first one's, so that it does not depend on where the
 * space was laid out. */
static void answers(void)
{
    static struct {
        char *at;
        size_t len;
    } slot[SLOTS];
    uint32_t x = 7, sum = 0;
    char *first = map(PG, PROT_NONE);
    int i;

    for (i = 0; i < CALLS; i++) {
        uint32_t k, r;

        x = x * 1664525u + 1013904223u;
        k = (x >> 8) % SLOTS;
        r = x >> 20;
        if (slot[k].at) {
            size_t cut = r & 1 ? slot[k].len : (slot[k].len / PG + 1) / 2 * PG;

            munmap(slot[k].at, cut);
            slot[k].at = cut < slot[k].len ? slot[k].at + cut : NULL;
            slot[k].len -= cut;
        } else {
            slot[k].len = (1 + r % (r & 64 ? 700 : 9)) * PG;
            slot[k].at = map(slot[k].len, r & 128 ? PROT_READ : PROT_NONE);
            sum = sum * 31u + (uint32_t)((first - slot[k].at) / (ptrdiff_t)PG);
        }
    }
    printf("ROW %d random calls: sum of the addresses %08x\n", CALLS, sum);
}

int main(void)
{
    mount("proc", "/proc", "proc", 0, NULL);
    setvbuf(stdout, NULL, _IOLBF, 0);
    times(200);
    times(2000);
    times(16000);
    answers();
    printf(failures ? "HOLES FAIL %d\n" : "HOLES OK\n", failures);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
