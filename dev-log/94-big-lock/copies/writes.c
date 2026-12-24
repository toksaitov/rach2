/*
 * writes: a fixed row of copies, splices, advice and closes on an ext2, whose
 * requests to the disk two kernels must make alike. Run as init with an empty
 * ext2 as second disk, whose requests QEMU logs; powers off.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

static int bad;

static void must(const char *what, long rc)
{
    if (rc < 0) {
        printf("writes: %s: %s\n", what, strerror(errno));
        bad++;
    }
}

static int file(int i, int flags)
{
    char p[64];
    int fd;

    snprintf(p, sizeof(p), "/e/d%d/f%d", i % 4, i);
    fd = open(p, O_CREAT | O_RDWR | flags, 0644);
    must("open", fd);
    return fd;
}

int main(void)
{
    static char data[200000];
    int i, round, in, out, p[2];
    long long a, b;

    memset(data, 'd', sizeof(data));
    mkdir("/e", 0755);
    must("mount", mount("/dev/disk0", "/e", "ext2", 0, ""));
    for (i = 0; i < 4; i++) {
        char d[16];

        snprintf(d, sizeof(d), "/e/d%d", i);
        mkdir(d, 0755);
    }
    for (i = 0; i < 24; i++) {
        in = file(i, 0);
        must("write", write(in, data, 8000 * (i + 1)));
        close(in);
    }
    sync();
    pipe(p);
    for (round = 0; round < 6; round++) {
        for (i = 0; i < 24; i++) {
            struct iovec v = {data + i, 20000};
            char name[64];

            in = file(i, 0);
            out = file((i * 7 + round) % 24 == i ? (i + 1) % 24 : (i * 7 + round) % 24,
                       i % 6 == round ? O_SYNC : 0);
            a = round * 1000;
            b = round * 3000 + i * 500;
            must("copy", syscall(SYS_copy_file_range, in, &a, out, &b, 70000l, 0));
            must("copy at the offsets", syscall(SYS_copy_file_range, in, NULL, out, NULL, 5000l, 0));
            must("vmsplice", syscall(SYS_vmsplice, p[1], &v, 1l, 0));
            must("splice", splice(p[0], NULL, out, NULL, 20000, 0));
            must("advice", posix_fadvise(out, 0, 0, i % 6));
            must("readahead", readahead(in, 0, 50000));
            if (i % 5 == round % 5) {
                must("fsync", fsync(out));
            }
            dup2(in, 50), dup2(out, 51);
            close(in), close(out);
            must("close_range", syscall(436, 50, 60, 0));
            if (i % 8 == round) {
                snprintf(name, sizeof(name), "/e/d%d/f%d", i % 4, i);
                in = syscall(SYS_creat, name, 0600);
                must("creat", in);
                must("write", write(in, data, 30000));
                close(in);
            }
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
