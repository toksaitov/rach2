/*
 * cycles.c: count what the processors do in the programs' own code and in the
 * kernel, until stdin closes: instructions, cycles, walks of the page tables,
 * misses of the caches and flushes of the translations.
 *
 * Usage: cycles
 *
 * The events are those of Intel's Haswell, the LENOVO's i3-4030U, by the names
 * of Intel's manual, volume 3, chapter 19. A processor has four counters for
 * sixteen events, so four sets of four take turns, and each event is counted a
 * quarter of the time. Instructions and the reference cycles have counters of
 * their own. Ten times a second the program prints `at SECONDS PROCESSORS`, the
 * monotonic clock, and then for each event `NAME COUNT SECONDS`, the count so
 * far over all processors and the processor seconds it was counted for; start.py
 * scales the one by the other. A name ends in `.own` for user mode and in
 * `.kernel` for the kernel.
 *
 * On Rach2 the counters are set through /dev/cpu/N/msr, beside fixed counter 1,
 * which the lockup detector has; on Linux through perf_event_open.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define CPUS  64
#define SETS  4
#define WIDTH 4 /* the counters of a processor with two threads a core */
#define OWN   0
#define KERN  1

/* The registers of the counters, volume 4 of Intel's manual. */
#define PMC0         0x0C1
#define PERFEVTSEL0  0x186
#define FIXED_CTR0   0x309 /* instructions; 0x30B, the third, reference cycles */
#define FIXED_CTRL   0x38D
#define GLOBAL_CTRL  0x38F
#ifndef CPU_MSR
#define CPU_MSR "/dev/cpu/%d/msr"
#endif
#define FIXED_OWN    0x202ull       /* the first and the third in user mode */
#define FIXED_OURS   0xF0Full       /* their fields */
#define GLOBAL_OURS  0x50000000Full /* the four counters and those two */
#define COUNT_MASK   ((1ull << 48) - 1)
#define SELECT(e)    ((e)->code | ((e)->mode == OWN ? 1ull << 16 : 1ull << 17) | 1ull << 22)

static const struct event {
    const char *name;
    unsigned code; /* the unit mask << 8 | the event's number */
    int mode;
} events[SETS][WIDTH] = {{{"cycles.own", 0x003C, OWN},
                          {"load-walk.own", 0x1008, OWN},
                          {"store-walk.own", 0x1049, OWN},
                          {"code-walk.own", 0x1085, OWN}},
                         {{"l2-miss.own", 0x3F24, OWN},
                          {"llc-miss.own", 0x412E, OWN},
                          {"alone.own", 0x023C, OWN}, /* 100 MHz, the core's other thread halted */
                          {"code-miss.own", 0x0280, OWN}},
                         {{"cycles.kernel", 0x003C, KERN},
                          {"load-walk.kernel", 0x1008, KERN},
                          {"code-walk.kernel", 0x1085, KERN},
                          {"flushes.kernel", 0x20BD, KERN}},
                         {{"instructions.kernel", 0x00C0, KERN},
                          {"store-walk.kernel", 0x1049, KERN},
                          {"l2-miss.kernel", 0x3F24, KERN},
                          {"llc-miss.kernel", 0x412E, KERN}}},
  fixed[2] = {{"instructions.own", 0x00C0, OWN}, {"reference.own", 0x0300, OWN}};

static double counted[SETS][WIDTH][2], always[2][2]; /* the count and its seconds */
static int cpus;

/** The monotonic clock in seconds. */
static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/** Print the counts so far. */
static void print(void)
{
    int s, i;

    printf("at %.3f %d\n", now(), cpus);
    for (i = 0; i < 2; i++) {
        printf("%s %.0f %.4f\n", fixed[i].name, always[i][0], always[i][1]);
    }
    for (s = 0; s < SETS; s++) {
        for (i = 0; i < WIDTH; i++) {
            printf("%s %.0f %.4f\n", events[s][i].name, counted[s][i][0], counted[s][i][1]);
        }
    }
}

/** Whether stdin closed within `ms`. */
static int closed(int ms)
{
    struct pollfd in = {0, POLLIN, 0};

    return poll(&in, 1, ms) != 0;
}

/** Read register `r` through `fd`, or leave. */
static uint64_t get(int fd, unsigned r)
{
    uint64_t v;

    if (pread(fd, &v, 8, r) != 8) {
        fprintf(stderr, "cycles: register 0x%x: %s\n", r, strerror(errno));
        exit(1);
    }
    return v;
}

/** Write `v` to register `r` through `fd`, or leave. */
static void put(int fd, unsigned r, uint64_t v)
{
    if (pwrite(fd, &v, 8, r) != 8) {
        fprintf(stderr, "cycles: register 0x%x: %s\n", r, strerror(errno));
        exit(1);
    }
}

