/*
 * saves.c: three loads of the ext4 suite: files saved by renames of which only
 * the last is synced, with a large file removed behind each round; a volume
 * with a journal in a file of another, written while the outer one is and
 * while memory is short; and the same with transactions as large as the cache
 * lets them be and with the outer volume full. The records are those of the
 * other loads. What a cut may leave of them, cases.py says.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../ext2cut/cut.h"

/* The files of a round of `last`, and the most bytes of one. */
#define FILES  6
#define MOST   (16 * CHUNK)
/* The most chunks of a file here. */
#define CHUNKS 2048
/* The directories of a crowd: a change of each is more blocks than two
 * transactions of the case `tight` may have. */
#define CROWD  800
/* The number of the file that all of them name. */
#define SHARED 0xfffu

/** Write `len` bytes of records to `fd` as generation `gen` of file `id`.
 * Returns 0 when the volume is full, else 1. */
static int filled(int fd, unsigned id, unsigned gen, long len)
{
    long at, n;

    for (at = 0; at < len; at += n) {
        n = len - at < 65536 ? len - at : 65536;
        if (!put_records(fd, id, gen, at, n))
            return 0;
    }
    return 1;
}

/** The same where the volume must have room. */
static void fill(int fd, unsigned id, unsigned gen, long len)
{
    require(filled(fd, id, gen, len), "a record: the volume is full");
}

/** The digest of the file open as `fd`, of `size` bytes. */
static unsigned long sum_of(int fd, long size)
{
    static long long chunks[CHUNKS];
    int n;

    for (n = 0; n < CHUNKS && n * (long)CHUNK < size; n++)
        chunks[n] = n;
    require(n < CHUNKS, "a digest of too many chunks");
    return digest(fd, size, chunks, n);
}

/** Start a process that runs `work` until it is killed. */
static pid_t beside(void (*work)(void))
{
    pid_t pid = fork();

    require(pid >= 0, "fork");
    if (pid == 0) {
        work();
        _exit(0);
    }
    return pid;
}

/** Call sync without end. */
static void syncing(void)
{
    for (;;)
        sync();
}

/** Write generation `gen` of file `id` to a second name and rename it over the
 * file; return its descriptor. The host is told the size and digest of each,
 * and knows a file by them. */
static int save(unsigned id, unsigned gen)
{
    long size = RECORD * (1 + chance(MOST / RECORD));
    char name[64], more[80];
    int fd;

    snprintf(name, sizeof(name), VOLUME "/p0/a.%x", id);
    snprintf(more, sizeof(more), "%s.new", name);
    fd = open(more, O_CREAT | O_EXCL | O_RDWR, 0644);
    require(fd >= 0, more);
    fill(fd, id, gen, size);
    say("ext2cut: did made %s %u %ld %08lx\n", name, gen, size, sum_of(fd, size));
    require(rename(more, name) == 0, name);
    return fd;
}

/**
 * Save FILES files `cut.rounds=` times, each by a rename over it, and sync the
 * last alone: the sync answers for all of them, since each rename and the
 * bytes behind it are in its transaction or an older one. In every third round
 * another process syncs too. Behind each round a synced file of 64 KiB to 5 MiB
 * is removed with no sync.
 */
void last_load(void)
{
    long rounds = opt("cut.rounds=", 12), r, size;
    unsigned id;
    char big[64];
    pid_t pid = 0;
    int fd = -1;

    enter(opt("cut.seed=", 6988), 0);
    require(mkdir(VOLUME "/p0", 0755) == 0, "mkdir");
    for (r = 0; r <= rounds; r++) {
        if (r % 3 == 2)
            pid = beside(syncing);
        say("ext2cut: did begin %ld\n", r);
        for (id = 1; id <= FILES; id++) {
            fd = save(id, (unsigned)r + 1);
            if (id < FILES)
                require(close(fd) == 0, "close");
        }
        require(fsync(fd) == 0 && close(fd) == 0, "sync the last file");
        say("ext2cut: did last %ld\n", r);
        if (r % 3 == 2)
            end_process(pid, "end a process");
        id = 0x100 + (unsigned)r;
        size = r % 3 == 0 ? 5L << 20 : r % 3 == 1 ? 1L << 20 : 65536;
        snprintf(big, sizeof(big), VOLUME "/p0/a.%x", id);
        fd = open(big, O_CREAT | O_EXCL | O_RDWR, 0644);
        require(fd >= 0, big);
        fill(fd, id, 1, size);
        require(fsync(fd) == 0, big);
        sync_path(VOLUME "/p0");
        say("ext2cut: did big %s %ld %08lx\n", big, size, sum_of(fd, size));
        require(close(fd) == 0, big);
        say("ext2cut: did remove %s\n", big);
        require(unlink(big) == 0, big);
        /* The removal reaches the disk by the next round's sync, or by the
         * journal's own clock. */
        if (r % 4 == 3)
            usleep(300000);
    }
}

