/*
 * holds.c: the holds of the big lock that a hundred of each futex call with
 * priority inheritance begin, and a hundred ends of an owner, by the futex and
 * the exit rows of /sys/kernel/debug/bkl/calls.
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

#define TIMES 100

static volatile uint32_t *word; /* the lock and, second, a condition */
static char text[1 << 18];

static long fx(volatile uint32_t *w, int op, uint32_t val, const void *val2, volatile uint32_t *w2)
{
    long rc = syscall(SYS_futex, w, op, val, val2, w2, 0);

    return rc < 0 ? -errno : rc;
}

/** The holds of every entry whose line has `name`, or of all for NULL. */
static long holds(const char *name)
{
    int fd = open("/sys/kernel/debug/bkl/calls", O_RDONLY), n = 0, r;
    long sum = 0, a, b, h;
    char *p, *q, kind[24], number[24];

    while ((r = read(fd, text + n, sizeof(text) - 1 - n)) > 0) {
        n += r;
    }
    close(fd);
    text[n] = 0;
    for (p = text; (q = strchr(p, '\n')); p = q + 1) {
        *q = 0;
        if (sscanf(p, "%23s %23s %ld %ld %ld", kind, number, &a, &b, &h) == 5 &&
            (!name || strstr(p, name))) {
            sum += h;
        }
    }
    return sum;
}

static void lock_unlock(void)
{
    (void)fx(word, 6, 0, NULL, NULL);
    (void)fx(word, 7, 0, NULL, NULL);
}

static void late(void)
{
    long t[2] = {1, 0};

    (void)fx(word, 6, 0, t, NULL); /* another owns it, and the time is past */
}

static void owner_ends(void)
{
    pid_t pid = fork();

    if (pid == 0) {
        *word = getpid();
        if (fork() == 0) {
            (void)fx(word, 6, 0, NULL, NULL);
            _exit(0);
        }
        while (!(*word & 0x80000000u)) {
        }
        usleep(1000);
        _exit(0);
    }
    waitpid(pid, NULL, 0);
    usleep(1000);
    *word = 0;
}

static void priority(void)
{
    struct sched_param p = {0};

    (void)syscall(SYS_sched_setscheduler, 0, SCHED_OTHER, &p);
}

static void count(const char *what, void (*step)(void))
{
    long all = holds(NULL), futex = holds("futex");
    int i;

    for (i = 0; i < TIMES; i++) {
        step();
    }
    futex = holds("futex") - futex;
    all = holds(NULL) - all;
    printf("holds: %-34s %4ld in futex, %4ld in all\n", what, futex, all);
}

int main(void)
{
    pid_t pid, waiter;

    word = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    count("nothing", priority);
    count("a lock and an unlock", lock_unlock);
    pid = fork();
    if (pid == 0) {
        *word = getpid();
        pause();
    }
    while (!*word) {
    }
    count("a lock whose time is up", late);
    waiter = fork();
    if (waiter == 0) {
        (void)fx(word, 6, 0, NULL, NULL);
        pause();
    }
    usleep(20000);
    count("a priority while a state is there", priority);
    kill(waiter, 9);
    waitpid(waiter, NULL, 0);
    kill(pid, 9);
    waitpid(pid, NULL, 0);
    *word = 0;
    count("an owner's end with a waiter", owner_ends);
    return 0;
}
