/*
 * parents.c: the `..` of a removed directory whose parent is removed too, on an
 * ext2, an ext3 and an ext4 volume, as process 1 of a guest of Rach2 or Linux.
 *
 * Each line is `PARENTS VOLUME ROW: ANSWER`, the same on both. The last row of a
 * volume leaves two removed directories to a third that is held, and then the
 * power is cut: the guest says `PARENTS cut` and waits for its end. With
 * `p.after` on the kernel's line it only mounts and unmounts the volumes, which
 * frees what the cut left. parents.py starts it and judges.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define DEEP    150 /* the directories of the long row */
#define HOLDERS 3   /* the processes of the load that make rows */
#define ROW     6   /* and the directories of each */
#define SECONDS 4   /* of the load */

static const char *volumes[] = {"ext2", "ext3", "ext4"};
static const char *vol;

static void say(const char *row, const char *answer)
{
    printf("PARENTS %s %s: %s\n", vol, row, answer);
}

/** The word for `ok`, or the errno of what failed. */
static const char *was(int ok)
{
    return ok ? "ok" : strerror(errno);
}

/** Whether `..` of `fd` is the directory `want` with `links` links. */
static const char *up_is(int fd, const struct stat *want, unsigned links)
{
    struct stat st;

    if (fstatat(fd, "..", &st, 0) != 0) {
        return strerror(errno);
    }
    return st.st_ino != want->st_ino ? "another" : st.st_nlink != links ? "links" : "ok";
}

static struct statfs begun;

/** Whether the volume has the free inodes and blocks it began with. */
static const char *all_free(void)
{
    static char text[80];
    struct statfs now;

    sync();
    statfs(".", &now);
    if (now.f_ffree == begun.f_ffree && now.f_bfree == begun.f_bfree) {
        return "ok";
    }
    snprintf(text, sizeof(text), "%ld inodes and %ld blocks lost",
             (long)(begun.f_ffree - now.f_ffree), (long)(begun.f_bfree - now.f_bfree));
    return text;
}

static int dir_open(const char *path)
{
    return open(path, O_RDONLY | O_DIRECTORY);
}

/** Two directories, the inner removed by rmdir or, with `over`, by a rename. */
static void rows(const char *mnt, int over)
{
    struct stat up, top;
    char text[256];
    int fd, dir;

    stat(".", &top);
    mkdir("up", 0755);
    mkdir("up/in", 0755);
    stat("up", &up);
    fd = dir_open("up/in");
    if (over) {
        mkdir("up/from", 0755);
        say("the rename over it", was(rename("up/from", "up/in") == 0));
    }
    say("the inner removed", was(rmdir("up/in") == 0));
    say("its ..", up_is(fd, &up, 2));
    say("the outer removed", was(rmdir("up") == 0));
    say("its .. now", up_is(fd, &up, 0));
    dir = openat(fd, "..", O_RDONLY | O_DIRECTORY);
    say("an open of it", was(dir >= 0));
    say("and its own ..", dir < 0 ? "-" : up_is(dir, &top, top.st_nlink));
    say("a name made in it", was(dir >= 0 && mkdirat(dir, "x", 0755) == 0));
    say("a list of it", was(dir >= 0 && syscall(SYS_getdents64, dir, text, sizeof(text)) >= 0));
    close(dir);
    say("../..", was(fstatat(fd, "../..", &up, 0) == 0 && up.st_ino == top.st_ino));
    fchdir(fd);
    say("chdir ..", was(chdir("..") == 0));
    say("getcwd there", was(syscall(SYS_getcwd, text, sizeof(text)) > 0));
    chdir(mnt);
    fchdir(fd);
    chdir("..");
    say("chdir .. again", was(chdir("..") == 0 && syscall(SYS_getcwd, text, sizeof(text)) > 0 &&
                              strcmp(text, mnt) == 0));
    chdir(mnt);
    close(fd);
    say("the free counts", all_free());
}

/** A working directory, held by nothing else, and the one it was in, both
 * removed by their paths. */
