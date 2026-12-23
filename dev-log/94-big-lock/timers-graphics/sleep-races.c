/* sleep-races: a sleeping thread's timer against what can meet it: a signal and a
 * futex wake at the deadline, a step of real time as the thread blocks, and
 * the end of the thread's process; and a crowd that wakes at one time. A
 * watcher tells a wait that was lost from one that is slow. As a program, or
 * as process 1. */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifndef SYS_futex_time64
#define FUTEX_NR SYS_futex
#else
#define FUTEX_NR SYS_futex_time64
#endif
struct ts64 { int64_t s; int64_t ns; };
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e6 + t.tv_nsec / 1e3; }
static void on(int c) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(c, &s); sched_setaffinity(0, sizeof(s), &s); }
static unsigned rnd(unsigned *s) { *s = *s * 1103515245u + 12345u; return *s >> 8 & 0xffff; }
static void hold(double us) { double t = now(); while (now() - t < us) ; }
static long fut(int *w, int op, int v, struct ts64 *t, unsigned bits) { return syscall(FUTEX_NR, w, op, v, t, NULL, bits); }
static int failed;

/* one sleeper: what it waits for now, and since when */
struct sl { volatile double since, due; volatile int kind; int word, efd; volatile int at; pid_t tid; pthread_t t; long done[3], cut[3], early, lost, bad; int cpu; };
static struct sl sl[3];
static volatile int stop;
static void hand(int s) { (void)s; }


static void *sleeper(void *a)
{
    struct sl *s = a; unsigned r = 7u + (unsigned)s->cpu; double t0, d, el; int k = 0, rc; uint64_t junk;
    on(s->cpu); prctl(PR_SET_TIMERSLACK, 1L); s->tid = (pid_t)syscall(SYS_gettid);
    while (!stop) {
        struct timespec q = {0, 0}, rem = {0, 0};
        d = 20 + rnd(&r) % 120; q.tv_nsec = (long)(d * 1000); k = (k + 1) % 3;
        s->at = sched_getcpu(); t0 = now(); s->due = t0 + d; s->kind = k; __sync_synchronize(); s->since = t0;
        if (k == 0) { rc = nanosleep(&q, &rem); rc = rc ? errno : 0; }
        else if (k == 1) { struct ts64 f = {0, q.tv_nsec}; rc = fut(&s->word, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, 0, &f, 0) ? errno : EINTR; rc = rc == ETIMEDOUT ? 0 : rc; }
        else { struct pollfd p = {s->efd, POLLIN, 0}; rc = ppoll(&p, 1, &q, NULL); rc = rc < 0 ? errno : rc > 0 ? EINTR : 0; if (p.revents) (void)!read(s->efd, &junk, 8); }
        el = now() - t0; s->since = 0;
        if (rc == 0) { s->done[k]++; if (el < d - 0.5) s->early++; }
        else if (rc == EINTR) { s->cut[k]++; if (k == 0 && rem.tv_nsec / 1e3 > d) s->bad++; }
        else s->bad++;
    }
    return NULL;
}
static void meet(double secs)
{
    unsigned r = 99; double end = now() + secs * 1e6, t; int i; uint64_t one = 1; long sent = 0, moved = 0;
    struct sigaction sa; memset(&sa, 0, sizeof(sa)); sa.sa_handler = hand; sigaction(SIGUSR1, &sa, NULL);
    double left[3] = {0, 0, 0}, woken[3] = {0, 0, 0}; /* the wait to leave alone after a wake, and the last wait woken */
    stop = 0;
    for (i = 0; i < 3; i++) { sl[i].cpu = i + 1; sl[i].efd = eventfd(0, EFD_NONBLOCK); pthread_create(&sl[i].t, NULL, sleeper, &sl[i]); }
    usleep(20000); on(0); i = 0;
    while (now() < end) {
        struct sl *s = &sl[i = (i + 1) % 3]; double since = s->since, due = s->due, aim;
        for (int j = 0; j < 3; j++) { double b = sl[j].since; t = now(); if (b != 0 && t - b > 300000 && sl[j].since == b) { sl[j].lost++; syscall(SYS_tgkill, getpid(), sl[j].tid, SIGUSR1); usleep(1000); } }
        if (since == 0 || since == woken[i] || since == left[i]) continue;
        if (woken[i] != 0 && left[i] < woken[i]) { left[i] = since; continue; }
        aim = due + (double)(rnd(&r) % 56) - 40;    /* 40 us before to 16 after */
        if (aim - now() > 400) continue;
        while (now() < aim) ;
        if (s->since != since && rnd(&r) % 4) continue; /* mostly only at the same wait */
        woken[i] = since;
        if (rnd(&r) % 2) { cpu_set_t c; CPU_ZERO(&c); CPU_SET(1 + s->at % 3, &c); sched_setaffinity(s->tid, sizeof(c), &c); moved++; } /* woken on another processor, it runs beside its timer's function */
        if (s->kind == 0 || rnd(&r) % 3 == 0) syscall(SYS_tgkill, getpid(), s->tid, SIGUSR1);
        else if (s->kind == 1) fut(&s->word, FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1, NULL, 0);
        else (void)!write(s->efd, &one, 8);
        sent++;
    }
    stop = 1;
    for (i = 0; i < 3; i++) { syscall(SYS_tgkill, getpid(), sl[i].tid, SIGUSR1); pthread_join(sl[i].t, NULL); }
    for (i = 1; i < 3; i++) { for (int k = 0; k < 3; k++) { sl[0].done[k] += sl[i].done[k]; sl[0].cut[k] += sl[i].cut[k]; } sl[0].early += sl[i].early; sl[0].lost += sl[i].lost; sl[0].bad += sl[i].bad; }
    printf("MEET %ld wakes sent, %ld to another processor: nanosleep %ld ran out %ld cut, futex %ld %ld, poll %ld %ld; early %ld wrong %ld LOST %ld\n", sent, moved,
           sl[0].done[0], sl[0].cut[0], sl[0].done[1], sl[0].cut[1], sl[0].done[2], sl[0].cut[2], sl[0].early, sl[0].bad, sl[0].lost);
    failed |= sl[0].early || sl[0].bad || sl[0].lost;
}

