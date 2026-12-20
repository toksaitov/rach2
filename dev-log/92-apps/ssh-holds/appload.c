/* appload: a stand-in for one of case 1's programs in QEMU (ssh-holds.md),
 * and a probe that times a call taking the big lock every 10 ms. */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#define PAGE 4096ul
#define MIB  1048576ul

/* One program's memory, which its threads share. */
static unsigned char *ro;   /* the file mapped shared and read-only */
static unsigned char *db;   /* the file mapped shared and written */
static unsigned char *heap; /* anonymous memory */
static unsigned long ro_pages, db_pages, heap_pages;
static volatile unsigned long touches;
static volatile int stop;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned long calls; /* a system call every `calls` touches, or none */
static int ro_fd = -1;

/** Say what failed, with errno's text, and exit 1. */
static void die(const char *what)
{
    fprintf(stderr, "appload: %s: %s\n", what, strerror(errno));
    exit(1);
}

/** Milliseconds of CLOCK_MONOTONIC. */
static double now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

/** One step of xorshift64*. */
static uint64_t next(uint64_t *x)
{
    *x ^= *x >> 12;
    *x ^= *x << 25;
    *x ^= *x >> 27;
    return *x * 0x2545f4914f6cdd1dull;
}

/** Make `path` a file of `mib` MiB of bytes that compress poorly, unless it
 * has that size already, and map it shared, writable when `rw`. */
static unsigned char *map_file(const char *path, unsigned long mib, int rw)
{
    struct stat st;
    unsigned char *p;
    int fd = open(path, O_RDWR | O_CREAT, 0644);

    if (fd < 0 || fstat(fd, &st) != 0) {
        die(path);
    }
    if ((unsigned long)st.st_size != mib * MIB) {
        static uint64_t buf[MIB / 8];
        uint64_t x = (uint64_t)mib * 2654435761u + 1;
        unsigned long i, j;

        if (ftruncate(fd, 0) != 0) {
            die("ftruncate");
        }
        for (i = 0; i < mib; i++) {
            for (j = 0; j < MIB / 8; j++) {
                buf[j] = next(&x);
            }
            if (write(fd, buf, MIB) != (ssize_t)MIB) {
                die("write");
            }
        }
        fsync(fd);
    }
    p = mmap(NULL, mib * MIB, rw ? PROT_READ | PROT_WRITE : PROT_READ, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) {
        die("mmap");
    }
    close(fd);
    return p;
}

/**
 * One of the system calls a managed runtime's threads make, by turns: a read
 * of a part of a page of the file, a mapping of 64 KiB made, touched and
 * unmapped, as an allocator's, a page of the heap made read-only and
 * writable again, as a JIT's, and a yield. Returns a byte read, for the sum.
 */
static unsigned long call(uint64_t *x)
{
    uint64_t r = next(x);
    unsigned char b[512], *p;

    switch (r & 3) {
    case 0:
        if (pread(ro_fd, b, sizeof(b), (off_t)((r >> 8) % ro_pages * PAGE)) > 0) {
            return b[0];
        }
        return 0;
    case 1:
        p = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p != MAP_FAILED) {
            p[0] = 1;
            p[32768] = 2;
            munmap(p, 65536);
        }
        return 0;
    case 2:
        p = heap + (r >> 8) % heap_pages * PAGE;
        mprotect(p, PAGE, PROT_READ);
        mprotect(p, PAGE, PROT_READ | PROT_WRITE);
        return 0;
    default:
        sched_yield();
        return 0;
    }
}

/**
 * A thread of the program: touch pages until `stop`, by turns a page among
 * the first fifth of the file (its hot part), any page of the file, a page
 * of the heap, read and written, and one in eight times a page of the
 * written file; between touches, a hash of a word and a take of the shared
 * lock, as a program's threads compute and meet.
 */
