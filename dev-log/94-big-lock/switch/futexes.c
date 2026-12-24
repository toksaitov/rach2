/*
 * futexes.c: as process 1 of a guest, what a futex call, a wake and a switch
 * between threads cost on Rach2 and on Linux: cycles and instructions of the
 * kernel, and lines of memory that a processor had to fetch from beyond its
 * own second cache. An AMD processor from Zen 3 on, x86-64.
 *
 * The counts are the processor's own, of kernel mode alone, on the processors
 * a case uses: set and read by /dev/cpu/N/msr on Rach2, by perf_event_open on
 * Linux. `tsc` is the middle time of the one call the case is about.
 */

#define _GNU_SOURCE
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define CPUS 4
#define EVENTS 3 /* cycles, instructions, lines from beyond the own L2 */
#define SAMPLES 200000

static const unsigned int event[EVENTS] = {0x0076, 0x00c0, 0x5e43};
static int fd[CPUS][EVENTS], on_linux;
static int online; /* the processors, at most CPUS */
static uint32_t sample[SAMPLES];
static int samples;

struct perf_attr { /* the first fields of Linux's struct perf_event_attr */
    uint32_t type, size;
    uint64_t config, period, sample_type, read_format, flags;
    uint64_t rest[8];
};

static inline uint64_t tsc(void)
{
    uint32_t a, d;

    __asm__ volatile("lfence; rdtsc; lfence" : "=a"(a), "=d"(d));
    return (uint64_t)d << 32 | a;
}

static void die(const char *what)
{
    printf("futexes: failed: %s: %s\n", what, strerror(errno));
    fflush(stdout);
    reboot(RB_POWER_OFF);
}

static void counters_open(void)
{
    char name[32];
    int c, e;

    for (c = 0; c < online; c++) {
        for (e = 0; e < EVENTS; e++) {
            if (on_linux) {
                struct perf_attr a;

                memset(&a, 0, sizeof(a));
                a.type = 4; /* PERF_TYPE_RAW */
                a.size = 64;
                a.config = event[e];
                a.flags = 1u << 4; /* exclude_user */
                fd[c][e] = syscall(SYS_perf_event_open, &a, -1, c, -1, 0);
                if (fd[c][e] < 0) {
                    die("perf_event_open");
                }
                continue;
            }
            uint64_t zero = 0, set = 0x420000ull | event[e];
            unsigned int msr = 0xc0010204u + 2u * e; /* PERF_CTL2 and on */

            snprintf(name, sizeof(name), "/dev/cpu/%d/msr", c);
            fd[c][e] = open(name, O_RDWR);
            if (fd[c][e] < 0 || pwrite(fd[c][e], &zero, 8, msr) != 8 ||
                pwrite(fd[c][e], &zero, 8, msr + 1) != 8 || pwrite(fd[c][e], &set, 8, msr) != 8) {
                die(name);
            }
        }
    }
}

static uint64_t counter(int c, int e)
{
    uint64_t v = 0;

    if (on_linux) {
        (void)!read(fd[c][e], &v, 8);
    } else {
        (void)!pread(fd[c][e], &v, 8, 0xc0010205u + 2u * e);
    }
    return v;
}

static uint64_t before[CPUS][EVENTS];

static void count_begin(void)
{
    int c, e;

    samples = 0;
    for (c = 0; c < online; c++) {
        for (e = 0; e < EVENTS; e++) {
            before[c][e] = counter(c, e);
        }
    }
}

static int by_size(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;

    return x < y ? -1 : x > y;
}

/** Print the counts since `count_begin` for one of `n` rounds, on the first
 * `cpus` processors, and the middle and the tenth part of the samples. */
static void count_end(const char *name, long n, int cpus, double ns)
{
    uint64_t now[CPUS][EVENTS];
    double all[EVENTS] = {0, 0, 0};
    int c, e;

    for (c = 0; c < online; c++) {
        for (e = 0; e < EVENTS; e++) {
            now[c][e] = (counter(c, e) - before[c][e]) & 0xffffffffffffull;
        }
    }
    for (c = 0; c < cpus; c++) {
        for (e = 0; e < EVENTS; e++) {
            all[e] += now[c][e];
        }
    }
    qsort(sample, samples, sizeof(sample[0]), by_size);
    printf("F %-26s %8.0f ns %8.0f cycles %7.0f instr %6.1f lines  tsc %6u %6u\n", name, ns / n,
           all[0] / n, all[1] / n, all[2] / n, samples ? sample[samples / 10] : 0,
           samples ? sample[samples / 2] : 0);
    fflush(stdout);
}