/* a step of real time as a thread blocks on it */
static volatile int turn, over, begun; static volatile double woke;
static int fword;
static void *realsleeper(void *a)
{
    int n = 0; (void)a; on(1);
    for (;;) {
        struct timespec t; while (turn == n) { if (over) return NULL; } n = turn;
        clock_gettime(CLOCK_REALTIME, &t); t.tv_sec += 5; begun = n;
        if (n & 1) clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, &t, NULL);
        else { struct ts64 f = {t.tv_sec, t.tv_nsec}; fut(&fword, FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG | FUTEX_CLOCK_REALTIME, 0, &f, ~0u); }
        woke = now();
    }
}
static void step(int s) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); t.tv_sec += s; if (clock_settime(CLOCK_REALTIME, &t)) { perror("clock_settime"); failed = 1; } }
static int cmp(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }
static void steps(int count, double most)
{
    static double lat[4000]; pthread_t t; int i, stuck = 0, before = 0, n = 0; unsigned r = 5; double at, w;
    pthread_create(&t, NULL, realsleeper, NULL); on(0);
    for (i = 1; i <= count; i++) {
        woke = 0; turn = i; while (begun != i) ; hold(rnd(&r) % (unsigned)most);
        at = now(); step(10);
        while ((w = woke) == 0 && now() - at < 300000) ;
        if (w == 0) { stuck++; printf("STEP turn %d, a %s, still asleep 300 ms after the step\n", i, i & 1 ? "clock_nanosleep" : "futex"); while ((w = woke) == 0) { step(10); usleep(20000); if (now() - at > 3e6) { puts("STEP a sleeper that nothing wakes"); failed = 1; return; } } }
        else if (w < at) before++; else lat[n++] = w - at;
        while (woke == 0) ;
    }
    over = 1; pthread_join(t, NULL);
    qsort(lat, n, sizeof(double), cmp);
    printf("STEP %d steps up to %.0f us after the wait began: woken after %.1f us, of 100 the worst %.1f, most %.1f; ended before %d; LOST %d\n", count, most, lat[n / 2], lat[n * 99 / 100], lat[n - 1], before, stuck);
    failed |= stuck != 0;
}
static void *backsleeper(void *a) { struct timespec t; (void)a; clock_gettime(CLOCK_REALTIME, &t); t.tv_nsec += 200000000; if (t.tv_nsec >= 1000000000) { t.tv_nsec -= 1000000000; t.tv_sec++; } clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, &t, NULL); woke = now(); return NULL; }
static void back(void)
{
    pthread_t t; double at = now(); int held;
    woke = 0; pthread_create(&t, NULL, backsleeper, NULL); usleep(50000); step(-100); usleep(300000); held = woke == 0; step(100); at = now(); pthread_join(t, NULL);
    printf("BACK a sleep of 200 ms with the clock set back: %s, and %.1f us after it was set right it ended\n", held ? "still asleep after 350" : "ENDED EARLY", woke - at);
    failed |= !held || woke - at > 20000;
}

