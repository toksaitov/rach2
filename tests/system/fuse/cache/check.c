/*
 * Check what a FUSE mount keeps between requests, in a disposable RAM boot:
 * names, absent names, attributes, pages and link targets, the daemon's
 * notifications that drop or fill them, READDIRPLUS's lookup references
 * matched by forgets, asynchronous reads, transfers past 128 KiB, lookups at
 * once in one directory, the cut of O_TRUNC that OPEN carries, `..`, which
 * asks the daemon nothing, RELEASE, which nothing waits for, and a node
 * number the daemon gives again while its file is open; attrs.c checks the
 * attributes. The daemon is a child that counts what reaches it in memory it
 * shares with init, which checks the counts.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include "cache.h"

volatile struct shared *sh;
int dev = -1;

/* A request, up to a WRITE of MAX_PAGES pages. */
static union {
    struct fuse_in in;
    unsigned char wire[MAX_PAGES * 4096u + 4096u];
} request;

/* The records of a directory read and the bytes of a READ's answer. */
static unsigned char answer_buf[MAX_PAGES * 4096u];

/** End a failing check, and power off if this is init. */
void require(int ok, const char *name)
{
    if (!ok) {
        dprintf(2, "FUSE CACHE FAIL: %s: %s\n", name, strerror(errno));
        if (getpid() == 1) {
            reboot(RB_POWER_OFF);
        }
        _exit(1);
    }
}

/** Answer `in` with `error`, or with the `len` bytes of `body`, by writev. */
void answer(const struct fuse_in *in, int error, const void *body, uint32_t len)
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
    require(writev(dev, iov, 2) == (ssize_t)out.len, "answer a request");
}

/** The byte of "f" at `at` as the daemon first serves it. */
static unsigned char pattern(uint32_t at)
{
    return (unsigned char)(at * 7u + at / 4096u);
}

/** Fill `a` with the attributes of node `id`. */
static void attrs(uint64_t id, struct fuse_attr *a)
{
    memset(a, 0, sizeof(*a));
    a->ino = id;
    a->nlink = 1;
    a->blksize = 4096;
    if (attrs_of(id, a)) {
        return;
    }
    if (id == FUSE_ROOT || id == NODE_D) {
        a->mode = 0040755;
        a->nlink = 2;
    } else if (id == NODE_F) {
        a->mode = 0100644;
        a->size = sh->cut ? 0 : FILE_SIZE;
        a->mtime = sh->mtime;
    } else if (id == NODE_L) {
        a->mode = 0120777;
        a->size = 1;
    } else if (id == NODE_R) {
        a->mode = sh->reused < 3 ? 0100644 : 0040755;
        a->size = 4;
    } else {
        a->mode = 0100644;
        a->size = id == NODE_G ? 4 : 0;
        a->ctime = id == NODE_G ? sh->changes : 0;
    }
}

/** The validity, in seconds, of node `id`'s name and attributes. */
static uint64_t valid(uint64_t id)
{
    return id == NODE_G || id == NODE_S || id == NODE_U || id == NODE_R ? 0 : LONG_VALID;
}

/** Fill `e` with the entry of node `id`, or of an absent name for 0. */
void entry(uint64_t id, struct fuse_entry_out *e)
{
    memset(e, 0, sizeof(*e));
    e->entry_valid = LONG_VALID;
    if (id) {
        e->nodeid = id;
        e->generation = id == NODE_R ? sh->reused : 1;
        e->entry_valid = valid(id);
        e->attr_valid = valid(id);
        attrs(id, &e->attr);
    }
}

/** The node of `name` in `parent`: 0 for a name that is absent and kept
 * so, ~0 for one that is answered ENOENT. */
static uint64_t named(uint64_t parent, const char *name)
{
    unsigned int i;

    if (parent == FUSE_ROOT) {
        if (!strcmp(name, "f")) {
            return NODE_F;
        }
        if (!strcmp(name, "g")) {
            return NODE_G;
        }
        if (!strcmp(name, "d")) {
            return NODE_D;
        }
        if (!strcmp(name, "l")) {
            return NODE_L;
        }
        if (!strcmp(name, "reused")) {
            return NODE_R;
        }
        if (attrs_named(name)) {
            return attrs_named(name);
        }
        return strcmp(name, "none") ? ~0ull : 0;
    }
    if (parent == NODE_D && name[0] == 'e' && sscanf(name + 1, "%3u", &i) == 1 && i < ENTRIES &&
        strlen(name) == 4) {
        return NODE_E + i;
    }
    return ~0ull;
}

/** INIT: minor 37 with every flag of the case taken, and MAX_PAGES. */
static void do_init(const struct fuse_in *in)
{
    struct fuse_init_in init;
    struct fuse_init_reply out;

    memset(&init, 0, sizeof(init));
    memcpy(&init, in + 1,
           in->len - sizeof(*in) < sizeof(init) ? in->len - sizeof(*in) : sizeof(init));
    sh->init_flags = init.flags;
    sh->init_readahead = init.max_readahead;
    memset(&out, 0, sizeof(out));
    out.major = FUSE_MAJOR;
    out.minor = 37;
    out.max_readahead = init.max_readahead;
    out.flags = init.flags & (OFFERED | FUSE_BIG_WRITES);
    out.max_write = 1024u * 1024u;
    out.max_pages = MAX_PAGES;
    out.time_gran = 1;
    answer(in, 0, &out, sizeof(out));
}

