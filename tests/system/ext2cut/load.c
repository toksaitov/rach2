/*
 * load.c: process 1 of ext2cut, whose loads of file and directory
 * operations the host cuts at points in the disk's write log.
 *
 * With cut.inside the load's volume is a file behind a loop device.
 * With cut.check the kernel mounts a volume a cut left, and fills it.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "cut.h"

#define FILE_BYTES  2500
#define GROUP       250 /* the directories to a directory, without `cut.group=` */
#define PLACES      40  /* the directories `places` moves into, which replay.py has too */
#define UPDATE_DEEP 6   /* the depths of `update`'s directories, which replay.py has too */

/* The files `runtime` links into each copy, enough that their names take two
 * blocks of the copy's directory, and that name, which replay.py has too. */
#define COPY_FILES 120
#define COPY_FILE  "a-file-of-the-runtime-with-a-long-name.%ld"

/* The sizes of `tails` and `large`, which replay.py has too: the block a file
 * fills, what a cut leaves of it, how long it is made after, and the size from
 * which the superblock must have `large_file`. */
#define SIZE_BLOCK 4096
#define SIZE_CUT   100
#define SIZE_GROWN 3000
#define SIZE_LARGE 0x80000000LL
#define FILL_BYTES (1024 * 1024)

/* The rounds of `saves`, which replay.py has too, and the name of its files,
 * long enough that a few hundred take several blocks of the directory. */
#define SAVE_ROUNDS 3
#define SAVE_NAME   VOLUME "/save/saved-by-rename.%03ld"

/* The rounds of `backups`, which replay.py has too, and the name of its files,
 * long enough that the backups of two dozen take a second block. */
#define BACKUP_ROUNDS 3
#define BACKUP_NAME                                                                             \
    VOLUME "/back/saved-with-a-backup-beside-it-under-a-name-so-long-that-a-few-dozen-of-them-" \
           "take-more-than-a-block-of-the-directory.%03ld"

/* The load `copies`, which replay.py and check.py know too: the bytes a copy
 * grows by before each save, written a block at a time, each block its
 * 16-byte record repeated (`copy_block`); and the documents saved beside it
 * in turn, the first COPY_DOCS files of `saves`. */
#define COPY_STEP (1024 * 1024)
#define COPY_DOCS 4
#define COPY_NAME VOLUME "/save/copy.%d"

/* The load `swaps`, which replay.py knows too: its directories by number and
 * the empty files beside them, which take their parent into a second block and
 * the inodes made after them out of its table block, of TABLE_INODES each. */
#define SWAP_PADS    300
#define SWAP_NAME    VOLUME "/dirs/dir.%03ld"
#define TABLE_INODES 16

/* The rounds of `reuse_names`, which replay.py has too, and the files made
 * before each, which take the directory into its next block. */
#define BACK_ROUNDS 2
#define BACK_PADS   300
#define BACK_NAME   VOLUME "/back/doc.%03ld"

/* FS_IOC_GETVERSION of <linux/fs.h>, which musl lacks: the generation of an
 * inode, which the kernel writes as an int. */
#define FS_IOC_GETVERSION _IOR('v', 1, long)

char cmdline[4096];
/* A pipe holding one byte, which a process takes to write a line of the
 * console and, for a change, to read the host's answer to it. */
static int token[2];

/** End the load: say what failed, and power off. */
void require(int ok, const char *what)
{
    if (!ok) {
        dprintf(1, "ext2cut: fail: %s: %s\n", what, strerror(errno));
        reboot(RB_POWER_OFF);
        _exit(1);
    }
}

/** End the load: say what failed, as `fmt` formats it, and power off. */
void fail(const char *fmt, ...)
{
    char why[256];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(why, sizeof(why), fmt, ap);
    va_end(ap);
    dprintf(1, "ext2cut: fail: %s\n", why);
    reboot(RB_POWER_OFF);
    _exit(1);
}

/**
 * The text after the kernel's argument `key`, such as `cut.only=`, or NULL
 * when the command line has none. The last of several counts, so that words
 * added after a case's own change them.
 */
const char *word(const char *key)
{
    const char *p, *last = NULL;

    for (p = strstr(cmdline, key); p != NULL; p = strstr(p + 1, key))
        last = p;
    return last ? last + strlen(key) : NULL;
}

/** The value of the kernel's argument `key`, such as `cut.n=`, as a number,
 * or `dflt` when the command line has none (`word`). */
