/*
 * races.c: the races of the futexes with priority inheritance, forced by the
 * holds of hold.py's kernel. The argument is the letters of the races to run,
 * a small one with its protection and a capital one without it; s is a load of
 * all the calls at once for eight seconds, which needs no hold. Each actor is a
 * process, and the words are in memory they share. For process 1 of a guest of
 * four processors.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LOCK_PI         6
#define UNLOCK_PI       7
#define WAIT_REQUEUE_PI 11
#define CMP_REQUEUE_PI  12
#define REALTIME        256
#define OWNER_DIED      0x40000000u
#define TID             0x3FFFFFFFu
#define HOLD_US         10000
#define LOCKS           4
#define ACTORS          12

static struct shared {
    volatile uint32_t m1, m2, cond;
    volatile int ready, done;
    volatile long rc[4];
    volatile uint32_t lock[LOCKS], in[LOCKS];
    volatile long ops, took, late, circles, ends, moved, broken, odd;
    volatile pid_t pid[ACTORS];
} *g;

static long fx(volatile uint32_t *w, int op, uint32_t val, const void *val2, volatile uint32_t *w2,
               uint32_t val3)
{
    long rc = syscall(SYS_futex, w, op, val, val2, w2, val3);

    return rc < 0 ? -errno : rc;
}

/** Real time in nanoseconds. */
static int64_t now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_REALTIME, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static void sleep_until(int64_t at)
{
    while (now() < at) {
        usleep(200);
    }
}

/** LOCK_PI until the real time `at`. */
static long lock_at(volatile uint32_t *w, int64_t at)
{
    long t[2] = {(long)(at / 1000000000), (long)(at % 1000000000)};

    return fx(w, LOCK_PI, 0, t, NULL, 0);
}

static long lock(volatile uint32_t *w, int ms)
{
    return lock_at(w, now() + (int64_t)ms * 1000000);
}

static long unlock(volatile uint32_t *w)
{
    return fx(w, UNLOCK_PI, 0, NULL, NULL, 0);
}

/** Take the free word as the C library does, with no call. */
static void own(volatile uint32_t *w)
{
    (void)__sync_val_compare_and_swap(w, 0, (uint32_t)getpid());
}

/** Arm the race `c` for a hold of `us`. */
static void arm(int c, int us)
{
    (void)fx(NULL, 100, c, (void *)(long)us, NULL, 0);
}

/** Wait until the armed hold runs. */
static void held(void)
{
    int64_t end = now() + 2000000000;

    while (fx(NULL, 101, 0, NULL, NULL, 0) != 1 && now() < end) {
    }
}

/** Have the word released at the caller's end, by a robust list on which it is
 * the one being taken or given back. */
static void robust(volatile uint32_t *w)
{
    static struct {
        uintptr_t next;
        long offset;
        uintptr_t pending;
    } head;

    head.next = (uintptr_t)&head;
    head.pending = w ? (uintptr_t)w | 1 : 0;
    (void)syscall(SYS_set_robust_list, &head, sizeof(head));
}

static void fifo(pid_t pid, int prio)
{
    struct sched_param p = {prio};

    /* musl's own refuses every call. */
    (void)syscall(SYS_sched_setscheduler, pid, prio ? SCHED_FIFO : SCHED_OTHER, &p);
}

/** Field `n` of the stat file of `pid`, counted from 1. */
static long field(pid_t pid, int n)
{
    char path[40], text[400], *p;
    int fd, r;

    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    fd = open(path, O_RDONLY);
    r = read(fd, text, sizeof(text) - 1);
    close(fd);
    text[r > 0 ? r : 0] = 0;
    p = strrchr(text, ')');
    for (n -= 2; p && n > 0; n--) {
        p = strchr(p + 1, ' ');
    }
    return !p ? 0 : p[1] == 'S' ? 'S' : strtol(p + 1, NULL, 10);
}

static void asleep(pid_t pid)
{
    do {
        usleep(2000);
    } while (field(pid, 3) != 'S');
}

/* The roles: what each process of a race does. */

/** Own the first word, and end or unlock it in the hold. */
static void owner(int c)
{
    if (c == 'b' || c == 'c') {
        robust(&g->m1);
    }
    own(&g->m1);
    g->ready = 1;
    held();
    if (c == 'a' || c == 'b' || c == 'c' || c == 'k') {
        _exit(0);
    }
    g->rc[1] = unlock(&g->m1);
    if (c == 'e') {
        g->rc[2] = lock(&g->m1, 500);
    }
    g->done = 1;
}

/** Own both words and do nothing. */
static void both(int c)
{
    own(&g->m1);
    own(&g->m2);
    g->ready = 1;
    while (!g->done) {
        usleep(1000);
    }
    (void)unlock(&g->m1);
    (void)c;
}

