/*
 * Check FUSE's writeback cache from process 1 (check.c): writes kept in pages
 * and written back by fsync, close, syncfs, the dirty limit and reclaim, the
 * pages of a range alone by sync_file_range, a failed write-back reported once,
 * also to an open that comes after the close of a file that lost one of two
 * names, and before direct I/O, the locks of two files of one inode number,
 * what a statx asks the daemon, a write past the last page the cache can name,
 * times sent again after a failure, signals during a write-back, a truncation
 * of dirty pages, and the daemon's death with a page dirty. The daemon is a
 * child that counts what reaches it in memory it shares with init.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include "io.h"

#define WPLACE  "/w"  /* the mount of the writeback cache */
#define WBIND   "/wb" /* a bind of it */
#define W_START 8192u /* the bytes "w" has at the daemon at first */

#define MOUNT_ROOT 0x2000u /* STATX_ATTR_MOUNT_ROOT, which musl does not declare */

static int wdev = -1;

/* A request, up to a WRITE of MAX_WRITE bytes, and a READ's answer. */
static union {
    struct fuse_in in;
    unsigned char wire[WIRE_MAX];
} wreq;
static unsigned char wbody[MAX_WRITE];

/** The byte of "w" at `at` as the daemon first serves it. */
static unsigned char wpattern(uint32_t at)
{
    return (unsigned char)(at * 13u + 5u);
}

/** Whether the `len` bytes at `p` are all zero. */
static int zero(const volatile unsigned char *p, uint32_t len)
{
    uint32_t i;

    for (i = 0; i < len && !p[i]; i++) {
    }
    return i == len;
}

/** Answer `in` with `error`, or with `len` bytes of `body`. */
static void wanswer(const struct fuse_in *in, int error, const void *body, uint32_t len)
{
    struct fuse_out out;
    struct iovec iov[2];

    if (error) {
        len = 0;
    }
    out.len = sizeof(out) + len;
    out.error = error;
    out.unique = in->unique;
    iov[0].iov_base = &out;
    iov[0].iov_len = sizeof(out);
    iov[1].iov_base = (void *)(uintptr_t)body;
    iov[1].iov_len = len;
    require(writev(wdev, iov, 2) == (ssize_t)out.len || in->opcode == FUSE_RELEASE,
            "answer a writeback request");
}

/** Fill `a` with the attributes the daemon has for node `id`. */
static void wattrs(uint64_t id, struct fuse_attr *a)
{
    memset(a, 0, sizeof(*a));
    a->ino = sh->wb_ino && id != FUSE_ROOT ? sh->wb_ino : id;
    a->nlink = id == NODE_W && sh->wb_two ? 2 : 1;
    a->blksize = 4096;
    a->mode = 0100644;
    if (id == FUSE_ROOT) {
        a->mode = 0040755;
        a->nlink = 2;
    } else if (id == NODE_W) {
        a->size = sh->wb_size;
        a->mtime = sh->wb_mtime;
    } else if (id == NODE_B) {
        a->size = sh->big_size;
    }
}

/** INIT: minor 40, larger writes and the writeback cache. */
static void w_init(const struct fuse_in *in)
{
    struct fuse_init_in init;
    struct init_out out;

    memset(&init, 0, sizeof(init));
    memcpy(&init, in + 1,
           in->len - sizeof(*in) < sizeof(init) ? in->len - sizeof(*in) : sizeof(init));
    sh->wb_offered = (init.flags & FUSE_WRITEBACK) != 0;
    memset(&out, 0, sizeof(out));
    out.major = FUSE_MAJOR;
    out.minor = 40;
    out.max_readahead = init.max_readahead;
    out.flags = FUSE_BIG_WRITES | FUSE_MAX_PAGES | FUSE_WRITEBACK;
    out.max_write = MAX_WRITE;
    out.max_pages = MAX_PAGES;
    out.time_gran = 1;
    wanswer(in, 0, &out, sizeof(out));
}

/** LOOKUP of "w", its second name while it has one, or "big" in the root, with
 * attributes valid for no time, so that each stat asks the daemon. */
static void w_lookup(const struct fuse_in *in)
{
    const char *name = (const char *)(in + 1);
    struct fuse_entry_out out;
    uint64_t id = !strcmp(name, "w") || (sh->wb_two && !strcmp(name, "w2")) ? NODE_W
                  : !strcmp(name, "big")                                    ? NODE_B
                                                                            : 0;

    if (in->nodeid != FUSE_ROOT || !id) {
        wanswer(in, -ENOENT, NULL, 0);
        return;
    }
    memset(&out, 0, sizeof(out));
    out.nodeid = id;
    out.generation = 1;
    out.entry_valid = sh->wb_two ? 0 : 100000;
    wattrs(id, &out.attr);
    wanswer(in, 0, &out, sizeof(out));
}

/** Tell the kernel by the notification `code`, INVAL_ENTRY or, with a node
 * `child`, DELETE, of `name` in the root. */
static void w_tell(int code, uint64_t child, const char *name)
{
    struct {
        struct fuse_out out;
        uint64_t body[4]; /* the record and then the name, of up to 7 bytes */
    } told;
    uint32_t len = (uint32_t)strlen(name), head = child ? 24 : 16;

    memset(&told, 0, sizeof(told));
    told.out.error = code;
    told.out.len = (uint32_t)sizeof(told.out) + head + len + 1;
    told.body[0] = FUSE_ROOT;
    told.body[child ? 1 : 0] = child ? child : FUSE_ROOT;
    memcpy(&told.body[child ? 2 : 1], &len, sizeof(len));
    memcpy((char *)told.body + head, name, len);
    require(write(wdev, &told, told.out.len) == (ssize_t)told.out.len, "tell of a name");
}

