/**
 * patherrmusl: check what the calls that take a path answer where they refuse,
 * the errno and which of two refusals comes first, against Linux 6.18.
 *
 * Every row works in a tmpfs that the program mounts in a mount namespace of
 * its own:
 *
 *   getcwd         a buffer of no bytes is ERANGE, whatever its address, and
 *                  a removed working directory ENOENT before it
 *   link-mode      the mode of a symbolic link held by O_PATH stays, with
 *                  EOPNOTSUPP, by fchmodat2 and by its /proc link
 *   link-exec      execveat of such a link is ELOOP
 *   numbers        a descriptor, a process and a thread have one name in /proc,
 *                  a number with no zero before it
 *   proc-names     unlink, rmdir, rename, link and what makes a name, on the
 *                  names of /proc, those behind /proc/self and /dev/fd among
 *                  them
 *   sys-names      the same in /sys
 *   mount-points   unlink, rmdir and rename of a mount point
 *   root           rename of the root, which another mount answers first
 *   sticky         rename in a sticky directory of a name that is not there
 *   link-order     link of a directory, and into a directory that was removed
 *   object-links   an open of the /proc link of a socket or an anonymous object
 *                  is ENXIO, and an O_PATH descriptor by it has the object's
 *                  attributes and does not keep the object open
 *   pipe-links     an open of a pipe's link is judged by the pipe's owner and
 *                  mode, and a held pipe with no end left is empty
 *   node-links     an O_PATH descriptor by the link of an open FIFO, a device
 *                  or a file of /proc has the object's attributes and path
 *   link-tree      open_tree copies the mount at a held symbolic link, whose
 *                  link in /proc follows a rename
 *   detached       a mount on a working directory whose file system was
 *                  unmounted is ENOENT
 *   outside-bind   a directory and a file that a rename moved out of the tree
 *                  their bind mount shows read as /
 *   long-paths     a relative path is bounded by itself, whatever the length of
 *                  the path of the directory it starts at
 *   removed-dir    a file with no name is made in a removed directory, and may
 *                  get a name elsewhere
 *   overlay-list   a removed directory of an overlay has no entries: ENOENT
 *   handles        a removed file, a removed directory and a file made with no
 *                  name open by their handles for as long as something holds
 *                  them, and are ESTALE from then on
 *
 * The program needs CAP_SYS_ADMIN for its namespace. A mode it checks is not
 * the root's of a mount but the tmpfs's own. The uid 1000 is the NEW of
 * `ids=1000:NEW` when a native run gives it (tests/native/Readme.md). It prints
 * "PATHERRMUSL OK" and exits 0 when every row passes, else a line for each
 * check that fails, and exits 1. On Linux it passes as it stands:
 * `cc tests/musl/patherrmusl.c`, run by root.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../probe_args.h"
#include "../probe_report.h"

#ifndef SYS_fchmodat2
#define SYS_fchmodat2 452
#endif
#ifndef SYS_open_tree
#define SYS_open_tree 428
#endif
#define TREE_CLONE 1 /* OPEN_TREE_CLONE */

#define FD_KEPT 60 /* the descriptor whose names in /proc the rows use */

extern char **environ;

static char top[] = "/tmp/patherrmusl.XXXXXX";
static char inside[64]; /* the tmpfs, as an absolute path */
static int failed;

/** Report the check `what`, passed if `ok`, which saw the errno `got`, 0 for a
 * call that succeeded. */
static void check(const char *what, int ok, int got)
{
    char line[200];

    if (ok) {
        return;
    }
    snprintf(line, sizeof(line), "%s: %s", what, got ? strerror(got) : "done");
    failed = 1;
    report_miss(line);
    printf("patherrmusl: FAIL: %s\n", line);
    fflush(stdout);
}

/** Check that the call `what`, which returned `rc`, failed with `error`, or
 * succeeded for an `error` of 0. */
static void want(const char *what, long rc, int error)
{
    int got = rc < 0 ? errno : 0;

    check(what, got == error, got);
}

/** Make the empty file `path` of mode 0644. */
static void make_file(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT, 0644);

    if (fd < 0 || close(fd) != 0) {
        check(path, 0, errno);
    }
}

/** The permission bits of the file at `path` from `dir`, itself for "", or -1.
 * */
