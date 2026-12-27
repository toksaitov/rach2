/*
 * Mount a FUSE file system as an ordinary user, through a helper that does
 * what fusermount3 does, and serve it from a backing directory as libfuse's
 * passthrough example does: each reply goes by writev, requests are read by
 * read and readv in turn, and the daemon walks its backing paths while the
 * kernel waits for it to create and rename. With default_permissions it
 * serves CREATE, and only mknod(2) sends MKNOD; without, it refuses CREATE,
 * so that every file comes by MKNOD, and judges with ACCESS who enters a
 * directory.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/fsuid.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include "check.h"
#include "wire.h"

/* The parts of Linux's <linux/loop.h> used here, which musl lacks. */
#define LOOP_SET_FD       0x4C00
#define LOOP_CLR_FD       0x4C01
#define LOOP_CTL_GET_FREE 0x4C82

#define USER          1000
#define BACK          "/b"
#define HOME          "/u"
#define POINT         "/u/m"
#define NODES         128
#define NAME_ROOM     256
#define UMOUNT_UNUSED 0x80000000
#define MADE_FH       7u
#define MOUNTS_HEAD   "passthru " POINT " fuse.passthru "

/* The path below BACK of each node the daemon has named, by node ID; the
 * root, ID 1, has the empty path. */
static char paths[NODES][NAME_ROOM];
static unsigned int nodes = 2;

/* How often the daemon has refused a request that the kernel must not send
 * again once refused. */
static unsigned int refused_open, refused_opendir, refused_flush, refused_create, refused_access;

/* Whether the daemon serves CREATE, or refuses it so that the kernel makes
 * files with MKNOD. */
static int serve_create;

/* The pipe on which the daemon tells init that it holds a read it will not
 * answer. */
static int hung[2] = {-1, -1};

typedef void handler(int fd, const struct fuse_in *in, size_t bytes);

/** Reply by writev with the header and the body as two elements, as
 * libfuse's fuse_send_msg does; an error carries no body. */
static void answer(int fd, const struct fuse_in *in, int error, const void *body, uint32_t len)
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
    require(writev(fd, iov, 2) == (ssize_t)out.len, "reply by writev");
}

/** The backing path of `rel` into `out`. */
static void backing(char *out, const char *rel)
{
    snprintf(out, NAME_ROOM + 8, BACK "%s%s", rel[0] ? "/" : "", rel);
}

/** The path below BACK of the entry `name` of the node `parent`. */
static void child(char *out, uint64_t parent, const char *name)
{
    require(parent >= 1 && parent < nodes, "request names a known node");
    snprintf(out, NAME_ROOM, "%s%s%s", paths[parent], paths[parent][0] ? "/" : "", name);
}

/** The node ID of the path `rel`, made on its first use. */
static uint64_t node_of(const char *rel)
{
    unsigned int i;

    for (i = 1; i < nodes; i++) {
        if (strcmp(paths[i], rel) == 0) {
            return i;
        }
    }
    require(nodes < NODES, "room in the node table");
    snprintf(paths[nodes], NAME_ROOM, "%s", rel);
    return nodes++;
}

/** The path of the node a request names. */
static const char *node_path(const struct fuse_in *in)
{
    require(in->nodeid >= 1 && in->nodeid < nodes, "request names a known node");
    return paths[in->nodeid];
}

/** Read the backing file's attributes into `a`: 0 or -errno. A file named
 * "locked" shows no permission bits, so that the two policies differ. */
static int attrs(const char *rel, struct fuse_attr *a)
{
    char full[NAME_ROOM + 8];
    const char *leaf = strrchr(rel, '/');
    struct stat st;

    backing(full, rel);
    if (lstat(full, &st) != 0) {
        return -errno;
    }
    memset(a, 0, sizeof(*a));
    a->ino = st.st_ino;
    a->size = (uint64_t)st.st_size;
    a->blocks = (uint64_t)st.st_blocks;
    a->atime = (uint64_t)st.st_atime;
    a->mtime = (uint64_t)st.st_mtime;
    a->ctime = (uint64_t)st.st_ctime;
    a->mode = st.st_mode;
    a->nlink = (uint32_t)st.st_nlink;
    a->uid = st.st_uid;
    a->gid = st.st_gid;
    a->blksize = (uint32_t)st.st_blksize;
    if (strcmp(leaf ? leaf + 1 : rel, "locked") == 0) {
        a->mode &= S_IFMT;
    }
    return 0;
}

/** Answer with the entry of `rel`, or the error of reading it. */
static void entry(int fd, const struct fuse_in *in, const char *rel)
{
    struct fuse_entry_out out;
    int rc;

    memset(&out, 0, sizeof(out));
    rc = attrs(rel, &out.attr);
    if (rc == 0) {
        out.nodeid = node_of(rel);
        out.generation = 1;
    }
    answer(fd, in, rc, &out, sizeof(out));
}

/** Answer 0 or the errno of a backing call that returned `rc`. */
static void answer_rc(int fd, const struct fuse_in *in, int rc)
{
    answer(fd, in, rc == 0 ? 0 : -errno, NULL, 0);
}

/** The NUL-terminated name at `at` bytes into the body of `in`. */
static const char *name_at(const struct fuse_in *in, size_t bytes, size_t at)
{
    const char *name = (const char *)(in + 1) + at;

    require(sizeof(*in) + at < bytes && memchr(name, 0, bytes - sizeof(*in) - at) != NULL,
            "name ends in the request");
    return name;
}

/** INIT: minor 31, big writes if offered, and a write size the kernel cuts. */
static void do_init(int fd, const struct fuse_in *in, size_t bytes)
{
    struct fuse_init_in init;
    struct fuse_init_reply out;

    require(bytes >= sizeof(*in) + 16, "INIT body");
    memset(&init, 0, sizeof(init));
    memcpy(&init, in + 1, bytes - sizeof(*in) < sizeof(init) ? bytes - sizeof(*in) : sizeof(init));
    require(init.major == FUSE_MAJOR && init.minor >= 31, "INIT offers a current minor");
    memset(&out, 0, sizeof(out));
    out.major = FUSE_MAJOR;
    out.minor = 31;
    out.max_readahead = init.max_readahead;
    out.flags = init.flags & FUSE_BIG_WRITES;
    out.max_write = 131072;
    out.time_gran = 1;
    answer(fd, in, 0, &out, sizeof(out));
}

/** LOOKUP of a name in a directory: its entry, or the backing error. */
static void do_lookup(int fd, const struct fuse_in *in, size_t bytes)
{
    char rel[NAME_ROOM];

    child(rel, in->nodeid, name_at(in, bytes, 0));
    entry(fd, in, rel);
}

/** GETATTR of a node from its backing file. A directory named "kept" is
 * answered for once it is removed too, with no links, as by a daemon that has
 * it open. */
static void do_getattr(int fd, const struct fuse_in *in, size_t bytes)
{
    struct fuse_attr_out out;
    int rc;

    (void)bytes;
    memset(&out, 0, sizeof(out));
    rc = attrs(node_path(in), &out.attr);
    if (rc == -ENOENT && strcmp(node_path(in), "kept") == 0) {
        out.attr.ino = in->nodeid;
        out.attr.mode = S_IFDIR | 0755;
        rc = 0;
    }
    answer(fd, in, rc, &out, sizeof(out));
}

