/* wait-cost: a futex there and back between two threads of one processor,
 * without a timeout, with one of 5 s and with one of 2 ms, in turn; the least
 * of 15 rounds each. Each way is one sleep. */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#ifndef SYS_futex_time64
#define FUTEX_NR SYS_futex
#else
#define FUTEX_NR SYS_futex_time64
#endif
struct ts64 { int64_t s, ns; };
static int w[2]; static volatile int kind;
static struct ts64 far = {5, 0}, near = {0, 2000000};
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e6 + t.tv_nsec / 1e3; }
static void on(int c) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(c, &s); sched_setaffinity(0, sizeof(s), &s); }
static void waitfor(int i) { while (__atomic_load_n(&w[i], __ATOMIC_ACQUIRE) == 0) syscall(FUTEX_NR, &w[i], FUTEX_WAIT | FUTEX_PRIVATE_FLAG, 0, kind == 0 ? NULL : kind == 1 ? &far : &near, NULL, 0); w[i] = 0; }
static void give(int i) { __atomic_store_n(&w[i], 1, __ATOMIC_RELEASE); syscall(FUTEX_NR, &w[i], FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1, NULL, NULL, 0); }
static void *pong(void *a) { struct sched_param sp = {10}; (void)a; syscall(SYS_sched_setscheduler, 0, SCHED_FIFO, &sp); for (;;) { waitfor(0); if (kind == 9) return NULL; give(1); } }
int main(void)
{
    double best[3] = {1e9, 1e9, 1e9}, t; int r, k, i; pthread_t p; const int n = 5000;
    struct sched_param sp = {10};
    on(2); if (syscall(SYS_sched_setscheduler, 0, SCHED_FIFO, &sp)) perror("fifo");
    pthread_create(&p, NULL, pong, NULL);
    for (r = 0; r < 15; r++) for (k = 0; k < 3; k++) { kind = k; t = now(); for (i = 0; i < n; i++) { give(0); waitfor(1); } t = (now() - t) / n; if (t < best[k]) best[k] = t; }
    printf("COST on one processor, there and back: no timeout %.3f us, one of 5 s %.3f, one of 2 ms %.3f\n", best[0], best[1], best[2]);
    return 0;
}
