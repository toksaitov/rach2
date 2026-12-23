/* forkids: whether a fork beside other threads of its process keeps the limit
 * of processes and gives its child the process's group.
 *
 * limit: with room for one more record of the user, four threads fork at once.
 * More than one new process in a round is a fault. group: a thread is made
 * while another thread moves the process to another group. A thread that is in
 * another group than its process afterwards is a fault. Each part runs for the
 * seconds of the argument, 5 without one. It starts as root and wants four
 * processors. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FORKERS 4
#define USER    1000

static volatile int step, answered, stop;
static volatile long made[FORKERS]; /* a new process, or -errno */
static volatile int moved, compare, thread_group;
static volatile unsigned delay;
static pid_t other; /* the leader of the group the process moves to */

/** Seconds of the monotonic clock. */
static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/** Print what failed and end the process. */
static void fail(const char *what)
{
    perror(what);
    exit(2);
}

/** End the child `pid` and reap it. */
static void end(pid_t pid)
{
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
}

/** Fork once in each step; the child sleeps until it is ended. */
static void *forker(void *arg)
{
    int i = (int)(long)arg, seen = 0;
    long pid;

    for (;;) {
        while (step == seen) {
            if (stop) {
                return NULL;
            }
            sched_yield();
        }
        seen++;
        pid = syscall(SYS_clone, SIGCHLD, 0, 0, 0, 0);
        if (pid == 0) {
            for (;;) {
                pause();
            }
        }
        made[i] = pid < 0 ? -errno : pid;
        __sync_fetch_and_add(&answered, 1);
    }
}

/** The part `limit`: 1 when a round passed the limit. */
static int limit(double seconds)
{
    struct rlimit room = {FORKERS + 2, FORKERS + 2}; /* this thread, the forkers and one more */
    pthread_t threads[FORKERS];
    long i, ok, rounds = 0, over = 0, none = 0;
    double last;

    if (setresgid(USER, USER, USER) || setresuid(USER, USER, USER)) {
        fail("setresuid");
    }
    for (i = 0; i < FORKERS; i++) {
        if (pthread_create(&threads[i], NULL, forker, (void *)i)) {
            fail("pthread_create");
        }
    }
    if (setrlimit(RLIMIT_NPROC, &room)) {
        fail("setrlimit");
    }
    for (last = now() + seconds; now() < last; rounds++) {
        answered = 0;
        __sync_fetch_and_add(&step, 1);
        while (answered < FORKERS) {
            sched_yield();
        }
        for (i = ok = 0; i < FORKERS; i++) {
            if (made[i] > 0) {
                end((pid_t)made[i]);
                ok++;
            }
        }
        over += ok > 1;
        none += ok == 0;
    }
    stop = 1;
    for (i = 0; i < FORKERS; i++) {
        pthread_join(threads[i], NULL);
    }
    printf("forkids: limit: %ld rounds, %ld with more than one new process, %ld with none\n", rounds,
           over, none);
    return over != 0;
}

/** Move the process to the other group or back once in each step. */
static void *mover(void *arg)
{
    int seen = 0;
    unsigned n;

    (void)arg;
    for (;;) {
        while (step == seen) {
            if (stop) {
                return NULL;
            }
        }
        seen++;
        for (n = delay; n != 0; n--) {
            __asm__ volatile("pause");
        }
        if (setpgid(0, seen & 1 ? other : 0)) {
            fail("setpgid");
        }
        moved = seen;
    }
}

/** The new thread: read its own group once the move is done. */
static void *look(void *arg)
{
    (void)arg;
    while (!compare) {
        sched_yield();
    }
    thread_group = getpgrp();
    return NULL;
}

/** The part `group`: 1 when a thread was left in the old group. */
static int group(double seconds)
{
    pthread_t move, made_now;
    long rounds = 0, old = 0;
    unsigned seed = 5;
    double last;

    other = fork();
    if (other == 0) {
        for (;;) {
            pause();
        }
    }
    if (setpgid(other, other) || setpgid(0, 0) || pthread_create(&move, NULL, mover, NULL)) {
        fail("group");
    }
    for (last = now() + seconds; now() < last; rounds++) {
        compare = 0;
        seed = seed * 1103515245 + 12345;
        delay = (seed >> 16) & 1023;
        __sync_fetch_and_add(&step, 1);
        if (pthread_create(&made_now, NULL, look, NULL)) {
            fail("pthread_create");
        }
        while (moved != step) {
        }
        compare = 1;
        pthread_join(made_now, NULL);
        old += thread_group != getpgid(getpid());
    }
    stop = 1;
    pthread_join(move, NULL);
    end(other);
    printf("forkids: group: %ld rounds, %ld threads in the old group\n", rounds, old);
    return old != 0;
}

int main(int argc, char **argv)
{
    double seconds = argc > 1 ? atof(argv[1]) : 5;
    int part, status, bad = 0;
    pid_t pid;

    for (part = 0; part < 2; part++) {
        pid = fork();
        if (pid == 0) {
            exit(part == 0 ? limit(seconds) : group(seconds));
        }
        if (pid < 0 || waitpid(pid, &status, 0) != pid || status != 0) {
            bad = 1;
        }
    }
    printf("forkids: %s\n", bad ? "FAULT" : "ok");
    return bad;
}
