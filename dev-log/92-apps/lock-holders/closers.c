/* Close descriptors of every kind in several processes and threads at once,
 * while others hold the same open files, list them and duplicate over them,
 * and check that each open file ends exactly once: the kernel's count of open
 * files (/proc/sys/fs/file-nr) comes back, a pipe's reader sees the end when
 * the last writer goes and not before, and a tmpfs with files open on it can
 * be unmounted afterwards. The guest's init. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define KINDS    11
#define SETS     6
#define CHILDREN 6

static int bad;

static long files(void)
{
    char b[64];
    int fd = open("/proc/sys/fs/file-nr", O_RDONLY);
    ssize_t n = read(fd, b, sizeof(b) - 1);

    close(fd);
    b[n > 0 ? n : 0] = '\0';
    return atol(b);
}

static void fail(const char *what)
{
    printf("FAIL %s: %s\n", what, strerror(errno));
    bad = 1;
}

static int kind(int k)
{
    int p[2];

    switch (k) {
    case 0:
        return open("/dev/null", O_RDWR);
    case 1:
        return open("/proc/self/stat", O_RDONLY);
    case 2:
        return open("/etc/f", O_RDONLY);
    case 3:
        return open("/t/f", O_RDWR);
    case 4:
        return open("/proc/self", O_RDONLY | O_DIRECTORY);
    case 5:
        return open("/dev/ptmx", O_RDWR | O_NOCTTY);
    case 6:
        return socket(AF_INET, SOCK_STREAM, 0);
    case 7:
        return socket(AF_UNIX, SOCK_STREAM, 0);
    case 8:
        return eventfd(0, 0);
    case 9:
        return open("/t/fifo", O_RDWR);
    default:
        if (pipe(p))
            return -1;
        close(p[1]);
        return p[0];
    }
}

static void closing(int first, int n, int step)
{
    int i;

    for (i = 0; i < n; i++)
        if (close(first + (i * step) % n))
            fail("close");
}

struct part {
    int first, n;
};

static void *closer(void *arg)
{
    struct part *p = arg;

    closing(p->first, p->n, 1);
    return NULL;
}

static void list_all(void)
{
    DIR *d = opendir("/proc");
    struct dirent *e;
    char p[300], l[300];

    while (d && (e = readdir(d))) {
        DIR *f;
        struct dirent *g;

        if (e->d_name[0] < '1' || e->d_name[0] > '9')
            continue;
        snprintf(p, sizeof(p), "/proc/%s/fd", e->d_name);
        f = opendir(p);
        while (f && (g = readdir(f))) {
            struct stat st;

            snprintf(p, sizeof(p), "/proc/%s/fd/%s", e->d_name, g->d_name);
            if (readlink(p, l, sizeof(l)) > 0)
                stat(p, &st);
        }
        if (f)
            closedir(f);
    }
    if (d)
        closedir(d);
}

int main(void)
{
    int round, k, s, i, total = KINDS * SETS, fd, p[2];
    long before, after;
    pid_t lister;

    setvbuf(stdout, NULL, _IONBF, 0);
    mkdir("/t", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("devpts", "/dev/pts", "devpts", 0, NULL);
    if (mount("tmpfs", "/t", "tmpfs", 0, NULL))
        fail("tmpfs");
    close(open("/etc/f", O_CREAT | O_RDWR, 0644));
    close(open("/t/f", O_CREAT | O_RDWR, 0644));
    mkfifo("/t/fifo", 0644);
    fd = open("/etc/f", O_RDWR);
    write(fd, "x", 1);
    close(fd);
    lister = fork();
    if (lister == 0)
        for (;;)
            list_all();
    usleep(100000);
    kill(lister, SIGSTOP);
    before = files();
    kill(lister, SIGCONT);
    for (round = 0; round < 400; round++) {
        pid_t c[CHILDREN];
        struct part a, b;
        pthread_t t;
        char ch;

        if (pipe(p) || dup2(p[1], 20) != 20 || dup2(p[0], 21) != 21)
            fail("pipe");
        close(p[0]);
        close(p[1]);
        for (s = 0; s < SETS; s++)
            for (k = 0; k < KINDS; k++) {
                fd = kind(k);
                if (fd < 0 || dup2(fd, 100 + s * KINDS + k) < 0)
                    fail("open");
                close(fd);
            }
        for (i = 0; i < CHILDREN; i++)
            if ((c[i] = fork()) == 0) {
                sched_yield();
                if (i == 1)
                    for (k = 0; k < total; k++)
                        dup2(20, 100 + k);
                closing(100, total, i % 2 ? 5 : 1);
                _exit(bad);
            }
        a.first = 100;
        a.n = total / 2;
        b.first = 100 + total / 2;
        b.n = total - total / 2;
        pthread_create(&t, NULL, closer, &a);
        closer(&b);
        pthread_join(t, NULL);
        fcntl(21, F_SETFL, O_NONBLOCK);
        if (read(21, &ch, 1) != -1 || errno != EAGAIN)
            fail("the pipe with a writer");
        for (i = 0; i < CHILDREN; i++) {
            int st;

            if (waitpid(c[i], &st, 0) != c[i] || st)
                fail("a child");
        }
        close(20);
        if (read(21, &ch, 1) != 0)
            fail("the pipe's end");
        close(21);
    }
    kill(lister, SIGKILL);
    waitpid(lister, NULL, 0);
    usleep(200000);
    after = files();
    printf("files: %ld before, %ld after\n", before, after);
    if (umount("/t"))
        fail("umount");
    printf("CLOSERS %s\n", bad || after > before ? "FAIL" : "OK");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
