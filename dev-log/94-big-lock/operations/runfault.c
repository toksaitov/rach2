/* runfault: whether the pages one read fault maps around its own hold the
 * file's bytes, are counted, and give their frames back.
 *
 * It works on an ext2 file system at /mnt, which it mounts from /dev/disk0,
 * or in the directory $D. Three threads map windows of a file that stays as
 * it is, touch one page in sixteen and compare every page; two read a file
 * that a third cuts to nothing and writes again, and may get SIGBUS there but
 * no other page's bytes; one fills and checks anonymous memory, where a frame
 * given back too early would show. Before and after them one thread counts the
 * pages a walk by sixteens maps, and maps and removes files of 8 MiB, whose
 * frames must all come back. The argument is the seconds the threads run. */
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
#include <unistd.h>

#define PAGE    4096
#define WORDS   (PAGE / sizeof(unsigned))
#define AROUND  16
#define STEADY  1536 /* pages: over one leaf of 1,024 of the kernel's table */
#define CUT     200
#define REMOVED 2048
#define COPIES  100
#define KIB     4 /* of a page */

static const char *dir = "/mnt";
static int steady_fd, cut_fd, failures;
static volatile int stop;
static long mappings, compared, truncations, bus_errors;
static __thread sigjmp_buf back;
static __thread volatile int reading;

static void fail(const char *what, long a, long b)
{
    if (__sync_fetch_and_add(&failures, 1) < 10) {
        printf("runfault: FAIL: %s: %ld %ld\n", what, a, b);
    }
}

static void on_bus(int sig)
{
    (void)sig;
    if (!reading) {
        _exit(9);
    }
    siglongjmp(back, 1);
}

/* The number after `key` at the start of a line of `file`, or 0. */
static long field(const char *file, const char *key)
{
    char line[128];
    long value = 0;
    FILE *f = fopen(file, "r");

    while (f && fgets(line, sizeof(line), f)) {
        if (!strncmp(line, key, strlen(key))) {
            value = atol(line + strlen(key));
        }
    }
    if (f) {
        fclose(f);
    }
    return value;
}

/* KiB of files that the process has mapped and in memory. */
static long resident(void)
{
    return field("/proc/self/status", "RssFile:") + field("/proc/self/status", "RssShmem:");
}

static int make(const char *name)
{
    char path[128];
    int fd;

    snprintf(path, sizeof(path), "%s/%s", dir, name);
    fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        fail("open", errno, 0);
        exit(1);
    }
    return fd;
}

/* Write `pages` pages at the start of `fd`: the number of each in its first
 * word and the complement in its last. */
static void fill(int fd, long pages)
{
    unsigned page[WORDS];
    long i;

    memset(page, 0, sizeof(page));
    for (i = 0; i < pages; i++) {
        page[0] = i;
        page[WORDS - 1] = ~(unsigned)i;
        if (pwrite(fd, page, PAGE, i * PAGE) != PAGE) {
            fail("write", errno, i);
        }
    }
}

static unsigned *map(int fd, long first, long pages, int prot, int flags)
{
    unsigned *m = mmap(NULL, pages * PAGE, prot, flags, fd, first * PAGE);

    if (m == MAP_FAILED) {
        fail("mmap", errno, pages);
        exit(1);
    }
    return m;
}

static void *steady_reader(void *arg)
{
    unsigned seed = (unsigned)(long)arg * 7919u + 1u;

    while (!stop) {
        long first = rand_r(&seed) % STEADY, n = 1 + rand_r(&seed) % CUT, i;
        int kind = rand_r(&seed) % 3;
        unsigned *m;

        n = first + n > STEADY ? STEADY - first : n;
        m = map(steady_fd, first, n, kind == 2 ? PROT_READ | PROT_WRITE : PROT_READ,
                kind == 1 ? MAP_SHARED : MAP_PRIVATE);
        for (i = rand_r(&seed) % AROUND; i < n; i += AROUND) {
            (void)*(volatile unsigned *)&m[i * WORDS];
            if (kind == 2) {
                m[i * WORDS + 5] = 77;
            }
        }
        for (i = 0; i < n; i++) {
            if (m[i * WORDS] != (unsigned)(first + i) ||
                m[i * WORDS + WORDS - 1] != ~(unsigned)(first + i)) {
                fail("page of the steady file", first + i, m[i * WORDS]);
            }
        }
        munmap(m, n * PAGE);
        __sync_fetch_and_add(&mappings, 1);
        __sync_fetch_and_add(&compared, n);
    }
    return NULL;
}

static void *cutter(void *arg)
{
    (void)arg;
    while (!stop) {
        if (ftruncate(cut_fd, 0) != 0) {
            fail("ftruncate", errno, 0);
        }
        fill(cut_fd, CUT);
        truncations++;
        usleep(500);
    }
    return NULL;
}