static void working(const char *mnt)
{
    struct stat up, st;
    char in[64], out[64];

    snprintf(out, sizeof(out), "%s/up", mnt);
    snprintf(in, sizeof(in), "%s/up/in", mnt);
    mkdir(out, 0755);
    mkdir(in, 0755);
    stat(out, &up);
    chdir(in);
    say("the working one removed", was(rmdir(in) == 0 && rmdir(out) == 0));
    say("its ..", was(stat("..", &st) == 0 && st.st_ino == up.st_ino && st.st_nlink == 0));
    say("cd .. twice", was(chdir("..") == 0 && chdir("..") == 0 &&
                           syscall(SYS_getcwd, in, sizeof(in)) > 0 && strcmp(in, mnt) == 0));
    chdir(mnt);
    say("the free counts", all_free());
}

/** A long row of directories, all removed, of which the innermost is held. */
static void deep(const char *mnt)
{
    static ino_t numbers[DEEP];
    static int dirs[DEEP + 1];
    struct stat st;
    char text[64];
    int i, fd, up, gone = 0;

    dirs[0] = dir_open(".");
    for (i = 0; i < DEEP; i++) {
        mkdirat(dirs[i], "d", 0755);
        dirs[i + 1] = openat(dirs[i], "d", O_RDONLY | O_DIRECTORY);
        fstat(dirs[i + 1], &st);
        numbers[i] = st.st_ino;
    }
    for (i = DEEP; i > 0; i--) {
        gone += unlinkat(dirs[i - 1], "d", AT_REMOVEDIR) == 0;
        close(dirs[i - 1]);
    }
    fd = dirs[DEEP];
    for (i = DEEP - 1; i > 0; i--) {
        up = openat(fd, "..", O_RDONLY | O_DIRECTORY);
        if (up < 0 || fstat(up, &st) != 0 || st.st_ino != numbers[i - 1]) {
            break;
        }
        if (fd != dirs[DEEP]) {
            close(fd);
        }
        fd = up;
    }
    snprintf(text, sizeof(text), "%d removed, %d climbed", gone, DEEP - 1 - i);
    say("a long row", text);
    if (fd != dirs[DEEP]) {
        close(fd);
    }
    say("a remount beside it", was(mount(NULL, mnt, NULL, MS_REMOUNT | MS_RDONLY, NULL) == 0));
    close(dirs[DEEP]);
    say("and once it is closed", was(mount(NULL, mnt, NULL, MS_REMOUNT | MS_RDONLY, NULL) == 0));
    say("and back", was(mount(NULL, mnt, NULL, MS_REMOUNT, NULL) == 0));
    say("the free counts", all_free());
}

/* ---- the load ---- */

static volatile int held[HOLDERS], stop, wrong;
static volatile long climbs, made, remounts;

/** Make rows of directories, remove them with the innermost held, and close it
 * while the climbers use it. */
static void *holder(void *arg)
{
    int me = (int)(long)arg, i, n, fd;
    char path[64];

    while (!stop) {
        n = snprintf(path, sizeof(path), "h%d", me);
        for (i = 0; i < ROW; i++) {
            while (mkdir(path, 0755) != 0 && errno == EROFS) {
                usleep(200);
            }
            n += snprintf(path + n, sizeof(path) - n, "/d");
        }
        path[n - 2] = 0;
        fd = dir_open(path);
        for (i = 0; i < ROW; i++) {
            while (rmdir(path) != 0) {
                if (errno != EROFS) {
                    wrong = errno;
                    break;
                }
                usleep(200);
            }
            path[strlen(path) - 2] = 0;
        }
        held[me] = fd;
        usleep(rand() % 300);
        held[me] = -1;
        close(fd);
        made++;
    }
    return NULL;
}

/** Climb from the directories held. */
static void *climber(void *arg)
{
    struct stat st;
    int i, fd;

    for (i = 0; !stop; i = (i + 1) % HOLDERS) {
        fd = held[i];
        if (fd >= 0 && fstatat(fd, "../../..", &st, 0) == 0) {
            climbs++;
        }
    }
    return arg;
}