static int mode_at(int dir, const char *path)
{
    struct stat st;

    if (fstatat(dir, path, &st, AT_SYMLINK_NOFOLLOW | (path[0] ? 0 : AT_EMPTY_PATH)) != 0) {
        return -1;
    }
    return (int)(st.st_mode & 07777);
}

/** `getcwd`. */
static void row_getcwd(void)
{
    char buf[256];

    report_part("getcwd");
    want("getcwd of no bytes", syscall(SYS_getcwd, buf, 0), ERANGE);
    want("getcwd of no bytes at NULL", syscall(SYS_getcwd, NULL, 0), ERANGE);
    want("getcwd at NULL", syscall(SYS_getcwd, NULL, sizeof(buf)), EFAULT);
    want("getcwd of too few bytes", syscall(SYS_getcwd, buf, 2), ERANGE);
    if (mkdir("gone", 0755) != 0 || chdir("gone") != 0 || rmdir("../gone") != 0) {
        check("a removed working directory", 0, errno);
    }
    want("getcwd of no bytes in a removed directory", syscall(SYS_getcwd, buf, 0), ENOENT);
    want("getcwd at NULL in a removed directory", syscall(SYS_getcwd, NULL, 0), ENOENT);
    want("chdir back", chdir(inside), 0);
}

/** `link-mode` and `link-exec`, on the link `ln` to the file `f`. */
static void row_link(void)
{
    static char *const argv[] = {"x", NULL}, *const envp[] = {NULL};
    char path[40];
    int fd, mode;

    report_part("link-mode");
    make_file("f");
    if (chmod("f", 0640) != 0 || symlink("f", "ln") != 0) {
        check("a link", 0, errno);
    }
    fd = open("ln", O_PATH | O_NOFOLLOW);
    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    mode = mode_at(fd, "");
    want("fchmodat2 of a link's descriptor", syscall(SYS_fchmodat2, fd, "", 0600, AT_EMPTY_PATH),
         EOPNOTSUPP);
    want("chmod of a link's name in /proc/self/fd", chmod(path, 0601), EOPNOTSUPP);
    check("the link's mode stays", mode >= 0 && mode_at(fd, "") == mode, 0);
    check("the target's mode stays", mode_at(AT_FDCWD, "f") == 0640, 0);

    report_part("link-exec");
    want("execveat of a link's descriptor",
         syscall(SYS_execveat, fd, "", argv, envp, AT_EMPTY_PATH), ELOOP);
    want("execve of a link's name in /proc/self/fd", execve(path, argv, envp), ELOOP);
    close(fd);
}

/** `numbers`. */
static void row_numbers(void)
{
    static const struct {
        const char *path;
        int error;
    } names[] = {{"/proc/self/fd/60", 0},
                 {"/proc/self/fd/060", ENOENT},
                 {"/dev/fd/60", 0},
                 {"/dev/fd/060", ENOENT},
                 {"/proc/self/fdinfo/60", 0},
                 {"/proc/self/fdinfo/060", ENOENT},
                 {"/proc/self/fd/00", ENOENT},
                 {"/proc/1/status", 0},
                 {"/proc/01/status", ENOENT},
                 {"/proc/1/task/1/status", 0},
                 {"/proc/1/task/01/status", ENOENT}};
    struct stat st;
    unsigned i;

    report_part("numbers");
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        want(names[i].path, lstat(names[i].path, &st), names[i].error);
    }
}

/* What the calls answer for one name: of a removal by unlink and by rmdir, of
 * unlink and rmdir with a slash after the name, of what makes the name, of a
 * link and a rename from it to a name of the tmpfs, and of a rename to itself.
 * */
struct answers {
    const char *path;
    int unlink, rmdir, unlink_slash, rmdir_slash, make, link, rename, same;
};

/** Check the calls of `struct answers` on each of the `n` names `a`. `f` is a
 * file of the tmpfs. */