long opt(const char *key, long dflt)
{
    const char *at = word(key);

    return at ? strtol(at, NULL, 10) : dflt;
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

/** Take the console from the other processes of the load. */
static void take(void)
{
    char c;

    require(read(token[0], &c, 1) == 1, "take the console");
}

/** Give the console back. */
static void give(void)
{
    require(write(token[1], "c", 1) == 1, "give the console");
}

/** Write a line of the console, whole, among the load's processes. */
void say(const char *fmt, ...)
{
    va_list ap;

    take();
    va_start(ap, fmt);
    vdprintf(1, fmt, ap);
    va_end(ap);
    give();
}

/**
 * Tell the host that the file at `path`, synced and named before, is about to
 * change or go, and wait for its answer: a cut from then on need not find it
 * as it was synced.
 */
void change(const char *path)
{
    take();
    dprintf(1, "ext2cut: change %s\n", path);
    host_answer();
    give();
}

/**
 * Tell the host that the file at `from`, synced and named before, is about to
 * move to `to` with its bytes, and wait for its answer: a cut from then on must
 * find it under one of its names since it was synced, until it changes.
 */
void move(const char *from, const char *to)
{
    take();
    dprintf(1, "ext2cut: move %s %s\n", from, to);
    host_answer();
    give();
}

/**
 * Tell the host that the directory at `from` is about to be renamed to `to`,
 * and wait for its answer: a cut from then on may find it under both names,
 * with a `..` that names the parent it left.
 */
void dir_move(const char *from, const char *to)
{
    take();
    dprintf(1, "ext2cut: dirmove %s %s\n", from, to);
    host_answer();
    give();
}

/**
 * Tell the host that the empty directory at `path` is about to go, by an
 * rmdir or by a rename over it, and wait for its answer: a cut from then on
 * may find it with no name, and no cut before. The host knows it by its inode
 * and generation, since a later directory may take the same inode.
 */
void removing(const char *path)
{
    struct stat st;
    unsigned gen = 0;
    int fd = open(path, O_RDONLY | O_DIRECTORY);

    require(fd >= 0 && fstat(fd, &st) == 0 && ioctl(fd, FS_IOC_GETVERSION, &gen) == 0 &&
                close(fd) == 0,
            path);
    take();
    dprintf(1, "ext2cut: rmdir %s %lu %08x\n", path, (unsigned long)st.st_ino, gen);
    host_answer();
    give();
}

/** The CRC-32 of zlib, which Python's zlib.crc32 computes too, of `len`
 * bytes at `buf` after `crc`. */
unsigned long crc32(unsigned long crc, const void *buf, unsigned long len)
{
    static unsigned long table[256];
    const unsigned char *p = buf;
    unsigned long k;
    int j;

    if (table[1] == 0)
        for (k = 0; k < 256; k++) {
            unsigned long c = k;

            for (j = 0; j < 8; j++)
                c = c & 1 ? 0xEDB88320UL ^ (c >> 1) : c >> 1;
            table[k] = c;
        }
    crc ^= 0xFFFFFFFFUL;
    while (len--)
        crc = table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFUL;
}

/**
 * The digest of the open file `fd` of `size` bytes, which replay.py makes of
 * the file a cut left: the CRC-32 over each of the CHUNK-byte chunks
 * numbered in `chunks`, ascending, that lies below the size and holds a
 * byte other than zero, its number as 8 bytes little-endian and then its
 * bytes up to the size. `chunks` must name every chunk the file may hold
 * bytes in.
 */
unsigned long digest(int fd, long long size, const long long *chunks, int n)
{
    static char buf[CHUNK];
    unsigned long crc = 0;
    unsigned char num[8];
    int i, b;

    for (i = 0; i < n; i++) {
        long long at = chunks[i] * CHUNK;
        long want = size - at < CHUNK ? (long)(size - at) : CHUNK;
        long k, got;

        if (at >= size)
            continue;
        got = pread(fd, buf, want, at);
        if (got != want)
            fail("read back for the digest: %ld of %ld bytes at %lld of %lld: %s", got, want, at,
                 size, got < 0 ? strerror(errno) : "short");
        for (k = 0; k < want && buf[k] == 0; k++)
            ;
        if (k == want)
            continue;
        for (b = 0; b < 8; b++)
            num[b] = (unsigned char)(chunks[i] >> (8 * b));
        crc = crc32(crc, num, 8);
        crc = crc32(crc, buf, (unsigned long)want);
    }
    return crc;
}

/** Name the tree's file `path`, of the bytes of `kind`, `r` and `i`, as
 * synced, with its digest. */
static void note_synced(const char *path)
{
    static const long long first = 0;
    int fd = open(path, O_RDONLY);

    require(fd >= 0, path);
    say("ext2cut: synced f %s %d %08lx\n", path, FILE_BYTES, digest(fd, FILE_BYTES, &first, 1));
    require(close(fd) == 0, path);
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
 * synced file after its sync, with its digest, and each synced tree file
 * before its removal, which waits for the host's answer.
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
            note_synced(path);
        }
        if (i % every == every / 2) {
            snprintf(path, sizeof(path), VOLUME "/keep/%ld.%ld", r, i);
            put(path, 'k', r, i, 1);
            note_synced(path);
        }
    }
    say("ext2cut: made %ld\n", r);
    for (k = 0; k < n; k++) {
        i = back ? n - 1 - k : k;
        snprintf(group, sizeof(group), "%s/%ld", top, i / per);
        snprintf(dir, sizeof(dir), "%s/%ld", group, i);
        snprintf(path, sizeof(path), "%s/f", dir);
        if (i % every == every - 1)
            change(path);
        require(unlink(path) == 0, path);
        removing(dir);
        require(rmdir(dir) == 0, dir);
        if (back ? i % per == 0 : i % per == per - 1 || i == n - 1) {
            removing(group);
            require(rmdir(group) == 0, group);
        }
    }
    removing(top);
    require(rmdir(top) == 0, top);
    say("ext2cut: removed %ld\n", r);
}

/**
 * Round `r` of the lock files: `n` files, `per` to a directory, each made as
 * Nix makes a store path, a lock file opened beside it, the file written and
 * closed, the lock removed, given a byte that tells a waiter it is stale, and
 * then closed; every `every`th file synced with the directories above it. Then
 * each file removed, from the last back when `back` is set, as a collection
 * removes them. The console names each synced file after its sync and before
 * its removal, as `tree` does.
 */