/** Keep the caller on processor `cpu`: a hold has its interrupts off, so whoever
 * acts meanwhile, or has a timer there, must be on another. */
static void pin(int cpu)
{
    unsigned long mask = 1ul << cpu;

    (void)syscall(SYS_sched_setaffinity, 0, sizeof(mask), &mask);
}

static pid_t start(void (*role)(int), int c)
{
    static int cpu;
    pid_t pid;

    cpu++;
    pid = fork();
    if (pid == 0) {
        pin(cpu);
        role(c);
        for (;;) {
            pause();
        }
    }
    return pid;
}

/** Take the first word and give it back 100 ms later. */
static void taker(int c)
{
    g->rc[3] = lock(&g->m1, 2000);
    usleep(100000);
    (void)unlock(&g->m1);
    (void)c;
}

static int64_t at; /* when a wait of a race ends */

static void short_wait(int c)
{
    if (c == 'h') {
        fifo(0, 20);
        g->rc[1] = lock_at(&g->m2, at);
    } else if (c == 'j') {
        long t[2] = {(long)(at / 1000000000), (long)(at % 1000000000)};

        g->rc[1] = fx(&g->cond, WAIT_REQUEUE_PI | REALTIME, 0, t, &g->m1, 0);
    } else {
        own(&g->m1);
        g->ready = 1;
        g->rc[1] = lock_at(&g->m2, at);
        usleep(50000);
        (void)unlock(&g->m1);
    }
}

static int letter; /* the race's, with its case */

/** Wait for the first word at a lower priority, in the hold of which the
 * waiter for the second leaves. */
static void low_taker(int c)
{
    fifo(0, 10);
    sleep_until(at - 10000000);
    arm(letter, 2 * HOLD_US);
    (void)lock(&g->m1, 500);
    (void)c;
}

static void owns_second(int c)
{
    own(&g->m2);
    g->ready = 1;
    if (c == 'l') {
        held();
        g->rc[1] = lock(&g->m1, 1000);
        (void)unlock(&g->m2);
    }
}

static void wait_ready(void)
{
    while (!g->ready) {
        usleep(500);
    }
    g->ready = 0;
}

