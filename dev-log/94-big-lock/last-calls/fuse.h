/* fuse.h: a small FUSE server for the programs here: a root with the file "f",
 * whose bytes are in memory, and with new files that are "f" again. */
#ifndef OTHER_VOLUMES_FUSE_H
#define OTHER_VOLUMES_FUSE_H

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

struct fi { uint32_t len, op; uint64_t unique, node; uint32_t uid, gid, pid, ext; };
struct fo { uint32_t len; int32_t error; uint64_t unique; };
struct fattr {
    uint64_t ino, size, blocks, atime, mtime, ctime;
    uint32_t ansec, mnsec, cnsec, mode, nlink, uid, gid, rdev, blksize, flags;
};
struct fentry { uint64_t node, gen, evalid, avalid; uint32_t ens, ans; struct fattr a; };
struct fattrout { uint64_t valid; uint32_t ns, pad; struct fattr a; };
struct finit { uint32_t major, minor, ra, flags; uint16_t bg, cong; uint32_t maxwrite, gran; uint16_t pages, align; uint32_t flags2, un[7]; };
struct fopen_ { uint64_t fh; uint32_t flags, pad; };
struct fio { uint64_t fh, off; uint32_t size, ioflags; uint64_t owner; uint32_t flags, pad; };

/* Shared with the server: what it does with a request. */
struct fctl {
    volatile uint32_t ops[64]; /* requests seen, by opcode */
    volatile uint32_t hold;    /* the opcode it does not answer, 0 for none */
    volatile uint32_t holding; /* one such has come */
    volatile uint32_t delay;   /* milliseconds before each answer */
    volatile uint32_t pause;   /* the opcode it answers once this is 0 again */
    volatile uint32_t paused;  /* one such waits */
    volatile uint32_t flags, flags2, depth; /* more words of its INIT */
    volatile uint32_t valid;   /* seconds a name and attributes stand */
    volatile uint32_t oflags, backing; /* what its OPEN answers */
    char back[32];             /* the backing file, whose size "f" then has */
};

static char fbytes[1 << 17];

static void fattr_of(struct fattr *a, uint64_t node)
{
    memset(a, 0, sizeof(*a));
    a->ino = node;
    a->mode = node == 1 ? S_IFDIR | 0755 : S_IFREG | 0644;
    a->nlink = 1;
    a->size = node == 1 ? 0 : 65536;
    a->blksize = 4096;
}

/* The attributes of every file, up to eight: SETXATTR, GETXATTR, LISTXATTR or
 * REMOVEXATTR `op` with its argument `arg` and the answer, of `*len` bytes, in
 * `res`: 0 or a negative errno. */
static int fxattr(uint32_t op, void *arg, void *res, uint32_t *len)
{
    static struct { char name[256], value[4096]; uint32_t size; } x[8];
    uint32_t *in = arg, i, size = 0, room = in[0];
    const char *name = op == 24 ? arg : (char *)(in + 2);

    if (op == 23) {
        for (i = 0; i < 8; i++) {
            if (x[i].name[0]) {
                memcpy((char *)res + size, x[i].name, strlen(x[i].name) + 1);
                size += strlen(x[i].name) + 1;
            }
        }
    } else {
        for (i = 0; i < 8 && strcmp(x[i].name, name) != 0; i++) {
        }
        if (op == 21) {
            if (i < 8 && (in[1] & 1)) return -EEXIST;
            if (i == 8 && (in[1] & 2)) return -ENODATA;
            for (i = i < 8 ? i : 0; i < 8 && x[i].name[0] && strcmp(x[i].name, name) != 0; i++) {
            }
            if (i == 8 || room > sizeof(x[i].value)) return -ENOSPC;
            strcpy(x[i].name, name);
            memcpy(x[i].value, name + strlen(name) + 1, room);
            x[i].size = room;
            return 0;
        }
        if (i == 8) return -ENODATA;
        if (op == 24) {
            x[i].name[0] = 0;
            return 0;
        }
        size = x[i].size;
        memcpy(res, x[i].value, size);
    }
    if (room == 0) {
        *(uint32_t *)res = size;
        *len = 8;
        return 0;
    }
    *len = size;
    return size > room ? -ERANGE : 0;
}

