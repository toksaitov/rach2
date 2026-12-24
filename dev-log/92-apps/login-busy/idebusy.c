/*
 * idebusy.c: task 6865's load: programs that keep more threads ready than a
 * machine has processors, and change their maps as an IDE's do.
 *
 *   idebusy PROGRAMS THREADS HEAP_MIB SECONDS CHILD
 *
 * Each of PROGRAMS processes has a heap of HEAP_MIB, touched once, and
 * THREADS threads. A thread computes over its part of the heap for 1 to 8 ms
 * of its own processor time and then does one of these, by a generator with a
 * fixed seed: it maps 16 to 512 KiB, stores into each page and unmaps them; it
 * makes a page of its own arena read-only, reads it and makes it writable
 * again; it drops part of the arena with MADV_DONTNEED and stores into it
 * again; it grows and moves a map with mremap; or it sleeps for 1 to 5 ms. One more
 * thread of each process forks every 500 ms: the child stores into 64 pages
 * of the heap and runs CHILD, and the parent waits for it.
 *
 * At its end it prints one line: how many of each it did, and the mean and
 * the longest time of a fork call.
 */

#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE   4096u
#define ARENA  (4u << 20)
#define KINDS  6

enum { COMPUTE, MAP, PROTECT, DROP, MOVE, NAP };

struct total {
    volatile unsigned long n[KINDS], forks, fork_us, fork_most;
};

static struct total *total;
static unsigned char *heap;
static size_t heap_bytes;
static double end;
static const char *child;
static int threads;

static double clock_of(clockid_t id)
{
    struct timespec t;

    clock_gettime(id, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static uint64_t next(uint64_t *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 7;
    *s ^= *s << 17;
    return *s;
}

static void fail(const char *what)
{
    perror(what);
    _exit(1);
}

static void touch(unsigned char *p, size_t bytes)
{
    size_t i;

    for (i = 0; i < bytes; i += PAGE) {
        p[i]++;
    }
}

static void compute(uint64_t *seed, size_t part, size_t bytes)
{
    double stop = clock_of(CLOCK_THREAD_CPUTIME_ID) + (double)(1 + next(seed) % 8) / 1e3;
    uint64_t sum = 0;
    int i;

    do {
        for (i = 0; i < 4096; i++) {
            sum += heap[part + next(seed) % bytes];
        }
        heap[part + sum % bytes]++;
    } while (clock_of(CLOCK_THREAD_CPUTIME_ID) < stop);
}

static void *worker(void *arg)
{
    size_t me = (size_t)arg, share = heap_bytes / (size_t)threads, bytes;
    uint64_t seed = 88172645463325252ull + me * 7919u + (uint64_t)getpid() * 104729u;
    unsigned char *arena, *p, *q;
    struct timespec nap = { 0, 0 };
    unsigned kind;

    arena = mmap(NULL, ARENA, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (arena == MAP_FAILED) {
        fail("idebusy: arena");
    }
    touch(arena, ARENA);
    while (clock_of(CLOCK_MONOTONIC) < end) {
        compute(&seed, me * share, share);
        __sync_fetch_and_add(&total->n[COMPUTE], 1);
        kind = 1 + (unsigned)(next(&seed) % 5);
        bytes = (4 + next(&seed) % 125) * PAGE;
        p = arena + next(&seed) % ((ARENA - bytes) / PAGE) * PAGE;
        switch (kind) {
            case MAP:
                q = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if (q == MAP_FAILED) {
                    fail("idebusy: mmap");
                }
                touch(q, bytes);
                munmap(q, bytes);
                break;
            case PROTECT:
                if (mprotect(p, PAGE, PROT_READ) != 0) {
                    fail("idebusy: mprotect");
                }
                seed += p[0];
                mprotect(p, PAGE, PROT_READ | PROT_WRITE);
                p[0]++;
                break;
            case DROP:
                madvise(p, bytes, MADV_DONTNEED);
                touch(p, bytes);
                break;
            case MOVE:
                q = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if (q == MAP_FAILED) {
                    fail("idebusy: mmap");
                }
                touch(q, bytes);
                q = mremap(q, bytes, bytes * 2, MREMAP_MAYMOVE);
                if (q == MAP_FAILED) {
                    fail("idebusy: mremap");
                }
                touch(q, bytes * 2);
                munmap(q, bytes * 2);
                break;
            default:
                nap.tv_nsec = (long)(1 + next(&seed) % 5) * 1000000L;
                nanosleep(&nap, NULL);
                break;
        }
        __sync_fetch_and_add(&total->n[kind], 1);
    }
    return NULL;
}

static void forker(void)
{
    struct timespec half = { 0, 500000000L };
    double start;
    unsigned long us;
    pid_t pid;
    int i, st;

    while (clock_of(CLOCK_MONOTONIC) < end) {
        start = clock_of(CLOCK_MONOTONIC);
        pid = fork();
        if (pid == 0) {
            for (i = 0; i < 64; i++) {
                heap[(size_t)i * 8191u * 16u % heap_bytes]++;
            }
            execl(child, child, (char *)0);
            _exit(127);
        }
        us = (unsigned long)((clock_of(CLOCK_MONOTONIC) - start) * 1e6);
        if (pid < 0 || waitpid(pid, &st, 0) != pid || st != 0) {
            fail("idebusy: fork");
        }
        __sync_fetch_and_add(&total->forks, 1);
        __sync_fetch_and_add(&total->fork_us, us);
        if (us > total->fork_most) {
            total->fork_most = us;
        }
        nanosleep(&half, NULL);
    }
}

static void program(void)
{
    pthread_t t[256];
    int i;

    heap = mmap(NULL, heap_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (heap == MAP_FAILED) {
        fail("idebusy: heap");
    }
    touch(heap, heap_bytes);
    for (i = 0; i < threads; i++) {
        if (pthread_create(&t[i], NULL, worker, (void *)(size_t)i) != 0) {
            fail("idebusy: thread");
        }
    }
    forker();
    for (i = 0; i < threads; i++) {
        pthread_join(t[i], NULL);
    }
    _exit(0);
}

int main(int argc, char **argv)
{
    int programs, i, st, bad = 0;

    if (argc != 6 || (programs = atoi(argv[1])) < 1 || (threads = atoi(argv[2])) < 1 ||
        threads > 256 || atoi(argv[3]) < 1) {
        fprintf(stderr, "usage: idebusy PROGRAMS THREADS HEAP_MIB SECONDS CHILD\n");
        return 2;
    }
    heap_bytes = (size_t)atoi(argv[3]) << 20;
    end = clock_of(CLOCK_MONOTONIC) + atof(argv[4]);
    child = argv[5];
    total = mmap(NULL, sizeof(*total), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (total == MAP_FAILED) {
        fail("idebusy: totals");
    }
    for (i = 0; i < programs; i++) {
        if (fork() == 0) {
            program();
        }
    }
    for (i = 0; i < programs; i++) {
        wait(&st);
        bad |= st;
    }
    printf("idebusy: compute %lu map %lu protect %lu drop %lu move %lu nap %lu forks %lu "
           "fork_mean_us %lu fork_most_us %lu\n",
           total->n[COMPUTE], total->n[MAP], total->n[PROTECT], total->n[DROP], total->n[MOVE],
           total->n[NAP], total->forks, total->forks ? total->fork_us / total->forks : 0,
           total->fork_most);
    return bad != 0;
}