/** Run the race `c`, a capital one without its protection. */
static void race(int c)
{
    int k = c | 32, i, us = HOLD_US;
    long rc = 0, was = 0;
    char text[160] = "";
    pid_t pid[3] = {0, 0, 0};
    int right = 0;

    memset(g, 0, sizeof(*g));
    pin(0);
    switch (k) {
    case 'a': /* a taker makes a state for an owner that ends */
    case 'b': /* a taker finds that the owner of the word has ended */
    case 'd': /* a taker is on the bucket and not yet among the waiters */
        pid[0] = start(owner, k);
        wait_ready();
        arm(c, us);
        rc = lock(&g->m1, 1000);
        right = rc == 0 && (g->m1 & TID) == (uint32_t)getpid();
        snprintf(text, sizeof(text), "the taker's lock answered %ld", rc);
        break;
    case 'c': /* the word changes while a taker finds the state */
        pid[0] = start(owner, k);
        wait_ready();
        pid[1] = start(taker, k);
        asleep(pid[1]);
        arm(c, us);
        rc = lock(&g->m1, 1000);
        right = rc == 0 && g->rc[3] == 0;
        snprintf(text, sizeof(text), "the taker's lock answered %ld, the waiter's %ld", rc, g->rc[3]);
        break;
    case 'e': /* an unlock finds a waiter that has given up */
    case 'f': /* an unlock gives the mutex to a waiter whose time is up */
    case 'k': /* an owner ends while its last waiter drops the state */
        pid[0] = start(owner, k);
        wait_ready();
        arm(c, us);
        rc = lock(&g->m1, 50);
        while (k != 'k' && !g->done) {
            usleep(1000);
        }
        if (k == 'e') {
            right = rc == -ETIMEDOUT && g->rc[1] == 0 && g->rc[2] == 0;
            snprintf(text, sizeof(text), "the unlock answered %ld and the next lock %ld", g->rc[1],
                     g->rc[2]);
        } else if (k == 'f') {
            right = rc == 0;
            snprintf(text, sizeof(text), "the waiter's lock answered %ld, and the word names %s", rc,
                     (g->m1 & TID) == (uint32_t)getpid() ? "it" : "another");
        } else {
            usleep(20000);
            right = rc == -ETIMEDOUT && field(pid[0], 3) != 'S';
            snprintf(text, sizeof(text), "the waiter's lock answered %ld", rc);
        }
        break;
    case 'g': /* a waiter's priority changes while it files */
        pid[0] = start(both, k);
        wait_ready();
        arm(c, us);
        pid[1] = start(taker, k);
        held();
        fifo(pid[1], 50);
        usleep(50000);
        was = field(pid[0], 18);
        right = was == -51;
        snprintf(text, sizeof(text), "the owner's priority is %ld, where the waiter gives -51", was);
        break;
    case 'h': /* a donation comes while another goes */
        pid[0] = start(both, k);
        wait_ready();
        at = now() + 60000000;
        pid[1] = start(short_wait, k);
        letter = c;
        pid[2] = start(low_taker, k);
        sleep_until(at + 30000000);
        while ((!g->rc[1] || fx(NULL, 101, 0, NULL, NULL, 0) == 1) && now() < at + 400000000) {
            usleep(500);
        }
        was = field(pid[0], 18);
        right = was == -11 && g->rc[1] == -ETIMEDOUT;
        snprintf(text, sizeof(text),
                 "the waiter's lock answered %ld and the owner's priority is %ld, where -11 is right",
                 g->rc[1], was);
        break;
    case 'i': /* the thread a walk stands on leaves its wait */
        pid[0] = start(owns_second, k);
        wait_ready();
        at = now() + 60000000;
        pid[1] = start(short_wait, k);
        wait_ready();
        sleep_until(at - 10000000);
        arm(c, 2 * us);
        rc = lock(&g->m1, 1000);
        right = rc == 0 && g->rc[1] == -ETIMEDOUT;
        snprintf(text, sizeof(text), "the two waits answered %ld and %ld", rc, g->rc[1]);
        break;
    case 'j': /* a condition's waiter gives up while it is moved */
        pid[0] = start(both, k);
        wait_ready();
        at = now() + 60000000;
        pid[1] = start(short_wait, k);
        sleep_until(at - 10000000);
        arm(c, 2 * us);
        was = fx(&g->cond, CMP_REQUEUE_PI, 1, NULL, &g->m1, 0);
        usleep(20000);
        g->done = 1;
        usleep(20000);
        rc = lock(&g->m1, 500);
        right = was == 1 && rc == 0 && g->rc[1] == -ETIMEDOUT;
        snprintf(text, sizeof(text), "the move answered %ld, the waiter %ld and the next lock %ld", was,
                 g->rc[1], rc);
        break;
    case 'n': /* no race: a priority goes along a chain, changes there and goes back */
        pid[0] = start(owns_second, k);
        wait_ready();
        at = now() + 60000000000;
        pid[1] = start(short_wait, k);
        wait_ready();
        asleep(pid[1]);
        pid[2] = start(taker, k);
        asleep(pid[2]);
        was = field(pid[0], 18);
        fifo(pid[2], 50);
        rc = field(pid[0], 18);
        fifo(pid[2], 30);
        i = (int)field(pid[0], 18);
        right = was == 20 && rc == -51 && i == -31 && field(pid[1], 18) == -31;
        kill(pid[2], SIGKILL);
        waitpid(pid[2], NULL, 0);
        pid[2] = 0;
        right &= field(pid[0], 18) == 20 && field(pid[1], 18) == 20;
        snprintf(text, sizeof(text),
                 "the last owner's priority was %ld, %ld, %d and %ld, where 20, -51, -31 and 20 are right",
                 was, rc, i, field(pid[0], 18));
        break;
    case 'l': /* two owners take each other's mutex */
        own(&g->m1);
        pid[0] = start(owns_second, k);
        wait_ready();
        arm(c, 2 * us);
        rc = lock(&g->m2, 1000);
        (void)unlock(&g->m1);
        usleep(20000);
        right = (rc == -EDEADLK || g->rc[1] == -EDEADLK) && rc != -ETIMEDOUT &&
                g->rc[1] != -ETIMEDOUT;
        snprintf(text, sizeof(text), "the two locks answered %ld and %ld", rc, g->rc[1]);
        break;
    }
    printf("%c: %s: %s\n", c, right ? "right" : "WRONG", text);
    fflush(stdout);
    for (i = 0; i < 3; i++) {
        if (pid[i]) {
            kill(pid[i], SIGKILL);
            waitpid(pid[i], NULL, 0);
        }
    }
}

/* The load: every call at once, with ends, priorities and circles. */

static uint32_t seed;

static uint32_t rnd(uint32_t n)
{
    seed = seed * 1103515245u + 12345u;
    return (seed >> 16) % n;
}

/** Count what `rc` says of a lock; whether it is had. */
static int had(long rc)
{
    if (rc == -ETIMEDOUT) {
        __sync_fetch_and_add(&g->late, 1);
    } else if (rc == -EDEADLK) {
        __sync_fetch_and_add(&g->circles, 1);
    } else if (rc != 0) {
        g->odd = rc;
    }
    return rc == 0;
}