/** Leave `cut.spare=` KiB of memory available, without end. */
static void pressing(void)
{
    press(opt("cut.spare=", 1024));
}

/** The path of file `id` of the kind `kind` below `dir`, in `buf`. */
static const char *named(char buf[64], const char *dir, const char *kind, unsigned id)
{
    snprintf(buf, 64, "%s/%c.%x", dir, strcmp(kind, "inner") == 0 ? 'a' : 'b', id);
    return buf;
}

/** Remove file `id` of `synced_file`'s, and tell the host first. */
static void synced_gone(const char *dir, const char *kind, unsigned id)
{
    char name[64];

    say("ext2cut: did remove %s\n", named(name, dir, kind, id));
    require(unlink(name) == 0, name);
}

/** Make file `id` below the directory `dir`, synced with its name, and tell the
 * host of it with the word `kind`. Returns 0, with nothing left of it and the
 * host told nothing, when the volume is full, else 1. */
static int synced_file(const char *dir, const char *kind, unsigned id)
{
    long size = RECORD * (1 + chance(MOST / RECORD));
    char name[64];
    int fd = open(named(name, dir, kind, id), O_CREAT | O_EXCL | O_RDWR, 0644);

    if (fd < 0 && errno == ENOSPC)
        return 0;
    require(fd >= 0, name);
    if (!filled(fd, id, 1, size)) {
        require(close(fd) == 0 && unlink(name) == 0, name);
        return 0;
    }
    require(fsync(fd) == 0, name);
    sync_path(dir);
    say("ext2cut: did %s %s %ld %08lx\n", kind, name, size, sum_of(fd, size));
    require(close(fd) == 0, name);
    return 1;
}

/** Make files below the directory `dir`, `n` of them from the number `id` on or
 * without end when `n` is 0, each synced with its name, of which every third
 * goes again. The host is told of each with the word `kind`. */
static void synced_files(const char *dir, const char *kind, unsigned id, unsigned n)
{
    unsigned end = id + n;

    for (; n == 0 || id < end; id++) {
        require(synced_file(dir, kind, id), "a file: the volume is full");
        if (id % 3 == 0)
            synced_gone(dir, kind, id - 2);
        /* What stays must not fill the outer volume before the inner load
         * has ended. */
        if (n == 0)
            usleep(20000);
    }
}

/** Write synced files on the outer volume without end. */
static void outer(void)
{
    enter(opt("cut.seed=", 6988), 1);
    synced_files(VOLUME "/p1", "outer", 1, 0);
}

/** Write every block of the file /inner.img, mount the volume in it at /in by a
 * loop device, and make /in/p0 and /v/p1. */
static void image_mount(void)
{
    static const char attach[] = "attach 0 " VOLUME "/inner.img";
    char type[16];
    struct stat st;
    int fd = open(VOLUME "/inner.img", O_RDWR);

    require(fd >= 0 && fstat(fd, &st) == 0 && fallocate(fd, 0, 0, st.st_size) == 0 &&
                fsync(fd) == 0 && close(fd) == 0,
            "write every block of the image");
    sync();
    say("ext2cut: did image %ld\n", (long)st.st_size);
    fd = open("/dev/loop-control", O_WRONLY);
    require(fd >= 0 && write(fd, attach, sizeof(attach) - 1) == (ssize_t)sizeof(attach) - 1 &&
                close(fd) == 0,
            "attach the image");
    argument("cut.fs=", "ext2", type, sizeof(type));
    require(mkdir("/in", 0755) == 0 && mount("/dev/loop0", "/in", type, 0, NULL) == 0,
            "mount the image");
    require(mkdir("/in/p0", 0755) == 0 && mkdir(VOLUME "/p1", 0755) == 0, "mkdir");
}