/** Count one more reference to node `id` given to the kernel. */
static void counted(uint64_t id)
{
    if (id > FUSE_ROOT && id < NODES) {
        sh->lookups[id]++;
    }
}

/* The slow LOOKUP the daemon holds while it waits for the other. */
static struct fuse_in held;

/** LOOKUP: the entry, an absent name kept, or ENOENT. The first of the
 * names "slow1" and "slow2" of "d" is held until the other arrives; a walk
 * that a change raced asks again, and is answered at once. */
static void do_lookup(const struct fuse_in *in)
{
    const char *name = (const char *)(in + 1);
    struct fuse_entry_out out;
    uint64_t id;

    if (in->nodeid == NODE_D && !strncmp(name, "slow", 4)) {
        if (!held.unique && !sh->parallel) {
            held = *in;
            return;
        }
        if (held.unique) {
            sh->parallel = 1;
            answer(&held, -ENOENT, NULL, 0);
            held.unique = 0;
        }
        answer(in, -ENOENT, NULL, 0);
        return;
    }
    id = named(in->nodeid, name);
    if (id == ~0ull) {
        answer(in, -ENOENT, NULL, 0);
        return;
    }
    entry(id, &out);
    counted(id);
    answer(in, 0, &out, sizeof(out));
}

/* The READ of "f" at 0 the daemon holds, and its arguments. */
static struct fuse_in held_read;
static struct fuse_io_in held_io;

/** Answer the READ `in`, with the arguments `io_in`: the bytes of "f", or
 * of "g", "acl" or the file that is "reused" by now. */
static void read_answer(const struct fuse_in *in, const struct fuse_io_in *io_in)
{
    struct fuse_io_in io = *io_in;
    uint32_t len = 0;

    if (io.size > sh->read_max) {
        sh->read_max = io.size;
    }
    require(io.size <= sizeof(answer_buf), "READ within MAX_PAGES");
    if (in->nodeid == NODE_F && sh->read_fail && !io.offset) {
        answer(in, -EIO, NULL, 0);
        return;
    }
    if (in->nodeid == NODE_F && !sh->cut && io.offset < FILE_SIZE) {
        len = FILE_SIZE - (uint32_t)io.offset < io.size ? FILE_SIZE - (uint32_t)io.offset : io.size;
        memcpy(answer_buf, (const void *)(sh->content + io.offset), len);
    } else if ((in->nodeid == NODE_G || in->nodeid == NODE_A || in->nodeid == NODE_R) &&
               io.offset < 4) {
        const char *text = in->nodeid == NODE_G   ? "gee\n"
                           : in->nodeid == NODE_A ? "acl\n"
                           : sh->reused == 1      ? "one\n"
                                                  : "two\n";

        len = 4 - (uint32_t)io.offset < io.size ? 4 - (uint32_t)io.offset : io.size;
        memcpy(answer_buf, text + io.offset, len);
    }
    answer(in, 0, answer_buf, len);
}

/** READ. When asked, the READ of "f" at 0 is held until the READ that
 * follows it in the same transfer comes, as only READs sent at once can,
 * and both are answered then. */
static void do_read(const struct fuse_in *in)
{
    struct fuse_io_in io;

    memcpy(&io, in + 1, sizeof(io));
    if (sh->hold_read && in->nodeid == NODE_F && !held_read.unique) {
        require(io.offset == 0, "the held READ is the transfer's first");
        held_read = *in;
        held_io = io;
        return;
    }
    if (held_read.unique) {
        require(in->opcode == FUSE_READ && in->nodeid == NODE_F &&
                    io.offset == held_io.offset + held_io.size,
                "the next request is the transfer's next READ");
        sh->read_parallel++;
        sh->hold_read = 0;
        read_answer(&held_read, &held_io);
        held_read.unique = 0;
    }
    read_answer(in, &io);
}

/** WRITE: into "f"'s bytes, or of "new", which keeps none. */
static void do_write(const struct fuse_in *in)
{
    struct fuse_io_in io;
    uint32_t out[2] = {0, 0};

    memcpy(&io, in + 1, sizeof(io));
    sh->write_flags = io.flags;
    sh->write_handle = (uint32_t)io.fh;
    if (in->nodeid == NODE_N) {
        out[0] = io.size;
        answer(in, 0, out, sizeof(out));
        return;
    }
    require(in->nodeid == NODE_F && io.offset + io.size <= FILE_SIZE &&
                in->len == sizeof(*in) + sizeof(io) + io.size,
            "WRITE within the file");
    if (io.size > sh->write_max) {
        sh->write_max = io.size;
    }
    if (sh->writes < 8) {
        sh->write_at[sh->writes] = (uint32_t)io.offset;
        sh->write_len[sh->writes] = io.size;
    }
    sh->writes++;
    memcpy((void *)(sh->content + io.offset), (const char *)(in + 1) + sizeof(io), io.size);
    out[0] = io.size;
    answer(in, 0, out, sizeof(out));
}

