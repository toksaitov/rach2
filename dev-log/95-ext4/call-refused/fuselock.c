/* fuselock.c: the init of a guest that opens, closes, looks up, lists, maps,
 * removes and unmounts on two FUSE mounts at once, for a kernel that checks the
 * order of its locks and counts reclaim as one of them. /a is a `fuse` mount
 * and /b a `fuseblk` one, whose daemon has the write-back cache. A loop device
 * lies on a file of each, with a file system that is written all the while, so
 * that reclaim needs the mounts to give memory back. Beside them run a full
 * file cache, anonymous memory that goes to swap, and mounts that are made and
 * unmounted again and again with a daemon and a loop device of their own.
 *
 * Two programs append records of several WRITEs to one file of each mount, and
 * one reads a file straight from the daemon into a mapping of that same file.
 *
 *   f.time=N     seconds of the load, 30 unless given
 *   f.refuse     refuse a frame every few milliseconds (rach2.framefail)
 *   f.still=N    seconds after which a worker that does not move is a fault, 15
 *   f.sync=MS    milliseconds between two syncs of /b's volume, 200, or 0 for none
 *   f.anon=N     MiB of anonymous memory, 96
 *   f.session    leave the workers in one session
 *   f.mixed      /sbin/other, the same program for i386, is half of them
 *
 * Each daemon counts what the kernel owes it: a lookup for each entry it gave,
 * a handle for each open. It says so when a request names a node that was
 * forgotten or a handle that was released, and what was left at its end.
 *
 * /dev/disk0 is an ext2 volume with the file big, disk1 swap, disk2 and disk3
 * the devices of the fuseblk mounts, disk4 an ext2 volume that takes both images
 * at the end, for e2fsck. A line with FUSELOCK BAD is a fault. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fuse.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LOOP_SET_FD 0x4C00
#define LOOP_CLR_FD 0x4C01
#define FILES       40
#define NODES       1024
#define FILE_MAX    65536
#define LOG_MAX     (2u << 20)
#define RECORD      (160u << 10)
#define PLAIN       (128u << 10)
#define PLAIN_WORD(i) ((uint32_t)(i) * 2654435761u + 1)
#define IMAGE       (24u << 20)
#define SMALL       (1u << 20)
#define MESSAGE     (65536 + 4096)
#define WORKERS     32

/* What the processes share, in 32-bit words, since half may be i386 ones. */
static struct shared {
    uint32_t stop, bad;
    struct {
        char name[24];
        uint32_t steps, longest, pid;
    } w[WORKERS];
    struct {
        uint32_t ready, ended, lookups, handles, destroyed, opens, forgets, lists, again, faults;
    } d[4];
} *all;

static const char *self = "fuselock";
static char line[512]; /* the kernel's */

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void bad(const char *format, ...)
{
    int e = errno;
    char line[256];
    va_list ap;

    va_start(ap, format);
    vsnprintf(line, sizeof(line), format, ap);
    va_end(ap);
    if (__atomic_fetch_add(&all->bad, 1, __ATOMIC_SEQ_CST) < 40) {
        printf("FUSELOCK BAD %s: %s: %s\n", self, line, strerror(e));
        fflush(stdout);
    }
}

/* The daemon. */

static struct node {
    uint32_t mode, links, handles;
    int32_t lookups;
    uint32_t size;
    char *data;
} nodes[NODES];
static struct name {
    int used, in;
    uint32_t dir;
    char name[60];
} names[NODES];
static struct {
    int used;
    uint32_t node;
} handles[NODES];

static int name_find(uint32_t dir, const char *name)
{
    int i;

    for (i = 0; i < NODES; i++) {
        if (names[i].used && names[i].dir == dir && !strcmp(names[i].name, name)) {
            return i;
        }
    }
    return -1;
}

static int node_new(uint32_t mode, uint32_t room)
{
    int i;

    for (i = 2; i < NODES && nodes[i].mode; i++) {
    }
    if (i == NODES) {
        return -1;
    }
    memset(&nodes[i], 0, sizeof(nodes[i]));
    nodes[i].mode = mode;
    nodes[i].data = room ? mmap(NULL, room, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) : NULL;
    return i;
}

/* A node goes once it has no name, no lookup and no handle. */
static void node_put(uint32_t i)
{
    struct node *n = &nodes[i];

    if (i > 3 && n->mode && !n->links && n->lookups == 0 && !n->handles) {
        if (n->data) {
            munmap(n->data, FILE_MAX);
        }
        memset(n, 0, sizeof(*n));
    }
}

static int name_new(uint32_t dir, const char *name, int in)
{
    int i;

    for (i = 0; i < NODES && names[i].used; i++) {
    }
    if (i == NODES) {
        return -ENOSPC;
    }
    names[i].used = 1;
    names[i].dir = dir;
    names[i].in = in;
    snprintf(names[i].name, sizeof(names[i].name), "%s", name);
    nodes[in].links++;
    return 0;
}

static void name_drop(int i)
{
    int in = names[i].in;

    names[i].used = 0;
    nodes[in].links--;
    node_put(in);
}

static void attr_set(struct fuse_attr *a, uint32_t i)
{
    memset(a, 0, sizeof(*a));
    a->ino = i;
    a->size = nodes[i].size;
    a->blocks = (nodes[i].size + 511) / 512;
    a->mode = nodes[i].mode;
    a->nlink = nodes[i].links ? nodes[i].links : 1;
    a->blksize = 4096;
}

/* An entry is a lookup. The names of odd nodes are to be asked for each time. */
static void entry_set(struct fuse_entry_out *o, uint32_t i)
{
    memset(o, 0, sizeof(*o));
    o->nodeid = i;
    o->generation = 1;
    o->entry_valid = i % 2 ? 0 : 3600;
    o->attr_valid = i % 3 ? 0 : 3600;
    attr_set(&o->attr, i);
    nodes[i].lookups++;
}

