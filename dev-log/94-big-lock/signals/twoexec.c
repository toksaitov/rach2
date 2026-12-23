/*
 * twoexec.c: the row two-execs of threadmusl alone, N times, with each status
 * printed at the first that is wrong.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int tid_pipe[2];

static void *exec_second(void *arg)
{
    pid_t self = (pid_t)syscall(SYS_gettid);

    (void)arg;
    if (ptrace(PTRACE_TRACEME, 0, NULL, NULL) != 0 ||
        write(tid_pipe[1], &self, sizeof(self)) != sizeof(self)) {
        _exit(2);
    }
    syscall(SYS_tgkill, getpid(), self, SIGSTOP);
    execl("/bin/sh", "sh", "-c", "exit 7", (char *)0);
    _exit(3);
}

static int once(int n)
{
    int go[2], st[5] = {-1, -1, -1, -1, -1};
    pid_t pid, second = 0, r[5] = {0};
    char c;

    if (pipe(go) != 0 || pipe(tid_pipe) != 0) {
        return 1;
    }
    pid = fork();
    if (pid == 0) {
        pthread_t t;

        close(go[1]);
        if (pthread_create(&t, NULL, exec_second, NULL) != 0 || read(go[0], &c, 1) != 1) {
            _exit(4);
        }
        execl("/bin/sh", "sh", "-c", "exit 9", (char *)0);
        _exit(5);
    }
    close(go[0]);
    if (read(tid_pipe[0], &second, sizeof(second)) == sizeof(second)) {
        r[0] = waitpid(second, &st[0], __WALL);
        ptrace(PTRACE_SYSCALL, second, NULL, NULL);
        r[1] = waitpid(second, &st[1], __WALL);
        (void)!write(go[1], "g", 1);
        r[2] = waitpid(second, &st[2], __WALL);
        r[3] = waitpid(pid, &st[3], 0);
    }
    close(go[1]);
    close(tid_pipe[0]);
    close(tid_pipe[1]);
    if (st[0] != 0x137f || st[1] != 0x57f || st[2] != 0 || st[3] != 0x900) {
        printf("twoexec: %d: pid %d second %d: %d %x, %d %x, %d %x, %d %x errno %d\n", n, pid,
               second, r[0], (unsigned)st[0], r[1], (unsigned)st[1], r[2], (unsigned)st[2], r[3],
               (unsigned)st[3], errno);
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    int i, n = argc > 1 ? atoi(argv[1]) : 100, bad = 0;

    setvbuf(stdout, NULL, _IOLBF, 0);
    for (i = 0; i < n && bad < 5; i++) {
        bad += once(i);
    }
    printf("TWOEXEC %s after %d\n", bad ? "FAIL" : "OK", i);
    return bad != 0;
}