static double now_ns(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e9 + t.tv_nsec;
}

static void stay_on(int cpu)
{
    cpu_set_t set;

    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (sched_setaffinity(0, sizeof(set), &set) != 0) {
        die("sched_setaffinity");
    }
}

static long futex(int *word, int op, int val, const struct timespec *t)
{
    return syscall(SYS_futex, word, op | 128, val, t, NULL, 0);
}

static void take_sample(uint64_t t)
{
    if (samples < SAMPLES) {
        sample[samples++] = t > UINT32_MAX ? UINT32_MAX : (uint32_t)t;
    }
}

/* One call that sleeps on nothing and wakes nobody. */
static void plain(const char *name, int kind, long n)
{
    static int word;
    double t;
    long i;

    stay_on(0);
    count_begin();
    t = now_ns();
    for (i = 0; i < n; i++) {
        if (kind == 0) {
            syscall(SYS_getppid);
        } else if (kind == 1) {
            futex(&word, FUTEX_WAKE, 1, NULL);
        } else {
            futex(&word, FUTEX_WAIT, 1, NULL);
        }
    }
    count_end(name, n, 1, now_ns() - t);
}

/* Two threads that take turns, by a futex word each or by sched_yield. */
struct pair {
    int word[2] __attribute__((aligned(64)));
    int cpu[2], yields, timed, cold;
    volatile int last;
    volatile long switches;
    long rounds;
    pthread_barrier_t *start;
} __attribute__((aligned(64)));

struct side {
    struct pair *p;
    int me;
};

#define WALK (3u << 20) /* past the second cache of an AMD Zen 4, 1 MiB */
static char walked[2 * CPUS][WALK];

/** Put other memory in the first two caches of this processor, as a program
 * does between its calls, so that the kernel's lines come from beyond them. */
static void go_cold(char *at)
{
    unsigned int i;

    for (i = 0; i < WALK; i += 64) {
        ((volatile char *)at)[i]++;
    }
}

static void *take_turns(void *arg)
{
    struct side *s = arg;
    struct pair *p = s->p;
    struct timespec t = {10, 0};
    long i;

    stay_on(p->cpu[s->me]);
    pthread_barrier_wait(p->start);
    for (i = 0; i < p->rounds; i++) {
        if (p->yields) {
            /* A round is two switches, counted by who ran last. */
            while (p->last == s->me && p->switches < 2 * p->rounds) {
                sched_yield();
            }
            p->last = s->me;
            if (++p->switches >= 2 * p->rounds) {
                break;
            }
            continue;
        }
        if (p->cold) {
            go_cold(walked[2 * p->cpu[0] % CPUS + s->me]);
        }
        if (s->me == 0) {
            __atomic_store_n(&p->word[1], 1, __ATOMIC_SEQ_CST);
            futex(&p->word[1], FUTEX_WAKE, 1, NULL);
        }
        while (!__atomic_exchange_n(&p->word[s->me], 0, __ATOMIC_SEQ_CST)) {
            futex(&p->word[s->me], FUTEX_WAIT, 0, p->timed ? &t : NULL);
        }
        if (s->me == 1) {
            __atomic_store_n(&p->word[0], 1, __ATOMIC_SEQ_CST);
            futex(&p->word[0], FUTEX_WAKE, 1, NULL);
        }
    }
    pthread_barrier_wait(p->start);
    return NULL;
}

static int cold;