static int handle_new(uint32_t node)
{
    int i;

    for (i = 1; i < NODES && handles[i].used; i++) {
    }
    if (i == NODES) {
        return 0;
    }
    handles[i].used = 1;
    handles[i].node = node;
    nodes[node].handles++;
    return i;
}

static int forget(uint64_t node, uint64_t count)
{
    if (node == 1) {
        return 0;
    }
    if (node >= NODES || !nodes[node].mode || nodes[node].lookups < (int64_t)count) {
        errno = 0;
        bad("a FORGET of node %u by %u, which has %d", (unsigned)node, (unsigned)count,
            node < NODES ? nodes[node].lookups : -1);
        return -1;
    }
    nodes[node].lookups -= (int32_t)count;
    node_put((uint32_t)node);
    return 0;
}

static int asked(uint32_t op, uint64_t node)
{
    if (op == FUSE_INIT || op == FUSE_DESTROY || op == FUSE_FORGET || op == FUSE_BATCH_FORGET ||
        op == FUSE_INTERRUPT || (node < NODES && nodes[node].mode)) {
        return 1;
    }
    errno = 0;
    bad("the request %u for node %u, which was forgotten", op, (unsigned)node);
    return 0;
}

static int handle_ok(uint32_t op, uint64_t fh, uint64_t node)
{
    if (fh < NODES && handles[fh].used && (handles[fh].node == node || op == FUSE_SETATTR)) {
        return 1;
    }
    errno = 0;
    bad("the request %u with handle %u of node %u, which it does not have", op, (unsigned)fh, (unsigned)node);
    return 0;
}

static uint32_t left(int what)
{
    uint32_t i, n = 0;

    for (i = 2; i < NODES; i++) {
        n += what ? nodes[i].handles : (uint32_t)nodes[i].lookups;
    }
    return n;
}

/* The names of `dir` from the place `at`, with their entries for READDIRPLUS. */
static uint32_t list(char *to, uint32_t dir, uint64_t at, uint32_t room, int plus)
{
    uint32_t out = 0, head = plus ? FUSE_NAME_OFFSET_DIRENTPLUS : FUSE_NAME_OFFSET;
    uint64_t i;

    for (i = at; i < NODES; i++) {
        uint32_t len = strlen(names[i].name), whole = FUSE_DIRENT_ALIGN(head + len);
        struct fuse_direntplus *p = (struct fuse_direntplus *)(to + out);
        struct fuse_dirent *e = plus ? &p->dirent : (struct fuse_dirent *)(to + out);

        if (!names[i].used || names[i].dir != dir) {
            continue;
        }
        if (out + whole > room) {
            break;
        }
        memset(to + out, 0, whole);
        if (plus) {
            entry_set(&p->entry_out, names[i].in);
        }
        e->ino = names[i].in;
        e->off = i + 1;
        e->namelen = len;
        e->type = nodes[names[i].in].mode >> 12;
        memcpy(e->name, names[i].name, len);
        out += whole;
    }
    return out;
}

/* Take back what the reply `out` gave, which the kernel did not take. */
static void untaken(uint32_t op, const char *answer, uint32_t len)
{
    const struct fuse_entry_out *o = (const void *)answer;
    uint32_t at = 0;

    if (op == FUSE_LOOKUP || op == FUSE_CREATE || op == FUSE_MKDIR || op == FUSE_MKNOD) {
        if (op == FUSE_CREATE) {
            uint64_t fh = ((const struct fuse_open_out *)(o + 1))->fh;

            handles[fh].used = 0;
            nodes[o->nodeid].handles--;
        }
        forget(o->nodeid, 1);
    } else if (op == FUSE_OPEN || op == FUSE_OPENDIR) {
        uint64_t fh = ((const struct fuse_open_out *)answer)->fh;

        handles[fh].used = 0;
        nodes[handles[fh].node].handles--;
        node_put(handles[fh].node);
    } else if (op == FUSE_READDIRPLUS) {
        while (at < len) {
            const struct fuse_direntplus *p = (const void *)(answer + at);

            forget(p->entry_out.nodeid, 1);
            at += FUSE_DIRENT_ALIGN(FUSE_NAME_OFFSET_DIRENTPLUS + p->dirent.namelen);
        }
    }
}

static void files_make(uint32_t image)
{
    char name[32];
    int i, n;

    nodes[1].mode = S_IFDIR | 0755;
    nodes[1].links = 2;
    n = node_new(S_IFREG | 0644, image); /* node 2, which stays */
    nodes[n].size = image;
    name_new(1, "image", n);
    n = node_new(S_IFREG | 0644, LOG_MAX); /* node 3, which stays too */
    name_new(1, "log", n);
    n = node_new(S_IFREG | 0444, PLAIN); /* node 4, which nobody writes */
    nodes[n].size = PLAIN;
    for (i = 0; i < (int)(PLAIN / 4); i++) {
        ((uint32_t *)nodes[n].data)[i] = PLAIN_WORD(i);
    }
    name_new(1, "plain", n);
    for (i = 0; i < FILES; i++) {
        snprintf(name, sizeof(name), "f%d", i);
        n = node_new(S_IFREG | 0644, FILE_MAX);
        nodes[n].size = 32768;
        name_new(1, name, n);
    }
}