/** Unmount the volume of `image_mount` and detach its device. */
static void image_unmount(void)
{
    static const char detach[] = "detach 0";
    int fd = open("/dev/loop-control", O_WRONLY);

    require(umount("/in") == 0, "unmount the image");
    require(fd >= 0 && write(fd, detach, sizeof(detach) - 1) == (ssize_t)sizeof(detach) - 1 &&
                close(fd) == 0,
            "detach the image");
}

/**
 * Mount the volume in the file /inner.img, every block of which is written
 * first, by a loop device, and make `cut.files=` synced files there while
 * another process makes synced files on the volume the image is in and a third
 * keeps memory short, which must have made the kernel take pages back.
 */
void upon_load(void)
{
    pid_t more[2];

    enter(opt("cut.seed=", 6988), 0);
    image_mount();
    more[0] = beside(outer);
    more[1] = beside(pressing);
    synced_files("/in/p0", "inner", 1, (unsigned)opt("cut.files=", 60));
    end_process(more[0], "end a process");
    end_process(more[1], "end a process");
    was_short();
    image_unmount();
}

/** Make the crowd of `dir`: CROWD directories and a file beside them. */
static void crowd_make(const char *dir)
{
    char name[64];
    int k, fd;

    for (k = 0; k < CROWD; k++) {
        snprintf(name, sizeof(name), "%s/d.%x", dir, (unsigned)k);
        require(mkdir(name, 0755) == 0, name);
    }
    snprintf(name, sizeof(name), "%s/a.%x", dir, SHARED);
    fd = open(name, O_CREAT | O_EXCL | O_WRONLY, 0644);
    require(fd >= 0, name);
    fill(fd, SHARED, 1, RECORD);
    require(close(fd) == 0, name);
}

/** Give the file of the crowd of `dir` a name in each of its directories, or
 * with `on` 0 take them back, with no sync, so that the journal ends each
 * transaction only when it has the most blocks it may. */
static void crowd_turn(const char *dir, int on)
{
    char one[64], name[64];
    int k;

    snprintf(one, sizeof(one), "%s/a.%x", dir, SHARED);
    for (k = 0; k < CROWD; k++) {
        snprintf(name, sizeof(name), "%s/d.%x/a.%x", dir, (unsigned)k, SHARED);
        require((on ? link(one, name) : unlink(name)) == 0, name);
    }
}

/** On the outer volume, turn the crowd and make synced files until the volume
 * is full, and then remove them but for the last two, without end. */
static void outer_full(void)
{
    unsigned first = 1, id = 1;
    int on;

    enter(opt("cut.seed=", 6988), 1);
    for (on = 1;; on = !on) {
        crowd_turn(VOLUME "/p1", on);
        while (synced_file(VOLUME "/p1", "outer", id))
            id++;
        say("ext2cut: did full %u\n", id);
        for (; first + 2 < id; first++)
            synced_gone(VOLUME "/p1", "outer", first);
    }
}

/**
 * The load of `upon` with the three things at once that leave a journal the
 * least room: a cache whose share, and not the length of the log, bounds a
 * transaction, on both volumes; the one volume in a file of the other; and no
 * block free on the outer one, whose image is given all its blocks before.
 * `cut.rounds=` times a crowd of directories changes on the inner volume and
 * `cut.files=` synced files are made there, while another process does so on
 * the outer one until it is full, and a third keeps memory short.
 */
void tight_load(void)
{
    unsigned rounds = (unsigned)opt("cut.rounds=", 4), n = (unsigned)opt("cut.files=", 15), r;
    pid_t more[2];

    enter(opt("cut.seed=", 6988), 0);
    image_mount();
    crowd_make("/in/p0");
    crowd_make(VOLUME "/p1");
    fill_to(opt("cut.leave=", 64));
    sync();
    say("ext2cut: did tight\n");
    more[0] = beside(outer_full);
    more[1] = beside(pressing);
    for (r = 0; r < rounds; r++) {
        crowd_turn("/in/p0", r % 2 == 0);
        synced_files("/in/p0", "inner", 1 + r * n, n);
    }
    end_process(more[0], "end a process");
    end_process(more[1], "end a process");
    was_short();
    image_unmount();
}
