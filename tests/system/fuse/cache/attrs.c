/*
 * The attributes part of the boot of the FUSE caches: the daemon keeps
 * extended attributes and an ACL, takes a change of owner, FALLOCATE,
 * TMPFILE and MKDIR, and init checks them, the ACL from two users and from
 * a user namespace, before and after the file's owner changes. It answers a
 * GETATTR with the attributes from before a change that it then carries out,
 * after it has answered the change, and signals a process whose open makes a
 * file, or leaves the open without an answer.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#include "cache.h"

#define XATTRS        8
#define XATTR_NAME    48
#define XATTR_VALUE   256
#define FALLOC_PUNCH  0x02u
#define FALLOC_COLLAP 0x08u
#define ACL_NAME      "system.posix_acl_access"

/* One extended attribute the daemon keeps. */
struct xattr {
    uint64_t node; /* 0 for a free slot */
    char name[XATTR_NAME];
    unsigned char value[XATTR_VALUE];
    uint32_t size;
};

static struct xattr store[XATTRS];

/* The ACL init sets on "acl": the owner rw, user 1000 r, the group r
 * under a mask of r, and others nothing, in the xattr form. */
static const struct {
    uint32_t version;
    struct {
        uint16_t tag, perm;
        uint32_t id;
    } e[5];
} acl = {2, {{0x01, 6, ~0u}, {0x02, 4, 1000}, {0x04, 4, ~0u}, {0x10, 4, ~0u}, {0x20, 0, ~0u}}};

int attrs_of(uint64_t id, struct fuse_attr *a)
{
    if (id == NODE_A) {
        a->mode = 0100000 | sh->acl_mode;
        a->uid = sh->acl_uid;
        a->size = 4;
    } else if (id == NODE_T) {
        a->mode = 0100000 | sh->made_mode;
        a->nlink = 0;
    } else if (id == NODE_N) {
        a->mode = 0100644;
    } else if (id == NODE_M) {
        a->mode = 0040000 | sh->dir_mode;
        a->nlink = 2;
    } else {
        return 0;
    }
    return 1;
}

uint64_t attrs_named(const char *name)
{
    if (!strcmp(name, "acl")) {
        return NODE_A;
    }
    return 0;
}

/** The slot of `name` of `node`, or NULL. */
static struct xattr *found(uint64_t node, const char *name)
{
    int i;

    for (i = 0; i < XATTRS; i++) {
        if (store[i].node == node && !strcmp(store[i].name, name)) {
            return &store[i];
        }
    }
    return NULL;
}

/** GETXATTR and LISTXATTR: the value or the list, or its size for 0; the
 * list of "g" is ENOSYS, so that the kernel asks no more. */
static void do_getxattr(const struct fuse_in *in)
{
    const uint32_t *size = (const uint32_t *)(in + 1);
    unsigned char out[XATTRS * XATTR_NAME];
    uint32_t len = 0, reply[2] = {0, 0};
    const struct xattr *x;
    int i;

    if (in->opcode == FUSE_GETXATTR) {
        x = found(in->nodeid, (const char *)(in + 1) + 8);
        if (!x) {
            answer(in, -ENODATA, NULL, 0);
            return;
        }
        memcpy(out, x->value, x->size);
        len = x->size;
    } else if (in->nodeid == NODE_G) {
        answer(in, -ENOSYS, NULL, 0);
        return;
    } else {
        for (i = 0; i < XATTRS; i++) {
            if (store[i].node == in->nodeid) {
                memcpy(out + len, store[i].name, strlen(store[i].name) + 1);
                len += (uint32_t)strlen(store[i].name) + 1;
            }
        }
    }
    if (!size[0]) {
        reply[0] = len;
        answer(in, 0, reply, sizeof(reply));
    } else if (size[0] < len) {
        answer(in, -ERANGE, NULL, 0);
    } else {
        answer(in, 0, out, len);
    }
}