/* Serve the mount number `me` until its end. */
static void serve(int dev, int me, uint32_t image)
{
    static char request[MESSAGE] __attribute__((aligned(8)));
    static char reply[MESSAGE] __attribute__((aligned(8)));
    struct fuse_in_header *in = (struct fuse_in_header *)request;
    struct fuse_out_header *out = (struct fuse_out_header *)reply;
    char *body = (char *)(in + 1), *answer = (char *)(out + 1);
    int i, n;

    for (;;) {
        ssize_t got = read(dev, request, sizeof(request));
        uint32_t len = 0;
        struct node *node;
        int error = 0;

        if (got < 0) {
            if (errno == ENODEV) {
                break;
            }
            if (errno != ENOENT && errno != EINTR) {
                bad("read of /dev/fuse");
            }
            continue;
        }
        request[got < MESSAGE ? got : MESSAGE - 1] = 0;
        memset(out, 0, sizeof(*out));
        out->unique = in->unique;
        node = &nodes[in->nodeid < NODES ? in->nodeid : 0];
        if (!asked(in->opcode, in->nodeid)) {
            error = -ESTALE;
            goto send;
        }
        switch (in->opcode) {
        case FUSE_INIT: {
            struct fuse_init_out *o = (void *)answer;
            uint32_t flags = FUSE_DO_READDIRPLUS | FUSE_BIG_WRITES | FUSE_MAX_PAGES | FUSE_ASYNC_READ;

            memset(o, 0, sizeof(*o));
            o->major = 7;
            o->minor = 31;
            o->max_readahead = 65536;
            o->max_write = 65536;
            o->max_pages = 16;
            o->max_background = 12;
            o->congestion_threshold = 9;
            o->flags = ((struct fuse_init_in *)body)->flags & (me % 2 ? flags | FUSE_WRITEBACK_CACHE : flags);
            len = sizeof(*o);
            break;
        }
        case FUSE_LOOKUP:
            i = name_find(in->nodeid, body);
            if (i < 0) {
                error = -ENOENT;
            } else {
                entry_set((void *)answer, names[i].in);
                len = sizeof(struct fuse_entry_out);
            }
            break;
        case FUSE_FORGET:
            all->d[me].forgets++;
            forget(in->nodeid, ((struct fuse_forget_in *)body)->nlookup);
            continue;
        case FUSE_BATCH_FORGET: {
            struct fuse_batch_forget_in *b = (void *)body;
            struct fuse_forget_one *one = (void *)(b + 1);

            for (i = 0; i < (int)b->count; i++) {
                all->d[me].forgets++;
                forget(one[i].nodeid, one[i].nlookup);
            }
            continue;
        }
        case FUSE_INTERRUPT:
            continue;
        case FUSE_SETATTR: {
            struct fuse_setattr_in *s = (void *)body;

            if ((s->valid & FATTR_FH) && !handle_ok(in->opcode, s->fh, in->nodeid)) {
                error = -EBADF;
                break;
            }
            if (s->valid & FATTR_SIZE) {
                if (s->size > (in->nodeid == 3 ? LOG_MAX : FILE_MAX)) {
                    error = -EFBIG;
                    break;
                }
                if (s->size < node->size) {
                    memset(node->data + s->size, 0, node->size - s->size);
                }
                node->size = s->size;
            }
            if (s->valid & FATTR_MODE) {
                node->mode = (node->mode & S_IFMT) | (s->mode & 07777);
            }
        } /* fall through */
        case FUSE_GETATTR: {
            struct fuse_attr_out *o = (void *)answer;

            memset(o, 0, sizeof(*o));
            attr_set(&o->attr, in->nodeid);
            len = sizeof(*o);
            break;
        }
        case FUSE_CREATE:
        case FUSE_MKNOD:
        case FUSE_MKDIR: {
            uint32_t mode = S_IFDIR | 0755;
            char *name = body + sizeof(struct fuse_mkdir_in);

            if (in->opcode == FUSE_CREATE) {
                mode = S_IFREG | (((struct fuse_create_in *)body)->mode & 07777);
                name = body + sizeof(struct fuse_create_in);
            } else if (in->opcode == FUSE_MKNOD) {
                mode = ((struct fuse_mknod_in *)body)->mode;
                name = body + sizeof(struct fuse_mknod_in);
            }
            if (name_find(in->nodeid, name) >= 0) {
                error = -EEXIST;
                break;
            }
            n = node_new(mode, S_ISREG(mode) ? FILE_MAX : 0);
            if (n < 0 || (error = name_new(in->nodeid, name, n)) != 0) {
                error = -ENOSPC;
                break;
            }
            entry_set((void *)answer, n);
            len = sizeof(struct fuse_entry_out);
            if (in->opcode == FUSE_CREATE) {
                struct fuse_open_out *o = (void *)(answer + len);

                memset(o, 0, sizeof(*o));
                o->fh = handle_new(n);
                all->d[me].opens++;
                len += sizeof(*o);
            }
            break;
        }
        case FUSE_UNLINK:
        case FUSE_RMDIR:
            i = name_find(in->nodeid, body);
            if (i < 0) {
                error = -ENOENT;
            } else {
                name_drop(i);
            }
            break;
        case FUSE_RENAME:
        case FUSE_RENAME2: {
            uint64_t dir = ((struct fuse_rename_in *)body)->newdir;
            char *from = body + (in->opcode == FUSE_RENAME ? sizeof(struct fuse_rename_in) :
                                                             sizeof(struct fuse_rename2_in));
            char *to = from + strlen(from) + 1;
            int j = name_find(dir, to);

            i = name_find(in->nodeid, from);
            if (i < 0) {
                error = -ENOENT;
                break;
            }
            if (j >= 0 && j != i) {
                name_drop(j);
            }
            names[i].dir = dir;
            snprintf(names[i].name, sizeof(names[i].name), "%s", to);
            break;
        }
        case FUSE_OPEN:
        case FUSE_OPENDIR: {
            struct fuse_open_out *o = (void *)answer;

            memset(o, 0, sizeof(*o));
            o->fh = handle_new(in->nodeid);
            if (in->opcode == FUSE_OPEN) {
                if (((struct fuse_open_in *)body)->flags & O_TRUNC) {
                    node->size = 0;
                }
                o->open_flags = in->nodeid == 2 ? FOPEN_KEEP_CACHE : in->nodeid % 5 == 0 ? FOPEN_DIRECT_IO : 0;
            }
            all->d[me].opens++;
            len = sizeof(*o);
            break;
        }
        case FUSE_RELEASE:
        case FUSE_RELEASEDIR: {
            uint64_t fh = ((struct fuse_release_in *)body)->fh;

            if (handle_ok(in->opcode, fh, in->nodeid)) {
                handles[fh].used = 0;
                node->handles--;
                node_put(in->nodeid);
            }
            break;
        }
        case FUSE_READ: {
            struct fuse_read_in *q = (void *)body;

            if (!handle_ok(in->opcode, q->fh, in->nodeid)) {
                error = -EBADF;
                break;
            }
            len = q->offset >= node->size ? 0 : node->size - q->offset;
            len = len < q->size ? len : q->size;
            memcpy(answer, node->data + q->offset, len);
            all->d[me].faults += in->nodeid == 4 && !(q->flags & O_DIRECT);
            break;
        }
        case FUSE_WRITE: {
            struct fuse_write_in *q = (void *)body;

            if (!(q->write_flags & FUSE_WRITE_CACHE) && !handle_ok(in->opcode, q->fh, in->nodeid)) {
                error = -EBADF;
                break;
            }
            if (q->offset + q->size > (in->nodeid == 2 ? node->size : in->nodeid == 3 ? LOG_MAX : FILE_MAX)) {
                error = -EFBIG;
                break;
            }
            memcpy(node->data + q->offset, q + 1, q->size);
            if (q->offset + q->size > node->size) {
                node->size = (uint32_t)q->offset + q->size;
            }
            memset(answer, 0, sizeof(struct fuse_write_out));
            ((struct fuse_write_out *)answer)->size = q->size;
            len = sizeof(struct fuse_write_out);
            break;
        }
        case FUSE_READDIR:
        case FUSE_READDIRPLUS: {
            struct fuse_read_in *q = (void *)body;

            if (!handle_ok(in->opcode, q->fh, in->nodeid)) {
                error = -EBADF;
                break;
            }
            all->d[me].lists++;
            len = list(answer, in->nodeid, q->offset, q->size < 65536 ? q->size : 65536,
                       in->opcode == FUSE_READDIRPLUS);
            break;
        }
        case FUSE_STATFS:
            memset(answer, 0, sizeof(struct fuse_statfs_out));
            ((struct fuse_statfs_out *)answer)->st.bsize = 4096;
            ((struct fuse_statfs_out *)answer)->st.namelen = 59;
            len = sizeof(struct fuse_statfs_out);
            break;
        case FUSE_FLUSH:
        case FUSE_FSYNC:
        case FUSE_FSYNCDIR:
            break;
        case FUSE_DESTROY:
            all->d[me].destroyed++;
            all->d[me].lookups = left(0);
            all->d[me].handles = left(1);
            break;
        default:
            error = -ENOSYS;
        }
    send:
        out->error = error;
        out->len = sizeof(*out) + (error ? 0 : len);
        while ((got = write(dev, reply, out->len)) < 0 && errno == ENOMEM) {
            all->d[me].again++; /* nobody else would answer */
        }
        if (got < 0) {
            if (errno == ENOENT || errno == ENODEV) { /* the caller has gone, or the mount */
                if (!error) {
                    untaken(in->opcode, answer, len);
                }
            } else {
                bad("write to /dev/fuse of the answer to %u", in->opcode);
            }
        }
        if (!all->d[me].destroyed) {
            all->d[me].lookups = left(0);
            all->d[me].handles = left(1);
        }
        __atomic_store_n(&all->w[24 + me].steps, all->w[24 + me].steps + 1, __ATOMIC_SEQ_CST);
    }
    if (!all->d[me].destroyed) {
        all->d[me].lookups = left(0);
        all->d[me].handles = left(1);
    }
    all->d[me].ended++;
    _exit(0);
}

