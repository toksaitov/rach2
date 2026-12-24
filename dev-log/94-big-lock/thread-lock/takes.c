/* takes: how often one call of a kind takes the run queues' lock, by the count
 * that count.py puts in /proc/stat's scheduler_steps. As process 1. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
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
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define N 2000
#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define FUTEX_PRIVATE_FLAG 128

static unsigned long taken(void)
{
    static char text[16384];
    int fd = open("/proc/stat", O_RDONLY), n = 0, r;
    char *at;

    while ((r = read(fd, text + n, sizeof(text) - 1 - n)) > 0) {
        n += r;
    }
    close(fd);
    text[n] = 0;
    at = strstr(text, "scheduler_steps ");
    return at ? strtoul(at + 16, NULL, 10) : 0;
}

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static double rest; /* the takes of a second in which nothing runs */

static void show(const char *name, unsigned long from, double begun)
{
    double s = now() - begun, all = taken() - from;

    printf("%-52s %5.2f\n", name, (all - rest * s) / N);
}

static void onto(int cpu)
{
    cpu_set_t set;

    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    sched_setaffinity(0, sizeof(set), &set);
}

static int to[2], back[2];
static volatile uint32_t word, turn;
static volatile int go;

/** Answers each byte with one, on processor 2. */
static void *answers(void *arg)
{
    char c;

    onto(2);
    while (read(to[0], &c, 1) == 1) {
        if (arg) {
            usleep(50);
        }
        write(back[1], &c, 1);
    }
    return NULL;
}

/** Wakes the futex each time its waiter has gone to sleep on it. */
static void *futex_waker(void *arg)
{
    int i;

    onto(2);
    for (i = 0; i < N; i++) {
        while (turn != (uint32_t)i + 1) {
        }
        usleep(60);
        word = i + 1;
        syscall(SYS_futex, &word, FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1, NULL, NULL, 0);
    }
    return NULL;
}

static void nothing(int s)
{
    (void)s;
}

static volatile int spin_tid;

/** Runs in user mode until `go` is 2. */
static void *spins(void *arg)
{
    onto(2);
    spin_tid = syscall(SYS_gettid);
    while (go != 2) {
    }
    return NULL;
}

int main(void)
{
    struct timespec t = {0, 50000}, longer = {5, 0};
    struct sigaction sa;
    struct pollfd p[2];
    unsigned long from;
    double begun;
    pthread_t th;
    char c = 0;
    int i;

    setvbuf(stdout, NULL, _IONBF, 0);
    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    pipe(to);
    pipe(back);
    onto(1);
    sleep(1);
    from = taken();
    begun = now();
    sleep(1);
    rest = (taken() - from) / (now() - begun);
    printf("a second of nothing %.0f\n", rest);

    from = taken();
    begun = now();
    for (i = 0; i < N; i++) {
        nanosleep(&t, NULL);
    }
    show("nanosleep of 50 us", from, begun);

    p[0].fd = p[1].fd = back[0];
    p[0].events = p[1].events = POLLIN;
    from = taken();
    begun = now();
    for (i = 0; i < N; i++) {
        t.tv_nsec = 50000;
        ppoll(p, 1, &t, NULL);
    }
    show("ppoll that ends at 50 us", from, begun);

    word = 0;
    from = taken();
    begun = now();
    for (i = 0; i < N; i++) {
        t.tv_nsec = 50000;
        syscall(SYS_futex, &word, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, 0, &t, NULL, 0);
    }
    show("futex wait that ends at 50 us", from, begun);

    pthread_create(&th, NULL, futex_waker, NULL);
    from = taken();
    begun = now();
    for (i = 0; i < N; i++) {
        turn = i + 1;
        while (word == (uint32_t)i) {
            syscall(SYS_futex, &word, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, i, &longer, NULL, 0);
        }
    }
    show("futex wait with a timeout, woken; waker's sleep too", from, begun);
    pthread_join(th, NULL);

    pthread_create(&th, NULL, answers, (void *)1);
    for (i = 1; i <= 2; i++) {
        int k;

        from = taken();
        begun = now();
        for (k = 0; k < N; k++) {
            write(to[1], &c, 1);
            poll(p, i, 5000);
            read(back[0], &c, 1);
        }
        show(i == 1 ? "byte there and back, poll of one record" : "the same, poll of the pipe twice",
             from, begun);
    }

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = nothing;
    sigaction(SIGUSR1, &sa, NULL);
    pthread_create(&th, NULL, spins, NULL);
    while (!spin_tid) {
    }
    onto(3);
    usleep(1000);
    from = taken();
    begun = now();
    for (i = 0; i < N; i++) {
        double at = now();

        syscall(SYS_tgkill, getpid(), spin_tid, SIGUSR1);
        while (now() - at < 20e-6) {
        }
    }
    show("signal to a thread that runs", from, begun);
    go = 2;
    printf("takes: done\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
