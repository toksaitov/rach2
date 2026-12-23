/* late-list: a futex's waiter that a signal takes out of its wait after a wake
 * has listed it and before the wake is made (late-list.py holds that window
 * open for 2 ms), and that then sleeps in another call, stops or ends: the
 * late wake must end none of these. And a waiter of two futexes that two
 * threads wake at once. As process 1, on Rach2 and on Linux. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define ROUNDS 8
#define SLEEP_US 12000 /* the second sleep, longer than the window */

struct shared {
    volatile int word, other, ready, go, tid, pid;
    volatile int two[2];
};
static struct shared *s;
static int bad;

static long us(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000L + t.tv_nsec / 1000;
}

static void nap(long n)
{
    struct timespec t = {n / 1000000, n % 1000000 * 1000};

    while (nanosleep(&t, &t) != 0) {
    }
}

/* On i386 the C library's time has 64-bit seconds, which its first futex call
 * does not take. */
#ifdef SYS_futex_time64
#define FUTEX_CALL SYS_futex_time64
#else
#define FUTEX_CALL SYS_futex
#endif

static long futex(volatile int *w, int op, int val, const struct timespec *t)
{
    return syscall(FUTEX_CALL, w, op, val, t, NULL, 0);
}

static volatile int took;

static void handler(int signo)
{
    (void)signo;
    took = 1;
}

static void check(int ok, const char *what, long a, long b)
{
    if (!ok) {
        bad++;
        printf("LATE FAIL %s: %ld %ld\n", what, a, b);
    }
}

/* The second sleeps: each lasts SLEEP_US and gives its own answer. */
enum { NAP, PIPE, FUTEX, POLL, SIGWAIT, WAIT, STOP, END, KINDS };
static const char *const names[] = {"nanosleep", "read", "futex", "poll", "sigtimedwait", "wait4",
                                    "a stop",    "an end"};

/** The waiter's second sleep of `kind`, whose answer is checked. */
static void second(int kind)
{
    struct timespec t = {0, SLEEP_US * 1000};
    struct pollfd none = {-1, 0, 0};
    long from = us(), rc = 0, lasted;
    sigset_t set;
    int fd[2];
    pid_t child;
    char c;

    errno = 0;
    switch (kind) {
    case NAP:
        rc = nanosleep(&t, NULL);
        check(rc == 0, names[kind], rc, errno);
        break;
    case PIPE:
    case WAIT:
        rc = pipe(fd);
        child = fork();
        if (child == 0) {
            nap(SLEEP_US + 2000);
            rc = write(fd[1], "x", 1);
            _exit(7);
        }
        if (kind == PIPE) {
            rc = read(fd[0], &c, 1);
            check(rc == 1, names[kind], rc, errno);
            lasted = us() - from;
            waitpid(child, NULL, 0);
            check(lasted >= SLEEP_US, names[kind], lasted, 0);
        } else {
            rc = waitpid(child, NULL, 0);
            check(rc == child, names[kind], rc, errno);
        }
        close(fd[0]);
        close(fd[1]);
        break;
    case FUTEX:
        rc = futex(&s->other, FUTEX_WAIT, 0, &t);
        check(rc == -1 && errno == ETIMEDOUT, names[kind], rc, errno);
        break;
    case POLL:
        rc = poll(&none, 1, SLEEP_US / 1000);
        check(rc == 0, names[kind], rc, errno);
        break;
    case SIGWAIT:
        sigemptyset(&set);
        sigaddset(&set, SIGUSR2);
        rc = sigtimedwait(&set, NULL, &t);
        check(rc == -1 && errno == EAGAIN, names[kind], rc, errno);
        break;
    case STOP:
        raise(SIGSTOP);
        break;
    default:
        break;
    }
    lasted = us() - from;
    check(kind == END || kind == STOP || lasted >= SLEEP_US - 1000, names[kind], lasted, 1);
}

