/*
 * forced.c: the loads of the ext4 suite that each force one thing a journal
 * has to get right: a block that was metadata and is a file's now, a journal
 * that is full and goes round, the largest transaction, a removed file held
 * open, a truncation that takes several transactions, an fsync beside a long
 * copy, a truncation beside the commit of what it cuts, the rest of a block
 * that was only reserved, and the marks of a mount; one that asks for whole
 * calls, one that wants a lock while a transaction is open, and two that two
 * systems run on a volume in turn, the second with the power cut in each turn.
 * They are part of the program of the ext2cut suite, whose names and records
 * their files have, so replay.py knows each file's own bytes. Whether a run did
 * force its thing, cases.py reads from the disk's log.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#include "../ext2cut/cut.h"

#ifndef RENAME_EXCHANGE
#define RENAME_EXCHANGE 2
#endif

/* The most a file's bytes go to put_records in one piece. */
#define PIECE     65536
/* The most chunks of a file that a digest is made of. */
#define MOST      4096
/* The chunks `revoke` leaves free: a file takes them all, so it gets every
 * block that was freed. */
#define ROOM      12
/* The blocks of a file that an inode of ext3 points to by itself. */
#define DIRECT    12
/* The sets of directories of `full`, more than the transactions of a set each
 * that a journal of 1024 blocks holds, so that a block a transaction wrote is
 * in no later one when its room is taken back. */
#define SETS      5
/* The blocks of the file of `half`, each behind a pointer block, or an
 * extent, of its own: STRIDE is one more than a pointer block's pointers. */
#define SCATTERED 1500
#define STRIDE    1025
/* The chunks behind each of them of which every other block is reserved where
 * the file system can: an extent takes no longer to free than a block, and
 * these are many. */
#define RESERVED  12
/* The truncations of `half` that a sync must fall into, at the least. */
#define HALVES    1

static long me;
static unsigned next = 1;
/* The syncs that the process of `syncs` has made, in memory it shares, or NULL
 * when nobody counts them; and the file it changes before each one counted,
 * since a sync with nothing to write commits nothing. */
static volatile long *beats;
#define BEAT VOLUME "/p0/a.1.b"

/** Become process `p` of a load, with the directory /pP for its files. */
static void begin(long p)
{
    char dir[32];

    me = p;
    enter(opt("cut.seed=", 6988), p);
    snprintf(dir, sizeof(dir), VOLUME "/p%ld", p);
    require(mkdir(dir, 0755) == 0 || errno == EEXIST, dir);
}

/** The path of the thing numbered `id` of this process, in a buffer of the
 * function's, of which the last four are good. */
static const char *path(unsigned id)
{
    static char buf[4][64];
    static int n;

    n = (n + 1) % 4;
    snprintf(buf[n], sizeof(buf[n]), VOLUME "/p%ld/%c.%x", me, (char)('a' + me), id);
    return buf[n];
}

/** Write `len` bytes of records at `at` of file `id`, whose descriptor is
 * `fd`, as its generation `gen`. */
static void put(int fd, unsigned id, unsigned gen, long long at, long long len)
{
    long n;

    for (; len > 0; at += n, len -= n) {
        n = len < PIECE ? (long)len : PIECE;
        require(put_records(fd, id, gen, at, n), "a record: the volume is full");
    }
}

/** Make file `id` of `len` bytes; return its descriptor. */
static int make(unsigned id, long long len)
{
    int fd = open(path(id), O_CREAT | O_EXCL | O_RDWR, 0644);

    require(fd >= 0, path(id));
    put(fd, id, 1, 0, len);
    return fd;
}

/** fsync the directory of this process. */
static void sync_names(void)
{
    char dir[32];

    snprintf(dir, sizeof(dir), VOLUME "/p%ld", me);
    sync_path(dir);
}

/** Tell the host that file `id` is synced, as `fd` reads now. The chunks it
 * may hold bytes in are the first ones, `step` apart. */
static void told(unsigned id, int fd, long step)
{
    static long long chunks[MOST];
    struct stat st;
    int n;

    require(fstat(fd, &st) == 0, path(id));
    for (n = 0; n < MOST && (long long)n * step * CHUNK < st.st_size; n++)
        chunks[n] = (long long)n * step;
    require(n < MOST, "a digest of too many chunks");
    say("ext2cut: synced f %s %lld %08lx\n", path(id), (long long)st.st_size,
        digest(fd, st.st_size, chunks, n));
}

/** fsync file `id`, open as `fd`, and its name, and tell the host. */
static void keep(unsigned id, int fd)
{
    require(fsync(fd) == 0, path(id));
    sync_names();
    told(id, fd, 1);
}

/** Start a process that calls sync until `quiet` ends it. */
static pid_t syncs(void)
{
    pid_t pid = fork();
    mode_t mode = 0600;

    require(pid >= 0, "fork");
    while (pid == 0) {
        if (beats != NULL)
            require(chmod(BEAT, mode ^= 0060) == 0, BEAT);
        sync();
        if (beats != NULL)
            ++*beats;
    }
    return pid;
}

