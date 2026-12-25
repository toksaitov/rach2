/*
 * Make every change of a name, and every cut of a file by its path, through a
 * bind of a FUSE mount, whose daemon tries to make the bind read-only before
 * it answers: the change is under way, so the remount must be EBUSY, as
 * Linux's `mnt_want_write` has it. A remount that succeeded would be followed
 * by a change through a mount that is read-only.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include "check.h"
#include "wire.h"

#define PLACE "/f"
#define BIND  "/w"

/* A file or directory whose name is one letter is there, with a node ID by the
 * letter; "d" is the directory. What a change makes has this ID. */
#define NODE_OF(letter) (2u + (uint64_t)((letter) - 'a'))
#define NODE_MADE       100u

/* What the daemon tells init: the changes it was sent, and the last remount's
 * errno, 0 for one that succeeded and -1 for none. */
static volatile struct told {
    unsigned int changes;
    int remount;
} *told;

/** Answer `in` with `error`, or with the `len` bytes of `body`. */
static void answer(int fd, const struct fuse_in *in, int error, const void *body, uint32_t len)
{
    struct fuse_out out;
    struct iovec iov[2];

    len = error ? 0 : len;
    out.len = sizeof(out) + len;
    out.error = error;
    out.unique = in->unique;
    iov[0].iov_base = &out;
    iov[0].iov_len = sizeof(out);
    iov[1].iov_base = (void *)(uintptr_t)body;
    iov[1].iov_len = len;
    require(writev(fd, iov, 2) == (ssize_t)out.len, "answer a writer's request");
}

/** The attributes of node `id`, of the type bits `type`. */
static void attrs(struct fuse_attr *a, uint64_t id, uint32_t type)
{
    memset(a, 0, sizeof(*a));
    a->ino = id;
    a->mode = type | (type == S_IFLNK ? 0777 : 0755);
    a->nlink = type == S_IFDIR ? 2 : 1;
    a->size = type == S_IFREG ? 4096 : 0;
}

/** The type bits of node `id` of those that are there. */
static uint32_t type_of(uint64_t id)
{
    return id == FUSE_ROOT || id == NODE_OF('d') ? S_IFDIR : S_IFREG;
}

/** Answer `in` with the entry of node `id`, of the type bits `type`, and for
 * CREATE and TMPFILE with an open file behind it. */
static void entry(int fd, const struct fuse_in *in, uint64_t id, uint32_t type)
{
    struct {
        struct fuse_entry_out entry;
        struct fuse_open_out open;
    } out;

    memset(&out, 0, sizeof(out));
    out.entry.nodeid = id;
    out.entry.generation = 1;
    attrs(&out.entry.attr, id, type);
    out.open.fh = id;
    answer(fd, in, 0, &out,
           in->opcode == FUSE_CREATE || in->opcode == FUSE_TMPFILE ? sizeof(out)
                                                                   : sizeof(out.entry));
}

/** Try to make the bind read-only while a change waits for its answer, and
 * tell init how that ended, with the bind writable again. */
static void remount(void)
{
    int rc = mount(NULL, BIND, NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL);

    told->remount = rc == 0 ? 0 : errno;
    told->changes++;
    if (rc == 0) {
        require(mount(NULL, BIND, NULL, MS_REMOUNT | MS_BIND, NULL) == 0, "writable again");
    }
}

/** Serve the change `in`, whose name or body is at `body`. */
static void serve_change(int fd, const struct fuse_in *in, const void *body)
{
    const struct fuse_setattr_in *set = body;
    struct fuse_attr_out out;

    remount();
    switch (in->opcode) {
    case FUSE_CREATE:
    case FUSE_TMPFILE:
        entry(fd, in, NODE_MADE + in->opcode, S_IFREG);
        break;
    case FUSE_MKNOD:
        entry(fd, in, NODE_MADE + in->opcode, S_IFIFO);
        break;
    case FUSE_MKDIR:
        entry(fd, in, NODE_MADE + in->opcode, S_IFDIR);
        break;
    case FUSE_SYMLINK:
        entry(fd, in, NODE_MADE + in->opcode, S_IFLNK);
        break;
    case FUSE_LINK:
        entry(fd, in, *(const uint64_t *)body, S_IFREG);
        break;
    case FUSE_SETATTR:
        memset(&out, 0, sizeof(out));
        attrs(&out.attr, in->nodeid, S_IFREG);
        out.attr.size = set->size;
        answer(fd, in, 0, &out, sizeof(out));
        break;
    default: /* UNLINK, RMDIR and RENAME */
        answer(fd, in, 0, NULL, 0);
        break;
    }
}

/** Serve the mount until it goes. The root's attributes hold for long, so
 * that the daemon's own walk to the bind asks it nothing. */
