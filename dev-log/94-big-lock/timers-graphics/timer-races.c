/* timer-races: the timers a program has, timerfds, POSIX timers and alarms,
 * against what can meet their expiry on another processor: a new setting, a
 * close or a deletion, the signal being ignored, an exec by another thread, a
 * step of real time, and the end of the process. An expiry that never comes is
 * LOST, one before its time is early. As a program, or as process 1. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LONG_US 100000.0 /* an expiry this late is lost */

static int failed;

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e6 + t.tv_nsec / 1e3; }
static void on(int c) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(c, &s); sched_setaffinity(0, sizeof(s), &s); }
static unsigned rnd(unsigned *s) { *s = *s * 1103515245u + 12345u; return *s >> 8 & 0xffff; }
static void until(double t) { while (now() < t) ; }
static struct itimerspec in(double us, double every)
{
    struct itimerspec s;
    s.it_value.tv_sec = (time_t)(us / 1e6); s.it_value.tv_nsec = (long)((us - s.it_value.tv_sec * 1e6) * 1e3);
    s.it_interval.tv_sec = (time_t)(every / 1e6); s.it_interval.tv_nsec = (long)((every - s.it_interval.tv_sec * 1e6) * 1e3);
    return s;
}
static void say(const char *name, int n, int lost, int early, int wrong, const char *what)
{
    printf("ROW %s: %d rounds, LOST %d, early %d, wrong %d%s%s\n", name, n, lost, early, wrong, *what ? "; " : "", what);
    failed |= lost || early || wrong;
}

/* The partner on another processor does `job` for each turn. */
static volatile int turn, taken, quit;
static void (*volatile job)(int turn);
static void *partner(void *a)
{
    int n = 0;
    on((int)(long)a);
    for (;;) {
        while (turn == n) if (quit) return NULL;
        n = turn; job(n); taken = n;
    }
}
static pthread_t pt;
static void begin(void (*f)(int)) { turn = taken = quit = 0; job = f; pthread_create(&pt, NULL, partner, (void *)1L); on(0); }
static void go(int i) { turn = i; }
static void met(int i) { while (taken != i) ; }
static void end(void) { quit = 1; pthread_join(pt, NULL); }

/* 1: a timerfd set by one processor, about to expire there, set anew by another. */
static int fd; static double first;
static void set_first(int t) { struct itimerspec s = in(first, 0); (void)t; timerfd_settime(fd, 0, &s, NULL); }
static void row_set(int n)
{
    int i, lost = 0, early = 0, wrong = 0; unsigned r = 1; uint64_t c; struct itimerspec s;
    fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK); begin(set_first);
    for (i = 1; i <= n; i++) {
        double at, due; struct pollfd p = {0}; struct timespec most = {0, (long)(LONG_US * 1e3)};
        first = 60 + rnd(&r) % 20; go(i); at = now(); met(i);
        until(at + first - 10 + rnd(&r) % 60);      /* from before its expiry to well into its function */
        s = in(400, 0); due = now() + 400; timerfd_settime(fd, 0, &s, NULL);
        p.fd = fd; p.events = POLLIN;
        if (ppoll(&p, 1, &most, NULL) != 1) { lost++; continue; }
        if (now() < due) early++;
        if (read(fd, &c, 8) != 8 || c != 1) wrong++;
    }
    end(); close(fd); say("a timerfd set anew at its expiry", n, lost, early, wrong, "");
}

/* 2: a periodic timerfd, read as it expires, keeps its count. */
static void row_count(int n)
{
    int i, wrong = 0, lost = 0; uint64_t c, all = 0; double t0, el; struct itimerspec s = in(150, 150); char w[80];
    on(0); fd = timerfd_create(CLOCK_MONOTONIC, 0); t0 = now(); timerfd_settime(fd, 0, &s, NULL);
    for (i = 0; i < n; i++) { struct pollfd p = {fd, POLLIN, 0}; if (poll(&p, 1, 100) != 1) { lost++; break; } if (read(fd, &c, 8) == 8) all += c; }
    el = now() - t0; if ((double)all > el / 150 + 0.1 || (double)all < el / 150 - 1.5) wrong++;
    snprintf(w, sizeof(w), "%llu expirations in %.0f intervals", (unsigned long long)all, el / 150);
    close(fd); say("a periodic timerfd's count", n, lost, 0, wrong, w);
}

