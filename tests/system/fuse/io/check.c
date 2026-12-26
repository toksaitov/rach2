/*
 * Check how a FUSE daemon moves bytes past its own copies, in a disposable
 * RAM boot: requests and replies spliced through pipes, whole or refused,
 * and files passed through to backing files the daemon registers, with the
 * refusals Linux gives, one of them on a disk; writeback.c checks the
 * writeback cache. Each daemon
 * is a child that counts what reaches it in memory it shares with init,
 * which checks the counts.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include "io.h"

/* The parts of Linux's <linux/loop.h> used here, which musl lacks. */
#define LOOP_SET_FD       0x4C00
#define LOOP_CLR_FD       0x4C01
#define LOOP_CTL_GET_FREE 0x4C82

volatile struct shared *sh;

/* The daemon's device, its pipes for requests and replies, and its files. */
static int dev = -1;
static int rp[2], wp[2];
static int s_fd = -1, p_fd = -1;

/* Whether this is the daemon of STACKED. */
static int stacked;

/* A request, up to a WRITE of MAX_WRITE bytes, and an answer's bytes. */
static union {
    struct fuse_in in;
    unsigned char wire[WIRE_MAX];
} request;
static unsigned char answer_buf[WIRE_MAX];

void require(int ok, const char *name)
{
    if (!ok) {
        dprintf(2, "FUSE IO FAIL: %s: %s\n", name, strerror(errno));
        if (getpid() == 1) {
            reboot(RB_POWER_OFF);
        }
        _exit(1);
    }
}

int mount_fuse(const char *place)
{
    char options[80];
    int fd = open("/dev/fuse", O_RDWR);

    require(fd >= 0, "open /dev/fuse");
    snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=0,group_id=0,allow_other", fd);
    require(mkdir(place, 0755) == 0 && mount("io", place, "fuse", 0, options) == 0, "mount");
    return fd;
}

/** The byte of "s" and "p" at `at` as the daemon first serves them. */
static unsigned char pattern(uint32_t at)
{
    return (unsigned char)(at * 7u + at / 4096u);
}

/** Answer `in` with `error`, or with a header and `len` bytes: by writev,
 * or by splice when the case asks, the header put in the pipe by vmsplice
 * and, with `from` 0 or more, the bytes moved into the pipe by splice from
 * that offset of "s" in place of `body`. */
static void answer_from(const struct fuse_in *in, int error, const void *body, uint32_t len,
                        int64_t from)
{
    struct fuse_out out;
    struct iovec iov[2];
    loff_t at = from;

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
    if (!sh->splice) {
        require(writev(dev, iov, 2) == (ssize_t)out.len || (in->opcode == FUSE_RELEASE),
                "answer a request");
        return;
    }
    require(vmsplice(wp[1], iov, 1, 0) == (ssize_t)sizeof(out), "vmsplice an answer's header");
    if (len && from >= 0) {
        require(splice(s_fd, &at, wp[1], NULL, len, 0) == (ssize_t)len, "splice from s");
    } else if (len) {
        require(write(wp[1], body, len) == (ssize_t)len, "put an answer's bytes in the pipe");
    }
    require(splice(wp[0], NULL, dev, NULL, out.len, 0) == (ssize_t)out.len ||
                in->opcode == FUSE_RELEASE,
            "splice an answer");
    sh->spliced_out++;
}

/** Answer `in` from memory. */
static void answer(const struct fuse_in *in, int error, const void *body, uint32_t len)
{
    answer_from(in, error, body, len, -1);
}

/** Fill `a` with the attributes of node `id`. */
static void attrs(uint64_t id, struct fuse_attr *a)
{
    struct stat st;

    memset(a, 0, sizeof(*a));
    a->ino = id;
    a->nlink = 1;
    a->blksize = 4096;
    a->mode = 0100644;
    if (id == FUSE_ROOT) {
        a->mode = 0040755;
        a->nlink = 2;
    } else if (id == NODE_S || id == NODE_P) {
        require(fstat(id == NODE_S ? s_fd : p_fd, &st) == 0, "stat a daemon's file");
        a->size = (uint64_t)st.st_size;
    }
}

/** The request's body past its header. */
static const void *body_of(const struct fuse_in *in)
{
    return in + 1;
}

/** Read one request, by splice into the request pipe when the case asks,
 * with a WRITE's bytes left there for `do_write`: the header's length, or 0
 * for a splice that met EIO. Ends the daemon when the connection does. */