/** SETATTR of the size and the mode; the times the kernel sends with a
 * truncation are taken as the backing call sets them. */
static void do_setattr(int fd, const struct fuse_in *in, size_t bytes)
{
    struct fuse_setattr_in set;
    struct fuse_attr_out out;
    char full[NAME_ROOM + 8];
    int rc = 0;

    require(bytes == sizeof(*in) + sizeof(set), "SETATTR body");
    memcpy(&set, in + 1, sizeof(set));
    backing(full, node_path(in));
    if ((set.valid & FUSE_ATTR_SIZE) && truncate(full, (off_t)set.size) != 0) {
        rc = -errno;
    }
    if (!rc && (set.valid & FUSE_ATTR_MODE) && chmod(full, set.mode & 07777) != 0) {
        rc = -errno;
    }
    memset(&out, 0, sizeof(out));
    if (!rc) {
        rc = attrs(node_path(in), &out.attr);
    }
    answer(fd, in, rc, &out, sizeof(out));
}

/** MKNOD of a regular file, which the kernel sends for mknod(2), and for
 * open with O_CREAT once CREATE is refused, from the user whose request it
 * is. Making the file walks BACK while the client's creation waits. */
static void do_mknod(int fd, const struct fuse_in *in, size_t bytes)
{
    struct fuse_mknod_in mk;
    char rel[NAME_ROOM], full[NAME_ROOM + 8];
    int made;

    require(bytes > sizeof(*in) + sizeof(mk), "MKNOD body");
    memcpy(&mk, in + 1, sizeof(mk));
    require(S_ISREG(mk.mode) && in->uid == USER && in->gid == USER, "MKNOD of a file by the user");
    child(rel, in->nodeid, name_at(in, bytes, sizeof(mk)));
    require(!serve_create || strcmp(rel, "n") == 0, "MKNOD for an open only after CREATE failed");
    backing(full, rel);
    made = open(full, O_CREAT | O_EXCL | O_WRONLY, mk.mode & 07777);
    if (made < 0) {
        answer(fd, in, -errno, NULL, 0);
        return;
    }
    close(made);
    entry(fd, in, rel);
}

/** MKDIR of a directory with the mode the kernel sends. */
static void do_mkdir(int fd, const struct fuse_in *in, size_t bytes)
{
    struct fuse_mkdir_in mk;
    char rel[NAME_ROOM], full[NAME_ROOM + 8];

    require(bytes > sizeof(*in) + sizeof(mk), "MKDIR body");
    memcpy(&mk, in + 1, sizeof(mk));
    child(rel, in->nodeid, name_at(in, bytes, sizeof(mk)));
    backing(full, rel);
    if (mkdir(full, mk.mode & 07777) != 0) {
        answer(fd, in, -errno, NULL, 0);
        return;
    }
    entry(fd, in, rel);
}

/** UNLINK and RMDIR of a name of a directory. */
static void do_remove(int fd, const struct fuse_in *in, size_t bytes)
{
    char rel[NAME_ROOM], full[NAME_ROOM + 8];

    child(rel, in->nodeid, name_at(in, bytes, 0));
    backing(full, rel);
    answer_rc(fd, in, in->opcode == FUSE_RMDIR ? rmdir(full) : unlink(full));
}

/** Give every node at or below `from` its path below `to`. */
static void retarget(const char *from, const char *to)
{
    size_t n = strlen(from);
    char moved[NAME_ROOM];
    unsigned int i;

    for (i = 2; i < nodes; i++) {
        if (strncmp(paths[i], from, n) == 0 && (paths[i][n] == '\0' || paths[i][n] == '/')) {
            snprintf(moved, sizeof(moved), "%s%s", to, paths[i] + n);
            snprintf(paths[i], NAME_ROOM, "%s", moved);
        }
    }
}

/** RENAME and RENAME2 without flags: the backing rename walks both
 * paths while the client's rename waits. */
static void do_rename(int fd, const struct fuse_in *in, size_t bytes)
{
    struct fuse_rename2_in rn;
    size_t head = in->opcode == FUSE_RENAME2 ? sizeof(rn) : sizeof(uint64_t);
    char from[NAME_ROOM], to[NAME_ROOM], a[NAME_ROOM + 8], b[NAME_ROOM + 8];
    const char *old;

    require(bytes > sizeof(*in) + head, "RENAME body");
    memset(&rn, 0, sizeof(rn));
    memcpy(&rn, in + 1, head);
    require(rn.flags == 0, "rename without flags");
    old = name_at(in, bytes, head);
    child(from, in->nodeid, old);
    child(to, rn.newdir, name_at(in, bytes, head + strlen(old) + 1));
    backing(a, from);
    backing(b, to);
    if (rename(a, b) != 0) {
        answer(fd, in, -errno, NULL, 0);
        return;
    }
    retarget(from, to);
    answer(fd, in, 0, NULL, 0);
}

/** LINK of a known node under a new name. */
static void do_link(int fd, const struct fuse_in *in, size_t bytes)
{
    uint64_t old;
    char rel[NAME_ROOM], a[NAME_ROOM + 8], b[NAME_ROOM + 8];

    require(bytes > sizeof(*in) + sizeof(old), "LINK body");
    memcpy(&old, in + 1, sizeof(old));
    require(old >= 1 && old < nodes, "LINK of a known node");
    child(rel, in->nodeid, name_at(in, bytes, sizeof(old)));
    backing(a, paths[old]);
    backing(b, rel);
    if (link(a, b) != 0) {
        answer(fd, in, -errno, NULL, 0);
        return;
    }
    entry(fd, in, rel);
}

/** SYMLINK of a name to the target that follows it in the request. */
static void do_symlink(int fd, const struct fuse_in *in, size_t bytes)
{
    const char *name = name_at(in, bytes, 0);
    const char *target = name_at(in, bytes, strlen(name) + 1);
    char rel[NAME_ROOM], full[NAME_ROOM + 8];

    child(rel, in->nodeid, name);
    backing(full, rel);
    if (symlink(target, full) != 0) {
        answer(fd, in, -errno, NULL, 0);
        return;
    }
    entry(fd, in, rel);
}

/** READLINK of a symbolic link, with no terminating NUL. */
static void do_readlink(int fd, const struct fuse_in *in, size_t bytes)
{
    char full[NAME_ROOM + 8], target[NAME_ROOM];
    ssize_t n;

    (void)bytes;
    backing(full, node_path(in));
    n = readlink(full, target, sizeof(target));
    answer(fd, in, n < 0 ? -errno : 0, target, n < 0 ? 0 : (uint32_t)n);
}

/** CREATE of a regular file by the user, which the kernel sends with the
 * open's O_WRONLY, O_CREAT and O_EXCL: the daemon makes the backing file,
 * walking BACK while the client's creation waits, and answers its entry and
 * the handle MADE_FH. A daemon that does not serve it refuses it once. */