/** SETXATTR and REMOVEXATTR, with Linux's CREATE and REPLACE. */
static void do_setxattr(const struct fuse_in *in)
{
    const uint32_t *head = (const uint32_t *)(in + 1);
    const char *name = in->opcode == FUSE_SETXATTR ? (const char *)(head + 2) : (const char *)head;
    struct xattr *x = found(in->nodeid, name);
    int i;

    if (in->opcode == FUSE_REMOVEXATTR) {
        if (x) {
            x->node = 0;
        }
        answer(in, x ? 0 : -ENODATA, NULL, 0);
        return;
    }
    if ((head[1] == XATTR_CREATE && x) || (head[1] == XATTR_REPLACE && !x)) {
        answer(in, x ? -EEXIST : -ENODATA, NULL, 0);
        return;
    }
    for (i = 0; !x && i < XATTRS; i++) {
        if (!store[i].node) {
            x = &store[i];
        }
    }
    require(x && strlen(name) < XATTR_NAME && head[0] <= XATTR_VALUE, "room for an attribute");
    x->node = in->nodeid;
    snprintf(x->name, sizeof(x->name), "%s", name);
    memcpy(x->value, name + strlen(name) + 1, head[0]);
    x->size = head[0];
    answer(in, 0, NULL, 0);
}

/** SETATTR of "acl": its owner and mode change; any other node's answer
 * is its attributes as they are. */
static void do_setattr(const struct fuse_in *in)
{
    struct fuse_setattr_in set;
    struct fuse_attr_out out;
    struct fuse_entry_out e;

    memcpy(&set, in + 1, sizeof(set));
    if (in->nodeid == NODE_A && (set.valid & 0x2u)) {
        sh->acl_uid = set.uid;
    }
    if (in->nodeid == NODE_A && (set.valid & FUSE_ATTR_MODE)) {
        sh->acl_mode = set.mode & 07777u;
    }
    memset(&out, 0, sizeof(out));
    out.valid = LONG_VALID;
    entry(in->nodeid, &e);
    out.attr = e.attr;
    answer(in, 0, &out, sizeof(out));
}

/** FALLOCATE of "f": a punched hole reads as zeros. */
static void do_fallocate(const struct fuse_in *in)
{
    const uint64_t *body = (const uint64_t *)(in + 1);
    uint32_t mode;

    memcpy(&mode, body + 3, sizeof(mode));
    sh->falloc_mode = mode;
    if ((mode & FALLOC_PUNCH) && body[1] + body[2] <= FILE_SIZE) {
        memset((void *)(sh->content + body[1]), 0, body[2]);
    }
    answer(in, 0, NULL, 0);
}

/** CREATE, TMPFILE and MKDIR: record the mode, the umask and the open flags
 * asked, and answer with the new node, CREATE and TMPFILE with an open
 * handle too. CREATE of "signal" sends the process one first. CREATE of
 * "node" is ENOSYS, which stands for the rest of the mount, and MKNOD, whose
 * input begins as CREATE's does, sends the signal, but for "mute". */
static void do_make(const struct fuse_in *in)
{
    const uint32_t *body = (const uint32_t *)(in + 1);
    struct {
        struct fuse_entry_out entry;
        struct fuse_open_out open;
    } out;

    memset(&out, 0, sizeof(out));
    if (in->opcode == FUSE_CREATE && !strcmp((const char *)(body + 4), "node")) {
        answer(in, -ENOSYS, NULL, 0);
        return;
    }
    if (in->opcode == FUSE_MKNOD) {
        int mute = !strcmp((const char *)(body + 4), "mute");

        entry(mute ? NODE_U : NODE_S, &out.entry);
        require(mute || kill((pid_t)in->pid, SIGUSR1) == 0, "signal the process that makes a node");
        answer(in, 0, &out.entry, sizeof(out.entry));
        return;
    }
    if (in->opcode != FUSE_MKDIR) {
        sh->made_flags = body[0];
        sh->made_mode = body[1];
        sh->made_umask = body[2];
        entry(in->opcode == FUSE_TMPFILE ? NODE_T : NODE_N, &out.entry);
        if (in->opcode == FUSE_CREATE && !strcmp((const char *)(body + 4), "signal")) {
            entry(NODE_S, &out.entry);
            require(kill((pid_t)in->pid, SIGUSR1) == 0, "signal the process that makes a file");
        }
        out.open.fh = MADE_HANDLE;
        answer(in, 0, &out, sizeof(out));
        return;
    }
    sh->dir_mode = body[0];
    sh->dir_umask = body[1];
    entry(NODE_M, &out.entry);
    answer(in, 0, &out.entry, sizeof(out.entry));
}