/* Mount `dir`, with the device `disk` as fuseblk, and serve it. */
static void daemon_run(int me, const char *dir, const char *disk, uint32_t image)
{
    char options[128];
    int dev = open("/dev/fuse", O_RDWR | O_CLOEXEC);

    files_make(image);
    snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=0,group_id=0,allow_other%s", dev,
             disk ? ",blksize=4096" : "");
    if (mount(disk ? disk : "fuselock", dir, disk ? "fuseblk" : "fuse", 0, options) != 0) {
        bad("mount of %s", dir);
        all->d[me].ready = 2;
        _exit(1);
    }
    all->d[me].ready = 1;
    serve(dev, me, image);
}

/* The workers. */

/* Say which call of a worker took a second or longer. */
static double since;
static void slow(const char *what)
{
    double t = now();

    if (what && t - since > 1) {
        printf("FUSELOCK slow: %s: %s took %.1f s\n", self, what, t - since);
    }
    since = t;
}

static int me;
static double began;

static int going(void)
{
    double t = now();

    if (began != 0 && (t - began) * 1000 > all->w[me].longest) {
        all->w[me].longest = (uint32_t)((t - began) * 1000);
    }
    began = t;
    all->w[me].steps++;
    return !all->stop;
}

/* Open, write, read, map, close. Each worker has a block of each file. */
static void opens(const char *dir)
{
    char path[80];
    uint32_t k = 0, at = (uint32_t)(me % 8) * 4096, back;
    static uint32_t wrote[FILES];
    struct stat st;

    while (going()) {
        int i = (int)(k++ * 7 % FILES), fd;

        snprintf(path, sizeof(path), "%s/f%d", dir, i);
        fd = open(path, O_RDWR);
        if (fd < 0) {
            bad("open of %s", path);
            continue;
        }
        if (wrote[i] && (pread(fd, &back, 4, at) != 4 || back != wrote[i])) {
            bad("%s has %u where %u was written", path, back, wrote[i]);
        }
        if (pwrite(fd, &k, 4, at) != 4) {
            bad("write of %s", path);
        } else {
            wrote[i] = k;
        }
        if (fstat(fd, &st) != 0 || st.st_size != 32768) {
            bad("fstat of %s: size %d", path, (int)st.st_size);
        }
        if (k % 8 == 0 && fsync(fd) != 0) {
            bad("fsync of %s", path);
        }
        if (k % 5 == 0) {
            volatile char *p = mmap(NULL, 32768, PROT_READ, MAP_PRIVATE, fd, 0);

            if (p == MAP_FAILED) {
                bad("mmap of %s", path);
            } else {
                (void)(p[at] + p[(at + 8192) % 32768]);
                munmap((void *)p, 32768);
            }
        }
        if (close(fd) != 0) {
            bad("close of %s", path);
        }
    }
}

