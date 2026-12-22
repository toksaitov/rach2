/*
 * idxload.c: task 6762's stand-ins for the programs of case 1 while they
 * index a project, a tree of small files, and a watcher that times the
 * start of a process on the guest.
 *
 *   idxload tree DIR FILES
 *   idxload app NAME DIR THREADS HEAP_MIB MIB_A_SECOND SECONDS [norecords]
 *   idxload watch MS SECONDS
 *   idxload statw PATH MS SECONDS
 *
 * tree makes FILES files of 1 to 64 KiB, 16 KiB on average, of bytes that
 * compress poorly, 100 to a directory, two levels below DIR (DIR/aNN/bNN).
 *
 * app is one program: THREADS indexers, each of which picks a directory of
 * the tree at random, lists it, and stats, opens, reads and hashes each of
 * its files, writing a small record of each directory into DIR/.idx/NAME
 * and renaming it into place; a heap that grows by MIB_A_SECOND up to
 * HEAP_MIB and is touched again a page in 64 a second; a thread that reads
 * /proc/self/maps every 50 ms, as the .NET runtime does; and a thread that
 * forks every 10 s, the child running /run/current-system/sw/bin/true, as a
 * program starts its tools. It ends after SECONDS and prints its counts.
 * With norecords the indexers write no records, so that the program changes
 * no names.
 *
 * watch forks and waits for a child that runs true every MS ms, for
 * SECONDS, and prints each start that took 300 ms or more, with the
 * kernel's uptime at its start, and at the end the count and the longest.
 *
 * statw stats PATH every MS ms for SECONDS and prints each stat that took
 * 100 ms or more, with the kernel's uptime at its start, and at the end the
 * count and the longest: a path the name cache holds, whose stat reads no
 * disk, times the walk of a path alone.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TRUE_PATH "/run/current-system/sw/bin/true"
#define DIRS_A 100
#define PER_DIR 100

static volatile int stop;
static const char *root, *name;
static unsigned long dirs_b; /* the second level's directories in each first */
static int records = 1;      /* 0: the indexers write no records */
static volatile unsigned long files_read, bytes_read, maps_reads, forks;
static volatile double fork_most;
static unsigned char *heap;
static volatile unsigned long heap_pages;

/** Say what failed, with errno's text, and exit 1. */
static void die(const char *what)
{
    fprintf(stderr, "idxload: %s: %s\n", what, strerror(errno));
    exit(1);
}

/** Milliseconds of CLOCK_MONOTONIC. */
static double now_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

/** The kernel's uptime in seconds, from /proc/uptime, opened once, so that
 * no reading after the first walks a path. */
static double uptime(void)
{
    static int fd = -1;
    char b[64];
    ssize_t n;

    if (fd < 0 && (fd = open("/proc/uptime", O_RDONLY)) < 0) {
        return -1;
    }
    n = pread(fd, b, sizeof(b) - 1, 0);
    if (n <= 0) {
        return -1;
    }
    b[n] = '\0';
    return strtod(b, NULL);
}

/** One step of xorshift64*. */
static uint64_t next(uint64_t *x)
{
    *x ^= *x >> 12;
    *x ^= *x << 25;
    *x ^= *x >> 27;
    return *x * 2685821657736338717ull;
}

/** Make the tree of `files` files under `dir`. */
static int cmd_tree(int argc, char **argv)
{
    unsigned long files, i;
    uint64_t x = 88172645463325252ull;
    static unsigned char buf[131072];
    char path[512];

    if (argc != 2) {
        return 2;
    }
    files = strtoul(argv[1], NULL, 10);
    for (i = 0; i < sizeof(buf) / 8; i++) {
        ((uint64_t *)buf)[i] = next(&x);
    }
    for (i = 0; i < files; i++) {
        unsigned long a = i / PER_DIR % DIRS_A, b = i / PER_DIR / DIRS_A;
        size_t size = 1024 + next(&x) % (31 * 1024);
        int fd;

        if (next(&x) % 8 == 0) {
            size = 1024 + next(&x) % (63 * 1024);
        }
        if (i % PER_DIR == 0) {
            snprintf(path, sizeof(path), "%s/a%02lu", argv[0], a);
            mkdir(path, 0755);
            snprintf(path, sizeof(path), "%s/a%02lu/b%03lu", argv[0], a, b);
            if (mkdir(path, 0755) != 0 && errno != EEXIST) {
                die(path);
            }
        }
        snprintf(path, sizeof(path), "%s/a%02lu/b%03lu/f%02lu.src", argv[0], a, b, i % PER_DIR);
        fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) {
            die(path);
        }
        ((uint64_t *)buf)[i % (sizeof(buf) / 8)] = next(&x);
        if (write(fd, buf + (i * 64) % 4096, size) != (ssize_t)size) {
            die("write");
        }
        close(fd);
        if (i % 10000 == 0) {
            fprintf(stderr, "idxload: tree: %lu files\n", i);
        }
    }
    printf("idxload: tree: %lu files in %s\n", files, argv[0]);
    return 0;
}