static uint32_t take(void)
{
    ssize_t n;

    if (!sh->splice) {
        n = read(dev, request.wire, sizeof(request));
        if (n < 0 && errno == ENODEV) {
            _exit(0);
        }
        require(n >= (ssize_t)sizeof(request.in) && request.in.len == (size_t)n, "read a request");
        return (uint32_t)n;
    }
    if (sh->small_pipe) {
        require(fcntl(rp[0], F_SETPIPE_SZ, 4096) == 4096, "shrink the request pipe");
    }
    n = splice(dev, NULL, rp[1], NULL, WIRE_MAX, 0);
    if (n < 0 && errno == ENODEV) {
        _exit(0);
    }
    if (n < 0 && errno == EIO && sh->small_pipe) {
        sh->small_pipe = 0;
        sh->splice_eio++;
        require(fcntl(rp[0], F_SETPIPE_SZ, 2 * WIRE_MAX) >= (int)(2 * WIRE_MAX),
                "grow the request pipe");
        return 0;
    }
    require(n >= (ssize_t)sizeof(request.in), "splice a request");
    sh->spliced_in++;
    require(read(rp[0], &request.in, sizeof(request.in)) == sizeof(request.in) &&
                request.in.len == (size_t)n,
            "read a spliced request's header");
    if (request.in.opcode == FUSE_WRITE && request.in.nodeid == NODE_S) {
        require(read(rp[0], request.wire + sizeof(request.in), sizeof(struct fuse_io_in)) ==
                    sizeof(struct fuse_io_in),
                "read a spliced WRITE's header");
    } else if (n > (ssize_t)sizeof(request.in)) {
        require(read(rp[0], request.wire + sizeof(request.in), n - sizeof(request.in)) ==
                    n - (ssize_t)sizeof(request.in),
                "read a spliced request");
    }
    return (uint32_t)n;
}

/** INIT: minor 40, larger writes, and passthrough at a depth of 1, or of 2 for
 * the mount that passes through to a file of the first. */
static void do_init(const struct fuse_in *in)
{
    struct fuse_init_in init;
    struct init_out out;

    memset(&init, 0, sizeof(init));
    memcpy(&init, body_of(in),
           in->len - sizeof(*in) < sizeof(init) ? in->len - sizeof(*in) : sizeof(init));
    sh->init_flags2 = init.flags2;
    memset(&out, 0, sizeof(out));
    out.major = FUSE_MAJOR;
    out.minor = 40;
    out.max_readahead = init.max_readahead;
    out.flags = FUSE_BIG_WRITES | FUSE_MAX_PAGES | FUSE_INIT_EXT;
    out.flags2 = FUSE_PASSTHROUGH2;
    out.max_stack_depth = stacked ? 2 : 1;
    out.max_write = MAX_WRITE;
    out.max_pages = MAX_PAGES;
    out.time_gran = 1;
    answer(in, 0, &out, sizeof(out));
}

/** READ of "s", spliced from its file, or of "p" through the cache. */
static void do_read(const struct fuse_in *in)
{
    struct fuse_io_in io;
    ssize_t n;

    memcpy(&io, body_of(in), sizeof(io));
    require(io.size <= MAX_WRITE, "READ within MAX_WRITE");
    if (in->nodeid == NODE_S && sh->splice) {
        struct stat st;
        uint32_t len = 0;

        require(fstat(s_fd, &st) == 0, "stat s");
        if (io.offset < (uint64_t)st.st_size) {
            len = (uint64_t)st.st_size - io.offset < io.size ? (uint32_t)(st.st_size - io.offset)
                                                             : io.size;
        }
        answer_from(in, 0, NULL, len, (int64_t)io.offset);
        return;
    }
    n = pread(in->nodeid == NODE_S ? s_fd : p_fd, answer_buf, io.size, (off_t)io.offset);
    require(n >= 0, "read a daemon's file");
    answer(in, 0, answer_buf, (uint32_t)n);
}

/** WRITE of "s", its bytes spliced from the request pipe into the file, or
 * of "p" through the cache. */
static void do_write(const struct fuse_in *in)
{
    struct fuse_io_in io;
    struct write_out out = {0, 0};
    loff_t at;

    memcpy(&io, body_of(in), sizeof(io));
    require(in->len == sizeof(*in) + sizeof(io) + io.size, "a WRITE's length");
    if (in->nodeid == NODE_S && sh->splice) {
        at = (loff_t)io.offset;
        require(splice(rp[0], NULL, s_fd, &at, io.size, 0) == (ssize_t)io.size,
                "splice a WRITE's bytes into s");
    } else {
        require(pwrite(in->nodeid == NODE_S ? s_fd : p_fd, (const char *)body_of(in) + sizeof(io),
                       io.size, (off_t)io.offset) == (ssize_t)io.size,
                "write a daemon's file");
    }
    out.size = io.size;
    answer(in, 0, &out, sizeof(out));
}

/** LOOKUP of "s" or "p" in the root. */
static void do_lookup(const struct fuse_in *in)
{
    const char *name = body_of(in);
    struct fuse_entry_out out;
    uint64_t id = !strcmp(name, "s") ? NODE_S : !strcmp(name, "p") ? NODE_P : 0;

    if (in->nodeid != FUSE_ROOT || !id) {
        answer(in, -ENOENT, NULL, 0);
        return;
    }
    memset(&out, 0, sizeof(out));
    out.nodeid = id;
    out.generation = 1;
    out.entry_valid = 100000;
    attrs(id, &out.attr);
    answer(in, 0, &out, sizeof(out));
}