/** UNLINK of "w2": answer it, and then tell of the removal by DELETE, as a
 * daemon that watches its files does, and let the name "w" go. */
static void w_unlink(const struct fuse_in *in)
{
    require(sh->wb_two && !strcmp((const char *)(in + 1), "w2"), "UNLINK of w2");
    sh->wb_two = 0;
    wanswer(in, 0, NULL, 0);
    w_tell(FUSE_NOTIFY_DELETE, NODE_W, "w2");
    w_tell(FUSE_NOTIFY_INVAL_ENTRY, 0, "w");
}

/** GETATTR, or SETATTR, which cuts or grows the daemon's file, zeros past
 * a cut, and sets its modification time. */
static void w_attr(const struct fuse_in *in)
{
    struct fuse_attr_out out;
    struct fuse_setattr_in set;

    if (in->opcode == FUSE_SETATTR) {
        memcpy(&set, in + 1, sizeof(set));
        if (sh->wb_fail_times && in->nodeid == NODE_W && (set.valid & FUSE_ATTR_MTIME)) {
            wanswer(in, -EIO, NULL, 0);
            return;
        }
        if ((set.valid & FUSE_ATTR_SIZE) && in->nodeid == NODE_W) {
            require(set.size <= W_SIZE, "a size w can hold");
            memset((void *)(sh->wb + set.size), 0, W_SIZE - set.size);
            sh->wb_size = (uint32_t)set.size;
            sh->wb_setsize++;
        } else if (set.valid & FUSE_ATTR_SIZE) {
            sh->big_size = set.size;
        }
        if ((set.valid & FUSE_ATTR_MTIME) && in->nodeid == NODE_W) {
            sh->wb_mtime = set.mtime;
            sh->wb_settimes++;
        }
    }
    memset(&out, 0, sizeof(out));
    wattrs(in->nodeid, &out.attr);
    wanswer(in, 0, &out, sizeof(out));
}

/** READ of "w" from its bytes, or of "big" as zeros, up to the size. */
static void w_read(const struct fuse_in *in)
{
    struct fuse_io_in io;
    uint64_t size = in->nodeid == NODE_W ? sh->wb_size : sh->big_size;
    uint32_t len = 0;

    memcpy(&io, in + 1, sizeof(io));
    require(io.size <= MAX_WRITE, "READ within MAX_WRITE");
    if (io.offset < size) {
        len = size - io.offset < io.size ? (uint32_t)(size - io.offset) : io.size;
    }
    if (in->nodeid == NODE_W) {
        sh->wb_reads++;
        memcpy(wbody, (const void *)(sh->wb + io.offset), len);
    } else {
        sh->big_reads++;
        memset(wbody, 0, len);
    }
    wanswer(in, 0, wbody, len);
}

/** WRITE of "w" into its bytes, refused with EIO or answered late when the
 * case asks, or of "big", whose bytes are counted. */
static void w_write(const struct fuse_in *in)
{
    struct fuse_io_in io;
    struct write_out out = {0, 0};
    int cached;

    memcpy(&io, in + 1, sizeof(io));
    require(in->len == sizeof(*in) + sizeof(io) + io.size, "a WRITE's length");
    cached = (io.io_flags & FUSE_WRITE_CACHE) != 0;
    out.size = io.size;
    if (in->nodeid == NODE_B) {
        sh->big_writes += cached;
        sh->big_bytes += io.size;
        if (io.offset + io.size > sh->big_size) {
            sh->big_size = io.offset + io.size;
        }
        wanswer(in, 0, &out, sizeof(out));
        return;
    }
    sh->wb_writes += cached;
    sh->wb_plain += !cached;
    if (sh->wb_fail) {
        wanswer(in, -EIO, NULL, 0);
        return;
    }
    require(io.offset + io.size <= W_SIZE, "a WRITE w can hold");
    memcpy((void *)(sh->wb + io.offset), (const char *)(in + 1) + sizeof(io), io.size);
    if (io.offset + io.size > sh->wb_end) {
        sh->wb_end = (uint32_t)(io.offset + io.size);
    }
    if (io.offset + io.size > sh->wb_size) {
        sh->wb_size = (uint32_t)(io.offset + io.size);
    }
    sh->wb_held += sh->wb_hold != 0;
    while (sh->wb_hold) {
        usleep(1000);
    }
    wanswer(in, 0, &out, sizeof(out));
}

/** Answer the requests that carry no data of their own. */
static void w_other(const struct fuse_in *in)
{
    struct open_out open;
    struct fuse_statfs_out statfs;

    switch (in->opcode) {
    case FUSE_OPEN:
        memset(&open, 0, sizeof(open));
        open.fh = in->nodeid;
        wanswer(in, 0, &open, sizeof(open));
        break;
    case FUSE_STATFS:
        memset(&statfs, 0, sizeof(statfs));
        statfs.bsize = 4096;
        statfs.namelen = 255;
        wanswer(in, 0, &statfs, sizeof(statfs));
        break;
    case FUSE_FSYNC:
        sh->wb_fsync_size = sh->wb_size;
        wanswer(in, 0, NULL, 0);
        break;
    case FUSE_UNLINK:
        w_unlink(in);
        break;
    case FUSE_FLUSH:
    case FUSE_RELEASE:
        wanswer(in, 0, NULL, 0);
        break;
    case FUSE_FORGET:
    case FUSE_BATCH_FORGET:
    case FUSE_INTERRUPT:
        break;
    default:
        wanswer(in, -ENOSYS, NULL, 0);
        break;
    }
}

