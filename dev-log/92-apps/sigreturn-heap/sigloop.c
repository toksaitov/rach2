/*
 * sigloop: what bash does for `while :; do x=$(date +%T); sleep 1; done`,
 * a SIGCHLD handler and two children a round, the first read through a pipe.
 * BusyBox's ash catches no SIGCHLD, so its loops take no signal.
 *
 *   sigloop OUT    writes "ROUNDS SIGCHLDS" to OUT every round
 */
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile sig_atomic_t taken;

/** Count a SIGCHLD, through the floating-point unit as bash's handler
 * might use it. */
static void onchld(int sig)
{
    volatile double d = (double)taken * 1.5;

    (void)sig;
    taken = (sig_atomic_t)(d / 1.5) + 1;
}

/** Run `path` with the one argument `arg`, its output to `out` unless that
 * is -1, and wait for it. */
static void child(const char *path, const char *arg, int out)
{
    pid_t p = fork();
    int st;

    if (p == 0) {
        if (out >= 0) {
            dup2(out, 1);
        }
        execl(path, path, arg, (char *)0);
        _exit(127);
    }
    if (out >= 0) {
        close(out);
    }
    while (p > 0 && waitpid(p, &st, 0) < 0) {
    }
}

/** Run the loop for ever. */
int main(int argc, char **argv)
{
    struct sigaction sa;
    unsigned long n;
    char buf[64], line[96];
    int fd[2], f;

    if (argc != 2) {
        return 2;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = onchld;
    sa.sa_flags = SA_RESTART;
    sigaction(SIGCHLD, &sa, 0);
    for (n = 1;; n++) {
        if (pipe(fd) == 0) {
            child("/bin/date", "+%T", fd[1]);
            while (read(fd[0], buf, sizeof(buf)) > 0) {
            }
            close(fd[0]);
        }
        child("/bin/sleep", "1", -1);
        f = open(argv[1], O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (f >= 0) {
            write(f, line, (size_t)snprintf(line, sizeof(line), "%lu %ld\n", n, (long)taken));
            close(f);
        }
    }
}
