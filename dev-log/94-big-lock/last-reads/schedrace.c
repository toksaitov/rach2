/*
 * schedrace.c: the init of a guest whose threads change the scheduling of one
 * thread at once, a family of races a row. keep: sched_setparam beside a change
 * of the policy, whose policy must stay. attr: each reading of the parameters
 * is one that a call stored. slack: prctl's timer slack beside a real-time
 * policy, which has none. nice: setpriority beside a change of the policy, and
 * both must stay. inherit: the owner of a priority-inheriting futex has the
 * priority of its waiter, whose policy changes as it begins to wait, or while
 * others' do. affinity: of two masks set at once one stays, and the thread runs
 * where it says. walk: the priority calls over a user's processes beside forks
 * and ends. It needs four processors. `rounds=N` on the kernel's line changes the length, `only=NAME`
 * runs one.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define LOCK_PI   6
#define UNLOCK_PI 7
#define PRIVATE   128
struct attr {
    uint32_t size, policy;
    uint64_t flags;
    int32_t nice;
    uint32_t priority;
    uint64_t runtime, deadline, period;
};
static volatile long wrongs, total, stop;
static int rounds = 2000;

static void wrong(const char *what, long a, long b)
{
    if (__sync_fetch_and_add(&wrongs, 1) < 8) {
        char line[160];
        int n = snprintf(line, sizeof(line), "schedrace: wrong: %s %ld %ld\n", what, a, b);

        write(1, line, n);
    }
}
static void spin(unsigned n)
{
    while (n--) __asm__ volatile("pause");
}
/* A gate that N threads leave together, round after round. */
struct gate { volatile long in; };
static void meet(struct gate *g, long n, long round)
{
    unsigned k = 0;

    __sync_fetch_and_add(&g->in, 1);
    while (g->in < n * (round + 1)) {
        spin(1);
        if (++k % 20000 == 0) sched_yield();
    }
}
static int set_policy(long tid, int policy, int prio)
{
    struct sched_param sp;

    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = prio;
    return syscall(SYS_sched_setscheduler, tid, policy, &sp) < 0 ? -errno : 0;
}
static int set_attr(long tid, int policy, int prio, int nice, long slice)
{
    struct attr a;

    memset(&a, 0, sizeof(a));
    a.size = sizeof(a), a.policy = policy, a.priority = prio, a.nice = nice, a.runtime = slice;
    return syscall(SYS_sched_setattr, tid, &a, 0) < 0 ? -errno : 0;
}
static int get_attr(long tid, struct attr *a)
{
    memset(a, 0, sizeof(*a));
    return syscall(SYS_sched_getattr, tid, a, sizeof(*a), 0) < 0 ? -errno : 0;
}
static long stat_field(long tid, int which)
{
    char path[64], line[512] = "", *s;
    int fd;

    snprintf(path, sizeof(path), "/proc/self/task/%ld/stat", tid);
    fd = open(path, O_RDONLY);
    if (fd < 0) return -99999;
    read(fd, line, sizeof(line) - 1);
    close(fd);
    s = strrchr(line, ')');
    if (!s) return -99999;
    s += 2;
    if (which == 3) return *s;
    for (which -= 3; which > 0 && s; which--) { s = strchr(s, ' '); if (s) s++; }
    return s ? atol(s) : -99999;
}

/* The thread the calls change: it waits in short sleeps, or runs. */
static volatile long target, target_runs;
static struct gate gate;
static void *body(void *arg)
{
    (void)arg;
    target = gettid();
    while (!stop) {
        if (target_runs) spin(100);
        else usleep(500);
    }
    return NULL;
}
static pthread_t begin(void)
{
    pthread_t t;

    stop = target = gate.in = 0;
    pthread_create(&t, NULL, body, NULL);
    while (!target) spin(10);
    return t;
}
static void finish(pthread_t t)
{
    stop = 1;
    pthread_join(t, NULL);
}

