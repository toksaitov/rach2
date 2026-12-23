/* sleep-answers: each answer of nanosleep and clock_nanosleep: a whole sleep, one that a
 * handler cuts short with its remainder, one that a stop and a continue
 * interrupt and the kernel resumes, an absolute one, the CPU clocks, and the
 * refusals. A row that fails says so. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
static int bad;
#define ROW(ok, ...) do { int o_ = (ok); printf("sleep-answers: %s: ", o_ ? "ok" : "FAILED"); printf(__VA_ARGS__); printf("\n"); bad += !o_; } while (0)
static double ms(int c) { struct timespec t; clock_gettime(c, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static volatile int stop; static volatile unsigned long work;
static void *spin(void *a) { (void)a; while (!stop) work++; return 0; }
static void hand(int s) { (void)s; }
static void alarm_in(int us) { struct itimerspec i = {{0, 0}, {0, us * 1000L}}; static timer_t t; static int made; struct sigevent e = {0}; e.sigev_notify = SIGEV_SIGNAL; e.sigev_signo = SIGUSR1; if (!made++) timer_create(CLOCK_MONOTONIC, &e, &t); timer_settime(t, 0, &i, 0); }
int main(void) {
    struct sigaction sa; struct timespec q, r; double t, c; int rc, st, k; pthread_t th; pid_t p; clockid_t id;
    setvbuf(stdout, 0, _IOLBF, 0); sa = (struct sigaction){0}; sa.sa_handler = hand; sigaction(SIGUSR1, &sa, 0);
    printf("sleep-answers: %d bits\n", (int)sizeof(long) * 8);
    t = ms(1); q = (struct timespec){0, 30000000}; rc = nanosleep(&q, &r); t = ms(1) - t; ROW(rc == 0 && t >= 30 && t < 40, "30 ms: %d, %.2f ms", rc, t);
    t = ms(1); q.tv_nsec = 0; rc = nanosleep(&q, 0); t = ms(1) - t; ROW(rc == 0 && t < 5, "0 ms: %d, %.2f ms", rc, t);
    for (k = 0; k < 2; k++) { q = (struct timespec){0, 100000000}; r = (struct timespec){9, 9}; alarm_in(30000); t = ms(1); rc = k ? clock_nanosleep(CLOCK_MONOTONIC, 0, &q, &r) : nanosleep(&q, &r) ? errno : 0; t = ms(1) - t;
        ROW(rc == EINTR && t >= 29 && t < 45 && r.tv_sec == 0 && r.tv_nsec / 1e6 + t > 98 && r.tv_nsec / 1e6 + t < 103, "a handler at 30 of 100 ms, %s: %d, %.2f ms and %.2f left", k ? "clock_nanosleep" : "nanosleep", rc, t, r.tv_nsec / 1e6); }
    q = (struct timespec){0, 100000000}; alarm_in(30000); rc = syscall(SYS_nanosleep, &q, (void *)8) ? errno : 0; ROW(rc == EFAULT, "a remainder that cannot be written: %d", rc);
    if (!(p = fork())) { t = ms(1); q = (struct timespec){0, 200000000}; rc = nanosleep(&q, 0); t = ms(1) - t; _exit(rc == 0 && t >= 200 && t < 215 ? 0 : 1); }
    usleep(50000); kill(p, SIGSTOP); usleep(50000); kill(p, SIGCONT); waitpid(p, &st, 0); ROW(st == 0, "a stop and a continue in 200 ms: resumed to its end, status %x", st);
    if (!(p = fork())) { q = (struct timespec){5, 0}; nanosleep(&q, 0); _exit(0); }
    usleep(30000); t = ms(1); kill(p, SIGKILL); waitpid(p, &st, 0); t = ms(1) - t; ROW(WIFSIGNALED(st) && t < 20, "a kill ends a sleep of 5 s: %.2f ms", t);
    for (k = 0; k < 2; k++) { clock_gettime(k, &q); q.tv_nsec += 40000000; if (q.tv_nsec >= 1000000000) { q.tv_sec++; q.tv_nsec -= 1000000000; } t = ms(1); rc = clock_nanosleep(k, TIMER_ABSTIME, &q, 0); t = ms(1) - t; ROW(rc == 0 && t >= 39 && t < 50, "to a time 40 ms on, clock %d: %d, %.2f ms", k, rc, t); }
    q = (struct timespec){1, 0}; t = ms(1); rc = clock_nanosleep(1, TIMER_ABSTIME, &q, 0); ROW(rc == 0 && ms(1) - t < 2, "to a time gone by: %d", rc);
    q = (struct timespec){0, 1000000000}; rc = nanosleep(&q, 0) ? errno : 0; ROW(rc == EINVAL, "a second of nanoseconds: %d", rc);
    rc = syscall(SYS_nanosleep, (void *)8, 0) ? errno : 0; ROW(rc == EFAULT, "a request that cannot be read: %d", rc);
    q = (struct timespec){0, 1000}; rc = clock_nanosleep(CLOCK_MONOTONIC_RAW, 0, &q, 0); ROW(rc == ENOTSUP, "the raw clock: %d", rc);
    rc = syscall(SYS_clock_nanosleep, CLOCK_THREAD_CPUTIME_ID, 0, &q, 0) ? errno : 0; ROW(rc == ENOTSUP, "the thread's CPU clock: %d", rc);
    rc = clock_nanosleep((clockid_t)(~(unsigned)30000 << 3 | 2), 0, &q, 0); ROW(rc == EINVAL, "a CPU clock of no process: %d", rc);
    pthread_create(&th, 0, spin, 0); usleep(20000);
    c = ms(CLOCK_PROCESS_CPUTIME_ID); t = ms(1); q = (struct timespec){0, 60000000}; rc = clock_nanosleep(CLOCK_PROCESS_CPUTIME_ID, 0, &q, 0); c = ms(CLOCK_PROCESS_CPUTIME_ID) - c; ROW(rc == 0 && c >= 56 && c < 90, "60 ms of the process's CPU time: %d, %.1f ms of it, %.1f ms", rc, c, ms(1) - t);
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &q); q.tv_nsec += 60000000; if (q.tv_nsec >= 1000000000) { q.tv_sec++; q.tv_nsec -= 1000000000; } t = ms(1); rc = clock_nanosleep(CLOCK_PROCESS_CPUTIME_ID, TIMER_ABSTIME, &q, 0); t = ms(1) - t; ROW(rc == 0 && t > 40 && t < 100, "to a time of it: %d, %.1f ms", rc, t);
    clock_getcpuclockid(getpid(), &id); q = (struct timespec){1, 0}; r = (struct timespec){9, 9}; alarm_in(30000); rc = clock_nanosleep(id, 0, &q, &r); ROW(rc == EINTR && r.tv_sec == 0 && r.tv_nsec > 900000000, "a handler in 1 s of it: %d, %.1f ms left", rc, r.tv_nsec / 1e6);
    stop = 1; pthread_join(th, 0); printf("sleep-answers: %d failed\n", bad); return bad; }
