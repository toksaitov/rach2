/*
 * steps: the calls that make a mount in steps, on tmpfs, FAT, exFAT, an overlay
 * and /proc: what each answers, and the holds of the big lock it makes.
 *
 * Run as init by run.sh. Prints each call with its holds and their time, the
 * answers that differ from what is expected, and powers off.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define OPEN_TREE 428
#define MOVE      429
#define FSOPEN    430
#define FSCONFIG  431
#define FSMOUNT   432
#define FSPICK    433
#define SETATTR   442

static char text[1 << 18], message[300];
static int calls = -1, bad;

/* Make one call, print its holds, and compare its answer: `want` 0 for any
 * that is no error, or a negative errno. */
static long one(const char *what, int want, long nr, long a, long b, long c, long d, long e)
{
    unsigned n, count, wall, holds, us, held = 0, time = 0;
    char kind[16], line[64], *at;
    ssize_t got;
    long rc;

    snprintf(line, sizeof(line), "thread %d", (int)syscall(SYS_gettid));
    (void)!write(calls, line, strlen(line));
    rc = syscall(nr, a, b, c, d, e);
    rc = rc < 0 ? -errno : rc;
    got = pread(calls, text, sizeof(text) - 1, 0);
    text[got > 0 ? got : 0] = 0;
    for (at = strtok(text, "\n"); at; at = strtok(NULL, "\n")) {
        if (sscanf(at, "%15s %u %u %u %u %u", kind, &n, &count, &wall, &holds, &us) == 6 &&
            (long)n == nr) {
            held += holds;
            time += us;
        }
    }
    if (want ? rc != want : rc < 0) {
        bad++;
    }
    printf("steps: %-34s %2u holds %6u us, answer %ld%s\n", what, held, time, rc,
           (want ? rc != want : rc < 0) ? " UNEXPECTED" : "");
    return rc;
}

#define S(x) ((long)(x))

static int has(const char *path)
{
    return access(path, F_OK) == 0;
}

static void check(const char *what, int ok)
{
    if (!ok) {
        printf("steps: %s: UNEXPECTED\n", what);
        bad++;
    }
}

/* Make the file system `type` of `dev` at `at` in steps, look, change it, pick
 * it, copy it and end it. */
static void whole(const char *type, const char *dev, const char *at, const char *opt,
                  const char *value)
{
    uint64_t attr[4] = {1, 0, 0, 0};
    char name[64], f[64];
    int fs, m, t;

    snprintf(name, sizeof(name), "%s fsopen", type);
    fs = (int)one(name, 0, FSOPEN, S(type), 1, 0, 0, 0);
    snprintf(name, sizeof(name), "%s fsconfig source", type);
    one(name, 0, FSCONFIG, fs, 1, S("source"), S(dev), 0);
    if (opt) {
        snprintf(name, sizeof(name), "%s fsconfig %s", type, opt);
        one(name, 0, FSCONFIG, fs, value ? 1 : 0, S(opt), S(value), 0);
    }
    snprintf(name, sizeof(name), "%s fsconfig create", type);
    one(name, 0, FSCONFIG, fs, 6, 0, 0, 0);
    snprintf(name, sizeof(name), "%s fsmount", type);
    m = (int)one(name, 0, FSMOUNT, fs, 1, 0, 0, 0);
    snprintf(name, sizeof(name), "%s mount_setattr, no place", type);
    attr[0] = 2;
    one(name, 0, SETATTR, m, S(""), AT_EMPTY_PATH, S(attr), sizeof(attr));
    snprintf(name, sizeof(name), "%s move_mount", type);
    one(name, 0, MOVE, m, S(""), AT_FDCWD, S(at), 4);
    snprintf(f, sizeof(f), "%s/steps", at);
    if (strcmp(type, "proc") != 0) {
        check("a file there", close(open(f, O_CREAT | O_RDWR, 0644)) == 0 && has(f));
    }
    close(m);
    close(fs);
    snprintf(name, sizeof(name), "%s fspick", type);
    fs = (int)one(name, 0, FSPICK, AT_FDCWD, S(at), 1, 0, 0);
    if (strcmp(type, "tmpfs") == 0) {
        snprintf(name, sizeof(name), "%s fsconfig ro", type);
        one(name, 0, FSCONFIG, fs, 0, S("ro"), 0, 0);
        snprintf(name, sizeof(name), "%s fsconfig reconfigure", type);
        one(name, 0, FSCONFIG, fs, 7, 0, 0, 0);
        check("read-only now", unlink(f) != 0 && errno == EROFS);
        one("tmpfs fsconfig rw", 0, FSCONFIG, fs, 0, S("rw"), 0, 0);
        one("tmpfs fsconfig reconfigure", 0, FSCONFIG, fs, 7, 0, 0, 0);
    }
    snprintf(name, sizeof(name), "%s open_tree clone", type);
    t = (int)one(name, 0, OPEN_TREE, AT_FDCWD, S(at), 1 | O_CLOEXEC, 0, 0);
    snprintf(name, sizeof(name), "%s mount_setattr, a place", type);
    attr[0] = 1;
    one(name, 0, SETATTR, AT_FDCWD, S(at), 0, S(attr), sizeof(attr));
    snprintf(name, sizeof(name), "%s open_tree", type);
    m = (int)one(name, 0, OPEN_TREE, AT_FDCWD, S(at), O_CLOEXEC, 0, 0);
    close(m);
    snprintf(name, sizeof(name), "%s close of a tree", type);
    one(name, 0, SYS_close, t, 0, 0, 0, 0);
    close(fs);
    check("umount", umount(at) == 0);
    check("umount leaves nothing", strcmp(type, "proc") == 0 || !has(f));
}

