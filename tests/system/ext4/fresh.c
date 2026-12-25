/*
 * fresh.c: the loads of the ext4 suite for the fresh blocks of a file, which a
 * write takes as unwritten ones and which the volume is told of later
 * (rach2/sys/fs/ext2_fresh.c): files still being written at the flusher's turns
 * and then closed, files that get a name while they are written, and files
 * whose note of fresh blocks is full. None of them is synced but where a load
 * says so. What a cut may leave of them, cases.py says.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "../ext2cut/cut.h"

#ifndef RENAME_EXCHANGE
#define RENAME_EXCHANGE 2
#endif

#define DIR   VOLUME "/p0"
#define TURN  "/proc/sys/vm/dirty_writeback_centisecs"
/* The runs of fresh blocks that a file's note has room for (EXT2_FRESH_RUNS),
 * the blocks from one run to the next and the first run's place. */
#define NOTE  32
#define APART 6
#define FIRST 2

/* The file whose sync has the journal commit, and nothing told of others. */
static int other = -1;

/** Begin a load: its directory, and the file of `commit`, both synced. */
static void begin(void)
{
    enter(opt("cut.seed=", 6988), 0);
    require(mkdir(DIR, 0755) == 0, "mkdir");
    other = open(DIR "/a.1", O_CREAT | O_EXCL | O_RDWR, 0644);
    require(other >= 0, DIR "/a.1");
    sync();
}

/** End a load: its flusher is the kernel's own again, and no file is open. */
static void end(void)
{
    sysctl(TURN, "500");
    require(close(other) == 0, DIR "/a.1");
}

/** Have the journal commit all that is in it now. */
static void commit(void)
{
    static mode_t mode = 0600;

    require(fchmod(other, mode ^= 0060) == 0 && fsync(other) == 0, "an fsync beside the files");
}

/* A file that a load has open: its name, its number, by which its records know
 * it, its descriptor and its size. */
struct file {
    char name[48];
    unsigned id;
    int fd;
    long size;
};

/** Make file `id` with the ending `end` on its name, and leave it open. */
static struct file make(unsigned id, const char *end)
{
    struct file f;

    snprintf(f.name, sizeof(f.name), DIR "/a.%x%s", id, end);
    f.id = id;
    f.size = 0;
    f.fd = open(f.name, O_CREAT | O_EXCL | O_RDWR, 0644);
    require(f.fd >= 0, f.name);
    return f;
}

/** The inode of `f`. */
static unsigned long inode(const struct file *f)
{
    struct stat st;

    require(fstat(f->fd, &st) == 0, f->name);
    return (unsigned long)st.st_ino;
}

/** Add `n` records to `f`, as its generation `gen`. */
static void append(struct file *f, unsigned gen, long n)
{
    require(put_records(f->fd, f->id, gen, f->size, n * RECORD), "a record: the volume is full");
    f->size += n * RECORD;
}

/** Close `f`, have the journal commit, and tell the host that the file is on
 * the disk whole. */
static void finish(const struct file *f)
{
    unsigned long ino = inode(f);

    require(close(f->fd) == 0, f->name);
    commit();
    say("ext2cut: did closed %s %lu %ld\n", f->name, ino, f->size);
}

/**
 * Append to two files in turn while the flusher wakes every 50 ms, with a
 * commit now and then that names neither, `cut.rounds=` pairs of files one
 * after the other. Then close them, the second one after another turn.
 */
void writing_load(void)
{
    long rounds = opt("cut.rounds=", 3), pieces = opt("cut.pieces=", 10), r, k;
    struct file f[2];

    begin();
    sysctl(TURN, "5");
    for (r = 0; r < rounds; r++) {
        f[0] = make((unsigned)(2 + 2 * r), "");
        f[1] = make((unsigned)(3 + 2 * r), "");
        for (k = 0; k < pieces; k++) {
            append(&f[0], 1, 1 + chance(400));
            append(&f[1], 1, 1 + chance(400));
            usleep((useconds_t)(1000 * chance(40)));
            if (k % 3 == 2)
                commit();
        }
        finish(&f[0]);
        append(&f[1], 1, 200);
        usleep(120000);
        finish(&f[1]);
    }
    end();
}

/** Tell the host that `name` is to lead to `f`, with all that it has now from
 * the first moment on. */
static void to_name(const char *name, const struct file *f)
{
    say("ext2cut: did named %s %lu %ld\n", name, inode(f), f->size);
}

/** The same once it does and the journal has committed. */
static void has_name(const char *name, const struct file *f)
{
    say("ext2cut: did covered %s %lu\n", name, inode(f));
}

/** The ways in which a file that is being written gets a name in `naming`. */
enum way { OVER, EXCHANGE, EXCHANGE_BOTH, FREE, LINK, WAYS };