/** Add one record named `name` of node `id` at `*at` of `answer_buf`, with
 * READDIRPLUS's entry when `plus`: 0 when it does not fit in `size`. */
static int dir_add(uint32_t *at, uint32_t size, int plus, const char *name, uint64_t id,
                   uint64_t next)
{
    uint32_t head = plus ? sizeof(struct fuse_entry_out) : 0;
    uint32_t len = (head + sizeof(struct fuse_dirent) + strlen(name) + 7u) & ~7u;
    struct fuse_dirent de;
    struct fuse_entry_out e;

    if (*at + len > size) {
        return 0;
    }
    memset(answer_buf + *at, 0, len);
    if (plus) {
        if (name[0] == '.') {
            memset(&e, 0, sizeof(e));
        } else {
            entry(id, &e);
            counted(id);
        }
        memcpy(answer_buf + *at, &e, sizeof(e));
    }
    de.ino = id;
    de.off = next;
    de.namelen = (uint32_t)strlen(name);
    de.type = name[0] == '.' ? 4 : 8;
    memcpy(answer_buf + *at + head, &de, sizeof(de));
    memcpy(answer_buf + *at + head + sizeof(de), name, de.namelen);
    *at += len;
    return 1;
}

/** READDIR and READDIRPLUS of "d": ".", ".." and the files, the offset of
 * each the index of the next. */
static void do_readdir(const struct fuse_in *in, int plus)
{
    struct fuse_io_in io;
    uint32_t at = 0;
    uint64_t i;
    char name[8];

    memcpy(&io, in + 1, sizeof(io));
    require(in->nodeid == NODE_D && io.size <= sizeof(answer_buf), "read of the directory");
    for (i = io.offset; i < ENTRIES + 2; i++) {
        if (i < 2) {
            snprintf(name, sizeof(name), "%s", i ? ".." : ".");
        } else {
            snprintf(name, sizeof(name), "e%03u", (unsigned int)(i - 2));
        }
        if (!dir_add(&at, io.size, plus, name, i < 2 ? (i ? FUSE_ROOT : NODE_D) : NODE_E + i - 2,
                     i + 1)) {
            break;
        }
    }
    answer(in, 0, answer_buf, at);
}

/** NOTIFY_REPLY of RETRIEVE: the bytes init stored, at the place asked. */
static void do_notify_reply(const struct fuse_in *in)
{
    const uint64_t *body = (const uint64_t *)(in + 1);
    const unsigned char *data = (const unsigned char *)(in + 1) + 40;
    uint32_t size, i;

    memcpy(&size, (const char *)(in + 1) + 16, sizeof(size));
    if (in->unique != RETRIEVE || in->nodeid != NODE_F || body[1] != 4096 ||
        in->len != sizeof(*in) + 40 + size) {
        sh->retrieved = ~0u;
        return;
    }
    for (i = 0; i < size && data[i] == 'S'; i++) {
    }
    sh->retrieved = i == size ? size : ~0u;
}

/** FORGET and BATCH_FORGET: count the references given back. */
static void do_forget(const struct fuse_in *in)
{
    const uint64_t *body = (const uint64_t *)(in + 1);
    uint32_t count, i;

    if (in->opcode == FUSE_FORGET) {
        if (in->nodeid < NODES) {
            sh->forgets[in->nodeid] += body[0];
        }
        return;
    }
    memcpy(&count, body, sizeof(count));
    for (i = 0; i < count; i++) {
        if (body[1 + 2 * i] < NODES) {
            sh->forgets[body[1 + 2 * i]] += body[2 + 2 * i];
        }
    }
}

/* The RELEASE the daemon holds until its next request, when asked to. */
static struct fuse_in held_release;

/** Answer the RELEASE or RELEASEDIR `in`, which the kernel sends in the
 * background: one that the unmount ended first is refused with ENOENT, as
 * libfuse expects of a request the kernel no longer has. */
static void answer_release(const struct fuse_in *in)
{
    struct fuse_out out;

    out.len = sizeof(out);
    out.error = 0;
    out.unique = in->unique;
    require(write(dev, &out, sizeof(out)) == (ssize_t)sizeof(out) || errno == ENOENT,
            "answer a RELEASE");
}