static void pairs(const char *name, int n, int two_cpus, int yields, int timed, long rounds)
{
    static struct pair p[CPUS];
    struct side s[CPUS][2];
    pthread_t t[CPUS][2];
    pthread_barrier_t start;
    double at;
    int i, k;

    stay_on((int)sysconf(_SC_NPROCESSORS_ONLN) - 1);
    pthread_barrier_init(&start, NULL, 2 * n + 1);
    for (i = 0; i < n; i++) {
        memset(&p[i], 0, sizeof(p[i]));
        p[i].cpu[0] = two_cpus ? 2 * i : i;
        p[i].cpu[1] = two_cpus ? 2 * i + 1 : i;
        p[i].yields = yields;
        p[i].timed = timed;
        p[i].cold = cold;
        p[i].rounds = rounds;
        p[i].start = &start;
        for (k = 0; k < 2; k++) {
            s[i][k].p = &p[i];
            s[i][k].me = k;
            pthread_create(&t[i][k], NULL, take_turns, &s[i][k]);
        }
    }
    usleep(5000);
    count_begin();
    at = now_ns();
    pthread_barrier_wait(&start);
    pthread_barrier_wait(&start);
    at = now_ns() - at;
    /* Each pair's round, on all the processors the pairs used. */
    count_end(name, rounds * n, two_cpus ? 2 * n : n, at * n);
    for (i = 0; i < n; i++) {
        pthread_join(t[i][0], NULL);
        pthread_join(t[i][1], NULL);
    }
}

/* Sleepers on one word that a thread on another processor wakes together. */
static int gen __attribute__((aligned(64)));
static int asleep __attribute__((aligned(64)));
static int arrived __attribute__((aligned(64)));
static int stop_all, idle_go;

static void *sleeper(void *arg)
{
    int seen = 0;

    stay_on((int)(long)arg);
    for (;;) {
        __atomic_add_fetch(&asleep, 1, __ATOMIC_SEQ_CST);
        while (__atomic_load_n(&gen, __ATOMIC_SEQ_CST) == seen) {
            futex(&gen, FUTEX_WAIT, seen, NULL);
        }
        seen++;
        if (stop_all) {
            return NULL;
        }
        __atomic_add_fetch(&arrived, 1, __ATOMIC_SEQ_CST);
    }
}

/* Keep a processor from its idle task, below every other thread. */
static void *spinner(void *arg)
{
    struct sched_param none = {0};

    stay_on((int)(long)arg);
    sched_setscheduler(0, SCHED_IDLE, &none);
    while (!__atomic_load_n(&idle_go, __ATOMIC_RELAXED)) {
        __asm__ volatile("pause");
    }
    return NULL;
}

static void many(const char *name, int n, int busy, long rounds)
{
    pthread_t t[32], sp[CPUS];
    uint64_t a, b, c, call = 0, all = 0;
    double at;
    long i;
    int k;

    gen = asleep = arrived = stop_all = idle_go = 0;
    for (k = 1; busy && k < CPUS; k++) {
        pthread_create(&sp[k], NULL, spinner, (void *)(long)k);
    }
    for (k = 0; k < n; k++) {
        pthread_create(&t[k], NULL, sleeper, (void *)(long)(1 + k % (CPUS - 1)));
    }
    stay_on(0);
    count_begin();
    at = now_ns();
    for (i = 0; i <= rounds; i++) {
        while (__atomic_load_n(&asleep, __ATOMIC_SEQ_CST) != n) {
            __asm__ volatile("pause");
        }
        for (a = tsc(); tsc() - a < 60000;) {
            __asm__ volatile("pause");
        }
        asleep = arrived = 0;
        stop_all = i == rounds;
        __atomic_add_fetch(&gen, 1, __ATOMIC_SEQ_CST);
        a = tsc();
        k = futex(&gen, FUTEX_WAKE, INT_MAX, NULL);
        b = tsc();
        if (i == rounds) {
            break;
        }
        while (__atomic_load_n(&arrived, __ATOMIC_SEQ_CST) != n) {
            __asm__ volatile("pause");
        }
        c = tsc();
        if (k == n) {
            take_sample(b - a);
            call += b - a;
            all += c - a;
        }
    }
    at = now_ns() - at;
    k = samples ? samples : 1;
    count_end(name, rounds, 1, at);
    printf("F %-26s the call %.0f, until the last has run %.0f tsc, %d of %ld rounds\n", "", (double)call / k,
           (double)all / k, samples, rounds);
    idle_go = 1;
    for (k = 0; k < n; k++) {
        pthread_join(t[k], NULL);
    }
    for (k = 1; busy && k < CPUS; k++) {
        pthread_join(sp[k], NULL);
    }
}