/* A mount that is never given a place goes with its descriptor. */
static void unplaced(void)
{
    int fs = (int)syscall(FSOPEN, "vfat", 0), m, i;

    syscall(FSCONFIG, fs, 1, "source", "/dev/disk0", 0);
    check("create", syscall(FSCONFIG, fs, 6, 0, 0, 0) == 0);
    m = (int)syscall(FSMOUNT, fs, 0, 0);
    check("fsmount", m >= 0);
    check("the device is in use", mount("/dev/disk0", "/a", "vfat", 0, "") != 0);
    close(fs);
    one("vfat close of the only mount", 0, SYS_close, m, 0, 0, 0, 0);
    for (i = 0; i < 100 && mount("/dev/disk0", "/a", "vfat", 0, "") != 0; i++) {
        usleep(10000);
    }
    check("the device is free", umount("/a") == 0);
}

/* An overlay by steps, whose three options are texts. */
static void ovl(void)
{
    int fs = (int)one("overlay fsopen", 0, FSOPEN, S("overlay"), 1, 0, 0, 0), m;

    one("overlay fsconfig lowerdir", 0, FSCONFIG, fs, 1, S("lowerdir"), S("/e/l"), 0);
    one("overlay fsconfig upperdir", 0, FSCONFIG, fs, 1, S("upperdir"), S("/e/u"), 0);
    one("overlay fsconfig workdir", 0, FSCONFIG, fs, 1, S("workdir"), S("/e/w"), 0);
    one("overlay fsconfig create", 0, FSCONFIG, fs, 6, 0, 0, 0);
    m = (int)one("overlay fsmount", 0, FSMOUNT, fs, 1, 0, 0, 0);
    one("overlay move_mount", 0, MOVE, m, S(""), AT_FDCWD, S("/a"), 4);
    check("a file through it", close(open("/a/x", O_CREAT | O_RDWR, 0644)) == 0 && has("/e/u/x"));
    close(m);
    close(fs);
    check("umount overlay", umount("/a") == 0);
}

int main(void)
{
    int fs, d;

    mkdir("/g", 0755);
    mkdir("/a", 0755);
    mkdir("/a/b", 0755);
    mkdir("/e", 0755);
    mount("proc", "/proc", "proc", 0, "");
    mount("g", "/g", "debugfs", 0, "");
    calls = open("/g/bkl/calls", O_RDWR);
    check("bkl/calls", calls >= 0);
    whole("tmpfs", "t", "/a", "size", "1m");
    whole("vfat", "/dev/disk0", "/a", NULL, NULL);
    whole("exfat", "/dev/disk1", "/a", NULL, NULL);
    whole("proc", "p", "/a", NULL, NULL);
    mount("e", "/e", "tmpfs", 0, "");
    mkdir("/e/l", 0755);
    mkdir("/e/u", 0755);
    mkdir("/e/w", 0755);
    ovl();
    unplaced();
    d = open("/", O_RDONLY | O_DIRECTORY);
    fs = (int)syscall(FSOPEN, "tmpfs", 0);
    one("fsconfig, an option there is not", -EINVAL, FSCONFIG, fs, 1, S("nosuch"), S("1"), 0);
    one("a read of its message", 0, SYS_read, fs, S(message), 300, 0, 0);
    check("the message", message[0] == 'e');
    one("a read of none", -ENODATA, SYS_read, fs, S(message), 300, 0, 0);
    one("fspick of no root", -EINVAL, FSPICK, AT_FDCWD, S("/a/b"), 0, 0, 0);
    one("fspick from a descriptor", -EINVAL, FSPICK, d, S("a"), 0, 0, 0);
    one("fspick of nothing", -ENOENT, FSPICK, AT_FDCWD, S("/no"), 0, 0, 0);
    one("fspick of \".\"", 0, FSPICK, AT_FDCWD, S("."), 0, 0, 0);
    one("fspick, no path", 0, FSPICK, AT_FDCWD, S(""), 8, 0, 0);
    one("fsopen of no type", -ENODEV, FSOPEN, S("nosuch"), 0, 0, 0, 0);
    one("fsmount of a file", -EINVAL, FSMOUNT, d, 0, 0, 0, 0);
    one("fsmount of nothing made", -EINVAL, FSMOUNT, fs, 0, 0, 0, 0);
    one("move_mount of no mount", -EINVAL, MOVE, d, S("a/b"), AT_FDCWD, S("/a"), 0);
    one("close of a context", 0, SYS_close, fs, 0, 0, 0, 0);
    printf("steps: end, %d unexpected\n", bad);
    reboot(RB_POWER_OFF);
    return 0;
}
