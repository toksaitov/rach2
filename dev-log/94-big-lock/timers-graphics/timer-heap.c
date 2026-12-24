/* timer-heap.c: what timers that wait for an hour cost: a 200 us sleep beside
 * N timer descriptors, how late it ends, and the time of a setting of one
 * more, of an alarm and of a POSIX timer. As a program, or as process 1. */
#define _GNU_SOURCE
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e6 + t.tv_nsec / 1e3; }
static int cmp(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }
static void on(int c) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(c, &s); sched_setaffinity(0, sizeof(s), &s); }

int main(void)
{
    static const int counts[] = {0, 1000, 4000, 16000};
    static double late[3000]; int k, i, n = 0, fd; struct rlimit r = {20000, 20000};
    struct itimerspec far = {{0, 0}, {3600, 0}}, near = {{0, 0}, {0, 900000000}}, off = {{0, 0}, {0, 0}};
    struct itimerval al = {{0, 0}, {100, 0}}, no = {{0, 0}, {0, 0}}; struct timespec nap = {0, 200000};
    struct sigevent ev; timer_t tm; double t, a, b, c;

    setvbuf(stdout, NULL, _IOLBF, 0); setrlimit(RLIMIT_NOFILE, &r);
    memset(&ev, 0, sizeof(ev)); ev.sigev_notify = SIGEV_NONE; timer_create(CLOCK_MONOTONIC, &ev, &tm);
    fd = timerfd_create(CLOCK_MONOTONIC, 0);
    for (k = 0; k < 4; k++) {
        for (; n < counts[k]; n++) { int f = timerfd_create(CLOCK_MONOTONIC, 0); if (f < 0) { perror("timerfd_create"); return 1; } on(n & 3); timerfd_settime(f, 0, &far, NULL); }
        on(1);
        for (i = 0; i < 3000; i++) { t = now(); nanosleep(&nap, NULL); late[i] = now() - t - 200; }
        qsort(late, 3000, sizeof(double), cmp);
        for (t = now(), i = 0; i < 20000; i++) { timerfd_settime(fd, 0, &near, NULL); timerfd_settime(fd, 0, &off, NULL); } a = (now() - t) / 40000;
        for (t = now(), i = 0; i < 20000; i++) { setitimer(ITIMER_REAL, &al, NULL); setitimer(ITIMER_REAL, &no, NULL); } b = (now() - t) / 40000;
        for (t = now(), i = 0; i < 20000; i++) { timer_settime(tm, 0, &near, NULL); timer_settime(tm, 0, &off, NULL); } c = (now() - t) / 40000;
        printf("ROW %d timers: a 200 us sleep late by %.1f us (median), %.1f (99 of 100); a setting: timerfd %.2f, alarm %.2f, POSIX %.2f us\n", n, late[1500], late[2970], a, b, c);
    }
    return 0;
}