int attrs_serve(const struct fuse_in *in)
{
    switch (in->opcode) {
    case FUSE_GETXATTR:
    case FUSE_LISTXATTR:
        do_getxattr(in);
        return 1;
    case FUSE_SETXATTR:
    case FUSE_REMOVEXATTR:
        do_setxattr(in);
        return 1;
    case FUSE_SETATTR:
        do_setattr(in);
        return 1;
    case FUSE_FALLOCATE:
        do_fallocate(in);
        return 1;
    case FUSE_CREATE:
    case FUSE_TMPFILE:
    case FUSE_MKDIR:
    case FUSE_MKNOD:
        do_make(in);
        return 1;
    default:
        return 0;
    }
}

int attrs_hold(const struct fuse_in *in)
{
    static union {
        struct fuse_in in;
        char wire[256];
    } change;
    static struct fuse_in asked;
    static struct fuse_attr_out before;
    struct fuse_entry_out e;

    sh->made_asked |= in->opcode == FUSE_GETATTR && in->nodeid == NODE_S;
    if (in->opcode == FUSE_OPEN && in->nodeid == NODE_U) {
        sh->muted = 1;
        return 1;
    }
    if (asked.unique) {
        answer(&asked, 0, &before, sizeof(before));
        asked.unique = 0;
    }
    if (sh->hold_change && in->opcode == sh->hold_change) {
        require(in->nodeid == NODE_G && in->len <= sizeof(change), "a change of g to hold");
        memcpy(change.wire, in, in->len);
        sh->hold_change = 0;
        sh->change_held = 1;
        return 1;
    }
    if (change.in.unique && in->opcode == FUSE_GETATTR) {
        asked = *in;
        memset(&before, 0, sizeof(before));
        before.valid = LONG_VALID;
        entry(NODE_G, &e);
        before.attr = e.attr;
        sh->changes++;
        require(attrs_serve(&change.in), "the change that was held");
        change.in.unique = 0;
        return 1;
    }
    return 0;
}

/** Run `body` in a child as user `uid`, in a user namespace of its own
 * that maps it to root when `nested`, and require that it exits 0. */
static void as_user(uint32_t uid, int nested, int (*body)(void), const char *name)
{
    char map[32];
    int status, fd;
    pid_t child = fork();

    require(child >= 0, "fork a user");
    if (!child) {
        if (setgid(uid) != 0 || setuid(uid) != 0) {
            _exit(10);
        }
        if (nested) {
            if (unshare(CLONE_NEWUSER) != 0) {
                _exit(11);
            }
            snprintf(map, sizeof(map), "0 %u 1\n", uid);
            fd = open("/proc/self/setgroups", O_WRONLY);
            if (fd < 0 || write(fd, "deny", 4) != 4) {
                _exit(12);
            }
            close(fd);
            fd = open("/proc/self/uid_map", O_WRONLY);
            if (fd < 0 || write(fd, map, strlen(map)) != (ssize_t)strlen(map)) {
                _exit(13);
            }
            close(fd);
            fd = open("/proc/self/gid_map", O_WRONLY);
            if (fd < 0 || write(fd, map, strlen(map)) != (ssize_t)strlen(map)) {
                _exit(14);
            }
            close(fd);
        }
        _exit(body());
    }
    require(waitpid(child, &status, 0) == child, "reap a user");
    if (status != 0) {
        dprintf(2, "fuse cache: %s: status %d\n", name, status);
    }
    require(status == 0, name);
}

/** Read "acl" and fail to write it. */
static int reads_only(void)
{
    char buf[8];
    int fd = open(PLACE "/acl", O_RDONLY);

    if (fd < 0 || read(fd, buf, sizeof(buf)) != 4 || memcmp(buf, "acl\n", 4)) {
        return 1;
    }
    close(fd);
    return open(PLACE "/acl", O_WRONLY) == -1 && errno == EACCES ? 0 : 2;
}