/** An indexer: list, stat, read and hash directories of the tree at random
 * until `stop`. */
static void *indexer(void *arg)
{
    uint64_t x = 0x9E3779B97F4A7C15ull ^ (uintptr_t)arg;
    static __thread unsigned char buf[65536];
    char dir[512], path[1024], rec[1024], tmp[1024];

    while (!stop) {
        unsigned long a = next(&x) % DIRS_A, b = next(&x) % dirs_b;
        uint64_t h = 1469598103934665603ull;
        struct dirent *e;
        DIR *d;
        int fd;

        snprintf(dir, sizeof(dir), "%s/a%02lu/b%03lu", root, a, b);
        d = opendir(dir);
        if (!d) {
            continue;
        }
        while ((e = readdir(d)) && !stop) {
            struct stat st;
            ssize_t n;

            if (e->d_name[0] == '.') {
                continue;
            }
            snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
            if (stat(path, &st) != 0) {
                continue;
            }
            fd = open(path, O_RDONLY);
            if (fd < 0) {
                continue;
            }
            while ((n = read(fd, buf, sizeof(buf))) > 0) {
                ssize_t i;

                for (i = 0; i < n; i += 8) {
                    h = (h ^ buf[i]) * 1099511628211ull;
                }
                bytes_read += (unsigned long)n;
            }
            close(fd);
            files_read++;
        }
        closedir(d);
        if (!records) {
            continue;
        }
        snprintf(tmp, sizeof(tmp), "%s/.idx/%s/a%02lub%03lu.tmp", root, name, a, b);
        snprintf(rec, sizeof(rec), "%s/.idx/%s/a%02lub%03lu", root, name, a, b);
        fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            char line[64];
            int len = snprintf(line, sizeof(line), "%016llx\n", (unsigned long long)h);

            if (write(fd, line, (size_t)len) != len) {
                h = 0;
            }
            close(fd);
            rename(tmp, rec);
        }
    }
    return NULL;
}

/** Grow the heap to `most` pages at `rate` pages a second, touching a page
 * in 64 of what is there again every second. */
static void *grower(void *arg)
{
    unsigned long most = ((unsigned long *)arg)[0], rate = ((unsigned long *)arg)[1];
    uint64_t x = 12345;

    while (!stop) {
        unsigned long i, add = heap_pages + rate > most ? most - heap_pages : rate;

        for (i = 0; i < add; i++) {
            heap[(heap_pages + i) * 4096] = (unsigned char)next(&x);
        }
        heap_pages += add;
        for (i = 0; i < heap_pages / 64; i++) {
            heap[(next(&x) % heap_pages) * 4096 + 8] = (unsigned char)i;
        }
        sleep(1);
    }
    return NULL;
}

/** Read /proc/self/maps every 50 ms. */
static void *mapper(void *arg)
{
    static char b[65536];

    (void)arg;
    while (!stop) {
        int fd = open("/proc/self/maps", O_RDONLY);

        if (fd >= 0) {
            while (read(fd, b, sizeof(b)) > 0) {
            }
            close(fd);
            maps_reads++;
        }
        usleep(50000);
    }
    return NULL;
}

/** Fork every 10 s, the child running true. */
static void *forker(void *arg)
{
    (void)arg;
    while (!stop) {
        double t = now_ms(), took;
        pid_t p = fork();

        if (p == 0) {
            execl(TRUE_PATH, "true", (char *)NULL);
            _exit(127);
        }
        if (p > 0) {
            waitpid(p, NULL, 0);
            took = now_ms() - t;
            if (took > fork_most) {
                fork_most = took;
            }
            forks++;
        }
        sleep(10);
    }
    return NULL;
}

static void on_alarm(int sig)
{
    (void)sig;
    stop = 1;
}