/** Serve the mount until its connection ends. */
static void serve(void)
{
    for (;;) {
        const struct fuse_in *in = &request.in;
        ssize_t bytes = read(dev, request.wire, sizeof(request));

        if (bytes < 0 && errno == ENODEV) {
            _exit(0);
        }
        require(bytes >= (ssize_t)sizeof(*in) && in->len == (size_t)bytes, "read a request");
        if (in->opcode < 64) {
            sh->ops[in->opcode]++;
        }
        if (held_release.unique) {
            answer(&held_release, 0, NULL, 0);
            held_release.unique = 0;
            sh->release_late = 1;
        }
        if (in->opcode == FUSE_RELEASE && sh->hold_release) {
            held_release = *in;
            sh->hold_release = 0;
            continue;
        }
        if (attrs_hold(in)) {
            continue;
        }
        switch (in->opcode) {
        case FUSE_INIT:
            do_init(in);
            break;
        case FUSE_LOOKUP:
            do_lookup(in);
            break;
        case FUSE_GETATTR: {
            struct fuse_attr_out out;

            memset(&out, 0, sizeof(out));
            out.valid = valid(in->nodeid);
            attrs(in->nodeid, &out.attr);
            answer(in, 0, &out, sizeof(out));
            break;
        }
        case FUSE_OPEN:
        case FUSE_OPENDIR: {
            struct fuse_open_out out;

            memset(&out, 0, sizeof(out));
            out.fh = in->nodeid;
            if (in->opcode == FUSE_OPEN && in->nodeid == NODE_F &&
                (*(const uint32_t *)(in + 1) & O_TRUNC)) {
                sh->cut++;
            }
            out.flags = in->opcode == FUSE_OPEN && sh->keep_cache ? FUSE_OPEN_KEEP_CACHE : 0;
            answer(in, 0, &out, sizeof(out));
            break;
        }
        case FUSE_READ:
            do_read(in);
            break;
        case FUSE_WRITE:
            do_write(in);
            break;
        case FUSE_READLINK:
            answer(in, 0, "f", 1);
            break;
        case FUSE_READDIR:
        case FUSE_READDIRPLUS:
            do_readdir(in, in->opcode == FUSE_READDIRPLUS);
            break;
        case FUSE_STATFS: {
            struct fuse_statfs_out out;

            memset(&out, 0, sizeof(out));
            out.bsize = 4096;
            out.namelen = 255;
            answer(in, 0, &out, sizeof(out));
            break;
        }
        case FUSE_NOTIFY_REPLY:
            do_notify_reply(in);
            break;
        case FUSE_FORGET:
        case FUSE_BATCH_FORGET:
            do_forget(in);
            break;
        case FUSE_RELEASE:
        case FUSE_RELEASEDIR:
            answer_release(in);
            break;
        default:
            if (!attrs_serve(in)) {
                answer(in, 0, NULL, 0);
            }
            break;
        }
    }
}

/** Send the notification `code` with the `len` bytes of `body`, and check
 * that the kernel answers `expect`, 0 or an errno. */
static void notify(int code, const void *body, uint32_t len, int expect, const char *name)
{
    struct fuse_out out;
    struct iovec iov[2];
    ssize_t rc;

    out.len = sizeof(out) + len;
    out.error = code;
    out.unique = 0;
    iov[0].iov_base = &out;
    iov[0].iov_len = sizeof(out);
    iov[1].iov_base = (void *)(uintptr_t)body;
    iov[1].iov_len = len;
    rc = writev(dev, iov, 2);
    require(expect ? rc == -1 && errno == expect : rc == (ssize_t)out.len, name);
}

/** INVAL_INODE of `id` from `off` for `len` bytes. */
static void inval_inode(uint64_t id, int64_t off, int64_t len, int expect)
{
    struct {
        uint64_t ino;
        int64_t off, len;
    } body;

    body.ino = id;
    body.off = off;
    body.len = len;
    notify(NOTIFY_INVAL_INODE, &body, sizeof(body), expect, "INVAL_INODE");
}

/** INVAL_ENTRY of `name` in `parent`, or DELETE of node `child` there. */
static void inval_entry(uint64_t parent, uint64_t child, const char *name)
{
    struct {
        uint64_t parent, child;
        uint32_t namelen, padding;
        char name[16];
    } del;
    struct {
        uint64_t parent;
        uint32_t namelen, flags;
        char name[16];
    } inval;
    uint32_t len = (uint32_t)strlen(name);

    if (child) {
        memset(&del, 0, sizeof(del));
        del.parent = parent;
        del.child = child;
        del.namelen = len;
        memcpy(del.name, name, len);
        notify(NOTIFY_DELETE, &del, 24 + len + 1, 0, "DELETE");
        return;
    }
    memset(&inval, 0, sizeof(inval));
    inval.parent = parent;
    inval.namelen = len;
    memcpy(inval.name, name, len);
    notify(NOTIFY_INVAL_ENTRY, &inval, 16 + len + 1, 0, "INVAL_ENTRY");
}

/** Wait until the daemon has taken every request queued before now: a
 * STATFS, which no cache answers, comes after them. */
void settle(void)
{
    struct statfs st;

    require(statfs(PLACE, &st) == 0, "statfs to settle the queue");
}

/** Whether `len` bytes at `at` of `buf` are the daemon's bytes there. */
int served(const unsigned char *buf, uint32_t at, uint32_t len)
{
    uint32_t i;

    for (i = 0; i < len; i++) {
        if (buf[i] != sh->content[at + i]) {
            return 0;
        }
    }
    return 1;
}

/** Read `len` bytes at `at` through `fd` into `buf`, wholly. */
void read_at(int fd, unsigned char *buf, uint32_t len, uint32_t at, const char *name)
{
    require(pread(fd, buf, len, at) == (ssize_t)len, name);
}

/** Names and attributes: a name and its attributes asked twice cost one
 * LOOKUP and no GETATTR, an absent name one LOOKUP, a name kept never one
 * LOOKUP each time, and a link's target one READLINK. */