static void do_create(int fd, const struct fuse_in *in, size_t bytes)
{
    struct fuse_create_in cr;
    struct {
        struct fuse_entry_out entry;
        struct fuse_open_out open;
    } out;
    char rel[NAME_ROOM], full[NAME_ROOM + 8];
    int made;

    if (!serve_create) {
        require(++refused_create == 1, "a refused CREATE is not sent again");
        answer(fd, in, -ENOSYS, NULL, 0);
        return;
    }
    require(bytes > sizeof(*in) + sizeof(cr), "CREATE body");
    memcpy(&cr, in + 1, sizeof(cr));
    require(S_ISREG(cr.mode) && in->uid == USER &&
                (cr.flags & (O_ACCMODE | O_CREAT | O_EXCL)) == (O_WRONLY | O_CREAT | O_EXCL),
            "CREATE of a new file by the user");
    child(rel, in->nodeid, name_at(in, bytes, sizeof(cr)));
    backing(full, rel);
    made = open(full, O_CREAT | O_EXCL | O_RDWR, cr.mode & 07777);
    if (made < 0) {
        answer(fd, in, -errno, NULL, 0);
        return;
    }
    close(made);
    memset(&out, 0, sizeof(out));
    require(attrs(rel, &out.entry.attr) == 0, "attributes of the new file");
    out.entry.nodeid = node_of(rel);
    out.entry.generation = 1;
    out.open.fh = MADE_FH;
    answer(fd, in, 0, &out, sizeof(out));
}

/** RELEASE of a handle CREATE opened, the only handles there are. One that
 * no open took is sent without waiting for the reply, which the kernel then
 * refuses with ENOENT, as libfuse expects of an interrupted request. */
static void do_release(int fd, const struct fuse_in *in, size_t bytes)
{
    struct fuse_release_in rel;
    struct fuse_out out;

    require(bytes == sizeof(*in) + sizeof(rel), "RELEASE body");
    memcpy(&rel, in + 1, sizeof(rel));
    require(serve_create && rel.fh == MADE_FH, "release of CREATE's handle");
    out.len = sizeof(out);
    out.error = 0;
    out.unique = in->unique;
    require(write(fd, &out, sizeof(out)) == (ssize_t)sizeof(out) || errno == ENOENT,
            "reply to RELEASE");
}

/** OPEN, OPENDIR and FLUSH are refused with ENOSYS, as a libfuse daemon
 * with FUSE_CAP_NO_OPEN_SUPPORT does; the kernel must not ask again. */
static void do_refuse(int fd, const struct fuse_in *in, size_t bytes)
{
    unsigned int *count = in->opcode == FUSE_OPEN      ? &refused_open
                          : in->opcode == FUSE_OPENDIR ? &refused_opendir
                          : in->opcode == FUSE_CREATE  ? &refused_create
                                                       : &refused_flush;

    (void)bytes;
    require(++*count == 1, "a refused request is not sent again");
    answer(fd, in, -ENOSYS, NULL, 0);
}

/** The body of a READ, WRITE or READDIR, which names no handle, since
 * the daemon opened none. */
static struct fuse_io_in io_of(const struct fuse_in *in, size_t bytes)
{
    struct fuse_io_in io;

    require(bytes >= sizeof(*in) + sizeof(io), "I/O body");
    memcpy(&io, in + 1, sizeof(io));
    require(io.fh == 0 || io.fh == MADE_FH, "no handle after a refused open but CREATE's");
    return io;
}

/** READ through the backing path; a file named "hang" gets no answer, so
 * that a client waits until the connection ends, and init hears of it. */
static void do_read(int fd, const struct fuse_in *in, size_t bytes)
{
    static char data[FUSE_MESSAGE_MAX];
    struct fuse_io_in io = io_of(in, bytes);
    const char *rel = node_path(in);
    const char *leaf = strrchr(rel, '/');
    char full[NAME_ROOM + 8];
    ssize_t n = -1;
    int file;

    if (strcmp(leaf ? leaf + 1 : rel, "hang") == 0) {
        require(write(hung[1], "h", 1) == 1, "tell init a read hangs");
        return;
    }
    backing(full, rel);
    file = open(full, O_RDONLY);
    if (file >= 0) {
        n = pread(file, data, io.size < sizeof(data) ? io.size : sizeof(data), (off_t)io.offset);
        close(file);
    }
    answer(fd, in, n < 0 ? -errno : 0, data, n < 0 ? 0 : (uint32_t)n);
}

/** WRITE through the backing path, answering the count written. */
static void do_write(int fd, const struct fuse_in *in, size_t bytes)
{
    struct fuse_io_in io = io_of(in, bytes);
    char full[NAME_ROOM + 8];
    uint32_t out[2] = {0, 0};
    ssize_t n = -1;
    int file;

    require(bytes == sizeof(*in) + sizeof(io) + io.size, "WRITE carries its bytes");
    backing(full, node_path(in));
    file = open(full, O_WRONLY);
    if (file >= 0) {
        n = pwrite(file, (const char *)(in + 1) + sizeof(io), io.size, (off_t)io.offset);
        close(file);
    }
    out[0] = n < 0 ? 0 : (uint32_t)n;
    answer(fd, in, n < 0 ? -errno : 0, out, sizeof(out));
}

/** READDIR from the cookie the kernel gives, the index of the next entry,
 * with as many records as fit the size asked. */
static void do_readdir(int fd, const struct fuse_in *in, size_t bytes)
{
    static char out[4096];
    struct fuse_io_in io = io_of(in, bytes);
    char full[NAME_ROOM + 8];
    struct dirent *ent;
    uint64_t index = 0;
    uint32_t used = 0;
    DIR *dir;

    backing(full, node_path(in));
    dir = opendir(full);
    if (!dir) {
        answer(fd, in, -errno, NULL, 0);
        return;
    }
    while ((ent = readdir(dir)) != NULL) {
        struct fuse_dirent de;
        uint32_t len = (uint32_t)strlen(ent->d_name);
        uint32_t room = (uint32_t)(sizeof(de) + len + 7) & ~7u;

        if (index++ < io.offset) {
            continue;
        }
        if (used + room > io.size || used + room > sizeof(out)) {
            break;
        }
        memset(out + used, 0, room);
        de.ino = ent->d_ino;
        de.off = index;
        de.namelen = len;
        de.type = ent->d_type;
        memcpy(out + used, &de, sizeof(de));
        memcpy(out + used + sizeof(de), ent->d_name, len);
        used += room;
    }
    closedir(dir);
    answer(fd, in, 0, out, used);
}

/** STATFS from the backing tmpfs; the kernel reports its own type. */
static void do_statfs(int fd, const struct fuse_in *in, size_t bytes)
{
    struct fuse_statfs_out out;
    struct statfs fs;

    (void)bytes;
    memset(&out, 0, sizeof(out));
    if (statfs(BACK, &fs) != 0) {
        answer(fd, in, -errno, NULL, 0);
        return;
    }
    out.blocks = fs.f_blocks;
    out.bfree = fs.f_bfree;
    out.bavail = fs.f_bavail;
    out.files = fs.f_files;
    out.ffree = fs.f_ffree;
    out.bsize = (uint32_t)fs.f_bsize;
    out.namelen = (uint32_t)fs.f_namelen;
    out.frsize = (uint32_t)fs.f_frsize;
    answer(fd, in, 0, &out, sizeof(out));
}