/* Read a file straight from the daemon into a mapping of the same file, whose
 * pages the open has just dropped, so that one call asks for both. */
static void direct(const char *dir)
{
    char path[80];
    int fd, kept;

    snprintf(path, sizeof(path), "%s/plain", dir);
    while (going()) {
        uint32_t *to, i;
        ssize_t n;

        fd = open(path, O_RDONLY | O_DIRECT);
        kept = open(path, O_RDONLY);
        to = mmap(NULL, PLAIN, PROT_READ | PROT_WRITE, MAP_PRIVATE, kept, 0);
        if (fd < 0 || kept < 0 || to == MAP_FAILED) {
            bad("open or mmap of %s", path);
            break;
        }
        slow(NULL);
        n = pread(fd, to, PLAIN, 0);
        if (n != PLAIN) {
            bad("a direct read of %s gave %d", path, (int)n);
        }
        slow("direct read");
        for (i = 0; i < PLAIN / 4 && to[i] == PLAIN_WORD(i); i++) {
        }
        if (i < PLAIN / 4) {
            errno = 0;
            bad("%s has %x at %u", path, to[i], i * 4);
        }
        munmap(to, PLAIN);
        close(kept);
        close(fd);
    }
}

/* Append records of several WRITEs to a file that another program appends to as
 * well: each is whole. The file is read and cut once it is long. */
static void appends(const char *dir)
{
    static uint32_t record[RECORD / 4], back[RECORD / 4];
    char path[80];
    uint32_t k, i, at;
    int fd;

    snprintf(path, sizeof(path), "%s/log", dir);
    fd = open(path, O_RDWR | O_APPEND);
    for (k = 1; going(); k++) {
        struct stat st;

        for (i = 0; i < RECORD / 4; i++) {
            record[i] = (uint32_t)me << 24 | k;
        }
        flock(fd, LOCK_SH);
        slow(NULL);
        if (write(fd, record, RECORD) != RECORD) {
            bad("append to %s", path);
        }
        slow("append");
        flock(fd, LOCK_UN);
        flock(fd, LOCK_EX);
        if (fstat(fd, &st) != 0 || st.st_size % RECORD) {
            bad("the end of %s: %d", path, (int)st.st_size);
        }
        if (st.st_size + 4 * RECORD > LOG_MAX) {
            for (at = 0; at < st.st_size; at += RECORD) {
                if (pread(fd, back, RECORD, at) != RECORD) {
                    bad("read of %s", path);
                }
                for (i = 1; i < RECORD / 4 && back[i] == back[0]; i++) {
                }
                if (i < RECORD / 4 || !back[0]) {
                    errno = 0;
                    bad("a record of %s at %u has %x and then %x at %u", path, at, back[0], back[i], i * 4);
                }
            }
            if (ftruncate(fd, 0) != 0) {
                bad("cut of %s", path);
            }
        }
        flock(fd, LOCK_UN);
    }
}

/* Make, rename and remove names. */
static void changes(const char *dir)
{
    char a[80], b[80], c[80];
    uint32_t k;

    for (k = 0; going(); k++) {
        int fd;

        snprintf(a, sizeof(a), "%s/new-%d-%u", dir, me, k % 16);
        snprintf(b, sizeof(b), "%s/old-%d-%u", dir, me, k % 16);
        snprintf(c, sizeof(c), "%s/dir-%d", dir, me);
        slow(NULL);
        fd = open(a, O_CREAT | O_EXCL | O_RDWR, 0644);
        slow("the open of a new file");
        if (fd < 0 || write(fd, a, 40) != 40) {
            bad("new file %s", a);
        }
        slow("write");
        if (rename(a, b) != 0) {
            bad("rename to %s", b);
        }
        slow("rename");
        if (mkdir(c, 0755) != 0) {
            bad("mkdir of %s", c);
        }
        slow("mkdir");
        if (k % 2) { /* the file goes with its last close */
            if (unlink(b) != 0) {
                bad("unlink of %s", b);
            }
            slow("unlink");
            close(fd);
            slow("the last close");
        } else {
            close(fd);
            slow("close");
            if (unlink(b) != 0) {
                bad("unlink of %s", b);
            }
        }
        slow("unlink");
        if (rmdir(c) != 0) {
            bad("rmdir of %s", c);
        }
        slow("rmdir");
    }
}