static void names_answer(const struct answers *a, unsigned n)
{
    char slash[80], what[160];
    unsigned i;

#define SAY(call, name) (snprintf(what, sizeof(what), "%s of %s", (call), (name)), what)
    for (i = 0; i < n; i++, a++) {
        snprintf(slash, sizeof(slash), "%s/", a->path);
        want(SAY("unlink", a->path), unlink(a->path), a->unlink);
        want(SAY("rmdir", a->path), rmdir(a->path), a->rmdir);
        want(SAY("unlink", slash), unlink(slash), a->unlink_slash);
        want(SAY("rmdir", slash), rmdir(slash), a->rmdir_slash);
        want(SAY("mkdir", a->path), mkdir(a->path, 0755), a->make);
        want(SAY("symlink", a->path), symlink("f", a->path), a->make);
        want(SAY("mknod", a->path), mknod(a->path, S_IFIFO | 0644, 0), a->make);
        want(SAY("a link", a->path), linkat(AT_FDCWD, a->path, AT_FDCWD, "new", 0), a->link);
        want(SAY("rename", a->path), rename(a->path, "new"), a->rename);
        want(SAY("a rename to the name", a->path), rename("f", a->path), a->rename);
        want(SAY("rename to itself", a->path), rename(a->path, a->path), a->same);
    }
#undef SAY
}

/** `proc-names` and `sys-names`. */
static void row_names(void)
{
    static const struct answers in_proc[] = {
        {"/proc/version", EPERM, ENOTDIR, ENOTDIR, ENOTDIR, EEXIST, EXDEV, EXDEV, 0},
        {"/proc/nosuch", ENOENT, ENOENT, ENOENT, ENOENT, ENOENT, ENOENT, EXDEV, ENOENT},
        {"/proc/self", EPERM, ENOTDIR, ENOTDIR, ENOTDIR, EEXIST, EXDEV, EXDEV, 0},
        {"/proc/1", EPERM, EPERM, EISDIR, EPERM, EEXIST, EXDEV, EXDEV, 0},
        {"/proc/self/status", EPERM, EPERM, ENOTDIR, EPERM, EEXIST, EXDEV, EXDEV, 0},
        {"/proc/self/cwd", EPERM, EPERM, ENOTDIR, EPERM, EEXIST, EXDEV, EXDEV, 0},
        {"/proc/self/task", EPERM, EPERM, EISDIR, EPERM, EEXIST, EXDEV, EXDEV, 0},
        {"/proc/self/nosuch", ENOENT, ENOENT, ENOENT, ENOENT, ENOENT, ENOENT, EXDEV, ENOENT},
        {"/proc/self/fd/60", EPERM, ENOTDIR, ENOTDIR, ENOTDIR, EEXIST, EXDEV, EXDEV, 0},
        {"/proc/self/fd/77", ENOENT, ENOENT, ENOENT, ENOENT, ENOENT, ENOENT, EXDEV, ENOENT},
        {"/dev/fd/60", EPERM, ENOTDIR, ENOTDIR, ENOTDIR, EEXIST, EXDEV, EXDEV, 0},
        {"/proc/sys/kernel", EACCES, EACCES, EISDIR, EACCES, EEXIST, EXDEV, EXDEV, 0},
        {"/proc/sys/kernel/hostname", EACCES, EACCES, ENOTDIR, EACCES, EEXIST, EXDEV, EXDEV, 0},
        {"/proc/sys/kernel/nosuch", ENOENT, ENOENT, ENOENT, ENOENT, ENOENT, ENOENT, EXDEV, ENOENT}};
    static const struct answers in_sys[] = {
        {"/sys/kernel", EISDIR, EPERM, EISDIR, EPERM, EEXIST, EXDEV, EXDEV, 0},
        {"/sys/nosuch", ENOENT, ENOENT, ENOENT, ENOENT, EPERM, ENOENT, EXDEV, ENOENT}};

    report_part("proc-names");
    names_answer(in_proc, sizeof(in_proc) / sizeof(in_proc[0]));
    want("a new file in /proc", open("/proc/nosuch", O_WRONLY | O_CREAT, 0644), ENOENT);
    report_part("sys-names");
    names_answer(in_sys, sizeof(in_sys) / sizeof(in_sys[0]));
    want("a new file in /sys", open("/sys/nosuch", O_WRONLY | O_CREAT, 0644), EACCES);
}

