/*
 * fresh.c: the loads of the ext4 suite for the fresh blocks of a file, which a
 * write takes as unwritten ones and which the volume is told of later
 * (rach2/sys/fs/ext2_fresh.c): files still being written at the flusher's turns
 * and then closed, files that get a name while they are written, files that get
 * blocks ahead of their writes, and files whose note of fresh blocks is full.
 * None of them is synced but where a load says so. And one for the bytes of old
 * files: another user reads files whose blocks nobody has written whole. What a
 * cut may leave of them, cases.py says.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../ext2cut/cut.h"

#ifndef RENAME_EXCHANGE
#define RENAME_EXCHANGE 2
#endif
#ifndef FALLOC_FL_KEEP_SIZE
#define FALLOC_FL_KEEP_SIZE 1
#endif
#ifndef FALLOC_FL_PUNCH_HOLE
#define FALLOC_FL_PUNCH_HOLE 2
#endif
#ifndef FALLOC_FL_ZERO_RANGE
#define FALLOC_FL_ZERO_RANGE 16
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

/* The files of `growing` that grow at once, one for each way in which a file
 * comes to its end there. */
enum end { CLOSED, IDLE, CUT, SYNCED, ENDS };

/** Whether `f` has two blocks or more behind its end, beside a node of its
 * tree. */
static int has_ahead(const struct file *f)
{
    struct stat st;
    long bs;

    require(fstat(f->fd, &st) == 0, f->name);
    bs = (long)st.st_blksize;
    return st.st_blocks * 512L >= (f->size + bs - 1) / bs * bs + 3 * bs;
}

/** Append to each of the files `f` by turns, a few records at a time, until all
 * have grown `steps` times and have blocks ahead, and have the journal commit
 * now and then and at the end, when the host is told so. */
static void grow(struct file f[ENDS], unsigned gen, long steps)
{
    long k, i, all = 0;

    for (k = 0; k < 400 && (k < steps || all < ENDS); k++) {
        for (i = 0; i < ENDS; i++)
            append(&f[i], gen, 1 + chance(60));
        for (i = all = 0; i < ENDS; i++)
            all += has_ahead(&f[i]);
        if (k % 30 == 29)
            commit();
    }
    require(all == ENDS, "blocks ahead for every file");
    for (i = 0; i < ENDS; i++)
        say("ext2cut: did ahead %s %lu %ld\n", f[i].name, inode(&f[i]), f[i].size);
    commit();
}

/** Have the volume full while the files `f` have blocks ahead, the flusher
 * asleep: one more file takes all that is free, for which they give theirs
 * back. The host is told so, they are closed, and that one is removed. */
static void called_back(struct file f[ENDS], unsigned id)
{
    struct file all = make(id, "");
    long i;

    require(fallocate(all.fd, FALLOC_FL_KEEP_SIZE, 0, 1LL << 30) != 0 && errno == ENOSPC,
            "a volume that gets full");
    commit();
    for (i = 0; i < ENDS; i++) {
        require(!has_ahead(&f[i]), "blocks ahead on a full volume");
        say("ext2cut: did idle %s %lu %ld\n", f[i].name, inode(&f[i]), f[i].size);
    }
    for (i = 0; i < ENDS; i++)
        finish(&f[i]);
    require(unlink(all.name) == 0 && close(all.fd) == 0, all.name);
    commit();
}

/**
 * Four files grow side by side by small writes, so that each has blocks that it
 * did not write yet, and come to their end in one way each: closed; left alone
 * until the flusher has given those blocks back, which the host is told of, and
 * then closed; cut in the middle; and synced. The last two grow again before
 * their close. The flusher wakes every 50 ms, in every other of the
 * `cut.rounds=` rounds of files not before a file is to stand idle. In a round
 * more the volume gets full while the four have such blocks (`called_back`).
 */
