/* slice.c: as process 1 or a program: the time of a switch between two
 * processes on one processor, and how long a thread that wakes there waits
 * behind threads that compute, with the longest time each of those stands. */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile int stop;
static double gap[4];
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e6 + t.tv_nsec / 1e3; }
static int cmp(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }
static void on(int c) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(c, &s); sched_setaffinity(0, sizeof(s), &s); }

static void *spin(void *a)
{
    int i = (int)(long)a; double t, u;
    on(2);
    for (t = now(); !stop; t = u) { u = now(); if (u - t > gap[i]) gap[i] = u - t; }
    return NULL;
}

/* N threads compute on processor 2; one more sleeps 7.3 ms, or with
 * `spread` 4.3 to 10.3 at random, computes `work` us and sleeps again. */
static void wakes(int n, int work, int spread)
{
    unsigned int seed = 1;
    static double late[1500]; pthread_t t[4]; long i; struct timespec nap = {0, 7300000}; double a, b;
    stop = 0; memset(gap, 0, sizeof(gap)); on(1);
    for (i = 0; i < n; i++) pthread_create(&t[i], NULL, spin, (void *)i);
    on(2);
    for (i = 0; i < 700; i++) { nap.tv_nsec = 7300000 + (spread ? (long)(rand_r(&seed) % 6000) * 1000 - 3000000 : 0); a = now(); nanosleep(&nap, NULL); b = now(); late[i] = b - a - nap.tv_nsec / 1e3; while (now() - b < work) { } }
    stop = 1; on(1);
    for (i = 0; i < n; i++) pthread_join(t[i], NULL);
    qsort(late, 700, sizeof(double), cmp);
    printf("ROW %d compute, one wakes%s and works %d us: late by %.0f us (median), %.0f (9 of 10), %.0f (99 of 100), %.0f (most); a computing one stood %.0f us at the longest\n", n, spread ? " at random" : "", work, late[350], late[630], late[693], late[699], gap[0]);
}

int main(void)
{
    int p[2], q[2], k; long i; char c = 0; pid_t pid; double t;
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (k = 0; k < 1; k++) {
        if (pipe(p) || pipe(q)) return 1;
        on(1);
        if ((pid = fork()) == 0) { close(p[1]); close(q[0]); while (read(p[0], &c, 1) == 1) if (write(q[1], &c, 1) != 1) break; _exit(0); }
        close(p[0]); close(q[1]);
        for (t = now(), i = 0; now() - t < 700000; i++) { if (write(p[1], &c, 1) != 1 || read(q[0], &c, 1) != 1) return 1; }
        printf("ROW a pair on one processor: %.2f us a round\n", (now() - t) / i);
        close(p[1]); close(q[0]); waitpid(pid, NULL, 0);
    }
    wakes(1, 2000, 0); wakes(1, 2000, 1); wakes(3, 0, 1); wakes(3, 1000, 1); wakes(3, 2000, 0); wakes(3, 2000, 1); wakes(3, 2000, 1);
    return 0;
}