/** Give the file `f` a name by way `way`: that of `old`, or a new one. */
static void give_name(enum way way, const struct file *old, const struct file *f)
{
    char name[56];

    snprintf(name, sizeof(name), "%s%s", old->name,
             way == FREE   ? ".free"
             : way == LINK ? ".link"
                           : "");
    to_name(name, f);
    if (way == EXCHANGE || way == EXCHANGE_BOTH) {
        to_name(f->name, old);
        require(syscall(SYS_renameat2, AT_FDCWD, f->name, AT_FDCWD, name, RENAME_EXCHANGE) == 0,
                "exchange");
        commit();
        has_name(f->name, old);
    } else {
        require((way == LINK ? link(f->name, name) : rename(f->name, name)) == 0, name);
        commit();
    }
    has_name(name, f);
}

/**
 * Give a file that is open and was never synced a name, in each way: over a
 * synced file, by an exchange with a synced one and with one that is as new and
 * open as it is, by a rename to a free name and by a link. Each is done with
 * the flusher asleep, so that all of the file is fresh, and again with some of
 * it told by a turn. The file is written on under its new name and then closed.
 */
void naming_load(void)
{
    struct file f, old;
    unsigned id = 2;
    int turned, way;

    begin();
    for (turned = 0; turned < 2; turned++) {
        sysctl(TURN, turned ? "5" : "0");
        for (way = 0; way < WAYS; way++, id++) {
            old = make(id, "");
            append(&old, 1, 300 + chance(400));
            if (way != EXCHANGE_BOTH) {
                require(fsync(old.fd) == 0, old.name);
                sync_path(DIR);
                say("ext2cut: did old %s %lu %ld\n", old.name, inode(&old), old.size);
            }
            f = make(id, ".new");
            append(&f, 2, 100 + chance(400));
            if (turned)
                usleep(120000);
            append(&f, 2, 100 + chance(400));
            commit();
            give_name((enum way)way, &old, &f);
            append(&f, 2, 100 + chance(400));
            commit();
            require(close(f.fd) == 0 && close(old.fd) == 0, "close");
            commit();
        }
    }
    end();
}

/** The writes that the volume's disk has done so far. */
static long writes(void)
{
    static char text[4096];
    const char *at;
    long done;
    int fd = open("/proc/diskstats", O_RDONLY);
    ssize_t n = 0;

    require(fd >= 0 && (n = read(fd, text, sizeof(text) - 1)) > 0 && close(fd) == 0,
            "/proc/diskstats");
    text[n] = '\0';
    at = strstr(text, " disk0 ");
    require(at != NULL && sscanf(at, " disk0 %*u %*u %*u %*u %ld", &done) == 1,
            "a line of /proc/diskstats");
    return done;
}

/** Write block `at` of `f`, as its generation `gen`, which says when it was
 * written. */
static void put_block(struct file *f, unsigned gen, long at)
{
    require(put_records(f->fd, f->id, gen, (long long)at * CHUNK, CHUNK),
            "a block: the volume is full");
    f->size = f->size > (at + 1) * CHUNK ? f->size : (at + 1) * CHUNK;
}

/**
 * Have a turn of the flusher find a note with no room (`fresh_splits`), in
 * three forms: the first run of the note has got a block before the part whose
 * data the turn wrote; one before it and one behind; and one before it when
 * that part is two extents, as blocks written backwards are. The turn begins
 * with the write of the flusher's period, and the blocks come once the disk,
 * which is slow, has done its first write, and before its last: cases.py reads
 * from the log that they did. `cut.only=` makes one form alone.
 */
void runs_load(void)
{
    static const char *const form[] = {"end", "middle", "extents"};
    long only = opt("cut.only=", -1), had, k, i;
    struct file f;
    unsigned gen;

    begin();
    sysctl(TURN, "0");
    for (k = 0; k < 3; k++) {
        if (only >= 0 && k != only)
            continue;
        f = make((unsigned)(2 + k), "");
        for (i = 0, gen = 1; i < NOTE - 1; i++) {
            put_block(&f, gen++, APART * i + FIRST + (k == 2));
            put_block(&f, gen++, APART * i + FIRST + (k != 2));
        }
        commit();
        say("ext2cut: did form %s %s %lu\n", form[k], f.name, inode(&f));
        had = writes();
        sysctl(TURN, "5");
        while (writes() == had)
            ;
        put_block(&f, gen++, FIRST - 1);
        if (k == 1)
            put_block(&f, gen++, FIRST + 2);
        put_block(&f, gen, APART * NOTE + FIRST);
        sysctl(TURN, "0");
        /* The turn has ended once the disk has done nothing for a while. */
        do {
            had = writes();
            usleep(300000);
        } while (writes() != had);
        commit();
        say("ext2cut: did turned %s\n", f.name);
        finish(&f);
    }
    end();
}