/** GETATTR, or SETATTR, whose size cuts the daemon's file. */
static void do_attr(const struct fuse_in *in)
{
    struct fuse_attr_out out;
    struct fuse_setattr_in set;

    if (in->opcode == FUSE_SETATTR) {
        memcpy(&set, body_of(in), sizeof(set));
        if (set.valid & FUSE_ATTR_SIZE) {
            require(ftruncate(in->nodeid == NODE_S ? s_fd : p_fd, (off_t)set.size) == 0,
                    "cut a daemon's file");
        }
    }
    memset(&out, 0, sizeof(out));
    out.valid = sh->attrs_stand ? 86400 : 0;
    attrs(in->nodeid, &out.attr);
    answer(in, 0, &out, sizeof(out));
}

/** Serve the mount until its connection ends. */
static void serve(void)
{
    for (;;) {
        const struct fuse_in *in = &request.in;

        if (!take()) {
            continue;
        }
        if (in->opcode < 64) {
            sh->ops[in->opcode]++;
        }
        switch (in->opcode) {
        case FUSE_INIT:
            do_init(in);
            break;
        case FUSE_LOOKUP:
            do_lookup(in);
            break;
        case FUSE_GETATTR:
        case FUSE_SETATTR:
            do_attr(in);
            break;
        case FUSE_OPEN:
        case FUSE_OPENDIR: {
            struct open_out out;

            memset(&out, 0, sizeof(out));
            out.fh = in->nodeid;
            if (in->nodeid == NODE_P && (stacked || sh->pass)) {
                out.flags = FOPEN_PASSTHROUGH;
                out.backing_id = stacked ? sh->stacked_id : sh->backing_id;
            }
            answer(in, 0, &out, sizeof(out));
            break;
        }
        case FUSE_READ:
            do_read(in);
            break;
        case FUSE_WRITE:
            do_write(in);
            break;
        case FUSE_STATFS: {
            struct fuse_statfs_out out;

            memset(&out, 0, sizeof(out));
            out.bsize = 4096;
            out.namelen = 255;
            answer(in, 0, &out, sizeof(out));
            break;
        }
        case FUSE_FORGET:
        case FUSE_BATCH_FORGET:
            break;
        case FUSE_FLUSH:
        case FUSE_RELEASE:
        case FUSE_RELEASEDIR:
            answer(in, 0, NULL, 0);
            break;
        default:
            answer(in, -ENOSYS, NULL, 0);
            break;
        }
    }
}

/** Wait until the daemon has taken every request queued before now: a
 * STATFS, which no cache answers, comes after them. */
static void settle(void)
{
    struct statfs st;

    require(statfs(PLACE, &st) == 0, "statfs to settle the queue");
}

/** Splice: every request reaches the daemon by splice and every answer by
 * splice, a WRITE's bytes going from the pipe to the daemon's file and a
 * READ's from that file to the pipe; a reply the pipe holds only part of is
 * EINVAL and stays in the pipe; a request the pipe has no room for is EIO,
 * at the daemon and for the client. */
static void check_splice(void)
{
    static unsigned char buf[S_SIZE];
    struct fuse_out out;
    char left[2 * sizeof(out)];
    uint32_t i, requests, writes;
    int fd, pp[2];

    fd = open(PLACE "/s", O_RDWR | O_DIRECT);
    require(fd >= 0, "open s directly");
    for (i = 0; i < S_SIZE; i++) {
        buf[i] = pattern(i);
    }
    writes = sh->ops[FUSE_WRITE];
    require(pwrite(fd, buf, S_SIZE, 0) == S_SIZE, "write s by splice");
    require(sh->ops[FUSE_WRITE] == writes + (S_SIZE + MAX_WRITE - 1) / MAX_WRITE,
            "WRITEs of MAX_WRITE");
    memset(buf, 0, sizeof(buf));
    require(pread(s_fd, buf, S_SIZE, 0) == S_SIZE, "read the daemon's file");
    for (i = 0; i < S_SIZE && buf[i] == pattern(i); i++) {
    }
    require(i == S_SIZE, "a spliced WRITE's bytes reach the daemon's file");
    memset(buf, 0, sizeof(buf));
    require(pread(fd, buf, S_SIZE, 0) == S_SIZE, "read s by splice");
    for (i = 0; i < S_SIZE && buf[i] == pattern(i); i++) {
    }
    require(i == S_SIZE, "a spliced READ's bytes reach the client");
    settle();
    requests = 0;
    for (i = 0; i < 64; i++) {
        requests += sh->ops[i];
    }
    require(sh->spliced_in == requests && sh->spliced_out + 1 >= requests,
            "every request and answer goes by splice");
    sh->small_pipe = 1;
    settle();
    require(pwrite(fd, buf, 65536, 0) == -1 && errno == EIO, "a WRITE too big for the pipe is EIO");
    settle();
    require(sh->splice_eio == 1 && sh->small_pipe == 0, "the daemon's splice is EIO");
    require(pipe(pp) == 0, "a pipe");
    memset(&out, 0, sizeof(out));
    out.len = 2 * sizeof(out);
    require(write(pp[1], &out, sizeof(out)) == sizeof(out), "put half a reply in a pipe");
    require(splice(pp[0], NULL, dev, NULL, 2 * sizeof(out), 0) == -1 && errno == EINVAL,
            "a reply the pipe holds part of is EINVAL");
    close(pp[1]);
    require(read(pp[0], left, sizeof(left)) == sizeof(out) && !memcmp(left, &out, sizeof(out)) &&
                read(pp[0], left, sizeof(left)) == 0,
            "the part stays in the pipe, whole");
    close(pp[0]);
    close(fd);
    dprintf(1, "fuse io: requests and replies by splice passed\n");
}