/** Fail to read "acl". */
static int refused(void)
{
    return open(PLACE "/acl", O_RDONLY) == -1 && errno == EACCES ? 0 : 1;
}

/** Read and write "acl", as its owner. */
static int owns(void)
{
    int fd = open(PLACE "/acl", O_RDWR);

    return fd >= 0 ? 0 : 1;
}

/** From a user namespace that maps user 1000 to root: read "acl" by the
 * ACL's entry for 1000, which reads as root's there, and see its owner,
 * whom the namespace does not map, as the overflow id. */
static int nested(void)
{
    unsigned char buf[sizeof(acl)];
    struct stat st;
    uint32_t id;

    if (reads_only() != 0) {
        return 1;
    }
    if (stat(PLACE "/acl", &st) != 0 || st.st_uid != 65534) {
        return 2;
    }
    if (getxattr(PLACE "/acl", ACL_NAME, buf, sizeof(buf)) != (ssize_t)sizeof(acl)) {
        return 3;
    }
    memcpy(&id, buf + 4 + 8 + 4, sizeof(id));
    return id == 0 ? 0 : 4;
}

/** Extended attributes of "f": set, read, listed, removed, and LISTXATTR
 * asked no more once the daemon answered ENOSYS. */
static void check_xattrs(void)
{
    char buf[64];
    uint32_t lists;

    require(setxattr(PLACE "/f", "user.color", "blue", 4, XATTR_CREATE) == 0 &&
                sh->ops[FUSE_SETXATTR] == 1,
            "set an attribute");
    require(setxattr(PLACE "/f", "user.color", "red", 3, XATTR_CREATE) == -1 && errno == EEXIST,
            "XATTR_CREATE of an attribute there");
    require(getxattr(PLACE "/f", "user.color", NULL, 0) == 4 &&
                getxattr(PLACE "/f", "user.color", buf, sizeof(buf)) == 4 &&
                !memcmp(buf, "blue", 4),
            "read an attribute");
    require(getxattr(PLACE "/f", "user.color", buf, 2) == -1 && errno == ERANGE,
            "ERANGE for a short buffer");
    require(listxattr(PLACE "/f", buf, sizeof(buf)) == 11 && !memcmp(buf, "user.color", 11),
            "list the attributes");
    require(removexattr(PLACE "/f", "user.color") == 0 &&
                getxattr(PLACE "/f", "user.color", buf, sizeof(buf)) == -1 && errno == ENODATA,
            "remove an attribute");
    require(getxattr(PLACE "/f", ACL_NAME, buf, sizeof(buf)) == -1 && errno == ENODATA,
            "no ACL on f");
    require(listxattr(PLACE "/g", buf, sizeof(buf)) == -1 && errno == EOPNOTSUPP,
            "ENOSYS from LISTXATTR is EOPNOTSUPP");
    lists = sh->ops[FUSE_LISTXATTR];
    require(listxattr(PLACE "/f", buf, sizeof(buf)) == -1 && errno == EOPNOTSUPP &&
                sh->ops[FUSE_LISTXATTR] == lists,
            "LISTXATTR is not asked again");
    dprintf(1, "fuse cache: extended attributes passed\n");
}

/** The ACL of "acl" from users 1000 and 1001 and from a user namespace,
 * before and after its owner changes to 1001. */
