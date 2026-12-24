/*
 * writes: one process leaves dirty files, attributes and mapped pages on an
 * ext2, and on one inside a file of it over a loop device, for the kernel's
 * own threads to write, so that two kernels' logs of the disk's requests
 * compare. Run as init by writes.sh; powers off.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int bad;
static long written;
static char data[300000];

static void must(const char *what, long rc)
{
    if (rc < 0) {
        printf("writes: %s: %s\n", what, strerror(errno));
        bad++;
    }
}

static void put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY);

    must(path, fd < 0 ? -1 : write(fd, text, strlen(text)));
    close(fd);
}

/* The kilobytes the disk has been given to write, by /proc/diskstats. */
static long disk_written(void)
{
    char line[256];
    long sectors, n = -1;
    FILE *f = fopen("/proc/diskstats", "r");

    while (f && n < 0 && fgets(line, sizeof(line), f)) {
        if (sscanf(line, " %*d %*d disk0 %*d %*d %*d %*d %*d %*d %ld", &sectors) == 1) {
            n = sectors / 2;
        }
    }
    must("/proc/diskstats", f ? fclose(f) : -1);
    must("the disk's line", n);
    return n;
}

/* Have the flusher write what is dirty, and stop it again. */
static void flusher(void)
{
    struct timespec t = {0, 900000000};
    long before = disk_written();

    put("/proc/sys/vm/dirty_writeback_centisecs", "20");
    nanosleep(&t, NULL);
    put("/proc/sys/vm/dirty_writeback_centisecs", "0");
    t.tv_nsec = 100000000;
    nanosleep(&t, NULL);
    written += disk_written() - before;
}

/* One round of changes below `top`, left dirty but for a sync of one file. */
static void changes(const char *top, int round, int files)
{
    char p[64], *m;
    int i, fd;

    for (i = 0; i < files; i++) {
        snprintf(p, sizeof(p), "%s/d%d", top, i % 4);
        mkdir(p, 0755);
        snprintf(p, sizeof(p), "%s/d%d/f%d", top, i % 4, i);
        fd = open(p, O_CREAT | O_RDWR, 0644);
        must("write", pwrite(fd, data, 3000 * (i + 1), round * 4099));
        if (i % 3 == 0) {
            must("ftruncate", ftruncate(fd, 40000 + round * 1000));
            m = mmap(NULL, 32768, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            memset(m + 4096 * (round % 8), 'a' + round, 4096);
            munmap(m, 32768);
        }
        if (i % 4 == 1) {
            must("fchmod", fchmod(fd, 0600 + round));
        }
        if (i == round) {
            must("fsync", fsync(fd));
        }
        close(fd);
        if (i % 6 == 5 && round & 1) {
            must("unlink", unlink(p));
        }
    }
}

static void copy(const char *from, const char *to)
{
    int a = open(from, O_RDONLY), b = open(to, O_CREAT | O_RDWR, 0644), n;

    while ((n = read(a, data, sizeof(data))) > 0) {
        must("copy", write(b, data, n));
    }
    must("copy", n);
    close(a);
    close(b);
}

int main(void)
{
    int round, loop, image;

    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    put("/proc/sys/vm/dirty_writeback_centisecs", "0");
    put("/proc/sys/vm/dirty_expire_centisecs", "10");
    mkdir("/e", 0755);
    mkdir("/l", 0755);
    must("mount", mount("/dev/disk0", "/e", "ext2", 0, ""));
    copy("/image", "/e/image");
    memset(data, 'd', sizeof(data));
    sync();
    flusher();
    for (round = 0; round < 5; round++) {
        changes("/e", round, 24);
        flusher();
    }
    image = open("/e/image", O_RDWR);
    loop = open("/dev/loop0", O_RDWR);
    must("LOOP_SET_FD", ioctl(loop, 0x4C00, image));
    must("mount of the loop device", mount("/dev/loop0", "/l", "ext2", 0, ""));
    for (round = 0; round < 3; round++) {
        changes("/l", round, 8);
        flusher();
    }
    must("umount", umount("/l"));
    must("LOOP_CLR_FD", ioctl(loop, 0x4C01, 0));
    close(loop);
    close(image);
    must("umount", umount("/e"));
    printf("writes: end, %d failed, %ld of %ld kB written by the threads\n", bad, written,
           disk_written());
    reboot(RB_POWER_OFF);
    return 0;
}
