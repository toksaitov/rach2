/*
 * syncs: four processes make, move, cut and remove files on the first root and
 * on a KRFFS volume while two others call sync, syncfs and fsync, and a last one
 * mounts and unmounts the volume a second time, for four seconds; every file
 * that stays has its bytes. Run as init by run.sh with ROOT=disk and LOG=1,
 * which checks both volumes after it; powers off.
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
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile long *n; /* 0 changes, 1 syncs, 2 unmounts, 3 faults, 4 steps of the mounter */

static long now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void fault(const char *what, int who, int i)
{
    printf("syncs: FAULT %s: writer %d, turn %d: %s\n", what, who, i, strerror(errno));
    __sync_fetch_and_add(&n[3], 1);
}

static void writer(int who, long end)
{
    const char *top = who & 1 ? "/v" : "/t";
    static char b[9000], r[9000];
    char p[64], q[64];
    int i, fd, k;

    for (i = 0; now() < end; i++) {
        long before = n[4];
        int size = 100 + (i * 733 + who * 97) % 8000;

        sprintf(p, "%s/w%d.%d", top, who, i % 7);
        sprintf(q, "%s/m%d.%d", top, who, i % 5);
        memset(b, 'a' + (i + who) % 26, sizeof(b));
        fd = open(p, O_CREAT | O_TRUNC | O_RDWR, 0644);
        if (fd < 0 || write(fd, b, size) != size) {
            fault("write", who, i);
        }
        if (rename(p, q) != 0 && (n[4] == before || errno != ENOENT)) {
            fault("rename", who, i); /* but of a file made below an unmount */
        }
        k = (int)pread(fd, r, sizeof(r), 0);
        if (k != size || memcmp(b, r, size) != 0) {
            fault("read", who, i);
        }
        if (i % 3 == 0 && unlink(q) != 0 && (n[4] == before || errno != ENOENT)) {
            fault("unlink", who, i);
        }
        if (i % 4 == 0 && ftruncate(fd, size + 3000) != 0) {
            fault("ftruncate", who, i);
        }
        close(fd);
        __sync_fetch_and_add(&n[0], 1);
    }
}

static void syncer(int who, long end)
{
    int i, fd;

    for (i = 0; now() < end; i++) {
        fd = open(i & 1 ? "/v" : "/t", O_RDONLY | O_DIRECTORY);
        sync();
        if (fd < 0 || syncfs(fd) != 0 || fsync(fd) != 0) {
            fault("sync", who, i);
        }
        close(fd);
        __sync_fetch_and_add(&n[1], 1);
    }
}

static void mounter(long end)
{
    int i;

    for (i = 0; now() < end; i++) {
        if (mount("/v", "/w", NULL, MS_BIND, NULL) != 0 || umount("/w") != 0) {
            fault("bind", 9, i);
        }
        __sync_fetch_and_add(&n[4], 1);
        if (umount("/v") == 0) { /* no writer has a file open */
            __sync_fetch_and_add(&n[2], 1);
            if (mount("/dev/disk0", "/v", "krffs", 0, "") != 0) {
                fault("mount", 9, i);
            }
            __sync_fetch_and_add(&n[4], 1);
        }
        usleep(3000);
    }
}

int main(void)
{
    long end;
    int i;

    mkdir("/dev", 0755);
    mkdir("/t", 0755);
    mkdir("/v", 0755);
    mkdir("/w", 0755);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    n = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (mount("/dev/disk0", "/v", "krffs", 0, "") != 0) {
        fault("mount", 9, -1);
    }
    end = now() + 4000;
    for (i = 0; i < 7; i++) {
        if (fork() == 0) {
            if (i < 4) {
                writer(i, end);
            } else if (i < 6) {
                syncer(i, end);
            } else {
                mounter(end);
            }
            _exit(0);
        }
    }
    while (wait(NULL) > 0) {
    }
    umount("/v");
    printf("syncs: %ld changes, %ld syncs, %ld unmounts, %ld faults\n", n[0], n[1], n[2], n[3]);
    reboot(RB_POWER_OFF);
    return 0;
}
