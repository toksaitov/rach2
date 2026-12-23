/*
 * names-shared.c: as process 1 of a guest, processes that make, link, rename
 * and remove the same few names of one ext2 volume, beside mounts, renames of
 * the directories above them, and readers of the paths the kernel gives.
 *
 * Every call that makes a name fails when it is there, and every one that
 * removes a name fails when it is not, so for each name the makes less the
 * removals that succeeded are 1 when it is there at the end and 0 when it is
 * not. A name that is only ever replaced is found by every open and every
 * link. The place of a mount leads to it. names-shared.sh starts it.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define NAMES 12
#define DIRS 2
#define SECONDS 6
#define NOREPLACE 1
#define EXCHANGE 2

static struct shared {
    volatile int stop, hold, held;
    int failed;
    int made[DIRS][NAMES]; /* the makes less the removals that succeeded */
    long done[12], tried[12];
} *sh;

static void fail(const char *what, const char *name, long got)
{
    if (__sync_fetch_and_add(&sh->failed, 1) < 12) {
        printf("names-shared: %s: %s: %ld\n", what, name, got);
    }
}

static unsigned next(unsigned *r)
{
    *r = *r * 1103515245u + 12345;
    return *r >> 9;
}

static int ren2(const char *a, const char *b, int flags)
{
    return syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, b, flags);
}

/** Count call `kind`, which answered `rc`, and tell an errno that no order of
 * the calls can give. */
static int took(int kind, int rc, const char *name)
{
    int e = errno;

    __sync_fetch_and_add(&sh->tried[kind], 1);
    if (rc >= 0) {
        __sync_fetch_and_add(&sh->done[kind], 1);
        return 1;
    }
    if (e != EEXIST && e != ENOENT && e != EISDIR && e != ENOTDIR && e != ENOTEMPTY && e != EPERM &&
        e != ELOOP && !(e == EINVAL && kind == 7)) { /* ext2 has no exchange */
        fail("errno", name, kind * 1000 + e);
    }
    return 0;
}

/** Changes of the shared names, by absolute and by relative paths. */
static void changer(int me)
{
    unsigned r = me * 7919 + 13;
    char a[64], b[64], keep[64];
    int fd;

    sprintf(keep, "/mnt/keep%d", me);
    close(open(keep, O_CREAT | O_WRONLY, 0644));
    if (chdir(me % 2 ? "/mnt" : "/mnt/d0")) {
        fail("chdir", "", errno);
    }
    while (!sh->stop) {
        int d = next(&r) % DIRS, n = next(&r) % NAMES, d2 = next(&r) % DIRS, m = next(&r) % NAMES;
        const char *front = next(&r) % 2 ? "/mnt" : me % 2 ? "." : "..";

        sprintf(a, "%s/d%d/n%d", front, d, n);
        sprintf(b, "%s/d%d/n%d", front, d2, m);
        switch (next(&r) % 9) {
        case 0:
        case 1:
            fd = open(a, O_CREAT | O_EXCL | O_RDWR, 0644);
            if (took(0, fd, a)) {
                __sync_fetch_and_add(&sh->made[d][n], 1);
                if (write(fd, "x", 1) != 1) {
                    fail("write", a, errno);
                }
                close(fd);
            }
            break;
        case 2:
            if (took(1, link(keep, a), a)) {
                __sync_fetch_and_add(&sh->made[d][n], 1);
            }
            break;
        case 3:
            if (took(2, symlink("nowhere", a), a)) {
                __sync_fetch_and_add(&sh->made[d][n], 1);
            }
            break;
        case 4:
            if (took(3, mkdir(a, 0755), a)) {
                __sync_fetch_and_add(&sh->made[d][n], 1);
            }
            break;
        case 5:
            if ((d != d2 || n != m) && took(4, ren2(a, b, NOREPLACE), a)) {
                __sync_fetch_and_add(&sh->made[d][n], -1);
                __sync_fetch_and_add(&sh->made[d2][m], 1);
            }
            break;
        case 6:
            if (took(5, unlink(a), a)) {
                __sync_fetch_and_add(&sh->made[d][n], -1);
            }
            break;
        case 7:
            if (took(6, rmdir(a), a)) {
                __sync_fetch_and_add(&sh->made[d][n], -1);
            }
            break;
        default:
            (void)took(7, ren2(a, b, EXCHANGE), a);
            break;
        }
    }
}

/** Replace /mnt/r/target by a rename, over and over. */
static void replacer(void)
{
    int fd;

    while (!sh->stop) {
        fd = open("/mnt/r/new", O_CREAT | O_EXCL | O_WRONLY, 0644);
        if (fd < 0 || write(fd, "whole", 5) != 5) {
            fail("make new", "", errno);
        }
        close(fd);
        if (took(8, rename("/mnt/r/new", "/mnt/r/target"), "replace") == 0) {
            fail("replace", "", errno);
        }
    }
}

/** Find the target at every try, whole, and give it names of its own. */
static void finder(int me)
{
    char b[16], mine[64], place[PATH_MAX], fdname[64];
    int fd, n;

    sprintf(mine, "/mnt/r/mine%d", me);
    while (!sh->stop) {
        fd = open("/mnt/r/target", me % 2 ? O_RDONLY : O_RDONLY | O_CREAT, 0644);
        n = fd < 0 ? -errno : read(fd, b, sizeof(b));
        if (n != 5) {
            fail("the target", "read", n);
        }
        sprintf(fdname, "/proc/self/fd/%d", fd);
        n = readlink(fdname, place, sizeof(place) - 1);
        place[n < 0 ? 0 : n] = 0;
        if (strcmp(place, "/mnt/r/target") && strcmp(place, "/mnt/r/target (deleted)") &&
            strncmp(place, "/mnt/r/mine", 11)) {
            fail("a descriptor's name", place, n);
        }
        close(fd);
        if (took(9, link("/mnt/r/target", mine), mine) == 0) {
            fail("link of the target", mine, errno);
        } else if (unlink(mine)) {
            fail("unlink", mine, errno);
        }
    }
}