static void check_names(void)
{
    struct stat st;
    uint32_t lookups, getattrs;
    char target[8];

    require(stat(PLACE, &st) == 0, "stat the root");
    lookups = sh->ops[FUSE_LOOKUP];
    getattrs = sh->ops[FUSE_GETATTR];
    require(stat(PLACE "/f", &st) == 0 && stat(PLACE "/f", &st) == 0 && st.st_size == FILE_SIZE,
            "stat f twice");
    require(sh->ops[FUSE_LOOKUP] == lookups + 1 && sh->ops[FUSE_GETATTR] == getattrs,
            "a kept name and its attributes cost one LOOKUP");
    require(stat(PLACE "/none", &st) == -1 && errno == ENOENT && stat(PLACE "/none", &st) == -1 &&
                errno == ENOENT,
            "stat an absent name twice");
    require(sh->ops[FUSE_LOOKUP] == lookups + 2, "an absent name is kept");
    require(stat(PLACE "/g", &st) == 0 && stat(PLACE "/g", &st) == 0, "stat g twice");
    require(sh->ops[FUSE_LOOKUP] == lookups + 4, "a name valid for no time is asked each time");
    require(readlink(PLACE "/l", target, sizeof(target)) == 1 &&
                readlink(PLACE "/l", target, sizeof(target)) == 1 && target[0] == 'f',
            "read a link twice");
    require(sh->ops[FUSE_READLINK] == 1, "FUSE_CACHE_SYMLINKS keeps a link's target");
    dprintf(1, "fuse cache: names, absent names, attributes and links passed\n");
}

/** Pages: a read keeps its pages and a readahead window, an open with
 * FOPEN_KEEP_CACHE keeps them and one without drops them, a write reaches
 * them, and a private and a shared mapping read them. */
static void check_pages(void)
{
    static unsigned char buf[8192];
    uint32_t reads;
    unsigned char *map;
    int fd;

    sh->keep_cache = 1;
    fd = open(PLACE "/f", O_RDONLY);
    require(fd >= 0, "open f");
    reads = sh->ops[FUSE_READ];
    read_at(fd, buf, 8192, 0, "read f");
    require(served(buf, 0, 8192) && sh->ops[FUSE_READ] > reads, "read f's first pages");
    reads = sh->ops[FUSE_READ];
    read_at(fd, buf, 8192, 0, "read f again");
    read_at(fd, buf, 4096, 65536, "read f within the readahead");
    require(served(buf, 65536, 4096) && sh->ops[FUSE_READ] == reads, "kept pages cost no READ");
    close(fd);
    fd = open(PLACE "/f", O_RDWR);
    require(fd >= 0, "open f with FOPEN_KEEP_CACHE");
    read_at(fd, buf, 8192, 0, "read f after an open");
    require(sh->ops[FUSE_READ] == reads, "FOPEN_KEEP_CACHE keeps the pages");
    require(pwrite(fd, "written!", 8, 100) == 8, "write f");
    read_at(fd, buf, 4096, 0, "read f after a write");
    require(!memcmp(buf + 100, "written!", 8) && served(buf, 0, 4096) &&
                sh->ops[FUSE_READ] == reads,
            "a write reaches the kept page");
    map = mmap(NULL, 8192, PROT_READ, MAP_PRIVATE, fd, 0);
    require(map != MAP_FAILED && !memcmp(map + 100, "written!", 8) &&
                served(map + 4096, 4096, 4096),
            "a private mapping reads the kept pages");
    munmap(map, 8192);
    map = mmap(NULL, 8192, PROT_READ, MAP_SHARED, fd, 0);
    require(map != MAP_FAILED && !memcmp(map + 100, "written!", 8), "a shared mapping reads them");
    munmap(map, 8192);
    require(sh->ops[FUSE_READ] == reads, "mappings cost no READ");
    close(fd);
    sh->keep_cache = 0;
    fd = open(PLACE "/f", O_RDONLY);
    require(fd >= 0, "open f without FOPEN_KEEP_CACHE");
    read_at(fd, buf, 4096, 0, "read f after the open");
    require(served(buf, 0, 4096) && sh->ops[FUSE_READ] > reads, "an open drops the pages");
    close(fd);
    sh->keep_cache = 1;
    dprintf(1, "fuse cache: pages, readahead, write-through and mappings passed\n");
}

/** Notifications: STORE fills pages, RETRIEVE gives them back, INVAL_INODE
 * drops them or only the attributes, a changed time drops them under
 * FUSE_AUTO_INVAL_DATA, INVAL_ENTRY and DELETE drop names, and an unknown
 * node is ENOENT. */
