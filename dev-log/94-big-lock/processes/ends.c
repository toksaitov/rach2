/*
 * ends.c: four races with the end of a process, each forced twenty times. As
 * process 1 of a guest whose kernel has the holds of ends-hold.py: one side
 * stands for 3 ms at the place in question, and the other acts meanwhile. It
 * says how many processes nobody could reap; the kernel says "race" when a
 * side stands on memory that was freed.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "abi.h"

#define ROUNDS 20

struct board {
    volatile int ready;
    volatile int pid;
    volatile int stop;
    volatile int turns;
};

static struct board *b;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

static void spin(double us)
{
    double end = now() + us;

    while (now() < end) {
    }
}

static void nap(long us)
{
    struct timespec t;

    t.tv_sec = 0;
    t.tv_nsec = us * 1000;
    nanosleep(&t, NULL);
}

/* Reap what can be reaped, and say whether `pid` is there after 0.2 s. */
static int left(int pid)
{
    int i, st;

    for (i = 0; i < 100; i++) {
        while (waitpid(-1, &st, WNOHANG) > 0) {
        }
        if (kill(pid, 0) != 0) {
            return 0;
        }
        nap(2000);
    }
    return 1;
}

static void until(volatile int *word)
{
    double end = now() + 1e6;

    while (!*word && now() < end) {
    }
}

/* A child made with CLONE_PARENT while the caller's parent ends. */
static int parent_round(double delay)
{
    memset(b, 0, sizeof(*b));
    if (fork() == 0) {
        if (fork() == 0) {
            until(&b->ready);
            spin(delay);
            if (syscall(SYS_clone, CLONE_PARENT | SIGCHLD, 0, 0, 0, 0) == 0) {
                b->pid = (int)syscall(SYS_getpid);
            }
            _exit(0);
        }
        spin(1000);
        b->ready = 1;
        _exit(0);
    }
    until(&b->pid);
    return left(b->pid);
}

/* PTRACE_TRACEME while the parent ends, and an end with no stop. */
static int traceme_round(double delay)
{
    memset(b, 0, sizeof(*b));
    if (fork() == 0) {
        if (fork() == 0) {
            b->pid = getpid();
            until(&b->ready);
            spin(delay);
            ptrace(PTRACE_TRACEME, 0, 0, 0);
            _exit(7);
        }
        until(&b->pid);
        b->ready = 1;
        _exit(0);
    }
    until(&b->pid);
    nap(8000);
    return left(b->pid);
}

/* The last thread's end beside a SIGCONT for it, which discards the waiting
 * SIGTSTP of its deleted timer. */
static int timer_round(double delay)
{
    int pid;

    memset(b, 0, sizeof(*b));
    pid = fork();
    if (pid == 0) {
        struct itimerspec soon = {{0, 0}, {0, 1000}};
        struct sigevent ev;
        sigset_t set;
        timer_t id;

        sigemptyset(&set);
        sigaddset(&set, SIGTSTP);
        sigprocmask(SIG_BLOCK, &set, NULL);
        kill(getpid(), SIGTSTP);
        memset(&ev, 0, sizeof(ev));
        ev.sigev_notify = SIGEV_SIGNAL;
        ev.sigev_signo = SIGTSTP;
        if (timer_create(CLOCK_MONOTONIC, &ev, &id) != 0 || timer_settime(id, 0, &soon, NULL)) {
            printf("ends: no timer: %s\n", strerror(errno));
        }
        spin(2000);
        timer_delete(id);
        b->ready = 1;
        syscall(SYS_exit, 0);
    }
    until(&b->ready);
    spin(delay);
    syscall(SYS_tkill, pid, SIGCONT);
    return left(pid);
}

static uint32_t *word(char *q, uint32_t at)
{
    return (uint32_t *)(void *)(q + at);
}

