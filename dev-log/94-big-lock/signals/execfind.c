/*
 * execfind MS [ns]: a process found by its number while its second thread runs
 * a new program and takes the leader's place, again and again.
 *
 * find: three threads ask kill, tgkill, getpgid, getsid, rt_sigqueueinfo and
 * prlimit about the process. It lives all the time, so each error is a fault;
 * getpgid and getsid give 0 for a group outside the callers' namespace.
 * term: a SIGTERM sent at any moment must end the process.
 * With ns the callers are in a PID namespace of their own.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile int over;
static volatile pid_t pid;
static unsigned long calls[3], wrong[6];

static long ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void *again(void *arg)
{
    execl("/proc/self/exe", "execfind", "loop", (char *)0);
    execl("/musl/execfind", "execfind", "loop", (char *)0);
    _exit(9);
    return arg;
}

/** The process: its second thread runs this program anew. */
static int loop(void)
{
    pthread_t t;
    if (pthread_create(&t, NULL, again, NULL) != 0) {
        _exit(8);
    }
    for (;;) {
        pause();
    }
}

static pid_t start(void)
{
    pid_t c = fork();
    if (c == 0) {
        execl("/musl/execfind", "execfind", "loop", (char *)0);
        _exit(7);
    }
    return c;
}

static void *ask(void *arg)
{
    long me = (long)arg;
    struct rlimit r;
    siginfo_t si;

    while (!over) {
        wrong[0] += kill(pid, 0) != 0;
        wrong[1] += syscall(SYS_tgkill, pid, pid, 0) != 0;
        wrong[2] += getpgid(pid) < 0;
        wrong[3] += getsid(pid) < 0;
        memset(&si, 0, sizeof(si));
        si.si_code = SI_QUEUE;
        si.si_signo = SIGCHLD;
        wrong[4] += syscall(SYS_rt_sigqueueinfo, pid, SIGCHLD, &si) != 0;
        wrong[5] += prlimit(pid, RLIMIT_NOFILE, NULL, &r) != 0;
        calls[me] += 6;
    }
    return NULL;
}

static int check(int limit, const char *where)
{
    pthread_t t[3];
    long i, end;
    int st, bad = 0, terms = 0, lost = 0;
    struct timespec nap;

    pid = start();
    for (i = 0; i < 3; i++) {
        pthread_create(&t[i], NULL, ask, (void *)i);
    }
    end = ms() + limit;
    while (ms() < end) {
        usleep(1000);
    }
    over = 1;
    for (i = 0; i < 3; i++) {
        pthread_join(t[i], NULL);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
    for (i = 0; i < 6; i++) {
        bad += wrong[i] != 0;
    }
    printf("execfind: %s find: %lu calls, wrong: kill %lu tgkill %lu getpgid %lu getsid %lu "
           "sigqueue %lu prlimit %lu\n", where, calls[0] + calls[1] + calls[2], wrong[0], wrong[1],
           wrong[2], wrong[3], wrong[4], wrong[5]);
    end = ms() + limit;
    while (ms() < end) {
        pid = start();
        nap.tv_sec = 0;
        nap.tv_nsec = 1000000 + (terms * 37 % 1000) * 1000;
        nanosleep(&nap, NULL);
        kill(pid, SIGTERM);
        for (i = 0; i < 2000 && waitpid(pid, &st, WNOHANG) == 0; i++) {
            usleep(i < 100 ? 50 : 1000);
        }
        terms++;
        if (i == 2000) {
            lost++;
            kill(pid, SIGKILL);
            waitpid(pid, &st, 0);
        } else if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGTERM) {
            printf("execfind: %s term: status %#x\n", where, st);
            bad++;
        }
    }
    printf("execfind: %s term: %d sent, %d lost\n", where, terms, lost);
    return bad != 0 || lost != 0;
}

int main(int argc, char **argv)
{
    int limit = argc > 1 ? atoi(argv[1]) : 3000, st;
    pid_t c;

    if (argc > 1 && strcmp(argv[1], "loop") == 0) {
        return loop();
    }
    if (argc < 3) {
        return check(limit, "first");
    }
    if (unshare(CLONE_NEWPID) != 0) {
        printf("execfind: unshare: %s\n", strerror(errno));
        return 1;
    }
    c = fork();
    if (c == 0) {
        exit(check(limit, "inner"));
    }
    waitpid(c, &st, 0);
    return !WIFEXITED(st) || WEXITSTATUS(st) != 0;
}
