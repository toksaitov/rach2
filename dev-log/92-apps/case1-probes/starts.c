/*
 * starts.c: task 6762's forced load for the queue on a library's file lock:
 * LOOPS processes each start PROGRAM and wait for it, again and again for
 * SECONDS, beside HOGS processes that only compute.
 *
 *   starts LOOPS HOGS SECONDS PROGRAM
 *
 * Every start maps and faults the same few libraries, so the starts meet on
 * those files alone. It prints the starts, their mean, 99th percentile and
 * longest time, the starts of 1 s or more, and what each cost in sleeps
 * (ru_nvcsw) and forced switches (ru_nivcsw).
 */

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MOST 200000

struct shared {
    volatile long n, sleeps, forced;
    volatile unsigned ms[MOST];
};

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static int by_ms(const void *a, const void *b)
{
    unsigned x = *(const unsigned *)a, y = *(const unsigned *)b;

    return (x > y) - (x < y);
}

static void loop(struct shared *s, double end, char *program)
{
    double start;
    struct rusage u;
    pid_t pid;
    long i;
    int st;

    while ((start = now()) < end) {
        if ((pid = fork()) == 0) {
            execl(program, program, (char *)0);
            _exit(127);
        }
        if (pid < 0 || wait4(pid, &st, 0, &u) != pid || st != 0) {
            fprintf(stderr, "starts: a start failed\n");
            _exit(1);
        }
        i = __sync_fetch_and_add(&s->n, 1);
        __sync_fetch_and_add(&s->sleeps, u.ru_nvcsw);
        __sync_fetch_and_add(&s->forced, u.ru_nivcsw);
        if (i < MOST) {
            s->ms[i] = (unsigned)((now() - start) * 1000);
        }
    }
    _exit(0);
}

int main(int argc, char **argv)
{
    int loops, hogs, i, st, bad = 0;
    struct shared *s;
    double end, sum = 0;
    pid_t hog[256];
    long k, n, slow = 0;

    if (argc != 5 || (hogs = atoi(argv[2])) > 256) {
        fprintf(stderr, "usage: starts LOOPS HOGS SECONDS PROGRAM\n");
        return 2;
    }
    loops = atoi(argv[1]);
    end = now() + atof(argv[3]);
    s = mmap(0, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (s == MAP_FAILED) {
        return 1;
    }
    for (i = 0; i < hogs; i++) {
        if ((hog[i] = fork()) == 0) {
            for (;;) {
                __asm__ volatile("" ::: "memory");
            }
        }
    }
    for (i = 0; i < loops; i++) {
        if (fork() == 0) {
            loop(s, end, argv[4]);
        }
    }
    for (i = 0; i < loops; i++) {
        wait(&st);
        bad |= st;
    }
    for (i = 0; i < hogs; i++) {
        kill(hog[i], SIGKILL);
    }
    n = s->n < MOST ? s->n : MOST;
    qsort((void *)s->ms, n, sizeof(s->ms[0]), by_ms);
    for (k = 0; k < n; k++) {
        sum += s->ms[k];
        slow += s->ms[k] >= 1000;
    }
    printf("starts: %d loops, %d hogs: %ld starts, mean %.0f ms, 99%% %u ms, longest %u ms, "
           "%ld of 1 s or more; a start: %.0f sleeps, %.0f forced switches\n",
           loops, hogs, s->n, n ? sum / n : 0.0, n ? s->ms[n * 99 / 100] : 0, n ? s->ms[n - 1] : 0,
           slow, n ? (double)s->sleeps / s->n : 0.0, n ? (double)s->forced / s->n : 0.0);
    return bad != 0;
}