/** Have the syncs of `syncs` counted from here on, each of a change of BEAT. */
static void count_syncs(void)
{
    require(close(open(BEAT, O_CREAT | O_EXCL | O_WRONLY, 0600)) == 0, BEAT);
    beats = mmap(NULL, sizeof(*beats), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    require(beats != MAP_FAILED, "memory to share");
}

static const char *const KIND[] = {"directory", "map", "attribute", "link"};
#define KINDS (sizeof(KIND) / sizeof(KIND[0]))

/** Make a thing numbered `id` that has a block of metadata of kind `kind`:
 * a file's map has one once it names six single blocks past the twelfth. */
static void build(size_t kind, unsigned id)
{
    static char buf[CHUNK];
    int fd, i;

    if (kind == 0) {
        require(mkdir(path(id), 0755) == 0, path(id));
    } else if (kind == 3) {
        target_of(buf, id, fits(3000));
        require(symlink(buf, path(id)) == 0, path(id));
    } else {
        fd = make(id, 0);
        for (i = 0; kind == 1 && i < 6; i++)
            put(fd, id, 1, (12LL + 2 * i) * CHUNK, CHUNK);
        if (kind == 2) {
            value_of(buf, id, fits(3000));
            require(fsetxattr(fd, "user.k0", buf, (size_t)fits(3000), 0) == 0, path(id));
        }
        require(close(fd) == 0, path(id));
    }
}

/** Remove a thing that `build` made. */
static void drop(size_t kind, unsigned id)
{
    require((kind == 0 ? rmdir(path(id)) : unlink(path(id))) == 0, path(id));
}

/** Have file `id`, open as `fd`, take every free block it can get, from its end
 * on. */
static void take_all(unsigned id, int fd)
{
    struct statvfs sv;
    long long at = lseek(fd, 0, SEEK_END);
    int tries = 0;

    while (tries < 3) {
        require(statvfs(VOLUME, &sv) == 0, "statvfs");
        if (sv.f_bfree == 0)
            break;
        if (put_records(fd, id, 1, at, block_bytes())) {
            at += block_bytes();
        } else {
            sync();
            tries++;
        }
    }
}

/**
 * On a volume with ROOM chunks free, for each kind of block that is metadata:
 * a transaction writes one, the next frees it, and the third gives it to a
 * file, which takes every free block it can get, is filled and synced. Then the
 * file goes and directories take the same blocks, so that they are metadata
 * again. Rach2 keeps some blocks of an ext4 volume for the nodes of extent
 * trees alone, so there the file cannot have them all, and the search for a
 * free one goes on behind the last taken: so the file has a block right before
 * the freed one, from which it grows into it, and so has another file, which
 * grows by a block before the directories come. The file begins behind its
 * DIRECT pointers, so that on ext3 it has its pointer block from the start and
 * does not make one of the freed block. `cut.kinds=` names the kinds by the
 * bits of a number, all four without it.
 */
static void revoke_load(void)
{
    /* A block for attributes is looked for from the volume's start on, where
     * those of the other kinds are free once they have had their turn. */
    static const size_t order[KINDS] = {2, 0, 1, 3};
    size_t i, kind;
    unsigned before, id, first, room;
    int fd, back;

    begin(0);
    room = (unsigned)(ROOM * CHUNK / block_bytes());
    if (word("cut.linux") != NULL)
        sysctl("/sys/fs/ext4/vda/reserved_clusters", "0");
    sync_names();
    fill_to(room);
    sync();
    for (i = 0; i < KINDS; i++) {
        kind = order[i];
        if ((opt("cut.kinds=", 15) >> kind & 1) == 0)
            continue;
        before = next++;
        back = make(before, CHUNK);
        require(fsync(back) == 0, path(before));
        id = next++;
        fd = make(id, 0);
        put(fd, id, 1, DIRECT * block_bytes(), CHUNK);
        require(fsync(fd) == 0, path(id));
        say("ext2cut: did revoke %s\n", KIND[kind]);
        build(kind, next);
        sync();
        drop(kind, next++);
        sync();
        take_all(id, fd);
        keep(id, fd);
        require(close(fd) == 0, path(id));
        change(path(id));
        require(unlink(path(id)) == 0, path(id));
        sync();
        put(back, before, 1, CHUNK, CHUNK);
        require(fsync(back) == 0, path(before));
        first = next;
        while (next - first < room && mkdir(path(next), 0755) == 0)
            next++;
        sync();
        while (first < next)
            require(rmdir(path(first)) == 0, path(first)), first++;
        require(close(back) == 0 && unlink(path(before)) == 0, path(before));
        sync();
    }
    say("ext2cut: did revoke end\n");
}

/** Make the first file and `n` directories beside it, numbered from 2. */
static void directories(unsigned n)
{
    int fd = make(1, RECORD);

    require(close(fd) == 0, path(1));
    for (next = 2; next < 2 + n; next++)
        require(mkdir(path(next), 0755) == 0, path(next));
    sync();
}

/** Give the first file a name in directory `id`, or with `on` 0 take it back:
 * a change of that directory's block. */
static void flip(unsigned id, int on)
{
    char name[96];

    snprintf(name, sizeof(name), "%s/a.1", path(id));
    require((on ? link(path(1), name) : unlink(name)) == 0, name);
}

/**
 * Fill the journal several times: `cut.small=` files, each synced by itself,
 * and then `cut.big=` transactions, each of a set of `cut.set=` directories
 * and so of a few blocks more, near the most one may have: a third of the
 * journal on Linux. The journal's room is then taken back while less than
 * such a transaction is free, so the next one writes over the oldest at once.
 */
static void full_load(void)
{
    long small = opt("cut.small=", 300), big = opt("cut.big=", 13), set = opt("cut.set=", 270);
    long i, k;
    int fd;

    begin(0);
    directories(SETS * set);
    for (i = 0; i < small; i++) {
        fd = make(next, RECORD * (1 + chance(128)));
        if (i % 4 == 0)
            keep(next, fd);
        else
            require(fsync(fd) == 0, path(next));
        require(close(fd) == 0, path(next));
        next++;
    }
    for (i = 0; i < big; i++) {
        for (k = 0; k < set; k++)
            flip((unsigned)(2 + i % SETS * set + k), i / SETS % 2 == 0);
        sync();
    }
}

/** Change `cut.dirs=` directories, `cut.rounds=` times and with no sync, so
 * that the journal ends each transaction only when it holds the most it may. */
static void largest_load(void)
{
    long dirs = opt("cut.dirs=", 1000), rounds = opt("cut.rounds=", 3), i, k;

    begin(0);
    directories(dirs);
    for (i = 0; i < rounds; i++)
        for (k = 0; k < dirs; k++)
            flip((unsigned)(2 + k), i % 2 == 0);
}

/**
 * Remove things while they are open, `cut.held=` of them: files of one block
 * and with a map's block, directories, and files that never had a name. Each
 * is synced while it is held, written on and synced again, and then closed.
 */
static void held_load(void)
{
    long n = opt("cut.held=", 32), i;
    char dir[32];
    int fd;

    begin(0);
    snprintf(dir, sizeof(dir), VOLUME "/p%ld", me);
    for (i = 0; i < n; i++, next++) {
        if (i % 4 == 3) {
            fd = open(dir, O_TMPFILE | O_RDWR, 0644);
            require(fd >= 0, "O_TMPFILE");
            put(fd, next, 1, 0, RECORD * (1 + chance(1024)));
        } else {
            build(i % 4 == 2 ? 0 : 1, next);
            fd = open(path(next), i % 4 == 2 ? O_RDONLY | O_DIRECTORY : O_RDWR);
            require(fd >= 0, path(next));
            sync();
            drop(i % 4 == 2 ? 0 : 1, next);
        }
        sync();
        say("ext2cut: did gone %s\n", path(next));
        if (i % 4 != 2)
            put(fd, next, 2, CHUNK * chance(40), CHUNK);
        require(fsync(fd) == 0, path(next));
        sync();
        require(close(fd) == 0, path(next));
        sync();
    }
}

/** Cut the file of `fd` to `size` beside a process that syncs. Returns whether
 * a sync began and ended meanwhile, and so left the file half cut on the
 * disk. */
static int cut_beside(int fd, long long size)
{
    pid_t pid;
    long was;

    *beats = 0;
    pid = syncs();
    while (*beats == 0)
        sched_yield();
    was = *beats;
    require(ftruncate(fd, size) == 0, "truncate");
    was = *beats - was;
    end_process(pid, "end the syncs");
    return was >= 2;
}

/**
 * Make a file of SCATTERED blocks, each with a pointer block or an extent of
 * its own, and cut it to a half and then to nothing, all beside a process that
 * syncs, for `cut.rounds=` rounds and until HALVES of the truncations have had
 * a sync inside: each of those takes several transactions, and the volume must
 * know at each of them that it is not done. Its first half is written before
 * anything is reserved there, since fallocate has the volume told the file's
 * size: so commits fall behind new leaves of the tree while the size waits.
 */
static void half_load(void)
{
    long rounds = opt("cut.rounds=", 2), r, i, k, bs;
    unsigned id;
    int fd, can = 1, halves = 0;
    pid_t pid;

    begin(0);
    bs = block_bytes();
    count_syncs();
    for (r = 0; r < rounds || (halves < HALVES && r < 4 * rounds); r++) {
        id = next++;
        fd = make(id, 0);
        pid = syncs();
        for (i = 0; i < SCATTERED / 2; i++)
            put(fd, id, 1, (long long)i * STRIDE * CHUNK, CHUNK);
        for (i = 0; i < SCATTERED; i++) {
            if (i >= SCATTERED / 2)
                put(fd, id, 1, (long long)i * STRIDE * CHUNK, CHUNK);
            for (k = CHUNK / bs; can && k < RESERVED * CHUNK / bs; k += 2)
                can = fallocate(fd, 0, (long long)i * STRIDE * CHUNK + (k + 1) * bs, bs) == 0;
            require(can || errno == EOPNOTSUPP, "fallocate");
        }
        end_process(pid, "end the syncs");
        require(fsync(fd) == 0, path(id));
        sync_names();
        told(id, fd, STRIDE);
        change(path(id));
        halves += cut_beside(fd, (long long)SCATTERED / 2 * STRIDE * CHUNK + RECORD);
        require(fsync(fd) == 0, path(id));
        told(id, fd, STRIDE);
        change(path(id));
        halves += cut_beside(fd, 0);
        require(close(fd) == 0, path(id));
    }
}

/** Start the writing of what `fd` was given, where a system can be told to. */
static void start(int fd)
{
    require(sync_file_range(fd, 0, 0, SYNC_FILE_RANGE_WRITE) == 0 || errno == ENOSYS,
            "start the writing");
}

/** The microseconds of the clock that only goes forward. */
static long long now(void)
{
    struct timespec t;

    require(clock_gettime(CLOCK_MONOTONIC, &t) == 0, "the clock");
    return (long long)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

/**
 * Save small files, each with an fsync, while another process copies
 * `cut.mib=` MiB, whose writing it starts as it goes: what the fsync answered
 * for is there although the copy is not done. The longest fsync is told for
 * the record, and judged by nobody.
 */
static void beside_load(void)
{
    long mib = opt("cut.mib=", 16);
    long long took, longest = 0;
    long saves = 0, i;
    pid_t pid;
    int fd, status;

    begin(0);
    sync();
    pid = fork();
    require(pid >= 0, "fork");
    if (pid == 0) {
        begin(1);
        fd = make(1, 0);
        for (i = 0; i < mib * 4; i++) {
            put(fd, 1, 1, (long long)i << 18, 1 << 18);
            start(fd);
        }
        require(fsync(fd) == 0 && close(fd) == 0, path(1));
        _exit(0);
    }
    while (waitpid(pid, &status, WNOHANG) == 0) {
        fd = make(next, RECORD * (1 + chance(256)));
        took = now();
        require(fsync(fd) == 0, path(next));
        took = now() - took;
        if (took > longest)
            longest = took;
        sync_names();
        told(next, fd, 1);
        require(close(fd) == 0, path(next));
        next++;
        saves++;
    }
    require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "the copy");
    say("ext2cut: did beside %ld saves, the longest fsync %lld us\n", saves, longest);
}

/**
 * On a disk whose free blocks hold a pattern, cut a file inside a block that
 * a commit may be writing out, and make it longer again: from the cut on it
 * reads as zeros, and never as what the blocks held before. A commit falls
 * between the two lengths of each fourth file for certain, and of the others
 * as the process beside it has it.
 */
static void tail_load(void)
{
    long n = opt("cut.files=", 80), i;
    pid_t pid;
    int fd;

    begin(0);
    pid = syncs();
    for (i = 0; i < n; i++, next++) {
        fd = make(next, CHUNK * (2 + chance(12)));
        if (chance(2))
            start(fd);
        require(ftruncate(fd, RECORD * (1 + chance(256))) == 0, path(next));
        if (i % 4 == 0)
            sync_names();
        require(ftruncate(fd, CHUNK * 8 + RECORD * chance(256)) == 0, path(next));
        if (chance(3) == 0)
            keep(next, fd);
        require(close(fd) == 0, path(next));
    }
    end_process(pid, "end the syncs");
}

/**
 * On such a disk, reserve blocks for a file and write a part of one: the rest
 * of it reads as zeros. ext3 cannot reserve, and there the file gets a hole.
 */
static void rest_load(void)
{
    long n = opt("cut.files=", 80), i;
    pid_t pid;
    int fd;

    begin(0);
    pid = syncs();
    for (i = 0; i < n; i++, next++) {
        fd = make(next, 0);
        if (fallocate(fd, 0, 0, CHUNK * 16) != 0) {
            require(errno == EOPNOTSUPP, "fallocate");
            require(ftruncate(fd, CHUNK * 16) == 0, path(next));
        }
        if (chance(2))
            require(fsync(fd) == 0, path(next));
        put(fd, next, 1, CHUNK * chance(16) + RECORD * (1 + chance(60)), RECORD * (1 + chance(60)));
        if (chance(3) == 0)
            keep(next, fd);
        require(close(fd) == 0, path(next));
    }
    end_process(pid, "end the syncs");
}

/**
 * Take the volume through every state a mount leaves on it, `cut.rounds=`
 * times: mounted, a first commit, read-only, writable, a commit, unmounted.
 */
static void marks_load(void)
{
    long rounds = opt("cut.rounds=", 5), r;
    int fd;

    begin(0);
    for (r = 0; r < rounds; r++) {
        say("ext2cut: did mark first\n");
        fd = make(next, RECORD * (1 + chance(256)));
        keep(next++, fd);
        require(close(fd) == 0, "close");
        say("ext2cut: did mark read-only\n");
        remount(MS_RDONLY);
        say("ext2cut: did mark writable\n");
        remount(0);
        fd = make(next, RECORD * (1 + chance(256)));
        keep(next++, fd);
        require(close(fd) == 0, "close");
        say("ext2cut: did mark unmount\n");
        require(umount(VOLUME) == 0, "unmount the volume");
        say("ext2cut: did mark mount\n");
        require(mount_volume("/dev/disk0", 0) == 0, "mount the volume again");
    }
}

/** A path below /c of one to three names, each of five, in `buf`. */
static const char *any_path(char *buf, size_t size)
{
    long depth = 1 + chance(3);
    size_t n = (size_t)snprintf(buf, size, VOLUME "/c");

    while (depth-- > 0)
        n += (size_t)snprintf(buf + n, size - n, "/%c", (char)('a' + chance(5)));
    return buf + strlen(VOLUME "/c/");
}

/**
 * Make `cut.calls=` calls that change names, sizes and modes, one after the
 * other in one process, and tell the host each that was made and each sync:
 * the volume after a cut must be as after some call, none before the last a
 * sync answered for. A call that cannot be made is not told.
 */
static void calls_load(void)
{
    static const char *const OP[] = {"create",  "create", "mkdir",  "mkdir",  "link",
                                     "symlink", "rename", "rename", "rename", "unlink",
                                     "rmdir",   "size",   "mode"};
    long n = opt("cut.calls=", 500), made = 0, arg = 0, rc;
    char p[64], q[64], target[256];
    const char *a, *b, *op;
    int fd;

    enter(opt("cut.seed=", 6988), 0);
    require(mkdir(VOLUME "/c", 0755) == 0, "mkdir");
    sync();
    while (made < n) {
        op = OP[chance((long)(sizeof(OP) / sizeof(OP[0])))];
        a = any_path(p, sizeof(p));
        b = any_path(q, sizeof(q));
        if (strcmp(op, "create") == 0) {
            rc = fd = open(p, O_CREAT | O_EXCL | O_WRONLY, 0644);
            require(fd < 0 || close(fd) == 0, p);
        } else if (strcmp(op, "mkdir") == 0) {
            rc = mkdir(p, 0755);
        } else if (strcmp(op, "link") == 0) {
            rc = link(p, q);
        } else if (strcmp(op, "symlink") == 0) {
            arg = 1 + chance(200);
            memset(target, 'x', (size_t)arg);
            target[arg] = 0;
            rc = symlink(target, p);
        } else if (strcmp(op, "rename") == 0) {
            rc = strcmp(p, q) == 0 ? -1 : rename(p, q);
        } else if (strcmp(op, "unlink") == 0) {
            rc = unlink(p);
        } else if (strcmp(op, "rmdir") == 0) {
            rc = rmdir(p);
        } else if (strcmp(op, "size") == 0) {
            struct stat st;

            arg = chance(1 << 20);
            rc = lstat(p, &st) != 0 || !S_ISREG(st.st_mode) ? -1 : truncate(p, arg);
        } else {
            struct stat st;

            arg = 0400 | chance(0400);
            rc = lstat(p, &st) != 0 || S_ISLNK(st.st_mode) ? -1 : chmod(p, (mode_t)arg | 0300);
            arg |= 0300;
        }
        if (rc < 0)
            continue;
        made++;
        say("ext2cut: did call %ld %s %s %s %ld\n", made, op, a, b, arg);
        if (chance(12) == 0) {
            sync();
            say("ext2cut: did kept %ld\n", made);
        }
    }
}

/* What `locks` calls and changes: two files with the bytes of number 1, a
 * directory, a name in it, and a directory in that. */
#define FIRST  VOLUME "/p0/a.1"
#define THIRD  FIRST ".m" /* a second name, made for a call */
#define SECOND VOLUME "/p0/a.1.o"
#define DIR    VOLUME "/p0/a.2"
#define NAME   DIR "/a.1.n"
#define UNDER  DIR "/a.3"

/** Write a record of the file `to` from the same place of `from`, whose page
 * is mapped anew, so that the write has to fault it in. */
static void write_across(int to, int from)
{
    char *page = mmap(NULL, CHUNK, PROT_READ, MAP_SHARED, from, 0);
    long at = RECORD * chance(CHUNK / RECORD);

    require(page != MAP_FAILED, "map a file");
    /* An empty file has no such page: EFAULT, and nothing is written. */
    require(pwrite(to, page + at, RECORD, at) == RECORD || errno == EFAULT,
            "write from a mapped page");
    require(munmap(page, CHUNK) == 0, "unmap a file");
}

/** What a second process does until it is ended: with `files` hold the lock
 * of the first file and want a transaction, and else the directory's. */
static void hold(int files)
{
    static const char *const at[] = {DIR "/a.5", UNDER "/a.5"};
    int fd = open(FIRST, O_RDWR), other = open(SECOND, O_RDWR), k, made;

    require(fd >= 0 && other >= 0, "open the files");
    for (;;) {
        if (files) {
            put(fd, 1, 1, 0, CHUNK * 2);
            require(ftruncate(fd, CHUNK + RECORD * chance(CHUNK / RECORD)) == 0, "truncate");
            write_across(fd, other);
        } else {
            for (k = 0; k < 2; k++) {
                made = open(at[k], O_CREAT | O_WRONLY, 0644);
                require(made >= 0 ? close(made) == 0 : errno == ENOENT, at[k]);
                require(unlink(at[k]) == 0 || errno == ENOENT, at[k]);
            }
        }
    }
}

/** Make call number `op` of `locks` once on the file `fd` and its `other`. */
static void lock_call(int op, int fd, int other)
{
    char target[128];
    int made;

    switch (op) {
    case 0:
        require(fchmod(fd, 0600 | (mode_t)chance(0100)) == 0, "chmod");
        break;
    case 1:
        write_across(other, fd);
        break;
    case 2:
        require(ftruncate(fd, RECORD * chance(CHUNK / RECORD)) == 0, "truncate");
        break;
    case 3:
        made = open(NAME, O_CREAT | O_EXCL | O_WRONLY, 0644);
        require(made >= 0 && close(made) == 0 && unlink(NAME) == 0, "create");
        break;
    case 4:
        made = open(DIR, O_TMPFILE | O_RDWR, 0644);
        require(made >= 0 && close(made) == 0, "O_TMPFILE");
        break;
    case 5:
    case 10:
        require(link(FIRST, NAME) == 0 && unlink(NAME) == 0, "link and unlink");
        break;
    case 6:
        require(unlink(NAME) < 0 && errno == ENOENT, "unlink no name");
        break;
    case 7:
    case 8:
        require(mkdir(UNDER, 0755) == 0, "mkdir");
        while (rmdir(UNDER) != 0)
            require(errno == ENOTEMPTY, "rmdir");
        break;
    case 9:
        /* Into the directory, over a name of the file whose lock is held, and
         * back. */
        require(link(FIRST, NAME) == 0 && link(SECOND, THIRD) == 0 && rename(THIRD, NAME) == 0 &&
                    rename(NAME, THIRD) == 0 && unlink(THIRD) == 0,
                "rename");
        break;
    case 11:
        target_of(target, 6, 100);
        require(symlink(target, DIR "/a.6") == 0 && unlink(DIR "/a.6") == 0, "symlink");
        break;
    case 12:
        require(mknod(DIR "/a.7", S_IFIFO | 0600, 0) == 0 && unlink(DIR "/a.7") == 0, "mknod");
        break;
    case 13:
        require(fallocate(fd, 0, CHUNK * chance(16), CHUNK) == 0 || errno == EOPNOTSUPP,
                "fallocate");
        break;
    case 14:
        require(link(FIRST, NAME) == 0 && link(SECOND, THIRD) == 0 &&
                    syscall(SYS_renameat2, AT_FDCWD, NAME, AT_FDCWD, THIRD, RENAME_EXCHANGE) == 0 &&
                    unlink(NAME) == 0 && unlink(THIRD) == 0,
                "exchange");
        break;
    default:
        value_of(target, 1, 40);
        require(fsetxattr(fd, "user.lock", target, (size_t)chance(41), 0) == 0, "attribute");
    }
}

/** Make the change that no call of its own asks for, `op`: the free of a file
 * at its last close, or the store of an inode by a sync. */
static void late_call(int op, int fd)
{
    int made;

    if (op == 16) {
        made = open(DIR "/a.8", O_CREAT | O_EXCL | O_WRONLY, 0644);
        require(made >= 0 && unlink(DIR "/a.8") == 0, "a file with no name");
        put(made, 8, 1, 0, RECORD);
        require(close(made) == 0, "the last close");
    } else {
        put(fd, 1, 1, 0, RECORD);
        require(syncfs(fd) == 0, "syncfs");
    }
}

/**
 * Want a node's lock inside a transaction, in each of the ways in which a call
 * enters the driver, and in the last close of a file and a sync, `cut.calls=`
 * times each at least and until `cut.syncs=` syncs were made beside it: one
 * process makes the call, a second holds the lock of the same file or directory
 * and wants a transaction, and a third has the journal commit all the time,
 * which waits for the first. A driver that takes its locks in the wrong order
 * stops, and the last line of the console names the call. The first process has
 * the call's name meanwhile, so that a kernel made to take them so can tell
 * which call it serves. `cut.only=` runs one way alone.
 */
static void locks_load(void)
{
    static const struct {
        const char *name;
        int files; /* the second process holds a file's lock, not a directory's */
    } WAY[] = {{"setattr", 1}, {"write", 1},     {"truncate", 1},      {"create", 0},
               {"tmpfile", 0}, {"unlink", 1},    {"unlink-absent", 0}, {"mkdir", 0},
               {"rmdir", 0},   {"rename", 1},    {"link", 1},          {"symlink", 0},
               {"mknod", 0},   {"fallocate", 1}, {"exchange", 1},      {"attribute", 1},
               {"close", 1},   {"sync", 1}};
    long calls = opt("cut.calls=", 100), n = opt("cut.syncs=", 12), i;
    long only = opt("cut.only=", -1);
    int op, fd, other;
    pid_t pid, holder;

    begin(0);
    fd = make(1, CHUNK * 2);
    other = open(SECOND, O_CREAT | O_EXCL | O_RDWR, 0644);
    require(other >= 0 && mkdir(DIR, 0755) == 0, "make the files");
    put(other, 1, 1, 0, CHUNK * 2);
    count_syncs();
    for (op = 0; op < (int)(sizeof(WAY) / sizeof(WAY[0])); op++) {
        if (only >= 0 && op != only)
            continue;
        say("ext2cut: did locks %s\n", WAY[op].name);
        *beats = 0;
        pid = syncs();
        holder = fork();
        require(holder >= 0, "fork");
        if (holder == 0)
            hold(WAY[op].files);
        require(prctl(PR_SET_NAME, WAY[op].name) == 0, "a name of a process");
        for (i = 0; i < calls || *beats < n; i++) {
            if (op < 16)
                lock_call(op, fd, other);
            else
                late_call(op, fd);
        }
        require(prctl(PR_SET_NAME, "locks") == 0, "a name of a process");
        end_process(holder, "end the syncs");
        end_process(pid, "end the syncs");
    }
    say("ext2cut: did locks end\n");
    require(close(fd) == 0 && close(other) == 0, "close the files");
}

/* Whether a file's bytes are synced before the host is told of them, as they
 * must be where the power is cut before the volume is unmounted. */
static int durable;

/* What each of `turn` makes: EACH files in a directory of its own, and NAMES
 * names of one file in a directory that all share. The numbers of its things
 * begin at these. */
#define EACH       240
#define NAMES      300
#define TURN_DIR   0x10000
#define TURN_LINK  0x20000
#define TURN_NOTE  0x30000
#define TURN_WIDE  0x40000
#define TURN_NAMES 0x50000
#define TURN_ONE   0x60000
#define TURN_ACL   0x70000

/** The bytes that file `n` was made with. */
static long made_with(long n)
{
    return RECORD * (1 + n * 37 % 300);
}

/** The path at the start of turn `t` of file `n`, or NULL when it was removed
 * before. The turn after the one that made a file does one of four things to
 * it: removes it, appends 64 records, renames it, or nothing. */
static const char *place_of(long n, long t)
{
    static char buf[96];
    long made = n / EACH + 1;

    if (made + 1 < t && n % 4 == 0)
        return NULL;
    snprintf(buf, sizeof(buf), "%s/%c.%lx%s", path((unsigned)(TURN_DIR + made)), (char)('a' + me),
             n + 1, made + 1 < t && n % 4 == 2 ? ".r" : "");
    return buf;
}

/** The path of name `n` of the one file that has NAMES a turn, in a buffer of
 * the function's. */
static const char *link_of(long n)
{
    static char buf[96];

    snprintf(buf, sizeof(buf), "%s/%c.%x.k%ld", path(TURN_NAMES), (char)('a' + me), TURN_ONE, n);
    return buf;
}

/** Read the file at `p` and stop unless it is `size` bytes of number `id`, the
 * first `first` of them of its first generation. */
static void compare(const char *p, unsigned id, long first, long size)
{
    static char have[PIECE], want[PIECE];
    int fd = open(p, O_RDONLY);

    require(fd >= 0, p);
    records(want, id, 1, 0, first);
    if (size > first)
        records(want + first, id, 2, first, size - first);
    if (read(fd, have, sizeof(have)) != size || memcmp(have, want, (size_t)size) != 0)
        fail("%s does not hold what the turn before wrote", p);
    require(close(fd) == 0, p);
}

/** Order two numbers of chunks. */
static int by_number(const void *a, const void *b)
{
    long long x = *(const long long *)a, y = *(const long long *)b;

    return x < y ? -1 : x > y;
}

/** Tell the host what the file at `p`, open as `fd`, holds, once it is synced
 * where it must be (`durable`). The bytes lie in the first chunks, in those of
 * ops.c behind the pointer blocks, or STRIDE apart, as in the file of `half`:
 * the holes between are too long to read. */
static void tell(const char *p, int fd)
{
    static long long chunks[MOST];
    struct stat st;
    long long k;
    int n = 0, i, all;

    require((!durable || fsync(fd) == 0) && fstat(fd, &st) == 0, p);
    for (k = 0; k < STRIDE / 16; k++)
        chunks[n++] = k;
    chunks[n++] = 12 + 1024;
    chunks[n++] = 12 + 1024 + 1024 * 1024;
    for (k = STRIDE; k * CHUNK < st.st_size && n < MOST; k += STRIDE)
        chunks[n++] = k;
    qsort(chunks, (size_t)n, sizeof(chunks[0]), by_number);
    for (all = n, n = i = 0; i < all; i++)
        if (n == 0 || chunks[n - 1] != chunks[i])
            chunks[n++] = chunks[i];
    say("ext2cut: synced f %s %lld %08lx\n", p, (long long)st.st_size,
        digest(fd, st.st_size, chunks, n));
}

/** The access ACL in the form of setxattr into `v`, its bytes: all rights for
 * the owner, the group and the mask, `others` for the others, and none for user
 * 1. */
static size_t acl_of(unsigned char *v, unsigned others)
{
    static const unsigned char tag[] = {1, 2, 4, 16, 32};
    size_t i;

    memset(v, 0xFF, 4 + sizeof(tag) * 8);
    memset(v, 0, 4);
    v[0] = 2;
    for (i = 0; i < sizeof(tag); i++) {
        unsigned char *e = v + 4 + i * 8;

        e[0] = tag[i];
        e[1] = e[3] = 0;
        e[2] = (unsigned char)(tag[i] == 2 ? 0 : tag[i] == 32 ? others : 7);
        if (tag[i] == 2) {
            memset(e + 4, 0, 4);
            e[4] = 1;
        }
    }
    return 4 + sizeof(tag) * 8;
}

/** Whether the user `uid` may read the file `p`. */
static int may_read(uid_t uid, const char *p)
{
    int status;
    pid_t pid = fork();

    require(pid >= 0, "fork");
    if (pid == 0) {
        if (setgid(uid) != 0 || setuid(uid) != 0)
            _exit(2);
        _exit(open(p, O_RDONLY) >= 0 ? 0 : errno == EACCES ? 1 : 3);
    }
    require(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) < 2,
            "read as another user");
    return WEXITSTATUS(status) == 0;
}

