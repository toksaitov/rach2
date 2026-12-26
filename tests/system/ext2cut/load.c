/*
 * load.c: process 1 of the ext2cut cases, which runs the load whose writes
 * the host logs and then cuts at points of: either many directories with a
 * small file each, made and removed, or many files each written behind a lock
 * file as Nix writes its store, some synced and named on the console, beside
 * a loop of temporary files made and removed in turn; or files moved, put in
 * their places as Steam puts an update's, linked into a new copy of a runtime
 * as Steam's container does, given a name a second time, cut and made longer,
 * or saved by a rename over them, also beside a large copy that shares their
 * inode table block; or, with cut.load=ops,
 * the operations of ops.c by several processes, or its loads of truncates
 * beside new directories and of renames in one directory block, or that of
 * maps.c, of stores through shared mappings, or one of ../ext4/forced.c, which
 * force the rare cases of a journal; or, with `cut.check`, the mount of a
 * volume a cut left, which the kernel checks, and its fill. With `cut.linux`
 * the kernel is Linux, for the ext4cut suite.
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
#include <sys/klog.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "cut.h"

#define FILE_BYTES 2500
#define GROUP      250 /* the directories to a directory, without `cut.group=` */
#define PLACES     40  /* the directories `places` moves into, which replay.py has too */

/* The files `runtime` links into each copy, enough that their names take two
 * blocks of the copy's directory, and that name, which replay.py has too. */
#define COPY_FILES 120
#define COPY_FILE  "a-file-of-the-runtime-with-a-long-name.%ld"

/* The names that `again` gives twice, which replay.py has too: 20 of them
 * fill a block of the directory, so that a name made again after another has
 * taken its place goes into another block. */
#define AGAIN_NAME  VOLUME "/again/d/%c-%0190ld"
#define AGAIN_DIR   VOLUME "/again/e/%c-%0190ld"
/* The last of the files of `again` that part the others' inodes, which
 * replay.py has too, and how many they are: a block of the inode table. */
#define AGAIN_LAST  999
#define AGAIN_APART 16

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

/* The load `copies`, which replay.py and check.py know too: the bytes a copy
 * grows by before each save, written a block at a time, each block its
 * 16-byte record repeated (`copy_block`); and the documents saved beside it
 * in turn, the first COPY_DOCS files of `saves`. */
#define COPY_STEP (1024 * 1024)
#define COPY_DOCS 4
#define COPY_NAME VOLUME "/save/copy.%d"

/* FS_IOC_GETVERSION of <linux/fs.h>, which musl lacks: the generation of an
 * inode, which the kernel writes as an int. */
#define FS_IOC_GETVERSION _IOR('v', 1, long)

/* `closed`: the files of a batch; the empty files made between a batch's
 * directories and its files, whose inodes fill a table block; those of the
 * one batch with more files than ext2 keeps the lists of, 512; the names
 * looked up in vain to push every other name out of the kernel's name cache,
 * whose limit is 65536; and the logs of a batch, with the bytes each has
 * before it grows in the block it has. */
#define CLOSED_BATCH 12
#define CLOSED_PADS  16
#define CLOSED_MANY  600
#define CLOSED_NAMES 70000
#define CLOSED_LOGS  4
#define LOG_BYTES    1000

/* `commits`: where the disk with the host's git and its libraries goes, the
 * repository, the files each commit changes, and the write-back's times in
 * hundredths of a second, as the kernel has them and as the load sets them. */
#define GIT_TOOL   "/tool"
#define GIT_TREE   VOLUME "/git"
#define GIT_FILES  4
#define GIT_EXPIRE "/proc/sys/vm/dirty_expire_centisecs"
#define GIT_WAKE   "/proc/sys/vm/dirty_writeback_centisecs"

/* The most disks a Linux guest gives the names Rach2 gives its own. */
#define LINUX_DISKS 26
/* The most partitions of a disk that Rach2 knows, PART_MAX of its kernel. */
#define LINUX_PARTS 15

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
 * Copy the text of the kernel's argument `key`, such as `cut.fs=`, up to the
 * next space into `buf` of `room` bytes, or `dflt` when the command line has
 * none; return `buf`.
 */
const char *argument(const char *key, const char *dflt, char *buf, size_t room)
{
    const char *at = word(key);

    if (at == NULL)
        snprintf(buf, room, "%s", dflt);
    else
        snprintf(buf, room, "%.*s", (int)strcspn(at, " \n"), at);
    return buf;
}