/** Register the file `path` opened with `flags`, or the descriptor `fd`
 * when `path` is NULL, with `map_flags`: the ioctl's answer. */
static int backing_open(const char *path, int flags, int fd, uint32_t map_flags)
{
    struct backing_map map;
    int rc;

    if (path) {
        fd = open(path, flags);
        require(fd >= 0, "open a backing file");
    }
    memset(&map, 0, sizeof(map));
    map.fd = fd;
    map.flags = map_flags;
    rc = ioctl(dev, BACKING_OPEN, &map);
    if (path) {
        close(fd);
    }
    return rc;
}

/** Registration: what BACKING_OPEN and BACKING_CLOSE refuse, and from whom. */
static void check_registration(void)
{
    int pp[2], fd, status;
    pid_t child;
    uint32_t id = 0;

    require((sh->init_flags2 & FUSE_PASSTHROUGH2) != 0, "INIT offers FUSE_PASSTHROUGH");
    require(backing_open(BACKING "/p", O_RDONLY, -1, 1) == -1 && errno == EINVAL,
            "BACKING_OPEN with flags is EINVAL");
    require(backing_open(BACKING, O_RDONLY, -1, 0) == -1 && errno == EISDIR,
            "BACKING_OPEN of a directory is EISDIR");
    require(pipe(pp) == 0, "a pipe");
    require(backing_open(NULL, 0, pp[0], 0) == -1 && errno == EINVAL,
            "BACKING_OPEN of a pipe is EINVAL");
    close(pp[0]);
    close(pp[1]);
    require(backing_open(NULL, 0, 999, 0) == -1 && errno == EBADF,
            "BACKING_OPEN of no descriptor is EBADF");
    require(backing_open(PLACE "/s", O_RDONLY, -1, 0) == -1 && errno == ELOOP,
            "BACKING_OPEN of a file as deep as the mount is ELOOP");
    child = fork();
    require(child >= 0, "fork a user");
    if (!child) {
        require(setresgid(1000, 1000, 1000) == 0 && setresuid(1000, 1000, 1000) == 0,
                "become user 1000");
        fd = open(BACKING "/p", O_RDONLY);
        _exit(fd >= 0 && backing_open(NULL, 0, fd, 0) == -1 && errno == EPERM &&
                      ioctl(dev, BACKING_CLOSE, &id) == -1 && errno == EPERM
                  ? 0
                  : 1);
    }
    require(waitpid(child, &status, 0) == child && status == 0,
            "an unprivileged BACKING_OPEN and BACKING_CLOSE are EPERM");
    require(ioctl(dev, BACKING_CLOSE, &id) == -1 && errno == EINVAL,
            "BACKING_CLOSE of 0 is EINVAL");
    id = 77;
    require(ioctl(dev, BACKING_CLOSE, &id) == -1 && errno == ENOENT,
            "BACKING_CLOSE of an unknown id is ENOENT");
    dprintf(1, "fuse io: what registration refuses passed\n");
}

/** An append to "p" through passthrough, whose backing file another has made
 * longer while the kernel still takes the daemon's word for the size: it goes
 * after the other's bytes, by write(2) and by a vector, as an append to the
 * file itself, and the offset and the size follow. */
static void check_append(int fd)
{
    struct iovec parts[2] = {{(void *)(uintptr_t)"two", 3}, {(void *)(uintptr_t)"three", 5}};
    char got[32];
    struct stat st;
    int add = open(PLACE "/p", O_WRONLY | O_APPEND);
    off_t end;

    sh->attrs_stand = 1;
    require(add >= 0 && fstat(fd, &st) == 0, "open p to append, with its size known");
    sh->attrs_stand = 0;
    end = st.st_size;
    require(pwrite(p_fd, "other", 5, end) == 5, "the backing file grows by itself");
    require(write(add, "one", 3) == 3 && pread(p_fd, got, sizeof(got), end) == 8 &&
                !memcmp(got, "otherone", 8),
            "an append goes after what another wrote to the backing file");
    require(lseek(add, 0, SEEK_CUR) == end + 8 && fstat(fd, &st) == 0 && st.st_size == end + 8,
            "and the offset and the size follow it");
    require(writev(add, parts, 2) == 8 && pread(p_fd, got, sizeof(got), end) == 16 &&
                !memcmp(got, "otheronetwothree", 16),
            "a vector appends each part after the one before");
    require(close(add) == 0 && ftruncate(p_fd, end) == 0 && fstat(fd, &st) == 0 &&
                st.st_size == end,
            "cut the backing file back");
}

