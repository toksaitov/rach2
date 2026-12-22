/* Measure resident file, anonymous write and fork COW faults. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE 4096UL
#define CHUNK (1024 * 1024)

static atomic_int ready, start, stop;
static size_t bytes;
static int nthreads, others, kind, passes;
static volatile unsigned char *maps[4][8];

struct result {
    double elapsed, user, system;
    long minor, major;
    unsigned int sum;
};
static struct result results[4];

/** Report a failed operation and end the measurement. */
static void fail(const char *what)
{
    perror(what);
    exit(1);
}

/** Check a pthread operation, whose error is returned, and end on failure. */
static void thread_check(int err)
{
    if (err) {
        fprintf(stderr, "page-faults: %s\n", strerror(err));
        exit(1);
    }
}

/** Convert a monotonic time to seconds. */
static double seconds(struct timespec t)
{
    return t.tv_sec + t.tv_nsec / 1e9;
}

/** Convert a CPU time to seconds. */
static double cpu(struct timeval t)
{
    return t.tv_sec + t.tv_usec / 1e6;
}

/** Keep one processor making calls on its own socket. */
static void *other(void *unused)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr;
    socklen_t len;

    (void)unused;
    if (fd < 0)
        fail("socket");
    atomic_fetch_add(&ready, 1);
    while (!atomic_load(&stop)) {
        len = sizeof(addr);
        if (getsockname(fd, (struct sockaddr *)&addr, &len) < 0)
            fail("getsockname");
        syscall(SYS_getpid);
    }
    close(fd);
    return NULL;
}

/** Touch each page of a separate range, measuring only that pass. */
static void *measure(void *arg)
{
    int i = *(int *)arg;
    struct result *r = &results[i];
    volatile unsigned char *p;
    int pass;
    struct timespec first, last;
    struct rusage before, after;
    unsigned int sum = 0;
    size_t j;

    thread_check(pthread_setname_np(pthread_self(), "fault-study"));
    if (getrusage(RUSAGE_THREAD, &before) || clock_gettime(CLOCK_MONOTONIC, &first))
        fail("clock");
    atomic_fetch_add(&ready, 1);
    while (!atomic_load(&start))
        sched_yield();
    if (getrusage(RUSAGE_THREAD, &before) || clock_gettime(CLOCK_MONOTONIC, &first))
        fail("clock");
    for (pass = 0; pass < passes; pass++) {
        p = maps[i][pass];
        if (kind == 1) {
            for (j = 0; j < bytes; j += PAGE)
                sum += p[j];
        } else {
            for (j = 0; j < bytes; j += PAGE)
                p[j] = 2;
        }
    }
    if (clock_gettime(CLOCK_MONOTONIC, &last) || getrusage(RUSAGE_THREAD, &after))
        fail("clock");
    r->elapsed = seconds(last) - seconds(first);
    r->user = cpu(after.ru_utime) - cpu(before.ru_utime);
    r->system = cpu(after.ru_stime) - cpu(before.ru_stime);
    r->minor = after.ru_minflt - before.ru_minflt;
    r->major = after.ru_majflt - before.ru_majflt;
    r->sum = sum;
    return NULL;
}

/** Run the measured threads and report their individual counts. */
static void run(void)
{
    pthread_t workers[4], load[3];
    int ids[4], i;

    for (i = 0; i < others; i++)
        thread_check(pthread_create(&load[i], NULL, other, NULL));
    for (i = 0; i < nthreads; i++) {
        ids[i] = i;
        thread_check(pthread_create(&workers[i], NULL, measure, &ids[i]));
    }
    while (atomic_load(&ready) != nthreads + others)
        sched_yield();
    atomic_store(&start, 1);
    for (i = 0; i < nthreads; i++)
        thread_check(pthread_join(workers[i], NULL));
    atomic_store(&stop, 1);
    for (i = 0; i < others; i++)
        thread_check(pthread_join(load[i], NULL));
    for (i = 0; i < nthreads; i++) {
        const struct result *r = &results[i];

        if (kind == 1 && r->sum != passes * bytes / PAGE) {
            fprintf(stderr, "page-faults: bad file contents\n");
            exit(1);
        }
        printf("fault-study %d %d %d %zu %d %ld %ld %.6f %.6f %.6f\n",
               kind, nthreads, others, passes * bytes / PAGE, i, r->minor, r->major,
               r->elapsed, r->user, r->system);
    }
    fflush(stdout);
}

/** Make and read a regular file so its pages are cached before mapping. */
static int cached_file(void)
{
    char path[] = "page-faults.XXXXXX";
    unsigned char *buf = malloc(CHUNK);
    int fd;
    size_t j;

    if (!buf)
        fail("malloc");
    fd = mkstemp(path);
    if (fd < 0 || unlink(path))
        fail("file setup");
    memset(buf, 1, CHUNK);
    for (j = 0; j < bytes; j += CHUNK)
        if (write(fd, buf, CHUNK) != CHUNK)
            fail("write");
    if (fsync(fd))
        fail("fsync");
    for (j = 0; j < bytes; j += CHUNK)
        if (pread(fd, buf, CHUNK, j) != CHUNK)
            fail("pread");
    free(buf);
    return fd;
}

/** Prepare all mappings, and for COW keep the parent alive during the pass. */
int main(int argc, char **argv)
{
    int fd = -1, i, pass, status;
    size_t j;
    pid_t child;

    if (argc != 4 || (strcmp(argv[1], "anon") && strcmp(argv[1], "file") &&
        strcmp(argv[1], "cow"))) {
        fprintf(stderr, "usage: page-faults anon|file|cow 1|4 0|3\n");
        return 2;
    }
    kind = !strcmp(argv[1], "file") ? 1 : !strcmp(argv[1], "cow") ? 2 : 0;
    nthreads = atoi(argv[2]);
    others = atoi(argv[3]);
    if ((nthreads != 1 && nthreads != 4) || (others != 0 && others != 3) ||
        nthreads + others > 4)
        return 2;
    if (sysconf(_SC_PAGESIZE) != PAGE)
        return 2;
    bytes = 256 * (size_t)CHUNK;
    passes = kind == 1 ? 8 : 1;
    if (kind == 1)
        fd = cached_file();
    for (i = 0; i < nthreads; i++) {
        for (pass = 0; pass < passes; pass++) {
            maps[i][pass] = mmap(NULL, bytes, kind == 1 ? PROT_READ : PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | (kind == 1 ? 0 : MAP_ANONYMOUS), fd, 0);
            if (maps[i][pass] == MAP_FAILED)
                fail("mmap");
            if (kind != 1 && madvise((void *)maps[i][pass], bytes, MADV_NOHUGEPAGE))
                fail("madvise");
        }
        if (kind == 2)
            for (j = 0; j < bytes; j += PAGE)
                maps[i][0][j] = 1;
    }
    if (kind == 2) {
        child = fork();
        if (child < 0)
            fail("fork");
        if (!child) {
            run();
            _exit(0);
        }
        if (waitpid(child, &status, 0) != child)
            fail("waitpid");
        if (!WIFEXITED(status) || WEXITSTATUS(status)) {
            fprintf(stderr, "page-faults: child failed\n");
            return 1;
        }
        for (i = 0; i < nthreads; i++)
            for (j = 0; j < bytes; j += PAGE)
                if (maps[i][0][j] != 1) {
                    fprintf(stderr, "page-faults: bad parent contents\n");
                    return 1;
                }
    } else {
        run();
    }
    return 0;
}
