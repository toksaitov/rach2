/*
 * dirs.c: as process 1 of a guest, what inotify tells a watch on a directory
 * of the opens and closes of the directories in it, by each kind of name.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int in;

static void told(const char *what)
{
    char buf[4096] __attribute__((aligned(8)));
    ssize_t n = read(in, buf, sizeof(buf)), at = 0;

    printf("dirs: %s:", what);
    while (at < n) {
        struct inotify_event *e = (void *)(buf + at);

        printf(" wd%d %x %s", e->wd, e->mask, e->len ? e->name : "-");
        at += sizeof(*e) + e->len;
    }
    printf("\n");
}

static void one(int at, const char *name, int flags)
{
    int fd = openat(at, name, O_RDONLY | flags);

    if (fd >= 0) {
        close(fd);
    }
    printf("dirs: %s %s\n", name, fd >= 0 ? "opened" : "not opened");
    told(name);
}

int main(void)
{
    struct timespec a, b;
    int fd, i;

    mkdir("/dev", 0755);
    mkdir("/mnt", 0755);
    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    fd = open("/dev/console", O_RDWR);
    dup2(fd, 1);
    if (mount("/dev/vda", "/mnt", "ext2", 0, NULL) != 0 && mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0 && mount("/dev/disk1", "/mnt", "ext2", 0, NULL) != 0) {
        mount("tmpfs", "/mnt", "tmpfs", 0, NULL);
    }
    mkdir("/mnt/w", 0755);
    mkdir("/mnt/w/sub", 0755);
    mkdir("/mnt/w/sub/in", 0755);
    mkdir("/mnt/b", 0755);
    symlink("w/sub", "/mnt/link");
    mount("/mnt/w/sub", "/mnt/b", NULL, MS_BIND, NULL);
    in = inotify_init1(IN_NONBLOCK);
    inotify_add_watch(in, "/mnt/w", IN_OPEN | IN_CLOSE);
    one(AT_FDCWD, "/mnt/w/sub", 0);
    one(AT_FDCWD, "/mnt/w/sub", O_DIRECTORY);
    one(AT_FDCWD, "/mnt/w/sub/", 0);
    one(AT_FDCWD, "/mnt/w/sub/.", 0);
    one(AT_FDCWD, "/mnt/w/sub/in/..", 0);
    one(AT_FDCWD, "/mnt/link", 0);
    one(AT_FDCWD, "/mnt/b", 0);
    one(AT_FDCWD, "/mnt/b/in", 0);
    one(AT_FDCWD, "/mnt/w", 0);
    one(AT_FDCWD, "/mnt", 0);
    fd = open("/mnt/w/sub", O_RDONLY);
    told("held");
    rename("/mnt/w/sub", "/mnt/w/new");
    one(fd, ".", 0);
    one(AT_FDCWD, "/mnt/w/new", 0);
    close(fd);
    told("the close after a rename");
    fd = open("/mnt/w", O_RDONLY);
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (i = 0; i < 20000; i++) {
        close(openat(fd, "../w/new", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    }
    clock_gettime(CLOCK_MONOTONIC, &b);
    printf("dirs: ns %ld for an open and a close of a directory below a watch\n", ((b.tv_sec - a.tv_sec) * 1000000000L + b.tv_nsec - a.tv_nsec) / 20000);
    close(in);
    in = inotify_init1(IN_NONBLOCK);
    inotify_add_watch(in, "/mnt/b", IN_CREATE);
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (i = 0; i < 20000; i++) {
        close(open("/mnt/w/new/in", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    }
    clock_gettime(CLOCK_MONOTONIC, &b);
    printf("dirs: ns %ld with a watch elsewhere on the mount\n", ((b.tv_sec - a.tv_sec) * 1000000000L + b.tv_nsec - a.tv_nsec) / 20000);
    printf("dirs: done\n");
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    for (;;) {
        pause();
    }
}