/** A watch on the backing file of "p" hears of a write and a read of `fd`,
 * which passes through to it, as it does of its own. */
static void check_watch(int fd)
{
    struct inotify_event got[2];
    int watch = inotify_init1(IN_NONBLOCK);
    int wd = inotify_add_watch(watch, BACKING "/p", IN_MODIFY | IN_ACCESS);
    char byte;

    require(watch >= 0 && wd >= 0, "watch the backing file");
    require(pread(p_fd, &byte, 1, 0) == 1 && pwrite(p_fd, &byte, 1, 0) == 1 &&
                read(watch, got, sizeof(got)) == sizeof(got) && got[0].mask == IN_ACCESS &&
                got[1].mask == IN_MODIFY,
            "a read and a write of the file itself are events");
    require(pread(fd, &byte, 1, 0) == 1 && pwrite(fd, &byte, 1, 0) == 1 &&
                read(watch, got, sizeof(got)) == sizeof(got) && got[0].mask == IN_ACCESS &&
                got[0].wd == wd && got[1].mask == IN_MODIFY && got[1].wd == wd,
            "and so are those of a file that passes through to it");
    require(close(watch) == 0, "end the watch");
}

/** Passthrough: reads, writes, a shared mapping and a splice of "p" reach
 * its backing file with no READ or WRITE, and an append its end; an open that
 * the node's mode refuses is EIO; a closed registration leaves its open files
 * working. */
static void check_passthrough(void)
{
    static unsigned char buf[P_SIZE];
    uint32_t reads, writes, i, id2;
    int32_t id;
    unsigned char *map;
    struct stat st;
    int fd, cached, pp[2];

    id = backing_open(BACKING "/p", O_RDWR, -1, 0);
    require(id == 1, "BACKING_OPEN gives the first identity");
    sh->backing_id = id;
    sh->pass = 1;
    reads = sh->ops[FUSE_READ];
    writes = sh->ops[FUSE_WRITE];
    fd = open(PLACE "/p", O_RDWR);
    require(fd >= 0, "open p for passthrough");
    require(pread(fd, buf, P_SIZE, 0) == P_SIZE, "read p");
    for (i = 0; i < P_SIZE && buf[i] == pattern(i); i++) {
    }
    require(i == P_SIZE, "a passthrough read gives the backing file's bytes");
    require(pwrite(fd, "through", 7, P_SIZE + 100) == 7, "write p past its end");
    require(pread(p_fd, buf, 7, P_SIZE + 100) == 7 && !memcmp(buf, "through", 7),
            "a passthrough write reaches the backing file");
    require(fstat(fd, &st) == 0 && st.st_size == P_SIZE + 107, "the size follows the write");
    map = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    require(map != MAP_FAILED, "map p shared and writable");
    memcpy(map + 100, "mapped", 6);
    require(msync(map, 8192, MS_SYNC) == 0 && munmap(map, 8192) == 0, "sync the mapping");
    require(pread(p_fd, buf, 6, 100) == 6 && !memcmp(buf, "mapped", 6),
            "a store through the mapping reaches the backing file");
    require(pipe(pp) == 0, "a pipe");
    require(splice(fd, NULL, pp[1], NULL, 4096, 0) == 4096 && read(pp[0], buf, 4096) == 4096 &&
                buf[0] == pattern(0) && !memcmp(buf + 100, "mapped", 6),
            "a splice of p gives the backing file's bytes");
    close(pp[0]);
    close(pp[1]);
    check_append(fd);
    check_watch(fd);
    require(sh->ops[FUSE_READ] == reads && sh->ops[FUSE_WRITE] == writes,
            "passthrough sends no READ or WRITE");
    sh->pass = 0;
    require(open(PLACE "/p", O_RDONLY) == -1 && errno == EIO,
            "an open without passthrough of a node in passthrough is EIO");
    id2 = (uint32_t)backing_open(BACKING "/s", O_RDWR, -1, 0);
    require(id2 == 2, "BACKING_OPEN gives the next identity");
    sh->pass = 1;
    sh->backing_id = (int32_t)id2;
    require(open(PLACE "/p", O_RDONLY) == -1 && errno == EIO,
            "an open through another backing file is EIO");
    require(ioctl(dev, BACKING_CLOSE, &id) == 0, "BACKING_CLOSE");
    require(ioctl(dev, BACKING_CLOSE, &id) == -1 && errno == ENOENT,
            "a second BACKING_CLOSE is ENOENT");
    require(pread(fd, buf, 7, P_SIZE + 100) == 7 && !memcmp(buf, "through", 7),
            "an open file keeps its closed backing file");
    close(fd);
    sh->pass = 0;
    cached = open(PLACE "/p", O_RDONLY);
    require(cached >= 0 && pread(cached, buf, 7, P_SIZE + 100) == 7 && !memcmp(buf, "through", 7) &&
                sh->ops[FUSE_READ] > reads,
            "a closed node opens through the cache");
    sh->pass = 1;
    require(open(PLACE "/p", O_RDONLY) == -1 && errno == EIO,
            "a passthrough open of a node open through the cache is EIO");
    close(cached);
    sh->backing_id = 99;
    require(open(PLACE "/p", O_RDONLY) == -1 && errno == EIO,
            "an open through an unknown backing file is EIO");
    require(ioctl(dev, BACKING_CLOSE, &id2) == 0, "BACKING_CLOSE of the second");
    sh->pass = 0;
    settle();
}

