/*
 * lat.c: how late a real-time thread wakes on each processor.
 *
 * Usage: lat SECONDS LIMIT_US
 *
 * One SCHED_FIFO 50 thread for each processor sleeps to a grid of 500 us and
 * then writes and reads an eventfd. It prints each wake later than LIMIT_US and
 * each pair of calls longer than that, then the largest of both and the count.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static long limit;
static double seconds;
struct row { long late, call; int n; double at[64]; long l[64], c[64]; } rows[64];

static int64_t ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000LL + t.tv_nsec; }

static void *run(void *arg)
{
    long cpu = (long)arg;
    struct row *r = &rows[cpu];
    struct sched_param p = {50};
    cpu_set_t set;
    uint64_t v = 1;
    int fd = eventfd(0, 0);
    CPU_ZERO(&set); CPU_SET(cpu, &set);
    sched_setaffinity(0, sizeof(set), &set);
    if (sched_setscheduler(0, SCHED_FIFO, &p) != 0) { perror("lat: SCHED_FIFO"); exit(1); }
    int64_t at = ns(), end = at + (int64_t)(seconds * 1e9);
    while (at < end) {
        struct timespec t = {at / 1000000000, at % 1000000000};
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL);
        int64_t a = ns();
        if (write(fd, &v, 8) != 8 || read(fd, &v, 8) != 8) exit(1);
        v = 1;
        int64_t b = ns();
        long late = (a - at) / 1000, call = (b - a) / 1000;
        if (late > r->late) r->late = late;
        if (call > r->call) r->call = call;
        if ((late > limit || call > limit)) {
            if (r->n < 64) { r->at[r->n] = a / 1e9; r->l[r->n] = late; r->c[r->n] = call; }
            r->n++;
        }
        do at += 500000; while (at < b);
    }
    return NULL;
}

int main(int argc, char **argv)
{
    pthread_t t[64];
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (argc != 3) return 2;
    seconds = atof(argv[1]); limit = atol(argv[2]);
    mlockall(MCL_CURRENT | MCL_FUTURE);
    for (long i = 0; i < n; i++) pthread_create(&t[i], NULL, run, (void *)i);
    for (long i = 0; i < n; i++) pthread_join(t[i], NULL);
    for (long i = 0; i < n; i++) {
        printf("cpu %ld: latest wake %ld us, longest calls %ld us, over %ld us: %d\n", i, rows[i].late, rows[i].call, limit, rows[i].n);
        for (int k = 0; k < rows[i].n && k < 6; k++) printf("  at %.3f: late %ld us, calls %ld us\n", rows[i].at[k], rows[i].l[k], rows[i].c[k]);
    }
    return 0;
}