/** Requests that take no answer. */
static void do_nothing(int fd, const struct fuse_in *in, size_t bytes)
{
    (void)fd;
    (void)in;
    (void)bytes;
}

/** ACCESS, which the kernel sends, without default_permissions alone, for
 * access(2), chdir(2) and fchdir(2). The directory "shut" is closed to all, in
 * spite of its mode, and that of "unasked" is ENOSYS, after which the kernel
 * must not ask again. A directory that was removed is ENOENT, but for "kept".
 */
static void do_access(int fd, const struct fuse_in *in, size_t bytes)
{
    struct fuse_access_in ask;
    struct fuse_attr attr;
    const char *rel = node_path(in);
    int rc;

    require(bytes == sizeof(*in) + sizeof(ask), "ACCESS body");
    memcpy(&ask, in + 1, sizeof(ask));
    require(!serve_create && ask.mask == X_OK && in->uid == USER && in->gid == USER,
            "ACCESS of the user where the daemon judges");
    require(!refused_access, "a refused ACCESS is not sent again");
    rc = strcmp(rel, "shut") == 0 ? -EACCES : strcmp(rel, "kept") == 0 ? 0 : attrs(rel, &attr);
    if (strcmp(rel, "unasked") == 0) {
        refused_access = 1;
        rc = -ENOSYS;
    }
    answer(fd, in, rc, NULL, 0);
}

/** Refuse a request this daemon does not serve with ENOSYS. */
static void do_enosys(int fd, const struct fuse_in *in, size_t bytes)
{
    (void)bytes;
    answer(fd, in, -ENOSYS, NULL, 0);
}

/** A request the kernel must not send to this daemon. */
static void do_unexpected(int fd, const struct fuse_in *in, size_t bytes)
{
    (void)fd;
    (void)bytes;
    dprintf(2, "fuse: unexpected request %u\n", in->opcode);
    errno = EPROTO;
    require(0, "no release or other unexpected request");
}

/** The handler of each request this daemon takes, by opcode. */
static handler *handler_of(uint32_t op)
{
    static handler *const table[] = {
        do_enosys,  do_lookup,     do_nothing, do_getattr, do_setattr, do_readlink, do_symlink,
        do_enosys,  do_mknod,      do_mkdir,   do_remove,  do_remove,  do_rename,   do_link,
        do_refuse,  do_read,       do_write,   do_statfs,  do_release, do_enosys,   do_enosys,
        do_enosys,  do_enosys,     do_enosys,  do_enosys,  do_refuse,  do_init,     do_refuse,
        do_readdir, do_unexpected, do_enosys,  do_enosys,  do_enosys,  do_enosys,   do_access,
        do_create,  do_nothing,    do_enosys,  do_enosys,  do_enosys,  do_enosys,   do_enosys,
        do_nothing, do_enosys,     do_enosys,  do_rename};

    return op < sizeof(table) / sizeof(table[0]) ? table[op] : do_enosys;
}

/** Serve requests until the connection ends, when read gives ENODEV. */
static void serve(int fd)
{
    static union {
        struct fuse_in in;
        char wire[FUSE_MESSAGE_MAX + 4096];
    } request;
    unsigned int count = 0;

    for (;;) {
        struct iovec iov[2];
        ssize_t bytes;

        if (count++ & 1) {
            iov[0].iov_base = request.wire;
            iov[0].iov_len = sizeof(request.in);
            iov[1].iov_base = request.wire + sizeof(request.in);
            iov[1].iov_len = sizeof(request) - sizeof(request.in);
            bytes = readv(fd, iov, 2);
        } else {
            bytes = read(fd, request.wire, sizeof(request));
        }
        if (bytes < 0 && errno == ENODEV) {
            _exit(0);
        }
        require(bytes >= (ssize_t)sizeof(request.in) && request.in.len == (size_t)bytes,
                "read a whole request");
        handler_of(request.in.opcode)(fd, &request.in, (size_t)bytes);
    }
}

/** Take the identity of a set-user-ID root program run by the user, as
 * fusermount3 has it. */
static void become_helper(void)
{
    require(setresgid(USER, USER, USER) == 0 && setresuid(USER, 0, 0) == 0,
            "become a set-user-ID helper");
}

/** Do what fusermount3 does to mount: open the device and check the mount
 * point as the user, then mount on "." as root, and send the device back. */