static volatile long param_rc;
static void *keeper(void *arg)
{
    int i;

    (void)arg;
    for (i = 0; i < rounds; i++) {
        struct sched_param sp;

        memset(&sp, 0, sizeof(sp));
        meet(&gate, 2, 2 * i);
        spin(i % 64 * 4);
        param_rc = syscall(SYS_sched_setparam, target, &sp) < 0 ? -errno : 0;
        meet(&gate, 2, 2 * i + 1);
    }
    return NULL;
}
static void r_keep(void)
{
    pthread_t t = begin(), k;
    struct attr a;
    int i;

    pthread_create(&k, NULL, keeper, NULL);
    for (i = 0; i < rounds; i++) {
        target_runs = i >> 3 & 1;
        set_policy(target, SCHED_OTHER, 0);
        meet(&gate, 2, 2 * i);
        spin(i / 64 % 64 * 4);
        if (set_policy(target, SCHED_FIFO, 5)) wrong("a policy's errno", errno, i);
        meet(&gate, 2, 2 * i + 1);
        get_attr(target, &a);
        if (a.policy != SCHED_FIFO || a.priority != 5) wrong("the policy that stays", a.policy, a.priority);
        if (param_rc != 0 && param_rc != -EINVAL) wrong("a parameter's errno", param_rc, i);
        total++;
    }
    pthread_join(k, NULL);
    set_policy(target, SCHED_OTHER, 0);
    finish(t);
}

static void *attr_reader(void *arg)
{
    struct attr a;

    while (!stop) {
        int rc = get_attr(target, &a);

        if (rc) { wrong("a reading's errno", rc, 0); continue; }
        if (!((a.policy == SCHED_FIFO && a.priority == 5) ||
              (a.policy == SCHED_RR && a.priority == 9) ||
              (a.policy == SCHED_OTHER && a.priority == 0 && a.nice == 3 && a.runtime == 1000000) ||
              (a.policy == SCHED_BATCH && a.priority == 0 && a.nice == 7 && a.runtime == 2000000)))
            wrong("a policy with", a.policy * 1000 + a.priority, a.nice * 100000000L + (long)a.runtime);
        __sync_fetch_and_add(&total, 1);
    }
    return arg;
}
static void r_attr(void)
{
    pthread_t t = begin(), k[2];
    int i;

    target_runs = 0;
    set_attr(target, SCHED_OTHER, 0, 3, 1000000);
    for (i = 0; i < 2; i++) pthread_create(&k[i], NULL, attr_reader, NULL);
    for (i = 0; i < rounds * 4; i++) {
        switch (i & 3) {
        case 0: set_attr(target, SCHED_BATCH, 0, 7, 2000000); break;
        case 1: set_attr(target, SCHED_FIFO, 5, 0, 0); break;
        case 2: set_attr(target, SCHED_OTHER, 0, 3, 1000000); break;
        default: set_attr(target, SCHED_RR, 9, 0, 0); break;
        }
    }
    stop = 1;
    for (i = 0; i < 2; i++) pthread_join(k[i], NULL);
    set_policy(target, SCHED_OTHER, 0);
    finish(t);
}

static void *slacker(void *arg)
{
    int i;

    (void)arg;
    target = gettid();
    for (i = 0; i < rounds; i++) {
        long slack;

        meet(&gate, 2, 2 * i);
        spin(i % 64 * 4);
        prctl(PR_SET_TIMERSLACK, 1234);
        meet(&gate, 2, 2 * i + 1);
        slack = prctl(PR_GET_TIMERSLACK);
        if (slack != 0) wrong("a real-time thread's slack", slack, i);
        set_policy(0, SCHED_OTHER, 0);
        total++;
    }
    return NULL;
}
static void r_slack(void)
{
    pthread_t t;
    int i;

    target = gate.in = 0;
    pthread_create(&t, NULL, slacker, NULL);
    while (!target) spin(10);
    for (i = 0; i < rounds; i++) {
        meet(&gate, 2, 2 * i);
        spin(i / 64 % 64 * 4);
        set_policy(target, SCHED_FIFO, 5);
        meet(&gate, 2, 2 * i + 1);
    }
    pthread_join(t, NULL);
}