static void locks(long r, long n, long every, long per, int back)
{
    char top[64], group[96], path[128], lock[136];
    long i, k;
    int fd;

    snprintf(top, sizeof(top), VOLUME "/t%ld", r);
    require(mkdir(top, 0755) == 0, top);
    for (i = 0; i < n; i++) {
        int synced = i % every == every - 1;

        snprintf(group, sizeof(group), "%s/%ld", top, i / per);
        if (i % per == 0)
            require(mkdir(group, 0755) == 0, group);
        snprintf(path, sizeof(path), "%s/%ld", group, i);
        snprintf(lock, sizeof(lock), "%s.lock", path);
        fd = open(lock, O_CREAT | O_WRONLY, 0600);
        require(fd >= 0, lock);
        put(path, 'l', r, i, synced);
        require(unlink(lock) == 0 && write(fd, "d", 1) == 1 && close(fd) == 0, lock);
        if (synced) {
            sync_dir(group);
            sync_dir(top);
            sync_dir(VOLUME);
            note_synced(path);
        }
    }
    say("ext2cut: made %ld\n", r);
    for (k = 0; k < n; k++) {
        i = back ? n - 1 - k : k;
        snprintf(group, sizeof(group), "%s/%ld", top, i / per);
        snprintf(path, sizeof(path), "%s/%ld", group, i);
        if (i % every == every - 1)
            change(path);
        require(unlink(path) == 0, path);
        if (back ? i % per == 0 : i % per == per - 1 || i == n - 1) {
            removing(group);
            require(rmdir(group) == 0, group);
        }
    }
    removing(top);
    require(rmdir(top) == 0, top);
    say("ext2cut: removed %ld\n", r);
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
 * until no block is. ext2 decides ENOSPC for a whole write, so a write it
 * refuses is tried again as one block, and a file that takes no more blocks,
 * where the next one needs a pointer block too, ends the fill only when no
 * block is free. An inode or a block in use whose bit is clear is so given
 * out a second time, which the host finds.
 */
static void fill(void)
{
    static char buf[FILL_BYTES];
    struct statvfs sv;
    char path[64], line[32];
    long names, k, bytes = 0;
    int fd, len, at, most;

    for (names = 0;; names++) {
        snprintf(path, sizeof(path), VOLUME "/fill.%ld", names);
        fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
        if (fd < 0) {
            require(errno == ENOSPC, path);
            break;
        }
        require(close(fd) == 0, path);
    }
    require(statvfs(VOLUME, &sv) == 0, "statvfs");
    if (sv.f_ffree != 0)
        fail("the fill's creates ended with %llu inodes free", (unsigned long long)sv.f_ffree);
    for (k = 0; k < names; k++) {
        snprintf(path, sizeof(path), VOLUME "/fill.%ld", k);
        len = snprintf(line, sizeof(line), "fill %ld\n", k);
        for (at = 0; at < FILL_BYTES; at++)
            buf[at] = line[at % len];
        fd = open(path, O_WRONLY);
        require(fd >= 0, path);
        for (at = 0, most = 65536; at < FILL_BYTES;) {
            ssize_t n = write(fd, buf + at, FILL_BYTES - at < most ? FILL_BYTES - at : most);

            if (n < 0 && errno == ENOSPC && most > SIZE_BLOCK) {
                most = SIZE_BLOCK;
                continue;
            }
            if (n < 0) {
                require(errno == ENOSPC, path);
                break;
            }
            at += (int)n;
            bytes += n;
        }
        require(close(fd) == 0, path);
        if (at < FILL_BYTES) {
            require(statvfs(VOLUME, &sv) == 0, "statvfs");
            if (sv.f_bfree == 0)
                break;
        }
    }
    if (k == names)
        fail("the volume did not fill: %llu blocks free", (unsigned long long)sv.f_bfree);
    dprintf(1, "ext2cut: filled %ld names and %ld bytes\n", names, bytes);
}

/**
 * The mounts after power cuts of `cut.disks=` volumes, each a disk: mount
 * each writable in turn, so that the kernel's check runs first, and say by
 * the disk's number and the volume's label, which the host gave each,
 * whether the mount is writable, or why it failed; then unmount it. Power
 * off after the last.
 */
static void check_mounts(long disks)
{
    char dev[32], label[17];
    long i;
    int fd;

    require(mkdir(VOLUME, 0755) == 0, "mkdir the mount point");
    for (i = 0; i < disks; i++) {
        snprintf(dev, sizeof(dev), "/dev/disk%ld", i);
        memset(label, 0, sizeof(label));
        fd = open(dev, O_RDONLY);
        require(fd >= 0 && pread(fd, label, 16, 1024 + 120) == 16 && close(fd) == 0, dev);
        if (mount(dev, VOLUME, "ext2", 0, NULL) != 0) {
            dprintf(1, "ext2cut: disk %ld %s: mount fails: %s\n", i, label, strerror(errno));
            continue;
        }
        dprintf(1, "ext2cut: disk %ld %s: mounted %s\n", i, label,
                read_only() ? "read-only" : "writable");
        sync();
        require(umount(VOLUME) == 0, "unmount the volume");
        dprintf(1, "ext2cut: disk %ld %s: unmounted\n", i, label);
    }
    dprintf(1, "ext2cut: unmounted\n");
    reboot(RB_POWER_OFF);
    require(0, "power off");
}

/**
 * The mount after a power cut: mount the volume writable, as the installed
 * system mounts its volumes at boot, so that the kernel's check runs first,
 * say whether the mount is writable, fill it when `cut.fill` is given, then
 * unmount it and power off. With `cut.disks=` it is `check_mounts`.
 */
static void check_mount(void)
{
    if (word("cut.disks=") != NULL)
        check_mounts(opt("cut.disks=", 1));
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

/** Make the directory `dir` and, with `deep`, one in it and one in that,
 * `dir`/a/b. */
static void make_new(const char *dir, int deep)
{
    char path[112];

    require(mkdir(dir, 0755) == 0, dir);
    if (deep) {
        snprintf(path, sizeof(path), "%s/a", dir);
        require(mkdir(path, 0755) == 0, path);
        snprintf(path, sizeof(path), "%s/a/b", dir);
        require(mkdir(path, 0755) == 0, path);
    }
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
 * Move `n` things made and synced in the directory old into directories
 * made a moment before, with no sync from the first move to the last. Thing
 * `i` goes by way `i % 6`: a file renamed into a new directory (0) or into
 * the last of three nested ones (1); given a second name there by `link`,
 * its first removed (2, 3); given one in a nested directory, and another
 * file renamed over its first (4); and a directory with a file in it
 * renamed into a nested one (5). The console names each synced file, and
 * each move before it begins, which waits for the host's answer: from then
 * on the file may be under either name, and must be under one of them.
 */
static void moves(long n)
{
    char from[64], file[128], to[96], dest[112], other[80];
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
    for (i = 0; i < n; i++) {
        snprintf(file, sizeof(file), VOLUME "/old/%ld%s", i, i % 6 == 5 ? "/f" : "");
        note_synced(file);
    }
    for (i = 0; i < n; i++) {
        way = (int)(i % 6);
        snprintf(from, sizeof(from), VOLUME "/old/%ld", i);
        snprintf(to, sizeof(to), VOLUME "/new/%ld", i);
        snprintf(dest, sizeof(dest), "%s%s%s", to, way == 0 || way == 2 ? "" : "/a/b",
                 way == 5 ? "/d" : "/f");
        if (way == 5) {
            snprintf(file, sizeof(file), "%s/f", dest);
            dir_move(from, dest);
            snprintf(other, sizeof(other), "%s/f", from);
            move(other, file);
        } else {
            move(from, dest);
        }
        make_new(to, way != 0 && way != 2);
        if (way < 2 || way == 5) {
            require(rename(from, dest) == 0, dest);
            continue;
        }
        require(link(from, dest) == 0, dest);
        if (way == 4) {
            snprintf(other, sizeof(other), VOLUME "/old/x.%ld", i);
            put(other, 'x', 0, i, 0);
            require(rename(other, from) == 0, from);
        } else {
            require(unlink(from) == 0, from);
        }
    }
    say("ext2cut: moved\n");
}

/**
 * Put `n` files in their places as Steam puts an update's: written and
 * synced in the directory stage, then each moved by rename into one of
 * PLACES directories made and synced before, with no sync from the first
 * move to the last. The console names each synced file, and each move before
 * it begins, which waits for the host's answer: from then on the file may be
 * under either name, and must be under one of them. With `cut.flusher` the
 * flusher wakes and writes back every 50 ms from the first move on, so that
 * the cache writes and lets go the moves' old names while the moves go on,
 * as it does for an update that moves for longer than the dirty expiry.
 */
static void places(long n)
{
    char from[64], to[64];
    long i;

    require(mkdir(VOLUME "/stage", 0755) == 0 && mkdir(VOLUME "/place", 0755) == 0, "mkdir");
    for (i = 0; i < PLACES; i++) {
        snprintf(to, sizeof(to), VOLUME "/place/%ld", i);
        require(mkdir(to, 0755) == 0, to);
    }
    for (i = 0; i < n; i++) {
        snprintf(from, sizeof(from), VOLUME "/stage/%ld", i);
        put(from, 'u', 0, i, 0);
    }
    sync();
    for (i = 0; i < n; i++) {
        snprintf(from, sizeof(from), VOLUME "/stage/%ld", i);
        note_synced(from);
    }
    if (strstr(cmdline, "cut.flusher") != NULL) {
        sysctl("/proc/sys/vm/dirty_writeback_centisecs", "5");
        sysctl("/proc/sys/vm/dirty_expire_centisecs", "5");
    }
    for (i = 0; i < n; i++) {
        snprintf(from, sizeof(from), VOLUME "/stage/%ld", i);
        snprintf(to, sizeof(to), VOLUME "/place/%ld/%ld", i % PLACES, i);
        move(from, to);
        require(rename(from, to) == 0, to);
    }
    say("ext2cut: placed\n");
}

/** What the process of `runtime` that syncs is asked: 's' a sync, 'w' one that
 * it answers. */
static int ask[2], answer[2];

/**
 * Have the other process of `runtime` sync the volume: with `wait` until it
 * has, and else beside what this one does next.
 */
static void sync_beside(int wait)
{
    char c = wait ? 'w' : 's';

    require(write(ask[1], &c, 1) == 1, "ask for a sync");
    require(!wait || read(answer[0], &c, 1) == 1, "the sync's end");
}

/** Start the process that syncs the volume when asked (`sync_beside`), and
 * return its PID. */
static pid_t syncer(void)
{
    pid_t pid;
    char c;

    require(pipe(ask) == 0 && pipe(answer) == 0, "pipe");
    pid = fork();
    require(pid >= 0, "fork");
    if (pid > 0)
        return pid;
    while (read(ask[0], &c, 1) == 1) {
        sync();
        if (c == 'w')
            require(write(answer[1], &c, 1) == 1, "answer a sync");
    }
    _exit(1);
}

/** Remove the synced file `path`, its last name, which the host hears of
 * first. */
static void remove_last(const char *path)
{
    change(path);
    require(unlink(path) == 0, path);
}

/**
 * Change file `i` of `runtime`, linked into its copy as `name`, in the pass
 * for the files of way `way`: remove the new name (1); rename it out of the
 * copy, the file keeping its old name (2) or having lost it just before (4);
 * remove the old name, so that the new one is the file's last (3); or do that,
 * link the file out of the copy and remove the name in it (5).
 */
static void runtime_change(long i, int way, const char *name)
{
    char old[64], out[64];

    snprintf(old, sizeof(old), VOLUME "/base/%ld", i);
    snprintf(out, sizeof(out), VOLUME "/out/%ld", i);
    if (way >= 3) {
        move(old, name);
        require(unlink(old) == 0, old);
    }
    if (way == 4 || way == 5)
        move(name, out);
    if (way == 2 || way == 4)
        require(rename(name, out) == 0, out);
    if (way == 5)
        require(link(name, out) == 0, out);
    if (way == 1 || way == 5)
        require(unlink(name) == 0, name);
}

/**
 * Remove copy `r` of `runtime` as its container removes the copy of the last
 * start: the names of files that have others, those of files that have none
 * and the directories.
 */
static void runtime_remove(long r)
{
    char dir[64], name[128];
    long k;

    for (k = 0; k < COPY_FILES; k++) {
        snprintf(name, sizeof(name), VOLUME "/run.%ld/lib/" COPY_FILE, r, r * COPY_FILES + k);
        if (k % 6 == 3)
            remove_last(name);
        else if (k % 6 == 0)
            require(unlink(name) == 0, name);
    }
    snprintf(dir, sizeof(dir), VOLUME "/run.%ld/lib", r);
    removing(dir);
    require(rmdir(dir) == 0, dir);
    snprintf(dir, sizeof(dir), VOLUME "/run.%ld", r);
    removing(dir);
    require(rmdir(dir) == 0, dir);
}

/**
 * Set up a runtime `rounds` times as Steam's container does at each start:
 * remove the last copy, make a new one of COPY_FILES links to files synced
 * long before, make files and a directory in it and remove them again, and
 * then change the links by the ways of `runtime_change`, a pass for each way.
 * The disk has had no name of the new copy at the first removal of round
 * `r % 4 == 0`; in the others another process syncs the volume meanwhile:
 * beside the links (1), beside the removals (2), and to its end between the
 * two (3), so that the disk has the names. After every sixth removed file a
 * new one takes a freed inode, so that a name left on the disk would lead to
 * another file's bytes. The console names each synced file and, before it
 * begins, each step that takes a synced file's last old name, as for `moves`.
 */
static void runtime(long rounds)
{
    char dir[64], name[128], other[64];
    pid_t pid;
    long i, k, r;
    int way;

    require(mkdir(VOLUME "/base", 0755) == 0 && mkdir(VOLUME "/out", 0755) == 0, "mkdir");
    for (i = 0; i < rounds * COPY_FILES; i++) {
        snprintf(other, sizeof(other), VOLUME "/base/%ld", i);
        put(other, 'b', 0, i, 0);
    }
    sync();
    for (i = 0; i < rounds * COPY_FILES; i++) {
        snprintf(other, sizeof(other), VOLUME "/base/%ld", i);
        note_synced(other);
    }
    pid = syncer();
    for (r = 0; r < rounds; r++) {
        if (r > 0)
            runtime_remove(r - 1);
        snprintf(dir, sizeof(dir), VOLUME "/run.%ld", r);
        require(mkdir(dir, 0755) == 0, dir);
        snprintf(dir, sizeof(dir), VOLUME "/run.%ld/lib", r);
        require(mkdir(dir, 0755) == 0, dir);
        snprintf(dir, sizeof(dir), VOLUME "/run.%ld/lib/d", r);
        require(mkdir(dir, 0755) == 0, dir);
        for (k = 0; k < COPY_FILES; k++) {
            i = r * COPY_FILES + k;
            snprintf(other, sizeof(other), VOLUME "/base/%ld", i);
            snprintf(name, sizeof(name), VOLUME "/run.%ld/lib/" COPY_FILE, r, i);
            require(link(other, name) == 0, name);
            if (k % 12 == 0) {
                snprintf(name, sizeof(name), VOLUME "/run.%ld/lib/n.%ld", r, i);
                put(name, 'n', 0, i, 0);
            }
            if (r % 4 == 1 && k % 40 == 20)
                sync_beside(0);
        }
        if (r % 4 >= 2)
            sync_beside(r % 4 == 3);
        for (k = 0; k < COPY_FILES; k += 12) {
            snprintf(name, sizeof(name), VOLUME "/run.%ld/lib/n.%ld", r, r * COPY_FILES + k);
            require(unlink(name) == 0, name);
        }
        removing(dir);
        require(rmdir(dir) == 0, dir);
        for (way = 1; way < 6; way++) {
            for (k = way; k < COPY_FILES; k += 6) {
                i = r * COPY_FILES + k;
                snprintf(name, sizeof(name), VOLUME "/run.%ld/lib/" COPY_FILE, r, i);
                runtime_change(i, way, name);
                if (way == 1 && k % 12 == 1) {
                    snprintf(other, sizeof(other), VOLUME "/out/w.%ld", i);
                    put(other, 'w', 0, i, 0);
                }
                if (r % 4 == 2 && k / 6 == 10)
                    sync_beside(0);
            }
        }
    }
    require(kill(pid, SIGKILL) == 0 && waitpid(pid, NULL, 0) == pid, "end the syncs");
    say("ext2cut: set up\n");
}

/** The path of file `i` of `update`, in the directory of its depth, with
 * `suffix` after it. */
static void update_path(char *buf, size_t size, long i, const char *suffix)
{
    char dir[2 * UPDATE_DEEP + 1] = "";
    long k;

    for (k = 0; k <= i % UPDATE_DEEP; k++)
        memcpy(dir + 2 * k, "/d", 3);
    snprintf(buf, size, VOLUME "/up%s/%ld%s", dir, i, suffix);
}

/** Remove the older file `i` of `update`, moved to its name with `.old`. */
static void update_drop(long i)
{
    char old[64];

    update_path(old, sizeof(old), i, ".old");
    change(old);
    require(unlink(old) == 0, old);
}

/**
 * Update `n` files as Steam does, in directories one to UPDATE_DEEP deep, all
 * made and synced before: each file is renamed to its name with `.old` beside
 * it, the new one moved to its name from the directory fresh, and in the end
 * each old one is removed; of every eight, one is removed while the moves go
 * on. There is no sync from the first rename to the last removal. The console
 * names each synced file, and each move and removal before it begins, which
 * waits for the host's answer: an old file must be under one of its two names
 * until its removal begins, and a new one under one of its two at every cut.
 */
static void update(long n)
{
    char path[64], other[64];
    long i;

    require(mkdir(VOLUME "/up", 0755) == 0 && mkdir(VOLUME "/fresh", 0755) == 0, "mkdir");
    for (i = 0; i < UPDATE_DEEP; i++) {
        update_path(path, sizeof(path), i, "");
        *strrchr(path, '/') = '\0';
        require(mkdir(path, 0755) == 0, path);
    }
    for (i = 0; i < n; i++) {
        update_path(path, sizeof(path), i, "");
        put(path, 'v', 0, i, 0);
        snprintf(path, sizeof(path), VOLUME "/fresh/%ld", i);
        put(path, 'v', 1, i, 0);
    }
    sync();
    for (i = 0; i < n; i++) {
        update_path(path, sizeof(path), i, "");
        note_synced(path);
        snprintf(path, sizeof(path), VOLUME "/fresh/%ld", i);
        note_synced(path);
    }
    for (i = 0; i < n; i++) {
        update_path(path, sizeof(path), i, "");
        update_path(other, sizeof(other), i, ".old");
        move(path, other);
        require(rename(path, other) == 0, other);
        snprintf(other, sizeof(other), VOLUME "/fresh/%ld", i);
        move(other, path);
        require(rename(other, path) == 0, path);
        if (i % 8 == 7)
            update_drop(i - 3);
    }
    for (i = 0; i < n; i++)
        if (i % 8 != 4 || i + 3 >= n)
            update_drop(i);
    say("ext2cut: updated\n");
}

/**
 * Write `n` files and sync them, then save each SAVE_ROUNDS times as an
 * editor does: the next generation written to the file's name with `.new`
 * after it and renamed over the file, with an fsync before the rename in
 * every other save and an fsync of the directory after every seventh. A new
 * name lies in the block of the name it replaces or in another, as the hole
 * the last removal left falls. The console names each file synced, by the
 * first sync or by an fsync under its new name, each change before its
 * rename and each such move, which wait for the host's answer.
 */
static void saves(long n)
{
    char path[64], next[72];
    long i, g;
    int durable;

    require(mkdir(VOLUME "/save", 0755) == 0, "mkdir");
    for (i = 0; i < n; i++) {
        snprintf(path, sizeof(path), SAVE_NAME, i);
        put(path, 's', 0, i, 0);
    }
    sync();
    for (i = 0; i < n; i++) {
        snprintf(path, sizeof(path), SAVE_NAME, i);
        note_synced(path);
    }
    for (g = 1; g <= SAVE_ROUNDS; g++)
        for (i = 0; i < n; i++) {
            durable = (int)((i + g) % 2);
            snprintf(path, sizeof(path), SAVE_NAME, i);
            snprintf(next, sizeof(next), "%s.new", path);
            put(next, 's', g, i, durable);
            if (durable)
                note_synced(next);
            change(path);
            if (durable)
                move(next, path);
            require(rename(next, path) == 0, path);
            if (i % 7 == 6)
                sync_dir(VOLUME "/save");
        }
    say("ext2cut: saved\n");
}

/**
 * Write `n` files and sync them, then save each BACKUP_ROUNDS times as an
 * editor does that keeps a backup, or as a log is rotated: the file renamed
 * to a free name beside it and a new one written to its name, with an fsync
 * of the new file in every other save. The backups fill the directory's later
 * blocks, so that the name goes from one block and comes back in another. The
 * console names each file synced and each move of one before its rename,
 * which waits for the host's answer.
 */
static void backups(long n)
{
    char path[200], old[208];
    long i, g;

    require(mkdir(VOLUME "/back", 0755) == 0, "mkdir");
    for (i = 0; i < n; i++) {
        snprintf(path, sizeof(path), BACKUP_NAME, i);
        put(path, 'b', 0, i, 0);
    }
    sync();
    for (i = 0; i < n; i++) {
        snprintf(path, sizeof(path), BACKUP_NAME, i);
        note_synced(path);
    }
    for (g = 1; g <= BACKUP_ROUNDS; g++)
        for (i = 0; i < n; i++) {
            snprintf(path, sizeof(path), BACKUP_NAME, i);
            snprintf(old, sizeof(old), "%s.%ld", path, g);
            move(path, old);
            require(rename(path, old) == 0, old);
            put(path, 'b', g, i, (int)((i + g) % 2));
            if ((i + g) % 2)
                note_synced(path);
        }
    say("ext2cut: backed up\n");
}

/** Make the directory `dir` with the file f of generation `g` and number `i`
 * in it, both synced. */
static void swap_make(const char *dir, long g, long i)
{
    char file[96];

    snprintf(file, sizeof(file), "%s/f", dir);
    require(mkdir(dir, 0755) == 0, dir);
    put(file, 'd', g, i, 1);
    sync_dir(dir);
}

/** Rename the directory `from` to `to` with the synced file f in it, each
 * named to the host before. */
static void swap_move(const char *from, const char *to)
{
    char file[96], dest[96];

    snprintf(file, sizeof(file), "%s/f", from);
    snprintf(dest, sizeof(dest), "%s/f", to);
    dir_move(from, to);
    move(file, dest);
    require(rename(from, to) == 0, to);
}

/**
 * Put a new directory in the place of each of `n` old ones, as an update
 * swaps one tree for the next. The old one's name lies in the first block of
 * its parent, the new entry goes into the second, and the new directory's
 * inode is in another table block than the parent's, so that a write of the
 * new entry need wait for nothing but the removal of the old. Directory `i`
 * goes by way `i % 5`: the old one renamed to its name with `.old` and the
 * new one, made and synced with a file in it, renamed to the free name (0);
 * the old one, empty, removed first (1), or replaced by the rename (2); the
 * old one renamed and a new one made under its name (3); or the new one moved
 * there from another parent (4). The console names each synced file, and
 * each move and removal before it begins, which waits for the host's answer.
 */
static void swaps(long n)
{
    char path[64], old[80], next[80], file[96];
    struct stat parent, st;
    long i;
    int fd, way;

    require(mkdir(VOLUME "/dirs", 0755) == 0 && mkdir(VOLUME "/from", 0755) == 0, "mkdir");
    for (i = 0; i < n; i++) {
        snprintf(path, sizeof(path), SWAP_NAME, i);
        if (i % 5 == 1 || i % 5 == 2)
            require(mkdir(path, 0755) == 0, path);
        else
            swap_make(path, 0, i);
    }
    for (i = 0; i < SWAP_PADS; i++) {
        snprintf(path, sizeof(path), VOLUME "/dirs/pad.%03ld", i);
        fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
        require(fd >= 0 && close(fd) == 0, path);
    }
    require(stat(VOLUME "/dirs", &parent) == 0, "stat the parent");
    for (i = 0; i < n; i++) {
        snprintf(next, sizeof(next), i % 5 == 4 ? VOLUME "/from/dir.%03ld" : SWAP_NAME ".new", i);
        if (i % 5 == 3)
            continue;
        swap_make(next, 1, i);
        require(stat(next, &st) == 0, next);
        if ((st.st_ino - 1) / TABLE_INODES == (parent.st_ino - 1) / TABLE_INODES ||
            parent.st_size < 2 * SIZE_BLOCK)
            fail("%s is inode %lu beside its parent's %lu of %ld bytes", next,
                 (unsigned long)st.st_ino, (unsigned long)parent.st_ino, (long)parent.st_size);
    }
    sync();
    for (i = 0; i < n; i++) {
        snprintf(file, sizeof(file), SWAP_NAME "/f", i);
        if (i % 5 != 1 && i % 5 != 2)
            note_synced(file);
        snprintf(file, sizeof(file), i % 5 == 4 ? VOLUME "/from/dir.%03ld/f" : SWAP_NAME ".new/f",
                 i);
        if (i % 5 != 3)
            note_synced(file);
    }
    for (i = 0; i < n; i++) {
        way = (int)(i % 5);
        snprintf(path, sizeof(path), SWAP_NAME, i);
        snprintf(old, sizeof(old), "%s.old", path);
        snprintf(next, sizeof(next), way == 4 ? VOLUME "/from/dir.%03ld" : SWAP_NAME ".new", i);
        if (way == 1 || way == 2)
            removing(path);
        else
            swap_move(path, old);
        if (way == 1)
            require(rmdir(path) == 0, path);
        if (way != 3) {
            swap_move(next, path);
            continue;
        }
        swap_make(path, 1, i);
        sync_dir(VOLUME "/dirs");
        snprintf(file, sizeof(file), "%s/f", path);
        note_synced(file);
    }
    say("ext2cut: swapped\n");
}

/**
 * Save generation `g` of document `i` of `reuse_names` by way `i % 4`: its file
 * renamed to its name with `~` and a new one written there and synced, as an
 * editor that keeps a backup saves (0); the new one written with `.new` and
 * synced first, renamed to the free name and the volume synced (1); its file
 * moved into the directory old, as a log is rotated, and a new one written
 * and synced (2); or its file removed and a new one written and synced (3).
 */
static void back_save(long i, long g)
{
    char path[64], old[80], next[80];
    int way = (int)(i % 4);

    snprintf(path, sizeof(path), BACK_NAME, i);
    snprintf(old, sizeof(old), way == 2 ? VOLUME "/back/old/doc.%03ld" : BACK_NAME "~", i);
    snprintf(next, sizeof(next), "%s.new", path);
    if (way == 1) {
        put(next, 'b', g, i, 1);
        note_synced(next);
    }
    if (way == 3) {
        change(path);
        require(unlink(path) == 0, path);
    } else {
        if (g > 1)
            change(old);
        move(path, old);
        require(rename(path, old) == 0, old);
    }
    if (way == 1) {
        move(next, path);
        require(rename(next, path) == 0, path);
        sync();
    } else {
        put(path, 'b', g, i, 1);
        note_synced(path);
    }
}

/**
 * Write `n` documents, then save each BACK_ROUNDS times so that a new file
 * takes the name its last one has just left (`back_save`). Before each round
 * empty files fill the block the documents' names lie in, and the volume is
 * synced, so that the new name goes into a later block than the old one: a
 * cut that keeps the new and loses the removal of the old leaves the
 * directory two entries of one name, of which a lookup finds the old. The
 * console names each synced file, and each move and removal before it
 * begins, which waits for the host's answer.
 */
static void reuse_names(long n)
{
    char path[64];
    long i, g;
    int fd;

    require(mkdir(VOLUME "/back", 0755) == 0 && mkdir(VOLUME "/back/old", 0755) == 0, "mkdir");
    for (i = 0; i < n; i++) {
        snprintf(path, sizeof(path), BACK_NAME, i);
        put(path, 'b', 0, i, 0);
    }
    for (g = 1; g <= BACK_ROUNDS; g++) {
        for (i = 0; i < BACK_PADS; i++) {
            snprintf(path, sizeof(path), VOLUME "/back/pad.%03ld", (g - 1) * BACK_PADS + i);
            fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
            require(fd >= 0 && close(fd) == 0, path);
        }
        sync();
        for (i = 0; g == 1 && i < n; i++) {
            snprintf(path, sizeof(path), BACK_NAME, i);
            note_synced(path);
        }
        for (i = 0; i < n; i++)
            back_save(i, g);
    }
    say("ext2cut: reused names\n");
}

/** Tell the host that `edge`, "begin" or "end", of save `k` of `kind` is
 * here, and wait for its answer: the log it read then holds every write the
 * disk answered before. */
static void mark(const char *edge, const char *kind, long k)
{
    take();
    dprintf(1, "ext2cut: mark %s %s %ld\n", edge, kind, k);
    host_answer();
    give();
}

/** The microseconds from `t0` to now. */
static long since(const struct timespec *t0)
{
    struct timespec t;

    require(clock_gettime(CLOCK_MONOTONIC, &t) == 0, "clock_gettime");
    return (t.tv_sec - t0->tv_sec) * 1000000L + (t.tv_nsec - t0->tv_nsec) / 1000;
}

/** Fill `buf` with block `k` of copy `c`: the record "copyC K\n", K in nine
 * hex digits, repeated, as replay.py makes it. */
static void copy_block(char *buf, int c, long k)
{
    char rec[17];
    int at;

    snprintf(rec, sizeof(rec), "copy%d %09lx\n", c, k);
    for (at = 0; at < SIZE_BLOCK; at += 16)
        memcpy(buf + at, rec, 16);
}

/** Write the next COPY_STEP bytes of copy `c`, open as `fd`, from its block
 * `*k` on, a block a call, unsynced. */
static void copy_step(int fd, int c, long *k)
{
    static char buf[SIZE_BLOCK];
    long end = *k + COPY_STEP / SIZE_BLOCK;

    for (; *k < end; (*k)++) {
        copy_block(buf, c, *k);
        require(pwrite(fd, buf, SIZE_BLOCK, *k * SIZE_BLOCK) == SIZE_BLOCK, "write the copy");
    }
}

/**
 * Save document `i` of `saves` beside the copies as an editor does, between
 * the marks of save `k` of `kind`: generation `g` written to its name with
 * `.new` after it and synced, then renamed over it. Say the inode it took,
 * that of copy 0, and the microseconds the create, write and fsync took and
 * the rename took, which are for the record.
 */
static void save_beside(const char *kind, long k, long i, long g)
{
    char path[64], next[72], copy[64];
    struct timespec t0;
    struct stat doc, big;
    long put_us, rename_us;

    snprintf(path, sizeof(path), SAVE_NAME, i);
    snprintf(next, sizeof(next), "%s.new", path);
    snprintf(copy, sizeof(copy), COPY_NAME, 0);
    mark("begin", kind, k);
    require(clock_gettime(CLOCK_MONOTONIC, &t0) == 0, "clock_gettime");
    put(next, 's', g, i, 1);
    put_us = since(&t0);
    note_synced(next);
    change(path);
    move(next, path);
    require(clock_gettime(CLOCK_MONOTONIC, &t0) == 0, "clock_gettime");
    require(rename(next, path) == 0, path);
    rename_us = since(&t0);
    mark("end", kind, k);
    require(stat(path, &doc) == 0 && stat(copy, &big) == 0, path);
    say("ext2cut: saved %s %ld inode %lu copy %lu put %ld rename %ld\n", kind, k,
        (unsigned long)doc.st_ino, (unsigned long)big.st_ino, put_us, rename_us);
}

/**
 * Save COPY_DOCS small files beside a large one being copied whose inode
 * shares their inode table block, as an editor saves beside a `cp`: the
 * flusher stopped and the dirty thresholds raised, so that nothing but the
 * saves writes, copy 0 grows by COPY_STEP, unsynced, before each of `n`
 * saves, which take the documents in turn (`save_beside`, kind "near").
 * Empty files pad.N go first, so that copy 0 takes the first inode of a
 * table block and the documents the inodes after it. Copy 0's name is on
 * the disk before the saves; then copy 1 is made and grows by COPY_STEP,
 * and a save goes while its name is still in the cache, in the directory
 * block that takes the save's name (kind "name"); and copy 0 grows again
 * and another save goes just after a mkdir there and one in the new
 * directory, which change two inodes of copy 0's table block in order
 * (kind "mkdir"). The host counts the copies' blocks each save writes.
 */
static void copies(long n)
{
    char path[64];
    unsigned char sb[1024];
    struct stat st;
    long k, at0 = 0, at1 = 0, per;
    int fd, copy0, copy1;

    fd = open("/dev/disk0", O_RDONLY);
    require(fd >= 0 && pread(fd, sb, sizeof(sb), 1024) == sizeof(sb) && close(fd) == 0,
            "read the superblock");
    per = (1024L << (sb[24] | sb[25] << 8)) / (sb[88] | sb[89] << 8);
    require(mkdir(VOLUME "/save", 0755) == 0, "mkdir");
    for (k = 0;; k++) {
        snprintf(path, sizeof(path), VOLUME "/save/pad.%ld", k);
        fd = open(path, O_CREAT | O_WRONLY | O_EXCL, 0644);
        require(fd >= 0 && fstat(fd, &st) == 0 && close(fd) == 0, path);
        if (st.st_ino % per == 0)
            break;
    }
    snprintf(path, sizeof(path), COPY_NAME, 0);
    copy0 = open(path, O_CREAT | O_WRONLY | O_EXCL, 0644);
    require(copy0 >= 0 && fstat(copy0, &st) == 0, path);
    if ((st.st_ino - 1) % per != 0)
        fail("copy 0 took inode %lu, not the first of a table block of %ld",
             (unsigned long)st.st_ino, per);
    for (k = 0; k < COPY_DOCS; k++) {
        snprintf(path, sizeof(path), SAVE_NAME, k);
        put(path, 's', 0, k, 0);
    }
    sync();
    for (k = 0; k < COPY_DOCS; k++) {
        snprintf(path, sizeof(path), SAVE_NAME, k);
        note_synced(path);
    }
    sysctl("/proc/sys/vm/dirty_writeback_centisecs", "0");
    sysctl("/proc/sys/vm/dirty_expire_centisecs", "360000");
    sysctl("/proc/sys/vm/dirty_background_ratio", "50");
    sysctl("/proc/sys/vm/dirty_ratio", "90");
    for (k = 0; k < n; k++) {
        copy_step(copy0, 0, &at0);
        save_beside("near", k, k % COPY_DOCS, k / COPY_DOCS + 1);
    }
    snprintf(path, sizeof(path), COPY_NAME, 1);
    copy1 = open(path, O_CREAT | O_WRONLY | O_EXCL, 0644);
    require(copy1 >= 0, path);
    copy_step(copy1, 1, &at1);
    save_beside("name", 0, n % COPY_DOCS, n / COPY_DOCS + 1);
    copy_step(copy0, 0, &at0);
    require(mkdir(VOLUME "/save/d.0", 0755) == 0 && mkdir(VOLUME "/save/d.0/e", 0755) == 0,
            "mkdir");
    save_beside("mkdir", 0, (n + 1) % COPY_DOCS, (n + 1) / COPY_DOCS + 1);
    require(close(copy0) == 0 && close(copy1) == 0, "close the copies");
    say("ext2cut: saved beside the copies\n");
}

/**
 * Take two files past 2 GiB, the first of the volume to pass it, in two
 * processes: this one by an append that waits in the file-write batch, then a
 * child by a `truncate` and an `fsync` of a file whose inode lies in another
 * table block, which must exit with 0 and leave both files their sizes. The
 * superblock must have `large_file` wherever either size is on the disk.
 */
static void large(void)
{
    static char block[SIZE_BLOCK];
    char path[64];
    const char *second = VOLUME "/size/big.b";
    struct stat a, b;
    pid_t child;
    int fd, other, i, status;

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
    require(waitpid(child, &status, 0) == child, "the second large file");
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        fail("the second large file's process ends with status 0x%x", status);
    require(fstat(fd, &a) == 0 && fstat(other, &b) == 0, "stat the large files");
    if (a.st_size != SIZE_LARGE || b.st_size != SIZE_LARGE + SIZE_LARGE / 2)
        fail("the large files are %lld and %lld bytes", (long long)a.st_size, (long long)b.st_size);
    require(close(fd) == 0 && close(other) == 0, "close the large files");
}

/**
 * Run on the mounted volume the load of files that the kernel's arguments
 * name: with `cut.moves=` it is `moves` of that many things; with
 * `cut.places=` it is `places` of that many files; with
 * `cut.runtime=` it is `runtime` of that many rounds; with
 * `cut.swaps=` it is `swaps` of that many directories; with
 * `cut.update=` it is `update` of that many files; with
 * `cut.sizes=` it is `tails` of that many files and `large`; with
 * `cut.saves=` it is `saves` of that many files; with `cut.backups=` it is
 * `backups` of that many; with `cut.reuse-names=` it is `reuse_names` of that
 * many; with `cut.copy=` it is `copies` with that many
 * saves beside the copy; else `n` directories a round for `rounds` rounds,
 * with `every` between synced files, `per`
 * directories to the directory above, removed from the last back when
 * `cut.back` is given, the files behind lock files in place of the
 * directories when `cut.locks` is, and the temporary files beside them when
 * `cut.mix` is.
 */
static void file_load(long n, long rounds, long every, long per)
{
    long moved =
        opt("cut.moves=", 0) + opt("cut.places=", 0) + opt("cut.swaps=", 0) + opt("cut.update=", 0);
    long sized = opt("cut.sizes=", 0);
    long saved = opt("cut.saves=", 0);
    long backed = opt("cut.backups=", 0);
    long reused = opt("cut.reuse-names=", 0);
    long copied = opt("cut.copy=", 0);
    long set_up = opt("cut.runtime=", 0);
    pid_t mix = -1;
    long r;

    require(mkdir(VOLUME "/keep", 0755) == 0 && mkdir(VOLUME "/mix", 0755) == 0, "mkdir");
    sync();
    say("ext2cut: ready\n");
    if (strstr(cmdline, "cut.mix") != NULL) {
        mix = fork();
        require(mix >= 0, "fork");
        if (mix == 0)
            temporary();
    }
    if (opt("cut.moves=", 0) > 0)
        moves(moved);
    if (opt("cut.places=", 0) > 0)
        places(moved);
    if (set_up > 0)
        runtime(set_up);
    if (opt("cut.swaps=", 0) > 0)
        swaps(moved);
    if (opt("cut.update=", 0) > 0)
        update(moved);
    if (sized > 0) {
        require(mkdir(VOLUME "/size", 0755) == 0, "mkdir");
        tails(sized);
        large();
    }
    if (opt("cut.saves=", 0) > 0)
        saves(saved);
    if (backed > 0)
        backups(backed);
    if (reused > 0)
        reuse_names(reused);
    if (copied > 0)
        copies(copied);
    moved += sized + saved + backed + reused + copied + set_up;
    for (r = 0; moved == 0 && r < rounds; r++) {
        if (strstr(cmdline, "cut.locks") != NULL)
            locks(r, n, every, per, strstr(cmdline, "cut.back") != NULL);
        else
            tree(r, n, every, per, strstr(cmdline, "cut.back") != NULL);
    }
    if (mix > 0)
        require(kill(mix, SIGKILL) == 0 && waitpid(mix, NULL, 0) == mix, "end the loop");
}

/** Write `line` to the control file of the loop devices, whole. */
static void loop_control(const char *line)
{
    int fd = open("/dev/loop-control", O_WRONLY);

    require(fd >= 0 && write(fd, line, strlen(line)) == (ssize_t)strlen(line) && close(fd) == 0,
            line);
}

/** The device of the load's volume: the first disk, or with `cut.inside`
 * the first loop device, attached to the file root.img of the volume on that
 * disk, which is mounted at DISK. */
static const char *volume_device(void)
{
    if (strstr(cmdline, "cut.inside") == NULL)
        return "/dev/disk0";
    require(mkdir(DISK, 0755) == 0 && mount("/dev/disk0", DISK, "ext2", 0, NULL) == 0,
            "mount the disk's volume");
    loop_control("attach 0 " DISK "/root.img");
    return "/dev/loop0";
}

/**
 * Mount the volume (`volume_device`), run the load that the
 * kernel's arguments name, then unmount the volume and power off. With
 * cut.load=ops, cut.load=truncs or cut.load=renames it is one of ops.c's,
 * else a load of files (`file_load`) of
 * `cut.n=` directories a round for `cut.rounds=` rounds, `cut.every=` and
 * `cut.group=`. With `cut.check` it mounts the volume as it is and no more
 * (`check_mount`). The console does not echo the host's answers, which
 * would split its lines.
 */
int main(void)
{
    long n, rounds, every, per;
    struct termios tty;
    int fd;

    require((mkdir("/proc", 0555) == 0 || errno == EEXIST) &&
                mount("proc", "/proc", "proc", 0, NULL) == 0,
            "mount proc");
    fd = open("/proc/cmdline", O_RDONLY);
    require(fd >= 0 && read(fd, cmdline, sizeof(cmdline) - 1) >= 0 && close(fd) == 0,
            "/proc/cmdline");
    require(pipe(token) == 0 && write(token[1], "c", 1) == 1, "the console's token");
    if (strstr(cmdline, "cut.check") != NULL)
        check_mount();
    n = opt("cut.n=", 1000);
    rounds = opt("cut.rounds=", 2);
    every = opt("cut.every=", 50);
    per = opt("cut.group=", GROUP);
    require(n > 0 && rounds > 0 && every > 1 && per > 0, "the load's arguments");
    if (tcgetattr(0, &tty) == 0) {
        tty.c_lflag &= ~(tcflag_t)ECHO;
        tcsetattr(0, TCSANOW, &tty);
    }
    /* A trap's failed read stops the mount, which `errors=remount-ro` asks. */
    require(mkdir(VOLUME, 0755) == 0 &&
                mount(volume_device(), VOLUME, "ext2", 0,
                      strstr(cmdline, "cut.trap") != NULL ? "errors=remount-ro" : NULL) == 0,
            "mount the volume");
    if (strstr(cmdline, "cut.load=ops") != NULL)
        ops_load();
    else if (strstr(cmdline, "cut.load=truncs") != NULL)
        truncs_load();
    else if (strstr(cmdline, "cut.load=renames") != NULL)
        renames_load();
    else
        file_load(n, rounds, every, per);
    sync();
    say("ext2cut: done\n");
    require(umount(VOLUME) == 0, "unmount the volume");
    if (strstr(cmdline, "cut.inside") != NULL) {
        loop_control("detach 0");
        require(umount(DISK) == 0, "unmount the disk's volume");
    }
    say("ext2cut: unmounted\n");
    reboot(RB_POWER_OFF);
    require(0, "power off");
    return 1;
}