static void helper_mount(int channel, int policy)
{
    struct statfs fs;
    struct stat st;
    char options[128];
    int fd;

    become_helper();
    setfsuid(USER);
    setfsgid(USER);
    fd = open("/dev/fuse", O_RDWR | O_CLOEXEC);
    require(fd >= 0, "open the device as the user");
    require(chdir(POINT) == 0 && lstat(".", &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == USER,
            "check the mount point as the user");
    require(access(".", W_OK) == 0 && statfs(".", &fs) == 0, "user may write the mount point");
    setfsuid(0);
    setfsgid(0);
    snprintf(options, sizeof(options), "%sfd=%d,rootmode=40000,user_id=%d,group_id=%d",
             policy ? "default_permissions,allow_other," : "", fd, USER, USER);
    require(mount("passthru", ".", "fuse.passthru", MS_NOSUID | MS_NODEV, options) == 0,
            "mount on . through the helper");
    pass_descriptor(channel, fd, 0);
    _exit(0);
}

/** Do what fusermount3 -u does: check that the kernel takes
 * UMOUNT_NOFOLLOW, then unmount "m" from its parent with it and `flags`,
 * expecting `error`, 0 for success. */
static void helper_unmount(int flags, int error)
{
    int status, rc;
    pid_t child_pid = fork();

    require(child_pid >= 0, "fork the unmount helper");
    if (child_pid == 0) {
        become_helper();
        require(umount2("", (int)UMOUNT_UNUSED) == -1 && errno == EINVAL, "refuse an unknown flag");
        require(umount2("", UMOUNT_NOFOLLOW) == -1 && errno == ENOENT, "take UMOUNT_NOFOLLOW");
        require(chdir(HOME) == 0, "go to the mount point's parent");
        rc = umount2("m", flags | UMOUNT_NOFOLLOW);
        require(error ? rc == -1 && errno == error : rc == 0, "unmount as fusermount3 -u");
        _exit(0);
    }
    require(waitpid(child_pid, &status, 0) == child_pid && status == 0, "reap the unmount helper");
}

/** The daemon's process: have the helper mount, find that the user may
 * not mount alone, tell init the mount is up, and serve it as the user. */
static void daemon_side(int ready, int policy)
{
    int pair[2], fd, status;
    pid_t helper;

    require(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0, "helper socket");
    helper = fork();
    require(helper >= 0, "fork the mount helper");
    if (helper == 0) {
        close(pair[0]);
        helper_mount(pair[1], policy);
    }
    close(pair[1]);
    serve_create = policy;
    require(setgid(USER) == 0 && setuid(USER) == 0, "daemon runs as the user");
    require(mount("x", POINT, "fuse", 0, "fd=0,rootmode=40000,user_id=1000,group_id=1000") == -1 &&
                errno == EPERM,
            "an ordinary user may not mount alone");
    fd = pass_descriptor(pair[0], -1, 1);
    require(waitpid(helper, &status, 0) == helper && status == 0, "helper mounted");
    require(write(ready, "r", 1) == 1, "tell init the mount is up");
    close(ready);
    serve(fd);
}

/** Make, move, list, link and remove files as the user. */
static void client_names(void)
{
    char buf[16];
    struct stat st;
    DIR *dir;
    struct dirent *ent;
    int fd, found = 0;

    require(stat(POINT, &st) == 0 && S_ISDIR(st.st_mode), "stat the root");
    fd = open(POINT "/a", O_CREAT | O_EXCL | O_WRONLY, 0644);
    require(fd >= 0, "create while the daemon walks its backing path");
    require(write(fd, "hello", 5) == 5, "write through a handle the daemon never opened");
    require(close(fd) == 0, "close after a refused flush");
    require(stat(POINT "/a", &st) == 0 && st.st_size == 5 && st.st_uid == USER, "new attributes");
    fd = open(POINT "/a", O_RDONLY);
    require(fd >= 0 && read(fd, buf, sizeof(buf)) == 5 && !memcmp(buf, "hello", 5), "read back");
    close(fd);
    require(mkdir(POINT "/d", 0755) == 0, "mkdir");
    require(rename(POINT "/a", POINT "/d/b") == 0, "rename while the daemon walks both paths");
    require(stat(POINT "/a", &st) == -1 && errno == ENOENT, "the old name is gone");
    require(stat(POINT "/d/b", &st) == 0 && st.st_size == 5, "the new name");
    dir = opendir(POINT "/d");
    require(dir != NULL, "open a directory the daemon never opened");
    while ((ent = readdir(dir)) != NULL) {
        found += strcmp(ent->d_name, "b") == 0;
    }
    closedir(dir);
    require(found == 1, "list the moved file");
    require(symlink("b", POINT "/d/l") == 0, "symlink");
    require(readlink(POINT "/d/l", buf, sizeof(buf)) == 1 && buf[0] == 'b', "readlink");
    require(link(POINT "/d/b", POINT "/d/h") == 0 && stat(POINT "/d/h", &st) == 0 &&
                st.st_nlink == 2,
            "hard link");
    fd = open(POINT "/d/h", O_WRONLY);
    require(fd >= 0 && ftruncate(fd, 2) == 0 && close(fd) == 0, "truncate through a handle");
    require(stat(POINT "/d/b", &st) == 0 && st.st_size == 2, "truncated through the other name");
    require(rmdir(POINT "/d") == -1 && errno == ENOTEMPTY, "the daemon's ENOTEMPTY");
    require(unlink(POINT "/d/l") == 0 && unlink(POINT "/d/h") == 0 && unlink(POINT "/d/b") == 0 &&
                rmdir(POINT "/d") == 0,
            "remove the names");
}

/** Remove a directory that is open, which the daemon still answers for, and
 * reach it by "." relative to its descriptor and as the working directory. */
static void removed_dot(void)
{
    struct stat st;
    int d, again;

    require(mkdir(POINT "/kept", 0755) == 0, "make the directory to remove");
    d = open(POINT "/kept", O_RDONLY | O_DIRECTORY);
    require(d >= 0 && rmdir(POINT "/kept") == 0, "remove an open directory");
    again = openat(d, ".", O_RDONLY | O_DIRECTORY);
    require(again >= 0 && fstat(again, &st) == 0 && st.st_nlink == 0 && close(again) == 0,
            "open the removed directory by its descriptor");
    require(fchdir(d) == 0 && stat(".", &st) == 0 && chdir("/") == 0, "enter it");
    require(close(d) == 0, "close it");
}

/** Require that access(2), chdir(2) and fchdir(2) to the directory `name`, open
 * as `d`, fail with `error`, or succeed for 0. */
static void enters(const char *name, int d, int error, const char *what)
{
    int want = error ? -1 : 0;

    require(access(name, X_OK) == want && (!error || errno == error), what);
    require(chdir(name) == want && (!error || errno == error), what);
    require(fchdir(d) == want && (!error || errno == error) && chdir("/") == 0, what);
}

/** Hold a directory that is removed and that the daemon knows no more. It is
 * asked first by a kernel that judges, `policy`, and has the last word there.
 * Otherwise only the request itself could tell, and an open by "." needs none
 * here, since OPENDIR is refused, ".." none anywhere, and what would be made in
 * a removed directory is refused without one. */
static void forgotten_dir(int policy)
{
    struct stat st, root;
    int d, again, want = policy ? -1 : 0;

    require(mkdir(POINT "/gone", 0755) == 0, "make the directory to forget");
    d = open(POINT "/gone", O_RDONLY | O_DIRECTORY);
    require(d >= 0 && rmdir(POINT "/gone") == 0, "remove it while it is open");
    again = openat(d, ".", O_RDONLY | O_DIRECTORY);
    require(policy ? again == -1 && errno == ENOENT : again >= 0 && close(again) == 0,
            "open a directory that the daemon knows no more");
    require(stat(POINT, &root) == 0 && fstatat(d, "..", &st, 0) == want &&
                (policy ? errno == ENOENT : st.st_ino == root.st_ino),
            "the directory it was in");
    require(mkdirat(d, "x", 0755) == -1 && errno == ENOENT, "make nothing in it");
    require(fchdir(d) == -1 && errno == ENOENT, "the daemon's word on entering it");
    require(close(d) == 0, "close it");
}

/** A directory whose mode lets everyone in and whose daemon does not is closed
 * where the daemon judges, and open under default_permissions, `policy`. A
 * daemon that refuses ACCESS with ENOSYS lets everyone in from then on. */
static void daemon_shuts(int policy)
{
    int d, other;

    require(mkdir(POINT "/shut", 0755) == 0 && mkdir(POINT "/unasked", 0755) == 0,
            "make the directories to enter");
    d = open(POINT "/shut", O_RDONLY | O_DIRECTORY);
    other = open(POINT "/unasked", O_RDONLY | O_DIRECTORY);
    require(d >= 0 && other >= 0, "open them");
    enters(POINT "/shut", d, policy ? 0 : EACCES, "a directory that the daemon shuts");
    enters(POINT "/unasked", other, 0, "a daemon without ACCESS lets the user in");
    enters(POINT "/shut", d, 0, "and is not asked again");
    require(close(d) == 0 && close(other) == 0 && rmdir(POINT "/shut") == 0 &&
                rmdir(POINT "/unasked") == 0,
            "remove them");
}

/** Make a file named `name` with one byte in it. */
static void make_file(const char *name)
{
    int fd = open(name, O_CREAT | O_EXCL | O_WRONLY, 0644);

    require(fd >= 0 && write(fd, "x", 1) == 1 && close(fd) == 0, "make a file");
}

/** Require the events queued on the inotify instance `in` to be `want`, for
 * each its watch, its mask in hexadecimal and its name, with a colon after the
 * first two and a space after the last. */
static void heard(int in, const char *want, const char *what)
{
    char queued[1024] __attribute__((aligned(8))), text[256] = "";
    ssize_t n = read(in, queued, sizeof(queued)), at;
    size_t used = 0;

    for (at = 0; at < n && used < sizeof(text);) {
        const struct inotify_event *e = (const struct inotify_event *)(queued + at);

        used += (size_t)snprintf(text + used, sizeof(text) - used, "%d:%x:%s ", e->wd,
                                 (unsigned int)e->mask, e->len ? e->name : "");
        at += (ssize_t)(sizeof(*e) + e->len);
    }
    if (strcmp(text, want) != 0) {
        dprintf(2, "fuse: told %s\nfuse: want %s\n", text, want);
    }
    require(strcmp(text, want) == 0, what);
}

/** Read the open directory `dir` to its end. */
static void read_through(int dir)
{
    char entries[1024];

    require(syscall(SYS_getdents64, dir, entries, sizeof(entries)) > 0, "read a directory");
}

/** What inotify tells: a read and the close of a directory that was open before
 * the watch, by its path and as ".", go to the directory it is in, by the name
 * it has there now, and the watches of a file and of a directory that were
 * removed while they are open end at the close. */
static void client_watches(void)
{
    int in = inotify_init1(IN_NONBLOCK), path, dot, fd;

    require(mkdir(POINT "/w", 0755) == 0 && mkdir(POINT "/w/s", 0755) == 0, "mkdir to watch");
    make_file(POINT "/w/f");
    path = open(POINT "/w/s", O_RDONLY | O_DIRECTORY);
    dot = openat(path, ".", O_RDONLY | O_DIRECTORY);
    require(path >= 0 && dot >= 0, "open a directory by its path and as .");
    require(inotify_add_watch(in, POINT "/w", IN_ALL_EVENTS) == 1, "watch the one it is in");
    read_through(path);
    require(close(path) == 0, "close the one by its path");
    heard(in, "1:40000001:s 1:40000010:s ", "a directory open before the watch is told of");
    read_through(dot);
    heard(in, "1:40000001:s ", "and one opened as .");
    require(rename(POINT "/w/s", POINT "/w/t") == 0 && close(dot) == 0, "rename it and close");
    heard(in, "1:40000040:s 1:40000080:t 1:40000010:t ", "which has its new name then");

    fd = open(POINT "/w/t", O_RDONLY | O_DIRECTORY);
    require(fd >= 0 && inotify_add_watch(in, POINT "/w/t", IN_ALL_EVENTS) == 2 &&
                rmdir(POINT "/w/t") == 0,
            "remove an open directory");
    heard(in, "1:40000020:t 1:40000200:t ", "a removed directory's watch stays while it is open");
    require(close(fd) == 0, "close the removed directory");
    heard(in, "1:40000010:t 2:40000010: 2:400: 2:8000: ", "and ends at the close");

    fd = open(POINT "/w/f", O_RDONLY);
    require(fd >= 0 && inotify_add_watch(in, POINT "/w/f", IN_ALL_EVENTS) == 3 &&
                unlink(POINT "/w/f") == 0,
            "remove an open file");
    heard(in, "1:20:f 3:4: 1:200:f ", "a removed file's watch stays while it is open");
    require(close(fd) == 0, "close the removed file");
    heard(in, "1:10:f 3:10: 3:400: 3:8000: ", "and ends at the close");
    require(close(in) == 0 && rmdir(POINT "/w") == 0, "end the watches");
}

/** The user's checks: names, what inotify tells, statfs, and who judges a
 * mode. */
static void client_checks(int policy)
{
    struct statfs fs;
    char byte;
    int fd;

    client_names();
    removed_dot();
    forgotten_dir(policy);
    daemon_shuts(policy);
    client_watches();
    require(statfs(POINT, &fs) == 0 && fs.f_type == FUSE_SUPER_MAGIC, "statfs");
    make_file(POINT "/open");
    require(rename(POINT "/open", POINT "/locked") == 0, "show a file without modes");
    fd = open(POINT "/locked", O_RDONLY);
    if (policy) {
        require(fd == -1 && errno == EACCES, "default_permissions judges the mode");
    } else {
        require(fd >= 0 && read(fd, &byte, 1) == 1 && byte == 'x' && close(fd) == 0,
                "the daemon judges without default_permissions");
    }
    require(mknod(POINT "/n", S_IFREG | 0644, 0) == 0 && unlink(POINT "/n") == 0,
            "mknod of a file");
    make_file(POINT "/keep");
    make_file(POINT "/hang");
}

/** Run `check` with `policy` as the user, in a child, and wait for it. */
static void as_user(void (*check)(int), int policy)
{
    int status;
    pid_t child_pid = fork();

    require(child_pid >= 0, "fork a client");
    if (child_pid == 0) {
        require(setgid(USER) == 0 && setuid(USER) == 0, "client runs as the user");
        check(policy);
        _exit(0);
    }
    require(waitpid(child_pid, &status, 0) == child_pid && status == 0, "client passed");
}

/** Find the line of the mount at POINT in the table `file` into `line`. */
static void table_line(const char *file, char *line, size_t room)
{
    static char text[8192];
    ssize_t n;
    char *at, *end;
    int fd = open(file, O_RDONLY);

    require(fd >= 0, "open a mount table");
    n = read(fd, text, sizeof(text) - 1);
    close(fd);
    require(n > 0, "read a mount table");
    text[n] = '\0';
    at = strstr(text, " " POINT " ");
    require(at != NULL, "the mount is in the table");
    while (at > text && at[-1] != '\n') {
        at--;
    }
    end = strchr(at, '\n');
    require(end != NULL && (size_t)(end - at) < room, "a whole line");
    memcpy(line, at, (size_t)(end - at));
    line[end - at] = '\0';
}

/** The mount tables show the subtype, the owner, the policy and the
 * helper's nosuid and nodev, as fusermount3 -u and mount(8) read them. */
static void check_tables(int policy)
{
    char line[512];

    table_line("/proc/self/mountinfo", line, sizeof(line));
    require(strstr(line, " - fuse.passthru passthru rw") != NULL, "mountinfo type and source");
    require(strstr(line, "nosuid") != NULL && strstr(line, "nodev") != NULL, "mount flags");
    require(strstr(line, policy ? ",user_id=1000,group_id=1000,default_permissions,allow_other"
                                : ",user_id=1000,group_id=1000") != NULL,
            "mountinfo options");
    table_line("/proc/mounts", line, sizeof(line));
    require(strncmp(line, MOUNTS_HEAD, sizeof(MOUNTS_HEAD) - 1) == 0, "mounts line");
}

/** Wait until the daemon holds the read of "hang", and check that the
 * connection `conn` counts it as the one request waiting. */
static void wait_hung(unsigned int conn)
{
    char path[64], buf[16];
    ssize_t n;
    int fd;

    require(read(hung[0], buf, 1) == 1 && buf[0] == 'h', "the daemon holds a read");
    snprintf(path, sizeof(path), "/ctl/%u/waiting", conn);
    fd = open(path, O_RDONLY);
    require(fd >= 0, "open the waiting count");
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    require(n == 2 && buf[0] == '1' && buf[1] == '\n', "one request waiting");
}

/** A file root keeps open makes the unmount EBUSY. MNT_FORCE ends the
 * connection under a client's read, which sees ECONNABORTED, and is still
 * EBUSY; the daemon's next read is ENODEV, and root's next read
 * ENOTCONN. */
static void busy_and_force(pid_t daemon_pid)
{
    struct stat st;
    char byte;
    int keep, status;
    pid_t reader;

    require(stat(POINT, &st) == 0, "root may stat with allow_other");
    keep = open(POINT "/keep", O_RDONLY);
    require(keep >= 0 && read(keep, &byte, 1) == 1, "root reads with allow_other");
    helper_unmount(0, EBUSY);
    reader = fork();
    require(reader >= 0, "fork a reader");
    if (reader == 0) {
        int fd;

        require(setgid(USER) == 0 && setuid(USER) == 0, "reader runs as the user");
        fd = open(POINT "/hang", O_RDONLY);
        require(fd >= 0 && read(fd, &byte, 1) == -1 && errno == ECONNABORTED,
                "a forced unmount ends a read in flight");
        _exit(0);
    }
    wait_hung(minor(st.st_dev));
    helper_unmount(MNT_FORCE, EBUSY);
    require(waitpid(reader, &status, 0) == reader && status == 0, "reap the reader");
    require(waitpid(daemon_pid, &status, 0) == daemon_pid && status == 0, "daemon saw ENODEV");
    require(read(keep, &byte, 1) == -1 && errno == ENOTCONN, "ENOTCONN after the end");
    close(keep);
}

/** After SIGKILL to the daemon, every call is ENOTCONN. */
static void dead_checks(int policy)
{
    struct stat st;

    (void)policy;
    require(stat(POINT, &st) == -1 && errno == ENOTCONN, "ENOTCONN at the root");
    require(stat(POINT "/keep", &st) == -1 && errno == ENOTCONN, "ENOTCONN below it");
}

/** Without allow_other root is refused, then the daemon dies. */
static void refuse_and_kill(pid_t daemon_pid)
{
    struct stat st;
    int status;

    require(stat(POINT, &st) == -1 && errno == EACCES, "root refused without allow_other");
    require(kill(daemon_pid, SIGKILL) == 0, "kill the daemon");
    require(waitpid(daemon_pid, &status, 0) == daemon_pid && WIFSIGNALED(status),
            "reap the killed daemon");
    as_user(dead_checks, 0);
}

/** A mount table opened before a mount and read after it shows the mount, as
 * fusermount3's auto_unmount needs of the table it opens before it binds the
 * mount point's parent over / in a namespace of its own. */
static void check_table_at_read(void)
{
    static char text[8192];
    ssize_t n;
    int fd = open("/proc/self/mounts", O_RDONLY);

    require(fd >= 0, "open the mount table");
    require(mount("back", BACK, "tmpfs", 0, "mode=0755") == 0, "mount after the open");
    n = read(fd, text, sizeof(text) - 1);
    close(fd);
    require(n > 0, "read the mount table");
    text[n] = '\0';
    require(strstr(text, "back " BACK " tmpfs ") != NULL, "the table is made at its read");
    require(umount(BACK) == 0, "unmount the check's tmpfs");
}

/** Give the user a fresh backing tmpfs and a mount point. */
static void prepare(void)
{
    static int made;

    if (!made) {
        require(mkdir(BACK, 0755) == 0 && mkdir(HOME, 0755) == 0 && mkdir(POINT, 0755) == 0,
                "make the user's directories");
        require(chown(HOME, USER, USER) == 0 && chown(POINT, USER, USER) == 0,
                "give the user its directories");
        check_table_at_read();
        made = 1;
    }
    require(mount("back", BACK, "tmpfs", 0, "mode=0755") == 0 && chown(BACK, USER, USER) == 0,
            "a backing tmpfs for the user");
}

void user_exercise(int policy)
{
    int ready[2];
    pid_t daemon_pid;
    char byte;

    prepare();
    require(pipe(ready) == 0 && pipe(hung) == 0, "pipes to the daemon");
    daemon_pid = fork();
    require(daemon_pid >= 0, "fork the daemon");
    if (daemon_pid == 0) {
        close(ready[0]);
        close(hung[0]);
        daemon_side(ready[1], policy);
    }
    close(ready[1]);
    close(hung[1]);
    require(read(ready[0], &byte, 1) == 1, "the mount is up");
    close(ready[0]);
    check_tables(policy);
    as_user(client_checks, policy);
    if (policy) {
        busy_and_force(daemon_pid);
    } else {
        refuse_and_kill(daemon_pid);
    }
    close(hung[0]);
    helper_unmount(0, 0);
    require(umount(BACK) == 0, "unmount the backing tmpfs");
    dprintf(1, "fuse: an ordinary user's mount %s default_permissions passed\n",
            policy ? "with" : "without");
}

/* The names the fuseblk mount keeps at its end, each of a node of its own,
 * whose references fill more requests than the queue takes of others. */
#define BLK_NAMES 3000u

/* The name whose LOOKUP waits for the judge. */
#define BLK_SLOW "slow"

/** Serve a fuseblk mount, from after the mount, since a read before it is
 * EPERM: INIT, the root's attributes, LOOKUP of any name as a new file kept
 * for long, but BLK_SLOW, whose LOOKUP says so on `told` and is answered only
 * once a byte comes on `hold`, and DESTROY, which does the same once every
 * reference LOOKUP gave has come back; then end at ENODEV. */
static void serve_blk(int fd, int told, int hold)
{
    static union {
        struct fuse_in in;
        char wire[FUSE_MESSAGE_MAX + 4096];
    } request;
    uint64_t given = 0, back = 0;
    char byte;

    for (;;) {
        ssize_t bytes = read(fd, request.wire, sizeof(request));
        const uint64_t *body = (const uint64_t *)(&request.in + 1);
        struct fuse_attr_out out;
        struct fuse_entry_out made;
        uint32_t i;

        if (bytes < 0 && errno == ENODEV) {
            _exit(0);
        }
        require(bytes >= (ssize_t)sizeof(request.in), "read a fuseblk request");
        if (request.in.opcode == FUSE_INIT) {
            do_init(fd, &request.in, (size_t)bytes);
        } else if (request.in.opcode == FUSE_GETATTR) {
            memset(&out, 0, sizeof(out));
            out.attr.ino = 1;
            out.attr.mode = 040755;
            out.attr.nlink = 2;
            answer(fd, &request.in, 0, &out, sizeof(out));
        } else if (request.in.opcode == FUSE_LOOKUP) {
            if (strcmp((const char *)body, BLK_SLOW) == 0) {
                require(write(told, "l", 1) == 1, "say the slow LOOKUP came");
                require(read(hold, &byte, 1) == 1, "wait for the judge to let its answer go");
            }
            memset(&made, 0, sizeof(made));
            made.nodeid = 2 + given++;
            made.entry_valid = made.attr_valid = 100000;
            made.attr.ino = made.nodeid;
            made.attr.mode = 0100644;
            made.attr.nlink = 1;
            answer(fd, &request.in, 0, &made, sizeof(made));
        } else if (request.in.opcode == FUSE_FORGET) {
            back += body[0];
        } else if (request.in.opcode == FUSE_BATCH_FORGET) {
            for (i = 0; i < (uint32_t)body[0]; i++) {
                back += body[2 + 2 * i];
            }
        } else if (request.in.opcode == FUSE_DESTROY) {
            require(back == given, "FORGET of every name before DESTROY");
            require(write(told, "d", 1) == 1, "say DESTROY came");
            require(read(hold, &byte, 1) == 1, "wait for the judge to let DESTROY's answer go");
            answer(fd, &request.in, 0, NULL, 0);
        } else {
            answer(fd, &request.in, -ENOSYS, NULL, 0);
        }
    }
}

int sleeps_in(pid_t pid, const char *name)
{
    char path[64], wchan[64];
    ssize_t n;
    int fd;

    snprintf(path, sizeof(path), "/proc/%d/wchan", (int)pid);
    fd = open(path, O_RDONLY);
    require(fd >= 0, path);
    n = read(fd, wchan, sizeof(wchan) - 1);
    close(fd);
    require(n >= 0, path);
    wchan[n] = '\0';
    return strcmp(wchan, name) == 0;
}

/* The loop device of a fuseblk mount, its image, its daemon, and the pipes to
 * that one. */
struct blk {
    int control, loop, image, told, hold;
    pid_t daemon;
};

/** Mount fuseblk at /f over a loop device, with a daemon (`serve_blk`). */
static void blk_begin(struct blk *b)
{
    int control, loop, image, fd, told[2], hold[2], n;
    char path[32], options[96];
    struct stat st;
    pid_t daemon_pid;

    require((mkdir("/blk", 0755) == 0 || errno == EEXIST) &&
                mount("img", "/blk", "tmpfs", 0, NULL) == 0,
            "image tmpfs");
    image = open("/blk/img", O_CREAT | O_RDWR, 0600);
    require(image >= 0 && ftruncate(image, 1 << 20) == 0, "make the image");
    control = open("/dev/loop-control", O_RDWR);
    n = control >= 0 ? ioctl(control, LOOP_CTL_GET_FREE) : -1;
    require(n >= 0, "a free loop device");
    snprintf(path, sizeof(path), "/dev/loop%d", n);
    loop = open(path, O_RDWR);
    require(loop >= 0 && ioctl(loop, LOOP_SET_FD, image) == 0, "attach the image");
    fd = open("/dev/fuse", O_RDWR);
    require(fd >= 0 && pipe(told) == 0 && pipe(hold) == 0, "device and pipes for fuseblk");
    snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=0,group_id=0,blksize=4096",
             fd);
    require(mount(path, "/f", "fuseblk", 0, options) == 0, "mount fuseblk");
    daemon_pid = fork();
    require(daemon_pid >= 0, "fork the fuseblk daemon");
    if (daemon_pid == 0) {
        close(told[0]);
        close(hold[1]);
        serve_blk(fd, told[1], hold[0]);
    }
    close(told[1]);
    close(hold[0]);
    close(fd);
    require(stat("/f", &st) == 0 && S_ISDIR(st.st_mode), "stat the fuseblk root");
    b->control = control;
    b->loop = loop;
    b->image = image;
    b->told = told[0];
    b->hold = hold[1];
    b->daemon = daemon_pid;
}