static void check_acl(void)
{
    unsigned char buf[sizeof(acl) + 8];
    uint32_t getattrs;

    sh->acl_mode = 0640;
    require(setxattr(PLACE "/acl", ACL_NAME, &acl, sizeof(acl), 0) == 0, "set an ACL");
    require(getxattr(PLACE "/acl", ACL_NAME, buf, sizeof(buf)) == (ssize_t)sizeof(acl) &&
                !memcmp(buf, &acl, sizeof(acl)),
            "read the ACL back");
    as_user(1000, 0, reads_only, "user 1000 reads by the ACL and may not write");
    as_user(1001, 0, refused, "user 1001 may not read");
    as_user(1000, 1, nested, "a user namespace reads by the ACL with its own ids");
    getattrs = sh->ops[FUSE_GETATTR];
    require(chown(PLACE "/acl", 1001, 0) == 0 && sh->acl_uid == 1001, "give acl to user 1001");
    as_user(1001, 0, owns, "user 1001 owns acl at once");
    as_user(1000, 0, reads_only, "user 1000 still reads by the ACL");
    require(sh->ops[FUSE_GETATTR] == getattrs, "the change of owner leaves the attributes kept");
    dprintf(1, "fuse cache: ACLs of two users and two namespaces across a change of owner "
               "passed\n");
}

/** An open that makes a file gives CREATE, or TMPFILE, its own flags, and
 * the handle that comes back serves that open alone: its WRITEs carry
 * O_APPEND, and those of another open of the file its own flags, through a
 * handle of its own. */
static void check_created(void)
{
    uint32_t opens = sh->ops[FUSE_OPEN];
    int fd = open(PLACE "/new", O_CREAT | O_WRONLY | O_APPEND, 0644), other;

    require(fd >= 0 && sh->ops[FUSE_CREATE] == 1 && sh->ops[FUSE_OPEN] == opens,
            "CREATE makes and opens a file");
    require((sh->made_flags & (O_ACCMODE | O_CREAT | O_EXCL | O_APPEND)) ==
                (O_WRONLY | O_CREAT | O_EXCL | O_APPEND),
            "CREATE carries the open's access mode and O_APPEND");
    require(write(fd, "a", 1) == 1 && sh->write_handle == MADE_HANDLE &&
                (sh->write_flags & (O_ACCMODE | O_APPEND)) == (O_WRONLY | O_APPEND),
            "a WRITE of the new file carries O_APPEND");
    other = open(PLACE "/new", O_RDWR);
    require(other >= 0 && sh->ops[FUSE_OPEN] == opens + 1 && pwrite(other, "b", 1, 0) == 1 &&
                sh->write_handle == NODE_N && !(sh->write_flags & O_APPEND),
            "another open has a handle and flags of its own");
    require(close(other) == 0 && close(fd) == 0, "close the new file");
    fd = open(PLACE, O_TMPFILE | O_EXCL | O_RDWR | O_APPEND, 0600);
    require(fd >= 0 && (sh->made_flags & O_APPEND) && (sh->made_flags & O_EXCL) &&
                (sh->made_flags & O_TMPFILE) == O_TMPFILE,
            "TMPFILE carries O_APPEND and O_EXCL");
    close(fd);
    dprintf(1, "fuse cache: the flags of an open that makes a file passed\n");
}

/** O_TMPFILE and mkdir carry the mode less the umask, and the umask;
 * fallocate punches a hole the cache forgets, and a mode FALLOCATE does
 * not carry is EOPNOTSUPP. */
static void check_files(void)
{
    unsigned char buf[4096];
    uint32_t reads, fallocates;
    int fd;

    umask(022);
    fd = open(PLACE, O_TMPFILE | O_RDWR, 0666);
    require(fd >= 0 && sh->made_mode == 0100644 && sh->made_umask == 022,
            "O_TMPFILE asks TMPFILE with the umask");
    close(fd);
    require(mkdir(PLACE "/m", 0777) == 0 && sh->dir_mode == 0755 && sh->dir_umask == 022,
            "mkdir asks MKDIR with the umask");
    fd = open(PLACE "/f", O_RDWR);
    require(fd >= 0, "open f to punch a hole");
    read_at(fd, buf, 4096, 0, "read a page to keep");
    reads = sh->ops[FUSE_READ];
    require(fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, 4096) == 0 &&
                sh->falloc_mode == (FALLOC_PUNCH | 1u),
            "punch a hole");
    read_at(fd, buf, 4096, 0, "read the hole");
    require(buf[0] == 0 && buf[4095] == 0 && served(buf, 0, 4096) && sh->ops[FUSE_READ] > reads,
            "a punched hole drops the kept page");
    fallocates = sh->ops[FUSE_FALLOCATE];
    require(fallocate(fd, FALLOC_COLLAP, 0, 4096) == -1 && errno == EOPNOTSUPP &&
                sh->ops[FUSE_FALLOCATE] == fallocates,
            "a mode FALLOCATE does not carry");
    close(fd);
    dprintf(1, "fuse cache: O_TMPFILE, the umask and fallocate passed\n");
}