/** Serve the writeback mount until its connection ends. */
static void wserve(void)
{
    const struct fuse_in *in = &wreq.in;

    for (;;) {
        ssize_t n;

        if (sh->wb_slow) {
            usleep(5000);
        }
        n = read(wdev, wreq.wire, sizeof(wreq));

        if (n < 0 && errno == ENODEV) {
            _exit(0);
        }
        require(n >= (ssize_t)sizeof(*in) && in->len == (size_t)n, "read a writeback request");
        if (in->opcode < 64) {
            sh->ops[in->opcode]++;
        }
        if (in->opcode == FUSE_INIT) {
            w_init(in);
        } else if (in->opcode == FUSE_LOOKUP) {
            w_lookup(in);
        } else if (in->opcode == FUSE_GETATTR || in->opcode == FUSE_SETATTR) {
            w_attr(in);
        } else if (in->opcode == FUSE_READ) {
            w_read(in);
        } else if (in->opcode == FUSE_WRITE) {
            w_write(in);
        } else {
            w_other(in);
        }
    }
}

/** Writes go into pages and stay there until fsync: a write into part of a
 * page within the file reads the page first, and one that covers a page or
 * begins past the end reads nothing; the kernel keeps the size, which the
 * daemon's attributes do not replace; fsync sends the dirty pages in a
 * WRITE flagged FUSE_WRITE_CACHE for each run of them, before FSYNC, and
 * the times by SETATTR. */
static void check_kept(void)
{
    static unsigned char want[W_SIZE], got[W_SIZE];
    struct stat st;
    uint32_t reads = sh->wb_reads, writes = sh->ops[FUSE_WRITE], i;
    int fd = open(WPLACE "/w", O_RDWR);

    require(fd >= 0, "open w");
    require(sh->wb_offered, "INIT offers FUSE_WRITEBACK_CACHE");
    for (i = 0; i < W_START; i++) {
        want[i] = wpattern(i);
    }
    memset(want + 1000, 'A', 100);
    require(pwrite(fd, want + 1000, 100, 1000) == 100, "write part of a page");
    require(sh->wb_reads == reads + 1, "a write into part of a page reads it first");
    memset(want + 8192, 'B', 4096);
    require(pwrite(fd, want + 8192, 4096, 8192) == 4096 && sh->wb_reads == reads + 1,
            "a write of a whole page reads nothing");
    memcpy(want + 20000, "tail-bytes", 10);
    require(pwrite(fd, want + 20000, 10, 20000) == 10 && sh->wb_reads == reads + 1,
            "a write past the end reads nothing");
    require(fstat(fd, &st) == 0 && st.st_size == 20010 && sh->wb_size == W_START,
            "the kernel keeps the size it wrote");
    require(sh->ops[FUSE_WRITE] == writes, "the writes stay in the pages");
    require(pread(fd, got, 20010, 0) == 20010 && !memcmp(got, want, 20010),
            "a read gives the pages written and zeros between");
    require(sh->ops[FUSE_WRITE] == writes, "a read writes nothing back");
    require(fsync(fd) == 0, "fsync w");
    require(sh->wb_size == 20010 && !memcmp((const void *)sh->wb, want, 20010),
            "fsync writes the pages back");
    require(sh->wb_writes == 3 && sh->wb_plain == 0,
            "in a WRITE flagged FUSE_WRITE_CACHE for each run of dirty pages");
    require(sh->wb_fsync_size == 20010, "before FSYNC");
    require(sh->wb_settimes >= 1 && fstat(fd, &st) == 0 && (uint64_t)st.st_mtime == sh->wb_mtime,
            "and the times by SETATTR");
    require(close(fd) == 0, "close w");
    dprintf(1, "fuse io: writes kept in pages and written back passed\n");
}

/** Fill page `index` of "w" with `c` through `fd`. */
static void put_page(int fd, uint32_t index, int c)
{
    static unsigned char page[4096];

    memset(page, c, sizeof(page));
    require(pwrite(fd, page, sizeof(page), (off_t)index * 4096) == sizeof(page), "write a page");
}

/** Whether page `index` of "w" at the daemon has `c` from end to end. */
static int served(uint32_t index, int c)
{
    const volatile unsigned char *p = sh->wb + index * 4096u;
    uint32_t i;

    for (i = 0; i < 4096 && p[i] == c; i++) {
    }
    return i == 4096;
}

/** sync_file_range with SYNC_FILE_RANGE_WRITE sends the dirty pages that the
 * range touches in WRITEs, and not the one beside them, no time and no FSYNC;
 * again, or for a range with no dirty page, it sends nothing; a length of 0
 * means to the end. A refused page is reported by a call with a flag that
 * waits, once to each description, and then not by its fsync. */