/** `mount-points`: `mp` has a tmpfs on it, and the file `held` the file `f`. */
static void row_mount_points(void)
{
    report_part("mount-points");
    make_file("held");
    if (mkdir("mp", 0755) != 0 || mkdir("d", 0755) != 0 || mkdir("d/sub", 0755) != 0 ||
        mount("none", "mp", "tmpfs", 0, NULL) != 0 || mount("f", "held", NULL, MS_BIND, NULL)) {
        check("the mounts", 0, errno);
    }
    want("unlink of a directory with a mount", unlink("mp"), EISDIR);
    want("unlink of it with a slash", unlink("mp/"), EISDIR);
    want("rmdir of a directory with a mount", rmdir("mp"), EBUSY);
    want("unlink of a file with a mount", unlink("held"), EBUSY);
    want("rmdir of a file with a mount", rmdir("held"), ENOTDIR);
    want("rename of a mount point", rename("mp", "x"), EBUSY);
    want("rename of a directory to a mount point", rename("d", "mp"), EBUSY);
    want("rename of a file to a directory with a mount", rename("f", "mp"), EISDIR);
    want("rename of a file to a file with a mount", rename("f", "held"), EBUSY);

    report_part("root");
    want("rename of the root", rename("/", "x"), EXDEV);
    want("rename to the root", rename("d", "/"), EXDEV);
    want("rename of a name that is not there to the root", rename("nosuch", "/"), EXDEV);
    want("rename of the root to itself", rename("/", "/"), EBUSY);
    want("rename of a last . to another mount", rename("mp/.", "x"), EXDEV);
    want("rename of a last .", rename("d/.", "x"), EBUSY);
    want("umount of the directory", umount2("mp", MNT_DETACH), 0);
    want("umount of the file", umount2("held", MNT_DETACH), 0);
}

/** `sticky`: the uid 1000 in the sticky directory `s`, where the file `theirs`
 * is root's and `mine` its own. The child exits with the checks that failed. */
static void row_sticky(void)
{
    uid_t uid = (uid_t)probe_id(1000);
    pid_t pid;
    int status = -1;

    report_part("sticky");
    if (mkdir("s", 0755) != 0 || chmod("s", 01777) != 0) {
        check("a sticky directory", 0, errno);
    }
    make_file("s/theirs");
    make_file("s/mine");
    if (chown("s/mine", uid, (gid_t)uid) != 0) {
        check("chown", 0, errno);
    }
    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        failed = setgroups(0, NULL) != 0 || setgid((gid_t)uid) != 0 || setuid(uid) != 0;
        want("rename of nothing over another's file", rename("s/nosuch", "s/theirs"), ENOENT);
        want("rename of one's own over another's", rename("s/mine", "s/theirs"), EPERM);
        want("rename of another's", rename("s/theirs", "s/new"), EPERM);
        want("unlink of another's", unlink("s/theirs"), EPERM);
        want("unlink of a name in /dev/fd", unlink("/dev/fd/60"), EPERM);
        _exit(failed);
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid || status != 0) {
        check("the uid 1000 in a sticky directory", 0, 0);
    }
}

/** `link-order`: `fd` is open on a directory that was removed. */
static void row_link_order(void)
{
    int fd;

    report_part("link-order");
    want("mkdir", mkdir("r", 0755), 0);
    fd = open("r", O_RDONLY | O_DIRECTORY);
    want("rmdir", rmdir("r"), 0);
    want("link of a removed directory into itself", linkat(fd, ".", fd, "x", 0), ENOENT);
    want("link of a file into a removed directory", linkat(AT_FDCWD, "f", fd, "x", 0), ENOENT);
    want("link of a removed directory", linkat(fd, ".", AT_FDCWD, "x", 0), EPERM);
    want("link of a directory over a name", linkat(fd, ".", AT_FDCWD, "f", 0), EEXIST);
    close(fd);
}

/** An open with `flags` of the link of the descriptor `fd` in /proc/self/fd. */
static int open_link(int fd, int flags)
{
    char path[40];

    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    return open(path, flags);
}

/** Check that the descriptor `a`, of the kind `what`, and one opened with
 * O_PATH by its link, which is returned, have one identity, mode and link text,
 * the path `text` unless that is NULL. */
static int same_by_path(const char *what, int a, const char *text)
{
    char link[2][80], path[40];
    struct stat st[2];
    int i, fd[2];
    ssize_t n;

    fd[0] = a;
    fd[1] = open_link(a, O_PATH);
    want(what, fd[1], 0);
    for (i = 0; i < 2; i++) {
        snprintf(path, sizeof(path), "/proc/self/fd/%d", fd[i]);
        n = readlink(path, link[i], sizeof(link[i]) - 1);
        link[i][n > 0 ? n : 0] = '\0';
        if (fstat(fd[i], &st[i]) != 0) {
            check(what, 0, errno);
            return fd[1];
        }
    }
    check(what, st[0].st_dev == st[1].st_dev && st[0].st_ino == st[1].st_ino, 0);
    check(what, st[0].st_mode == st[1].st_mode && st[0].st_uid == st[1].st_uid, 0);
    check(link[1], strcmp(link[0], text ? text : link[1]) == 0 && !strcmp(link[0], link[1]), 0);
    return fd[1];
}