/**
 * Mount `dev`, a disk that holds a volume of the type `cut.fs=` names, ext2
 * without it, at VOLUME with `flags` and the options of `cut.opts=`, joined
 * by commas. `cut.trap` adds errors=remount-ro, since its failed read must
 * stop the mount. Return what mount(2) does.
 */
int mount_volume(const char *dev, unsigned long flags)
{
    char type[16], more[128], options[160];

    argument("cut.opts=", "", more, sizeof(more));
    snprintf(options, sizeof(options), "%s%s%s", more,
             more[0] != '\0' && strstr(cmdline, "cut.trap") != NULL ? "," : "",
             strstr(cmdline, "cut.trap") != NULL ? "errors=remount-ro" : "");
    return mount(dev, VOLUME, argument("cut.fs=", "ext2", type, sizeof(type)), flags,
                 options[0] != '\0' ? options : NULL);
}

/**
 * Make a Linux guest, which `cut.linux` names, look as the loads expect: load
 * the module of its disks, /virtio_blk.ko, mount the devices and /sys, and
 * give each disk the name Rach2 gives it, /dev/diskN for /dev/vdX, and each
 * partition, /dev/diskNpK for /dev/vdXK.
 */
static void on_linux(void)
{
    char from[16], to[32];
    int i, k, fd = open("/virtio_blk.ko", O_RDONLY);

    require(fd >= 0 && syscall(SYS_finit_module, fd, "", 0) == 0 && close(fd) == 0,
            "load the disks' module");
    require((mkdir("/dev", 0755) == 0 || errno == EEXIST) &&
                mount("dev", "/dev", "devtmpfs", 0, NULL) == 0,
            "mount the devices");
    require((mkdir("/sys", 0555) == 0 || errno == EEXIST) &&
                mount("sys", "/sys", "sysfs", 0, NULL) == 0,
            "mount /sys");
    for (i = 0; i < LINUX_DISKS; i++) {
        snprintf(from, sizeof(from), "/dev/vd%c", 'a' + i);
        snprintf(to, sizeof(to), "/dev/disk%d", i);
        if (access(from, F_OK) != 0)
            break;
        require(symlink(from + strlen("/dev/"), to) == 0, to);
        for (k = 1; k <= LINUX_PARTS; k++) {
            snprintf(from, sizeof(from), "/dev/vd%c%d", 'a' + i, k);
            snprintf(to, sizeof(to), "/dev/disk%dp%d", i, k);
            require(access(from, F_OK) != 0 || symlink(from + strlen("/dev/"), to) == 0, to);
        }
    }
    require(i > 0, "the guest has no disk");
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

/** End the process `pid` of the load, `what` it was in words, by a kill. The
 * console is held meanwhile: a process that is killed while it writes a line
 * never gives the console back, and the next line would wait for ever. */
void end_process(pid_t pid, const char *what)
{
    take();
    require(kill(pid, SIGKILL) == 0 && waitpid(pid, NULL, 0) == pid, what);
    give();
}

/** Write a line of the console, as `say` does, and return the first character
 * of the host's answer to it. The line goes in one piece and begins a new one,
 * since the kernel may have a word on a failed disk at any time. */
int question(const char *fmt, ...)
{
    va_list ap;
    char line[128], c, first = '\0';
    int n;

    take();
    va_start(ap, fmt);
    n = snprintf(line, sizeof(line), "\next2cut: ");
    n += vsnprintf(line + n, sizeof(line) - (size_t)n - 1, fmt, ap);
    va_end(ap);
    require(n < (int)sizeof(line) - 1, "a question of one line");
    line[n++] = '\n';
    require(write(1, line, (size_t)n) == n, "write a line of the console");
    do {
        require(read(0, &c, 1) == 1, "the host's answer");
        if (first == '\0')
            first = c;
    } while (c != '\n');
    give();
    return first;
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

/**
 * Tell the host that step `i` is about to put the end of the file of maps.c at
 * `size`, and wait for its answer: a cut from then on may find it there.
 */
void move_end(unsigned i, long size)
{
    take();
    dprintf(1, "ext2cut: ending %u %ld\n", i, size);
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

/** Name the file `path` of `size` bytes, at most a chunk, as synced, with its
 * digest. */
static void note_sized(const char *path, int size)
{
    static const long long first = 0;
    int fd = open(path, O_RDONLY);

    require(fd >= 0, path);
    say("ext2cut: synced f %s %d %08lx\n", path, size, digest(fd, size, &first, 1));
    require(close(fd) == 0, path);
}

/** Name the file `path`, which holds FILE_BYTES bytes, as synced. */
static void note_synced(const char *path)
{
    note_sized(path, FILE_BYTES);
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
static void fill_volume(void)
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

/** On the kernel with the lock checker, tell the host how many reports it has
 * made, whether it still checks, and how often a journal's handle stands among
 * its orders. `cut.abba` has it report two locks of its own first, so that the
 * host can be seen to fail for it. */
static void lock_reports(void)
{
    static char text[1 << 20];
    const char *p, *reports, *state;
    size_t n = 0;
    ssize_t got;
    int fd = open("/proc/lockdep", O_RDONLY), handles = 0;

    if (fd < 0)
        return;
    while (n < sizeof(text) - 1 && (got = read(fd, text + n, sizeof(text) - 1 - n)) > 0)
        n += (size_t)got;
    require(close(fd) == 0, "/proc/lockdep");
    text[n] = '\0';
    for (p = text; (p = strstr(p, "jbd2_handle")) != NULL; p++)
        handles++;
    if (strstr(cmdline, "cut.abba") != NULL) {
        require(mkdir("/d", 0700) == 0 && mount("d", "/d", "debugfs", 0, NULL) == 0, "debugfs");
        fd = open("/d/lockdep/inject", O_WRONLY);
        require(fd >= 0 && write(fd, "abba", 4) == 4 && close(fd) == 0, "a report of the checker");
    }
    fd = open("/proc/lockdep_stats", O_RDONLY);
    require(fd >= 0 && (got = read(fd, text, sizeof(text) - 1)) > 0 && close(fd) == 0,
            "/proc/lockdep_stats");
    text[got] = '\0';
    reports = strstr(text, " reports:");
    state = strstr(text, " checking:");
    require(reports != NULL && state != NULL, "the lock checker's counts");
    say("ext2cut: checker %ld %s %d\n", strtol(reports + strlen(" reports:"), NULL, 10),
        strstr(state, "off") != NULL ? "off" : "on", handles);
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
        if (mount_volume(dev, 0) != 0) {
            dprintf(1, "ext2cut: disk %ld %s: mount fails: %s\n", i, label, strerror(errno));
            continue;
        }
        dprintf(1, "ext2cut: disk %ld %s: mounted %s\n", i, label,
                read_only() ? "read-only" : "writable");
        sync();
        require(umount(VOLUME) == 0, "unmount the volume");
        dprintf(1, "ext2cut: disk %ld %s: unmounted\n", i, label);
    }
    lock_reports();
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
    require(mkdir(VOLUME, 0755) == 0 && mount_volume("/dev/disk0", 0) == 0, "mount the volume");
    if (read_only()) {
        dprintf(1, "ext2cut: mounted read-only\n");
    } else {
        dprintf(1, "ext2cut: mounted writable\n");
        if (strstr(cmdline, "cut.fill") != NULL)
            fill_volume();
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

/** Look up CLOSED_NAMES names that are not there, so that the names of the
 * files made before leave the name cache, and their nodes leave memory. */
static void forget_names(void)
{
    char path[64];
    struct stat st;
    long i;

    for (i = 0; i < CLOSED_NAMES; i++) {
        snprintf(path, sizeof(path), VOLUME "/keep/none.%ld", i);
        require(stat(path, &st) != 0 && errno == ENOENT, path);
    }
}

/** The way of file `i` of `closed` (`close_file`), 0 to 7: one for all files
 * of two batches, since a rename or an unlink may write to the disk what the
 * files of another way wait for. */
static int closed_way(long i)
{
    return (int)(i / CLOSED_BATCH / 2 % 8);
}

/** Write log `i` of `closed`, its first LOG_BYTES bytes, synced, or with `more`
 * the rest at its end, with no sync: a larger size in the block it has, which
 * must not reach the disk before the bytes. */
static void log_write(long i, int more)
{
    static char buf[FILE_BYTES];
    int from = more ? LOG_BYTES : 0, to = more ? FILE_BYTES : LOG_BYTES;
    char path[64];
    int fd;

    snprintf(path, sizeof(path), VOLUME "/closed/old/log.%ld", i);
    if (more)
        change(path);
    fd = open(path, O_CREAT | O_WRONLY | O_APPEND, 0644);
    pattern(buf, 'g', 0, i);
    require(fd >= 0 && write(fd, buf + from, to - from) == to - from, path);
    require((more || fsync(fd) == 0) && close(fd) == 0, path);
    if (!more)
        note_sized(path, LOG_BYTES);
}

/** Make the empty file `path`. */
static void make_empty(const char *path)
{
    int fd = open(path, O_CREAT | O_WRONLY | O_EXCL, 0644);

    require(fd >= 0 && close(fd) == 0, path);
}

/** Make the new directories of file `i` of `closed`, for the ways that have
 * some (`close_file`), below one the disk has, `at`, of its place in the
 * batch, so that no other file's sync writes their names. The first's name
 * goes into `dir` of `room` bytes. */
static void close_dirs(long i, char *dir, size_t room)
{
    int way = closed_way(i);

    snprintf(dir, room, VOLUME "/closed/at.%ld/new.%ld", i % CLOSED_BATCH, i);
    if (way == 1 || way >= 4)
        make_new(dir, way != 5);
}

/**
 * Write and close file `i` of `closed` and give it the name it is synced
 * under, into `path` of `room` bytes, with no sync. By way (`closed_way`)
 * the file is made in a directory the disk has (0) or in the last of three
 * new ones below `dir` (1); renamed into another directory the disk has (2);
 * given a name there by `link`, its first removed (3); given one in the last
 * of three new directories, its first kept (4); made in a new directory that
 * is then renamed into another (5); and synced, then renamed into the last of
 * three new directories, or made there empty, for the caller to sync that
 * directory alone (6, 7).
 */
static void close_file(long i, const char *dir, char *path, size_t room)
{
    char first[64], to[64];
    int way = closed_way(i);

    snprintf(first, sizeof(first), VOLUME "/closed/old/f.%ld", i);
    snprintf(to, sizeof(to), VOLUME "/closed/to/d.%ld", i);
    if (way == 0)
        snprintf(path, room, "%s", first);
    else if (way == 1 || way == 4 || way == 6)
        snprintf(path, room, "%.63s/a/b/f", dir);
    else if (way == 7)
        snprintf(path, room, "%.63s/a/b/e", dir);
    else if (way == 5)
        snprintf(path, room, "%.63s/f", dir);
    else
        snprintf(path, room, VOLUME "/closed/to/f.%ld", i);
    if (way == 7) {
        make_empty(path);
        return;
    }
    put(way == 1 || way == 5 ? path : first, 'c', 0, i, way == 6);
    if (way == 6) {
        note_synced(first);
        move(first, path);
    }
    if (way == 2 || way == 6)
        require(rename(first, path) == 0, path);
    if (way == 3 || way == 4)
        require(link(first, path) == 0, path);
    if (way == 3)
        require(unlink(first) == 0, first);
    if (way == 5) {
        dir_move(dir, to);
        require(rename(dir, to) == 0, to);
        snprintf(path, room, "%s/f", to);
    }
}

/**
 * Write and close `n` files, CLOSED_BATCH at a time (`close_file`), then open
 * each of the batch again and sync it alone, by fsync and by fdatasync in
 * turn, the last first, or by an fsync of its directory alone when the file
 * was synced before it moved there or is empty. In every other batch the nodes
 * of the files have left memory before the first sync (`forget_names`), in one
 * of them after more than ext2 keeps the lists of. The console names each file
 * once its sync has returned: from then on it must be there with its bytes.
 * Before the syncs CLOSED_LOGS logs, whose inodes lie beside the files', grow
 * and are closed (`log_write`), and nobody syncs them.
 */
static void closed(long n)
{
    static char path[CLOSED_BATCH][96], dir[CLOSED_BATCH][64];
    char pad[64];
    long i, k, pads;
    int fd;

    require(mkdir(VOLUME "/closed", 0755) == 0 && mkdir(VOLUME "/closed/old", 0755) == 0 &&
                mkdir(VOLUME "/closed/to", 0755) == 0,
            "mkdir");
    for (k = 0; k < CLOSED_BATCH; k++) {
        snprintf(pad, sizeof(pad), VOLUME "/closed/at.%ld", k);
        require(mkdir(pad, 0755) == 0, pad);
    }
    sync();
    for (i = 0; i + CLOSED_BATCH <= n; i += CLOSED_BATCH) {
        for (k = 0; k < CLOSED_LOGS; k++)
            log_write(i + k, 0);
        for (k = 0; k < CLOSED_BATCH; k++)
            close_dirs(i + k, dir[k], sizeof(dir[k]));
        pads = i / CLOSED_BATCH == 3 ? CLOSED_MANY : CLOSED_PADS;
        for (k = 0; k < pads; k++) {
            snprintf(pad, sizeof(pad), VOLUME "/closed/pad.%ld.%ld", i, k);
            make_empty(pad);
        }
        for (k = 0; k < CLOSED_BATCH; k++)
            close_file(i + k, dir[k], path[k], sizeof(path[k]));
        for (k = 0; k < CLOSED_LOGS; k++)
            log_write(i + k, 1);
        if (i / CLOSED_BATCH % 2 == 1)
            forget_names();
        for (k = CLOSED_BATCH - 1; k >= 0; k--) {
            if (closed_way(i) >= 6) {
                snprintf(pad, sizeof(pad), "%s/a/b", dir[k]);
                sync_dir(pad);
                if (closed_way(i) == 6)
                    note_synced(path[k]);
                else
                    say("ext2cut: synced f %s 0 %08lx\n", path[k], 0UL);
                continue;
            }
            fd = open(path[k], O_RDONLY);
            require(fd >= 0 && (k % 2 ? fsync(fd) : fdatasync(fd)) == 0 && close(fd) == 0, path[k]);
            note_synced(path[k]);
        }
    }
    say("ext2cut: closed\n");
}

/** Run git in the repository of `commits` with the arguments `a`, `b` and `c`,
 * and wait until it has ended well. Git has its own defaults, or with
 * `cut.shipped` the configuration that our systems give it, which check.py
 * puts beside it. */
static void git(const char *a, const char *b, const char *c)
{
    char *const env[] = {"HOME=/",
                         "PATH=" GIT_TOOL,
                         "GIT_EXEC_PATH=" GIT_TOOL,
                         "LD_LIBRARY_PATH=" GIT_TOOL,
                         strstr(cmdline, "cut.shipped") ? "GIT_CONFIG_SYSTEM=" GIT_TOOL "/gitconfig"
                                                        : "GIT_CONFIG_NOSYSTEM=1",
                         "GIT_AUTHOR_NAME=cut",
                         "GIT_AUTHOR_EMAIL=cut@localhost",
                         "GIT_COMMITTER_NAME=cut",
                         "GIT_COMMITTER_EMAIL=cut@localhost",
                         NULL};
    char *argv[] = {"git", "-C", GIT_TREE, (char *)a, (char *)b, (char *)c, NULL};
    int status = -1;
    pid_t pid = fork();

    require(pid >= 0, "fork");
    if (pid == 0) {
        execve(GIT_TOOL "/git", argv, env);
        _exit(127);
    }
    require(waitpid(pid, &status, 0) == pid, a);
    if (status != 0)
        fail("git %s ends with status 0x%x", a, status);
}

/**
 * What happens on the volume behind commit `i` of `commits`: a sync of the
 * whole (2), another program's fdatasync of a file the disk has (1), the
 * write-back, which finds everything old (3), or nothing before the next
 * commit (0).
 */
static void behind_commit(long i)
{
    char text[32];
    int fd, n;

    if (i % 4 == 2)
        sync();
    if (i % 4 == 1) {
        n = snprintf(text, sizeof(text), "%08ld", i);
        fd = open(VOLUME "/ready", O_WRONLY);
        require(fd >= 0 && pwrite(fd, text, n, 0) == n && fdatasync(fd) == 0 && close(fd) == 0,
                "another program's sync");
    }
    if (i % 4 == 3) {
        sysctl(GIT_EXPIRE, "5");
        sysctl(GIT_WAKE, "5");
        usleep(400000);
        sysctl(GIT_WAKE, "500");
        sysctl(GIT_EXPIRE, "3000");
    }
}

/**
 * Make a git repository on the volume with the git of the second disk, and
 * `n` commits in it, each of GIT_FILES files changed and one made in a new
 * directory, with the subject its number. Git syncs none of what it writes.
 * The first commit is synced, and /ready made behind it: from then on a cut
 * must leave a repository whose branch and index name only what is there. The
 * host is told each commit that a sync has covered. With `cut.packed` git has
 * packed the branch before each commit, by `git gc` or `git pack-refs`, so that
 * the commit makes the branch's name anew; with `cut.tags` by `pack-refs`
 * alone, and each commit gets a tag, whose object and name are new too.
 */
static void commits(long n)
{
    char path[64], subject[32], tag[32];
    int tags = strstr(cmdline, "cut.tags") != NULL;
    long i, k;

    require(mkdir(GIT_TOOL, 0755) == 0 &&
                mount("/dev/disk1", GIT_TOOL, "ext2", MS_RDONLY, NULL) == 0,
            "mount git's disk");
    /* The RAM root takes no symbolic link, and git names its loader there. */
    require(mkdir("/lib64", 0755) == 0 && mount(GIT_TOOL, "/lib64", NULL, MS_BIND, NULL) == 0,
            "git's loader");
    require(mkdir(GIT_TREE, 0755) == 0, GIT_TREE);
    git("init", "-q", "-bmain");
    for (i = 1; i <= n; i++) {
        snprintf(path, sizeof(path), GIT_TREE "/new.%ld", i);
        require(mkdir(path, 0755) == 0, path);
        snprintf(path, sizeof(path), GIT_TREE "/new.%ld/f", i);
        put(path, 'n', 0, i, 0);
        for (k = 0; k < GIT_FILES; k++) {
            snprintf(path, sizeof(path), GIT_TREE "/f.%ld", k);
            put(path, 'f', i, k, 0);
        }
        snprintf(subject, sizeof(subject), "-m%ld", i);
        git("add", "-A", ".");
        if (i > 1 && strstr(cmdline, "cut.packed") != NULL)
            git(i % 3 == 0 ? "gc" : "pack-refs", i % 3 == 0 ? "-q" : "--all", NULL);
        if (i > 1 && tags)
            git("pack-refs", "--all", NULL);
        git("commit", "-q", subject);
        if (tags) {
            snprintf(tag, sizeof(tag), "t%ld", i);
            git("tag", subject, tag);
        }
        if (i == 1) {
            sync();
            put(VOLUME "/ready", 'r', 0, 0, 1);
            sync();
        } else {
            behind_commit(i);
        }
        if (i == 1 || i % 4 == 2)
            say("ext2cut: did committed %ld\n", i);
    }
    say("ext2cut: committed\n");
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

/** Remove the name `path` of a synced file, which has no other or is made
 * again; the host hears of it first. */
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
    end_process(pid, "end the syncs");
    say("ext2cut: set up\n");
}

/**
 * The same with the names of `n` directories, for `again`: each holds a
 * synced file, which is removed with its only name, and then the directory.
 * A link takes the room of its name, which is given again in another block, to
 * a new directory with a new synced file in it, to a new synced file, or by
 * the rename of a file synced long before.
 */
static void again_dirs(long n)
{
    char dir[256], file[264], fill[64], other[256];
    long i, k;

    snprintf(fill, sizeof(fill), VOLUME "/again/w.%d", AGAIN_LAST);
    require(mkdir(VOLUME "/again/e", 0755) == 0, "mkdir");
    for (i = 0; i < n; i++) {
        snprintf(dir, sizeof(dir), AGAIN_DIR, 'a', i);
        snprintf(file, sizeof(file), AGAIN_DIR "/f", 'a', i);
        snprintf(other, sizeof(other), VOLUME "/again/u.%ld", i);
        require(mkdir(dir, 0755) == 0, dir);
        put(file, 'a', 0, i, 0);
        put(other, 'a', 1, i, 0);
    }
    sync();
    for (i = 0; i < n; i++) {
        snprintf(file, sizeof(file), AGAIN_DIR "/f", 'a', i);
        snprintf(other, sizeof(other), VOLUME "/again/u.%ld", i);
        note_synced(file);
        note_synced(other);
    }
    for (k = 0; k < n; k++) {
        i = k * 23 % n;
        snprintf(dir, sizeof(dir), AGAIN_DIR, 'a', i);
        snprintf(file, sizeof(file), AGAIN_DIR "/f", 'a', i);
        remove_last(file);
        removing(dir);
        require(rmdir(dir) == 0, dir);
        snprintf(other, sizeof(other), AGAIN_DIR, 'h', i);
        require(link(fill, other) == 0, other);
        if (k % 3 == 2) {
            snprintf(other, sizeof(other), VOLUME "/again/u.%ld", i);
            move(other, dir);
            require(rename(other, dir) == 0, dir);
            continue;
        }
        require(k % 3 == 1 || mkdir(dir, 0755) == 0, dir);
        put(k % 3 == 1 ? dir : file, 'a', 1, i, 1);
        note_synced(k % 3 == 1 ? dir : file);
    }
}

/**
 * Give `n` names a second time: `n` files have a name each in one directory
 * and another outside it, all synced. Then, a file of another block after
 * each, its name in the directory is removed. Of every fourth file the last
 * name goes too, and a new synced file takes its inode. In place of the
 * others' a link to one more file takes the room, and the name is made again
 * in another block: for a new file, synced or written with all else by a
 * sync, or by the rename of a file synced long before. So a name left on the
 * disk would stand twice in the directory, and lead to the older file, or
 * name an inode given again. The file of the links and those renamed have
 * inodes in other blocks of the table than the `n`, whose counts wait for
 * the removals, so that nothing but the directory's own order puts a removal
 * before the rename. The console names each file synced and each change
 * before it. Then the names of directories go the same way (`again_dirs`).
 */
static void again(long n)
{
    char name[256], keep[64], fill[64], other[256];
    long i, k;

    require(mkdir(VOLUME "/again", 0755) == 0 && mkdir(VOLUME "/again/d", 0755) == 0 &&
                mkdir(VOLUME "/again/keep", 0755) == 0,
            "mkdir");
    for (i = 0; i < n; i++) {
        snprintf(keep, sizeof(keep), VOLUME "/again/keep/%ld", i);
        snprintf(name, sizeof(name), AGAIN_NAME, 'a', i);
        put(keep, 'a', 0, i, 0);
        require(link(keep, name) == 0, name);
    }
    for (i = AGAIN_LAST - AGAIN_APART + 1; i <= AGAIN_LAST; i++) {
        snprintf(fill, sizeof(fill), VOLUME "/again/w.%ld", i);
        put(fill, 'w', 0, i, 0);
    }
    for (i = 0; i < n; i++) {
        snprintf(other, sizeof(other), VOLUME "/again/t.%ld", i);
        put(other, 'a', 1, i, 0);
    }
    sync();
    for (i = 0; i < n; i++) {
        snprintf(keep, sizeof(keep), VOLUME "/again/keep/%ld", i);
        snprintf(name, sizeof(name), AGAIN_NAME, 'a', i);
        snprintf(other, sizeof(other), VOLUME "/again/t.%ld", i);
        note_synced(keep);
        note_synced(name);
        note_synced(other);
    }
    for (k = 0; k < n; k++) {
        i = k * 23 % n;
        snprintf(keep, sizeof(keep), VOLUME "/again/keep/%ld", i);
        snprintf(name, sizeof(name), AGAIN_NAME, 'a', i);
        remove_last(name);
        if (k % 4 == 3) {
            remove_last(keep);
            snprintf(other, sizeof(other), VOLUME "/again/w.%ld", i);
            put(other, 'w', 0, i, 1);
            note_synced(other);
            continue;
        }
        snprintf(other, sizeof(other), AGAIN_NAME, 'h', i);
        require(link(fill, other) == 0, other);
        if (k % 4 == 2) {
            snprintf(other, sizeof(other), VOLUME "/again/t.%ld", i);
            move(other, name);
            require(rename(other, name) == 0, name);
            continue;
        }
        put(name, 'a', 1, i, k % 4 == 0);
        if (k % 4 == 1)
            sync();
        note_synced(name);
    }
    again_dirs(n / 2);
    say("ext2cut: given again\n");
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

/** Run `tails` of `n` files and then `large`, in a directory of their own. */
static void sizes(long n)
{
    require(mkdir(VOLUME "/size", 0755) == 0, "mkdir");
    tails(n);
    large();
}

/**
 * Run on the mounted volume each load of files that the kernel's arguments
 * ask for, `cut.NAME=` with a count, and return how many there were. The host
 * is told each name first, as in `named_load`.
 */
static int counted_loads(void)
{
    static const struct {
        const char *name;
        void (*run)(long count);
    } loads[] = {{"moves", moves},     {"places", places},   {"closed", closed},
                 {"commits", commits}, {"runtime", runtime}, {"again", again},
                 {"sizes", sizes},     {"saves", saves},     {"copy", copies}};
    char key[32];
    long count;
    size_t i;
    int ran = 0;

    for (i = 0; i < sizeof(loads) / sizeof(loads[0]); i++) {
        snprintf(key, sizeof(key), "cut.%s=", loads[i].name);
        count = opt(key, 0);
        if (count > 0) {
            say("ext2cut: load %s\n", loads[i].name);
            loads[i].run(count);
            ran++;
        }
    }
    return ran;
}

/**
 * Run on the mounted volume the loads of files that the kernel's arguments
 * name with a count (`counted_loads`); without one, `tree`: `n` directories a
 * round for `rounds` rounds, with `every` between synced files, `per`
 * directories to the directory above, removed from the last back when
 * `cut.back` is given; or `locks`, the files behind lock files in place of the
 * directories, when `cut.locks` is. The temporary files are beside them when
 * `cut.mix` is given.
 */
static void file_load(long n, long rounds, long every, long per)
{
    void (*run)(long, long, long, long, int) = tree;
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
    if (counted_loads() == 0) {
        if (strstr(cmdline, "cut.locks") != NULL)
            run = locks;
        say("ext2cut: load %s\n", run == locks ? "locks" : "tree");
        for (r = 0; r < rounds; r++)
            run(r, n, every, per, strstr(cmdline, "cut.back") != NULL);
    }
    if (mix > 0)
        end_process(mix, "end the loop");
}

/**
 * Run the load that the kernel's argument `cut.load=` names, one of ops.c's or
 * that of maps.c, and return 1; 0 when there is no such argument. The host is
 * told the name first, and refuses a guest that did not tell it, since a
 * program built before the load was written would run another in its place.
 */
static int named_load(void)
{
    static const struct {
        const char *name;
        void (*run)(void);
    } loads[] = {{"ops", ops_load},         {"truncs", truncs_load}, {"renames", renames_load},
                 {"mapped", mapped_load},   {"first", first_load},   {"broken", broken_load},
                 {"mounts", mounts_load},   {"last", last_load},     {"upon", upon_load},
                 {"trees", trees_load},     {"damage", damage_load}, {"writing", writing_load},
                 {"naming", naming_load},   {"runs", runs_load},     {"stranger", stranger_load},
                 {"growing", growing_load}, {"tight", tight_load}};
    char name[32];
    size_t i;

    if (strstr(cmdline, "cut.load=") == NULL)
        return 0;
    argument("cut.load=", "", name, sizeof(name));
    for (i = 0; i < sizeof(loads) / sizeof(loads[0]); i++) {
        if (strcmp(loads[i].name, name) == 0) {
            say("ext2cut: load %s\n", name);
            loads[i].run();
            return 1;
        }
    }
    if (forced_load(name))
        return 1;
    fail("no load is named %s", name);
}

/**
 * Mount the volume, the whole of the first disk, run the load that the
 * kernel's arguments name, then unmount the volume and power off: that of
 * `cut.load=` (`named_load`), or else a load of files (`file_load`) of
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
    if (strstr(cmdline, "cut.linux") != NULL)
        on_linux();
    if (strstr(cmdline, "cut.check") != NULL)
        check_mount();
    /* A line of the kernel would part a line the host waits for: it shows its
     * warnings alone (SYSLOG_ACTION_CONSOLE_LEVEL), and Linux, which warns of a
     * busy host too, its errors. */
    require(klogctl(8, NULL, strstr(cmdline, "cut.linux") != NULL ? 4 : 5) == 0,
            "the console's level");
    n = opt("cut.n=", 1000);
    rounds = opt("cut.rounds=", 2);
    every = opt("cut.every=", 50);
    per = opt("cut.group=", GROUP);
    require(n > 0 && rounds > 0 && every > 1 && per > 0, "the load's arguments");
    if (tcgetattr(0, &tty) == 0) {
        tty.c_lflag &= ~(tcflag_t)ECHO;
        tcsetattr(0, TCSANOW, &tty);
    }
    require(mkdir(VOLUME, 0755) == 0, "mkdir the mount point");
    /* Three loads mount their volumes themselves. */
    require(strstr(cmdline, "cut.load=mounts") != NULL ||
                strstr(cmdline, "cut.load=trees") != NULL ||
                strstr(cmdline, "cut.load=damage") != NULL || mount_volume("/dev/disk0", 0) == 0,
            "mount the volume");
    if (!named_load())
        file_load(n, rounds, every, per);
    sync();
    say("ext2cut: done\n");
    require(umount(VOLUME) == 0, "unmount the volume");
    lock_reports();
    say("ext2cut: unmounted\n");
    reboot(RB_POWER_OFF);
    require(0, "power off");
    return 1;
}