/** The number after `name` on the kernel's command line, 0 without it. */
static long word(const char *name)
{
    static char line[1024];
    int f = open("/proc/cmdline", O_RDONLY);
    long n = f < 0 ? 0 : read(f, line, sizeof(line) - 1);
    char *at;

    close(f);
    line[n > 0 ? n : 0] = 0;
    at = strstr(line, name);
    return at ? atol(at + strlen(name)) : 0;
}

/** Move this process `n` control groups below the root, as a desktop's
 * programs run some five below it. */
static void deep(int n)
{
    char path[256] = "/tmp/cg";
    int fd, i;

    if (n == 0) {
        return;
    }
    mkdir(path, 0755);
    if (mount("cgroup2", path, "cgroup2", 0, NULL) != 0) {
        printf("F no control groups: %s\n", strerror(errno));
        return;
    }
    for (i = 0; i < n; i++) {
        strcat(path, "/g");
        mkdir(path, 0755);
    }
    strcat(path, "/cgroup.procs");
    fd = open(path, O_WRONLY);
    printf("F %d groups down: %s\n", n, fd >= 0 && write(fd, "1", 1) == 1 ? "yes" : strerror(errno));
    close(fd);
}

int main(void)
{
    struct utsname u;
    int turn, turns;

    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    mount("proc", "/proc", "proc", 0, NULL);
    deep((int)word("fx.depth="));
    uname(&u);
    on_linux = getenv("rach2") == NULL && strstr(u.release, "rach2") == NULL && access("/dev/cpu/0/msr", F_OK) != 0;
    printf("futexes: %s %s %s\n", u.sysname, u.release, on_linux ? "perf" : "msr");
    fflush(stdout);
    if (word("fx.trace=") != 0) {
        /* For trace.py: one pair for a while, without the counters. */
        for (turn = 0; turn < EVENTS * CPUS; turn++) {
            fd[turn / EVENTS][turn % EVENTS] = -1;
        }
        turn = (int)word("fx.trace=");
        printf("futexes: trace\n");
        fflush(stdout);
        pairs("traced", word("fx.pairs=") != 0 ? (int)word("fx.pairs=") : 1, turn == 3, turn == 2, turn == 4, 100000000);
    }
    online = (int)sysconf(_SC_NPROCESSORS_ONLN);
    online = online > CPUS ? CPUS : online;
    counters_open();
    turns = word("fx.turns=") != 0 ? (int)word("fx.turns=") : 2;
    for (turn = 0; turn < turns; turn++) {
        plain("getppid", 0, 200000);
        plain("wake, nobody waits", 1, 200000);
        plain("wait, the word differs", 2, online < CPUS ? 20000 : 200000);
        if (online < CPUS) {
            pairs("yield to the other", 1, 0, 1, 0, 20000);
            pairs("pair, one processor", 1, 0, 0, 0, 10000);
            pairs("pair, one, with timeout", 1, 0, 0, 1, 10000);
            continue;
        }
        pairs("yield to the other", 1, 0, 1, 0, 100000);
        pairs("pair, one processor", 1, 0, 0, 0, 60000);
        pairs("pair, one, with timeout", 1, 0, 0, 1, 60000);
        pairs("2 pairs, one each", 2, 0, 0, 0, 60000);
        pairs("4 pairs, one each", 4, 0, 0, 0, 60000);
        pairs("pair, two processors", 1, 1, 0, 0, 30000);
        cold = 1;
        pairs("cold pair, one processor", 1, 0, 0, 0, 1500);
        pairs("cold pair, two processors", 1, 1, 0, 0, 1500);
        pairs("cold 4 pairs, one each", 4, 0, 0, 0, 1000);
        cold = 0;
        many("wake 1, its cpu idle", 1, 0, 1000);
        many("wake 1, its cpu busy", 1, 1, 300);
        many("wake 15 on 3, busy", 15, 1, 300);
    }
    printf("futexes: done\n");
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