static void *nicer(void *arg)
{
    int i;

    (void)arg;
    for (i = 0; i < rounds; i++) {
        meet(&gate, 2, 2 * i);
        spin(i % 64 * 4);
        if (setpriority(PRIO_PROCESS, target, 1 + i % 19)) wrong("a nice value's errno", errno, i);
        meet(&gate, 2, 2 * i + 1);
    }
    return NULL;
}
static void r_nice(void)
{
    pthread_t t = begin(), k;
    struct attr a;
    int i;

    pthread_create(&k, NULL, nicer, NULL);
    for (i = 0; i < rounds; i++) {
        target_runs = i >> 3 & 1;
        set_policy(target, SCHED_OTHER, 0);
        meet(&gate, 2, 2 * i);
        spin(i / 64 % 64 * 4);
        set_policy(target, SCHED_FIFO, 5);
        meet(&gate, 2, 2 * i + 1);
        get_attr(target, &a);
        if (a.policy != SCHED_FIFO || a.priority != 5) wrong("the policy beside a nice value", a.policy, a.priority);
        if (getpriority(PRIO_PROCESS, target) != 1 + i % 19) wrong("the nice value", getpriority(PRIO_PROCESS, target), 1 + i % 19);
        total++;
    }
    pthread_join(k, NULL);
    set_policy(target, SCHED_OTHER, 0);
    finish(t);
}

/* An owner of a futex, its waiter and who changes the waiter's policy. */
#define SETS 2
static struct set {
    volatile uint32_t futex __attribute__((aligned(64)));
    volatile long owner, waiter, done;
    struct gate gate;
    int number;
} sets[SETS];
static void *waiter(void *arg)
{
    struct set *s = arg;
    int i;

    s->waiter = gettid();
    for (i = 0; i < rounds; i++) {
        long rc;

        meet(&s->gate, 2, i);
        spin(i % 64 * 4);
        while ((rc = syscall(SYS_futex, &s->futex, LOCK_PI | PRIVATE, 0, NULL, NULL, 0)) < 0 &&
               (errno == EAGAIN || errno == EINTR)) {
        }
        if (rc < 0) wrong("the lock's errno", errno, i);
        if ((s->futex & 0x3fffffff) != (uint32_t)s->waiter) wrong("the futex's owner", s->futex & 0x3fffffff, s->waiter);
        syscall(SYS_futex, &s->futex, UNLOCK_PI | PRIVATE, 0, NULL, NULL, 0);
        s->done = i + 1;
    }
    return NULL;
}
static void *owner(void *arg)
{
    struct set *s = arg;
    pthread_t t;
    int i;

    s->owner = gettid();
    s->waiter = s->done = s->gate.in = 0;
    s->futex = 0;
    pthread_create(&t, NULL, waiter, s);
    while (!s->waiter) spin(10);
    for (i = 0; i < rounds; i++) {
        int prio = 10 + i % 30, turns;

        if (!__sync_bool_compare_and_swap(&s->futex, 0, (uint32_t)s->owner)) wrong("a futex not free", s->futex, i);
        meet(&s->gate, 2, i);
        spin(i / 64 % 64 * 4);
        set_policy(s->waiter, SCHED_FIFO, prio);
        while (!(s->futex & 0x80000000u) || stat_field(s->waiter, 3) != 'S') spin(20);
        if (stat_field(s->owner, 18) != -1 - prio) wrong("the owner's priority", stat_field(s->owner, 18), -1 - prio);
        for (turns = 0; turns < 3; turns++) {
            prio = 40 + (i + turns) % 30;
            set_policy(s->waiter, SCHED_RR, prio);
            if (stat_field(s->owner, 18) != -1 - prio) wrong("the owner's priority after", stat_field(s->owner, 18), -1 - prio);
        }
        set_policy(s->waiter, SCHED_OTHER, 0);
        if (stat_field(s->owner, 18) != 20) wrong("the owner's priority at last", stat_field(s->owner, 18), 20);
        syscall(SYS_futex, &s->futex, UNLOCK_PI | PRIVATE, 0, NULL, NULL, 0);
        while (s->done != i + 1) sched_yield();
        __sync_fetch_and_add(&total, 1);
    }
    pthread_join(t, NULL);
    return NULL;
}
static void r_inherit(void)
{
    pthread_t t[SETS];
    int i;

    for (i = 0; i < SETS; i++) pthread_create(&t[i], NULL, owner, &sets[i]);
    for (i = 0; i < SETS; i++) pthread_join(t[i], NULL);
}
static void r_alone(void) { owner(&sets[0]); }