static int take(int i)
{
    uint32_t me = (uint32_t)getpid();

    if (__sync_val_compare_and_swap(&g->lock[i], 0, me) != 0) {
        if (!had(lock_at(&g->lock[i], now() + 1000 * (int64_t)rnd(3000)))) {
            return 0;
        }
        (void)__sync_fetch_and_and(&g->lock[i], ~OWNER_DIED);
    }
    if (__sync_lock_test_and_set(&g->in[i], me) != 0) {
        __sync_fetch_and_add(&g->broken, 1);
    }
    __sync_fetch_and_add(&g->took, 1);
    return 1;
}

static void give(int i)
{
    uint32_t me = (uint32_t)getpid();
    long rc;

    if (__sync_val_compare_and_swap(&g->in[i], me, 0) != me) {
        __sync_fetch_and_add(&g->broken, 1);
    }
    if (__sync_val_compare_and_swap(&g->lock[i], me, 0) != me) {
        do {
            rc = unlock(&g->lock[i]);
        } while (rc == -EAGAIN);
        if (rc != 0) {
            g->odd = rc;
        }
    }
}

/** One process of the load, until the end or its own. */
static void load(int64_t end)
{
    uint32_t me = (uint32_t)getpid();
    int i, j;

    while (now() < end) {
        __sync_fetch_and_add(&g->ops, 1);
        i = (int)rnd(LOCKS);
        j = (int)rnd(LOCKS);
        if (rnd(8) == 0) {
            fifo(g->pid[rnd(ACTORS)], rnd(4) ? 1 + (int)rnd(40) : 0);
        }
        if (rnd(16) == 0) {
            /* Wait on the condition and have the first lock back with it. */
            int64_t t = now() + 1000 * (int64_t)rnd(3000);
            long ts[2] = {(long)(t / 1000000000), (long)(t % 1000000000)};
            long rc = fx(&g->cond, WAIT_REQUEUE_PI | REALTIME, 0, ts, &g->lock[0], 0);

            if (rc == 0) {
                (void)__sync_fetch_and_and(&g->lock[0], ~OWNER_DIED);
                if (__sync_lock_test_and_set(&g->in[0], me) != 0) {
                    __sync_fetch_and_add(&g->broken, 1);
                }
                __sync_fetch_and_add(&g->moved, 1);
                give(0);
            } else if (rc != -ETIMEDOUT && rc != -EAGAIN && rc != -EDEADLK) {
                g->odd = rc;
            }
            continue;
        }
        if (rnd(8) == 0) {
            long rc = fx(&g->cond, CMP_REQUEUE_PI, 1, (void *)(long)rnd(4), &g->lock[0], 0);

            /* It cannot take a lock for a waiter whose circle it closes. */
            if (rc < 0 && rc != -EDEADLK) {
                g->odd = rc;
            }
        }
        robust(&g->lock[i]);
        if (!take(i)) {
            robust(NULL);
            continue;
        }
        if (rnd(64) == 0) {
            g->in[i] = 0;
            __sync_fetch_and_add(&g->ends, 1);
            _exit(0);
        }
        robust(NULL);
        if (j != i && rnd(2) && take(j)) {
            give(j);
        }
        give(i);
    }
    _exit(0);
}

/** A process of the load. */
static pid_t load_start(int64_t end)
{
    pid_t pid = fork();

    if (pid == 0) {
        seed = (uint32_t)getpid() * 7919u;
        load(end);
    }
    return pid;
}

static void stress(void)
{
    int64_t end = now() + 8000000000ll;
    int i, status, fine = 1;
    pid_t pid;

    memset(g, 0, sizeof(*g));
    for (i = 0; i < ACTORS; i++) {
        g->pid[i] = load_start(end);
    }
    while ((pid = wait(&status)) > 0) {
        for (i = 0; i < ACTORS && g->pid[i] != pid; i++) {
        }
        if (i < ACTORS && now() < end) {
            g->pid[i] = load_start(end);
        }
    }
    for (i = 0; i < LOCKS; i++) {
        fine &= lock(&g->lock[i], 500) == 0;
    }
    printf("s: %s: %ld rounds, %ld locks, %ld late, %ld circles, %ld ends, %ld moved, %ld broken, "
           "odd answer %ld, the locks are %s at the end\n",
           fine && !g->broken && !g->odd ? "right" : "WRONG", g->ops, g->took, g->late, g->circles,
           g->ends, g->moved, g->broken, g->odd, fine ? "free" : "NOT free");
}

int main(int argc, char **argv)
{
    const char *p;

    g = mmap(NULL, sizeof(*g), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (p = argc > 1 ? argv[1] : "s"; *p; p++) {
        if (*p == 's') {
            stress();
        } else if (fork() == 0) {
            race(*p);
            _exit(0);
        } else {
            wait(NULL);
        }
    }
    printf("races: done\n");
    return 0;
}
