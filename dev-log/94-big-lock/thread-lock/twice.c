/* twice: a parent leaves its wait by itself for one child's stop and is
 * preempted by a real-time thread, while the wake of another child's end has
 * found it blocked and waits for the run queues' lock (twice.py). As
 * process 1. */
#define _GNU_SOURCE
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define ROUNDS 8

static struct {
    volatile int stops;    /* the round in which the stopping child stops */
    volatile double at;    /* when */
} *shared;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void nap(int us)
{
    struct timespec t = {0, us * 1000};

    nanosleep(&t, NULL);
}

static void burn(double s)
{
    double at = now();

    while (now() - at < s) {
    }
}

static void onto(unsigned long mask)
{
    syscall(SYS_sched_setaffinity, 0, sizeof(mask), &mask);
}

/** On processor 1, above the parent: runs 20 ms from a millisecond after each
 * stop. */
static void above(void)
{
    struct sched_param fifo = {50};
    int seen = 0;

    onto(2);
    syscall(SYS_sched_setscheduler, 0, SCHED_FIFO, &fifo);
    for (;;) {
        nap(300);
        if (shared->stops > seen && now() > shared->at + 0.001) {
            seen = shared->stops;
            burn(0.02);
        }
    }
}

int main(void)
{
    pid_t high;
    int i;

    setvbuf(stdout, NULL, _IONBF, 0);
    shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    high = fork();
    if (high == 0) {
        above();
    }
    if (fork() == 0) {
        onto(2);
        onto(2 | 8); /* on processor 1, and free to go to 3 */
        prctl(PR_SET_NAME, "late", 0, 0, 0);
        for (i = 1; i <= ROUNDS; i++) {
            pid_t ends, halts;

            ends = fork();
            if (ends == 0) {
                onto(1);
                while (shared->stops != i) {
                }
                burn(0.001);
                _exit(0);
            }
            halts = fork();
            if (halts == 0) {
                onto(4);
                nap(50000);
                shared->at = now();
                shared->stops = i;
                kill(getpid(), SIGSTOP);
                _exit(0);
            }
            syscall(SYS_wait4, halts, NULL, WUNTRACED, NULL);
            burn(0.03);
            kill(halts, SIGKILL);
            while (syscall(SYS_wait4, halts, NULL, WNOHANG, NULL) == 0) {
                nap(1000);
            }
            while (syscall(SYS_wait4, ends, NULL, WNOHANG, NULL) == 0) {
                nap(1000);
            }
        }
        _exit(0);
    }
    wait(NULL);
    burn(0.2);
    printf("twice: %d rounds done\n", ROUNDS);
    kill(high, SIGKILL);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
