/*
 * protect.c: mprotect(2) beside threads, as /sbin/init of a guest: its time
 * over a large reservation, alone and beside a holder of the big lock; the
 * regions that a fixed list of random changes leaves, as a sum to compare
 * between kernels; and what a store and a system call's copy meet on a page
 * whose rights another thread changes. `protect.part=times`, `changes` or
 * `race` on the kernel's command line runs that part alone.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PG 4096ul
#define WIDE (sizeof(void *) == 8)

static int failures;
static volatile int stop;

static void check(int ok, const char *what)
{
    if (!ok) {
        failures++;
        printf("FAIL %s (errno %d)\n", what, errno);
    }
}

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

/* Hold the big lock most of the time: the text of a /proc file. */
static void *holder(void *arg)
{
    char b[8192];

    (void)arg;
    while (!stop) {
        int fd = open("/proc/stat", O_RDONLY);

        while (read(fd, b, sizeof(b)) > 0) {
        }
        close(fd);
    }
    return NULL;
}

/* Open pieces of a reservation, as an allocator does, and touch the first
 * page of each: microseconds a call. */
static double pieces(size_t space, size_t piece, int n)
{
    char *p = mmap(NULL, space, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    double t = 0, a;
    int i;

    check(p != MAP_FAILED, "reservation");
    for (i = 0; i < n; i++) {
        char *q = p + (space / n * i & ~(piece - 1));

        a = now();
        if (mprotect(q, piece, PROT_READ | PROT_WRITE) != 0) {
            check(0, "piece");
        }
        t += now() - a;
        *q = 1;
    }
    munmap(p, space);
    return t / n;
}

/* The lines that debugfs's bkl/calls has for mmap, mprotect and munmap: the
 * call's number, the calls, a time not taken here, the takes of the big lock,
 * and the microseconds held and waited. */
static void lock_takes(const char *when)
{
    static const int calls[3] = { WIDE ? 9 : 192, WIDE ? 10 : 125, WIDE ? 11 : 91 };
    FILE *f = fopen("/sys/kernel/debug/bkl/calls", "r");
    char line[256];

    while (f && fgets(line, sizeof(line), f)) {
        int nr, i;

        for (i = 0; sscanf(line, "syscall %d ", &nr) == 1 && i < 3; i++) {
            if (nr == calls[i]) {
                printf("takes %s: %s", when, line);
            }
        }
    }
    if (f) {
        fclose(f);
    }
}

/* Map as a program loader does, a reservation and three segments over it,
 * and unmap it: microseconds a round. */
static double loads(int n)
{
    double t = now();
    int i, j;

    for (i = 0; i < n; i++) {
        char *p = mmap(NULL, 64 * PG, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

        for (j = 1; j < 4; j++) {
            mmap(p + j * 16 * PG, 16 * PG, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        }
        p[16 * PG] = 1;
        munmap(p, 64 * PG);
    }
    return (now() - t) / n;
}

static void times(void)
{
    size_t space = WIDE ? (size_t)1 << 34 : (size_t)1 << 29;
    pthread_t th[2];
    int i;

    lock_takes("before");
    printf("alone: %.2f us a call\n", pieces(space, 65536, 2000));
    printf("loads alone: %.2f us a round\n", loads(2000));
    lock_takes("alone");
    for (i = 0; i < 2; i++) {
        pthread_create(&th[i], NULL, holder, NULL);
    }
    printf("beside two holders: %.2f us a call\n", pieces(space, 65536, 2000));
    printf("loads beside: %.2f us a round\n", loads(500));
    stop = 1;
    for (i = 0; i < 2; i++) {
        pthread_join(th[i], NULL);
    }
    stop = 0;
    lock_takes("beside");
}

static uint32_t seed = 6899;

static uint32_t rnd(uint32_t n)
{
    seed = seed * 1103515245u + 12345u;
    return (seed >> 8) % n;
}

#define BASE ((char *)(uintptr_t)0x50000000)
#define PAGES 3072u

/* Add the regions of [BASE, BASE + PAGES) and the flags smaps gives them to
 * the sum `h`. */
static uint32_t regions(uint32_t h, const char *path)
{
    FILE *f = fopen(path, "r");
    char line[512];
    int in = 0;

    while (f && fgets(line, sizeof(line), f)) {
        unsigned long a, b;
        char *c;

        if (sscanf(line, "%lx-%lx ", &a, &b) == 2) {
            in = a >= (unsigned long)BASE && b <= (unsigned long)BASE + PAGES * PG;
        }
        if (in) {
            for (c = line; *c; c++) {
                h = (h ^ (unsigned char)*c) * 16777619u;
            }
        }
    }
    if (f) {
        fclose(f);
    }
    return h;
}

/* 3,000 changes of one window, and the regions after each. */
static void changes(void)
{
    static const int prots[] = { PROT_NONE, PROT_READ, PROT_READ | PROT_WRITE,
                                 PROT_READ | PROT_WRITE, PROT_READ | PROT_EXEC };
    int mem = open("/proc/self/mem", O_RDWR);
    int fd = open("/file", O_RDWR | O_CREAT, 0600), i, st;
    uint32_t h = 2166136261u, forced = 0;
    char buf[PG];

    memset(buf, 7, sizeof(buf));
    for (i = 0; i < 256; i++) {
        check(write(fd, buf, sizeof(buf)) == (ssize_t)PG, "file");
    }
    mmap(BASE, PAGES * PG, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1,
         0);
    for (i = 0; i < 3000; i++) {
        uint32_t at = rnd(PAGES - 600), n = 1 + rnd(rnd(4) ? 12 : 600), op = rnd(16), j;
        char *p = BASE + at * PG;
        int rc = 0;

        if (op < 8) {
            rc = mprotect(p, n * PG, prots[rnd(5)]);
        } else if (op < 11) {
            for (j = 0; j < n && j < 20; j++) {
                /* a store only where the page may be written */
                rc += read(open("/dev/zero", O_RDONLY | O_CLOEXEC), p + j * PG, 1) == 1;
                close(fd + 1);
            }
        } else if (op == 11) {
            mmap(p, n * PG, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
        } else if (op == 12) {
            mmap(p, (n % 200 + 1) * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fd,
                 rnd(50) * PG);
        } else if (op == 13) {
            munmap(p, n * PG);
        } else if (op == 14) {
            rc = madvise(p, n * PG, MADV_DONTNEED);
        } else if (i % 5 == 0) {
            fflush(stdout);
            if (fork() == 0) {
                mprotect(p, n * PG, PROT_READ | PROT_WRITE);
                _exit(regions(0, "/proc/self/smaps") & 127);
            }
            wait(&st);
            rc = st;
        } else {
            /* a store by force, into pages of any protection */
            for (j = 0; j < 3; j++) {
                rc += pwrite(mem, "x", 1, (off_t)(uintptr_t)(p + j * PG)) == 1;
            }
            forced += (uint32_t)rc;
        }
        h = (h ^ (uint32_t)rc) * 16777619u;
        h = regions(h, i % 10 ? "/proc/self/maps" : "/proc/self/smaps");
        if (i % 500 == 499) {
            printf("changes %d: %08x, %u stores by force\n", i + 1, h, forced);
        }
    }
    munmap(BASE, PAGES * PG);
    close(fd);
    close(mem);
}

static __thread sigjmp_buf back;
static __thread volatile sig_atomic_t armed;

static void fault(int sig)
{
    if (!armed) {
        _exit(100 + sig);
    }
    siglongjmp(back, 1);
}

static char *volatile shared;
static volatile unsigned long stores, faults, copies, refused;

/* Store into the first word of each page without end. */
static void *writer(void *arg)
{
    size_t n = (size_t)arg, i = 0;

    armed = 1;
    while (!stop) {
        if (sigsetjmp(back, 1) == 0) {
            for (; !stop; i++) {
                __atomic_fetch_add((unsigned long *)(shared + i % n * PG), 1, __ATOMIC_RELAXED);
                stores++;
            }
        } else {
            faults++;
            i++;
        }
    }
    armed = 0;
    return NULL;
}

/* Have the kernel write into the pages: through a file whose read holds the
 * big lock and through a pipe, whose does not. */
static void *copier(void *arg)
{
    size_t n = (size_t)arg, i;
    int fd = open("/proc/stat", O_RDONLY), p[2];
    char own[8];

    if (pipe(p) != 0) {
        return NULL;
    }
    for (i = 0; !stop; i++) {
        char *q = shared + i % n * PG + 64;
        ssize_t r = pread(fd, q, 100, 0);

        if (r == 100) {
            copies++;
        } else if (r < 0 && errno == EFAULT) {
            refused++;
        } else {
            check(0, "pread's answer");
        }
        if (write(p[1], "12345678", 8) == 8 && read(p[0], q + 200, 8) != 8 &&
            read(p[0], own, 8) != 8) {
            check(0, "the pipe's bytes");
        }
    }
    close(fd);
    close(p[0]);
    close(p[1]);
    return NULL;
}

/* `rounds` changes of `n` pages' rights beside two writers and two copiers.
 * After a change that takes the write away no word may change; after one
 * that gives it a store by the caller succeeds. */
static void race(const char *name, size_t n, int huge, int rounds)
{
    size_t bytes = n * PG;
    char *p = mmap(NULL, bytes + (4ul << 20), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
                   -1, 0);
    pthread_t th[4];
    int i, bad = 0;

    shared = (char *)(((uintptr_t)p + (2ul << 20) - 1) & ~((2ul << 20) - 1));
    madvise(shared, bytes, huge ? MADV_HUGEPAGE : MADV_NOHUGEPAGE);
    memset(shared, 0, bytes);
    stores = faults = copies = refused = 0;
    for (i = 0; i < 4; i++) {
        pthread_create(&th[i], NULL, i < 2 ? writer : copier, (void *)n);
    }
    for (i = 0; i < rounds; i++) {
        size_t at = rand() % n, len = 1 + rand() % (n - at), j;
        char *q = shared + at * PG;
        int prot = i % 3 == 0 ? PROT_NONE : PROT_READ;

        check(mprotect(q, len * PG, prot) == 0, "narrow");
        if (prot == PROT_READ) {
            unsigned long was[8];

            for (j = 0; j < 8; j++) {
                was[j] = *(volatile unsigned long *)(q + j % len * PG);
            }
            for (j = 0; j < 200; j++) {
                __asm__ volatile("pause");
            }
            for (j = 0; j < 8; j++) {
                bad += was[j] != *(volatile unsigned long *)(q + j % len * PG);
            }
        }
        check(mprotect(q, len * PG, PROT_READ | PROT_WRITE) == 0, "widen");
        for (j = 0; j < len; j += 1 + len / 16) {
            __atomic_fetch_add((unsigned long *)(q + j * PG), 1, __ATOMIC_RELAXED);
        }
    }
    stop = 1;
    for (i = 0; i < 4; i++) {
        pthread_join(th[i], NULL);
    }
    stop = 0;
    check(bad == 0, "a store after mprotect took the write");
    printf("race %s: %s: stores %d faults %d copies %d refused %d\n", name, bad ? "bad" : "ok",
           stores > 0, faults > 0, copies > 0, refused > 0);
    munmap(p, bytes + (4ul << 20));
}

/* Whether the command line asks for `part`, or for none. */
static int wanted(const char *part)
{
    char b[4096] = "", *c;
    int fd = open("/proc/cmdline", O_RDONLY);

    if (read(fd, b, sizeof(b) - 1) < 0) {
        b[0] = 0;
    }
    close(fd);
    c = strstr(b, "protect.part=");
    return !c || strncmp(c + 13, part, strlen(part)) == 0;
}

/* Replace pages by MAP_FIXED beside the writers and copiers of `race`: a new
 * page reads as zeros where only this thread stored. */
static void replace(size_t n, int rounds)
{
    pthread_t th[4];
    int i, bad = 0;

    shared = mmap(NULL, n * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    faults = refused = 0;
    for (i = 0; i < 4; i++) {
        pthread_create(&th[i], NULL, i < 2 ? writer : copier, (void *)n);
    }
    for (i = 0; i < rounds; i++) {
        size_t at = rand() % n, len = 1 + rand() % (n - at), j;
        char *q = shared + at * PG;

        for (j = 0; j < len; j++) {
            q[j * PG + 2048] = 90;
        }
        if (mmap(q, len * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1,
                 0) != q) {
            check(0, "replace");
        }
        for (j = 0; j < len; j++) {
            bad += q[j * PG + 2048] != 0;
        }
    }
    stop = 1;
    for (i = 0; i < 4; i++) {
        pthread_join(th[i], NULL);
    }
    stop = 0;
    check(bad == 0, "an old page after MAP_FIXED");
    printf("replace: %s: faults %lu refused %lu\n", bad ? "bad" : "ok", faults, refused);
    munmap(shared, n * PG);
}

int main(void)
{
    struct sigaction sa;
    double t = now();

    setvbuf(stdout, NULL, _IOLBF, 0);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    mount("sys", "/sys", "sysfs", 0, NULL);
    mount("debug", "/sys/kernel/debug", "debugfs", 0, NULL);
    if (access("/dev/zero", R_OK) != 0) {
        printf("no /dev/zero\n");
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = fault;
    sa.sa_flags = SA_NODEFER;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    if (wanted("times")) {
        usleep(700000); /* the kernel's own start holds the lock meanwhile */
        times();
    }
    if (wanted("changes")) {
        changes();
    }
    if (wanted("race")) {
        race("8 pages", 8, 0, 20000);
        race("600 pages", 600, 0, 4000);
        race("4 MiB of huge pages", 1024, 1, 4000);
        replace(64, 20000);
    }
    printf("PROTECT %s in %.1f s\n", failures ? "FAILED" : "OK", (now() - t) / 1e6);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