/** End what `blk_begin` made, once the daemon has seen the mount end. */
static void blk_end(const struct blk *b)
{
    int status;

    require(waitpid(b->daemon, &status, 0) == b->daemon && status == 0, "fuseblk daemon ends");
    close(b->told);
    close(b->hold);
    require(ioctl(b->loop, LOOP_CLR_FD, 0) == 0, "detach the image");
    close(b->loop);
    close(b->control);
    close(b->image);
    require(umount("/blk") == 0, "unmount the image tmpfs");
}

void blk_exercise(void)
{
    struct blk b;
    char path[32], byte;
    struct stat st;
    int status;
    uint32_t i;
    pid_t unmounter;

    blk_begin(&b);
    for (i = 0; i < BLK_NAMES; i++) {
        snprintf(path, sizeof(path), "/f/n%u", i);
        require(stat(path, &st) == 0 && S_ISREG(st.st_mode), "stat a name to keep");
    }
    require(fcntl(b.told, F_SETFL, O_NONBLOCK) == 0 && read(b.told, &byte, 1) == -1 &&
                errno == EAGAIN,
            "no DESTROY before the unmount");
    unmounter = fork();
    require(unmounter >= 0, "fork the unmounter");
    if (unmounter == 0) {
        _exit(umount("/f") == 0 ? 0 : errno);
    }
    require(fcntl(b.told, F_SETFL, 0) == 0 && read(b.told, &byte, 1) == 1 && byte == 'd',
            "DESTROY comes at the unmount");
    while (!sleeps_in(unmounter, "request_wait_answer")) {
        require(waitpid(unmounter, &status, WNOHANG) == 0, "umount waits for DESTROY's answer");
    }
    require(write(b.hold, "a", 1) == 1, "let DESTROY's answer go");
    require(waitpid(unmounter, &status, 0) == unmounter && status == 0, "unmount fuseblk");
    blk_end(&b);
    dprintf(1, "fuse: fuseblk sends DESTROY at the unmount\n");
}