/** Attach the file open as `fd` to a free loop device, and return the
 * device. */
static int loop_on(int fd)
{
    int control = open("/dev/loop-control", O_RDWR), loop, n;
    char path[32];

    n = control >= 0 ? ioctl(control, LOOP_CTL_GET_FREE) : -1;
    require(n >= 0, "a free loop device");
    close(control);
    snprintf(path, sizeof(path), "/dev/loop%d", n);
    loop = open(path, O_RDWR);
    require(loop >= 0 && ioctl(loop, LOOP_SET_FD, fd) == 0, "attach the backing file");
    return loop;
}

/** Passthrough to a file of a disk while a mapping holds its pages: a read
 * sees what the mapping stored, a write shows in the mapping and stays in the
 * file after the write-back of the pages it went into, and what was stored
 * behind the end reads as zeros once a write moves the end past it. A write is
 * EBUSY while a loop device stands on the file. */
static void check_mapped(void)
{
    static unsigned char buf[M_SIZE], zeros[16];
    unsigned char *map;
    int disk, fd, loop, i;
    int32_t id;

    require(mkdir(DISK, 0755) == 0 && mount("/dev/disk0", DISK, "ext2", 0, NULL) == 0,
            "mount the disk");
    disk = open(DISK "/m", O_RDWR | O_CREAT | O_TRUNC, 0644);
    require(disk >= 0 && write(disk, buf, M_SIZE) == M_SIZE, "make a backing file on the disk");
    id = backing_open(NULL, 0, disk, 0);
    require(id > 0, "BACKING_OPEN of a file of the disk");
    sh->backing_id = id;
    sh->pass = 1;
    fd = open(PLACE "/p", O_RDWR);
    require(fd >= 0, "open p for passthrough to the disk");
    map = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    require(map != MAP_FAILED, "map the file of the disk");
    memcpy(map + 10, "stored", 6);
    memcpy(map + 4096, "stored", 6);
    require(pread(fd, buf, 6, 10) == 6 && !memcmp(buf, "stored", 6),
            "a passthrough read sees a store of a mapping");
    for (i = 0; i < 6000; i++) {
        buf[i] = pattern((uint32_t)i) | 1u;
    }
    require(pwrite(fd, buf, 6000, 100) == 6000, "write over pages a mapping holds");
    require(!memcmp(map + 100, buf, 6000), "a passthrough write shows in a mapping");
    memcpy(map + M_SIZE + 8, "behind", 6);
    require(pwrite(fd, "end", 3, M_SIZE + 100) == 3, "write behind the end");
    require(!memcmp(map + M_SIZE, zeros, sizeof(zeros)) && !memcmp(map + M_SIZE + 100, "end", 3),
            "bytes stored behind the end are zeros once the file is longer");
    require(msync(map, 3 * 4096, MS_SYNC) == 0 && munmap(map, 3 * 4096) == 0,
            "write the pages back");
    memset(buf + 6000, 0, sizeof(buf) - 6000);
    require(pread(disk, buf + 6000, 1000, 100) == 1000 && !memcmp(buf, buf + 6000, 1000) &&
                pread(disk, buf + 6000, 6, 10) == 6 && !memcmp(buf + 6000, "stored", 6),
            "a passthrough write stays in the file after the write-back of its pages");
    require(ftruncate(disk, 3 * 4096) == 0, "make the file whole sectors");
    loop = loop_on(disk);
    require(pwrite(fd, "under", 5, 0) == -1 && errno == EBUSY,
            "a passthrough write under a loop device is EBUSY");
    require(ioctl(loop, LOOP_CLR_FD, 0) == 0 && close(loop) == 0, "detach the backing file");
    require(pwrite(fd, "after", 5, 0) == 5, "write once the loop device is gone");
    require(ioctl(dev, BACKING_CLOSE, &id) == 0, "BACKING_CLOSE of the disk's file");
    close(fd);
    sh->pass = 0;
    settle();
    close(disk);
    require(umount(DISK) == 0, "unmount the disk");
    dprintf(1, "fuse io: passthrough to a mapped file of a disk passed\n");
}

/** An open of "p" to write is a writer of its backing file and of that file's
 * mount, also when the daemon registered the file by a descriptor to read, and
 * so is a mapping left of it: the mount cannot be made read-only and the file
 * does not run. On the mount once it is read-only, "p" opens to read alone. */