static void check_notify(void)
{
    static unsigned char buf[4096 + 4096];
    struct {
        uint64_t nodeid, offset;
        uint32_t size, padding;
        unsigned char data[4096];
    } store;
    struct {
        uint64_t unique, nodeid, offset;
        uint32_t size, padding;
    } retrieve;
    uint32_t reads, getattrs, lookups;
    struct stat st;
    int fd = open(PLACE "/f", O_RDONLY);

    require(fd >= 0, "open f for notifications");
    memset(&store, 0, sizeof(store));
    store.nodeid = NODE_F;
    store.offset = 4096;
    store.size = 4096;
    memset(store.data, 'S', sizeof(store.data));
    notify(NOTIFY_STORE, &store, sizeof(store), 0, "STORE");
    reads = sh->ops[FUSE_READ];
    read_at(fd, buf, 4096, 4096, "read stored bytes");
    require(buf[0] == 'S' && buf[4095] == 'S' && sh->ops[FUSE_READ] == reads, "STORE fills a page");
    memset(&retrieve, 0, sizeof(retrieve));
    retrieve.unique = RETRIEVE;
    retrieve.nodeid = NODE_F;
    retrieve.offset = 4096;
    retrieve.size = 4096;
    notify(NOTIFY_RETRIEVE, &retrieve, sizeof(retrieve), 0, "RETRIEVE");
    settle();
    require(sh->ops[FUSE_NOTIFY_REPLY] == 1 && sh->retrieved == 4096,
            "RETRIEVE answers with the kept bytes");
    inval_inode(NODE_F, 0, 0, 0);
    read_at(fd, buf, 4096, 4096, "read after INVAL_INODE");
    require(served(buf, 4096, 4096) && sh->ops[FUSE_READ] > reads, "INVAL_INODE drops pages");
    reads = sh->ops[FUSE_READ];
    getattrs = sh->ops[FUSE_GETATTR];
    inval_inode(NODE_F, -1, 0, 0);
    read_at(fd, buf, 4096, 4096, "read after attributes expire");
    require(sh->ops[FUSE_GETATTR] == getattrs + 1 && sh->ops[FUSE_READ] == reads,
            "an unchanged time keeps the pages");
    sh->mtime++;
    inval_inode(NODE_F, -1, 0, 0);
    read_at(fd, buf, 4096, 4096, "read after the time changed");
    require(sh->ops[FUSE_GETATTR] == getattrs + 2 && sh->ops[FUSE_READ] > reads,
            "FUSE_AUTO_INVAL_DATA drops pages of a changed file");
    close(fd);
    inval_inode(9999, 0, 0, ENOENT);
    lookups = sh->ops[FUSE_LOOKUP];
    inval_entry(FUSE_ROOT, 0, "none");
    require(stat(PLACE "/none", &st) == -1 && errno == ENOENT &&
                sh->ops[FUSE_LOOKUP] == lookups + 1,
            "INVAL_ENTRY drops an absent name");
    inval_entry(FUSE_ROOT, NODE_F, "f");
    require(stat(PLACE "/f", &st) == 0 && sh->ops[FUSE_LOOKUP] == lookups + 2,
            "DELETE drops a name");
    dprintf(1, "fuse cache: STORE, RETRIEVE, INVAL_INODE, INVAL_ENTRY and DELETE passed\n");
}

/** `..` in a directory of the mount names its parent with no LOOKUP, as
 * Linux's walk takes the parent it holds: this daemon, as one of the
 * low-level API does, answers a LOOKUP of ".." with ENOENT. */
static void check_dotdot(void)
{
    struct stat root, st;
    uint32_t lookups;

    require(stat(PLACE, &root) == 0 && stat(PLACE "/d", &st) == 0 && stat(PLACE "/f", &st) == 0,
            "stat the root, d and f");
    lookups = sh->ops[FUSE_LOOKUP];
    require(stat(PLACE "/d/..", &st) == 0 && st.st_ino == root.st_ino, "d/.. is the root");
    require(stat(PLACE "/d/../f", &st) == 0 && st.st_size == FILE_SIZE, "stat d/../f");
    require(chdir(PLACE "/d") == 0 && stat("../f", &st) == 0 && st.st_size == FILE_SIZE &&
                chdir("/") == 0,
            "stat ../f from d");
    require(sh->ops[FUSE_LOOKUP] == lookups, ".. costs no LOOKUP");
    dprintf(1, "fuse cache: .. in the mount passed\n");
}

/** RELEASE goes in the background, as Linux's: a close returns while the
 * daemon holds the RELEASE, whose late answer the kernel takes. A RELEASE
 * the closing thread waited for would never come back here, as a daemon
 * whose own munmap drops a client's file would wait for itself. */
static void check_release(void)
{
    uint32_t releases = sh->ops[FUSE_RELEASE];
    int fd = open(PLACE "/f", O_RDONLY);

    require(fd >= 0, "open f");
    sh->hold_release = 1;
    require(close(fd) == 0, "close f while the daemon holds its RELEASE");
    settle();
    require(sh->ops[FUSE_RELEASE] == releases + 1 && sh->release_late == 1,
            "the held RELEASE is answered after the close");
    dprintf(1, "fuse cache: RELEASE in the background passed\n");
}

/** READDIRPLUS: one listing keeps every name with a reference each, which
 * the names give back by FORGET once the daemon drops them. */
