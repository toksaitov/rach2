/*
 * timersig: the signals of setitimer's three timers and of POSIX timers beside
 * the calls that set, stop and take them.
 *
 * With its signal blocked in every thread, a timer of a few microseconds is
 * stopped at a random time: a time left in the old setting must mean that no
 * signal was sent, and none left that one is pending. Then a periodic timer's
 * signals are taken by whichever of four threads comes first while a fifth
 * sets it anew, threads end while a timer aims at them, and a thread that does
 * not lead execs beside its process's alarm.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef sigev_notify_thread_id
#define sigev_notify_thread_id __sev_fields.sigev_notify_thread_id
#endif

static int failures;
static volatile int stop;
static volatile unsigned long taken[65];

static void check(int ok, const char *what, long a, long b)
{
    printf("timersig: %s: %s (%ld, %ld)\n", what, ok ? "ok" : "FAIL", a, b);
    fflush(stdout);
    failures += !ok;
}

static long long now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000ll + t.tv_nsec;
}

/* Run for `ns` nanoseconds, most of them in user mode, which a virtual timer
 * counts alone: a clock call enters the kernel on i686. */
static void spin(long long ns)
{
    long long end = now() + ns;
    volatile int i;

    while (now() < end) {
        for (i = 0; i < 500; i++) {
        }
    }
}

static unsigned rnd(void)
{
    static unsigned x = 12345;

    x = x * 1103515245u + 12345u;
    return x >> 8;
}

/* Take a pending signal of `signo` without waiting: 1 when there was one. */
static int take(int signo)
{
    struct timespec none = {0, 0};
    sigset_t set;

    sigemptyset(&set);
    sigaddset(&set, signo);
    return sigtimedwait(&set, NULL, &none) == signo;
}

/* `n` rounds of the timer `which`, set to up to `us` microseconds and stopped
 * within twice that. */
static void exact_itimer(int which, int signo, int n, unsigned us, int periodic)
{
    long wrong = 0, sent = 0, early = 0;
    int i;

    for (i = 0; i < n; i++) {
        struct itimerval set = {{0, 0}, {0, 0}}, off = {{0, 0}, {0, 0}}, old;
        int left, got;

        set.it_value.tv_usec = 1 + rnd() % us;
        set.it_interval.tv_usec = periodic ? 1 + rnd() % us : 0;
        setitimer(which, &set, NULL);
        spin(rnd() % (us * 2000));
        setitimer(which, &off, &old);
        left = old.it_value.tv_sec != 0 || old.it_value.tv_usec != 0;
        got = take(signo);
        sent += got;
        /* a periodic timer of processor time runs on while its signal is
         * pending */
        wrong += periodic && which != ITIMER_REAL ? 0 : left == got;
        spin(20000);
        early += take(signo);
    }
    check(wrong == 0 && early == 0 && sent > 0 && sent < n,
          which == ITIMER_REAL ? periodic ? "real, periodic" : "real" :
          which == ITIMER_PROF ? "prof" : "virtual", wrong + early, sent);
}

/* The same of a POSIX timer of `clock`. */
static void exact_posix(clockid_t clock, int n, unsigned us, const char *what)
{
    struct sigevent ev;
    long wrong = 0, sent = 0, late = 0;
    timer_t t;
    int i;

    memset(&ev, 0, sizeof(ev));
    ev.sigev_notify = SIGEV_SIGNAL;
    ev.sigev_signo = SIGUSR1;
    if (timer_create(clock, &ev, &t) != 0) {
        check(0, what, errno, 0);
        return;
    }
    for (i = 0; i < n; i++) {
        struct itimerspec set = {{0, 0}, {0, 0}}, off = {{0, 0}, {0, 0}}, old;
        int left, got;

        set.it_value.tv_nsec = 1 + rnd() % (us * 1000);
        timer_settime(t, 0, &set, NULL);
        spin(rnd() % (us * 2000));
        timer_settime(t, 0, &off, &old);
        left = old.it_value.tv_sec != 0 || old.it_value.tv_nsec != 0;
        got = take(SIGUSR1);
        sent += got;
        wrong += left == got;
        spin(20000);
        late += take(SIGUSR1);
    }
    timer_delete(t);
    check(wrong == 0 && late == 0 && sent > 0 && sent < n, what, wrong + late, sent);
}

static void count(int signo)
{
    taken[signo]++;
}

static void *burn(void *arg)
{
    sigset_t set;

    sigemptyset(&set);
    pthread_sigmask(SIG_SETMASK, &set, NULL);
    while (!stop) {
        if (arg) {
            sched_yield();
        }
    }
    return NULL;
}

/* Five threads: four that take the signals of all timers, and this one, which
 * sets them again and again. */
