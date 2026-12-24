/*
 * writes: one process makes a fixed row of changes on the first root and on a
 * KRFFS volume: files written, cut, grown past their place, renamed and removed,
 * held ones among them, directories made and removed, times and attributes,
 * syncs, a full directory and an unmount, so that two kernels' logs of the
 * disks' requests compare. Run as init by run.sh with LOG=1, and with ROOT=disk
 * for a root on a disk; powers off.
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
#include <sys/vfs.h>
#include <unistd.h>

#define FILES 24

static int bad;
static char data[300000];

static void must(const char *what, long rc)
{
    if (rc < 0) {
        printf("writes: %s: %s\n", what, strerror(errno));
        bad++;
    }
}

static void set(const char *name, const char *value)
{
    char p[80];
    int fd;

    snprintf(p, sizeof(p), "/proc/sys/vm/%s", name);
    fd = open(p, O_WRONLY);
    must(name, write(fd, value, strlen(value)));
    close(fd);
}

static void name(char *p, const char *top, int i)
{
    sprintf(p, i % 3 == 0 ? "%s/d%d/F%d" : "%s/d%d/a longer name of file %d", top, i % 4, i);
}

static void row(const char *top)
{
    struct timespec t[2] = {{1000000000, 0}, {1100000000, 0}};
    struct statfs sf;
    char p[128], q[128];
    int i, fd, round;

    must("statfs", statfs(top, &sf));
    for (i = 0; i < 4; i++) {
        sprintf(p, "%s/d%d", top, i);
        must("mkdir", mkdir(p, 0755));
    }
    for (round = 0; round < 3; round++) {
        for (i = 0; i < FILES; i++) {
            name(p, top, i);
            fd = open(p, O_CREAT | O_RDWR, 0644);
            must("open", fd);
            must("pwrite", pwrite(fd, data, 2500 * (i + 1), round * 4099));
            if (i % 3 == round) {
                must("ftruncate", ftruncate(fd, (round * 7919 + i * 4099) % 100000));
            }
            if (i % 5 == round) {
                must("fsync", fsync(fd));
                must("futimens", futimens(fd, t));
            }
            if (i % 7 == round) {
                must("append", pwrite(fd, data, 100, lseek(fd, 0, SEEK_END)));
                must("hole", pwrite(fd, data, 10, lseek(fd, 0, SEEK_END) + 9000));
            }
            if (i % 11 == round) {
                must("fchmod", fchmod(fd, round & 1 ? 0755 : 0555));
                must("fchown", fchown(fd, round, i));
                must("fchmod", fchmod(fd, 0755));
            }
            if (i == 9) {
                must("unlink of a held file", unlink(p));
                must("write to it", pwrite(fd, data, 5000, 60000));
            }
            close(fd);
            if (i % 6 == 5) {
                sprintf(q, "%s/d%d/moved %d", top, (i + round) % 4, i);
                must("rename", rename(p, q));
                if (round & 1) {
                    must("rename back over nothing", rename(q, p));
                } else {
                    must("unlink", unlink(q));
                }
            }
        }
        sprintf(p, "%s/d%d/sub", top, round);
        must("mkdir", mkdir(p, 0755));
        if (round == 1) {
            must("rmdir", rmdir(p));
        }
        name(p, top, 1);
        name(q, top, 2);
        fd = open(q, O_RDWR);
        must("rename over a held file", rename(p, q));
        must("write to the one replaced", pwrite(fd, data, 30000, 1000));
        close(fd);
        sync();
    }
    sprintf(p, "%s/many", top);
    must("mkdir", mkdir(p, 0755));
    for (i = 0; i < 90; i++) {
        sprintf(p, "%s/many/one of the many files, number %d", top, i);
        fd = open(p, O_CREAT | O_WRONLY | O_EXCL, 0644);
        must("create", fd);
        must("write", write(fd, data, i * 10));
        close(fd);
    }
    for (i = 0; i < 90; i += 2) {
        sprintf(p, "%s/many/one of the many files, number %d", top, i);
        must("unlink", unlink(p));
    }
    sync();
}

int main(void)
{
    mkdir("/proc", 0755);
    mkdir("/dev", 0755);
    mkdir("/v", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    /* Only the program's own calls write. */
    set("dirty_writeback_centisecs", "0");
    set("dirty_ratio", "95");
    set("dirty_background_ratio", "90");
    memset(data, 'd', sizeof(data));
    row("/tmp");
    must("mount", mount("/dev/disk0", "/v", "krffs", 0, ""));
    row("/v");
    must("umount", umount("/v"));
    printf("writes: end, %d failed\n", bad);
    reboot(RB_POWER_OFF);
    return 0;
}