/** The look-up of BLK_SLOW sleeps for the daemon while the mount is detached,
 * which outlasts the unmount's wait for it. Its end ends the mount, with no
 * other change of the mounts: DESTROY comes, and the loop device is free. The
 * look-up's own answer is not judged, since its path has gone meanwhile. */
void blk_outlast(void)
{
    struct blk b;
    struct stat st;
    char byte;
    int status;
    pid_t sleeper;

    blk_begin(&b);
    sleeper = fork();
    require(sleeper >= 0, "fork the sleeper");
    if (sleeper == 0) {
        _exit(stat("/f/" BLK_SLOW, &st) == 0 ? 0 : errno);
    }
    require(read(b.told, &byte, 1) == 1 && byte == 'l', "the slow LOOKUP comes");
    require(umount2("/f", MNT_DETACH) == 0, "detach the mount beside a look-up");
    require(fcntl(b.told, F_SETFL, O_NONBLOCK) == 0 && read(b.told, &byte, 1) == -1 &&
                errno == EAGAIN,
            "no DESTROY while the look-up sleeps");
    require(write(b.hold, "a", 1) == 1, "let the look-up's answer go");
    require(fcntl(b.told, F_SETFL, 0) == 0 && read(b.told, &byte, 1) == 1 && byte == 'd',
            "DESTROY comes at the end of the look-up");
    require(write(b.hold, "a", 1) == 1, "let DESTROY's answer go");
    require(waitpid(sleeper, &status, 0) == sleeper && WIFEXITED(status), "the look-up ends");
    blk_end(&b);
    dprintf(1, "fuse: a look-up that outlasts an unmount ends the mount\n");
}