/* Serve `fd` until the file system is gone. */
static void fserve(int fd, struct fctl *c)
{
    static char in[1 << 17], out[1 << 17];
    struct stat st;
    ssize_t n;

    while ((n = read(fd, in, sizeof(in))) > 0 || (n < 0 && (errno == EINTR || errno == ENOENT || errno == EPERM))) {
        struct fi *q = (void *)in;
        struct fo *r = (void *)out;
        void *arg = q + 1, *res = r + 1;
        uint32_t len = 0;

        if (n <= 0) { /* EPERM until the mount */
            usleep(1000);
            continue;
        }
        c->ops[q->op & 63]++;
        if (c->hold && q->op == c->hold) {
            c->holding = 1;
            continue;
        }
        if (c->delay) {
            struct timespec t;

            t.tv_sec = c->delay / 1000;
            t.tv_nsec = c->delay % 1000 * 1000000L;
            nanosleep(&t, NULL);
        }
        while (c->pause == q->op) {
            c->paused = 1;
            usleep(1000);
        }
        r->error = 0;
        memset(res, 0, 256);
        switch (q->op) {
        case 2: case 36: case 42: /* FORGET, INTERRUPT, BATCH_FORGET */
            continue;
        case 26: {
            struct finit *i = res;

            i->major = 7;
            i->minor = 31;
            i->ra = 65536;
            i->flags = 1u << 5 | c->flags;
            i->flags2 = c->flags2;
            i->un[0] = c->depth;
            i->bg = 16;
            i->cong = 12;
            i->maxwrite = 65536;
            i->gran = 1;
            len = 64;
            break;
        }
        case 1: case 35: { /* LOOKUP, CREATE */
            struct fentry *e = res;
            const char *name = q->op == 1 ? arg : (char *)arg + 16;

            if (q->op == 1 && strcmp(name, "f") != 0) {
                r->error = -ENOENT;
                break;
            }
            e->node = 2;
            e->evalid = e->avalid = c->valid;
            fattr_of(&e->a, 2);
            len = sizeof(*e);
            if (q->op == 35) {
                len += sizeof(struct fopen_);
            }
            break;
        }
        case 3: case 4: { /* GETATTR, SETATTR */
            fattr_of(&((struct fattrout *)res)->a, q->node);
            if (q->node == 2 && c->back[0] && stat(c->back, &st) == 0) {
                ((struct fattrout *)res)->a.size = (uint64_t)st.st_size;
            }
            ((struct fattrout *)res)->valid = c->valid;
            len = sizeof(struct fattrout);
            break;
        }
        case 14: /* OPEN */
            ((struct fopen_ *)res)->flags = c->oflags;
            ((struct fopen_ *)res)->pad = c->backing;
            /* fall through */
        case 27: /* OPENDIR */
            len = sizeof(struct fopen_);
            break;
        case 15: { /* READ */
            struct fio *io = arg;

            len = io->off >= 65536 ? 0 : io->size;
            if (len > 65536 - io->off) {
                len = (uint32_t)(65536 - io->off);
            }
            memcpy(res, fbytes + (len ? io->off : 0), len);
            break;
        }
        case 16: { /* WRITE */
            struct fio *io = arg;

            if (io->off + io->size <= sizeof(fbytes)) {
                memcpy(fbytes + io->off, io + 1, io->size);
            }
            *(uint32_t *)res = io->size;
            len = 8;
            break;
        }
        case 21: case 22: case 23: case 24: /* SETXATTR, GETXATTR, LISTXATTR, REMOVEXATTR */
            r->error = fxattr(q->op, arg, res, &len);
            break;
        case 17: /* STATFS */
            len = 80;
            break;
        case 28: { /* READDIR */
            struct fio *io = arg;

            if (io->off == 0) {
                struct { uint64_t ino, off; uint32_t n, type; char name[8]; } d;

                memset(&d, 0, sizeof(d));
                d.ino = 2;
                d.off = 1;
                d.n = 1;
                d.type = 8;
                d.name[0] = 'f';
                memcpy(res, &d, sizeof(d));
                len = sizeof(d);
            }
            break;
        }
        case 18: case 20: case 25: case 29: case 30: case 10: case 38:
            break; /* RELEASE, FSYNC, FLUSH, RELEASEDIR, FSYNCDIR, UNLINK, DESTROY */
        default:
            r->error = -ENOSYS;
        }
        r->len = sizeof(*r) + (r->error ? 0 : len);
        r->unique = q->unique;
        (void)!write(fd, out, r->len);
    }
}

/* Mount one at `at` with a server of its own: its process, or -1. */
static __attribute__((unused)) pid_t fstart(const char *at, struct fctl *c)
{
    char opt[128];
    int fd = open("/dev/fuse", O_RDWR | O_CLOEXEC);
    pid_t pid;

    mkdir(at, 0755);
    snprintf(opt, sizeof(opt), "fd=%d,rootmode=40000,user_id=0,group_id=0,allow_other", fd);
    pid = fork();
    if (pid == 0) {
        fserve(fd, c);
        _exit(0);
    }
    if (fd < 0 || mount("fuse", at, "fuse", 0, opt) != 0) {
        printf("fuse: mount: %s\n", strerror(errno));
        return -1;
    }
    close(fd);
    return pid;
}
#endif