static void check_readdirplus(void)
{
    uint32_t lookups, i, seen = 0;
    struct dirent *ent;
    struct stat st;
    char path[32], name[8];
    DIR *dir;

    require(stat(PLACE "/d", &st) == 0, "stat d");
    dir = opendir(PLACE "/d");
    require(dir != NULL, "open d");
    while ((ent = readdir(dir)) != NULL) {
        seen++;
    }
    closedir(dir);
    require(seen == ENTRIES + 2, "list every entry of d");
    require(sh->ops[FUSE_READDIRPLUS] > 1 && sh->ops[FUSE_READDIR] == 0,
            "FUSE_DO_READDIRPLUS lists d in pages");
    lookups = sh->ops[FUSE_LOOKUP];
    for (i = 0; i < ENTRIES; i++) {
        snprintf(path, sizeof(path), PLACE "/d/e%03u", i);
        require(stat(path, &st) == 0 && st.st_ino == NODE_E + i, "stat a listed name");
        require(sh->lookups[NODE_E + i] >= 1, "a reference for each listed name");
    }
    require(sh->ops[FUSE_LOOKUP] == lookups, "listed names cost no LOOKUP");
    for (i = 0; i < ENTRIES; i++) {
        snprintf(name, sizeof(name), "e%03u", i);
        inval_entry(NODE_D, 0, name);
    }
    settle();
    for (i = 0; i < ENTRIES; i++) {
        require(sh->forgets[NODE_E + i] == sh->lookups[NODE_E + i],
                "FORGET gives back each reference");
    }
    dprintf(1, "fuse cache: READDIRPLUS and its references passed\n");
}

/** Larger transfers: direct reads and writes go in requests of MAX_PAGES
 * pages, a READ waits behind another, a READ that fails leaves the buffer
 * past it as it was whatever the next one brought, and a direct write drops
 * the kept pages it covers. */
static void check_transfers(void)
{
    static unsigned char buf[FILE_SIZE];
    uint32_t reads, i;
    int fd = open(PLACE "/f", O_RDWR | O_DIRECT), cached = open(PLACE "/f", O_RDONLY);

    require(fd >= 0 && cached >= 0, "open f directly and through the cache");
    read_at(cached, buf, 4096, 0, "read a page to keep");
    settle();
    reads = sh->ops[FUSE_READ];
    sh->hold_read = 1;
    read_at(fd, buf, FILE_SIZE, 0, "read all of f directly");
    require(served(buf, 0, FILE_SIZE), "a direct read gives the daemon's bytes");
    require(sh->ops[FUSE_READ] == reads + FILE_SIZE / (MAX_PAGES * 4096u) &&
                sh->read_max == MAX_PAGES * 4096u,
            "a direct read goes in READs of MAX_PAGES pages");
    require(sh->read_parallel == 1 && sh->hold_read == 0,
            "FUSE_ASYNC_READ sends a transfer's next READ while the first is held");
    memset(buf, 0xAA, sizeof(buf));
    sh->read_fail = 1;
    require(pread(fd, buf, FILE_SIZE, 0) == -1 && errno == EIO, "the first READ's error");
    sh->read_fail = 0;
    for (i = 0; i < FILE_SIZE && buf[i] == 0xAA; i++) {
    }
    require(i == FILE_SIZE, "a failed read leaves the buffer as it was");
    for (i = 0; i < FILE_SIZE; i++) {
        buf[i] = (unsigned char)(i * 13u);
    }
    sh->writes = 0;
    require(pwrite(fd, buf, 300 * 1024, 0) == 300 * 1024, "write 300 KiB directly");
    require(sh->write_max == MAX_PAGES * 4096u && sh->writes == 2 && sh->write_at[0] == 0 &&
                sh->write_len[0] == MAX_PAGES * 4096u && sh->write_at[1] == MAX_PAGES * 4096u &&
                sh->write_len[1] == 300 * 1024 - MAX_PAGES * 4096u,
            "a direct write goes in WRITEs of MAX_PAGES pages and the rest");
    require(!memcmp((const void *)sh->content, buf, 300 * 1024),
            "the daemon has every byte of the direct write");
    reads = sh->ops[FUSE_READ];
    read_at(cached, buf, 4096, 0, "read the page a direct write covered");
    require(served(buf, 0, 4096) && buf[1] == 13 && sh->ops[FUSE_READ] > reads,
            "a direct write drops the pages it covers");
    close(fd);
    close(cached);
    dprintf(1, "fuse cache: transfers of MAX_PAGES and asynchronous reads passed\n");
}

/** Two lookups in one directory under FUSE_PARALLEL_DIROPS: the daemon
 * holds the first until the second arrives. */
static void check_parallel(void)
{
    pid_t child[2];
    struct stat st;
    int i, status;

    for (i = 0; i < 2; i++) {
        child[i] = fork();
        require(child[i] >= 0, "fork a looker");
        if (!child[i]) {
            _exit(stat(i ? PLACE "/d/slow2" : PLACE "/d/slow1", &st) == -1 && errno == ENOENT ? 0
                                                                                              : 1);
        }
    }
    for (i = 0; i < 2; i++) {
        require(waitpid(child[i], &status, 0) == child[i] && status == 0, "reap a looker");
    }
    require(sh->parallel == 1, "FUSE_PARALLEL_DIROPS lets lookups in one directory meet");
    dprintf(1, "fuse cache: lookups at once in one directory passed\n");
}

/** An open with O_TRUNC cuts the file by OPEN alone under
 * FUSE_ATOMIC_O_TRUNC, kept pages and size included, while a later ftruncate
 * of the same descriptor sends its SETATTR. */
