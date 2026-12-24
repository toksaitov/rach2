/*
 * saves.c: two loads of the ext4 suite: files saved by renames of which only
 * the last is synced, with a large file removed behind each round; and a
 * volume with a journal in a file of another, written while the outer one is
 * and while memory is short. The records are those of the other loads. What a
 * cut may leave of them, cases.py says.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../ext2cut/cut.h"

/* The files of a round of `last`, and the most bytes of one. */
#define FILES  6
#define MOST   (16 * CHUNK)
/* The most chunks of a file here. */
#define CHUNKS 2048

/** Write `len` bytes of records to `fd` as generation `gen` of file `id`. */
static void fill(int fd, unsigned id, unsigned gen, long len)
{
    long at, n;

    for (at = 0; at < len; at += n) {
        n = len - at < 65536 ? len - at : 65536;
        require(put_records(fd, id, gen, at, n), "a record: the volume is full");
    }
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

/** End the process `pid` of `beside`. */
static void end(pid_t pid)
{
    require(kill(pid, SIGKILL) == 0 && waitpid(pid, NULL, 0) == pid, "end a process");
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
            end(pid);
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

/** Take `cut.hog=` MiB of memory, write to each page, and give it back,
 * without end. */
static void hogging(void)
{
    size_t bytes = (size_t)opt("cut.hog=", 40) << 20;
    char *p;

    for (;;) {
        p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED)
            continue;
        memset(p, 1, bytes);
        munmap(p, bytes);
    }
}

/** Make files below the directory `dir`, `n` of them or without end when `n`
 * is 0, each synced with its name, of which every third goes again. The host
 * is told of each with the word `kind`. */
static void synced_files(const char *dir, const char *kind, unsigned n)
{
    long size;
    char name[64];
    char c = strcmp(kind, "inner") == 0 ? 'a' : 'b';
    unsigned id;
    int fd;

    for (id = 1; n == 0 || id <= n; id++) {
        size = RECORD * (1 + chance(MOST / RECORD));
        snprintf(name, sizeof(name), "%s/%c.%x", dir, c, id);
        fd = open(name, O_CREAT | O_EXCL | O_RDWR, 0644);
        require(fd >= 0, name);
        fill(fd, id, 1, size);
        require(fsync(fd) == 0, name);
        sync_path(dir);
        say("ext2cut: did %s %s %ld %08lx\n", kind, name, size, sum_of(fd, size));
        require(close(fd) == 0, name);
        if (id % 3 == 0) {
            snprintf(name, sizeof(name), "%s/%c.%x", dir, c, id - 2);
            say("ext2cut: did remove %s\n", name);
            require(unlink(name) == 0, name);
        }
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
    synced_files(VOLUME "/p1", "outer", 0);
}

/**
 * Mount the volume in the file /inner.img, every block of which is written
 * first, by a loop device, and make `cut.files=` synced files there while
 * another process makes synced files on the volume the image is in and a third
 * keeps memory short.
 */
void upon_load(void)
{
    static const char attach[] = "attach 0 " VOLUME "/inner.img", detach[] = "detach 0";
    char type[16];
    struct stat st;
    pid_t more[2];
    int fd = open(VOLUME "/inner.img", O_RDWR);

    enter(opt("cut.seed=", 6988), 0);
    require(fd >= 0 && fstat(fd, &st) == 0 && fallocate(fd, 0, 0, st.st_size) == 0 &&
                fsync(fd) == 0 && close(fd) == 0,
            "write every block of the image");
    sync();
    say("ext2cut: did image %ld\n", (long)st.st_size);
    fd = open("/dev/loop-control", O_WRONLY);
    require(fd >= 0 && write(fd, attach, sizeof(attach) - 1) == (ssize_t)sizeof(attach) - 1,
            "attach the image");
    argument("cut.fs=", "ext2", type, sizeof(type));
    require(mkdir("/in", 0755) == 0 && mount("/dev/loop0", "/in", type, 0, NULL) == 0,
            "mount the image");
    require(mkdir("/in/p0", 0755) == 0 && mkdir(VOLUME "/p1", 0755) == 0, "mkdir");
    more[0] = beside(outer);
    more[1] = beside(hogging);
    synced_files("/in/p0", "inner", (unsigned)opt("cut.files=", 60));
    end(more[0]);
    end(more[1]);
    require(umount("/in") == 0, "unmount the image");
    require(write(fd, detach, sizeof(detach) - 1) == (ssize_t)sizeof(detach) - 1 && close(fd) == 0,
            "detach the image");
}