/** Check all that the turns before `t` left, by its name and its bytes. */
static void check_turns(long t)
{
    static char have[CHUNK], want[CHUNK];
    char p[96];
    struct stat one, st;
    const char *at;
    long n, k;

    for (n = 0; n < (t - 1) * EACH; n++) {
        at = place_of(n, t);
        if (at != NULL)
            compare(at, (unsigned)n + 1, made_with(n),
                    made_with(n) + (n / EACH + 2 < t && n % 4 == 1 ? 64 * RECORD : 0));
    }
    if (t > 1)
        require(stat(path(TURN_ONE), &one) == 0, path(TURN_ONE));
    for (n = 0; n < (t - 1) * NAMES; n++) {
        snprintf(p, sizeof(p), "%s", link_of(n));
        if (n / NAMES + 2 < t && n % 2)
            require(stat(p, &st) < 0 && errno == ENOENT, p);
        else
            require(stat(p, &st) == 0 && st.st_ino == one.st_ino, p);
    }
    for (k = 1; k < t; k++) {
        target_of(want, (unsigned)(TURN_LINK + k), 1000);
        require(readlink(path((unsigned)(TURN_LINK + k)), have, sizeof(have)) == 1000 &&
                    memcmp(have, want, 1000) == 0,
                "a symbolic link's target");
        for (n = 0; n < 2; n++) {
            long size = n ? fits(3000) : k < t - 1 ? 48 : 40;

            value_of(want, (unsigned)(TURN_NOTE + k), size);
            require(getxattr(path((unsigned)(TURN_NOTE + k)), n ? "user.k1" : "user.k0", have,
                             sizeof(have)) == size &&
                        memcmp(have, want, (size_t)size) == 0,
                    "an attribute's value");
        }
        n = (long)acl_of((unsigned char *)want, k < t - 1 ? 0 : 7);
        require(getxattr(path((unsigned)(TURN_ACL + k)), "system.posix_acl_access", have,
                         sizeof(have)) == n &&
                    memcmp(have, want, (size_t)n) == 0,
                "an ACL");
        require(stat(path((unsigned)(TURN_ACL + k)), &st) == 0 && st.st_uid == 3 &&
                    st.st_gid == 4 && (st.st_mode & 07777) == (k < t - 1 ? 0770 : 0777),
                "an owner or a mode");
        require(!may_read(1, path((unsigned)(TURN_ACL + k))), "an ACL that does not hold");
        require(may_read(2, path((unsigned)(TURN_ACL + k))) == (k == t - 1), "an ACL's others");
    }
}