/** Move the directory above a mount to and fro, but not while `hold` is set. */
static void mover(void)
{
    int at = 0;

    while (!sh->stop) {
        if (sh->hold) {
            sh->held = 1;
            while (sh->hold && !sh->stop) {
                sched_yield();
            }
            sh->held = 0;
        }
        if (took(10, rename(at ? "/mnt/p1" : "/mnt/p0", at ? "/mnt/p0" : "/mnt/p1"), "move") == 0) {
            fail("move", at ? "p1" : "p0", errno);
        }
        at = !at;
    }
}

/** The place /proc/mounts gives the tmpfs from `source`, into `place`. */
static int place_of(const char *source, char *place)
{
    static char text[16384];
    int fd = open("/proc/mounts", O_RDONLY), n = 0, k;
    char *l;
    size_t len = strlen(source);

    while ((k = read(fd, text + n, sizeof(text) - 1 - n)) > 0) {
        n += k;
    }
    close(fd);
    text[n] = 0;
    for (l = strtok(text, "\n"); l; l = strtok(NULL, "\n")) {
        if (!strncmp(l, source, len) && l[len] == ' ') {
            sscanf(l + len + 1, "%s", place);
            return 1;
        }
    }
    return 0;
}

/** Mount in the directory that moves, and find the mount at its place. */
static void mounter(void)
{
    char place[PATH_MAX], file[PATH_MAX + 8];
    struct stat st;
    int i = 0;

    while (!sh->stop) {
        if (took(11, mount("moved", i++ % 2 ? "/mnt/p0/m" : "/mnt/p1/m", "tmpfs", 0, "size=64k"),
                 "mount") == 0) {
            continue;
        }
        if (rmdir("/mnt/p0/m") == 0 || rmdir("/mnt/p1/m") == 0) {
            fail("rmdir of a mount point", "", 0);
        }
        sh->hold = 1;
        while (!sh->held && !sh->stop) {
            sched_yield();
        }
        if (sh->stop) {
            break;
        }
        if (!place_of("moved", place)) {
            fail("no place", "", 0);
            strcpy(place, "/mnt/p0/m");
        }
        sprintf(file, "%s/f", place);
        close(open(file, O_CREAT | O_WRONLY, 0644));
        if (stat(place, &st) || umount(place)) {
            fail("the place of the mount", place, errno);
            umount("/mnt/p0/m");
            umount("/mnt/p1/m");
        }
        sh->hold = 0;
    }
    sh->hold = 0;
}

/** Make and remove a directory that others try to mount over. */
static void rmdirer(void)
{
    while (!sh->stop) {
        if (mkdir("/mnt/q", 0755) && errno != EEXIST) {
            fail("mkdir", "q", errno);
        }
        if (rmdir("/mnt/q") && errno != EBUSY) {
            fail("rmdir", "q", errno);
        }
    }
}

static void coverer(void)
{
    while (!sh->stop) {
        if (mount("over", "/mnt/q", "tmpfs", 0, "size=64k") == 0) {
            if (umount("/mnt/q")) {
                fail("umount", "q", errno);
            }
        } else if (errno != ENOENT) {
            fail("mount", "q", errno);
        }
    }
}

int main(void)
{
    const char *kinds[] = {"create", "link", "symlink", "mkdir", "rename", "unlink", "rmdir",
                           "exchange", "replace", "link of target", "move", "mount"};
    char name[64];
    struct stat st;
    int i, j;

    mkdir("/dev", 0755);
    mount("none", "/dev", "devtmpfs", 0, NULL);
    i = open("/dev/console", O_RDWR);
    if (i >= 0) {
        dup2(i, 1);
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (mount("/dev/disk0", "/mnt", "ext2", 0, NULL) || mkdir("/mnt/d0", 0755) ||
        mkdir("/mnt/d1", 0755) || mkdir("/mnt/r", 0755) || mkdir("/mnt/p0", 0755) ||
        mkdir("/mnt/p0/m", 0755)) {
        printf("names-shared: volume: %s\n", strerror(errno));
        reboot(RB_POWER_OFF);
    }
    i = open("/mnt/r/target", O_CREAT | O_WRONLY, 0644);
    write(i, "whole", 5);
    close(i);
    for (i = 0; i < 11; i++) {
        if (fork() == 0) {
            i < 4 ? changer(i)
            : i == 4 ? replacer()
            : i < 7  ? finder(i)
            : i == 7 ? mover()
            : i == 8 ? mounter()
            : i == 9 ? rmdirer()
                     : coverer();
            _exit(0);
        }
    }
    sleep(SECONDS);
    sh->stop = 1;
    while (wait(NULL) > 0) {
    }
    for (i = 0; i < DIRS; i++) {
        for (j = 0; j < NAMES; j++) {
            sprintf(name, "/mnt/d%d/n%d", i, j);
            if ((lstat(name, &st) == 0) != sh->made[i][j]) {
                fail("makes less removals", name, sh->made[i][j]);
            }
        }
    }
    umount("/mnt/p0/m"); /* what the mounter left when it was stopped */
    umount("/mnt/p1/m");
    if (umount("/mnt")) {
        fail("umount", "/mnt", errno);
    }
    for (i = 0; i < 12; i++) {
        printf("names-shared: %s: %ld of %ld\n", kinds[i], sh->done[i], sh->tried[i]);
    }
    printf("names-shared: done: failed %d\n", sh->failed);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
