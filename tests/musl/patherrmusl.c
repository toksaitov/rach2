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
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../probe_args.h"
#include "../probe_report.h"

#ifndef SYS_fchmodat2
#define SYS_fchmodat2 452
#endif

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

/** Leave the tmpfs, which goes with the program's namespace, and remove the
 * directory it was on. */
static void clean(void)
{
    (void)chdir("/");
    (void)umount2(top, MNT_DETACH);
    (void)rmdir(top);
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
    report_finish();
    if (!failed) {
        printf("PATHERRMUSL OK\n");
    }
    return failed;
}
