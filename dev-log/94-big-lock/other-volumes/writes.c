/*
 * writes: one process makes a fixed row of changes on a FAT32 and an exFAT:
 * files written, cut, grown, renamed and removed, held ones among them,
 * directories made, moved and removed, times and attributes, syncs, a full
 * directory, a mapping and an unmount, so that two kernels' logs of the disks'
 * requests compare. Run as init by run.sh with LOG=1; powers off.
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
#include <sys/syscall.h>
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

static void name(char *p, const char *top, int i)
{
    if (i % 3 == 0) {
        sprintf(p, "%s/d%d/F%d.TXT", top, i % 4, i);
    } else {
        sprintf(p, "%s/d%d/a longer name of file %d.data", top, i % 4, i);
    }
}

static void row(const char *top)
{
    struct timespec t[2] = {{1000000000, 0}, {1100000000, 0}};
    struct statfs sf;
    char p[128], q[128], *m;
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
            must("pwrite", pwrite(fd, data, 3000 * (i + 1), round * 4099));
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
                must("fchmod", fchmod(fd, 0755));
            }
            if (i == 4 + round) {
                must("truncate", ftruncate(fd, 12288));
                m = mmap(NULL, 12288, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                if (m != MAP_FAILED) {
                    memset(m, 'm', 8192);
                    must("msync", msync(m, 12288, MS_SYNC));
                    munmap(m, 12288);
                }
            }
            if (i == 9) {
                must("unlink of a held file", unlink(p));
                must("write to it", pwrite(fd, data, 5000, 70000));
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
        sprintf(q, "%s/d%d/a subdirectory of round %d", top, round + 1, round);
        must("rename of a directory", rename(p, q));
        if (round == 1) {
            must("rmdir", rmdir(q));
        }
        name(p, top, 1);
        name(q, top, 2);
        must("exchange", syscall(SYS_renameat2, AT_FDCWD, p, AT_FDCWD, q, 2));
        must("rename over a file", rename(p, q));
        sync();
    }
    sprintf(p, "%s/many", top);
    must("mkdir", mkdir(p, 0755));
    for (i = 0; i < 90; i++) {
        sprintf(p, "%s/many/one of the many files, number %d", top, i);
        fd = open(p, O_CREAT | O_WRONLY | O_EXCL, 0644);
        must("create", fd);
        close(fd);
    }
    for (i = 0; i < 90; i += 2) {
        sprintf(p, "%s/many/one of the many files, number %d", top, i);
        must("unlink", unlink(p));
    }
}

int main(void)
{
    int fd;

    mkdir("/proc", 0755);
    mkdir("/a", 0755);
    mkdir("/b", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    fd = open("/proc/sys/vm/dirty_writeback_centisecs", O_WRONLY);
    must("the flusher", write(fd, "0", 1));
    close(fd);
    memset(data, 'd', sizeof(data));
    must("mount", mount("/dev/disk0", "/a", "vfat", 0, ""));
    must("mount", mount("/dev/disk1", "/b", "exfat", 0, ""));
    row("/a");
    row("/b");
    must("umount", umount("/a"));
    must("umount", umount("/b"));
    printf("writes: end, %d failed\n", bad);
    reboot(RB_POWER_OFF);
    return 0;
}