static void check_range(void)
{
    uint32_t writes, syncs, times;
    int fd = open(WPLACE "/w", O_RDWR), other = open(WPLACE "/w", O_RDWR);

    require(fd >= 0 && other >= 0, "open w for its ranges");
    put_page(fd, 0, 'a');
    put_page(fd, 2, 'b');
    put_page(fd, 3, 'c');
    writes = sh->wb_writes;
    syncs = sh->ops[FUSE_FSYNC];
    times = sh->wb_settimes;
    require(sync_file_range(fd, 8192, 4096, SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER) ==
                0,
            "sync_file_range of a page");
    require(served(2, 'b') && sh->wb_writes == writes + 1, "sends that page");
    require(!served(0, 'a') && !served(3, 'c'), "and no other");
    require(sync_file_range(fd, 8192, 4096, SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER) ==
                    0 &&
                sync_file_range(fd, 1 << 20, 4096, SYNC_FILE_RANGE_WRITE) == 0 &&
                sh->wb_writes == writes + 1,
            "a range with no dirty page sends nothing");
    require(sync_file_range(fd, 12288 + 5, 1,
                            SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE |
                                SYNC_FILE_RANGE_WAIT_AFTER) == 0 &&
                served(3, 'c') && !served(0, 'a') && sh->wb_writes == writes + 2,
            "a byte of a page sends the page");
    require(sync_file_range(fd, 0, 0, SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER) == 0 &&
                served(0, 'a') && sh->wb_writes == writes + 3,
            "a length of 0 means to the end");
    require(sh->ops[FUSE_FSYNC] == syncs && sh->wb_settimes == times, "with no FSYNC and no times");

    sh->wb_fail = 1;
    put_page(fd, 1, 'd');
    require(sync_file_range(fd, 4096, 4096, SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER) ==
                    -1 &&
                errno == EIO,
            "a refused page is reported");
    sh->wb_fail = 0;
    require(sync_file_range(fd, 0, 0, SYNC_FILE_RANGE_WAIT_BEFORE) == 0 && fsync(fd) == 0, "once");
    require(sync_file_range(other, 0, 0, SYNC_FILE_RANGE_WAIT_BEFORE) == -1 && errno == EIO &&
                fsync(other) == 0,
            "and once to another description, by a call that only waits");
    require(close(fd) == 0 && close(other) == 0, "close w after its ranges");
    dprintf(1, "fuse io: sync_file_range sends the pages of its range passed\n");
}

/** A write-back the daemon refuses: fsync reports it once to each
 * description, and close reports a later one, once, which fsync of each
 * other description reports too, as Linux's error sequence does. The error is
 * the file's and not its inode number's: fsync reports it once the daemon has
 * given the file another number, and not for another file that the daemon gives
 * the same one. */
static void check_errors(void)
{
    static unsigned char page[4096];
    struct stat st;
    int fd = open(WPLACE "/w", O_RDWR), other = open(WPLACE "/w", O_RDWR), big;

    require(fd >= 0 && other >= 0, "open w twice");
    memset(page, 'C', sizeof(page));
    sh->wb_fail = 1;
    require(pwrite(fd, page, sizeof(page), 0) == sizeof(page), "a write the daemon will refuse");
    require(fsync(fd) == -1 && errno == EIO, "fsync reports the failed write-back");
    require(fsync(fd) == 0, "once");
    require(fsync(other) == -1 && errno == EIO, "and once to each description");
    require(fsync(other) == 0, "once to the other too");
    require(pwrite(fd, page, sizeof(page), 4096) == sizeof(page), "another write to refuse");
    require(close(fd) == -1 && errno == EIO, "close reports the failed write-back");
    sh->wb_fail = 0;
    require(fsync(other) == -1 && errno == EIO, "which fsync of another description sees");
    fd = open(WPLACE "/w", O_RDWR);
    sh->wb_ino = 77;
    require(fd >= 0 && fstat(fd, &st) == 0 && st.st_ino == 77, "w has another inode number");
    sh->wb_fail = 1;
    require(pwrite(fd, page, sizeof(page), 0) == sizeof(page) && close(fd) == -1 && errno == EIO,
            "close reports a failed write-back under it");
    sh->wb_fail = 0;
    big = open(WPLACE "/big", O_RDWR);
    require(big >= 0 && fstat(big, &st) == 0 && st.st_ino == 77 && fsync(big) == 0,
            "which fsync of another file of that number does not");
    require(fsync(other) == -1 && errno == EIO, "and fsync of the file does");
    sh->wb_ino = 0;
    require(close(other) == 0 && close(big) == 0, "close reports it once");
    dprintf(1, "fuse io: a failed write-back reported once passed\n");
}

/** Two files the daemon gives one inode number are locked apart, by flock and
 * by fcntl, while two descriptions of one file share its locks. */