/** `object-links`: a socket whose peer is `sv[1]`, and an eventfd. */
static void row_object_links(void)
{
    char byte;
    int sv[2], fd, held;

    report_part("object-links");
    want("socketpair", socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv), 0);
    want("open of a socket's link", open_link(sv[0], O_RDWR), ENXIO);
    want("open of a socket's link as a directory", open_link(sv[0], O_RDONLY | O_DIRECTORY),
         ENOTDIR);
    held = same_by_path("a socket by O_PATH", sv[0], NULL);
    want("read of a socket by O_PATH", read(held, &byte, 1), EBADF);
    want("send to a socket by O_PATH", send(held, "x", 1, 0), EBADF);
    want("open of a held socket's link", open_link(held, O_RDWR), ENXIO);
    close(sv[0]);
    check("the peer of a held socket reads its end", read(sv[1], &byte, 1) == 0, errno);
    close(held);
    close(sv[1]);

    fd = eventfd(0, 0);
    want("open of an eventfd's link", open_link(fd, O_RDWR), ENXIO);
    held = same_by_path("an eventfd by O_PATH", fd, "anon_inode:[eventfd]");
    close(held);
    close(fd);
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    want("open of a network socket's link", open_link(fd, O_RDWR), ENXIO);
    close(same_by_path("a network socket by O_PATH", fd, NULL));
    close(fd);
}

/** `pipe-links`: a pipe of the caller's, which the uid 1000 may not open, may
 * once it owns the pipe, and may only read at mode 0400. */
static void row_pipe_links(void)
{
    uid_t uid = (uid_t)probe_id(1000);
    struct stat st;
    char bytes[4];
    pid_t pid;
    int p[2], fd, held, status = -1;

    report_part("pipe-links");
    want("pipe", pipe(p), 0);
    check("a pipe's mode and owner",
          fstat(p[0], &st) == 0 && st.st_mode == (S_IFIFO | 0600) && st.st_uid == geteuid(), 0);
    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        failed = setgroups(0, NULL) != 0 || setgid((gid_t)uid) != 0 || setuid(uid) != 0;
        want("open of another's pipe to read", open_link(p[0], O_RDONLY), EACCES);
        want("open of another's pipe to write", open_link(p[0], O_WRONLY), EACCES);
        want("fchmod of another's pipe", fchmod(p[0], 0666), EPERM);
        want("another's pipe by O_PATH", open_link(p[0], O_PATH), 0);
        _exit(failed);
    }
    check("the uid 1000 and another's pipe",
          pid > 0 && waitpid(pid, &status, 0) == pid && status == 0, 0);
    want("fchown of a pipe", fchown(p[0], uid, (gid_t)uid), 0);
    want("fchmod of a pipe", fchmod(p[1], 0400), 0);
    check("a pipe's new mode and owner",
          fstat(p[1], &st) == 0 && st.st_mode == (S_IFIFO | 0400) && st.st_uid == uid, 0);
    fflush(stdout);
    status = -1;
    pid = fork();
    if (pid == 0) {
        failed = setgroups(0, NULL) != 0 || setgid((gid_t)uid) != 0 || setuid(uid) != 0;
        want("open of one's own pipe to read", open_link(p[1], O_RDONLY), 0);
        want("open to write at mode 0400", open_link(p[1], O_WRONLY), EACCES);
        _exit(failed);
    }
    check("the uid 1000 and its own pipe",
          pid > 0 && waitpid(pid, &status, 0) == pid && status == 0, 0);

    held = same_by_path("a pipe by O_PATH", p[0], NULL);
    want("write", write(p[1], "abc", 3), 0);
    close(p[0]);
    close(p[1]);
    fd = open_link(held, O_RDWR | O_NONBLOCK);
    want("open of a pipe that O_PATH alone holds", fd, 0);
    want("read of it", read(fd, bytes, sizeof(bytes)), EAGAIN);
    check("write and read of it",
          write(fd, "xy", 2) == 2 && read(fd, bytes, sizeof(bytes)) == 2 && bytes[1] == 'y', 0);
    close(fd);
    close(held);
}