static void check_writer(void)
{
    static const char content[4096] = "no program";
    void *map;
    int32_t id;
    int fd;

    require(mkdir(WRITTEN, 0755) == 0 && mount("tmpfs", WRITTEN, "tmpfs", 0, NULL) == 0,
            "mount a tmpfs of one backing file");
    fd = open(WRITTEN "/f", O_WRONLY | O_CREAT, 0755);
    require(fd >= 0 && write(fd, content, sizeof(content)) == sizeof(content) && close(fd) == 0,
            "make the backing file");
    id = backing_open(WRITTEN "/f", O_RDONLY, -1, 0);
    require(id > 0, "BACKING_OPEN of a descriptor to read");
    sh->backing_id = id;
    sh->pass = 1;
    fd = open(PLACE "/p", O_RDWR);
    require(fd >= 0 && pwrite(fd, "w", 1, 0) == 1, "open p to write, and write");
    require(execl(WRITTEN "/f", "f", (char *)NULL) == -1 && errno == ETXTBSY,
            "a backing file open to write through passthrough is ETXTBSY to run");
    require(mount(NULL, WRITTEN, NULL, MS_REMOUNT | MS_RDONLY, NULL) == -1 && errno == EBUSY,
            "and keeps its mount writable");
    map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    require(map != MAP_FAILED && close(fd) == 0, "map p and close it");
    settle();
    require(mount(NULL, WRITTEN, NULL, MS_REMOUNT | MS_RDONLY, NULL) == -1 && errno == EBUSY,
            "as does a mapping left of it");
    require(munmap(map, 4096) == 0 && mount(NULL, WRITTEN, NULL, MS_REMOUNT | MS_RDONLY, NULL) == 0,
            "the mount is made read-only once the mapping is gone");
    require(open(PLACE "/p", O_RDWR) == -1 && errno == EIO,
            "an open to write of a backing file on a read-only mount is EIO");
    fd = open(PLACE "/p", O_RDONLY);
    require(fd >= 0 && close(fd) == 0, "and one to read opens");
    sh->pass = 0;
    settle();
    require(ioctl(dev, BACKING_CLOSE, &id) == 0 && umount(WRITTEN) == 0,
            "unmount the backing file's mount");
    dprintf(1, "fuse io: passthrough to a backing file passed\n");
}

/** Write and append `text` through "p" of STACKED, whose device is `top` and
 * which passes through to "p" of PLACE and that to the file at `path`, and find
 * the bytes in the file. The file is written by its own name first, so that a
 * kernel that checks the order of its locks has met those of its file system by
 * themselves. */
static void through_two(int top, const char *path, const char *text)
{
    struct backing_map map;
    size_t len = strlen(text);
    char got[64];
    int file = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644), below, fd;
    int32_t id;

    require(file >= 0 && write(file, "first", 5) == 5, "write the file below both mounts");
    id = backing_open(NULL, 0, file, 0);
    require(id > 0, "register it with the first mount");
    sh->backing_id = id;
    sh->pass = 1;
    below = open(PLACE "/p", O_RDWR);
    memset(&map, 0, sizeof(map));
    map.fd = below;
    sh->stacked_id = below >= 0 ? ioctl(top, BACKING_OPEN, &map) : -1;
    require(sh->stacked_id > 0, "register the first mount's file with the second");
    fd = open(STACKED "/p", O_RDWR);
    require(fd >= 0 && pwrite(fd, text, len, 0) == (ssize_t)len && fsync(fd) == 0,
            "write through both mounts");
    require(fcntl(fd, F_SETFL, O_APPEND) == 0 && write(fd, text, len) == (ssize_t)len,
            "append through both mounts");
    require(pread(file, got, sizeof(got), 0) == (ssize_t)(2 * len) && !memcmp(got, text, len) &&
                !memcmp(got + len, text, len) &&
                pread(fd, got, sizeof(got), 0) == (ssize_t)(2 * len),
            "the bytes are in the file below, and read back");
    require(ioctl(top, BACKING_CLOSE, &sh->stacked_id) == 0 && close(fd) == 0 &&
                close(below) == 0 && ioctl(dev, BACKING_CLOSE, &id) == 0 && close(file) == 0,
            "close the file at each mount");
    sh->pass = 0;
    settle();
}

/** A mount whose file passes through to a file of another FUSE mount, which
 * passes through in its turn, to a tmpfs, whose files have a lock each, and to
 * the RAM root, whose mount has one. */
static void check_stacked(void)
{
    struct statfs st;
    pid_t daemon;
    int top, status;

    sh->splice = 0;
    settle();
    top = mount_fuse(STACKED);
    daemon = fork();
    require(daemon >= 0, "fork the daemon of the upper mount");
    if (!daemon) {
        stacked = 1;
        dev = top;
        serve();
    }
    require(statfs(STACKED, &st) == 0, "statfs the upper mount");
    through_two(top, BACKING "/t", "tmpfs file");
    through_two(top, "/t.file", "root's file");
    require(umount(STACKED) == 0, "unmount the upper mount");
    close(top);
    require(waitpid(daemon, &status, 0) == daemon && status == 0, "reap its daemon");
    dprintf(1, "fuse io: passthrough to a file that passes through passed\n");
}

/** Answer the request of the second daemon, which takes passthrough at a
 * depth past Linux's limit: INIT, the root's attributes and STATFS. */