/**
 * Turn `t` of a volume that two systems write one after the other: check all
 * that the turns before it left, change what the last one made, and make as
 * much anew: files, a directory of many names, a symbolic link with a block, a
 * file with attributes in its inode and in a block, one of another owner with
 * an ACL in its inode that shuts one user out, and one whose map has a block.
 * The host is told what each file holds.
 */
static void take_turn(long t)
{
    static char buf[CHUNK];
    char p[96], q[96];
    unsigned id;
    long n, k;
    int fd;

    check_turns(t);
    say("ext2cut: did turn %ld checked\n", t);
    for (n = t > 1 ? (t - 2) * EACH : 0; n < (t - 1) * EACH; n++) {
        snprintf(p, sizeof(p), "%s", place_of(n, t));
        if (n % 4 == 0) {
            change(p);
            require(unlink(p) == 0, p);
        } else if (n % 4 == 1) {
            change(p);
            fd = open(p, O_RDWR);
            require(fd >= 0, p);
            put(fd, (unsigned)n + 1, 2, made_with(n), 64 * RECORD);
            tell(p, fd);
            require(close(fd) == 0, p);
        } else if (n % 4 == 2) {
            snprintf(q, sizeof(q), "%s", place_of(n, t + 1));
            move(p, q);
            require(rename(p, q) == 0, p);
        }
    }
    require(mkdir(path((unsigned)(TURN_DIR + t)), 0755) == 0, "mkdir");
    for (n = (t - 1) * EACH; n < t * EACH; n++) {
        snprintf(p, sizeof(p), "%s", place_of(n, t + 1));
        fd = open(p, O_CREAT | O_EXCL | O_RDWR, 0644);
        require(fd >= 0, p);
        put(fd, (unsigned)n + 1, 1, 0, made_with(n));
        tell(p, fd);
        require(close(fd) == 0, p);
    }
    if (t == 1) {
        require(close(make(TURN_ONE, RECORD)) == 0 && mkdir(path(TURN_NAMES), 0755) == 0, "mkdir");
    }
    for (n = t > 1 ? (t - 2) * NAMES : 0; n < t * NAMES; n++) {
        snprintf(p, sizeof(p), "%s", link_of(n));
        if (n >= (t - 1) * NAMES) {
            require(link(path(TURN_ONE), p) == 0, p);
        } else if (n % 2) {
            if (durable)
                change(p);
            require(unlink(p) == 0, p);
        }
    }
    target_of(buf, (unsigned)(TURN_LINK + t), 1000);
    require(symlink(buf, path((unsigned)(TURN_LINK + t))) == 0, "symlink");
    id = (unsigned)(TURN_NOTE + t);
    fd = make(id, RECORD);
    for (k = 0; k < 2; k++) {
        n = k ? fits(3000) : 40;
        value_of(buf, id, n);
        require(fsetxattr(fd, k ? "user.k1" : "user.k0", buf, (size_t)n, 0) == 0, path(id));
    }
    tell(path(id), fd);
    require(close(fd) == 0, path(id));
    id = (unsigned)(TURN_ACL + t);
    fd = make(id, RECORD);
    require(fchown(fd, 3, 4) == 0, path(id));
    n = (long)acl_of((unsigned char *)buf, 7);
    require(fsetxattr(fd, "system.posix_acl_access", buf, (size_t)n, 0) == 0, path(id));
    tell(path(id), fd);
    require(close(fd) == 0, path(id));
    if (t > 1) {
        value_of(buf, (unsigned)(TURN_NOTE + t - 1), 48);
        require(setxattr(path((unsigned)(TURN_NOTE + t - 1)), "user.k0", buf, 48, XATTR_REPLACE) ==
                    0,
                "change an attribute");
        require(chmod(path((unsigned)(TURN_ACL + t - 1)), 0770) == 0, "change an ACL");
    }
    id = (unsigned)(TURN_WIDE + t);
    build(1, id);
    fd = open(path(id), O_RDONLY);
    require(fd >= 0, path(id));
    tell(path(id), fd);
    require(close(fd) == 0, path(id));
}