/* A program that has a timeout waiting half of the time. */
static void ring_user(void)
{
    struct uring_params p;
    struct uring_sqe *sqes, *e;
    struct timespec far = {100, 0};
    int64_t ts[2] = {100, 0};
    uint64_t tag = 0;
    uint32_t tail;
    char *q;
    int fd, i;

    (void)far;
    memset(&p, 0, sizeof(p));
    fd = (int)syscall(425, 8, &p);
    if (fd < 0) {
        printf("ends: no ring: %s\n", strerror(errno));
        _exit(1);
    }
    q = mmap(NULL, p.cq.payload + p.cq_entries * sizeof(struct uring_cqe), PROT_READ | PROT_WRITE,
             MAP_SHARED, fd, (off_t)URING_OFF_SQ_RING);
    sqes = mmap(NULL, p.sq_entries * sizeof(*sqes), PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                (off_t)URING_OFF_SQES);
    if (q == MAP_FAILED || sqes == MAP_FAILED) {
        printf("ends: no map of the ring: %s\n", strerror(errno));
        _exit(1);
    }
    while (!b->stop) {
        tag++;
        for (i = 0; i < 2; i++) {
            tail = *word(q, p.sq.tail);
            e = &sqes[tail & *word(q, p.sq.mask)];
            memset(e, 0, sizeof(*e));
            if (i == 0) {
                e->opcode = URING_OP_TIMEOUT;
                e->fd = -1;
                e->addr = (uint64_t)(uintptr_t)ts;
                e->len = 1;
                e->user_data = tag;
            } else {
                e->opcode = URING_OP_ASYNC_CANCEL;
                e->fd = -1;
                e->addr = tag;
                e->user_data = 1u << 30;
            }
            word(q, p.sq.extra)[tail & *word(q, p.sq.mask)] = tail & *word(q, p.sq.mask);
            __atomic_store_n(word(q, p.sq.tail), tail + 1, __ATOMIC_RELEASE);
            if (syscall(426, fd, 1, 0, 0, NULL, 0) != 1) {
                printf("ends: no request: %s\n", strerror(errno));
                _exit(1);
            }
            if (tag <= 2) {
                struct uring_cqe *c = (struct uring_cqe *)(void *)(q + p.cq.payload);
                uint32_t h = *word(q, p.cq.head);

                for (; h != *word(q, p.cq.tail); h++) {
                    printf("ends: request %d: tag %llu gives %d\n", i,
                           (unsigned long long)c[h & *word(q, p.cq.mask)].user_data,
                           c[h & *word(q, p.cq.mask)].res);
                }
            }
            __atomic_store_n(word(q, p.cq.head), *word(q, p.cq.tail), __ATOMIC_RELEASE);
            spin(i == 0 ? 1000 : 5000);
        }
        b->turns++;
    }
    _exit(0);
}

static int ring_rounds(void)
{
    int user, i, n = 0;

    memset(b, 0, sizeof(*b));
    user = fork();
    if (user == 0) {
        ring_user();
    }
    until(&b->turns);
    for (i = 0; i < 4 * ROUNDS; i++) {
        int pid;

        spin(i * 370 % 6000);
        pid = fork();
        if (pid == 0) {
            _exit(0);
        }
        n += left(pid);
    }
    b->stop = 1;
    n += left(user);
    printf("ends: ring: %d turns of a timeout beside %d ends, %d processes left\n", b->turns,
           4 * ROUNDS, n);
    return n;
}

static void rounds(const char *name, int (*one)(double delay))
{
    int i, n = 0;

    for (i = 0; i < ROUNDS; i++) {
        n += one(200.0 + 40.0 * i);
    }
    printf("ends: %s: %d rounds, %d processes left\n", name, ROUNDS, n);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    b = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    rounds("parent", parent_round);
    rounds("traceme", traceme_round);
    ring_rounds();
    rounds("timer", timer_round);
    printf("ends: done\n");
    nap(200000);
    reboot(RB_POWER_OFF);
    return 0;
}