static void check_truncate(void)
{
    uint32_t setattrs = sh->ops[FUSE_SETATTR];
    struct stat st;
    char byte;
    int fd;

    sh->keep_cache = 1;
    fd = open(PLACE "/f", O_RDONLY);
    require(fd >= 0 && pread(fd, &byte, 1, 0) == 1, "keep a page before the cut");
    close(fd);
    fd = open(PLACE "/f", O_RDWR | O_TRUNC);
    require(fd >= 0 && sh->cut == 1, "OPEN carries O_TRUNC once");
    require(sh->ops[FUSE_SETATTR] == setattrs, "the cut sends no SETATTR");
    require(fstat(fd, &st) == 0 && st.st_size == 0, "the cut file is empty");
    require(pread(fd, &byte, 1, 0) == 0, "the cut drops the pages kept");
    require(ftruncate(fd, 0) == 0, "ftruncate after the cut");
    require(sh->ops[FUSE_SETATTR] == setattrs + 1, "a later ftruncate sends SETATTR");
    close(fd);
    dprintf(1, "fuse cache: O_TRUNC carried by OPEN passed\n");
}

/** The requests so far that name a file for its bytes or attributes. */
static uint32_t uses(void)
{
    return sh->ops[FUSE_READ] + sh->ops[FUSE_WRITE] + sh->ops[FUSE_GETATTR] +
           sh->ops[FUSE_SETATTR] + sh->ops[FUSE_FLUSH] + sh->ops[FUSE_FSYNC];
}

/** The daemon gives the node number of a file open here to another file, of
 * another generation and then of another type. The new file is found and read
 * at once; each use of the old one is EIO and sends no request, which would
 * reach the new one, but for the RELEASE of its handle; and FORGET gives back
 * every reference. */
static void check_reused(void)
{
    uint32_t releases = sh->ops[FUSE_RELEASE], used;
    struct stat st;
    char buf[4];
    int old, fd;

    sh->reused = 1;
    old = open(PLACE "/reused", O_RDWR);
    require(old >= 0 && pread(old, buf, 4, 0) == 4 && !memcmp(buf, "one\n", 4),
            "read the first file");
    sh->reused = 2;
    require(stat(PLACE "/reused", &st) == 0 && S_ISREG(st.st_mode),
            "stat a file that has the number of one in use");
    fd = open(PLACE "/reused", O_RDWR);
    require(fd >= 0 && pread(fd, buf, 4, 0) == 4 && !memcmp(buf, "two\n", 4),
            "read the second file");
    used = uses();
    require(fstat(old, &st) == -1 && errno == EIO, "fstat of the first file");
    require(pread(old, buf, 4, 0) == -1 && errno == EIO, "a read of the first file");
    require(pwrite(old, buf, 4, 0) == -1 && errno == EIO, "a write of the first file");
    require(ftruncate(old, 0) == -1 && errno == EIO, "a cut of the first file");
    require(fsync(old) == -1 && errno == EIO, "a sync of the first file");
    require(close(old) == -1 && errno == EIO, "the close of the first file");
    settle();
    require(uses() == used && sh->ops[FUSE_RELEASE] == releases + 1,
            "the first file sends its RELEASE and nothing else");
    require(fstat(fd, &st) == 0 && st.st_size == 4, "the second file is whole");
    sh->reused = 3;
    require(stat(PLACE "/reused", &st) == 0 && S_ISDIR(st.st_mode),
            "stat a directory that has the number of a file in use");
    require(fstat(fd, &st) == -1 && errno == EIO, "fstat of the second file");
    require(close(fd) == -1 && errno == EIO, "the close of the second file");
    inval_entry(FUSE_ROOT, 0, "reused");
    settle();
    settle(); /* the FORGET that the answer to the last RELEASE queued */
    require(sh->lookups[NODE_R] == sh->forgets[NODE_R], "FORGET gives back each file's references");
    dprintf(1, "fuse cache: a node number given again passed\n");
}

/** Mount, serve from a child, check each part, and power off. */
int main(void)
{
    char options[80];
    pid_t daemon;
    int status;
    uint32_t i;

    sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    require(sh != MAP_FAILED, "shared memory");
    for (i = 0; i < FILE_SIZE; i++) {
        sh->content[i] = pattern(i);
    }
    sh->mtime = 1000;
    require(mkdir(PLACE, 0755) == 0, "mount point");
    require((mkdir("/proc", 0555) == 0 || errno == EEXIST) &&
                mount("proc", "/proc", "proc", 0, NULL) == 0,
            "mount proc");
    dev = open("/dev/fuse", O_RDWR);
    require(dev >= 0, "open /dev/fuse");
    snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=0,group_id=0,allow_other",
             dev);
    require(mount("cache", PLACE, "fuse", 0, options) == 0, "mount");
    daemon = fork();
    require(daemon >= 0, "fork the daemon");
    if (!daemon) {
        serve();
    }
    settle();
    require((sh->init_flags & OFFERED) == OFFERED && sh->init_readahead == 128u * 1024u,
            "INIT offers the caching flags and a readahead");
    check_names();
    check_dotdot();
    check_release();
    check_pages();
    check_notify();
    check_readdirplus();
    check_transfers();
    check_parallel();
    check_reused();
    check_attrs();
    check_truncate();
    require(umount(PLACE) == 0, "unmount");
    require(waitpid(daemon, &status, 0) == daemon && status == 0, "reap the daemon");
    dprintf(1, "FUSE CACHE OK\n");
    reboot(RB_POWER_OFF);
    require(0, "power off");
    return 1;
}
