/* back: whether the monotonic clock ever runs back between processors.
 *
 * Four threads, one on each of processors 0 to 3, read a clock in turn under
 * one lock, so each reading is made after the one before it. For three
 * seconds each it reads the clock by the system call, by the vDSO, and the
 * processor's counter itself, and prints how many readings were below the one
 * before them, the largest step back, and from which processor to which. The
 * steps are in nanoseconds, and in counts for the counter. */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define THREADS 4
#define SECONDS 3

enum { BY_CALL, BY_VDSO, BY_COUNTER, CLOCKS };

static const char *const names[CLOCKS] = {"syscall", "vdso", "tsc"};

static volatile int lock, stop;
static int clock_kind;

/* Under `lock`. */
static unsigned long long last, reads, back, worst;
static long last_cpu;
static struct {
    unsigned long long times, worst;
} pairs[THREADS][THREADS];

static unsigned long long clock_read(void)
{
    struct timespec t;
    unsigned int lo, hi;

    switch (clock_kind) {
    case BY_CALL:
        syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t);
        break;
    case BY_VDSO:
        clock_gettime(CLOCK_MONOTONIC, &t);
        break;
    default:
        __asm__ volatile("mfence; lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi));
        return (unsigned long long)hi << 32 | lo;
    }
    return t.tv_sec * 1000000000ull + t.tv_nsec;
}

static void *reader(void *arg)
{
    long me = (long)arg;
    cpu_set_t set;
    int i;

    CPU_ZERO(&set);
    CPU_SET(me, &set);
    sched_setaffinity(0, sizeof(set), &set);
    while (!stop) {
        unsigned long long at;

        while (__sync_lock_test_and_set(&lock, 1)) {
            __asm__ volatile("pause");
        }
        at = clock_read();
        reads++;
        if (at < last) {
            unsigned long long step = last - at;

            back++;
            pairs[last_cpu][me].times++;
            if (step > pairs[last_cpu][me].worst) {
                pairs[last_cpu][me].worst = step;
            }
            if (step > worst) {
                worst = step;
            }
        }
        last = at;
        last_cpu = me;
        __sync_lock_release(&lock);
        for (i = 0; i < 20; i++) {
            __asm__ volatile("pause");
        }
    }
    return NULL;
}

int main(void)
{
    pthread_t t[THREADS];
    long i, j;
    int wrong = 0;

    for (clock_kind = 0; clock_kind < CLOCKS; clock_kind++) {
        last = reads = back = worst = 0;
        memset(pairs, 0, sizeof(pairs));
        stop = 0;
        for (i = 0; i < THREADS; i++) {
            pthread_create(&t[i], NULL, reader, (void *)i);
        }
        sleep(SECONDS);
        stop = 1;
        for (i = 0; i < THREADS; i++) {
            pthread_join(t[i], NULL);
        }
        printf("BACK %s: reads %llu back %llu worst %llu\n", names[clock_kind], reads, back, worst);
        for (i = 0; i < THREADS; i++) {
            for (j = 0; j < THREADS; j++) {
                if (pairs[i][j].times) {
                    printf("BACK %s: from %ld to %ld: %llu worst %llu\n", names[clock_kind], i, j,
                           pairs[i][j].times, pairs[i][j].worst);
                }
            }
        }
        fflush(stdout);
        wrong |= clock_kind == BY_CALL && back != 0;
    }
    return wrong;
}
