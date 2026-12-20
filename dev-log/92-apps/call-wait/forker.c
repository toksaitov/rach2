/* forker: task 6641's load for the system calls a frame refused at the
 * reserve fails: hold MIB MiB of touched memory, whose page tables each fork
 * copies, and each round fork a child that exits, fork one that execs
 * EXEC, a program on /data, and read FILE on /data whole, printing each
 * failure with its errno and the round's number to ROUNDS. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/** Print the failure `what` of round `round` with errno's text and the
 * second of the monotonic clock it came at. */
static void fail(long round, const char *what)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    printf("forker: round %ld at %ld s: %s: %s\n", round, (long)t.tv_sec, what, strerror(errno));
    fflush(stdout);
}

/** Run the load until killed; return 2 for a wrong usage and 1 when the
 * memory to hold cannot be had. */
int main(int argc, char **argv)
{
    static char buf[65536];
    size_t size;
    char *hold;
    long round;
    pid_t pid;
    int fd, status;
    ssize_t n;
    FILE *f;

    if (argc != 5) {
        fprintf(stderr, "usage: forker MIB EXEC FILE ROUNDS\n");
        return 2;
    }
    size = (size_t)atol(argv[1]) << 20;
    hold = malloc(size);
    if (!hold) {
        perror("forker: malloc");
        return 1;
    }
    memset(hold, 1, size);
    for (round = 1;; round++) {
        pid = fork();
        if (pid < 0) {
            fail(round, "fork");
        } else if (pid == 0) {
            _exit(0);
        } else {
            waitpid(pid, &status, 0);
        }
        pid = fork();
        if (pid < 0) {
            fail(round, "fork for exec");
        } else if (pid == 0) {
            int null = open("/dev/null", O_WRONLY);

            dup2(null, 1);
            dup2(null, 2);
            execl(argv[2], argv[2], "-v", (char *)0);
            _exit(64 + errno); /* the exec's errno, for the parent */
        } else {
            waitpid(pid, &status, 0);
            if (WIFEXITED(status) && WEXITSTATUS(status) >= 64) {
                errno = WEXITSTATUS(status) - 64;
                fail(round, "exec");
            } else if (WIFSIGNALED(status)) {
                errno = 0;
                fail(round, "exec: the child was killed by a signal");
            }
        }
        fd = open(argv[3], O_RDONLY);
        if (fd < 0) {
            fail(round, "open");
        } else {
            while ((n = read(fd, buf, sizeof(buf))) > 0) {
            }
            if (n < 0) {
                fail(round, "read");
            }
            close(fd);
        }
        f = fopen(argv[4], "w");
        if (f) {
            fprintf(f, "%ld\n", round);
            fclose(f);
        }
        usleep(200000);
    }
}