/** `node-links`: a FIFO, /dev/null and a file of /proc. */
static void row_node_links(void)
{
    char path[80];
    int fd;

    report_part("node-links");
    want("mkfifo", mkfifo("fifo", 0640), 0);
    fd = open("fifo", O_RDWR);
    snprintf(path, sizeof(path), "%s/fifo", inside);
    close(same_by_path("a FIFO by O_PATH", fd, path));
    check("fstat of a FIFO gives its file's mode", mode_at(fd, "") == 0640, 0);
    close(fd);
    want("unlink", unlink("fifo"), 0);
    fd = open("/dev/null", O_RDWR);
    close(same_by_path("a device by O_PATH", fd, "/dev/null"));
    close(fd);
    fd = open("/proc/uptime", O_RDONLY);
    close(same_by_path("a file of /proc by O_PATH", fd, "/proc/uptime"));
    close(fd);
}

/** Check that the link of the descriptor `fd` in /proc/self/fd, or the link
 * /proc/self/cwd for a negative one, reads `text`. */
static void link_reads(const char *what, int fd, const char *text)
{
    char path[40], got[160];
    ssize_t n;

    snprintf(path, sizeof(path), fd < 0 ? "/proc/self/cwd" : "/proc/self/fd/%d", fd);
    n = readlink(path, got, sizeof(got) - 1);
    got[n > 0 ? n : 0] = '\0';
    check(what, strcmp(got, text) == 0, n < 0 ? errno : 0);
}

/** `link-tree`, on the link `ln` of `link-mode`. */
static void row_link_tree(void)
{
    char path[80];
    int fd, tree;

    report_part("link-tree");
    fd = open("ln", O_PATH | O_NOFOLLOW);
    tree = (int)syscall(SYS_open_tree, fd, "", AT_EMPTY_PATH | TREE_CLONE);
    want("open_tree with a copy at a held link", tree, 0);
    close(tree);
    want("rename of a held link", rename("ln", "ln2"), 0);
    snprintf(path, sizeof(path), "%s/ln2", inside);
    link_reads("a held link after its rename", fd, path);
    close(fd);
}

/** `detached`. */
static void row_detached(void)
{
    report_part("detached");
    if (mkdir("m", 0755) != 0 || mount("none", "m", "tmpfs", 0, NULL) != 0 || chdir("m") != 0 ||
        mkdir("sub", 0755) != 0 || umount2(".", MNT_DETACH) != 0) {
        check("a working directory on an unmounted file system", 0, errno);
    }
    want("mount on it", mount("none", ".", "tmpfs", 0, NULL), ENOENT);
    want("mount below it", mount("none", "sub", "tmpfs", 0, NULL), ENOENT);
    want("bind on it", mount(inside, ".", NULL, MS_BIND, NULL), ENOENT);
    want("bind of it", mount(".", inside, NULL, MS_BIND, NULL), EINVAL);
    want("chdir back", chdir(inside), 0);
}

/** `outside-bind`. */
static void row_outside_bind(void)
{
    char raw[160];
    int dir, file;

    report_part("outside-bind");
    if (mkdir("part", 0755) != 0 || mkdir("part/x", 0755) != 0 || mkdir("part/x/y", 0755) != 0 ||
        mkdir("view", 0755) != 0 || mount("part", "view", NULL, MS_BIND, NULL) != 0) {
        check("a bind of a part of the tmpfs", 0, errno);
    }
    make_file("part/x/file");
    want("chdir", chdir("view/x"), 0);
    dir = open("y", O_RDONLY | O_DIRECTORY);
    file = open("file", O_RDONLY);
    snprintf(raw, sizeof(raw), "%s/part/x", inside);
    {
        char to[80];

        snprintf(to, sizeof(to), "%s/away", inside);
        want("rename out of the bind", rename(raw, to), 0);
    }
    link_reads("a working directory outside its bind", -1, "/");
    link_reads("a directory outside its bind", dir, "/");
    link_reads("a file outside its bind", file, "/");
    want("getcwd there", syscall(SYS_getcwd, raw, sizeof(raw)), 0);
    check(raw, strcmp(raw, "(unreachable)/") == 0, 0);
    close(file);
    close(dir);
    want("chdir back", chdir(inside), 0);
    want("umount", umount2("view", MNT_DETACH), 0);
}

#define DEEP 21 /* names of 200 bytes below one another: 4221 bytes of path */

/** `long-paths`: the working directory goes DEEP names down, and the last ten
 * are then one relative path from the eleventh. */
