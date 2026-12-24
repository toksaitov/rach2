/*
 * usermap ROUNDS: the maps of a user namespace.
 *
 * Row 1: a user of group 700, whom a file of mode 0604 and group 700 shuts
 * out, makes a user namespace and calls setgroups(0) before its group map is
 * written; Linux refuses with EPERM (userns_may_setgroups), and the file stays
 * shut. Row 2: two threads of the parent write the uid_map of one new namespace
 * at once: exactly one write succeeds, and the map reads back as that one's.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static char path[64];
static pthread_barrier_t gate;

static void drop_group(void)
{
    gid_t g = 700;
    int fd, before, rc, err;

    fd = open("/tmp/shut", O_CREAT | O_RDWR, 0604);
    if (fd < 0 || fchown(fd, 0, 700) != 0 || fchmod(fd, 0604) != 0 || setgroups(1, &g) != 0 ||
        setgid(1000) != 0 || setuid(1000) != 0) {
        printf("usermap: setup: %s\n", strerror(errno));
        _exit(1);
    }
    before = open("/tmp/shut", O_RDONLY);
    if (unshare(CLONE_NEWUSER) != 0) {
        printf("usermap: unshare: %s\n", strerror(errno));
        _exit(1);
    }
    rc = setgroups(0, NULL);
    err = errno;
    fd = open("/tmp/shut", O_RDONLY);
    printf("usermap: open before %s, setgroups(0) in the new namespace %s, open after %s\n",
           before < 0 ? "refused" : "ALLOWED", rc == 0 ? "ALLOWED" : strerror(err),
           fd < 0 ? "refused" : "ALLOWED");
    _exit(0);
}

static void *writer(void *arg)
{
    char text[600];
    int k = (int)(long)arg, i, n = 0, fd;
    long rc;

    for (i = 0; i < 20; i++) {
        n += snprintf(text + n, sizeof(text) - n, "%d %d 1\n", i, 1000 * k + i);
    }
    fd = open(path, O_WRONLY);
    pthread_barrier_wait(&gate);
    rc = write(fd, text, n);
    close(fd);
    return (void *)(long)(rc == n);
}

static void two_writers(int rounds)
{
    int i, both = 0, none = 0, mixed = 0;

    for (i = 0; i < rounds; i++) {
        int up[2], down[2], st, line, first = -1, bad = 0;
        pthread_t t[2];
        void *won[2];
        char c;
        pid_t pid;
        FILE *f;

        pipe(up);
        pipe(down);
        pid = fork();
        if (pid == 0) {
            unshare(CLONE_NEWUSER);
            write(up[1], "x", 1);
            read(down[0], &c, 1);
            _exit(0);
        }
        read(up[0], &c, 1);
        snprintf(path, sizeof(path), "/proc/%d/uid_map", pid);
        pthread_barrier_init(&gate, NULL, 2);
        pthread_create(&t[0], NULL, writer, (void *)1L);
        pthread_create(&t[1], NULL, writer, (void *)2L);
        pthread_join(t[0], &won[0]);
        pthread_join(t[1], &won[1]);
        both += won[0] && won[1];
        none += !won[0] && !won[1];
        f = fopen(path, "r");
        for (line = 0; f && line < 20; line++) {
            unsigned a, b, n;
            if (fscanf(f, "%u %u %u", &a, &b, &n) != 3) {
                bad = 1;
                break;
            }
            first = first < 0 ? (int)(b / 1000) : first;
            bad |= (int)(b / 1000) != first || b % 1000 != a || n != 1;
        }
        if (f) {
            fclose(f);
        }
        mixed += bad || (won[0] && first != 1) || (won[1] && !won[0] && first != 2);
        write(down[1], "x", 1);
        waitpid(pid, &st, 0);
        close(up[0]);
        close(up[1]);
        close(down[0]);
        close(down[1]);
    }
    printf("usermap: %d rounds of two writers: both won in %d, none in %d, a wrong map in %d\n",
           rounds, both, none, mixed);
}

int main(int argc, char **argv)
{
    pid_t pid;
    int st;

    setvbuf(stdout, NULL, _IONBF, 0);
    pid = fork();
    if (pid == 0) {
        drop_group();
    }
    waitpid(pid, &st, 0);
    two_writers(argc > 1 ? atoi(argv[1]) : 300);
    return 0;
}
