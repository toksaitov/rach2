/*
 * load.c: process 1 of the ext2cut cases, the load whose writes the host logs
 * and then cuts at points of: many directories with a small file each, made
 * and removed, some synced and named on the console, beside a loop of
 * temporary files made and removed in turn.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#define VOLUME     "/v"
#define FILE_BYTES 2500
#define GROUP      250

static char cmdline[4096];

/** End the load: say what failed, and power off. */
static void require(int ok, const char *what)
{
    if (!ok) {
        dprintf(1, "ext2cut: fail: %s: %s\n", what, strerror(errno));
        reboot(RB_POWER_OFF);
        _exit(1);
    }
}

/**
 * The value of the kernel's argument `key`, such as `cut.n=`, as a number,
 * or `dflt` when the command line has none.
 */
static long opt(const char *key, long dflt)
{
    char *p = strstr(cmdline, key);

    return p ? strtol(p + strlen(key), NULL, 10) : dflt;
}

/**
 * Fill `buf` with the FILE_BYTES bytes of the file of `kind` ('t' for the
 * tree's, 'k' for a kept one), round `r` and number `i`: its line repeated,
 * as replay.py makes them to judge what a cut left.
 */
static void pattern(char *buf, int kind, long r, long i)
{
    char line[64];
    int n = snprintf(line, sizeof(line), "%c %ld %ld\n", kind, r, i);
    int at;

    for (at = 0; at < FILE_BYTES; at++)
        buf[at] = line[at % n];
}

/** Write the file `path` with the bytes of `kind`, `r` and `i`, synced when
 * `durable` is set. */
static void put(const char *path, int kind, long r, long i, int durable)
{
    static char buf[FILE_BYTES];
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);

    require(fd >= 0, path);
    pattern(buf, kind, r, i);
    require(write(fd, buf, FILE_BYTES) == FILE_BYTES, path);
    require(!durable || fsync(fd) == 0, path);
    require(close(fd) == 0, path);
}

/** fsync the directory `path`, which keeps a new name in it. */
static void sync_dir(const char *path)
{
    int fd = open(path, O_RDONLY | O_DIRECTORY);

    require(fd >= 0 && fsync(fd) == 0 && close(fd) == 0, path);
}

/** Wait for the host's line, which it sends once it has read where the
 * log of the disk's writes stands. */
static void host_answer(void)
{
    char c;

    do
        require(read(0, &c, 1) == 1, "the host's answer");
    while (c != '\n');
}

/**
 * The loop of temporary files beside the tree, as a program with a database
 * makes them, until killed: a file of O_TMPFILE written and closed, and a
 * named one made, written, closed and removed.
 */
static void temporary(void)
{
    int fd;

    for (;;) {
        fd = open(VOLUME "/mix", O_RDWR | O_TMPFILE, 0600);
        if (fd >= 0) {
            require(write(fd, "mix\n", 4) == 4, "write O_TMPFILE");
            close(fd);
        }
        fd = open(VOLUME "/mix/x.tmp", O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) {
            require(write(fd, "mix\n", 4) == 4, "write x.tmp");
            close(fd);
        }
        unlink(VOLUME "/mix/x.tmp");
        usleep(200);
    }
}

/**
 * Round `r` of the tree: `n` directories, GROUP to a directory above them,
 * each with a file; every `every`th file synced with the directories above
 * it, and a kept file beside each synced with itself alone; then each
 * removed. The console names each synced file after its sync, and each
 * synced tree file before its removal, which waits for the host's answer.
 */