/* List the directory, and end programs that have a file and a directory open. */
static void lists(const char *dir)
{
    char path[80];
    uint32_t k;

    for (k = 0; going(); k++) {
        DIR *d = opendir(dir);
        struct dirent *e;
        struct stat st;
        int n = 0;
        double t;
        pid_t pid;

        errno = 0;
        while (d && (e = readdir(d))) {
            n += e->d_name[0] == 'f';
        }
        if (!d || n != FILES) {
            bad("a list of %s: %d files", dir, n);
        }
        if (d) {
            closedir(d);
        }
        snprintf(path, sizeof(path), "%s/f%u", dir, k % FILES);
        if (stat(path, &st) != 0) {
            bad("stat of %s", path);
        }
        if (k % 8) {
            continue;
        }
        t = now();
        pid = fork();
        if (pid == 0) {
            (void)open(path, O_RDWR);
            (void)open(dir, O_RDONLY | O_DIRECTORY);
            if (k % 16) {
                _exit(0);
            }
            raise(SIGKILL);
        }
        if (pid < 0 || waitpid(pid, NULL, 0) != pid) {
            bad("a program with files open, after %.1f s", now() - t);
        }
    }
}

/* Write files on the volume of a loop device and read them back. */
static void volume(const char *dir)
{
    static char data[65536], back[65536];
    char path[80];
    uint32_t k, i;

    for (k = 0; going(); k++) {
        int fd;

        snprintf(path, sizeof(path), "%s/v%u", dir, k % 12);
        for (i = 0; i < sizeof(data) / 4; i++) {
            ((uint32_t *)data)[i] = k * 2654435761u + i;
        }
        fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
        for (i = 0; i < 12; i++) {
            if (write(fd, data, sizeof(data)) != sizeof(data)) {
                bad("write of %s", path);
                break;
            }
            all->w[me].steps++;
        }
        if (k % 4 == 0 && fsync(fd) != 0) {
            bad("fsync of %s", path);
        }
        if (pread(fd, back, sizeof(back), 65536 * (k % 12)) != sizeof(back) || memcmp(data, back, sizeof(back))) {
            bad("the bytes of %s", path);
        }
        close(fd);
    }
}

/* A daemon and a mount of their own, used and unmounted, over and over. */
static void mounts(const char *dir)
{
    int blk = me % 2, who = 2 + blk, i, tries;
    char path[80], loop[16];
    uint32_t k;

    snprintf(loop, sizeof(loop), "/dev/loop%d", who);
    for (k = 0; going(); k++) {
        static char data[65536], back[65536];
        pid_t pid;
        int file, dev;

        memset(&all->d[who], 0, offsetof(struct shared, d[1]) - offsetof(struct shared, d[0]));
        pid = fork();
        if (pid < 0) {
            bad("a daemon's fork");
            continue;
        }
        if (pid == 0) {
            daemon_run(who, dir, blk ? "/dev/disk3" : NULL, SMALL);
        }
        while (!all->d[who].ready) {
            usleep(1000);
        }
        for (i = 0; i < 12; i++) {
            snprintf(path, sizeof(path), "%s/f%d", dir, i);
            file = open(path, O_RDWR);
            if (file < 0 || write(file, path, 40) != 40 || close(file) != 0) {
                bad("a file of the mount %u of %s", k, dir);
            }
        }
        {
            DIR *d = opendir(dir);

            for (i = 0; d && readdir(d); i++) {
            }
            if (!d || i < FILES) {
                bad("a list of the mount %u of %s: %d", k, dir, i);
            }
            if (d) {
                closedir(d);
            }
        }
        snprintf(path, sizeof(path), "%s/image", dir);
        file = open(path, O_RDWR);
        dev = open(loop, O_RDWR);
        if (file < 0 || dev < 0 || ioctl(dev, LOOP_SET_FD, file) != 0) {
            bad("a loop device on the mount %u of %s", k, dir);
        } else {
            memset(data, (int)k + 1, sizeof(data));
            for (i = 0; i < 8; i++) {
                if (pwrite(dev, data, sizeof(data), i * 65536) != sizeof(data)) {
                    bad("write of %s", loop);
                }
            }
            if (fsync(dev) != 0 || pread(file, back, sizeof(back), 65536 * 3) != sizeof(back) ||
                memcmp(data, back, sizeof(data))) {
                bad("the bytes of %s", loop);
            }
            if (ioctl(dev, LOOP_CLR_FD, 0) != 0) {
                bad("LOOP_CLR_FD of %s", loop);
            }
        }
        close(dev);
        close(file);
        for (tries = 0; umount(dir) != 0; tries++) {
            if (errno != EBUSY || tries == 100) {
                bad("umount of %s", dir);
                break;
            }
            usleep(10000);
        }
        if (waitpid(pid, NULL, 0) != pid) {
            bad("the end of the daemon of %s", dir);
        }
        errno = 0;
        /* A daemon of a `fuse` mount hears of the unmount as its end, on Linux too, and
         * of what was still under way no more. */
        if (blk && (all->d[who].handles || all->d[who].lookups || all->d[who].destroyed != 1)) {
            bad("left with the daemon of the mount %u of %s: %u handles, %u lookups, %u DESTROYs", k, dir,
                all->d[who].handles, all->d[who].lookups, all->d[who].destroyed);
        }
    }
}

static void cached(const char *file)
{
    static char data[1 << 20];
    int fd = open(file, O_RDONLY);

    while (going()) {
        ssize_t n = read(fd, data, sizeof(data));

        if (n < 0) {
            bad("read of %s", file);
        }
        if (n <= 0) {
            lseek(fd, 0, SEEK_SET);
        }
    }
}