static void crowd(void)
{
    struct itimerval ms = {{0, 1000}, {0, 1000}};
    struct itimerspec half = {{0, 500000}, {0, 500000}}, old;
    struct sigevent ev;
    pthread_t t[4];
    timer_t mono, cpu;
    long long end;
    int i;

    memset(&ev, 0, sizeof(ev));
    ev.sigev_notify = SIGEV_SIGNAL;
    ev.sigev_signo = SIGUSR1;
    timer_create(CLOCK_MONOTONIC, &ev, &mono);
    ev.sigev_signo = SIGUSR2;
    timer_create(CLOCK_PROCESS_CPUTIME_ID, &ev, &cpu);
    signal(SIGALRM, count);
    signal(SIGPROF, count);
    signal(SIGVTALRM, count);
    signal(SIGUSR1, count);
    signal(SIGUSR2, count);
    stop = 0;
    for (i = 0; i < 4; i++) {
        pthread_create(&t[i], NULL, burn, i & 1 ? &stop : NULL);
    }
    end = now() + 3000000000ll;
    while (now() < end) {
        setitimer(ITIMER_REAL, &ms, NULL);
        setitimer(ITIMER_PROF, &ms, NULL);
        setitimer(ITIMER_VIRTUAL, &ms, NULL);
        timer_settime(mono, 0, &half, &old);
        timer_settime(cpu, 0, &half, NULL);
        for (i = rnd() % 40; i > 0; i--) {
            timer_gettime(mono, &old);
            spin(100000);
        }
    }
    memset(&ms, 0, sizeof(ms));
    setitimer(ITIMER_REAL, &ms, NULL);
    setitimer(ITIMER_PROF, &ms, NULL);
    setitimer(ITIMER_VIRTUAL, &ms, NULL);
    timer_delete(mono);
    timer_delete(cpu);
    stop = 1;
    for (i = 0; i < 4; i++) {
        pthread_join(t[i], NULL);
    }
    check(taken[SIGALRM] > 100 && taken[SIGPROF] > 100, "a crowd takes SIGALRM and SIGPROF",
          taken[SIGALRM], taken[SIGPROF]);
    check(taken[SIGVTALRM] > 50 && taken[SIGUSR1] > 100, "and SIGVTALRM and a timer's",
          taken[SIGVTALRM], taken[SIGUSR1]);
    check(taken[SIGUSR2] > 50, "and a timer of processor time's", taken[SIGUSR2], 0);
    signal(SIGALRM, SIG_DFL);
}

static void *brief(void *arg)
{
    struct itimerspec set = {{0, 50000}, {0, 50000}};
    struct sigevent ev;
    timer_t *t = arg;
    sigset_t none;

    memset(&ev, 0, sizeof(ev));
    ev.sigev_notify = SIGEV_THREAD_ID;
    ev.sigev_signo = SIGUSR1;
    ev.sigev_notify_thread_id = (int)syscall(SYS_gettid);
    if (timer_create(CLOCK_MONOTONIC, &ev, t) != 0) {
        return (void *)1;
    }
    timer_settime(*t, 0, &set, NULL);
    sigemptyset(&none);
    pthread_sigmask(SIG_SETMASK, &none, NULL);
    spin(rnd() % 300000);
    return NULL;
}

/* Threads that end while a timer of 50 us aims at them, whose signals then go
 * to the process. */
static void ends(void)
{
    unsigned long before = taken[SIGUSR1];
    long i, bad = 0;
    void *res;

    for (i = 0; i < 400; i++) {
        pthread_t p;
        timer_t t;

        pthread_create(&p, NULL, brief, &t);
        pthread_join(p, &res);
        bad += res != NULL;
        spin(rnd() % 100000);
        if (!res) {
            timer_delete(t);
        }
        (void)take(SIGUSR1);
    }
    check(bad == 0 && taken[SIGUSR1] > before, "threads end under a timer aimed at them", bad,
          taken[SIGUSR1] - before);
}

static char *self;
static volatile int alarm_set;

static void *exec_thread(void *arg)
{
    while (!alarm_set) {
    }
    spin(*(long long *)arg);
    execl(self, self, "wait", (char *)NULL);
    _exit(3);
}

/* A thread that does not lead execs as its process's alarm comes: the alarm
 * must end the program before or after it, never go missing. */
static void execs(long n)
{
    long i, wrong = 0, before = 0;

    for (i = 0; i < n; i++) {
        long long wait = rnd() % 600000;
        struct itimerval set = {{0, 0}, {0, 0}};
        int st = 0;
        pid_t pid;

        set.it_value.tv_usec = 1 + rnd() % 1500;
        pid = fork();
        if (pid == 0) {
            pthread_t t;
            sigset_t all;

            sigfillset(&all);
            sigprocmask(SIG_SETMASK, &all, NULL);
            pthread_create(&t, NULL, exec_thread, &wait);
            setitimer(ITIMER_REAL, &set, NULL);
            alarm_set = 1;
            pause();
            _exit(4);
        }
        waitpid(pid, &st, 0);
        wrong += !(WIFEXITED(st) && WEXITSTATUS(st) == 0);
        before += !WIFEXITED(st);
    }
    check(wrong == 0, "an alarm outlives the exec of a thread", wrong, before);
}

int main(int argc, char **argv)
{
    sigset_t set;

    self = argv[0];
    sigemptyset(&set);
    sigaddset(&set, SIGALRM);
    sigaddset(&set, SIGPROF);
    sigaddset(&set, SIGVTALRM);
    sigaddset(&set, SIGUSR1);
    sigaddset(&set, SIGUSR2);
    if (argc > 1 && !strcmp(argv[1], "wait")) {
        struct timespec long_enough = {5, 0};

        sigemptyset(&set);
        sigaddset(&set, SIGALRM);
        _exit(sigtimedwait(&set, NULL, &long_enough) == SIGALRM ? 0 : 2);
    }
    sigprocmask(SIG_BLOCK, &set, NULL);
    if (argc > 2 && !strcmp(argv[1], "execs")) {
        execs(atol(argv[2]));
        return failures != 0;
    }
    exact_itimer(ITIMER_REAL, SIGALRM, 20000, 30, 0);
    exact_itimer(ITIMER_REAL, SIGALRM, 20000, 30, 1);
    exact_itimer(ITIMER_PROF, SIGPROF, 300, 5000, 0);
    exact_itimer(ITIMER_VIRTUAL, SIGVTALRM, 300, 5000, 0);
    exact_posix(CLOCK_MONOTONIC, 20000, 30, "posix, monotonic");
    exact_posix(CLOCK_PROCESS_CPUTIME_ID, 300, 5000, "posix, processor time");
    crowd();
    ends();
    execs(200);
    printf("timersig: %s\n", failures ? "FAIL" : "OK");
    return failures != 0;
}