/** Count through the registers, a set of events for 25 ms at a time. */
static int registers(void)
{
    static int fd[CPUS];
    static uint64_t was[CPUS][2], control[CPUS], global[CPUS];
    double since[CPUS], t;
    int c, i, turn = 0, s = 0, end = 0;
    char path[32];

    for (c = 0; c < CPUS; c++) {
        snprintf(path, sizeof(path), CPU_MSR, c);
        if ((fd[cpus] = open(path, O_RDWR | O_CLOEXEC)) >= 0) {
            cpus++;
        }
    }
    if (cpus == 0) {
        perror("cycles: /dev/cpu/0/msr");
        return 1;
    }
    for (c = 0; c < cpus; c++) {
        control[c] = get(fd[c], FIXED_CTRL);
        global[c] = get(fd[c], GLOBAL_CTRL);
        for (i = 0; i < WIDTH; i++) {
            put(fd[c], PERFEVTSEL0 + i, 0);
            put(fd[c], PMC0 + i, 0);
            put(fd[c], PERFEVTSEL0 + i, SELECT(&events[0][i]));
        }
        put(fd[c], FIXED_CTRL, (control[c] & ~FIXED_OURS) | FIXED_OWN);
        put(fd[c], GLOBAL_CTRL, global[c] | GLOBAL_OURS);
        for (i = 0; i < 2; i++) {
            was[c][i] = get(fd[c], FIXED_CTR0 + 2 * i);
        }
        since[c] = now();
    }
    while (!end) {
        end = closed(25);
        for (c = 0; c < cpus; c++) {
            for (i = 0; i < WIDTH; i++) {
                put(fd[c], PERFEVTSEL0 + i, 0);
            }
            t = now() - since[c];
            for (i = 0; i < WIDTH; i++) {
                counted[s][i][0] += (double)get(fd[c], PMC0 + i);
                counted[s][i][1] += t;
                put(fd[c], PMC0 + i, 0);
            }
            for (i = 0; i < 2; i++) {
                uint64_t v = get(fd[c], FIXED_CTR0 + 2 * i);

                always[i][0] += (double)((v - was[c][i]) & COUNT_MASK);
                always[i][1] += t;
                was[c][i] = v;
            }
            since[c] = now();
            for (i = 0; i < WIDTH && !end; i++) {
                put(fd[c], PERFEVTSEL0 + i, SELECT(&events[(s + 1) % SETS][i]));
            }
        }
        s = (s + 1) % SETS;
        if (++turn % 4 == 0 || end) {
            print();
        }
    }
    for (c = 0; c < cpus; c++) {
        put(fd[c], GLOBAL_CTRL, global[c]);
        put(fd[c], FIXED_CTRL, control[c]);
    }
    return 0;
}

#ifdef __has_include
#if __has_include(<linux/perf_event.h>)
#include <linux/perf_event.h>
#define PERF 1
#endif
#endif
#ifdef PERF
/** Open `e` on processor `cpu`, in the group of `leader` or its own (-1). */
static int perf_open(const struct event *e, int cpu, int leader)
{
    struct perf_event_attr a;
    int fd;

    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.type = e == &fixed[1] ? PERF_TYPE_HARDWARE : PERF_TYPE_RAW;
    a.config = e == &fixed[1] ? PERF_COUNT_HW_REF_CPU_CYCLES : e->code;
    a.exclude_kernel = e->mode == OWN;
    a.exclude_user = e->mode == KERN;
    a.exclude_hv = 1;
    a.pinned = e == &fixed[0] || e == &fixed[1];
    a.read_format = PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;
    fd = (int)syscall(SYS_perf_event_open, &a, -1, cpu, leader, PERF_FLAG_FD_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "cycles: %s on processor %d: %s\n", e->name, cpu, strerror(errno));
        exit(1);
    }
    return fd;
}

/** Add what the event of `fd` has counted to `to`. */
static void perf_add(int fd, double to[2])
{
    uint64_t v[3];

    if (read(fd, v, sizeof(v)) == (ssize_t)sizeof(v)) {
        to[0] += (double)v[0];
        to[1] += (double)v[2] / 1e9;
    }
}

/** Count through Linux's perf events, whose sets the kernel turns. */
static int perf(void)
{
    static int one[CPUS][2], set[CPUS][SETS][WIDTH];
    int c, i, s, end;

    cpus = (int)sysconf(_SC_NPROCESSORS_ONLN);
    for (c = 0; c < cpus && c < CPUS; c++) {
        for (i = 0; i < 2; i++) {
            one[c][i] = perf_open(&fixed[i], c, -1);
        }
        for (s = 0; s < SETS; s++) {
            for (i = 0; i < WIDTH; i++) {
                set[c][s][i] = perf_open(&events[s][i], c, i ? set[c][s][0] : -1);
            }
        }
    }
    do {
        end = closed(100);
        memset(counted, 0, sizeof(counted));
        memset(always, 0, sizeof(always));
        for (c = 0; c < cpus && c < CPUS; c++) {
            for (i = 0; i < 2; i++) {
                perf_add(one[c][i], always[i]);
            }
            for (s = 0; s < SETS; s++) {
                for (i = 0; i < WIDTH; i++) {
                    perf_add(set[c][s][i], counted[s][i]);
                }
            }
        }
        print();
    } while (!end);
    return 0;
}
#endif

int main(void)
{
#ifdef PERF
    if (access("/sys/kernel/debug/bkl", F_OK) != 0 &&
        access("/sys/kernel/debug/profile", F_OK) != 0) {
        return perf();
    }
#endif
    return registers();
}
