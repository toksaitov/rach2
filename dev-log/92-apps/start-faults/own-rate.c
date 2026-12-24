/*
 * own-rate.c: how fast a program's own code runs once the kernel is out of
 * its way, as process 1 of a guest or by hand.
 *
 * Each row is the nanoseconds of one step, the least and the middle of
 * seven, by the wall clock and by the thread's own processor time, with one
 * thread and with one on each of four processors: a sum in registers, reads
 * in a random order over 256 KiB and over 32 MiB, each of which waits for
 * the one before, and a walk over 32 MiB in order. The memory is new in
 * every turn, so that the kernel chooses its frames again. The random reads
 * over 32 MiB show the frames' places in the cache and the misses of the
 * translations; the sum shows the processor's clock and the interrupts.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <time.h>
#include <unistd.h>

#define TURNS 7
#define THREADS 4
#define LINE 64

enum { SUM, CHASE, WALK };

/** One thread's work: what it does, over how much, how often, and the
 * nanoseconds a step took by the wall and by its own processor time. */
struct work {
    int kind;
    size_t bytes;
    long steps;
    double wall, own;
};

static volatile unsigned long sink;
static pthread_barrier_t start;

/** The clock `id` in nanoseconds. */
static double now(clockid_t id)
{
    struct timespec t;

    clock_gettime(id, &t);
    return t.tv_sec * 1e9 + t.tv_nsec;
}

/** Link the lines of the `n` lines at `m` into one ring in a random order
 * (Sattolo's), each line holding the number of the next. */
static void ring(char *m, size_t n)
{
    unsigned long seed = 88172645463325252ul;
    size_t i, j, t;

    for (i = 0; i < n; i++) {
        *(size_t *)(m + i * LINE) = i;
    }
    for (i = n - 1; i > 0; i--) {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        j = seed % i;
        t = *(size_t *)(m + i * LINE);
        *(size_t *)(m + i * LINE) = *(size_t *)(m + j * LINE);
        *(size_t *)(m + j * LINE) = t;
    }
}

/** Do the work `arg` once and note its times. */
static void *run(void *arg)
{
    struct work *w = arg;
    size_t n = w->bytes / LINE, at = 0;
    unsigned long sum = 1;
    double wall, own;
    char *m = NULL;
    long i;

    if (w->bytes) {
        m = mmap(NULL, w->bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) {
            perror("own-rate: mmap");
            exit(1);
        }
        ring(m, n);
    }
    pthread_barrier_wait(&start);
    wall = now(CLOCK_MONOTONIC);
    own = now(CLOCK_THREAD_CPUTIME_ID);
    if (w->kind == SUM) {
        for (i = 0; i < w->steps; i++) {
            sum = sum * 6364136223846793005ul + (unsigned long)i;
        }
    } else if (w->kind == CHASE) {
        for (i = 0; i < w->steps; i++) {
            at = *(size_t *)(m + at * LINE);
        }
    } else {
        for (i = 0; i < w->steps; i++) {
            sum += *(size_t *)(m + at * LINE);
            at = at + 1 == n ? 0 : at + 1;
        }
    }
    w->own = (now(CLOCK_THREAD_CPUTIME_ID) - own) / w->steps;
    w->wall = (now(CLOCK_MONOTONIC) - wall) / w->steps;
    sink += sum + at;
    if (m) {
        munmap(m, w->bytes);
    }
    return NULL;
}

/** Order two doubles, for qsort. */
static int by_size(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;

    return x < y ? -1 : x > y;
}

/** Print the row `name`: `threads` threads that each do `steps` steps of
 * `kind` over `bytes` bytes of their own. */
static void row(const char *name, int threads, int kind, size_t bytes, long steps)
{
    double wall[TURNS * THREADS], own[TURNS * THREADS];
    struct work w[THREADS];
    pthread_t t[THREADS];
    int turn, i, n = 0;

    for (turn = 0; turn < TURNS; turn++) {
        pthread_barrier_init(&start, NULL, (unsigned)threads);
        for (i = 0; i < threads; i++) {
            w[i].kind = kind;
            w[i].bytes = bytes;
            w[i].steps = steps;
            if (pthread_create(&t[i], NULL, run, &w[i]) != 0) {
                fprintf(stderr, "own-rate: no thread\n");
                exit(1);
            }
        }
        for (i = 0; i < threads; i++) {
            pthread_join(t[i], NULL);
            wall[n] = w[i].wall;
            own[n++] = w[i].own;
        }
        pthread_barrier_destroy(&start);
    }
    qsort(wall, (size_t)n, sizeof(wall[0]), by_size);
    qsort(own, (size_t)n, sizeof(own[0]), by_size);
    printf("ROW %-12s %d thread(s) wall %7.2f / %7.2f own %7.2f / %7.2f ns\n", name, threads,
           wall[0], wall[n / 2], own[0], own[n / 2]);
    fflush(stdout);
}

int main(void)
{
    int n;

    for (n = 1; n <= THREADS; n += THREADS - 1) {
        row("sum", n, SUM, 0, 100000000);
        row("near", n, CHASE, 256u << 10, 20000000);
        row("far", n, CHASE, 32u << 20, 1000000);
        row("walk", n, WALK, 32u << 20, 10000000);
    }
    printf("own-rate: done\n");
    fflush(stdout);
    if (getpid() == 1) {
        reboot(RB_POWER_OFF);
    }
    return 0;
}