static void row_long_paths(void)
{
    static char rel[4096], up[4096];
    char name[201], cwd[4096];
    int at = 0, fd, i;

    report_part("long-paths");
    want("mkdir", mkdir("deep", 0755), 0);
    want("chdir", chdir("deep"), 0);
    memset(name, 'd', 200);
    name[200] = '\0';
    for (i = 0; i < DEEP; i++) {
        if (mkdir(name, 0755) != 0 || chdir(name) != 0) {
            check("a directory deeper than a path", 0, errno);
            break;
        }
        if (i >= DEEP - 10) {
            memcpy(rel + at, name, 200);
            rel[at + 200] = '/';
            at += 201;
        }
    }
    want("getcwd there", syscall(SYS_getcwd, cwd, sizeof(cwd)), ENAMETOOLONG);
    make_file("f");
    want("stat there", access("f", R_OK), 0);
    for (i = 0; i < 10; i++) {
        memcpy(up + 3 * i, "../", 4);
    }
    want("chdir up", chdir(up), 0);
    strcpy(rel + at, "f");
    want("open by a long path", fd = open(rel, O_RDONLY), 0);
    close(fd);
    want("open with O_PATH", fd = open(rel, O_PATH), 0);
    close(fd);
    strcpy(rel + at, "g");
    want("creation by a long path", fd = open(rel, O_WRONLY | O_CREAT | O_EXCL, 0644), 0);
    close(fd);
    memcpy(up, rel, sizeof(up));
    up[at] = 'h';
    want("link by long paths", link(rel, up), 0);
    want("rename by long paths", rename(up, rel), 0);
    want("chmod by a long path", chmod(rel, 0600), 0);
    memset(up, '.', sizeof(up));
    for (i = 1; i < (int)sizeof(up) - 6; i += 2) {
        up[i] = '/';
    }
    strcpy(up + i - 1, "new");
    want("creation behind 4 KiB of ./", fd = open(up, O_WRONLY | O_CREAT, 0644), 0);
    close(fd);
    want("chdir back", chdir(inside), 0);
}

/** Leave the tmpfs, which goes with the program's namespace, and remove the
 * directory it was on. */
static void clean(void)
{
    (void)chdir("/");
    (void)umount2(top, MNT_DETACH);
    (void)rmdir(top);
}

/** `removed-dir`. */
static void row_removed_dir(void)
{
    int dir, fd;

    report_part("removed-dir");
    if (mkdir("going", 0755) != 0 || (dir = open("going", O_RDONLY | O_DIRECTORY)) < 0 ||
        rmdir("going") != 0) {
        check("a removed directory", 0, errno);
        return;
    }
    fd = openat(dir, ".", O_TMPFILE | O_RDWR, 0600);
    want("a file with no name in a removed directory", fd, 0);
    want("a write of it", write(fd, "abc", 3), 0);
    want("a name for it elsewhere", linkat(fd, "", AT_FDCWD, "from-going", AT_EMPTY_PATH), 0);
    check("the mode of that name", mode_at(AT_FDCWD, "from-going") == 0600, 0);
    want("a new name in a removed directory", openat(dir, "x", O_CREAT | O_WRONLY, 0600), ENOENT);
    unlink("from-going");
    close(fd);
    close(dir);
}

/** One call for the entries of the directory `dir`, with room for `bytes`. */
static long entries(int dir, size_t bytes)
{
    char buf[1024];

    return syscall(SYS_getdents64, dir, buf, bytes);
}

/** `overlay-list`. */
static void row_overlay_list(void)
{
    int made, begun;

    report_part("overlay-list");
    if (mkdir("lower", 0755) != 0 || mkdir("lower/old", 0755) != 0 || mkdir("upper", 0755) != 0 ||
        mkdir("work", 0755) != 0 || mkdir("merged", 0755) != 0 ||
        mount("overlay", "merged", "overlay", 0, "lowerdir=lower,upperdir=upper,workdir=work") !=
            0) {
        check("an overlay", 0, errno);
        return;
    }
    if (mkdir("merged/new", 0755) != 0) {
        check("a directory of the overlay", 0, errno);
    }
    made = open("merged/new", O_RDONLY | O_DIRECTORY);
    begun = open("merged/old", O_RDONLY | O_DIRECTORY);
    check("the first entry of a listing", entries(begun, 24) == 24, 0);
    want("rmdir of an upper directory", rmdir("merged/new"), 0);
    want("rmdir of a lower directory", rmdir("merged/old"), 0);
    want("a listing of a removed directory", entries(made, 1024), ENOENT);
    want("the rest of a listing after the removal", entries(begun, 1024), ENOENT);
    close(made);
    close(begun);
    want("the end of the overlay", umount("merged"), 0);
}