/* 3: an alarm about to expire on one processor, set anew by another. */
static void alarm_in(double us, double every) { struct itimerval v; v.it_value.tv_sec = (time_t)(us / 1e6); v.it_value.tv_usec = (long)(us - v.it_value.tv_sec * 1e6); v.it_interval.tv_sec = 0; v.it_interval.tv_usec = (long)every; setitimer(ITIMER_REAL, &v, NULL); }
static void alarm_first(int t) { (void)t; alarm_in(first, 0); }
static void row_alarm(int n)
{
    int i, lost = 0, early = 0, old = 0, merged = 0; unsigned r = 2; sigset_t set; char w[80];
    sigemptyset(&set); sigaddset(&set, SIGALRM); begin(alarm_first);
    for (i = 1; i <= n; i++) {
        double at, due; struct timespec none = {0, 0}, most = {0, (long)(LONG_US * 1e3)};
        first = 60 + rnd(&r) % 20; go(i); at = now(); met(i);
        until(at + first - 10 + rnd(&r) % 60);
        due = now() + 400; alarm_in(400, 0);
        if (sigtimedwait(&set, NULL, &none) == SIGALRM) { old++; if (now() >= due) { merged++; continue; } } /* the old setting's, sent before, and after a stall the new one's in the same signal */
        if (sigtimedwait(&set, NULL, &most) != SIGALRM) lost++; else if (now() < due) early++;
    }
    end(); snprintf(w, sizeof(w), "%d had sent the old one, %d of them with the new one's signal", old, merged); say("an alarm set anew at its expiry", n, lost, early, 0, w);
}

/* 4: a periodic alarm whose signal is taken on another processor. */
static void row_periodic(int n)
{
    int i, lost = 0, wrong = 0, got = 0; sigset_t set; double t0, el; char w[80]; struct timespec most = {0, (long)(LONG_US * 1e3)};
    sigemptyset(&set); sigaddset(&set, SIGALRM); on(2); t0 = now(); alarm_in(200, 200); on(3);
    for (i = 0; i < n; i++) { if (sigtimedwait(&set, NULL, &most) == SIGALRM) got++; else { lost++; alarm_in(200, 200); } }
    el = now() - t0; if (got > el / 200 + 1) wrong++;
    alarm_in(0, 0); while (sigtimedwait(&set, NULL, &(struct timespec){0, 0}) > 0) ;
    snprintf(w, sizeof(w), "%d signals in %.0f intervals", got, el / 200); say("a periodic alarm", n, lost, 0, wrong, w);
}

/* 5: a periodic POSIX timer: every expiry is a signal or in an overrun, also
 * beside another thread's settings and with the signal ignored for a while. */
