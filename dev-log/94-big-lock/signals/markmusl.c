/*
 * markmusl.c: the thread's mark of signal work where no post sets it: a fault
 * whose signal is pending and blocked already, sent to the thread and to the
 * process; the first stop of a traced fork's child; and a signal the process
 * gets while a mask change or a stop is under way. Each row ends the program
 * with its number when it fails.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int bad;

static void row(const char *name, int ok, int detail)
{
    printf("mark: %s: %s (%d)\n", name, ok ? "ok" : "FAIL", detail);
    bad |= !ok;
}

/* A child whose blocked SIGSEGV is pending, for the thread or the process,
 * and which then faults: it must die of SIGSEGV. */
static void blocked_fault(int whole)
{
    int st = 0;
    pid_t pid = fork();

    if (pid == 0) {
        sigset_t s;

        sigemptyset(&s);
        sigaddset(&s, SIGSEGV);
        sigprocmask(SIG_BLOCK, &s, NULL);
        if (whole) {
            kill(getpid(), SIGSEGV);
        } else {
            raise(SIGSEGV);
        }
        alarm(5);
        *(volatile int *)8 = 1;
        _exit(9);
    }
    waitpid(pid, &st, 0);
    row(whole ? "blocked fault, process" : "blocked fault, thread",
        WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV, st);
}

/* The first stop of a child forked under PTRACE_O_TRACEFORK is SIGSTOP's. */
static void traced_fork(void)
{
    int st = 0;
    unsigned long kid = 0;
    pid_t pid = fork();

    if (pid == 0) {
        ptrace(PTRACE_TRACEME, 0, NULL, NULL);
        raise(SIGSTOP);
        if (fork() == 0) {
            _exit(7);
        }
        wait(&st);
        _exit(WEXITSTATUS(st));
    }
    waitpid(pid, &st, 0);
    ptrace(PTRACE_SETOPTIONS, pid, NULL, (void *)(PTRACE_O_TRACEFORK | PTRACE_O_EXITKILL));
    ptrace(PTRACE_CONT, pid, NULL, NULL);
    waitpid(pid, &st, 0);
    ptrace(PTRACE_GETEVENTMSG, pid, NULL, &kid);
    row("fork event", st >> 8 == (SIGTRAP | PTRACE_EVENT_FORK << 8), st);
    st = 0;
    waitpid((pid_t)kid, &st, __WALL);
    row("child's SIGSTOP", WIFSTOPPED(st) && WSTOPSIG(st) == SIGSTOP, st);
    ptrace(PTRACE_CONT, (pid_t)kid, NULL, NULL);
    ptrace(PTRACE_CONT, pid, NULL, NULL);
    waitpid((pid_t)kid, &st, __WALL);
    while (waitpid(pid, &st, 0) == pid && WIFSTOPPED(st)) {
        ptrace(PTRACE_CONT, pid, NULL, (void *)(long)(WSTOPSIG(st) == SIGCHLD ? 0 : WSTOPSIG(st)));
    }
    row("traced fork ends", WIFEXITED(st) && WEXITSTATUS(st) == 7, st);
}

static volatile sig_atomic_t got;

static void on_sig(int s)
{
    got = s;
}

static void *idler(void *a)
{
    (void)a;
    for (;;) {
        pause();
    }
    return NULL;
}

/* A signal of the process pending while both threads block it goes to the one
 * that unblocks it in a wait: ppoll's mask, sigsuspend. */
static void wait_masks(void)
{
    struct timespec ts = {5, 0};
    struct sigaction sa;
    sigset_t s, none;
    pthread_t t;
    int rc;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sig;
    sigaction(SIGUSR2, &sa, NULL);
    sigemptyset(&none);
    sigemptyset(&s);
    sigaddset(&s, SIGUSR2);
    sigprocmask(SIG_BLOCK, &s, NULL);
    pthread_create(&t, NULL, idler, NULL);
    kill(getpid(), SIGUSR2);
    got = 0;
    rc = ppoll(NULL, 0, &ts, &none);
    row("ppoll's mask", rc == -1 && errno == EINTR && got == SIGUSR2, got);
    kill(getpid(), SIGUSR2);
    got = 0;
    rc = sigsuspend(&none);
    row("sigsuspend's mask", rc == -1 && errno == EINTR && got == SIGUSR2, got);
    /* an ignored signal ends no wait and leaves no mark */
    signal(SIGURG, SIG_DFL);
    kill(getpid(), SIGURG);
    ts.tv_sec = 0;
    ts.tv_nsec = 20000000;
    rc = nanosleep(&ts, NULL);
    row("ignored signal", rc == 0, rc);
}

int main(void)
{
    blocked_fault(0);
    blocked_fault(1);
    traced_fork();
    wait_masks();
    printf("MARKMUSL %s\n", bad ? "FAIL" : "OK");
    return bad;
}