/* A file handle with room for the bytes of any. */
union handle {
    struct file_handle head;
    char room[sizeof(struct file_handle) + MAX_HANDLE_SZ];
};

/** Ask for the handle of what `fd` holds into `*h`. */
static void take_handle(int fd, union handle *h)
{
    int id;

    h->head.handle_bytes = MAX_HANDLE_SZ;
    want("the handle", name_to_handle_at(fd, "", &h->head, &id, AT_EMPTY_PATH), 0);
}

/** Check that `h` opens the file that `fd` holds, of `links` names, and is
 * ESTALE once `fd`, which this closes, was its last hold. */
static void same_by_handle(const char *what, int fd, union handle *h, nlink_t links)
{
    struct stat a, b;
    int again = open_by_handle_at(AT_FDCWD, &h->head, O_RDONLY);

    want(what, again, 0);
    if (again >= 0) {
        check(what,
              fstat(fd, &a) == 0 && fstat(again, &b) == 0 && a.st_ino == b.st_ino &&
                  a.st_dev == b.st_dev && b.st_nlink == links,
              0);
        close(again);
    }
    close(fd);
    if (links == 0) {
        want("the handle after the last hold", open_by_handle_at(AT_FDCWD, &h->head, O_RDONLY),
             ESTALE);
    }
}

/** `handles`. */
static void row_handles(void)
{
    union handle h;
    int fd, dir;

    report_part("handles");
    make_file("kept");
    fd = open("kept", O_RDWR);
    take_handle(fd, &h);
    want("unlink of an open file", unlink("kept"), 0);
    same_by_handle("a removed file by its handle", fd, &h, 0);

    if (mkdir("kept", 0755) != 0) {
        check("the directory", 0, errno);
    }
    fd = open("kept", O_RDONLY | O_DIRECTORY);
    take_handle(fd, &h);
    want("rmdir of an open directory", rmdir("kept"), 0);
    same_by_handle("a removed directory by its handle", fd, &h, 0);

    dir = open(".", O_RDONLY | O_DIRECTORY);
    fd = openat(dir, ".", O_TMPFILE | O_RDWR, 0600);
    take_handle(fd, &h);
    want("a name for a file with none", linkat(fd, "", dir, "kept", AT_EMPTY_PATH), 0);
    same_by_handle("a file with its first name by its handle", fd, &h, 1);
    want("unlink of that name", unlink("kept"), 0);
    want("the handle after the name", open_by_handle_at(dir, &h.head, O_RDONLY), ESTALE);

    fd = openat(dir, ".", O_TMPFILE | O_RDWR, 0600);
    take_handle(fd, &h);
    same_by_handle("a file with no name by its handle", fd, &h, 0);
    close(dir);
}

int main(int argc, char **argv)
{
    int fd;

    probe_args(argc, argv);
    report_begin(report_case(environ, "guest.default.patherrmusl"));
    umask(022);
    if (unshare(CLONE_NEWNS) != 0 || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
        !mkdtemp(top)) {
        report_part("getcwd");
        check("a mount namespace and its directory", 0, errno);
        report_finish();
        return 1;
    }
    atexit(clean);
    if (mount("none", top, "tmpfs", 0, "mode=0755") != 0 || chdir(top) != 0 ||
        !getcwd(inside, sizeof(inside))) {
        check("the tmpfs", 0, errno);
    }
    fd = open("/", O_RDONLY | O_DIRECTORY);
    if (dup2(fd, FD_KEPT) != FD_KEPT || close(fd) != 0) {
        check("the descriptor", 0, errno);
    }
    row_getcwd();
    row_link();
    row_numbers();
    row_names();
    row_mount_points();
    row_sticky();
    row_link_order();
    row_object_links();
    row_pipe_links();
    row_node_links();
    row_link_tree();
    row_detached();
    row_outside_bind();
    row_long_paths();
    row_removed_dir();
    row_overlay_list();
    row_handles();
    report_finish();
    if (!failed) {
        printf("PATHERRMUSL OK\n");
    }
    return failed;
}