static void check_one_number(void)
{
    struct flock lock;
    struct stat st, other;
    int w, again, big;

    memset(&lock, 0, sizeof(lock));
    lock.l_type = F_WRLCK;
    lock.l_whence = SEEK_SET;
    sh->wb_ino = 77;
    w = open(WPLACE "/w", O_RDWR);
    again = open(WPLACE "/w", O_RDWR);
    big = open(WPLACE "/big", O_RDWR);
    require(w >= 0 && again >= 0 && big >= 0, "open two files of one number");
    require(fstat(w, &st) == 0 && fstat(big, &other) == 0 && st.st_ino == 77 && other.st_ino == 77,
            "each has the number");
    require(flock(w, LOCK_EX) == 0, "flock of the first");
    require(flock(big, LOCK_EX | LOCK_NB) == 0, "flock of the second");
    require(flock(again, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK,
            "flock of the first by another description");
    require(fcntl(w, F_OFD_SETLK, &lock) == 0, "a record lock of the first");
    require(fcntl(big, F_OFD_SETLK, &lock) == 0, "a record lock of the second");
    require(fcntl(again, F_OFD_SETLK, &lock) == -1 && errno == EAGAIN,
            "a record lock of the first by another description");
    sh->wb_ino = 0;
    require(close(w) == 0 && close(again) == 0 && close(big) == 0, "close the two files");
    dprintf(1, "fuse io: locks of two files of one inode number passed\n");
}

/** Require a statx of `path` below `fd` to send the daemon `asks` GETATTRs and
 * to say whether the file is its mount's root as `root` does. */
static void statx_asks(int fd, const char *path, uint32_t asks, int root, const char *what)
{
    uint32_t before = sh->ops[FUSE_GETATTR];
    struct statx st;

    require(statx(fd, path, AT_EMPTY_PATH, STATX_BASIC_STATS, &st) == 0 &&
                !(st.stx_attributes & MOUNT_ROOT) == !root,
            what);
    require(sh->ops[FUSE_GETATTR] == before + asks, what);
}

/** A statx asks the daemon for the attributes of the file once, and for none to
 * learn whether it is the mount's root. The daemon's attributes stand for no
 * time, and yet a walk to "w" asks for none of the directory it searches, since
 * the daemon judges there (no default_permissions). */
static void check_statx(void)
{
    int w = open(WPLACE "/w", O_RDONLY), dir = open(WPLACE, O_RDONLY | O_DIRECTORY);

    require(w >= 0 && dir >= 0, "open w and the root");
    statx_asks(w, "", 1, 0, "statx of an open file");
    statx_asks(dir, "", 1, 1, "statx of the open root");
    statx_asks(AT_FDCWD, WPLACE "/w", 1, 0, "statx of a path");
    statx_asks(AT_FDCWD, WPLACE, 1, 1, "statx of the root's path");
    require(close(w) == 0 && close(dir) == 0, "close w and the root");
    dprintf(1, "fuse io: a statx that asks once passed\n");
}

/** Wait until the daemon has taken every request queued before now. */
static void w_settle(void)
{
    struct statfs st;

    require(statfs(WPLACE, &st) == 0, "statfs to settle the queue");
}

/** "w" loses its second name while it is open with bytes the daemon will
 * refuse, and the daemon tells of the removal it was asked for. The close
 * reports the failure, and since "w" still has a name the next open has it to
 * report too, as on Linux, whose inode stays. */
static void check_two_names(void)
{
    static unsigned char page[4096];
    int fd;

    w_settle();
    sh->wb_two = 1;
    fd = open(WPLACE "/w", O_RDWR);
    require(fd >= 0 && pwrite(fd, page, sizeof(page), 0) == sizeof(page), "write w of two names");
    require(unlink(WPLACE "/w2") == 0, "remove its second name");
    w_settle();
    sh->wb_fail = 1;
    require(close(fd) == -1 && errno == EIO, "close reports the failed write-back");
    sh->wb_fail = 0;
    w_settle();
    fd = open(WPLACE "/w", O_RDWR);
    require(fd >= 0 && fsync(fd) == -1 && errno == EIO, "the next open has it to report");
    require(fsync(fd) == 0 && close(fd) == 0, "once");
    dprintf(1, "fuse io: a failed write-back of a file with one name removed passed\n");
}

/** A write past the last page the cache can name, at 16 TiB, goes to the daemon
 * at once, in WRITEs it can read, with more bytes than one of them takes. */
static void check_far(void)
{
    static unsigned char bytes[2 * MAX_WRITE];
    uint64_t sent = sh->big_bytes;
    int fd = open(WPLACE "/big", O_RDWR);

    require(fd >= 0 && pwrite(fd, bytes, sizeof(bytes), (off_t)1 << 44) == sizeof(bytes) &&
                sh->big_bytes == sent + sizeof(bytes),
            "a write past the cache's reach");
    require(ftruncate(fd, 0) == 0 && close(fd) == 0, "cut big back");
    sh->big_bytes = sent;
}

/** Direct I/O beside a dirty page the daemon refuses: the read and the
 * write fail with the write-back's error, where a READ would give the
 * daemon's older bytes and a WRITE would go before the page's, and neither
 * is sent. The program was told, so close is silent, as on Linux. */
static void check_direct(void)
{
    static unsigned char page[4096] __attribute__((aligned(4096)));
    static unsigned char got[4096] __attribute__((aligned(4096)));
    uint32_t reads, plain;
    int fd = open(WPLACE "/w", O_RDWR), direct = open(WPLACE "/w", O_RDWR | O_DIRECT);

    require(fd >= 0 && direct >= 0, "open w through the cache and directly");
    memset(page, 'D', sizeof(page));
    require(pwrite(fd, page, sizeof(page), 0) == sizeof(page) &&
                pread(direct, got, sizeof(got), 0) == sizeof(got) &&
                !memcmp(got, page, sizeof(page)),
            "a direct read follows the dirty page's write-back");
    sh->wb_fail = 1;
    reads = sh->wb_reads;
    plain = sh->wb_plain;
    require(pwrite(fd, page, sizeof(page), 0) == sizeof(page) &&
                pread(direct, got, sizeof(got), 0) == -1 && errno == EIO && sh->wb_reads == reads,
            "a direct read ends with the write-back's error");
    require(pwrite(fd, page, sizeof(page), 0) == sizeof(page) &&
                pwrite(direct, got, sizeof(got), 0) == -1 && errno == EIO && sh->wb_plain == plain,
            "and so does a direct write");
    sh->wb_fail = 0;
    require(close(fd) == 0 && close(direct) == 0, "close does not report it again");
    dprintf(1, "fuse io: direct I/O after a failed write-back passed\n");
}

/** Times the daemon refuses: fsync and close report it, and the next fsync
 * sends them again. An fsync of a description opened after that close reports
 * it too, once, since no fsync has yet. */
static void check_times(void)
{
    static unsigned char page[4096];
    struct stat st;
    uint32_t sent;
    int fd = open(WPLACE "/w", O_RDWR);

    require(fd >= 0 && pwrite(fd, page, sizeof(page), 0) == sizeof(page), "write w");
    sent = sh->wb_settimes;
    sh->wb_fail_times = 1;
    require(fsync(fd) == -1 && errno == EIO, "fsync reports the times refused");
    sh->wb_fail_times = 0;
    require(fsync(fd) == 0 && sh->wb_settimes == sent + 1, "the next fsync sends them again");
    require(fstat(fd, &st) == 0 && (uint64_t)st.st_mtime == sh->wb_mtime, "the daemon has them");
    require(pwrite(fd, page, sizeof(page), 0) == sizeof(page), "write w again");
    sh->wb_fail_times = 1;
    require(close(fd) == -1 && errno == EIO, "close reports the times refused");
    sh->wb_fail_times = 0;
    fd = open(WPLACE "/w", O_RDONLY);
    require(fd >= 0 && close(fd) == 0, "which no later close does");
    fd = open(WPLACE "/w", O_RDWR);
    require(fd >= 0 && fsync(fd) == -1 && errno == EIO, "but the first fsync after it does");
    require(fsync(fd) == 0 && close(fd) == 0, "once");
    dprintf(1, "fuse io: times sent again after a failure passed\n");
}

static volatile sig_atomic_t alarms;

/** Count a tick of the timer. */
static void on_alarm(int signo)
{
    (void)signo;
    alarms++;
}

/** Signals during write-backs: a timer's tick a millisecond, with a daemon
 * that leaves each request queued for five, takes no page away, and fsync's own
 * request gets its answer, since the daemon takes no notice of INTERRUPT. Then
 * syncfs reports the failures of the rows before, which no syncfs has, and
 * writes a dirty page back. */
static void check_signals(void)
{
    static unsigned char page[4096];
    struct itimerval tick = {{0, 1000}, {0, 1000}}, none = {{0, 0}, {0, 0}};
    struct sigaction act;
    uint32_t i;
    int fd = open(WPLACE "/w", O_RDWR), rc;

    require(fd >= 0, "open w");
    memset(&act, 0, sizeof(act));
    act.sa_handler = on_alarm;
    require(sigaction(SIGALRM, &act, NULL) == 0, "handle SIGALRM");
    sh->wb_slow = 1;
    for (i = 0; i < 32; i++) {
        memset(page, (int)('a' + i % 26), sizeof(page));
        require(pwrite(fd, page, sizeof(page), 0) == sizeof(page), "write under the timer");
        alarms = 0;
        require(setitimer(ITIMER_REAL, &tick, NULL) == 0, "start the timer");
        rc = fsync(fd);
        require(rc == 0, "fsync under the timer");
        require(setitimer(ITIMER_REAL, &none, NULL) == 0, "stop the timer");
        require(alarms > 0 && !memcmp((const void *)sh->wb, page, sizeof(page)),
                "a signal takes no dirty page away");
    }
    sh->wb_slow = 0;
    require(fsync(fd) == 0, "no write-back failed");
    require(syncfs(fd) == -1 && errno == EIO, "syncfs reports the failures before it");
    memset(page, 'Y', sizeof(page));
    require(pwrite(fd, page, sizeof(page), 0) == sizeof(page) && syncfs(fd) == 0, "syncfs of w");
    require(!memcmp((const void *)sh->wb, page, sizeof(page)), "syncfs writes a dirty page back");
    require(close(fd) == 0, "close w");
    dprintf(1, "fuse io: write-backs under signals and syncfs passed\n");
}

/** A truncation within dirty pages: SETATTR cuts the daemon's file with no
 * WRITE before it, the pages past the cut go, the rest of the page it falls
 * in reads as zeros, and no WRITE reaches past it later. */
static void check_truncation(void)
{
    static unsigned char pages[3 * 4096], got[8192];
    struct stat st;
    uint32_t setsize = sh->wb_setsize, writes;
    int fd = open(WPLACE "/w", O_RDWR);

    memset(pages, 'E', sizeof(pages));
    require(fd >= 0 && pwrite(fd, pages, sizeof(pages), 0) == sizeof(pages), "write three pages");
    writes = sh->ops[FUSE_WRITE];
    sh->wb_end = 0;
    require(ftruncate(fd, 5000) == 0, "cut w within its dirty pages");
    require(sh->wb_setsize == setsize + 1 && sh->wb_size == 5000 && sh->ops[FUSE_WRITE] == writes,
            "SETATTR cuts the daemon's file, with no WRITE first");
    require(fstat(fd, &st) == 0 && st.st_size == 5000, "the size kept is the cut's");
    require(ftruncate(fd, 8192) == 0 && pread(fd, got, 8192, 0) == 8192, "grow w again and read");
    require(!memcmp(got, pages, 5000) && zero(got + 5000, 8192 - 5000),
            "the bytes past the cut read as zeros");
    require(fsync(fd) == 0 && sh->wb_end <= 8192 && sh->wb_size == 8192,
            "fsync writes nothing past the end");
    require(!memcmp((const void *)sh->wb, pages, 5000) && zero(sh->wb + 5000, 8192 - 5000),
            "the daemon has what the cut left");
    require(close(fd) == 0, "close w");
    dprintf(1, "fuse io: a truncation of dirty pages passed\n");
}

/** The `nth` number after `key` in the kernel's file `path`, or -1. */
static long kernel_count(const char *path, const char *key, int nth)
{
    static char text[8192];
    int fd = open(path, O_RDONLY);
    size_t len = 0;
    ssize_t n = fd >= 0 ? 1 : -1;
    char *at, *end;
    long value = -1;

    memset(text, 0, sizeof(text));
    while (n > 0 && len < sizeof(text) - 1) {
        n = read(fd, text + len, sizeof(text) - 1 - len);
        len += n > 0 ? (size_t)n : 0;
    }
    if (fd >= 0) {
        close(fd);
    }
    at = strstr(text, key);
    if (!at) {
        return -1;
    }
    for (at += strlen(key); nth > 0; nth--, at = end) {
        value = strtol(at, &end, 10);
        if (end == at) {
            return -1;
        }
    }
    return value;
}

/** MemFree, in KiB, or -1. */
static long free_kib(void)
{
    return kernel_count("/proc/meminfo", "MemFree:", 1);
}

/** The turns of kswapd that have ended since boot, or -1. */
static long kswapd_turns(void)
{
    return kernel_count("/proc/vmstat", "\npageoutrun ", 1);
}

/** The passes of reclaim over FUSE's pages since boot that took none, or -1. */
static long fuse_bare(void)
{
    return kernel_count("/sys/kernel/debug/reclaim", "\nfuse ", 5);
}

/** The minimum watermark, in KiB, or -1, with room for the probe's own calls.
 * On Rach2 the reserve is a 32nd of managed memory, capped at 64 MiB, and
 * min_free_kbytes is added to it. */
static long pressure_floor(void)
{
    long reserve = kernel_count("/proc/meminfo", "MemTotal:", 1) / 32;
    long min = kernel_count("/proc/sys/vm/min_free_kbytes", "", 1);

    if (reserve <= 0 || min <= 0) {
        return -1;
    }
    if (reserve > 65536) {
        reserve = 65536;
    }
    return reserve + min + 64;
}

/**
 * Take half of the memory above `floor`, a page at least, whenever MemFree is
 * above it, and hold it, until a pass of reclaim over FUSE's pages has taken
 * none: every clean page is gone then, and the pass found the dirty ones.
 * Returns the KiB taken, or -1 when kswapd passes FUSE's pages by.
 *
 * The end comes by itself. Free memory at the floor is below the low
 * watermark, so kswapd is woken at the next tick; it gives back frames, which
 * are taken again, or its turn ends with every source asked for more than it
 * had. MemFree may stand at the floor meanwhile, when kswapd took the last
 * clean page before the load came there, and says nothing.
 *
 * The frames are taken inside a call, since the kernel has root reclaim for
 * itself in a fault from user mode alone: such a pass never looks at FUSE's
 * pages and counts as one that took none.
 */
static long press_until_bare(long floor)
{
    long bare = fuse_bare(), taken = 0, turns = -1, now, free_kb, pages;

    require(bare >= 0 && kswapd_turns() >= 0, "read what the kernel counts of reclaim");
    for (;;) {
        now = kswapd_turns();
        if (fuse_bare() != bare) {
            return taken;
        }
        free_kb = free_kib();
        require(free_kb >= 0, "read MemFree");
        if (free_kb > floor) {
            pages = (free_kb - floor) / 8 > 0 ? (free_kb - floor) / 8 : 1;
            require(mmap(NULL, (size_t)pages * 4096, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0) != MAP_FAILED,
                    "map the memory for pressure");
            taken += pages * 4;
            turns = -1;
        } else if (turns < 0) {
            turns = now;
        } else if (now - turns >= 2) {
            /* The second of them began and ended with memory at the floor. */
            return -1;
        }
        sched_yield();
    }
}

/**
 * Fork a child that, once a byte comes on `*go`, uses memory down to the
 * minimum watermark until reclaim has found only dirty pages of FUSE's
 * (`press_until_bare`), and gives it back on exit, with status 0. Fork before
 * the part opens its files, since each close of an inherited descriptor
 * flushes the file's pages.
 */
static pid_t memory_child(int *go)
{
    pid_t child;
    int pp[2];
    char byte;

    require(pipe(pp) == 0, "a pipe to start the memory child");
    child = fork();
    require(child >= 0, "fork a child to use memory");
    if (!child) {
        long floor, taken;

        close(pp[1]);
        require(read(pp[0], &byte, 1) == 1, "the memory child's start");
        floor = pressure_floor();
        require(floor > 0, "read the minimum watermark");
        taken = press_until_bare(floor);
        if (taken < 0) {
            dprintf(1, "fuse io: kswapd passed FUSE's pages by, %ld KiB free, floor %ld KiB\n",
                    free_kib(), floor);
            _exit(1);
        }
        dprintf(1, "fuse io: pressure took %ld KiB, %ld KiB free, floor %ld KiB\n", taken,
                free_kib(), floor);
        _exit(0);
    }
    close(pp[0]);
    *go = pp[1];
    return child;
}

/** Start the child of `memory_child` and wait for its end. */
static void use_memory(pid_t child, int go)
{
    int status;

    require(write(go, "g", 1) == 1, "start the memory child");
    close(go);
    require(waitpid(child, &status, 0) == child && status == 0,
            "with memory short, reclaim asks FUSE until it has only dirty pages");
}

/**
 * The dirty limit and reclaim: writes of more than the limit send pages
 * back while they go on, with no fsync or close; reclaim takes clean pages
 * and never a dirty one, which it neither writes nor drops, and once it has
 * found only dirty pages the next write sends its file's back.
 */
static void check_pressure(void)
{
    static unsigned char chunk[MAX_WRITE], got[W_SIZE];
    uint32_t i, flushes, fsyncs, writes, reads, bigs;
    int go, fd, w;
    pid_t child = memory_child(&go);

    flushes = sh->ops[FUSE_FLUSH];
    fsyncs = sh->ops[FUSE_FSYNC];
    fd = open(WPLACE "/big", O_RDWR);
    require(fd >= 0, "open big");
    for (i = 0; i < B_SIZE; i += MAX_WRITE) {
        require(pwrite(fd, chunk, MAX_WRITE, i) == MAX_WRITE, "write big");
    }
    require(sh->big_writes > 0 && sh->ops[FUSE_FLUSH] == flushes && sh->ops[FUSE_FSYNC] == fsyncs,
            "past the dirty limit, writes send pages back as they go");
    require(close(fd) == 0 && sh->big_bytes == B_SIZE && sh->big_size == B_SIZE,
            "close sends the rest");
    fd = open(WPLACE "/big", O_RDONLY);
    require(fd >= 0 && pread(fd, chunk, MAX_WRITE, 0) == MAX_WRITE, "read big into the cache");
    w = open(WPLACE "/w", O_RDWR);
    for (i = 0; i < W_SIZE; i++) {
        got[i] = (unsigned char)(i * 3u + 1u);
    }
    writes = sh->wb_writes;
    require(w >= 0 && pwrite(w, got, W_SIZE, 0) == W_SIZE && sh->wb_writes == writes,
            "dirty pages under the limit stay");
    reads = sh->wb_reads;
    bigs = sh->big_reads;
    use_memory(child, go);
    require(sh->wb_writes == writes && sh->wb_reads == reads,
            "reclaim neither writes nor drops a dirty page");
    require(pread(fd, chunk, 4096, 0) == 4096 && sh->big_reads > bigs, "reclaim takes clean pages");
    memset(chunk, 0, sizeof(chunk));
    for (i = 0; i < W_SIZE; i += MAX_WRITE) {
        require(pread(w, chunk, MAX_WRITE, i) == MAX_WRITE && !memcmp(chunk, got + i, MAX_WRITE),
                "the dirty pages read back");
    }
    require(sh->wb_reads == reads, "from the cache");
    require(pwrite(w, "G", 1, 0) == 1 && sh->wb_writes > writes,
            "after reclaim found only dirty pages, a write sends them back");
    got[0] = 'G';
    require(fsync(w) == 0 && !memcmp((const void *)sh->wb, got, W_SIZE), "the daemon has them");
    require(close(w) == 0 && close(fd) == 0, "close w and big");
    dprintf(1, "fuse io: the dirty limit and reclaim passed\n");
}

/** An unmount beside a syncfs that sleeps for the daemon's answer to a WRITE:
 * a bind keeps the file system, so the unmount passes the syncfs by, which goes
 * on. The bind then takes the mount's place for the rows after. */
static void check_sync_unmount(void)
{
    static unsigned char page[4096];
    uint32_t held = sh->wb_held;
    int fd, status;
    pid_t syncer;

    require(mkdir(WBIND, 0755) == 0 && mount(WPLACE, WBIND, NULL, MS_BIND, NULL) == 0,
            "bind the mount");
    fd = open(WBIND "/w", O_RDWR);
    require(fd >= 0 && pwrite(fd, page, sizeof(page), 0) == sizeof(page), "write w by the bind");
    sh->wb_hold = 1;
    syncer = fork();
    require(syncer >= 0, "fork the syncfs");
    if (!syncer) {
        _exit(syncfs(fd) == 0 ? 0 : errno);
    }
    while (sh->wb_held == held) {
        sched_yield();
    }
    require(umount(WPLACE) == 0, "unmount beside a syncfs that waits for the daemon");
    require(waitpid(syncer, &status, WNOHANG) == 0, "the syncfs waits on");
    sh->wb_hold = 0;
    require(waitpid(syncer, &status, 0) == syncer && status == 0, "the syncfs ends");
    require(close(fd) == 0 && mount(WBIND, WPLACE, NULL, MS_BIND, NULL) == 0 && umount(WBIND) == 0,
            "put the bind in the mount's place");
    dprintf(1, "fuse io: an unmount beside a syncfs passed\n");
}

/** The daemon dies with a page dirty: close reports the page lost, and the
 * mount goes. */
static void check_death(pid_t daemon)
{
    static unsigned char page[4096];
    int fd = open(WPLACE "/w", O_RDWR), status;

    require(fd >= 0 && pwrite(fd, page, sizeof(page), 0) == sizeof(page), "write a page");
    require(waitpid(daemon, &status, WNOHANG) == 0, "the daemon lives until the kill");
    require(kill(daemon, SIGKILL) == 0 && waitpid(daemon, &status, 0) == daemon,
            "kill the daemon with a page dirty");
    require(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "the daemon ends by the SIGKILL");
    require(close(fd) == -1 && errno == EIO, "close reports the page lost with the daemon");
    require(umount(WPLACE) == 0, "unmount after the daemon's death");
    dprintf(1, "fuse io: dirty pages at the daemon's death passed\n");
}

void check_writeback(void)
{
    pid_t daemon;
    uint32_t i;

    for (i = 0; i < W_START; i++) {
        sh->wb[i] = wpattern(i);
    }
    sh->wb_size = W_START;
    sh->wb_mtime = 1000;
    wdev = mount_fuse(WPLACE);
    daemon = fork();
    require(daemon >= 0, "fork the writeback daemon");
    if (!daemon) {
        wserve();
    }
    close(wdev);
    check_kept();
    check_range();
    check_errors();
    check_one_number();
    check_statx();
    check_two_names();
    check_far();
    check_direct();
    check_times();
    check_signals();
    check_truncation();
    check_pressure();
    check_sync_unmount();
    check_death(daemon);
}