static void *worker(void *arg)
{
    uint64_t x = (uint64_t)(uintptr_t)arg * 0x9e3779b97f4a7c15ull + 7;
    unsigned long n = 0, sum = 0;

    while (!stop) {
        uint64_t r = next(&x);
        unsigned long i;
        int k;

        switch (r & 3) {
        case 0:
            sum += ro[(r >> 8) % (ro_pages / 5 + 1) * PAGE];
            break;
        case 1:
            sum += ro[(r >> 8) % ro_pages * PAGE];
            break;
        default:
            i = (r >> 8) % heap_pages * PAGE;
            heap[i] += 1;
            break;
        }
        if ((r & 0x70) == 0 && db_pages) {
            db[(r >> 20) % db_pages * PAGE + (r & 0xff8)] = (unsigned char)r;
        }
        for (k = 0; k < 200; k++) {
            sum = sum * 31 + (unsigned long)next(&x);
        }
        if (calls && n % calls == 0) {
            sum += call(&x);
        }
        if ((++n & 63) == 0) {
            pthread_mutex_lock(&lock);
            touches += 64;
            pthread_mutex_unlock(&lock);
        }
    }
    return (void *)sum;
}

/** Note the end of the program's time. */
static void on_alarm(int sig)
{
    (void)sig;
    stop = 1;
}

/**
 * app NAME DIR FILE DB HEAP THREADS SECONDS [segv] [calls=N]: map
 * DIR/NAME.ro, FILE MiB, read-only and DIR/NAME.db, DB MiB, writable, fill
 * HEAP MiB of anonymous memory, run THREADS threads for SECONDS, a system
 * call every N touches with `calls=N` (`call`), and exit, by SIGSEGV with
 * `segv`, as a program that crashes on its way out.
 */