static void serve(int fd)
{
    static union {
        struct fuse_in in;
        char wire[FUSE_MESSAGE_MAX + 4096];
    } request;
    const struct fuse_in *in = &request.in;
    const char *body = request.wire + sizeof(*in);

    for (;;) {
        ssize_t bytes = read(fd, request.wire, sizeof(request));

        if (bytes < 0 && errno == ENODEV) {
            _exit(0);
        }
        require(bytes >= (ssize_t)sizeof(*in), "read a writer's request");
        switch (in->opcode) {
        case FUSE_INIT: {
            struct fuse_init_reply out;

            memset(&out, 0, sizeof(out));
            out.major = FUSE_MAJOR;
            out.minor = 38;
            out.max_write = 4096;
            answer(fd, in, 0, &out, sizeof(out));
            break;
        }
        case FUSE_GETATTR: {
            struct fuse_attr_out out;

            memset(&out, 0, sizeof(out));
            out.valid = in->nodeid == FUSE_ROOT ? 1000000 : 0;
            attrs(&out.attr, in->nodeid, type_of(in->nodeid));
            answer(fd, in, 0, &out, sizeof(out));
            break;
        }
        case FUSE_LOOKUP:
            if (body[0] && !body[1]) {
                entry(fd, in, NODE_OF(body[0]), type_of(NODE_OF(body[0])));
            } else {
                answer(fd, in, -ENOENT, NULL, 0);
            }
            break;
        case FUSE_OPEN: {
            struct fuse_open_out out;

            memset(&out, 0, sizeof(out));
            answer(fd, in, 0, &out, sizeof(out));
            break;
        }
        case FUSE_CREATE:
        case FUSE_TMPFILE:
        case FUSE_MKNOD:
        case FUSE_MKDIR:
        case FUSE_SYMLINK:
        case FUSE_LINK:
        case FUSE_UNLINK:
        case FUSE_RMDIR:
        case FUSE_RENAME:
        case FUSE_RENAME2:
        case FUSE_SETATTR:
            serve_change(fd, in, body);
            break;
        case FUSE_FORGET:
        case FUSE_BATCH_FORGET:
            break;
        case FUSE_FLUSH:
        case FUSE_RELEASE:
        case FUSE_DESTROY:
            answer(fd, in, 0, NULL, 0);
            break;
        default:
            answer(fd, in, -ENOSYS, NULL, 0);
            break;
        }
    }
}

/** Check the change `name`, which ended with `rc`: it succeeded, was sent to
 * the daemon once, and kept the bind writable meanwhile. */
static void changed(int rc, const char *name)
{
    static unsigned int before;
    char what[80];

    require(rc >= 0, name);
    require(told->changes == before + 1, name);
    before = told->changes;
    snprintf(what, sizeof(what), "no read-only remount beside %s", name);
    errno = told->remount;
    require(told->remount == EBUSY, what);
    told->remount = -1;
}

/** As `changed`, for a change that opened `fd`. */
static void opened(int fd, const char *name)
{
    changed(fd, name);
    close(fd);
}

void writers_exercise(void)
{
    char options[80];
    unsigned int changes;
    int fd, status;
    pid_t pid;

    told = mmap(NULL, sizeof(*told), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    require(told != MAP_FAILED, "memory shared with the writers' daemon");
    told->remount = -1;
    fd = open("/dev/fuse", O_RDWR);
    require(fd >= 0, "device for the writers' mount");
    snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=0,group_id=0", fd);
    require(mount("writers", PLACE, "fuse", 0, options) == 0, "the writers' mount");
    pid = fork();
    require(pid >= 0, "fork the writers' daemon");
    if (pid == 0) {
        serve(fd);
    }
    close(fd);
    require((mkdir(BIND, 0755) == 0 || errno == EEXIST) &&
                mount(PLACE, BIND, NULL, MS_BIND, NULL) == 0,
            "bind the writers' mount");

    opened(open(BIND "/new", O_CREAT | O_EXCL | O_WRONLY, 0644), "open with O_CREAT");
    opened(open(BIND, O_TMPFILE | O_WRONLY, 0644), "open with O_TMPFILE");
    changed(mknod(BIND "/fifo", S_IFIFO | 0644, 0), "mknod");
    changed(mkdir(BIND "/newdir", 0755), "mkdir");
    changed(symlink("a", BIND "/newlink"), "symlink");
    changed(link(BIND "/a", BIND "/name2"), "link");
    changed(rename(BIND "/b", BIND "/name3"), "rename");
    changed(unlink(BIND "/c"), "unlink");
    changed(rmdir(BIND "/d"), "rmdir");
    changed(truncate(BIND "/e", 1), "truncate");
    opened(open(BIND "/g", O_RDONLY | O_TRUNC), "open with O_TRUNC");

    changes = told->changes;
    require(mount(NULL, BIND, NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL) == 0,
            "a read-only remount once the changes have ended");
    require(mkdir(BIND "/late", 0755) == -1 && errno == EROFS && told->changes == changes,
            "no change through a read-only bind");
    require(umount(BIND) == 0 && umount(PLACE) == 0, "unmount the writers' mount");
    require(waitpid(pid, &status, 0) == pid && status == 0, "the writers' daemon ends");
    munmap((void *)(uintptr_t)told, sizeof(*told));
    dprintf(1, "fuse: writers of a bind passed\n");
}
