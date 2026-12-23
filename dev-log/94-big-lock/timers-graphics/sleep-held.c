/* sleep-held: how late a thread wakes from a sleep of 1 ms, alone and while another
 * processor holds the big lock 60 ms at a time (a test kernel's sched_yield of
 * the thread named holdbkl); by nanosleep, by clock_nanosleep to a time, and by
 * a timed futex wait, which has run without the lock for long. */
#define _GNU_SOURCE
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#define N 1500
static volatile int stop;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e6 + t.tv_nsec / 1e3; }
static void on(int c) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(c, &s); sched_setaffinity(0, sizeof(s), &s); }
static void *hold(void *a) { struct timespec nap = {0, 300000}; (void)a; on(0); prctl(PR_SET_NAME, "holdbkl"); while (!stop) { sched_yield(); syscall(SYS_futex, &stop, FUTEX_WAIT, 0, &nap, 0, 0); } return 0; }
static int cmp(const void *a, const void *b) { double x = *(double *)a, y = *(double *)b; return x < y ? -1 : x > y; }
static const char *const kinds[] = {"nanosleep", "clock_nanosleep", "futex"};
static void run(const char *what, int k) {
    static double v[N]; double sum = 0, t, end = now() + 4e6; int i, w = 0;
    for (i = 0; i < N && now() < end; i++) { struct timespec q = {0, 1000000}; t = now();
        if (k == 0) nanosleep(&q, 0); else if (k == 2) syscall(SYS_futex, &w, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, 0, &q, 0, 0);
        else { clock_gettime(CLOCK_MONOTONIC, &q); q.tv_nsec += 1000000; if (q.tv_nsec >= 1000000000) { q.tv_sec++; q.tv_nsec -= 1000000000; } clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &q, 0); }
        v[i] = now() - t - 1000; sum += v[i]; }
    qsort(v, i, sizeof v[0], cmp);
    printf("sleep-held: %s: %s: %d sleeps, late by us: mean %.0f, median %.0f, 99 of 100 %.0f, longest %.0f\n", what, kinds[k], i, sum / i, v[i / 2], v[i * 99 / 100], v[i - 1]); }
int main(void) { pthread_t t; int k; setvbuf(stdout, 0, _IOLBF, 0); on(1); sleep(1);
    for (k = 0; k < 3; k++) run("alone", k);
    pthread_create(&t, 0, hold, 0); usleep(100000);
    for (k = 0; k < 3; k++) run("beside a held big lock", k);
    stop = 1; return 0; }