/** Have another process ask for the attributes of "g", open as `fd`, while
 * the daemon has yet to carry out a change of the kind `op`, fallocate's or
 * setxattr's, and get the answer after the change's: fstat then gives the
 * attributes the change left. */
static void changed_beside(int fd, uint32_t op, const char *name)
{
    struct stat st;
    int status, rc;
    pid_t child;

    sh->change_held = 0;
    sh->hold_change = op;
    child = fork();
    require(child >= 0, "fork a process that asks");
    if (!child) {
        while (!sh->change_held) {
            usleep(1000);
        }
        _exit(fstat(fd, &st) == 0 ? 0 : 1);
    }
    rc = op == FUSE_FALLOCATE ? fallocate(fd, 0, 0, 4) : fsetxattr(fd, "user.late", "x", 1, 0);
    require(rc == 0, name);
    settle();
    require(waitpid(child, &status, 0) == child && status == 0, "the fstat beside a change");
    require(fstat(fd, &st) == 0 && st.st_ctime == (time_t)sh->changes, name);
}

/** An answer of GETATTR that the daemon gave before a change and that comes
 * after the change's own does not replace the attributes. */
static void check_older(void)
{
    int fd = open(PLACE "/g", O_RDWR);

    require(fd >= 0, "open g to change it");
    changed_beside(fd, FUSE_FALLOCATE, "the attributes after a fallocate");
    changed_beside(fd, FUSE_SETXATTR, "the attributes after a setxattr");
    close(fd);
    dprintf(1, "fuse cache: attributes from before a change passed\n");
}

static volatile sig_atomic_t signals;

/** Count a signal. */
static void on_signal(int number)
{
    (void)number;
    signals++;
}

/** An open that makes the file `path` as a signal comes succeeds: the caller
 * could not make it again with O_EXCL. */
static void made_signalled(const char *path, const char *name)
{
    int fd;

    signals = 0;
    fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    require(fd >= 0, name);
    require(signals == 1, "the signal came");
    close(fd);
}

/** An open that has made its file with MKNOD and waits for the answer to its
 * OPEN, which the daemon never gives, goes on past a signal with a handler and
 * ends by SIGKILL. */
static void made_killed(void)
{
    int status;
    pid_t child = fork();

    require(child >= 0, "fork a process that makes a file");
    if (!child) {
        (void)open(PLACE "/mute", O_CREAT | O_EXCL | O_WRONLY, 0600);
        _exit(2);
    }
    while (!sh->muted) {
        usleep(1000);
    }
    require(kill(child, SIGUSR1) == 0, "signal a process whose open waits");
    settle();
    require(kill(child, SIGKILL) == 0 && waitpid(child, &status, 0) == child, "kill it");
    require(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "SIGKILL ends the open's wait");
}

/** No signal but SIGKILL ends an open that has made its file, with CREATE and,
 * last here since a daemon without CREATE is asked for none again, with MKNOD
 * and OPEN. The file's attributes stand for no time, and yet the open asks for
 * none beside those that came with the file, as on Linux. */
static void check_signalled(void)
{
    struct sigaction act;

    memset(&act, 0, sizeof(act));
    act.sa_handler = on_signal;
    require(sigaction(SIGUSR1, &act, NULL) == 0, "take a signal");
    made_signalled(PLACE "/signal", "an open that a signal meets makes its file");
    made_signalled(PLACE "/node", "an open that a signal meets makes its file with MKNOD");
    require(!sh->made_asked, "a made file's attributes are not asked for");
    made_killed();
    dprintf(1, "fuse cache: a signal while an open makes its file passed\n");
}

void check_attrs(void)
{
    check_xattrs();
    check_acl();
    check_files();
    check_created();
    check_older();
    check_signalled();
}