static timer_t tm;
static void row_posix(int n)
{
    int i, lost = 0, wrong = 0; sigset_t set; siginfo_t si; double t0, el, short_by, worst = 0; long all = 0; char w[120];
    struct sigevent ev; struct itimerspec s = in(130, 130); struct timespec most = {0, (long)(LONG_US * 1e3)};
    memset(&ev, 0, sizeof(ev)); ev.sigev_notify = SIGEV_SIGNAL; ev.sigev_signo = SIGRTMIN; sigemptyset(&set); sigaddset(&set, SIGRTMIN);
    timer_create(CLOCK_MONOTONIC, &ev, &tm); on(1); t0 = now(); timer_settime(tm, 0, &s, NULL);
    for (i = 0; i < n; i++) { on(i & 3); if (sigtimedwait(&set, &si, &most) == SIGRTMIN) all += 1 + si.si_overrun; else { lost++; timer_settime(tm, 0, &s, NULL); } }
    /* A stall of the guest between the last signal and the clock shows as expirations missing; the next signal's overrun has them. */
    for (i = 0; ; i++) {
        el = now() - t0; short_by = el / 130 - (double)all; if (short_by > worst) worst = short_by;
        if ((double)all > el / 130 + 0.1) { wrong++; break; }
        if (short_by <= 2.5) break;
        if (i == 20) { wrong++; break; }
        if (sigtimedwait(&set, &si, &most) == SIGRTMIN) all += 1 + si.si_overrun; else { lost++; break; }
    }
    snprintf(w, sizeof(w), "%ld expirations in %.0f intervals, short by %.1f at most, %d looks more", all, el / 130, worst, i); say("a periodic POSIX timer's count", n, lost, 0, wrong && !lost, w);
}
static void hammer(int t) { unsigned r = (unsigned)t; int k; for (k = 0; k < 8; k++) { struct itimerspec s = in(20 + rnd(&r) % 60, 90); timer_settime(tm, 0, &s, NULL); until(now() + rnd(&r) % 90); } }
static void row_posix_set(int n)
{
    int i, lost = 0; sigset_t set; siginfo_t si; struct timespec most = {0, (long)(LONG_US * 1e3)};
    sigemptyset(&set); sigaddset(&set, SIGRTMIN); begin(hammer);
    for (i = 1; i <= n; i++) {
        go(i); while (taken != i) sigtimedwait(&set, &si, &(struct timespec){0, 50000});
        sigtimedwait(&set, &si, &(struct timespec){0, 0});  /* the last setting is periodic: more come */
        if (sigtimedwait(&set, &si, &most) != SIGRTMIN || sigtimedwait(&set, &si, &most) != SIGRTMIN) lost++;
    }
    end(); say("a POSIX timer set anew beside its signals", n, lost, 0, 0, "");
}
static void nothing(int s) { (void)s; }
static void row_ignored(int n)
{
    int i, lost = 0; sigset_t set, open; siginfo_t si; struct timespec most = {0, (long)(LONG_US * 1e3)}; struct sigaction ign, take;
    sigemptyset(&set); sigaddset(&set, SIGRTMIN); sigemptyset(&open); memset(&ign, 0, sizeof(ign)); ign.sa_handler = SIG_IGN; memset(&take, 0, sizeof(take)); take.sa_handler = nothing;
    for (i = 0; i < n; i++) {
        struct itimerspec s = in(100, 100);
        timer_settime(tm, 0, &s, NULL); sigaction(SIGRTMIN, &ign, NULL); sigprocmask(SIG_UNBLOCK, &set, NULL); until(now() + 250);
        sigprocmask(SIG_BLOCK, &set, NULL); sigaction(SIGRTMIN, &take, NULL);
        if (sigtimedwait(&set, &si, &most) != SIGRTMIN || sigtimedwait(&set, &si, &most) != SIGRTMIN) lost++;
    }
    timer_delete(tm); while (sigtimedwait(&set, &si, &(struct timespec){0, 0}) > 0) ;
    say("a POSIX timer whose signal was ignored", n, lost, 0, 0, "");
}

/* 6: another thread than the leader execs with an alarm about to expire. */
static char *self; static double exec_at;
static void *execer(void *a) { char *v[] = {self, (char *)"sleep", NULL}, *e[] = {NULL}; (void)a; on(1); until(exec_at); execve("/proc/self/exe", v, e); _exit(9); }
static void row_exec(int n)
{
    int i, lost = 0, wrong = 0, st; unsigned r = 5;
    for (i = 0; i < n; i++) {
        pid_t p = fork();
        if (p == 0) { pthread_t t; sigset_t s; sigemptyset(&s); sigprocmask(SIG_SETMASK, &s, NULL); signal(SIGALRM, SIG_DFL); on(2); exec_at = now() + 300; alarm_in(400 + i % 1200, 0); pthread_create(&t, NULL, execer, NULL); for (;;) pause(); }
        waitpid(p, &st, 0); (void)rnd(&r);
        if (WIFEXITED(st) && WEXITSTATUS(st) == 3) lost++; else if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGALRM) wrong++;
    }
    say("an alarm over another thread's exec", n, lost, 0, wrong, "");
}