static int cmd_app(int argc, char **argv)
{
    char path[512];
    pthread_t t[256];
    unsigned long i, threads;
    double t0;

    if (argc < 9) {
        return 2;
    }
    threads = strtoul(argv[7], NULL, 10);
    if (threads == 0 || threads > 256) {
        return 2;
    }
    snprintf(path, sizeof(path), "%s/%s.ro", argv[3], argv[2]);
    ro_pages = strtoul(argv[4], NULL, 10) * (MIB / PAGE);
    ro = map_file(path, ro_pages / (MIB / PAGE), 0);
    ro_fd = open(path, O_RDONLY);
    for (i = 9; i < (unsigned long)argc; i++) {
        if (strncmp(argv[i], "calls=", 6) == 0) {
            calls = strtoul(argv[i] + 6, NULL, 10);
        }
    }
    snprintf(path, sizeof(path), "%s/%s.db", argv[3], argv[2]);
    db_pages = strtoul(argv[5], NULL, 10) * (MIB / PAGE);
    if (db_pages) {
        db = map_file(path, db_pages / (MIB / PAGE), 1);
    }
    heap_pages = strtoul(argv[6], NULL, 10) * (MIB / PAGE);
    heap = mmap(NULL, heap_pages * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (heap == MAP_FAILED) {
        die("heap");
    }
    t0 = now_ms();
    for (i = 0; i < heap_pages; i++) {
        heap[i * PAGE] = (unsigned char)i;
        heap[i * PAGE + 2048] = (unsigned char)(i >> 8);
    }
    printf("appload: %s: ready in %.0f ms\n", argv[2], now_ms() - t0);
    fflush(stdout);
    signal(SIGALRM, on_alarm);
    alarm((unsigned)strtoul(argv[8], NULL, 10));
    for (i = 0; i < threads; i++) {
        if (pthread_create(&t[i], NULL, worker, (void *)(uintptr_t)(i + 1)) != 0) {
            die("pthread_create");
        }
    }
    while (!stop) {
        pause();
    }
    printf("appload: %s: %lu touches; exiting\n", argv[2], touches);
    fflush(stdout);
    for (i = 9; i < (unsigned long)argc; i++) {
        if (strcmp(argv[i], "segv") != 0) {
            continue;
        }
        signal(SIGSEGV, SIG_DFL);
        raise(SIGSEGV);
    }
    _exit(0);
}

/* What the readers of `herd` share. */
static int herd_fd = -1;
static unsigned long herd_pages;
static volatile unsigned long herd_reads;

/** A reader of `herd`: read a random page of the file until `stop`. */
static void *reader(void *arg)
{
    uint64_t x = (uint64_t)(uintptr_t)arg * 0x9e3779b97f4a7c15ull + 11;
    unsigned char b[PAGE];
    unsigned long n = 0;

    while (!stop) {
        uint64_t r = next(&x);

        if (pread(herd_fd, b, PAGE, (off_t)((r >> 8) % herd_pages * PAGE)) == (ssize_t)PAGE) {
            n++;
        }
        if ((n & 15) == 0) {
            pthread_mutex_lock(&lock);
            herd_reads += 16;
            pthread_mutex_unlock(&lock);
        }
    }
    return NULL;
}

/**
 * herd FILE THREADS SECONDS: THREADS threads each read a random page of
 * FILE, one page at a time, for SECONDS, the file's cached pages dropped
 * every second (POSIX_FADV_DONTNEED), so that nearly every read waits for
 * the disk, as the threads of programs whose pages reclaim took do.
 */
static int cmd_herd(int argc, char **argv)
{
    pthread_t t[1024];
    unsigned long i, threads, secs;
    struct stat st;

    if (argc != 5) {
        return 2;
    }
    herd_fd = open(argv[2], O_RDONLY);
    if (herd_fd < 0 || fstat(herd_fd, &st) != 0) {
        die(argv[2]);
    }
    herd_pages = (unsigned long)st.st_size / PAGE;
    threads = strtoul(argv[3], NULL, 10);
    secs = strtoul(argv[4], NULL, 10);
    if (threads == 0 || threads > 1024 || herd_pages == 0) {
        return 2;
    }
    for (i = 0; i < threads; i++) {
        if (pthread_create(&t[i], NULL, reader, (void *)(uintptr_t)(i + 1)) != 0) {
            die("pthread_create");
        }
    }
    for (i = 0; i < secs; i++) {
        posix_fadvise(herd_fd, 0, 0, POSIX_FADV_DONTNEED);
        sleep(1);
        printf("herd: %lu s: %lu reads\n", i + 1, herd_reads);
        fflush(stdout);
    }
    stop = 1;
    for (i = 0; i < threads; i++) {
        pthread_join(t[i], NULL);
    }
    return 0;
}

/**
 * tick: call uname every 10 ms until killed, and print each wait from one
 * call's start to the next call's end that passed 50 ms, as `gap START LEN`
 * in milliseconds of CLOCK_MONOTONIC, and every 10 s the longest so far.
 */
static int cmd_tick(void)
{
    struct utsname u;
    double last = now_ms(), most = 0, said = last;
    struct timespec ten = {0, 10000000};

    while (!stop) {
        double t;

        nanosleep(&ten, NULL);
        uname(&u);
        t = now_ms();
        if (t - last - 10 > 50) {
            printf("gap %.0f %.0f\n", last, t - last - 10);
            fflush(stdout);
        }
        if (t - last - 10 > most) {
            most = t - last - 10;
        }
        if (t - said >= 10000) {
            printf("most %.0f %.0f\n", t, most);
            fflush(stdout);
            said = t;
        }
        last = t;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "app") == 0) {
        return cmd_app(argc, argv);
    }
    if (argc == 2 && strcmp(argv[1], "tick") == 0) {
        return cmd_tick();
    }
    if (argc >= 2 && strcmp(argv[1], "herd") == 0) {
        return cmd_herd(argc, argv);
    }
    fprintf(stderr, "usage: appload app NAME DIR FILE DB HEAP THREADS SECONDS [segv] [calls=N]\n"
                    "       appload herd FILE THREADS SECONDS\n"
                    "       appload tick\n");
    return 2;
}