static void set_mask(long tid, unsigned long mask, int i)
{
    if (syscall(SYS_sched_setaffinity, tid, sizeof(mask), &mask) < 0) wrong("a mask's errno", errno, i);
}
static volatile long seen_cpu, seen_turn;
static void *runner(void *arg)
{
    unsigned cpu;

    target = gettid();
    while (!stop) {
        syscall(SYS_getcpu, &cpu, NULL, NULL);
        seen_cpu = cpu;
        seen_turn++;
        spin(20);
    }
    return arg;
}
static void *masker(void *arg)
{
    int i;

    (void)arg;
    for (i = 0; i < rounds; i++) {
        meet(&gate, 2, 2 * i);
        spin(i % 64 * 4);
        set_mask(target, 2, i);
        meet(&gate, 2, 2 * i + 1);
    }
    return NULL;
}
static void r_affinity(void)
{
    pthread_t t, k;
    int i;

    stop = target = gate.in = 0;
    pthread_create(&t, NULL, runner, NULL);
    while (!target) spin(10);
    pthread_create(&k, NULL, masker, NULL);
    for (i = 0; i < rounds; i++) {
        unsigned long mask = 0;
        long turn;

        set_mask(target, 12, i);
        meet(&gate, 2, 2 * i);
        spin(i / 64 % 64 * 4);
        set_mask(target, 1, i);
        meet(&gate, 2, 2 * i + 1);
        syscall(SYS_sched_getaffinity, target, sizeof(mask), &mask);
        turn = seen_turn;
        while (seen_turn < turn + 2) sched_yield();
        if (mask != 1 && mask != 2) wrong("the mask that stays", mask, i);
        if (!(mask >> seen_cpu & 1)) wrong("a processor outside the mask", seen_cpu, mask);
        total++;
    }
    pthread_join(k, NULL);
    stop = 1;
    pthread_join(t, NULL);
}

/* Processes that come and go beside calls that walk them all. */
static void *forker(void *arg)
{
    int i;

    for (i = 0; i < rounds; i++) {
        pid_t p = fork();

        if (p == 0) _exit(0);
        if (p < 0) { wrong("a fork's errno", errno, i); break; }
        while (waitpid(p, NULL, 0) < 0 && errno == EINTR) {
        }
        __sync_fetch_and_add(&total, 1);
    }
    __sync_fetch_and_add(&stop, 1);
    return arg;
}
static void r_walk(void)
{
    pthread_t t[2];
    int i;

    stop = 0;
    for (i = 0; i < 2; i++) pthread_create(&t[i], NULL, forker, NULL);
    for (i = 0; stop < 2; i++) {
        int n = 1 + i % 3;

        if (setpriority(PRIO_USER, 0, n)) wrong("the nice of all", errno, i);
        errno = 0;
        if (getpriority(PRIO_USER, 0) > n || errno) wrong("the best of all", getpriority(PRIO_USER, 0), errno);
        if (syscall(SYS_ioprio_set, 3, 0, 2 << 13 | n) < 0) wrong("the I/O priority of all", errno, i);
        if (syscall(SYS_ioprio_get, 3, 0) < 0) wrong("the best I/O priority", errno, i);
        if (getpriority(PRIO_PGRP, 0) < -20 || (errno && errno != ESRCH)) wrong("the group's best", errno, i);
    }
    for (i = 0; i < 2; i++) pthread_join(t[i], NULL);
    setpriority(PRIO_USER, 0, 0);
}

int main(void)
{
    static const struct { const char *name; void (*run)(void); } all[] = {
        {"keep", r_keep}, {"attr", r_attr}, {"slack", r_slack}, {"nice", r_nice},
        {"alone", r_alone}, {"inherit", r_inherit}, {"affinity", r_affinity}, {"walk", r_walk}};
    char line[512] = "", only[32] = "", *p;
    long sum = 0;
    unsigned i;
    int fd;

    setvbuf(stdout, NULL, _IONBF, 0);
    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    fd = open("/proc/cmdline", O_RDONLY);
    if (fd >= 0) { read(fd, line, sizeof(line) - 1); close(fd); }
    if ((p = strstr(line, "rounds="))) rounds = atoi(p + 7);
    if ((p = strstr(line, "only="))) sscanf(p + 5, "%31s", only);
    set_policy(0, SCHED_OTHER, 0);
    for (i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        if (only[0] && strcmp(only, all[i].name)) continue;
        printf("begun %s\n", all[i].name);
        wrongs = total = 0;
        all[i].run();
        printf("schedrace: %s: %ld steps, %ld wrong\n", all[i].name, total, wrongs);
        sum += wrongs;
    }
    printf("schedrace: %ld wrong in all\n", sum);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
