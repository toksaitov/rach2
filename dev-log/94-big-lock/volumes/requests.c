/*
 * requests: mounts, remounts, writes, syncs and unmounts of an ext2, a FAT32 and
 * an exFAT volume, one after another, with changes through a mapping on the
 * ext2, and a power off with the ext2 mounted, so that the logs two kernels
 * leave of their disks' requests compare. The flusher is stopped, so that
 * nothing writes but the calls. Run as init by guest.py with LOG; powers off.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <unistd.h>

static int bad;
static char data[70000];

static void must(const char *what, long rc)
{
    if (rc < 0) {
        printf("requests: %s: %s\n", what, strerror(errno));
        bad++;
    }
}

static void put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY);

    must(path, fd < 0 ? -1 : write(fd, text, strlen(text)));
    close(fd);
}

static void files(const char *top, int round, int maps)
{
    char p[64], q[64], *map;
    int i, fd;

    snprintf(p, sizeof(p), "%s/d%d", top, round);
    must("mkdir", mkdir(p, 0755));
    for (i = 0; i < 6; i++) {
        snprintf(p, sizeof(p), "%s/d%d/f%d", top, round, i);
        fd = open(p, O_CREAT | O_RDWR, 0644);
        must("write", write(fd, data, 9000 * (i + 1)));
        if (i == 2) {
            must("fsync", fsync(fd));
        }
        close(fd);
    }
    snprintf(p, sizeof(p), "%s/d%d/m", top, round);
    fd = open(p, O_CREAT | O_RDWR, 0644);
    must("write", write(fd, data, 20000));
    map = maps ? mmap(NULL, 20000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : NULL;
    must("mmap", map == MAP_FAILED ? -1 : 0);
    if (map && map != MAP_FAILED) {
        memset(map + 5000, 'm', 9000);
        munmap(map, 20000);
    }
    close(fd);
    snprintf(p, sizeof(p), "%s/d%d/f5", top, round);
    snprintf(q, sizeof(q), "%s/d%d/g", top, round);
    must("rename", rename(p, q));
    snprintf(p, sizeof(p), "%s/d%d/f0", top, round);
    must("unlink", unlink(p));
}

int main(void)
{
    static const struct { const char *dev, *type; int changes; } v[] = {
        {"/dev/disk2", "ext2", 1}, {"/dev/disk3", "vfat", 0}, {"/dev/disk5", "exfat", 0}};
    int i, round;

    mkdir("/e", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    put("/proc/sys/vm/dirty_writeback_centisecs", "0");
    memset(data, 'd', sizeof(data));
    for (i = 0; i < 3; i++) {
        for (round = 0; round < 3; round++) {
            must("mount", mount(v[i].dev, "/e", v[i].type, 0, ""));
            files("/e", round, v[i].changes);
            if (v[i].changes) {
                must("remount ro", mount(NULL, "/e", NULL, MS_REMOUNT | MS_RDONLY, ""));
                must("remount rw", mount(NULL, "/e", NULL, MS_REMOUNT, ""));
                must("remount sync", mount(NULL, "/e", NULL, MS_REMOUNT | MS_SYNCHRONOUS, ""));
                files("/e", 10 + round, v[i].changes);
                must("remount back", mount(NULL, "/e", NULL, MS_REMOUNT, ""));
            }
            files("/e", 20 + round, v[i].changes);
            if (round == 1) {
                sync();
            }
            must("umount", umount("/e"));
        }
    }
    must("mount", mount("/dev/disk2", "/e", "ext2", 0, ""));
    files("/e", 40, 1);
    printf("requests: end, %d failed\n", bad);
    reboot(RB_POWER_OFF);
    return 0;
}