/* Go over more memory than is free, so that some is always in swap. */
static void anon(const char *size)
{
    uint32_t n = (uint32_t)atoi(size) * 256, i, k;
    uint32_t *p = mmap(NULL, n * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    for (k = 1; going(); k++) {
        for (i = 0; i < n && !all->stop; i++) {
            if (k > 1 && p[i * 1024] != k - 1 + i) {
                bad("a page of swap has %u, not %u", p[i * 1024], k - 1 + i);
            }
            p[i * 1024] = k + i;
            if (i % 1024 == 0) {
                all->w[me].steps++;
            }
        }
    }
}

/* Have the Nth request for a frame in a call refused, every few ms. N is large,
 * since a fork asks for some fifty and would otherwise find none for the four
 * seconds after which a call fails. */
static void refuse(const char *none)
{
    char number[16];
    uint32_t k;

    (void)none;
    for (k = 1; going(); k = k * 1103515245u + 12345u) {
        int fd = open("/dev/framefail", O_WRONLY);

        snprintf(number, sizeof(number), "%u", 1 + (k >> 16) % 1500);
        if (fd < 0 || write(fd, number, strlen(number)) < 0) {
            bad("write of /dev/framefail");
        }
        close(fd);
        usleep(3000);
    }
}

/* Sync the volume of a loop device while it is written. */
static unsigned gap = 200;
static void syncs(const char *dir)
{
    int fd = open(dir, O_RDONLY | O_DIRECTORY);

    while (going()) {
        slow(NULL);
        if (syncfs(fd) != 0) {
            bad("syncfs of %s", dir);
        }
        slow("syncfs");
        usleep(gap * 1000);
    }
}

static const struct {
    const char *name;
    void (*run)(const char *);
} kinds[] = { { "opens", opens },   { "changes", changes }, { "lists", lists }, { "volume", volume },
              { "mounts", mounts }, { "cached", cached },   { "anon", anon },   { "refuse", refuse },
              { "appends", appends }, { "direct", direct }, { "syncs", syncs } };

static void start(int n, const char *kind, const char *what)
{
    int other = strstr(line, "f.mixed") && n % 2;
    char number[8];
    pid_t pid = fork();

    if (pid == 0) {
        /* A session of its own, since an unlink waits for what its session has
         * written on another volume (vfs_given_write). */
        if (!strstr(line, "f.session")) {
            setsid();
        }
        snprintf(number, sizeof(number), "%d", n);
        execl(other ? "/sbin/other" : "/sbin/init", kind, what, number, NULL);
        printf("FUSELOCK BAD exec: %s\n", strerror(errno));
        _exit(127);
    }
    snprintf(all->w[n].name, sizeof(all->w[n].name), "%s%s %s", other ? "i386 " : "", kind, what);
    all->w[n].pid = (uint32_t)pid;
}

static void show(const char *path, const char *want)
{
    char text[256];
    FILE *f = fopen(path, "r");

    while (f && fgets(text, sizeof(text), f)) {
        if (!want || strstr(want, strtok(strdup(text), " "))) {
            printf("FUSELOCK   %s", text);
        }
    }
    if (f) {
        fclose(f);
    }
}

/* Whether each worker has moved in the last `most` seconds. */
static void watch(int seconds, uint32_t most)
{
    static uint32_t seen[WORKERS], still[WORKERS];
    char path[64];
    int n, s;

    for (s = 0; s < seconds; s++) {
        sleep(1);
        for (n = 0; n < WORKERS; n++) {
            if (!all->w[n].pid || all->w[n].steps != seen[n]) {
                seen[n] = all->w[n].steps;
                still[n] = 0;
            } else if (++still[n] == most) {
                errno = 0;
                bad("%s (pid %u) has not moved for %u s", all->w[n].name, all->w[n].pid, most);
                snprintf(path, sizeof(path), "/proc/%u/stack", all->w[n].pid);
                show(path, NULL);
            }
        }
    }
}

static void put(const char *path, const char *value)
{
    int fd = open(path, O_WRONLY);

    if (fd < 0 || write(fd, value, strlen(value)) < 0) {
        printf("FUSELOCK no %s: %s\n", path, strerror(errno));
    }
    close(fd);
}

static void shared_map(void)
{
    int fd = open("/tmp/shared", O_RDWR | O_CREAT, 0600);

    if (ftruncate(fd, sizeof(*all)) != 0) {
        perror("FUSELOCK BAD shared");
    }
    all = mmap(NULL, sizeof(*all), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
}

int main(int argc, char **argv)
{
    static char block[65536];
    int fd, i, n, seconds = 30, out;
    char path[80];
    const char *p;
    unsigned at;
    pid_t pid;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (getpid() != 1) { /* KIND WHAT NUMBER */
        shared_map();
        fd = open("/proc/cmdline", O_RDONLY);
        read(fd, line, sizeof(line) - 1);
        close(fd);
        p = strstr(line, "f.sync=");
        gap = p ? (unsigned)atoi(p + 7) : gap;
        self = argv[0];
        me = atoi(argv[2]);
        if (!strcmp(argv[0], "daemon")) {
            daemon_run(me, me ? "/b" : "/a", me ? "/dev/disk2" : NULL, IMAGE);
        }
        for (at = 0; at < sizeof(kinds) / sizeof(kinds[0]); at++) {
            if (!strcmp(argv[0], kinds[at].name)) {
                kinds[at].run(argv[1]);
            }
        }
        return 0;
    }
    (void)argc;
    mkdir("/proc", 0755);
    mkdir("/sys", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sys", "/sys", "sysfs", 0, NULL);
    mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
    fd = open("/proc/cmdline", O_RDONLY);
    read(fd, line, sizeof(line) - 1);
    close(fd);
    p = strstr(line, "f.time=");
    seconds = p ? atoi(p + 7) : seconds;
    shared_map();
    if (mount("/dev/disk0", "/mnt", "ext2", MS_RDONLY, NULL) != 0 || swapon("/dev/disk1", 0) != 0) {
        bad("the disks");
    }
    for (i = 0; i < 2; i++) { /* the daemons, one of each architecture when mixed */
        int other = strstr(line, "f.mixed") && i;

        pid = fork();
        if (pid == 0) {
            snprintf(path, sizeof(path), "%d", i);
            execl(other ? "/sbin/other" : "/sbin/init", "daemon", "-", path, NULL);
            _exit(127);
        }
        while (!all->d[i].ready) {
            usleep(1000);
        }
        snprintf(path, sizeof(path), i ? "/b/image" : "/a/image");
        fd = open(path, O_RDWR);
        out = open(i ? "/mnt/up.ext4" : "/mnt/up.ext2", O_RDONLY);
        while ((n = read(out, block, sizeof(block))) > 0) {
            if (write(fd, block, n) != n) {
                bad("the image %d", i);
            }
        }
        close(out);
        snprintf(path, sizeof(path), "/dev/loop%d", i);
        out = open(path, O_RDWR);
        if (n < 0 || ioctl(out, LOOP_SET_FD, fd) != 0) {
            bad("LOOP_SET_FD %d", i);
        }
        close(fd);
        close(out);
        if (mount(path, i ? "/lb" : "/la", i ? "ext4" : "ext2", 0, NULL) != 0) {
            bad("mount of %s", path);
        }
    }
    printf("FUSELOCK load: %d s\n", seconds);
    n = 0;
    start(n++, "opens", "/a");
    start(n++, "opens", "/a");
    start(n++, "opens", "/b");
    start(n++, "opens", "/b");
    start(n++, "changes", "/a");
    start(n++, "changes", "/b");
    start(n++, "lists", "/b");
    start(n++, "lists", "/a");
    start(n++, "volume", "/la");
    start(n++, "volume", "/lb");
    start(n++, "appends", "/a");
    start(n++, "appends", "/a");
    start(n++, "appends", "/b");
    start(n++, "appends", "/b");
    start(n++, "direct", "/a");
    start(n++, "direct", "/b");
    start(n++, "mounts", "/c");
    start(n++, "mounts", "/d");
    start(n++, "cached", "/mnt/big");
    start(n++, "anon", strstr(line, "f.anon=") ? strstr(line, "f.anon=") + 7 : "96");
    if (!strstr(line, "f.sync=0")) {
        start(n++, "syncs", "/lb");
    }
    if (strstr(line, "f.refuse")) {
        start(n++, "refuse", "-");
    }
    p = strstr(line, "f.still=");
    watch(seconds, p ? (uint32_t)atoi(p + 8) : 15);
    all->stop = 1;
    for (i = 0; i < n; i++) {
        int s;

        for (s = 0; s < 300 && waitpid((pid_t)all->w[i].pid, NULL, WNOHANG) == 0; s++) {
            usleep(100000);
        }
        if (s == 300) {
            errno = 0;
            bad("%s did not end in 30 s", all->w[i].name);
            snprintf(path, sizeof(path), "/proc/%u/stack", all->w[i].pid);
            show(path, NULL);
        }
        printf("FUSELOCK %s: %u steps, longest %u ms\n", all->w[i].name, all->w[i].steps, all->w[i].longest);
        all->w[i].pid = 0;
    }
    if (strstr(line, "f.refuse")) {
        put("/dev/framefail", "0");
    }
    show("/proc/vmstat", "pswpout pswpin pgscan_kswapd pgscan_direct oom_kill");
    if (mount("/dev/disk4", "/c", "ext2", 0, NULL) != 0) {
        bad("mount of /dev/disk4");
    }
    for (i = 0; i < 2; i++) {
        if (umount(i ? "/lb" : "/la") != 0) {
            bad("umount of the volume %d", i);
        }
        snprintf(path, sizeof(path), "/dev/loop%d", i);
        fd = open(path, O_RDWR);
        out = open(i ? "/c/b" : "/c/a", O_WRONLY | O_CREAT, 0644);
        for (at = 0; at < IMAGE; at += sizeof(block)) {
            if (read(fd, block, sizeof(block)) != sizeof(block) || write(out, block, sizeof(block)) != sizeof(block)) {
                bad("the copy of the volume %d", i);
                break;
            }
        }
        if (ioctl(fd, LOOP_CLR_FD, 0) != 0) {
            bad("LOOP_CLR_FD %d", i);
        }
        close(fd);
        close(out);
        /* The files go, and with them each lookup of theirs. */
        for (at = 0; at < FILES; at++) {
            snprintf(path, sizeof(path), "%s/f%u", i ? "/b" : "/a", at);
            if (unlink(path) != 0) {
                bad("unlink of %s", path);
            }
        }
        for (at = 0; at < 3; at++) {
            snprintf(path, sizeof(path), "%s/%s", i ? "/b" : "/a", at == 2 ? "plain" : at ? "log" : "image");
            if (unlink(path) != 0) {
                bad("unlink of %s", path);
            }
        }
        for (at = 0; at < 100 && (all->d[i].lookups || all->d[i].handles); at++) {
            usleep(20000);
            access(i ? "/b/none" : "/a/none", F_OK); /* the count is made at a reply */
        }
        printf("FUSELOCK left with the daemon of %s: %u lookups, %u handles of %u opens, %u forgets, %u lists, "
               "%u answers again, %u READs of plain's pages\n",
               i ? "/b" : "/a", all->d[i].lookups, all->d[i].handles, all->d[i].opens, all->d[i].forgets,
               all->d[i].lists, all->d[i].again, all->d[i].faults);
        if (all->d[i].lookups || all->d[i].handles) {
            errno = 0;
            bad("left with the daemon");
        }
        if (umount(i ? "/b" : "/a") != 0) {
            bad("umount %d", i);
        }
        for (at = 0; at < 200 && !all->d[i].ended; at++) {
            usleep(10000);
        }
        errno = 0;
        if (!all->d[i].ended || all->d[i].destroyed != (uint32_t)i) {
            bad("the daemon %d: ended %u, DESTROY %u", i, all->d[i].ended, all->d[i].destroyed);
        }
    }
    if (umount("/c") != 0) {
        bad("umount of /dev/disk4");
    }
    printf("FUSELOCK end, %u bad\n", all->bad);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
