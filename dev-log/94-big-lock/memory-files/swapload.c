/*
 * swapload: files in memory larger than the machine's, whose pages go to swap
 * and come back while other processes map, cut, punch and seal them.
 *
 * Run as init of a guest of 160 MiB with a swap area of 512 MiB as its disk.
 * Each worker has a memfd, a file of a tmpfs and a
 * shared mapping it forks with, and checks each page against the page's own
 * number. Then the files are smaller, and one process turns the swap area off
 * and on meanwhile. Prints counts, the pages that went out and came in, and the
 * pages left at the end.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/swap.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define WORKERS 6
#define SECONDS 12

/* Half of these is written: 240 MiB together at first, and then 96, which fit
 * in memory when the swap area is turned off. */
static const uint32_t sizes[2] = {20480, 8192};
static uint32_t pages;

struct counts {
    int rounds, faults, offs, refused;
};

static volatile struct counts *all;
static uint32_t seed;

static uint32_t any(uint32_t n)
{
    seed = seed * 1103515245u + 12345u;
    return (seed >> 8) % n;
}

static long now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec;
}

static void bad(const char *what, uint32_t page, uint32_t got)
{
    if (__sync_fetch_and_add(&all->faults, 1) < 20) {
        printf("swapload: fault: %s: page %u has %x: %s\n", what, page, got, strerror(errno));
    }
}

static void swap_on(void)
{
    if (swapon("/dev/disk0", 0) != 0) {
        bad("swapon", 0, 0);
    }
}

static long meminfo(const char *name)
{
    char line[128];
    FILE *f = fopen("/proc/meminfo", "r");
    long v = -1;
    size_t n = strlen(name);

    while (f && fgets(line, sizeof(line), f)) {
        if (strncmp(line, name, n) == 0 && line[n] == ':') {
            v = atol(line + n + 1);
        }
    }
    if (f) {
        fclose(f);
    }
    return v;
}

static long vmstat(const char *name)
{
    char key[64];
    long v, got = -1;
    FILE *f = fopen("/proc/vmstat", "r");

    while (f && fscanf(f, "%63s %ld", key, &v) == 2) {
        if (strcmp(key, name) == 0) {
            got = v;
        }
    }
    if (f) {
        fclose(f);
    }
    return got;
}

/* A page holds the worker's mark and its number at both ends, or zeros. */
static void fill(volatile uint32_t *p, uint32_t mark, uint32_t page)
{
    p[0] = mark | page;
    p[1023] = mark | page;
}

static void check(const char *what, const volatile uint32_t *p, uint32_t mark, uint32_t page,
                  int zero)
{
    uint32_t a = p[0], b = p[1023];

    if ((a != (mark | page) && !(zero && a == 0)) || (b != (mark | page) && !(zero && b == 0))) {
        bad(what, page, a);
    }
}

static void worker(int id)
{
    uint32_t mark = (uint32_t)(id + 1) << 24, i, k;
    long end = now() + SECONDS;
    char name[32];
    int fd;

    seed = (uint32_t)id * 7919u + 1u;
    snprintf(name, sizeof(name), "/t/%d", id);
    while (now() < end) {
        uint32_t cut = 1024 + any(pages - 1024);
        uint32_t *m, buf[1024];
        pid_t pid;
        int st;

        fd = id & 1 ? memfd_create("w", MFD_ALLOW_SEALING) : open(name, O_CREAT | O_RDWR, 0600);
        if (fd < 0 || ftruncate(fd, (off_t)pages * 4096) != 0) {
            bad("make", 0, 0);
            return;
        }
        m = mmap(NULL, (size_t)pages * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        for (i = 0; i < pages; i += 1 + any(3)) {
            fill(m + i * 1024, mark, i);
        }
        pid = fork();
        if (pid == 0) { /* beside the parent, by the file */
            for (k = 0; k < 3000; k++) {
                i = any(cut);
                if (pread(fd, buf, sizeof(buf), (off_t)i * 4096) != sizeof(buf)) {
                    bad("pread", i, 0);
                }
                check("a read", buf, mark, i, 1);
            }
            _exit(0);
        }
        for (k = 0; k < 3000; k++) {
            i = any(cut);
            check("the mapping", m + i * 1024, mark, i, 1);
        }
        if (ftruncate(fd, (off_t)cut * 4096) != 0 ||
            ftruncate(fd, (off_t)pages * 4096) != 0) {
            bad("ftruncate", cut, 0);
        }
        for (i = cut; i < pages; i += 1 + any(64)) {
            if (m[i * 1024] != 0) {
                bad("a page after the cut", i, m[i * 1024]);
            }
        }
        waitpid(pid, &st, 0);
        i = any(cut - 512);
        if (fallocate(fd, FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE, (off_t)i * 4096,
                      512 * 4096) != 0) {
            bad("punch", i, 0);
        }
        for (k = i; k < i + 512; k += 7) {
            if (m[k * 1024 + 1023] != 0) {
                bad("a page of the hole", k, m[k * 1024 + 1023]);
            }
        }
        munmap(m, (size_t)pages * 4096);
        if ((id & 1) && fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE) != 0) {
            bad("the seal", 0, 0);
        }
        for (i = 0; i < cut; i += 1 + any(16)) {
            if (pread(fd, buf, sizeof(buf), (off_t)i * 4096) != sizeof(buf)) {
                bad("the last read", i, 0);
            }
            check("the last read", buf, mark, i, 1);
        }
        close(fd);
        unlink(name);
        __sync_fetch_and_add(&all->rounds, 1);
    }
}

static void switcher(void)
{
    long end = now() + SECONDS;

    while (now() < end) {
        sleep(1);
        if (swapoff("/dev/disk0") == 0) {
            __sync_fetch_and_add(&all->offs, 1);
        } else {
            __sync_fetch_and_add(&all->refused, 1);
        }
        if (swapon("/dev/disk0", 0) != 0 && errno != EBUSY) {
            bad("swapon again", 0, 0);
        }
    }
}

int main(void)
{
    struct statvfs was, is;
    long shmem;
    int i, st, phase;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mkdir("/dev", 0755);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    mkdir("/t", 0755);
    mount("t", "/t", "tmpfs", 0, "size=400m");
    all = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    swap_on();
    statvfs("/t", &was);
    shmem = meminfo("Shmem");
    fflush(stdout);
    for (phase = 0; phase < 2; phase++) {
        pages = sizes[phase];
        for (i = 0; i < WORKERS + phase; i++) {
            if (fork() == 0) {
                if (i < WORKERS) {
                    worker(i);
                } else {
                    switcher();
                }
                _exit(0);
            }
        }
        while (wait(&st) > 0) {
            if (st != 0) {
                bad("a worker's end", 0, (uint32_t)st);
            }
        }
    }
    statvfs("/t", &is);
    printf("swapload: %d rounds, %d faults, swap turned off %d times and refused %d\n", all->rounds,
           all->faults, all->offs, all->refused);
    printf("swapload: %ld pages went to the disk and %ld to the pool, %ld and %ld came back\n",
           vmstat("pswpout"), vmstat("zswpout"), vmstat("pswpin"), vmstat("zswpin"));
    printf("swapload: left: %ld blocks, Shmem %ld kB, swap %ld kB\n",
           (long)(was.f_bfree - is.f_bfree), meminfo("Shmem") - shmem,
           meminfo("SwapTotal") - meminfo("SwapFree"));
    printf("swapload: done\n");
    reboot(RB_POWER_OFF);
    return 0;
}