/* processes killed while their sleepers' timers run */
static void *napper(void *a) { unsigned r = (unsigned)(long)a; prctl(PR_SET_TIMERSLACK, 1L); for (;;) { struct timespec t = {0, 1000L * (20 + rnd(&r) % 100)}; nanosleep(&t, NULL); } return NULL; }
static void kills(int count)
{
    int i, j, st; unsigned r = 3; double t0 = now();
    for (i = 0; i < count; i++) {
        pid_t p = fork();
        if (p == 0) { pthread_t t; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 16384); for (j = 0; j < 8; j++) pthread_create(&t, &at, napper, (void *)(long)(i * 8 + j)); napper((void *)77L); }
        if (p < 0) { perror("fork"); failed = 1; return; }
        hold(200 + rnd(&r) % 1500); kill(p, SIGKILL); waitpid(p, &st, 0);
    }
    printf("KILL %d processes of nine sleepers ended in %.1f s\n", count, (now() - t0) / 1e6);
}

/* a crowd that wakes at one time */
static double all; static volatile double cl[600]; static volatile int ready;
static void *one(void *a) { struct timespec t; double e; t.tv_sec = (time_t)(all / 1e6); t.tv_nsec = (long)((all - t.tv_sec * 1e6) * 1e3); __sync_fetch_and_add(&ready, 1); clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL); e = now(); cl[(long)a] = e - all; return NULL; }
static void crowd(int n)
{
    static pthread_t t[600]; static double c[600]; pthread_attr_t at; int i; cpu_set_t s;
    CPU_ZERO(&s); for (i = 0; i < 4; i++) CPU_SET(i, &s); sched_setaffinity(0, sizeof(s), &s);
    pthread_attr_init(&at); pthread_attr_setstacksize(&at, 16384); all = now() + 400000;
    for (i = 0; i < n; i++) pthread_create(&t[i], &at, one, (void *)(long)i);
    for (i = 0; i < n; i++) { pthread_join(t[i], NULL); c[i] = cl[i]; }
    qsort(c, n, sizeof(double), cmp);
    printf("CROWD %d threads due at once: late by %.1f us, the last %.1f\n", n, c[n / 2], c[n - 1]);
    failed |= c[0] < 0;
}

/* what a timed wait costs that its queue ends */
static int pw[2]; static volatile int timed;
static void *pong(void *a) { (void)a; on(1); for (;;) { struct ts64 f = {5, 0}; while (__atomic_load_n(&pw[0], __ATOMIC_ACQUIRE) == 0) fut(&pw[0], FUTEX_WAIT | FUTEX_PRIVATE_FLAG, 0, timed ? &f : NULL, 0); if (pw[0] == 2) return NULL; pw[0] = 0; __atomic_store_n(&pw[1], 1, __ATOMIC_RELEASE); fut(&pw[1], FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1, NULL, 0); } }
static void cost(void)
{
    pthread_t t; int k, i; double t0, r[2]; struct ts64 f = {5, 0}; struct timespec z = {0, 1};
    on(0); pthread_create(&t, NULL, pong, NULL);
    for (k = 0; k < 2; k++) {
        timed = k; t0 = now();
        for (i = 0; i < 40000; i++) { __atomic_store_n(&pw[0], 1, __ATOMIC_RELEASE); fut(&pw[0], FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1, NULL, 0); while (__atomic_load_n(&pw[1], __ATOMIC_ACQUIRE) == 0) fut(&pw[1], FUTEX_WAIT | FUTEX_PRIVATE_FLAG, 0, k ? &f : NULL, 0); pw[1] = 0; }
        r[k] = (now() - t0) / 40000;
    }
    pw[0] = 2; fut(&pw[0], FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1, NULL, 0); pthread_join(t, NULL);
    prctl(PR_SET_TIMERSLACK, 1L); t0 = now(); for (i = 0; i < 20000; i++) nanosleep(&z, NULL); t0 = (now() - t0) / 20000; prctl(PR_SET_TIMERSLACK, 50000L);
    printf("COST a futex there and back %.2f us, with timeouts %.2f; a sleep of 1 ns %.2f us\n", r[0], r[1], t0);
}
int main(void)
{
    const char *only;
    setvbuf(stdout, NULL, _IOLBF, 0);
    only = getenv("ONLY");
    if (!only || strchr(only, 'c')) { cost(); crowd(500); }
    if (!only || strchr(only, 'm')) meet(6);
    if (!only || strchr(only, 's')) { steps(3000, 60); back(); }
    if (!only || strchr(only, 'k')) kills(1500);
    printf("races: %s\n", failed ? "FAILED" : "done"); fflush(stdout);
    sync();
    if (getpid() == 1) reboot(RB_POWER_OFF);
    return failed;
}