static int cmd_app(int argc, char **argv)
{
    unsigned long threads, args[2], i;
    unsigned long heap_mib;
    pthread_t t[256], g, m, f;
    char path[512];
    struct stat st;

    if (argc != 6 && argc != 7) {
        return 2;
    }
    records = argc == 6 || strcmp(argv[6], "norecords") != 0;
    name = argv[0];
    root = argv[1];
    threads = strtoul(argv[2], NULL, 10);
    heap_mib = strtoul(argv[3], NULL, 10);
    args[0] = heap_mib * 256;
    args[1] = strtoul(argv[4], NULL, 10) * 256;
    if (threads > 256) {
        threads = 256;
    }
    for (dirs_b = 0;; dirs_b++) {
        snprintf(path, sizeof(path), "%s/a00/b%03lu", root, dirs_b);
        if (stat(path, &st) != 0) {
            break;
        }
    }
    if (dirs_b == 0) {
        fprintf(stderr, "idxload: no tree in %s\n", root);
        return 1;
    }
    snprintf(path, sizeof(path), "%s/.idx", root);
    mkdir(path, 0755);
    snprintf(path, sizeof(path), "%s/.idx/%s", root, name);
    mkdir(path, 0755);
    heap = mmap(NULL, heap_mib << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
                -1, 0);
    if (heap == MAP_FAILED) {
        die("mmap");
    }
    signal(SIGALRM, on_alarm);
    alarm((unsigned)strtoul(argv[5], NULL, 10));
    for (i = 0; i < threads; i++) {
        pthread_create(&t[i], NULL, indexer, (void *)(uintptr_t)(i + 1));
    }
    pthread_create(&g, NULL, grower, args);
    pthread_create(&m, NULL, mapper, NULL);
    pthread_create(&f, NULL, forker, NULL);
    while (!stop) {
        pause();
    }
    for (i = 0; i < threads; i++) {
        pthread_join(t[i], NULL);
    }
    pthread_join(g, NULL);
    pthread_join(m, NULL);
    pthread_join(f, NULL);
    printf("idxload: app %s: %lu files, %lu MiB read, %lu reads of maps, %lu forks, the longest %.0f ms, "
           "heap %lu MiB\n",
           name, files_read, bytes_read >> 20, maps_reads, forks, fork_most, heap_pages / 256);
    return 0;
}

static int cmd_watch(int argc, char **argv)
{
    unsigned long ms, n = 0, slow = 0;
    double end, most = 0;

    if (argc != 2) {
        return 2;
    }
    ms = strtoul(argv[0], NULL, 10);
    end = now_ms() + strtod(argv[1], NULL) * 1000;
    setvbuf(stdout, NULL, _IOLBF, 0);
    while (now_ms() < end) {
        double up = uptime(), t = now_ms(), took;
        pid_t p = fork();

        if (p == 0) {
            execl(TRUE_PATH, "true", (char *)NULL);
            _exit(127);
        }
        if (p < 0) {
            die("fork");
        }
        waitpid(p, NULL, 0);
        took = now_ms() - t;
        n++;
        if (took > most) {
            most = took;
        }
        if (took >= 300) {
            slow++;
            printf("watch: %.2f %.0f ms\n", up, took);
        }
        usleep(ms * 1000);
    }
    printf("watch: %lu starts, %lu of 300 ms or more, the longest %.0f ms\n", n, slow, most);
    return 0;
}

static int cmd_statw(int argc, char **argv)
{
    unsigned long ms, n = 0, slow = 0;
    double end, most = 0;
    struct stat st;

    if (argc != 3) {
        return 2;
    }
    ms = strtoul(argv[1], NULL, 10);
    end = now_ms() + strtod(argv[2], NULL) * 1000;
    setvbuf(stdout, NULL, _IOLBF, 0);
    (void)uptime();
    while (now_ms() < end) {
        double t = now_ms(), took;

        if (stat(argv[0], &st) != 0) {
            die("stat");
        }
        took = now_ms() - t;
        n++;
        if (took > most) {
            most = took;
        }
        if (took >= 100) {
            slow++;
            printf("statw: %.2f %.0f ms\n", uptime() - took / 1000, took);
        }
        usleep(ms * 1000);
    }
    printf("statw: %lu stats, %lu of 100 ms or more, the longest %.0f ms\n", n, slow, most);
    return 0;
}

int main(int argc, char **argv)
{
    int rc = 2;

    if (argc >= 2 && strcmp(argv[1], "tree") == 0) {
        rc = cmd_tree(argc - 2, argv + 2);
    } else if (argc >= 2 && strcmp(argv[1], "app") == 0) {
        rc = cmd_app(argc - 2, argv + 2);
    } else if (argc >= 2 && strcmp(argv[1], "watch") == 0) {
        rc = cmd_watch(argc - 2, argv + 2);
    } else if (argc >= 2 && strcmp(argv[1], "statw") == 0) {
        rc = cmd_statw(argc - 2, argv + 2);
    }
    if (rc == 2) {
        fprintf(stderr, "usage: idxload tree DIR FILES | app NAME DIR THREADS HEAP_MIB MIB_A_SECOND SECONDS"
                        " [norecords] | watch MS SECONDS | statw PATH MS SECONDS\n");
    }
    return rc;
}