/* 7: a timerfd on real time as the clock is set. */
static void step(int s) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); t.tv_sec += s; if (clock_settime(CLOCK_REALTIME, &t)) { perror("clock_settime"); failed = 1; } }
static void set_real(int t) { struct itimerspec s = in(0, 0); (void)t; clock_gettime(CLOCK_REALTIME, &s.it_value); s.it_value.tv_sec += 5; timerfd_settime(fd, TFD_TIMER_ABSTIME, &s, NULL); }
static void row_step(int n)
{
    int i, lost = 0, early = 0, late = 0, past; unsigned r = 6; struct itimerspec s, left; char w[80];
    fd = timerfd_create(CLOCK_REALTIME, TFD_NONBLOCK); begin(set_real);
    for (i = 1; i <= n; i++) {
        struct pollfd p = {fd, POLLIN, 0}; go(i); if (i & 1) until(now() + rnd(&r) % 12); else met(i); step(10); met(i);
        if (i & 1) { timerfd_gettime(fd, &left); if (left.it_value.tv_sec >= 1) continue; } /* set after the step */
        if (poll(&p, 1, 100) != 1) lost++;
    }
    end();
    for (i = 0; i < 20; i++) { /* a step back keeps it waiting, though its place in the tree has come */
        struct pollfd p = {fd, POLLIN, 0}; double end_at = now() + 2000; s = in(0, 0); clock_gettime(CLOCK_REALTIME, &s.it_value); s.it_value.tv_nsec += 2000000; if (s.it_value.tv_nsec >= 1000000000) { s.it_value.tv_nsec -= 1000000000; s.it_value.tv_sec++; }
        timerfd_settime(fd, TFD_TIMER_ABSTIME, &s, NULL); until(now() + 1900 + i * 10); step(-100); past = now() >= end_at; if (poll(&p, 1, 5) == 1) { if (past) late++; else early++; } step(100); if (poll(&p, 1, 100) != 1) lost++;
    }
    close(fd); snprintf(w, sizeof(w), "%d expired before a step back", late); say("a timerfd on real time as the clock is set", n + 20, lost, early, 0, w);
}

/* 8: a close, a deletion and an end of the process as the timers expire. */
static void close_it(int t) { struct itimerspec s = in(first, first); struct sigevent ev; (void)t; fd = timerfd_create(CLOCK_MONOTONIC, 0); timerfd_settime(fd, 0, &s, NULL); memset(&ev, 0, sizeof(ev)); ev.sigev_notify = SIGEV_SIGNAL; ev.sigev_signo = SIGRTMIN + 1; timer_create(CLOCK_MONOTONIC, &ev, &tm); timer_settime(tm, 0, &s, NULL); }
static void row_close(int n)
{
    int i; unsigned r = 8; sigset_t set; siginfo_t si; sigemptyset(&set); sigaddset(&set, SIGRTMIN + 1);
    begin(close_it);
    for (i = 1; i <= n; i++) { double at; first = 60 + rnd(&r) % 20; go(i); at = now(); met(i); until(at + first - 10 + rnd(&r) % 60); close(fd); timer_delete(tm); sigtimedwait(&set, &si, &(struct timespec){0, 0}); }
    end(); say("a close and a deletion at an expiry", n, 0, 0, 0, "");
}
static void row_end(int n)
{
    int i, st, wrong = 0; unsigned r = 9;
    for (i = 0; i < n; i++) {
        pid_t p = fork();
        if (p == 0) { int k; signal(SIGALRM, SIG_IGN); for (k = 0; k < 4; k++) { on(k); first = 50 + rnd(&r) % 100; close_it(0); } alarm_in(80, 70); on(i & 3); until(now() + 50 + i % 150); _exit(4); }
        waitpid(p, &st, 0); if (!WIFEXITED(st) || WEXITSTATUS(st) != 4) wrong++;
        (void)rnd(&r);
    }
    say("the end of a process as its timers expire", n, 0, 0, wrong, "");
}

int main(int argc, char **argv)
{
    sigset_t set; const char *only = getenv("ONLY");
    if (argc > 1 && strcmp(argv[1], "sleep") == 0) { usleep(300000); return 3; }
    setvbuf(stdout, NULL, _IOLBF, 0); self = argv[0];
    mount("proc", "/proc", "proc", 0, NULL);
    sigemptyset(&set); sigaddset(&set, SIGALRM); sigaddset(&set, SIGRTMIN); sigaddset(&set, SIGRTMIN + 1); sigprocmask(SIG_BLOCK, &set, NULL);
    if (!only || strchr(only, 't')) { row_set(1500); row_count(3000); }
    if (!only || strchr(only, 'a')) { row_alarm(1500); row_periodic(3000); }
    if (!only || strchr(only, 'p')) { row_posix(3000); row_posix_set(300); row_ignored(300); }
    if (!only || strchr(only, 'x')) row_exec(400);
    if (!only || strchr(only, 's')) row_step(1000);
    if (!only || strchr(only, 'c')) { row_close(1500); row_end(1000); }
    printf("timer-races: %s\n", failed ? "FAILED" : "done"); fflush(stdout); sync();
    if (getpid() == 1) reboot(RB_POWER_OFF);
    return failed;
}
