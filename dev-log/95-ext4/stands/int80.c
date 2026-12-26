/* int80.c: process 1 of a small guest, which makes system calls by
 * `int $0x80` on four processors and prints how long they stood. With -DFAST
 * the calls go by the C library's fast instruction, for comparison. */
#define _GNU_SOURCE
#include <sched.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define PROCS     4
#define SECONDS   12
#define LONG_TIME 0.05 /* s; a longer time for twenty calls is a stand */

struct count {
    volatile unsigned long calls;
    volatile unsigned stands;
    volatile double stood, longest; /* s; the longest since the last line */
};

/** Seconds of the monotonic clock. */
static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/** One getppid. */
static void call(void)
{
#ifdef FAST
    syscall(SYS_getppid);
#else
    long r;

    __asm__ volatile("int $0x80" : "=a"(r) : "a"(64) : "memory");
#endif
}

/** Make calls on processor `cpu` for ever, timing each twenty. */
static void caller(struct count *c, int cpu)
{
    cpu_set_t set;
    double last, t;
    int i;

    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    sched_setaffinity(0, sizeof(set), &set);
    for (last = now();; last = t) {
        for (i = 0; i < 20; i++) {
            call();
        }
        t = now();
        c->calls += 20;
        c->longest = t - last > c->longest ? t - last : c->longest;
        if (t - last > LONG_TIME) {
            c->stands++;
            c->stood += t - last;
        }
    }
}

/** Start the callers, print a line a second and power the guest off. */
int main(void)
{
    struct count *c = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    int i, s;

    setvbuf(stdout, NULL, _IOLBF, 0);
    for (i = 0; i < PROCS; i++) {
        if (fork() == 0) {
            caller(&c[i], i);
        }
    }
    for (s = 1; s <= SECONDS; s++) {
        sleep(1);
        printf("int80: %d", s);
        for (i = 0; i < PROCS; i++) {
            printf(" | %lu calls, longest %.0f ms, stood %u times, %.1f s", c[i].calls,
                   c[i].longest * 1e3, c[i].stands, c[i].stood);
            c[i].longest = 0;
        }
        puts("");
    }
    puts("int80: end");
    reboot(RB_POWER_OFF);
    for (;;) {
        pause();
    }
}
