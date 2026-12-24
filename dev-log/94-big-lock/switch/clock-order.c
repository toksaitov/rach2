/* clock-order.c: whether the clock runs back between processors. A thread on
 * each processor reads the last time any of them gave, then the clock, which
 * must be no earlier, and hands its own reading on. As process 1 or as any
 * user, on Rach2 and on Linux:
 *
 *     clock-order [SECONDS]
 *
 * reads the monotonic and the raw clock by the system call and by the vDSO,
 * SECONDS each (1), half of it with every thread asleep 3 ms between bursts,
 * so that the processors halt together and the ticks move the clock's base
 * under the readers. It prints the readings, those handed on from another
 * processor, those that ran back and by how much at most, and ends with
 * CLOCK ORDER OK or FAILED and the status 0 or 1. */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define MAX_CPUS 64

/* The last time given and, in its low 6 bits, the processor that gave it, in
 * a line of its own. */
static struct {
    _Alignas(64) volatile uint64_t word;
    char pad[56];
} last;
static int which, direct, cpus;
static double span;
static struct count {
    _Alignas(64) uint64_t reads, handed, back, worst;
} counts[MAX_CPUS];
static pthread_barrier_t begin;

static uint64_t now(void)
{
    struct timespec t;

    if (direct) {
        syscall(SYS_clock_gettime, which, &t);
    } else {
        clock_gettime(which, &t);
    }
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static void *reader(void *arg)
{
    int me = (int)(intptr_t)arg;
    struct count *c = &counts[me];
    uint64_t start, seen, t = 0, word;
    cpu_set_t set;
    int i;

    CPU_ZERO(&set);
    CPU_SET(me, &set);
    if (sched_setaffinity(0, sizeof set, &set) != 0) {
        perror("clock-order: affinity");
        exit(1);
    }
    pthread_barrier_wait(&begin);
    start = now();
    do {
        for (i = 0; i < 2000; i++) {
            seen = __atomic_load_n(&last.word, __ATOMIC_ACQUIRE);
            t = now();
            c->reads++;
            c->handed += (int)(seen & 63) != me;
            if (t < seen >> 6) {
                c->back++;
                if ((seen >> 6) - t > c->worst) {
                    c->worst = (seen >> 6) - t;
                }
            }
            word = t << 6 | (uint64_t)me;
            while (word > seen && !__atomic_compare_exchange_n(&last.word, &seen, word, 0,
                                                               __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            }
        }
        if (t - start > span * 5e8) {
            usleep(3000);
        }
    } while (t - start < span * 1e9);
    return NULL;
}

/** One race on the clock `id`, by the system call when `by_call`; returns the
 * readings that ran back. */
static uint64_t race(int id, int by_call, const char *name)
{
    pthread_t threads[MAX_CPUS];
    struct count all = {0, 0, 0, 0};
    int i;

    which = id;
    direct = by_call;
    last.word = 0;
    pthread_barrier_init(&begin, NULL, (unsigned)cpus);
    for (i = 0; i < cpus; i++) {
        counts[i] = all;
    }
    for (i = 0; i < cpus; i++) {
        if (pthread_create(&threads[i], NULL, reader, (void *)(intptr_t)i) != 0) {
            perror("clock-order: thread");
            exit(1);
        }
    }
    for (i = 0; i < cpus; i++) {
        pthread_join(threads[i], NULL);
        all.reads += counts[i].reads;
        all.handed += counts[i].handed;
        all.back += counts[i].back;
        all.worst = counts[i].worst > all.worst ? counts[i].worst : all.worst;
    }
    pthread_barrier_destroy(&begin);
    printf("%-22s %10llu readings, %9llu after another processor's, %llu ran back, %llu ns at most\n",
           name, (unsigned long long)all.reads, (unsigned long long)all.handed,
           (unsigned long long)all.back, (unsigned long long)all.worst);
    return all.back;
}

int main(int argc, char **argv)
{
    uint64_t back = 0;

    span = argc > 1 && atof(argv[1]) > 0 ? atof(argv[1]) : 1.0;
    cpus = (int)sysconf(_SC_NPROCESSORS_ONLN);
    cpus = cpus > MAX_CPUS ? MAX_CPUS : cpus;
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("clock-order: %d processors, %.1f s each\n", cpus, span);
    back += race(CLOCK_MONOTONIC, 1, "monotonic, by the call");
    back += race(CLOCK_MONOTONIC, 0, "monotonic, by the vDSO");
    back += race(CLOCK_MONOTONIC_RAW, 1, "raw, by the call");
    back += race(CLOCK_MONOTONIC_RAW, 0, "raw, by the vDSO");
    printf("CLOCK ORDER %s\n", back ? "FAILED" : "OK");
    if (getpid() == 1) {
        sync();
        reboot(RB_POWER_OFF);
    }
    return back != 0;
}