/** Turn `cut.turn=` of a volume that each system unmounts (`take_turn`). */
static void turn_load(void)
{
    begin(0);
    take_turn(opt("cut.turn=", 1));
}

/** Tell the host of the file or symbolic link at `p` as it is there: what a
 * mount finds after a cut is on the disk. The ballast of a full volume has no
 * bytes that say whose they are. */
static int see(const char *p, const struct stat *st, int kind, struct FTW *at)
{
    static char target[CHUNK];
    long n;
    int fd;

    (void)at;
    require(kind != FTW_DNR && kind != FTW_NS, p);
    if (S_ISLNK(st->st_mode)) {
        n = readlink(p, target, sizeof(target));
        require(n > 0, p);
        say("ext2cut: synced l %s %ld %08lx\n", p, n, crc32(0, target, (unsigned long)n));
    } else if (!S_ISDIR(st->st_mode) && strcmp(p, VOLUME "/ballast") != 0) {
        fd = open(p, O_RDONLY);
        require(fd >= 0, p);
        tell(p, fd);
        require(close(fd) == 0, p);
    }
    return 0;
}

/** Remove what is at `p`, a directory once it is empty. */
static int clear(const char *p, const struct stat *st, int kind, struct FTW *at)
{
    (void)at;
    require(kind != FTW_DNR && kind != FTW_NS, p);
    if (S_ISDIR(st->st_mode)) {
        require(rmdir(p) == 0, p);
    } else {
        change(p);
        require(unlink(p) == 0, p);
    }
    return 0;
}