static void tree(long r, long n, long every)
{
    char top[64], group[96], dir[128], path[160];
    long i;

    snprintf(top, sizeof(top), VOLUME "/t%ld", r);
    require(mkdir(top, 0755) == 0, top);
    for (i = 0; i < n; i++) {
        int synced = i % every == every - 1;

        snprintf(group, sizeof(group), "%s/%ld", top, i / GROUP);
        if (i % GROUP == 0)
            require(mkdir(group, 0755) == 0, group);
        snprintf(dir, sizeof(dir), "%s/%ld", group, i);
        require(mkdir(dir, 0755) == 0, dir);
        snprintf(path, sizeof(path), "%s/f", dir);
        put(path, 't', r, i, synced);
        if (synced) {
            sync_dir(dir);
            sync_dir(group);
            sync_dir(top);
            sync_dir(VOLUME);
            dprintf(1, "ext2cut: synced t %ld %ld\n", r, i);
        }
        if (i % every == every / 2) {
            snprintf(path, sizeof(path), VOLUME "/keep/%ld.%ld", r, i);
            put(path, 'k', r, i, 1);
            dprintf(1, "ext2cut: synced k %ld %ld\n", r, i);
        }
    }
    dprintf(1, "ext2cut: made %ld\n", r);
    for (i = 0; i < n; i++) {
        snprintf(group, sizeof(group), "%s/%ld", top, i / GROUP);
        snprintf(dir, sizeof(dir), "%s/%ld", group, i);
        snprintf(path, sizeof(path), "%s/f", dir);
        if (i % every == every - 1) {
            dprintf(1, "ext2cut: remove t %ld %ld\n", r, i);
            host_answer();
        }
        require(unlink(path) == 0, path);
        require(rmdir(dir) == 0, dir);
        if (i % GROUP == GROUP - 1 || i == n - 1)
            require(rmdir(group) == 0, group);
    }
    require(rmdir(top) == 0, top);
    dprintf(1, "ext2cut: removed %ld\n", r);
}

/**
 * Mount the volume, the whole of the first disk, run the load that the
 * kernel's arguments name, `cut.n=` directories a round for `cut.rounds=`
 * rounds, with `cut.every=` between synced files and the temporary files
 * beside them when `cut.mix` is given, then unmount the volume and power off.
 * The console does not echo the host's answers, which would split its lines.
 */
int main(void)
{
    long n, rounds, every, r;
    pid_t mix = -1;
    struct termios tty;
    int fd;

    require((mkdir("/proc", 0555) == 0 || errno == EEXIST) &&
                mount("proc", "/proc", "proc", 0, NULL) == 0,
            "mount proc");
    fd = open("/proc/cmdline", O_RDONLY);
    require(fd >= 0 && read(fd, cmdline, sizeof(cmdline) - 1) >= 0 && close(fd) == 0,
            "/proc/cmdline");
    n = opt("cut.n=", 1000);
    rounds = opt("cut.rounds=", 2);
    every = opt("cut.every=", 50);
    require(n > 0 && rounds > 0 && every > 1, "the load's arguments");
    if (tcgetattr(0, &tty) == 0) {
        tty.c_lflag &= ~(tcflag_t)ECHO;
        tcsetattr(0, TCSANOW, &tty);
    }
    require(mkdir(VOLUME, 0755) == 0 && mount("/dev/disk0", VOLUME, "ext2", 0, NULL) == 0,
            "mount the volume");
    require(mkdir(VOLUME "/keep", 0755) == 0 && mkdir(VOLUME "/mix", 0755) == 0, "mkdir");
    sync();
    dprintf(1, "ext2cut: ready\n");
    if (strstr(cmdline, "cut.mix") != NULL) {
        mix = fork();
        require(mix >= 0, "fork");
        if (mix == 0)
            temporary();
    }
    for (r = 0; r < rounds; r++)
        tree(r, n, every);
    if (mix > 0)
        require(kill(mix, SIGKILL) == 0 && waitpid(mix, NULL, 0) == mix, "end the loop");
    sync();
    dprintf(1, "ext2cut: done\n");
    require(umount(VOLUME) == 0, "unmount the volume");
    dprintf(1, "ext2cut: unmounted\n");
    reboot(RB_POWER_OFF);
    require(0, "power off");
    return 1;
}