static void depth_answer(int fd, const struct fuse_in *in)
{
    union {
        struct init_out init;
        struct fuse_attr_out attr;
        struct fuse_statfs_out statfs;
    } out;
    struct fuse_out head;
    struct iovec iov[2];

    memset(&out, 0, sizeof(out));
    head.error = 0;
    head.unique = in->unique;
    iov[0].iov_base = &head;
    iov[0].iov_len = sizeof(head);
    iov[1].iov_base = &out;
    if (in->opcode == FUSE_INIT) {
        out.init.major = FUSE_MAJOR;
        out.init.minor = 40;
        out.init.flags = FUSE_INIT_EXT;
        out.init.flags2 = FUSE_PASSTHROUGH2;
        out.init.max_stack_depth = 3;
        out.init.max_write = 4096;
        iov[1].iov_len = sizeof(out.init);
    } else if (in->opcode == FUSE_GETATTR) {
        out.attr.attr.ino = FUSE_ROOT;
        out.attr.attr.mode = 0040755;
        out.attr.attr.nlink = 2;
        iov[1].iov_len = sizeof(out.attr);
    } else if (in->opcode == FUSE_STATFS) {
        out.statfs.bsize = 4096;
        iov[1].iov_len = sizeof(out.statfs);
    } else if (in->opcode == FUSE_FORGET || in->opcode == FUSE_BATCH_FORGET) {
        return;
    } else {
        head.error = -ENOSYS;
        iov[1].iov_len = 0;
    }
    head.len = sizeof(head) + (uint32_t)iov[1].iov_len;
    require(writev(fd, iov, 2) == (ssize_t)head.len, "answer the second daemon's request");
}

/** A daemon that asks passthrough at a depth past Linux's limit has none:
 * BACKING_OPEN on its connection is EPERM. */
static void check_depth(void)
{
    struct backing_map map;
    struct statfs st;
    pid_t daemon;
    int fd = mount_fuse("/q"), file, status;

    daemon = fork();
    require(daemon >= 0, "fork the second daemon");
    if (!daemon) {
        for (;;) {
            ssize_t n = read(fd, request.wire, sizeof(request));

            if (n < 0 && errno == ENODEV) {
                _exit(0);
            }
            require(n >= (ssize_t)sizeof(request.in), "read the second daemon's request");
            depth_answer(fd, &request.in);
        }
    }
    require(statfs("/q", &st) == 0, "statfs the second mount");
    file = open(BACKING "/p", O_RDONLY);
    memset(&map, 0, sizeof(map));
    map.fd = file;
    require(file >= 0 && ioctl(fd, BACKING_OPEN, &map) == -1 && errno == EPERM,
            "a depth past the limit leaves passthrough off");
    close(file);
    require(umount("/q") == 0, "unmount the second mount");
    close(fd);
    require(waitpid(daemon, &status, 0) == daemon && status == 0, "reap the second daemon");
    dprintf(1, "fuse io: a depth past the limit passed\n");
}

/** Mount, serve from a child, check each part, and power off. */
int main(void)
{
    static unsigned char content[P_SIZE];
    pid_t daemon;
    int status;
    uint32_t i;

    sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    require(sh != MAP_FAILED, "shared memory");
    require((mkdir("/proc", 0555) == 0 || errno == EEXIST) &&
                mount("proc", "/proc", "proc", 0, NULL) == 0,
            "mount proc");
    require(mkdir(BACKING, 0755) == 0 && mount("tmpfs", BACKING, "tmpfs", 0, NULL) == 0,
            "mount the backing tmpfs");
    s_fd = open(BACKING "/s", O_RDWR | O_CREAT, 0644);
    p_fd = open(BACKING "/p", O_RDWR | O_CREAT, 0644);
    require(s_fd >= 0 && p_fd >= 0, "make the daemon's files");
    for (i = 0; i < P_SIZE; i++) {
        content[i] = pattern(i);
    }
    require(write(p_fd, content, P_SIZE) == P_SIZE, "fill the backing file");
    require(pipe(rp) == 0 && pipe(wp) == 0 &&
                fcntl(rp[0], F_SETPIPE_SZ, 2 * WIRE_MAX) >= (int)(2 * WIRE_MAX) &&
                fcntl(wp[0], F_SETPIPE_SZ, 2 * WIRE_MAX) >= (int)(2 * WIRE_MAX),
            "the daemon's pipes");
    sh->splice = 1;
    dev = mount_fuse(PLACE);
    daemon = fork();
    require(daemon >= 0, "fork the daemon");
    if (!daemon) {
        serve();
    }
    settle();
    check_splice();
    check_registration();
    check_passthrough();
    check_writer();
    check_mapped();
    check_stacked();
    check_depth();
    require(umount(PLACE) == 0, "unmount");
    require(waitpid(daemon, &status, 0) == daemon && status == 0, "reap the daemon");
    check_writeback();
    dprintf(1, "FUSE IO OK\n");
    reboot(RB_POWER_OFF);
    require(0, "power off");
    return 1;
}