/** Make the volume read-only and writable in turn. */
static void *remounter(void *arg)
{
    while (!stop) {
        if (mount(NULL, arg, NULL, MS_REMOUNT | MS_RDONLY, NULL) == 0) {
            remounts++;
            while (mount(NULL, arg, NULL, MS_REMOUNT, NULL) != 0) {
                usleep(1000);
            }
        }
        usleep(500);
    }
    return NULL;
}

/** All of it at once. */
static void load(const char *mnt)
{
    pthread_t t[HOLDERS + 3];
    int i;

    stop = wrong = 0;
    climbs = made = remounts = 0;
    for (i = 0; i < HOLDERS; i++) {
        held[i] = -1;
        pthread_create(&t[i], NULL, holder, (void *)(long)i);
    }
    pthread_create(&t[i++], NULL, climber, NULL);
    pthread_create(&t[i++], NULL, climber, NULL);
    pthread_create(&t[i++], NULL, remounter, (void *)mnt);
    sleep(SECONDS);
    stop = 1;
    while (i > 0) {
        pthread_join(t[--i], NULL);
    }
    printf("load %s: %ld rows, %ld climbs, %ld remounts\n", vol, made, climbs, remounts);
    say("the load", wrong ? strerror(wrong) : made > 0 && climbs > 0 ? "ok" : "nothing done");
    say("the free counts", all_free());
}

/** Three directories, removed, the innermost held for good. */
static void leave(void)
{
    struct stat up;

    mkdir("a", 0755);
    mkdir("a/b", 0755);
    mkdir("a/b/c", 0755);
    stat("a/b", &up);
    if (dir_open("a/b/c") < 0 || rmdir("a/b/c") != 0 || rmdir("a/b") != 0 || rmdir("a") != 0) {
        say("the last row", strerror(errno));
    }
    sync();
}

/** Load the modules of a Linux guest in their order, and wait for its disks,
 * which come in any. */
static void modules(void)
{
    char path[32];
    int i, fd;

    for (i = 0; snprintf(path, sizeof(path), "/m/%d.ko", i), (fd = open(path, O_RDONLY)) >= 0;
         i++) {
        syscall(SYS_finit_module, fd, "", 0);
        close(fd);
    }
    for (i = 0; i < 300 && access("/m", F_OK) == 0; i++) {
        if (access("/dev/vda", F_OK) == 0 && access("/dev/vdb", F_OK) == 0 &&
            access("/dev/vdc", F_OK) == 0) {
            break;
        }
        usleep(10000);
    }
}

int main(void)
{
    char dev[32], mnt[32], line[512] = "";
    int i, fd, after;

    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    mount("proc", "/proc", "proc", 0, NULL);
    for (i = 0; i < 3; i++) {
        dup2(open("/dev/console", O_RDWR), i);
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    fd = open("/proc/cmdline", O_RDONLY);
    read(fd, line, sizeof(line) - 1);
    after = strstr(line, "p.after") != NULL;
    modules();
    mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
    for (i = 0; i < 3; i++) {
        vol = volumes[i];
        snprintf(mnt, sizeof(mnt), "/tmp/%s", vol);
        mkdir(mnt, 0755);
        snprintf(dev, sizeof(dev), "/dev/disk%d", i);
        if (mount(dev, mnt, vol, 0, NULL) != 0) {
            snprintf(dev, sizeof(dev), "/dev/vd%c", 'a' + i);
            if (mount(dev, mnt, "ext4", 0, NULL) != 0) {
                say("the mount", strerror(errno));
                continue;
            }
        }
        if (!after) {
            chdir(mnt);
            sync();
            statfs(".", &begun);
            rows(mnt, 0);
            rows(mnt, 1);
            working(mnt);
            deep(mnt);
            load(mnt);
            leave();
            chdir("/");
        } else {
            sync();
            say("the unmount", was(umount(mnt) == 0));
        }
    }
    printf("PARENTS %s\n", after ? "end" : "cut");
    if (!after) {
        pause();
    }
    reboot(RB_POWER_OFF);
    return 0;
}
