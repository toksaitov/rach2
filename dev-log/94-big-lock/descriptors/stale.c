/* stale: whom does an inotify watch report on once its file has gone? The disk
 * is ext2, which gives a freed inode number to the next file. As process 1. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/** Print and gather the events that wait on `in`. */
static unsigned told(int in, const char *when)
{
    char buf[4096] __attribute__((aligned(8))), *at;
    unsigned all = 0;
    int n;

    while ((n = read(in, buf, sizeof(buf))) > 0) {
        for (at = buf; at < buf + n; at += sizeof(struct inotify_event) + ((struct inotify_event *)at)->len) {
            const struct inotify_event *e = (const struct inotify_event *)at;

            all |= e->mask;
            if (e->len) {
                printf("stale:   told the name \"%s\"\n", e->name);
            }
        }
    }
    printf("stale:   %s: events %08x%s%s%s%s\n", when, all, all & IN_DELETE_SELF ? " DELETE_SELF" : "",
           all & IN_IGNORED ? " IGNORED" : "", all & IN_OPEN ? " OPEN" : "", all & IN_MODIFY ? " MODIFY" : "");
    return all;
}

/** Make files until one has the inode number `ino`, and write to it. */
static int again(ino_t ino)
{
    char path[32];
    struct stat st;
    int i, fd;

    for (i = 0; i < 200; i++) {
        snprintf(path, sizeof(path), "/mnt/new%d", i);
        fd = open(path, O_CREAT | O_WRONLY, 0600);
        fstat(fd, &st);
        if (st.st_ino == ino) {
            (void)!write(fd, "secret", 6);
        }
        close(fd);
        if (st.st_ino == ino) {
            printf("stale:   %s has the number %lu now\n", path, (unsigned long)ino);
            return 1;
        }
    }
    printf("stale:   the number did not come again\n");
    return 0;
}

static int in;
static volatile int wd;
static volatile long times[4];

/** Microseconds of the monotonic clock. */
static long now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000L + t.tv_nsec / 1000;
}

/** Make directories until one has the inode number `ino`, for its owner alone,
 * and make a file in it. */
static int again_dir(ino_t ino)
{
    char path[64];
    struct stat st;
    int i;

    for (i = 0; i < 200; i++) {
        snprintf(path, sizeof(path), "/mnt/dir%d", i);
        mkdir(path, 0700);
        stat(path, &st);
        if (st.st_ino == ino) {
            printf("stale:   %s has the number %lu now\n", path, (unsigned long)ino);
            snprintf(path, sizeof(path), "/mnt/dir%d/private", i);
            close(open(path, O_CREAT | O_WRONLY, 0600));
            return 1;
        }
    }
    printf("stale:   the number did not come again\n");
    return 0;
}

/** Keep the calling thread on the processor `cpu`. */
static void on(int cpu)
{
    cpu_set_t set;

    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    sched_setaffinity(0, sizeof(set), &set);
}

static void *add(void *arg)
{
    on(1);
    times[0] = now();
    wd = inotify_add_watch(in, "/mnt/raced", IN_ALL_EVENTS);
    times[1] = now();
    return arg;
}

/** Print the reports of the lock checker, where the kernel has it. */
static void checker(void)
{
    char line[256];
    FILE *f = fopen("/proc/lockdep_stats", "r");

    while (f && fgets(line, sizeof(line), f)) {
        if (strstr(line, "reports") || strstr(line, "lock-classes")) {
            printf("stale: lockdep_stats: %s", line);
        }
    }
}

int main(void)
{
    char path[64];
    struct stat st;
    pthread_t t;
    int fd;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mount("none", "/dev", "devtmpfs", 0, NULL);
    mount("none", "/proc", "proc", 0, NULL);
    if (mount("/dev/vda", "/mnt", "ext2", 0, NULL) && mount("/dev/disk0", "/mnt", "ext2", 0, NULL)) {
        printf("stale: no disk: %s\n", strerror(errno));
    }
    printf("stale: a file removed while it is open, watched, then closed\n");
    in = inotify_init1(IN_NONBLOCK);
    fd = open("/mnt/open", O_CREAT | O_RDWR, 0600);
    fstat(fd, &st);
    unlink("/mnt/open");
    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    printf("stale:   the watch is %d\n", inotify_add_watch(in, path, IN_ALL_EVENTS));
    close(fd);
    told(in, "after the last close");
    if (again(st.st_ino)) {
        printf("stale: %s\n", told(in, "after a write to the new file") ? "FAULT: told of another file" : "ok");
    }
    close(in);
    printf("stale: the same of a directory\n");
    in = inotify_init1(IN_NONBLOCK);
    mkdir("/mnt/dir", 0755);
    fd = open("/mnt/dir", O_RDONLY | O_DIRECTORY);
    fstat(fd, &st);
    rmdir("/mnt/dir");
    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    printf("stale:   the watch is %d\n", inotify_add_watch(in, path, IN_ALL_EVENTS));
    close(fd);
    told(in, "after the last close");
    if (again_dir(st.st_ino)) {
        printf("stale: %s\n", told(in, "after a file is made in the new directory") ? "FAULT: told of another directory" : "ok");
    }
    close(in);
    printf("stale: a file removed while its watch is being added\n");
    in = inotify_init1(IN_NONBLOCK);
    close(open("/mnt/raced", O_CREAT | O_RDWR, 0600));
    stat("/mnt/raced", &st);
    on(2);
    pthread_create(&t, NULL, add, NULL);
    while (!times[0] || now() < times[0] + 2000) {
    }
    times[2] = now();
    unlink("/mnt/raced");
    times[3] = now();
    pthread_join(t, NULL);
    printf("stale:   the add took %ld us; the removal began %ld us after it and took %ld us\n",
           times[1] - times[0], times[2] - times[0], times[3] - times[2]);
    printf("stale:   the watch is %d\n", wd);
    if (!(told(in, "after the removal") & IN_IGNORED) && wd > 0) {
        printf("stale:   the watch stays\n");
    }
    if (again(st.st_ino)) {
        printf("stale: %s\n", told(in, "after a write to the new file") ? "FAULT: told of another file" : "ok");
    }
    checker();
    printf("stale: done\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
