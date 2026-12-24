/*
 * writes: one process makes a fixed row of changes of attributes and
 * sizes on an ext2, by path and by descriptor, some synced, so that two
 * kernels' logs of the disk's writes compare. Run as init; powers off.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <unistd.h>

static int bad;

static void must(const char *what, long rc)
{
    if (rc < 0) {
        printf("writes: %s: %s\n", what, strerror(errno));
        bad++;
    }
}

int main(void)
{
    static char data[300000];
    struct timespec t[2] = {{100, 0}, {200, 0}};
    struct statfs sf;
    char p[64], *m;
    int i, fd, round;

    memset(data, 'd', sizeof(data));
    mkdir("/e", 0755);
    must("mount", mount("/dev/disk0", "/e", "ext2", 0, ""));
    for (i = 0; i < 24; i++) {
        snprintf(p, sizeof(p), "/e/d%d", i % 4);
        mkdir(p, 0755);
        snprintf(p, sizeof(p), "/e/d%d/f%d", i % 4, i);
        fd = open(p, O_CREAT | O_RDWR, 0644);
        must("write", write(fd, data, 10000 * (i + 1)));
        close(fd);
    }
    sync();
    for (round = 0; round < 6; round++) {
        for (i = 0; i < 24; i++) {
            snprintf(p, sizeof(p), "/e/d%d/f%d", i % 4, i);
            must("chmod", chmod(p, round & 1 ? 04755 : 0600));
            must("chown", chown(p, round, i));
            must("utimensat", utimensat(AT_FDCWD, p, t, 0));
            must("truncate", truncate(p, (round * 7919 + i * 4099) % 200000));
            fd = open(p, O_RDWR);
            must("ftruncate", ftruncate(fd, (round * 4001 + i * 7001) % 150000));
            must("fchmod", fchmod(fd, 06755));
            must("fallocate", fallocate(fd, 0, i * 5000, 20000));
            must("fchown", fchown(fd, i, round));
            must("futimens", futimens(fd, NULL));
            if (i % 5 == round % 5) {
                must("fsync", fsync(fd));
            }
            if (i % 7 == round) {
                m = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                memset(m, 'm', 8192);
                must("truncate mapped", truncate(p, 4096));
                must("ftruncate mapped", ftruncate(fd, 12288));
                must("msync", msync(m, 8192, MS_SYNC));
                munmap(m, 8192);
            }
            must("fstatfs", fstatfs(fd, &sf));
            close(fd);
            snprintf(p, sizeof(p), "/e/d%d", i % 4);
            must("chmod of a directory", chmod(p, 0700 + round));
        }
        if (round & 1) {
            sync();
        }
    }
    must("umount", umount("/e"));
    printf("writes: end, %d failed\n", bad);
    reboot(RB_POWER_OFF);
    return 0;
}
