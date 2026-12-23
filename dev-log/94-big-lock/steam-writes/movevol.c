/*
 * movevol.c: an init that moves files to a second volume, each by a copy and a
 * removal, while another process unmounts that volume, and says what it moved.
 * The host ends the machine and looks for every file on either volume.
 * `refused`: a file is open there, so each umount fails. `real`:
 * each succeeds, and the volume is mounted again. `slow`: one file of 24 MiB,
 * and the removal comes while the unmount writes it.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const char *dev = "/dev/disk1";
static char block[1 << 20];

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static int put(const char *path, int len)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644), rc = -1;

    if (fd >= 0) {
        rc = write(fd, block, len) == len ? 0 : -1;
        close(fd);
    }
    return rc;
}

static void moves(int secs)
{
    char from[64], to[64];
    int i, n = 4000, moved = 0, failed = 0, lost = 0;
    double t0, worst = 0;

    mkdir("/mnt/s", 0755);
    for (i = 0; i < n; i++) {
        snprintf(from, sizeof(from), "/mnt/s/%04d", i);
        put(from, 5000);
    }
    sync();
    printf("ready\n");
    for (t0 = now(), i = 0; i < n && now() - t0 < secs; i++) {
        double t;

        snprintf(from, sizeof(from), "/mnt/s/%04d", i);
        snprintf(to, sizeof(to), "/mnt/two/%04d", i);
        if (put(to, 5000) != 0) {
            if (failed++ < 3)
                printf("copy %s: %s\n", to, strerror(errno));
            continue;
        }
        t = now();
        if (unlink(from) != 0) {
            printf("unlink %s: %s\n", from, strerror(errno));
            lost++;
        } else {
            moved++;
        }
        if (now() - t > worst)
            worst = now() - t;
    }
    printf("moved %d, copies refused %d, removals failed %d, longest removal %.1f ms\n", moved, failed, lost,
           worst * 1e3);
}

int main(void)
{
    char line[512] = "";
    int i, fd, refused = 0, done = 0, up = 0;
    pid_t pid;

    memset(block, 'm', sizeof(block));
    mkdir("/dev", 0755);
    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, 0);
    mount("dev", "/dev", "devtmpfs", 0, 0);
    mkdir("/mnt", 0755);
    for (i = 0; i < 100 && mount("/dev/disk0", "/mnt", "ext2", 0, 0) != 0; i++)
        usleep(50000);
    mkdir("/mnt/two", 0755);
    if (mount(dev, "/mnt/two", "ext2", 0, 0) != 0)
        printf("movevol: %s: %s\n", dev, strerror(errno));
    fd = open("/proc/cmdline", O_RDONLY);
    read(fd, line, sizeof(line) - 1);
    close(fd);
    setvbuf(stdout, 0, _IOLBF, 0);
    if (strstr(line, "slow")) {
        double t;

        fd = open("/mnt/big", O_WRONLY | O_CREAT, 0644);
        for (i = 0; i < 24; i++)
            write(fd, block, sizeof(block));
        close(fd);
        sync();
        fd = open("/mnt/two/big", O_WRONLY | O_CREAT, 0644);
        for (i = 0; i < 24; i++)
            write(fd, block, sizeof(block));
        close(fd);
        pid = fork();
        if (pid == 0) {
            t = now();
            i = umount("/mnt/two");
            printf("umount: %d after %.0f ms\n", i, (now() - t) * 1e3);
            _exit(0);
        }
        usleep(100000);
        t = now();
        i = unlink("/mnt/big");
        printf("removal: %d after %.0f ms\n", i, (now() - t) * 1e3);
        printf("cut\n");
        for (;;)
            pause();
    }
    if (strstr(line, "refused") && open("/mnt/two/hold", O_WRONLY | O_CREAT, 0644) < 0)
        printf("movevol: hold: %s\n", strerror(errno));
    pid = fork();
    if (pid == 0) {
        moves(20);
        _exit(0);
    }
    for (;;) {
        if (waitpid(pid, 0, WNOHANG) == pid)
            break;
        if (umount("/mnt/two") == 0) {
            done++;
            if (mount(dev, "/mnt/two", "ext2", 0, 0) == 0)
                up++;
        } else {
            refused++;
        }
        if ((done + refused) % 256 == 0)
            printf("umounts %d, refused %d\n", done, refused);
        sched_yield();
    }
    printf("umounts %d, refused %d, mounted again %d\n", done, refused, up);
    printf("cut\n");
    for (;;)
        pause();
}
