/*
 * ptyjob ROUNDS: a background process on its terminal, a pty.
 *
 * Its read stops it by SIGTTIN, and a tcsetpgrp by SIGTTOU; once continued in
 * the foreground its read succeeds. With SIGTTIN ignored the read is EIO, and
 * with SIGTTOU ignored the tcsetpgrp succeeds. Meanwhile the shell moves a
 * second child between two groups.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

static int bad;

static void want(int ok, const char *what, int got)
{
    if (!ok) {
        bad++;
        printf("ptyjob: FAIL %s: %d\n", what, got);
    }
}

/** Start `fn` in a background group of its own and wait for its first
 * change, whose status is returned; the child is `*pid`. */
static int start(int (*fn)(int), int tty, pid_t *pid)
{
    int st = 0;
    pid_t c = fork();
    if (c == 0) {
        setpgid(0, 0);
        _exit(fn(tty));
    }
    setpgid(c, c);
    *pid = c;
    waitpid(c, &st, WUNTRACED);
    return st;
}

static int reads(int tty)
{
    char b[8];
    return read(tty, b, sizeof(b)) > 0 ? 0 : errno;
}

static int reads_ignoring(int tty)
{
    signal(SIGTTIN, SIG_IGN);
    return reads(tty);
}

static int takes(int tty)
{
    return tcsetpgrp(tty, getpgrp()) == 0 ? 0 : errno;
}

static int takes_ignoring(int tty)
{
    signal(SIGTTOU, SIG_IGN);
    return takes(tty);
}

static int shell(int master, const char *name, int rounds)
{
    int tty, i, st;
    pid_t c, m;

    setsid();
    tty = open(name, O_RDWR);
    if (tty < 0 || ioctl(tty, TIOCSCTTY, 0) < 0) {
        printf("ptyjob: no terminal: %s\n", strerror(errno));
        return 1;
    }
    signal(SIGTTOU, SIG_IGN);
    m = fork();
    if (m == 0) {
        for (;;) {
            pause();
        }
    }
    for (i = 0; i < rounds; i++) {
        setpgid(m, m);
        signal(SIGTTOU, SIG_DFL);
        st = start(reads, tty, &c);
        want(WIFSTOPPED(st) && WSTOPSIG(st) == SIGTTIN, "a background read stops", st);
        signal(SIGTTOU, SIG_IGN);
        tcsetpgrp(tty, c);
        setpgid(m, c);
        (void)!write(master, "go\n", 3);
        kill(-c, SIGCONT);
        waitpid(c, &st, 0);
        want(st == 0, "a read in the foreground", st);
        tcsetpgrp(tty, getpgrp());
        signal(SIGTTOU, SIG_DFL);
        st = start(takes, tty, &c);
        want(WIFSTOPPED(st) && WSTOPSIG(st) == SIGTTOU, "a background tcsetpgrp stops", st);
        kill(-c, SIGKILL);
        waitpid(c, &st, 0);
        st = start(reads_ignoring, tty, &c);
        want(WIFEXITED(st) && WEXITSTATUS(st) == EIO, "a read ignoring SIGTTIN is EIO", st);
        st = start(takes_ignoring, tty, &c);
        want(st == 0, "a tcsetpgrp ignoring SIGTTOU", st);
        signal(SIGTTOU, SIG_IGN);
        tcsetpgrp(tty, getpgrp());
    }
    kill(m, SIGKILL);
    waitpid(m, &st, 0);
    return bad != 0;
}

int main(int argc, char **argv)
{
    int rounds = argc > 1 ? atoi(argv[1]) : 200, st = -1, zero = 0;
    int master = open("/dev/ptmx", O_RDWR | O_NOCTTY), n = 0;
    char name[32];
    pid_t c;

    if (master < 0 || ioctl(master, TIOCSPTLCK, &zero) != 0 || ioctl(master, TIOCGPTN, &n) != 0) {
        printf("ptyjob: no pty: %s\n", strerror(errno));
        return 1;
    }
    snprintf(name, sizeof(name), "/dev/pts/%d", n);
    c = fork();
    if (c == 0) {
        int rc = shell(master, name, rounds);
        fflush(stdout);
        _exit(rc);
    }
    waitpid(c, &st, 0);
    printf("ptyjob: %d rounds: %s\n", rounds, st == 0 ? "ok" : "FAIL");
    return st != 0;
}