static void *cut_reader(void *arg)
{
    unsigned seed = (unsigned)(long)arg * 31u + 5u;

    while (!stop) {
        volatile unsigned *m =
            map(cut_fd, 0, CUT, PROT_READ, rand_r(&seed) % 2 ? MAP_SHARED : MAP_PRIVATE);
        volatile long i;

        if (sigsetjmp(back, 1) == 0) {
            reading = 1;
            for (i = rand_r(&seed) % AROUND; i < CUT; i++) {
                unsigned v = m[i * WORDS];

                if (v != 0 && v != (unsigned)i) {
                    fail("page of the file cut", i, v);
                }
            }
        } else {
            __sync_fetch_and_add(&bus_errors, 1);
        }
        reading = 0;
        munmap((void *)m, CUT * PAGE);
    }
    return NULL;
}

static void *anonymous(void *arg)
{
    unsigned seed = (unsigned)(long)arg + 3u;

    while (!stop) {
        long n = 1 + rand_r(&seed) % 300, i;
        unsigned *m = map(-1, 0, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS);

        for (i = 0; i < n; i++) {
            m[i * WORDS] = i ^ 0xA5A5;
        }
        for (i = 0; i < n; i++) {
            if (m[i * WORDS] != (unsigned)(i ^ 0xA5A5) || m[i * WORDS + 1] != 0) {
                fail("anonymous page", i, m[i * WORDS]);
            }
        }
        munmap(m, n * PAGE);
    }
    return NULL;
}

/* Touch one page in sixteen of the steady file: all are mapped then, and the
 * count of resident pages, of which each processor keeps some back, follows
 * them, the private copies and the unmap to 1 MiB. */
static void count_pages(void)
{
    static uint64_t entries[STEADY];
    unsigned *m = map(steady_fd, 0, STEADY, PROT_READ | PROT_WRITE, MAP_PRIVATE);
    long before = resident(), with, after, i, missing = 0;
    int fd = open("/proc/self/pagemap", O_RDONLY);

    for (i = 0; i < STEADY; i += AROUND) {
        (void)*(volatile unsigned *)&m[i * WORDS];
    }
    with = resident();
    if (pread(fd, entries, sizeof(entries), (long)m / PAGE * 8) == sizeof(entries)) {
        for (i = 0; i < STEADY; i++) {
            missing += !(entries[i] >> 63);
        }
    }
    close(fd);
    for (i = 0; i < COPIES; i++) {
        m[i * WORDS] = 1;
    }
    after = resident();
    printf("runfault: resident KiB of files: %ld, then %ld, %ld after %d private copies\n", before,
           with, after, COPIES);
    if (missing) {
        fail("pages around a fault not mapped", missing, 0);
    }
    if (labs(with - before - STEADY * KIB) > 1024 || labs(with - after - COPIES * KIB) > 1024) {
        fail("count of resident pages", with - before, with - after);
    }
    munmap(m, STEADY * PAGE);
    if (labs(resident() - before) > 1024) {
        fail("count of resident pages after the unmap", resident(), before);
    }
}

/* Map and remove twenty files of 8 MiB, each twice, since the file cache
 * lends the pages to the second mapping: at most `most` KiB of the memory
 * available may be gone after them. */
static void give_back(long most)
{
    char path[128];
    long i, before = 0, after;
    int round, again, fd;

    snprintf(path, sizeof(path), "%s/removed", dir);
    for (round = 0; round < 24; round++) {
        if (round == 4) {
            before = field("/proc/meminfo", "MemAvailable:");
        }
        fd = make("removed");
        fill(fd, REMOVED);
        for (again = 0; again < 2; again++) {
            unsigned *m = map(fd, 0, REMOVED, PROT_READ, again ? MAP_PRIVATE : MAP_SHARED);

            for (i = 0; i < REMOVED; i += AROUND) {
                if (m[i * WORDS] != (unsigned)i) {
                    fail("page of a new file", i, m[i * WORDS]);
                }
            }
            munmap(m, REMOVED * PAGE);
        }
        close(fd);
        unlink(path);
    }
    after = field("/proc/meminfo", "MemAvailable:");
    printf("runfault: available KiB: %ld, then %ld after 20 files\n", before, after);
    if (before - after > most) {
        fail("frames that did not come back", before, after);
    }
}

int main(int argc, char **argv)
{
    static void *(*const run[])(void *) = {steady_reader, steady_reader, steady_reader, cutter,
                                           cut_reader,    cut_reader,    anonymous};
    enum { THREADS = sizeof(run) / sizeof(run[0]) };
    pthread_t thread[THREADS];
    struct sigaction sa;
    long i;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (getenv("D")) {
        dir = getenv("D");
    } else if (mount("/dev/disk0", dir, "ext2", 0, NULL) != 0) {
        perror("runfault: mount");
        return 2;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_bus;
    sigaction(SIGBUS, &sa, NULL);
    steady_fd = make("steady");
    fill(steady_fd, STEADY);
    cut_fd = make("cut");
    count_pages();
    give_back(40 * 1024);
    for (i = 0; i < THREADS; i++) {
        pthread_create(&thread[i], NULL, run[i], (void *)i);
    }
    sleep(argc > 1 ? atoi(argv[1]) : 5);
    stop = 1;
    for (i = 0; i < THREADS; i++) {
        pthread_join(thread[i], NULL);
    }
    count_pages();
    give_back(4 * 1024);
    printf("runfault: %s: %ld mappings, %ld pages compared, %ld truncations, %ld SIGBUS\n",
           failures ? "FAILED" : "ok", mappings, compared, truncations, bus_errors);
    return failures != 0;
}