void growing_load(void)
{
    long rounds = opt("cut.rounds=", 4), r, i;
    struct file f[ENDS];

    begin();
    for (r = 0; r < rounds; r++) {
        sysctl(TURN, r % 2 ? "5" : "0");
        for (i = 0; i < ENDS; i++)
            f[i] = make((unsigned)(2 + ENDS * r + i), "");
        grow(f, 1, 40);
        finish(&f[CLOSED]);
        f[CUT].size = f[CUT].size / RECORD / 2 * RECORD;
        say("ext2cut: did halved %s %lu %ld\n", f[CUT].name, inode(&f[CUT]), f[CUT].size);
        require(ftruncate(f[CUT].fd, f[CUT].size) == 0, "ftruncate");
        require(fsync(f[SYNCED].fd) == 0, "fsync");
        for (i = 0; i < 40; i++) {
            append(&f[CUT], 2, 1 + chance(60));
            append(&f[SYNCED], 2, 1 + chance(60));
        }
        commit();
        sysctl(TURN, "5");
        usleep(300000);
        commit();
        say("ext2cut: did idle %s %lu %ld\n", f[IDLE].name, inode(&f[IDLE]), f[IDLE].size);
        for (i = IDLE; i < ENDS; i++)
            finish(&f[i]);
    }
    sysctl(TURN, "0");
    for (i = 0; i < ENDS; i++)
        f[i] = make((unsigned)(2 + ENDS * r + i), "");
    grow(f, 1, 40);
    called_back(f, (unsigned)(2 + ENDS * r + ENDS));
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

/* The files of `stranger`, the most chunks of one and the user who reads them.
 */
#define STRANGE  45
#define WIDE     12
#define STRANGER 1000

/* What the writer and the reader of `stranger` share: the last file made, and
 * how often the reader has read the newest files through. */
struct look {
    volatile unsigned last;
    volatile unsigned long done;
};

/** Read `len` bytes of the file `name` into `buf` in the way `way`: through the
 * cache, past it, or its first page by a mapping; return the bytes had. The
 * page goes through a pipe, which says EFAULT where a truncation has just taken
 * it away. */
static long look_at(const char *name, int way, char *buf, long len)
{
    int fd = open(name, O_RDONLY | (way == 1 ? O_DIRECT : 0)), p[2];
    char *page;
    long n;

    if (fd < 0)
        return 0;
    if (way < 2) {
        n = pread(fd, buf, (size_t)len, 0);
        require(n >= 0 || way == 1, "read as another user");
    } else {
        page = mmap(NULL, CHUNK, PROT_READ, MAP_SHARED, fd, 0);
        require(page != MAP_FAILED && pipe(p) == 0, "map as another user");
        n = write(p[1], page, CHUNK);
        require(n < 0 ? errno == EFAULT : read(p[0], buf, CHUNK) == n, "read a mapped page");
        require(munmap(page, CHUNK) == 0 && close(p[0]) == 0 && close(p[1]) == 0, "unmap");
    }
    require(close(fd) == 0, name);
    return n < 0 ? 0 : n;
}

/** Fail unless each of the `n` bytes `buf` of file `id` is zero or the one its
 * record has there. A store into a mapped page is seen as it goes on, so a
 * record may have come in part. */
static void own_only(const char *buf, long n, unsigned id, const char *name, int way)
{
    static char own[WIDE * CHUNK];
    long at;

    records(own, id, 1, 0, sizeof(own));
    for (at = 0; at < n; at++) {
        if (buf[at] != 0 && buf[at] != own[at])
            fail("%s shows another user bytes not its own at %ld, read by way %d: %.31s", name, at,
                 way, buf + at);
    }
}

/** As STRANGER, read the newest files in each way, without end. */
static void stranger(struct look *look)
{
    static char buf[WIDE * CHUNK] __attribute__((aligned(CHUNK)));
    char name[48];
    unsigned id, k;
    int way;

    require(setgid(STRANGER) == 0 && setuid(STRANGER) == 0, "become another user");
    for (;; look->done++) {
        for (k = 0; k < 2; k++) {
            id = look->last > k ? look->last - k : 0;
            snprintf(name, sizeof(name), DIR "/a.%x", id);
            for (way = 0; id >= 2 && way < 3; way++)
                own_only(buf, look_at(name, way, buf, sizeof(buf)), id, name, way);
        }
    }
}

/** Wait until the stranger `pid` has read the files through as they are now,
 * and have the journal commit. The stranger may not power the guest off, so
 * what it finds ends the run here. */
static void looked(const struct look *look, pid_t pid)
{
    const struct timespec nap = {0, 100000};
    unsigned long from = look->done;

    while (look->done < from + 2) {
        if (waitpid(pid, NULL, WNOHANG) != 0)
            fail("the reader has ended");
        nanosleep(&nap, NULL);
    }
    commit();
}

/** Write `n` records at record `r` of chunk `c` of `f`. */
static void some(const struct file *f, long c, long r, long n)
{
    require(put_records(f->fd, f->id, 1, (long long)c * CHUNK + r * RECORD, n * RECORD),
            "a record: the volume is full");
}

/** Change the blocks of `f` by fallocate(2) with the flags `mode`, from record
 * `r` of chunk `c` on for `n` chunks, where its map has that mode. */
static void blocks(const struct file *f, int mode, long c, long r, long n)
{
    require(fallocate(f->fd, mode, (long long)c * CHUNK + r * RECORD, n * CHUNK) == 0 ||
                errno == EOPNOTSUPP,
            "fallocate");
}

/** Store a record into page `c` of `f` through a mapping. */
static void store(const struct file *f, long c)
{
    char *page = mmap(NULL, CHUNK, PROT_READ | PROT_WRITE, MAP_SHARED, f->fd, c * CHUNK);

    require(page != MAP_FAILED, "map a file");
    records(page + 17 * RECORD, f->id, 1, c * CHUNK + 17 * RECORD, RECORD);
    require(munmap(page, CHUNK) == 0, "unmap a file");
}

/** Do step `step`, 0 to 2, of the file `f`, one of nine kinds by its number:
 * each leaves a part of a block that no write has filled. */
static void strange_step(const struct file *f, int step)
{
    switch (f->id % 9 * 3 + (unsigned)step) {
    case 0: /* reserved blocks, one of them written in part */
        blocks(f, 0, 0, 0, WIDE);
        break;
    case 1:
        some(f, 3, 5, 7);
        break;
    case 2:
        some(f, 7, 100, 28);
        break;
    case 3: /* cut inside a block and made longer again */
        some(f, 0, 0, 6 * 128 + 50);
        break;
    case 4:
        require(ftruncate(f->fd, 2 * CHUNK + 9 * RECORD) == 0, f->name);
        break;
    case 5:
        require(ftruncate(f->fd, WIDE * CHUNK) == 0, f->name);
        break;
    case 6: /* written behind a gap */
        some(f, 3, 100, 10);
        break;
    case 7:
        some(f, 5, 1, 1);
        break;
    case 9: /* the end of the last block passed over */
        some(f, 0, 0, 2 * 128 - 64);
        break;
    case 10:
        some(f, 2, 10, 118);
        break;
    case 12: /* a hole that begins and ends inside a block */
    case 15: /* the same of a range zeroed */
        some(f, 0, 0, 8 * 128);
        break;
    case 13:
        blocks(f, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 1, 20, 3);
        break;
    case 16:
        blocks(f, FALLOC_FL_ZERO_RANGE, 1, 20, 3);
        break;
    case 14:
    case 17:
        some(f, 2, 30, 3);
        break;
    case 18: /* stores into the pages of a hole */
        require(ftruncate(f->fd, WIDE * CHUNK) == 0, f->name);
        break;
    case 19:
        store(f, 2);
        break;
    case 20:
        store(f, 0);
        break;
    case 21: /* reserved blocks behind the end, which then passes them */
        some(f, 0, 0, 128 + 3);
        break;
    case 22:
        blocks(f, FALLOC_FL_KEEP_SIZE, 0, 0, WIDE);
        break;
    case 23:
        require(ftruncate(f->fd, 9 * CHUNK) == 0, f->name);
        break;
    case 24: /* cut to nothing, and one record behind a gap */
        some(f, 0, 0, 8 * 128);
        break;
    case 25:
        require(ftruncate(f->fd, 0) == 0, f->name);
        break;
    case 26:
        some(f, 4, 60, 1);
        break;
    default:
        break;
    }
}

/**
 * On a disk whose free blocks hold the bytes of old files, make files with
 * blocks that are written in part or not at all, `cut.files=` of them, each in
 * three steps, while another user reads the two newest all the time, through
 * the cache, past it and by a mapping, and must find zeros where nobody wrote.
 * After each step the reader has read them through and the journal commits.
 * The flusher wakes every 50 ms.
 */
void stranger_load(void)
{
    long files = opt("cut.files=", STRANGE), i;
    struct look *look =
        mmap(NULL, sizeof(*look), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    struct file f;
    pid_t pid;
    int step;

    require(look != MAP_FAILED, "memory to share");
    begin();
    sysctl(TURN, "5");
    pid = fork();
    require(pid >= 0, "fork");
    if (pid == 0)
        stranger(look);
    for (i = 0; i < files; i++) {
        f = make((unsigned)(2 + i), "");
        look->last = f.id;
        for (step = 0; step < 3; step++) {
            strange_step(&f, step);
            looked(look, pid);
        }
        require(close(f.fd) == 0, f.name);
    }
    say("ext2cut: did looked %ld files %lu times\n", files, look->done);
    end_process(pid, "end the reader");
    end();
}