/**
 * Turn `cut.turn=` of a volume on which the power is cut in each turn, so that
 * each system mounts what the other one's cut left and replays its journal:
 * tell the host every name there is and its bytes; remove what the last turn
 * was doing when it was cut; take the turn (`take_turn`) with every file synced
 * before the host is told of it, and sync the volume. Then go on with what the
 * host cuts, the load that `cut.then=` names: `ops`, `half`, `rest` or
 * `revoke`. With `cut.look` the turn ends once all is checked.
 */
static void pulled_load(void)
{
    static const char *const doing[] = {"s0", "s1", "p0", "p1", "p2", "p3", "fill", "ballast"};
    long t = opt("cut.turn=", 1);
    struct stat st;
    char p[32], then[16];
    size_t i;

    argument("cut.then=", "ops", then, sizeof(then));
    require(nftw(VOLUME, see, 16, FTW_PHYS) == 0, "list the volume");
    say("ext2cut: did pulled seen\n");
    begin(7);
    if (strstr(cmdline, "cut.look") != NULL) {
        check_turns(t);
        say("ext2cut: did turn %ld checked\n", t);
        return;
    }
    for (i = 0; i < sizeof(doing) / sizeof(doing[0]); i++) {
        snprintf(p, sizeof(p), VOLUME "/%s", doing[i]);
        require(lstat(p, &st) != 0 ? errno == ENOENT
                                   : nftw(p, clear, 16, FTW_PHYS | FTW_DEPTH) == 0,
                p);
    }
    durable = 1;
    take_turn(t);
    sync();
    say("ext2cut: did pulled work\n");
    if (strcmp(then, "half") == 0)
        half_load();
    else if (strcmp(then, "rest") == 0)
        rest_load();
    else if (strcmp(then, "revoke") == 0)
        revoke_load();
    else
        ops_load();
    say("ext2cut: did pulled end\n");
}

/** Run the load called `name` if it is one of these, and return whether. */
int forced_load(const char *name)
{
    static const struct {
        const char *name;
        void (*run)(void);
    } loads[] = {{"revoke", revoke_load}, {"full", full_load},   {"largest", largest_load},
                 {"held", held_load},     {"half", half_load},   {"beside", beside_load},
                 {"tail", tail_load},     {"rest", rest_load},   {"marks", marks_load},
                 {"calls", calls_load},   {"locks", locks_load}, {"turn", turn_load},
                 {"pulled", pulled_load}};
    size_t i;

    for (i = 0; i < sizeof(loads) / sizeof(loads[0]); i++) {
        if (strcmp(loads[i].name, name) == 0) {
            say("ext2cut: load %s\n", name);
            loads[i].run();
            return 1;
        }
    }
    return 0;
}
