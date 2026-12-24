/* detach-open.c: opens of a file on a bind that another thread mounts and
 * detaches again and again. An open must not wait for itself: none may take a
 * tenth of a second, and at the end no detached mount may keep its directory.
 * As a guest's init, whose root is written. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define OPENERS 3
#define SECONDS 6

static volatile int stop;
static long opens[OPENERS], slow[OPENERS], turns;
static double worst[OPENERS];

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void *opener(void *arg)
{
    long i = (long)arg;
    double from, took;
    int fd;

    while (!stop) {
        from = now();
        fd = open("/w/sub/x", O_RDONLY | O_CLOEXEC);
        took = now() - from;
        if (fd >= 0)
            close(fd);
        opens[i]++;
        slow[i] += took > 0.1;
        if (took > worst[i])
            worst[i] = took;
    }
    return NULL;
}

static void *binder(void *arg)
{
    while (!stop) {
        if (mount("/w/other", "/w/sub", NULL, MS_BIND, NULL) || umount2("/w/sub", MNT_DETACH)) {
            perror("bind or detach");
            break;
        }
        turns++;
    }
    return arg;
}

int main(void)
{
    pthread_t t[OPENERS + 1];
    long i, n = 0, s = 0;
    double w = 0;
    int bad = 0, fd;

    if (getpid() != 1)
        return 1;
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    if ((fd = open("/dev/console", O_RDWR)) < 0)
        fd = open("/dev/ttyS0", O_RDWR);
    dup2(fd, 0), dup2(fd, 1), dup2(fd, 2);
    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/w", 0755), mkdir("/w/sub", 0755), mkdir("/w/other", 0755);
    close(open("/w/sub/x", O_CREAT | O_RDWR, 0644));
    close(open("/w/other/x", O_CREAT | O_RDWR, 0644));
    for (i = 0; i < OPENERS; i++)
        pthread_create(&t[i], NULL, opener, (void *)i);
    pthread_create(&t[OPENERS], NULL, binder, NULL);
    sleep(SECONDS);
    stop = 1;
    for (i = 0; i <= OPENERS; i++)
        pthread_join(t[i], NULL);
    for (i = 0; i < OPENERS; i++) {
        n += opens[i], s += slow[i];
        w = worst[i] > w ? worst[i] : w;
    }
    if (unlink("/w/sub/x") || unlink("/w/other/x") || rmdir("/w/sub") || rmdir("/w/other") ||
        rmdir("/w")) {
        printf("detach-open: a directory is kept: %s\n", strerror(errno));
        bad = 1;
    }
    printf("detach-open: %ld opens, %ld detaches, %ld opens over 0.1 s, the longest %.1f ms\n", n,
           turns, s, w * 1e3);
    printf("detach-open: %s\n", bad || s ? "FAILED" : "done");
    tcdrain(1);
    reboot(RB_POWER_OFF);
    return 1;
}
