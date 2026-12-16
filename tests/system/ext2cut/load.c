/*
 * load.c: process 1 of the ext2cut cases, the load whose writes the host logs
 * and then cuts at points of: many directories with a small file each, made
 * and removed, some synced and named on the console, beside a loop of
 * temporary files made and removed in turn; or, with `cut.check`, the mount
 * of a volume a cut left, which the kernel checks, and its fill.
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
#define GROUP      250 /* the directories to a directory, without `cut.group=` */

/* The sizes of `tails` and `large`, which replay.py has too: the block a file
 * fills, what a cut leaves of it, how long it is made after, and the size from
 * which the superblock must have `large_file`. */
#define SIZE_BLOCK 4096
#define SIZE_CUT   100
#define SIZE_GROWN 3000
#define SIZE_LARGE 0x80000000LL
#define FILL_BYTES (1024 * 1024)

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
 * Round `r` of the tree: `n` directories, `per` to a directory above them,
 * each with a file; every `every`th file synced with the directories above
 * it, and a kept file beside each synced with itself alone; then each
 * removed, from the last back when `back` is set. The console names each
 * synced file after its sync, and each synced tree file before its removal,
 * which waits for the host's answer.
 */
static void tree(long r, long n, long every, long per, int back)
{
    char top[64], group[96], dir[128], path[160];
    long i, k;

    snprintf(top, sizeof(top), VOLUME "/t%ld", r);
    require(mkdir(top, 0755) == 0, top);
    for (i = 0; i < n; i++) {
        int synced = i % every == every - 1;

        snprintf(group, sizeof(group), "%s/%ld", top, i / per);
        if (i % per == 0)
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
    for (k = 0; k < n; k++) {
        i = back ? n - 1 - k : k;
        snprintf(group, sizeof(group), "%s/%ld", top, i / per);
        snprintf(dir, sizeof(dir), "%s/%ld", group, i);
        snprintf(path, sizeof(path), "%s/f", dir);
        if (i % every == every - 1) {
            dprintf(1, "ext2cut: remove t %ld %ld\n", r, i);
            host_answer();
        }
        require(unlink(path) == 0, path);
        require(rmdir(dir) == 0, dir);
        if (back ? i % per == 0 : i % per == per - 1 || i == n - 1)
            require(rmdir(group) == 0, group);
    }
    require(rmdir(top) == 0, top);
    dprintf(1, "ext2cut: removed %ld\n", r);
}

/** Make the directory `dir` and, with `deep`, one in it and one in that,
 * whose path replaces `dir`'s. */
static void make_new(char *dir, size_t size, int deep)
{
    size_t n;

    require(mkdir(dir, 0755) == 0, dir);
    for (n = 0; deep && n < 2; n++) {
        strncat(dir, n ? "/b" : "/a", size - strlen(dir) - 1);
        require(mkdir(dir, 0755) == 0, dir);
    }
}

/**
 * Move `n` things made and synced in the directory old into directories
 * made a moment before, with no sync from the first move to the last. Thing
 * `i` goes by way `i % 6`: a file renamed into a new directory (0) or into
 * the last of three nested ones (1); given a second name there by `link`,
 * its first removed (2, 3); given one in a nested directory, and another
 * file renamed over its first (4); and a directory with a file in it
 * renamed into a nested one (5). The console names each before its move,
 * which waits for the host's answer: from then on the file may be under
 * either name, and must be under one of them.
 */
static void moves(long n)
{
    char from[64], to[96], other[64], file[96];
    long i;
    int way;

    require(mkdir(VOLUME "/old", 0755) == 0 && mkdir(VOLUME "/new", 0755) == 0, "mkdir");
    for (i = 0; i < n; i++) {
        snprintf(from, sizeof(from), VOLUME "/old/%ld", i);
        snprintf(file, sizeof(file), "%s%s", from, i % 6 == 5 ? "/f" : "");
        if (i % 6 == 5)
            require(mkdir(from, 0755) == 0, from);
        put(file, 'm', 0, i, 0);
    }
    sync();
    for (i = 0; i < n; i++)
        dprintf(1, "ext2cut: synced m 0 %ld\n", i);
    for (i = 0; i < n; i++) {
        way = (int)(i % 6);
        snprintf(from, sizeof(from), VOLUME "/old/%ld", i);
        snprintf(to, sizeof(to), VOLUME "/new/%ld", i);
        dprintf(1, "ext2cut: move m 0 %ld\n", i);
        host_answer();
        make_new(to, sizeof(to), way != 0 && way != 2);
        strncat(to, way == 5 ? "/d" : "/f", sizeof(to) - strlen(to) - 1);
        if (way < 2 || way == 5) {
            require(rename(from, to) == 0, to);
            continue;
        }
        require(link(from, to) == 0, to);
        if (way == 4) {
            snprintf(other, sizeof(other), VOLUME "/old/x.%ld", i);
            put(other, 'x', 0, i, 0);
            require(rename(other, from) == 0, from);
        } else {
            require(unlink(from) == 0, from);
        }
    }
    dprintf(1, "ext2cut: moved\n");
}

/** Whether the volume is mounted read-only, by /proc/mounts. */
static int read_only(void)
{
    char line[512], point[256], type[32], options[256];
    FILE *f = fopen("/proc/mounts", "r");
    int ro = -1;

    if (f == NULL)
        require(0, "/proc/mounts");
    else {
        while (fgets(line, sizeof(line), f) != NULL)
            if (sscanf(line, "%*s %255s %31s %255s", point, type, options) == 3 &&
                strcmp(point, VOLUME) == 0)
                ro = strncmp(options, "ro", 2) == 0 && (options[2] == '\0' || options[2] == ',');
        fclose(f);
    }
    require(ro >= 0, "the volume is not in /proc/mounts");
    return ro;
}

/**
 * Fill the volume: empty files fill.N in its root until no inode is left,
 * then each file in turn with FILL_BYTES of its line, "fill N", repeated,
 * until no block is. An inode or a block in use whose bit is clear is so
 * given out a second time, which the host finds.
 */
static void fill(void)
{
    static char buf[FILL_BYTES];
    char path[64], line[32];
    long names, k, bytes = 0;
    int fd, len, at, full = 0;

    for (names = 0;; names++) {
        snprintf(path, sizeof(path), VOLUME "/fill.%ld", names);
        fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
        if (fd < 0) {
            require(errno == ENOSPC, path);
            break;
        }
        require(close(fd) == 0, path);
    }
    for (k = 0; k < names && !full; k++) {
        snprintf(path, sizeof(path), VOLUME "/fill.%ld", k);
        len = snprintf(line, sizeof(line), "fill %ld\n", k);
        for (at = 0; at < FILL_BYTES; at++)
            buf[at] = line[at % len];
        fd = open(path, O_WRONLY);
        require(fd >= 0, path);
        for (at = 0; at < FILL_BYTES;) {
            ssize_t n = write(fd, buf + at, FILL_BYTES - at < 65536 ? FILL_BYTES - at : 65536);

            if (n < 0) {
                require(errno == ENOSPC, path);
                full = 1;
                break;
            }
            at += (int)n;
            bytes += n;
        }
        require(close(fd) == 0, path);
    }
    require(full, "the volume did not fill");
    dprintf(1, "ext2cut: filled %ld names and %ld bytes\n", names, bytes);
}

/**
 * The mount after a power cut: mount the volume writable, as the installed
 * system mounts its volumes at boot, so that the kernel's check runs first,
 * say whether the mount is writable, fill it when `cut.fill` is given, then
 * unmount it and power off.
 */
static void check_mount(void)
{
    require(mkdir(VOLUME, 0755) == 0 && mount("/dev/disk0", VOLUME, "ext2", 0, NULL) == 0,
            "mount the volume");
    if (read_only()) {
        dprintf(1, "ext2cut: mounted read-only\n");
    } else {
        dprintf(1, "ext2cut: mounted writable\n");
        if (strstr(cmdline, "cut.fill") != NULL)
            fill();
    }
    sync();
    require(umount(VOLUME) == 0, "unmount the volume");
    dprintf(1, "ext2cut: unmounted\n");
    reboot(RB_POWER_OFF);
    require(0, "power off");
}

/** Write the last `n` bytes of the FILE_BYTES of the file `path` of kind 'p'
 * and number `i`, and sync it: its inode's table block goes to the disk, with
 * the 15 other inodes of the block. */
static void finish_neighbour(const char *path, long i, int n)
{
    char buf[FILE_BYTES];
    int fd = open(path, O_WRONLY);

    pattern(buf, 'p', 0, i);
    require(fd >= 0 && pwrite(fd, buf + FILE_BYTES - n, n, FILE_BYTES - n) == n, path);
    require(fsync(fd) == 0 && close(fd) == 0, path);
}

/**
 * Cut `n` synced files of a whole block to SIZE_CUT bytes and make each
 * longer inside the block, to SIZE_GROWN, by `truncate` or by a write at the
 * new end, then sync another file whose inode lies beside its own. The bytes
 * between the cut and what is written after it must be zeros wherever the
 * larger size is on the disk.
 */
static void tails(long n)
{
    char path[64], beside[64], block[SIZE_BLOCK];
    long i;
    int fd;

    memset(block, 'A', sizeof(block));
    for (i = 0; i < n; i++) {
        snprintf(path, sizeof(path), VOLUME "/size/f.%ld", i);
        snprintf(beside, sizeof(beside), VOLUME "/size/p.%ld", i);
        fd = open(path, O_CREAT | O_WRONLY | O_EXCL, 0644);
        require(fd >= 0 && write(fd, block, sizeof(block)) == sizeof(block), path);
        require(fsync(fd) == 0 && close(fd) == 0, path);
        put(beside, 'p', 0, i, 0);
        require(truncate(beside, FILE_BYTES - 1) == 0, beside);
    }
    sync();
    for (i = 0; i < n; i++) {
        snprintf(path, sizeof(path), VOLUME "/size/f.%ld", i);
        snprintf(beside, sizeof(beside), VOLUME "/size/p.%ld", i);
        require(truncate(path, SIZE_CUT) == 0, path);
        if (i % 2 == 0) {
            require(truncate(path, SIZE_GROWN) == 0, path);
        } else {
            fd = open(path, O_WRONLY);
            require(fd >= 0 && pwrite(fd, "B", 1, SIZE_GROWN - 1) == 1 && close(fd) == 0, path);
        }
        finish_neighbour(beside, i, 1);
    }
}

/**
 * Take two files past 2 GiB, the first of the volume to pass it, in two
 * processes: this one by an append that waits in the file-write batch, then a
 * child by a `truncate` and an `fsync` of a file whose inode lies in another
 * table block. The superblock must have `large_file` wherever either size is
 * on the disk.
 */
static void large(void)
{
    static char block[SIZE_BLOCK];
    char path[64];
    const char *second = VOLUME "/size/big.b";
    pid_t child;
    int fd, other, i;

    fd = open(VOLUME "/size/big.a", O_CREAT | O_WRONLY | O_EXCL, 0644);
    require(fd >= 0 && ftruncate(fd, SIZE_LARGE - SIZE_BLOCK) == 0, "big.a");
    for (i = 0; i < 16; i++) {
        snprintf(path, sizeof(path), VOLUME "/size/between.%d", i);
        other = open(path, O_CREAT | O_WRONLY | O_EXCL, 0644);
        require(other >= 0 && close(other) == 0, path);
    }
    other = open(second, O_CREAT | O_WRONLY | O_EXCL, 0644);
    require(other >= 0, second);
    sync();
    require(pwrite(fd, block, SIZE_BLOCK, SIZE_LARGE - SIZE_BLOCK) == SIZE_BLOCK, "big.a");
    child = fork();
    require(child >= 0, "fork");
    if (child == 0) {
        require(ftruncate(other, SIZE_LARGE + SIZE_LARGE / 2) == 0, second);
        require(fsync(other) == 0, second);
        _exit(0);
    }
    require(waitpid(child, NULL, 0) == child, "the second large file");
    require(close(fd) == 0 && close(other) == 0, "close the large files");
}

/**
 * Mount the volume, the whole of the first disk, run the load that the
 * kernel's arguments name, then unmount the volume and power off: `moves`
 * of `cut.moves=` things when that is given, `tails` of `cut.sizes=` files
 * and `large` when that is, and otherwise `cut.n=`
 * directories a round for `cut.rounds=` rounds, with `cut.every=` between
 * synced files, `cut.group=` directories to the directory above, removed
 * from the last back when `cut.back` is given, and the temporary files
 * beside them when `cut.mix` is; or, with `cut.check`, mount the volume as
 * it is and no more (`check_mount`). The console does not echo the host's
 * answers, which would split its lines.
 */
int main(void)
{
    long n, rounds, every, per, moved, sized, r;
    pid_t mix = -1;
    struct termios tty;
    int fd;

    require((mkdir("/proc", 0555) == 0 || errno == EEXIST) &&
                mount("proc", "/proc", "proc", 0, NULL) == 0,
            "mount proc");
    fd = open("/proc/cmdline", O_RDONLY);
    require(fd >= 0 && read(fd, cmdline, sizeof(cmdline) - 1) >= 0 && close(fd) == 0,
            "/proc/cmdline");
    if (strstr(cmdline, "cut.check") != NULL)
        check_mount();
    n = opt("cut.n=", 1000);
    rounds = opt("cut.rounds=", 2);
    every = opt("cut.every=", 50);
    per = opt("cut.group=", GROUP);
    moved = opt("cut.moves=", 0);
    sized = opt("cut.sizes=", 0);
    require(n > 0 && rounds > 0 && every > 1 && per > 0, "the load's arguments");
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
    if (moved > 0)
        moves(moved);
    if (sized > 0) {
        require(mkdir(VOLUME "/size", 0755) == 0, "mkdir");
        tails(sized);
        large();
    }
    for (r = 0; moved == 0 && sized == 0 && r < rounds; r++)
        tree(r, n, every, per, strstr(cmdline, "cut.back") != NULL);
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