/** The waiter, a process of its own: each round one wait, then `kind`. */
static void waiter(int kind)
{
    struct sigaction sa;
    sigset_t set;
    long rc;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handler;
    sigaction(SIGUSR1, &sa, NULL);
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    sigprocmask(SIG_BLOCK, &set, NULL);
    bad = 0;
    s->pid = getpid();
    s->ready = 1;
    do {
        rc = futex(&s->word, FUTEX_WAIT, 0, NULL);
    } while (rc != 0 && errno == EINTR);
    check(rc == 0, "the wait", rc, errno);
    while (!took) { /* on Linux the wake is made before the signal is sent */
    }
    second(kind);
    _exit(bad != 0);
}

/** Send the signal half a millisecond into the wake. */
static void *signaller(void *arg)
{
    long at;

    (void)arg;
    while (!s->go) {
    }
    at = us() + 500;
    while (us() < at) {
    }
    kill(s->pid, SIGUSR1);
    return NULL;
}

static void one(int kind)
{
    pthread_t t;
    pid_t pid;
    int st = 0;
    long woke;

    memset(s, 0, sizeof(*s));
    pid = fork();
    if (pid == 0) {
        waiter(kind);
    }
    while (!s->ready) {
        nap(100);
    }
    nap(2000);
    pthread_create(&t, NULL, signaller, NULL);
    s->go = 1;
    woke = futex(&s->word, FUTEX_WAKE, 1, NULL);
    check(woke == 1, "the wake's count", woke, errno);
    pthread_join(t, NULL);
    if (kind == STOP) {
        waitpid(pid, &st, WUNTRACED);
        check(WIFSTOPPED(st), "stopped", st, 0);
        nap(8000);
        check(waitpid(pid, &st, WNOHANG | WCONTINUED) == 0, "still stopped", st, 0);
        kill(pid, SIGCONT);
    }
    waitpid(pid, &st, 0);
    check(WIFEXITED(st) && WEXITSTATUS(st) == 0, names[kind], st, 2);
}

struct waitv {
    uint64_t val, addr;
    uint32_t flags, unused;
};

/** Wake one of the two futexes as the round begins. */
static void *waker(void *arg)
{
    int i = (int)(long)arg, round;
    long woke = 0, at;

    for (round = 1; round <= ROUNDS * 4; round++) {
        while (s->go != round) {
        }
        at = us() + 1000; /* the waiter sleeps by then */
        while (us() < at) {
        }
        s->two[i] = round;
        woke += futex(&s->two[i], FUTEX_WAKE, 1, NULL);
        __sync_fetch_and_add(&s->ready, 1);
    }
    return (void *)woke;
}

/** One waiter of two futexes, woken by two threads at once. */
static void both(void)
{
    struct waitv v[2];
    pthread_t t[2];
    void *woke[2];
    int round, i;
    long rc;

    memset(s, 0, sizeof(*s));
    memset(v, 0, sizeof(v));
    for (i = 0; i < 2; i++) {
        v[i].addr = (uintptr_t)&s->two[i];
        v[i].flags = 2;
        pthread_create(&t[i], NULL, waker, (void *)(long)i);
    }
    for (round = 1; round <= ROUNDS * 4; round++) {
        v[0].val = v[1].val = round - 1;
        s->ready = 0;
        s->go = round;
        rc = syscall(449, v, 2, 0, NULL, 0);
        check(rc == 0 || rc == 1 || (rc == -1 && errno == EAGAIN), "two futexes", rc, errno);
        while (s->ready != 2) {
        }
    }
    for (i = 0; i < 2; i++) {
        pthread_join(t[i], &woke[i]);
    }
    printf("LATE two futexes: %d rounds, the wakes found %ld and %ld\n", ROUNDS * 4, (long)woke[0], (long)woke[1]);
}

int main(void)
{
    int kind, round;

    setvbuf(stdout, NULL, _IOLBF, 0);
    s = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    for (kind = 0; kind < KINDS; kind++) {
        for (round = 0; round < ROUNDS; round++) {
            one(kind);
        }
        printf("LATE %s: %d rounds\n", names[kind], ROUNDS);
    }
    both();
    printf("LATE %s\n", bad ? "FAILED" : "OK");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
