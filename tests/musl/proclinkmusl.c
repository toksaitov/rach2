/**
 * proclinkmusl: check that a path goes on past /proc/PID/fd/N, cwd and root,
 * and past /dev/fd/N, from the file or directory the link refers to, wherever
 * the link is in the path, as Linux's walk goes on from it.
 *
 * In a tmpfs it mounts, the probe opens a directory and, through
 * /proc/self/fd/N and /dev/fd/N, looks a file up, creates one, makes a
 * directory, renames a file into it and unlinks it; "." and ".." after the
 * link are the directory and its parent. The directory is then renamed: the
 * names through the descriptor still reach it while its old path names
 * nothing, chdir through the descriptor enters it, and a file opened through
 * it has a /proc link that names the file by its new path. An open file
 * moved to another directory has a link that names its new path, and once
 * unlinked that path and " (deleted)", as Linux's `d_path` gives. A directory
 * removed while open is still a directory with no names and no links, takes
 * no new name, opens again by "." relative to its descriptor, and is entered
 * by fchdir, by chdir through its descriptor's link and by chroot through it,
 * as a directory with a name is, and `..` climbs from it as the working
 * directory, to the directory it was in under that one's new name and not to a
 * new directory that has the old one. A child's working directory and root are
 * reached through /proc/PID/cwd and root, and ".." after cwd climbs from the
 * directory. A child of uid 1000 holds a directory open, dumpable again after
 * its setuid: root and another process
 * of uid 1000 reach it through /proc/PID/fd/N, and a process of uid 1001 is
 * refused with EACCES. Its /proc/PID/fd, mode 0500 and owned by uid and
 * gid 1000, is entered by chdir and by fchdir through an O_PATH descriptor
 * of uid 1000 and gid 1001, as Linux's proc_fd_permission judges the owner
 * whatever its group, and that process lstats a link in it; uid 1001 is
 * refused with EACCES all three ways. Once the holder is gone, fchdir
 * through such a descriptor still enters its fd
 * directory and gives ESRCH for its fdinfo directory. A
 * descriptor on a file or a pipe used as a directory is ENOTDIR, a closed one
 * ENOENT, and a descriptor on /dev reaches its devices. The links of a
 * directory and a file whose paths are longer than 64 bytes name them
 * whole, also for a directory opened with O_PATH through another's link.
 * /proc/thread-self names the calling thread, in the main thread and in a
 * second one, and /proc lists it and /proc/self as links, each with an inode
 * of its own. Both links of a proc mount whose PID namespace does not see
 * the probe are links to lstat, to fstat through O_PATH and O_NOFOLLOW, and
 * ENOENT to readlink and to stat.
 *
 * A directory open below a bind mount finds its names, and is entered by
 * fchdir, once a directory above the bind's source has another name, by a
 * rename or by an exchange, and mountinfo then gives the bind's root by that
 * name. getcwd, /proc/self/cwd and the link of a descriptor on the working
 * directory give its new path after a rename above it, of a directory or of
 * one with a mount below it. Below a mount unmounted with MNT_DETACH, and
 * outside the caller's root, getcwd(2) puts "(unreachable)" before the path,
 * which the C library answers with ENOENT, and the links give the path alone.
 * The path outside the root is the one from the top of the mounts, which is
 * longer than the probe's own when its root was entered by chroot, as a
 * native run's is: it ends with the probe's path of the directory, and
 * leads to the directory from the top.
 *
 * Prints "PROCLINKMUSL OK" on success and "PROCLINKMUSL FAIL (detail)"
 * otherwise. Uids 1000 and 1001 are the NEW of each when a native run gives
 * `ids=OLD:NEW,...` (tests/native/Readme.md).
 *
 * etude's report (probe_report.h), for the case ETUDE_CASE names, has an
 * assertion for each row in order, a setup step joined to the row after it:
 * `fd-directory`, `lookup`, `dots`, `create`, `mkdir`, `rename`, `unlink`,
 * `renamed-lookup`, `renamed-mkdir`, `renamed-chdir`, `renamed-file-link`,
 * `moved-file-link`, `deleted-file-link`, `removed-lookup`, `removed-links`,
 * `removed-create`, `removed-cwd`, `removed-dot`, `removed-link`,
 * `removed-dotdot`, `file-notdir`, `pipe-notdir`, `closed-enoent`,
 * `dev-through`, `fd-own-device`, `cwd-root-other`, `cwd-root-self`,
 * `fd-other-root`, `fd-other-same-uid`, `fd-other-eacces`, `fd-dir-owner`,
 * `fd-dir-eacces`, `fd-dir-ended`, `long-link`, `long-removal`, `thread-self`,
 * `self-inodes`, `self-other-ns`, `bind-above-renamed`, `bind-above-swapped`,
 * `bind-root-shown`, `cwd-above-renamed`, `cwd-mount-moved`, `cwd-unmounted`,
 * `cwd-outside-root` and `cleanup`. The first failure fails its assertion and
 * leaves the rest not run.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../probe_args.h"
#include "../probe_report.h"

#define TOP "/tmp/proclinkmusl"

/** Report one failed check and return 1, the probe's failure status. */
static int fail(const char *what)
{
    char why[96];

    snprintf(why, sizeof(why), "%s: errno %d", what, errno);
    printf("PROCLINKMUSL FAIL (%s)\n", why);
    report_stop(why);
    return 1;
}

/** Report a child that failed at `step`, its exit status (-1 for one that
 * did not exit), and return 1. */
static int fail_step(const char *what, int step)
{
    char why[96];

    snprintf(why, sizeof(why), "%s: step %d", what, step);
    printf("PROCLINKMUSL FAIL (%s)\n", why);
    report_stop(why);
    return 1;
}

/** Whether a call that returned `rc` failed with `want`. */
static int refused(int rc, int want)
{
    return rc == -1 && errno == want;
}

/** Whether the file at `path` has exactly the bytes of `want`, at most 32. */
static int holds(const char *path, const char *want)
{
    char buf[32];
    int fd = open(path, O_RDONLY);
    ssize_t n;

    if (fd < 0) {
        return 0;
    }
    n = read(fd, buf, sizeof(buf));
    close(fd);
    return n == (ssize_t)strlen(want) && memcmp(buf, want, (size_t)n) == 0;
}

/** Write `text` to the file at `path`, created or truncated; 1, or 0. */
static int put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    int ok = fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text);

    if (fd >= 0) {
        close(fd);
    }
    return ok;
}

/** Whether `a` and `b` name one file. */
static int same_file(const char *a, const char *b)
{
    struct stat sa, sb;

    return stat(a, &sa) == 0 && stat(b, &sb) == 0 && sa.st_dev == sb.st_dev &&
           sa.st_ino == sb.st_ino;
}

/** Whether `path` names a directory. */
static int is_dir(const char *path)
{
    struct stat st;

    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/** Whether the working directory is `want`. */
static int cwd_is(const char *want)
{
    char buf[64];

    return getcwd(buf, sizeof(buf)) != NULL && strcmp(buf, want) == 0;
}

/** The exit status of the child `pid`, or -1 for one that did not exit. */
static int child_status(pid_t pid)
{
    int status;

    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) {
        return -1;
    }
    return WEXITSTATUS(status);
}

/** The path `head`/`n`/`rest` in `buf` of 96 bytes, which it returns:
 * "/proc/self/fd", 3 and "f" make "/proc/self/fd/3/f". */
static const char *at(char *buf, const char *head, int n, const char *rest)
{
    snprintf(buf, 96, "%s/%d/%s", head, n, rest);
    return buf;
}

/**
 * Check lookup, create, mkdir, rename and unlink through the descriptor `d`
 * on TOP/d, by /proc/self/fd/N and by /dev/fd/N, and "." and ".." after the
 * link. Returns 0, or 1 after printing the failure.
 */
static int through(int d)
{
    char a[96], b[96];

    if (!holds(at(a, "/proc/self/fd", d, "f"), "one") || !holds(at(a, "/dev/fd", d, "f"), "one")) {
        return fail("a lookup through the link");
    }
    report_held();
    if (!same_file(at(a, "/proc/self/fd", d, "."), TOP "/d") ||
        !same_file(at(a, "/proc/self/fd", d, ".."), TOP)) {
        return fail("dots after the link");
    }
    report_held();
    if (!put(at(a, "/proc/self/fd", d, "new"), "two") || !holds(TOP "/d/new", "two")) {
        return fail("a create through the link");
    }
    report_held();
    if (mkdir(at(a, "/proc/self/fd", d, "sub"), 0755) != 0 || !is_dir(TOP "/d/sub")) {
        return fail("a mkdir through the link");
    }
    report_held();
    if (rename(at(a, "/proc/self/fd", d, "new"), at(b, "/dev/fd", d, "sub/moved")) != 0 ||
        !holds(TOP "/d/sub/moved", "two") || !refused(access(TOP "/d/new", F_OK), ENOENT)) {
        return fail("a rename through the link");
    }
    report_held();
    if (unlink(at(a, "/proc/self/fd", d, "sub/moved")) != 0 ||
        !refused(access(TOP "/d/sub/moved", F_OK), ENOENT)) {
        return fail("an unlink through the link");
    }
    report_held();
    return 0;
}

/** Whether the link `path`, from the directory `dir` unless it is absolute,
 * reads `want`. */
static int reads(int dir, const char *path, const char *want)
{
    char target[PATH_MAX];
    ssize_t n = readlinkat(dir, path, target, sizeof(target));

    return n == (ssize_t)strlen(want) && memcmp(target, want, (size_t)n) == 0;
}

/** Whether the /proc link of the descriptor `fd` reads `want`. */
static int link_is(int fd, const char *want)
{
    char a[96];

    snprintf(a, sizeof(a), "/proc/self/fd/%d", fd);
    return reads(AT_FDCWD, a, want);
}

/**
 * Rename TOP/d, which `d` is open on, to TOP/d2, and check that the names
 * through `d` reach the directory while its old path names nothing; that
 * chdir through `d` enters it under its new path; and that a file opened
 * through `d` has a /proc link that names it by its new path. Returns 0, or
 * 1 after printing the failure.
 */
static int renamed(int d)
{
    char a[96], target[64];
    int f;
    ssize_t n;

    if (rename(TOP "/d", TOP "/d2") != 0) {
        return fail("the rename of the directory");
    }
    if (!holds(at(a, "/proc/self/fd", d, "f"), "one") ||
        !refused(access(TOP "/d/f", F_OK), ENOENT)) {
        return fail("a lookup through the link to a renamed directory");
    }
    report_held();
    if (mkdir(at(a, "/proc/self/fd", d, "sub2"), 0755) != 0 || !is_dir(TOP "/d2/sub2") ||
        !same_file(at(a, "/proc/self/fd", d, ".."), TOP)) {
        return fail("a mkdir through the link to a renamed directory");
    }
    report_held();
    if (chdir(at(a, "/proc/self/fd", d, "sub2")) != 0 || !cwd_is(TOP "/d2/sub2") ||
        chdir("/") != 0) {
        return fail("a chdir through the link");
    }
    report_held();
    f = open(at(a, "/proc/self/fd", d, "f"), O_RDONLY);
    if (f < 0) {
        return fail("an open through the link");
    }
    snprintf(a, sizeof(a), "/proc/self/fd/%d", f);
    n = readlink(a, target, sizeof(target));
    close(f);
    if (n != (ssize_t)strlen(TOP "/d2/f") || memcmp(target, TOP "/d2/f", (size_t)n) != 0) {
        return fail("the link of a file opened through a link");
    }
    report_held();
    if (!put(TOP "/d2/named", "n") || (f = open(TOP "/d2/named", O_RDONLY)) < 0) {
        return fail("the file to move");
    }
    if (!link_is(f, TOP "/d2/named") || rename(TOP "/d2/named", TOP "/moved") != 0 ||
        !link_is(f, TOP "/moved")) {
        close(f);
        return fail("the link of an open file moved to another directory");
    }
    report_held();
    if (unlink(TOP "/moved") != 0 || !link_is(f, TOP "/moved (deleted)")) {
        close(f);
        return fail("the link of an open file unlinked");
    }
    close(f);
    report_held();
    return 0;
}

/**
 * Check that the /proc links of a directory and a file whose paths are
 * longer than 64 bytes name them whole, as Linux's do: the directory opened
 * with O_PATH, a directory made through its link and opened with O_PATH
 * through it, as a program that pins a path by its directories does, and a
 * file made there through that one's link. Returns 0, or 1 after printing
 * the failure.
 */
static int long_paths(void)
{
    char dir[160], sub[176], file[192], a[96];
    int d, s, f, bad;

    snprintf(dir, sizeof(dir), "%s/%s", TOP,
             "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
    snprintf(sub, sizeof(sub), "%s/sub", dir);
    snprintf(file, sizeof(file), "%s/file", sub);
    if (mkdir(dir, 0755) != 0 || (d = open(dir, O_PATH | O_DIRECTORY)) < 0) {
        return fail("the directory of a long path");
    }
    if (mkdir(at(a, "/proc/self/fd", d, "sub"), 0755) != 0 ||
        (s = open(a, O_PATH | O_DIRECTORY | O_NOFOLLOW)) < 0) {
        close(d);
        return fail("a directory of a long path made through the link");
    }
    f = open(at(a, "/proc/self/fd", s, "file"), O_WRONLY | O_CREAT | O_EXCL, 0644);
    bad = !link_is(d, dir) || !link_is(s, sub) || f < 0 || !link_is(f, file);
    if (f >= 0) {
        close(f);
    }
    close(s);
    close(d);
    if (bad) {
        return fail("the link of a long path");
    }
    report_held();
    if (unlink(file) != 0 || rmdir(sub) != 0 || rmdir(dir) != 0) {
        return fail("the removal of the long path");
    }
    report_held();
    return 0;
}

/**
 * Check that a directory removed while a descriptor is open on it is still a
 * directory through the descriptor, with no names in it and no links, and
 * that no name is made in it: a create through /proc/self/fd/N or by openat
 * on the descriptor and a mkdir through the link are each ENOENT, as on
 * Linux. A working directory removed under the probe takes no create either,
 * and `..` from it climbs to TOP. Returns 0, or 1 after printing the
 * failure.
 */
static int removed(void)
{
    struct stat st;
    char a[96];
    int e;

    if (mkdir(TOP "/e", 0755) != 0 || (e = open(TOP "/e", O_RDONLY | O_DIRECTORY)) < 0 ||
        rmdir(TOP "/e") != 0) {
        return fail("the removed directory");
    }
    if (!is_dir(at(a, "/proc/self/fd", e, ".")) ||
        !refused(open(at(a, "/proc/self/fd", e, "f"), O_RDONLY), ENOENT)) {
        close(e);
        return fail("a lookup through the link to a removed directory");
    }
    report_held();
    if (fstat(e, &st) != 0 || st.st_nlink != 0) {
        close(e);
        return fail("the links of a removed directory");
    }
    report_held();
    if (!refused(open(at(a, "/proc/self/fd", e, "f"), O_WRONLY | O_CREAT, 0644), ENOENT) ||
        !refused(openat(e, "f", O_WRONLY | O_CREAT, 0644), ENOENT) ||
        !refused(mkdir(at(a, "/proc/self/fd", e, "s"), 0755), ENOENT)) {
        close(e);
        return fail("a name made in a removed directory");
    }
    report_held();
    close(e);
    if (mkdir(TOP "/w", 0755) != 0 || chdir(TOP "/w") != 0 || rmdir(TOP "/w") != 0 ||
        !refused(open("f", O_WRONLY | O_CREAT, 0644), ENOENT) || chdir("..") != 0 || !cwd_is(TOP) ||
        chdir("/") != 0) {
        chdir("/");
        return fail("a removed working directory");
    }
    report_held();
    return 0;
}

/**
 * Check that a directory removed while a descriptor is open on it, after a move
 * to another directory, is reached by "." relative to the descriptor, as `ls`
 * and `rm -r` open one: open gives the directory itself, which lists as ENOENT
 * and whose /proc link has its last path; fstatat finds it with no links; and
 * fchdir enters it, from where "." opens it, getcwd is ENOENT and `..` is the
 * directory it was last in. Returns 0, or 1 after printing the failure.
 */
static int removed_dot(void)
{
    struct stat was, st;
    char buf[256];
    int e, again, ok;

    if (mkdir(TOP "/e", 0755) != 0 || mkdir(TOP "/m", 0755) != 0 ||
        (e = open(TOP "/e", O_RDONLY | O_DIRECTORY)) < 0 || rename(TOP "/e", TOP "/m/g") != 0 ||
        rmdir(TOP "/m/g") != 0 || fstat(e, &was) != 0) {
        return fail("the directory removed after a move");
    }
    again = openat(e, ".", O_RDONLY | O_DIRECTORY);
    ok = again >= 0 && fstat(again, &st) == 0 && st.st_ino == was.st_ino &&
         refused((int)syscall(SYS_getdents64, again, buf, sizeof(buf)), ENOENT) &&
         link_is(again, TOP "/m/g (deleted)") && fstatat(e, ".", &st, 0) == 0 &&
         st.st_ino == was.st_ino && st.st_nlink == 0;
    close(again);
    ok = ok && fchdir(e) == 0 && (again = open(".", O_RDONLY | O_DIRECTORY)) >= 0 &&
         close(again) == 0 && syscall(SYS_getcwd, buf, sizeof(buf)) == -1 && errno == ENOENT &&
         chdir("..") == 0 && cwd_is(TOP "/m");
    close(e);
    if (chdir("/") != 0 || rmdir(TOP "/m") != 0 || !ok) {
        return fail("\".\" of a removed directory");
    }
    report_held();
    return 0;
}

/** Whether a child that calls chroot through the link of the descriptor `fd`
 * has the directory `fd` refers to for its root, from where ".." leads no
 * further.
 */
static int roots_by_link(int fd)
{
    struct stat was, st;
    char a[96];
    pid_t child = fork();

    if (child == 0) {
        snprintf(a, sizeof(a), "/proc/self/fd/%d", fd);
        _exit(fstat(fd, &was) == 0 && chroot(a) == 0 && chdir("/") == 0 && stat("/", &st) == 0 &&
                      st.st_ino == was.st_ino && stat("/..", &st) == 0 && st.st_ino == was.st_ino
                  ? 0
                  : 1);
    }
    return child > 0 && child_status(child) == 0;
}

/**
 * Check that chdir and chroot through the /proc link of a descriptor enter the
 * directory it refers to: chdir one that was removed, where getcwd is then
 * ENOENT, no name can be made and `..` is the directory it was in, and chroot
 * one with a name and one without. Returns 0, or 1 after printing the failure.
 */
static int removed_link(void)
{
    char a[96], buf[256];
    int e, m, ok;

    if (mkdir(TOP "/m", 0755) != 0 || mkdir(TOP "/m/h", 0755) != 0 ||
        (m = open(TOP "/m", O_RDONLY | O_DIRECTORY)) < 0 ||
        (e = open(TOP "/m/h", O_RDONLY | O_DIRECTORY)) < 0 || rmdir(TOP "/m/h") != 0) {
        return fail("the removed directory with a link");
    }
    snprintf(a, sizeof(a), "/proc/self/fd/%d", e);
    ok = chdir(a) == 0 && syscall(SYS_getcwd, buf, sizeof(buf)) == -1 && errno == ENOENT &&
         refused(mkdir("x", 0755), ENOENT) && chdir("..") == 0 && cwd_is(TOP "/m") &&
         chdir("/") == 0 && roots_by_link(m) && roots_by_link(e);
    close(e);
    close(m);
    if (chdir("/") != 0 || rmdir(TOP "/m") != 0 || !ok) {
        return fail("chdir or chroot by a descriptor's link");
    }
    report_held();
    return 0;
}

/**
 * Check that `..` of a removed working directory is the directory it was in,
 * by a path relative to the working directory and to a descriptor of it, once
 * that directory has another name and a new directory has its old one: both
 * find the renamed directory, and chdir("..") enters it. Returns 0, or 1 after
 * printing the failure.
 */
static int removed_dotdot(void)
{
    struct stat was, st;
    int fd, ok;

    if (mkdir(TOP "/q", 0755) != 0 || mkdir(TOP "/q/c", 0755) != 0 || chdir(TOP "/q/c") != 0 ||
        (fd = open(".", O_RDONLY | O_DIRECTORY)) < 0 || rmdir(TOP "/q/c") != 0 ||
        rename(TOP "/q", TOP "/q2") != 0 || mkdir(TOP "/q", 0755) != 0 ||
        stat(TOP "/q2", &was) != 0) {
        return fail("the removed directory below a renamed one");
    }
    ok = stat("..", &st) == 0 && st.st_ino == was.st_ino && fstatat(fd, "..", &st, 0) == 0 &&
         st.st_ino == was.st_ino && chdir("..") == 0 && cwd_is(TOP "/q2");
    close(fd);
    if (chdir("/") != 0 || rmdir(TOP "/q") != 0 || rmdir(TOP "/q2") != 0 || !ok) {
        return fail("\"..\" of a removed working directory");
    }
    report_held();
    return 0;
}

/** The rows of a removed directory, in the report's order: 0, or 1 at the
 * first that fails. */
static int removed_rows(void)
{
    return removed() || removed_dot() || removed_link() || removed_dotdot();
}

/**
 * Check descriptors no path goes on past: on a file and on a pipe, ENOTDIR
 * for a lookup and a mkdir; a closed one, ENOENT. A descriptor on /dev, a
 * directory with no node, reaches /dev/null. A pipe and a socket have device
 * numbers of their own, which are not the root's, the tmpfs's or each
 * other's, so that the pair of device and inode number of one is no file's.
 * Returns 0, or 1 after printing the failure.
 */
static int not_dirs(void)
{
    struct stat sp, ss, sr, st;
    char a[96];
    int p[2], s[2];
    int f = open(TOP "/plain", O_RDONLY);
    int dev = open("/dev", O_RDONLY | O_DIRECTORY);
    int null;

    if (f < 0 || dev < 0 || pipe(p) != 0) {
        return fail("the descriptors");
    }
    if (!refused(open(at(a, "/proc/self/fd", f, "x"), O_RDONLY), ENOTDIR) ||
        !refused(mkdir(at(a, "/proc/self/fd", f, "x"), 0755), ENOTDIR) ||
        !refused(open(at(a, "/dev/fd", f, "x"), O_RDONLY), ENOTDIR)) {
        return fail("a file used as a directory");
    }
    report_held();
    if (!refused(open(at(a, "/proc/self/fd", p[0], "x"), O_RDONLY), ENOTDIR)) {
        return fail("a pipe used as a directory");
    }
    report_held();
    if (!refused(open(at(a, "/proc/self/fd", 999, "x"), O_RDONLY), ENOENT)) {
        return fail("a closed descriptor");
    }
    report_held();
    null = open(at(a, "/proc/self/fd", dev, "null"), O_WRONLY);
    if (null < 0 || write(null, "x", 1) != 1) {
        return fail("a device through a link to /dev");
    }
    report_held();
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, s) != 0 || fstat(p[0], &sp) != 0 ||
        fstat(s[0], &ss) != 0 || stat("/", &sr) != 0 || stat(TOP, &st) != 0) {
        return fail("the stat of a pipe, a socket, the root and the tmpfs");
    }
    if (sp.st_dev == sr.st_dev || sp.st_dev == st.st_dev || ss.st_dev == sr.st_dev ||
        ss.st_dev == st.st_dev || sp.st_dev == ss.st_dev) {
        errno = 0;
        return fail("a pipe's and a socket's device numbers are their own");
    }
    report_held();
    close(s[0]);
    close(s[1]);
    close(null);
    close(dev);
    close(f);
    close(p[0]);
    close(p[1]);
    return 0;
}

/**
 * Release and reap the held child `pid`: close `ready`, the read end of the
 * pipe it signals on, and `go`, the write end of the one it waits on, so that
 * a child still waiting reads end of file and exits. Returns the child's exit
 * status, or -1 when `pid` is a failed fork's or the child did not exit.
 */
static int let_go(pid_t pid, int ready, int go)
{
    close(ready);
    close(go);
    return pid > 0 ? child_status(pid) : -1;
}

/**
 * Check /proc/PID/cwd and root of a child whose working directory is
 * TOP/d2/sub2 and whose root is TOP/d2: a file through each, and ".." after
 * cwd, which climbs from the directory. Two pipes hold the child in place
 * while the parent looks. Returns 0, or 1 after printing the failure.
 */
static int cwd_root(void)
{
    char a[96];
    int ready[2], go[2];
    char c = 0;
    pid_t pid;
    int ok;

    if (pipe(ready) != 0 || pipe(go) != 0) {
        return fail("the pipes");
    }
    pid = fork();
    if (pid == 0) {
        close(ready[0]);
        close(go[1]);
        if (chdir(TOP "/d2/sub2") != 0 || chroot(TOP "/d2") != 0) {
            _exit(2);
        }
        if (write(ready[1], &c, 1) != 1 || read(go[0], &c, 1) != 1) {
            _exit(3);
        }
        _exit(0);
    }
    close(ready[1]);
    close(go[0]);
    if (pid < 0 || read(ready[0], &c, 1) != 1) {
        let_go(pid, ready[0], go[1]);
        return fail("the child's start");
    }
    ok = holds(at(a, "/proc", pid, "cwd/../f"), "one") &&
         holds(at(a, "/proc", pid, "root/f"), "one") &&
         same_file(at(a, "/proc", pid, "root/sub2"), TOP "/d2/sub2");
    ok = write(go[1], &c, 1) == 1 && ok;
    if (let_go(pid, ready[0], go[1]) != 0 || !ok) {
        return fail("another process's cwd and root");
    }
    report_held();
    if (chdir(TOP "/d2/sub2") != 0 || !holds("/proc/self/cwd/../f", "one") ||
        !holds("/proc/self/root" TOP "/d2/f", "one") || chdir("/") != 0) {
        return fail("the caller's cwd and root");
    }
    report_held();
    return 0;
}

/**
 * Fork a child that takes the uid and gid `id` and opens the file at `path`:
 * 0 when that succeeds with `want` 0 or fails with errno `want`, 1 when the
 * child cannot be made, its step otherwise.
 */
static int as_user(int id, const char *path, int want)
{
    pid_t pid = fork();
    int fd;

    if (pid < 0) {
        return 1;
    }
    if (pid == 0) {
        if (setgid((gid_t)id) != 0 || setuid((uid_t)id) != 0) {
            _exit(2);
        }
        fd = open(path, O_RDONLY);
        if (want == 0) {
            _exit(fd >= 0 ? 0 : 3);
        }
        _exit(refused(fd, want) ? 0 : 4);
    }
    return child_status(pid);
}

/**
 * Check another process's /proc/PID/fd/N: a child of uid 1000, dumpable
 * again after its setuid, which clears the flag as Linux's commit_creds
 * does, holds TOP/d2 open, and root and a process of uid 1000 reach TOP/d2/f
 * through its link,
 * where a process of uid 1001 is refused with EACCES. Returns 0, or 1 after
 * printing the failure; the step that failed says which of the three it is.
 */
static int other_process(void)
{
    char a[96];
    int ready[2], go[2];
    char c = 0;
    pid_t pid;
    int d = -1, st, sent;

    if (pipe(ready) != 0 || pipe(go) != 0) {
        return fail("the pipes");
    }
    pid = fork();
    if (pid == 0) {
        close(ready[0]);
        close(go[1]);
        if (setgid((gid_t)probe_id(1000)) != 0 || setuid((uid_t)probe_id(1000)) != 0 ||
            prctl(PR_SET_DUMPABLE, 1, 0, 0, 0) != 0 || (d = open(TOP "/d2", O_RDONLY)) < 0) {
            _exit(2);
        }
        if (write(ready[1], &d, sizeof(d)) != sizeof(d) || read(go[0], &c, 1) != 1) {
            _exit(3);
        }
        _exit(0);
    }
    close(ready[1]);
    close(go[0]);
    if (pid < 0 || read(ready[0], &d, sizeof(d)) != sizeof(d)) {
        let_go(pid, ready[0], go[1]);
        return fail("the child's start");
    }
    snprintf(a, sizeof(a), "/proc/%d/fd/%d/f", (int)pid, d);
    if (!holds(a, "one")) {
        st = 10;
    } else {
        st = as_user((int)probe_id(1000), a, 0);
        if (st == 0) {
            st = as_user((int)probe_id(1001), a, EACCES);
            st = st == 0 ? 0 : 20 + st;
        }
    }
    sent = write(go[1], &c, 1) == 1;
    if (let_go(pid, ready[0], go[1]) != 0 || !sent) {
        return fail("the holder of the descriptor");
    }
    if (st != 10) {
        report_held();
    }
    if (st == 0 || st > 10) {
        report_held();
    }
    if (st == 0) {
        report_held();
    }
    return st == 0 ? 0 : fail_step("another process's descriptor", st);
}

/**
 * In a child of uid `uid` and gid `gid`, enter `dir`, another process's
 * /proc/PID/fd, by chdir and by fchdir through an O_PATH descriptor, and
 * lstat its link `fd`: 0 when all three succeed with `want` 0 or fail with
 * errno `want`, 1 when the child cannot be made, its step otherwise. The
 * lstat takes only the directory's check, as Linux's link inode has no
 * permission of its own.
 */
static int fd_dir_enter(int uid, int gid, const char *dir, int fd, int want)
{
    char link[96];
    struct stat st;
    pid_t pid = fork();
    int o, rc;

    if (pid < 0) {
        return 1;
    }
    if (pid == 0) {
        if (setgid((gid_t)gid) != 0 || setuid((uid_t)uid) != 0) {
            _exit(2);
        }
        o = open(dir, O_PATH | O_DIRECTORY);
        if (o < 0) {
            _exit(3);
        }
        rc = chdir(dir);
        if (want == 0 ? rc != 0 : !refused(rc, want)) {
            _exit(4);
        }
        rc = fchdir(o);
        if (want == 0 ? rc != 0 : !refused(rc, want)) {
            _exit(want == 0 ? 5 : 6);
        }
        snprintf(link, sizeof(link), "%s/%d", dir, fd);
        rc = lstat(link, &st);
        if (want == 0) {
            _exit(rc == 0 && S_ISLNK(st.st_mode) ? 0 : 7);
        }
        _exit(refused(rc, want) ? 0 : 8);
    }
    return child_status(pid);
}

/**
 * In a child of uid 1000 and gid 1001, open O_PATH descriptors of `dir` and
 * `info`, the fd and fdinfo directories of the held child `owner`, then
 * release and reap `owner` (`let_go` on `ready` and `go`) and fchdir through
 * each: 0 when the fd directory is entered and the fdinfo one is ESRCH, 40
 * plus the child's step otherwise, or -1 when the child could not be made or
 * `owner` did not end well. `owner` is released and reaped, and `ready` and
 * `go` closed, on every path.
 */
static int fd_dir_ended(pid_t owner, int ready, int go, const char *dir, const char *info)
{
    int seen[2], gone[2];
    char c = 0;
    pid_t late;
    int st, fo, io, opened, ended;

    if (pipe(seen) != 0) {
        let_go(owner, ready, go);
        return -1;
    }
    if (pipe(gone) != 0) {
        close(seen[0]);
        close(seen[1]);
        let_go(owner, ready, go);
        return -1;
    }
    late = fork();
    if (late == 0) {
        close(ready);
        close(go);
        close(seen[0]);
        close(gone[1]);
        if (setgid((gid_t)probe_id(1001)) != 0 || setuid((uid_t)probe_id(1000)) != 0) {
            _exit(2);
        }
        fo = open(dir, O_PATH | O_DIRECTORY);
        io = open(info, O_PATH | O_DIRECTORY);
        if (fo < 0 || io < 0 || write(seen[1], &c, 1) != 1 || read(gone[0], &c, 1) != 1) {
            _exit(3);
        }
        if (fchdir(fo) != 0) {
            _exit(4);
        }
        _exit(refused(fchdir(io), ESRCH) ? 0 : 5);
    }
    close(seen[1]);
    close(gone[0]);
    opened = late > 0 && read(seen[0], &c, 1) == 1;
    ended = write(go, &c, 1) == 1;
    ended = let_go(owner, ready, go) == 0 && ended;
    if (opened && ended && write(gone[1], &c, 1) != 1) {
        ended = 0;
    }
    close(seen[0]);
    close(gone[1]);
    st = late > 0 ? child_status(late) : -1;
    if (late < 0 || !ended) {
        return -1;
    }
    return st == 0 ? 0 : 40 + st;
}

/**
 * Check the search of another process's /proc/PID/fd, mode 0500, whose
 * owner is a dumpable child of uid and gid 1000: a process of uid 1000 and
 * gid 1001 enters it by chdir and by fchdir, as Linux's proc_fd_permission
 * judges the owner whatever its group, and lstats the link of the child's
 * descriptor `go[0]`, and one of uid 1001 gets EACCES all three ways; and
 * once the child is reaped, the fd directory is entered and the
 * fdinfo one is ESRCH through descriptors opened before (`fd_dir_ended`).
 * Returns 0, or 1 after printing the failure; the step says which check
 * failed.
 */
static int fd_dir_search(void)
{
    char dir[64], info[64];
    int ready[2], go[2];
    char c = 0;
    pid_t pid;
    int st, sent;

    if (pipe(ready) != 0 || pipe(go) != 0) {
        return fail("the pipes of the fd directory's search");
    }
    pid = fork();
    if (pid == 0) {
        close(ready[0]);
        close(go[1]);
        if (setgid((gid_t)probe_id(1000)) != 0 || setuid((uid_t)probe_id(1000)) != 0 ||
            prctl(PR_SET_DUMPABLE, 1, 0, 0, 0) != 0 || write(ready[1], &c, 1) != 1 ||
            read(go[0], &c, 1) != 1) {
            _exit(2);
        }
        _exit(0);
    }
    close(ready[1]);
    close(go[0]);
    if (pid < 0 || read(ready[0], &c, 1) != 1) {
        let_go(pid, ready[0], go[1]);
        return fail("the fd directory's owner");
    }
    snprintf(dir, sizeof(dir), "/proc/%d/fd", (int)pid);
    snprintf(info, sizeof(info), "/proc/%d/fdinfo", (int)pid);
    st = fd_dir_enter((int)probe_id(1000), (int)probe_id(1001), dir, go[0], 0);
    if (st == 0) {
        report_held();
        st = fd_dir_enter((int)probe_id(1001), (int)probe_id(1001), dir, go[0], EACCES);
        st = st == 0 ? 0 : 20 + st;
    }
    if (st == 0) {
        report_held();
        st = fd_dir_ended(pid, ready[0], go[1], dir, info);
    } else {
        sent = write(go[1], &c, 1) == 1;
        if (let_go(pid, ready[0], go[1]) != 0 || !sent) {
            st = -1;
        }
    }
    if (st < 0) {
        return fail("the fd directory's owner's end");
    }
    if (st == 0) {
        report_held();
    }
    return st == 0 ? 0 : fail_step("another process's fd directory", st);
}

/**
 * Check /proc/thread-self from the calling thread: its text is
 * "PID/task/TID", unfollowed it is a link with an inode of its own,
 * followed it is /proc/self/task/TID, and its stat file is the thread's.
 * Returns 0, or the number of the first check that failed.
 */
static int thread_self_of_caller(void)
{
    char want[48], text[48], dir[48];
    struct stat lst, proc;
    long tid = syscall(SYS_gettid);
    ssize_t n;
    int fd;

    snprintf(want, sizeof(want), "%d/task/%ld", (int)getpid(), tid);
    n = readlink("/proc/thread-self", text, sizeof(text));
    if (n != (ssize_t)strlen(want) || memcmp(text, want, (size_t)n) != 0) {
        return 1;
    }
    if (lstat("/proc/thread-self", &lst) != 0 || !S_ISLNK(lst.st_mode) ||
        stat("/proc", &proc) != 0 || lst.st_ino == proc.st_ino) {
        return 2;
    }
    snprintf(dir, sizeof(dir), "/proc/self/task/%ld", tid);
    if (!is_dir("/proc/thread-self") || !same_file("/proc/thread-self", dir)) {
        return 3;
    }
    snprintf(want, sizeof(want), "%ld (", tid);
    fd = open("/proc/thread-self/stat", O_RDONLY);
    n = fd < 0 ? -1 : read(fd, text, sizeof(text));
    if (fd >= 0) {
        close(fd);
    }
    if (n < (ssize_t)strlen(want) || memcmp(text, want, strlen(want)) != 0) {
        return 4;
    }
    return 0;
}

/** The second thread of `thread_self`: its checks' result as a pointer. */
static void *thread_self_thread(void *arg)
{
    (void)arg;
    return (void *)(long)thread_self_of_caller();
}

/**
 * Check /proc/thread-self from the main thread, whose thread ID is the
 * process's, and from a second thread, whose is its own, as Linux's
 * fs/proc/thread_self.c gives the link. Returns 0, or 1 after printing the
 * failure.
 */
static int thread_self(void)
{
    pthread_t t;
    void *res = (void *)-1L;
    int st = thread_self_of_caller();

    if (st == 0 && (pthread_create(&t, NULL, thread_self_thread, NULL) != 0 ||
                    pthread_join(t, &res) != 0 || res != NULL)) {
        st = res == (void *)-1L ? 9 : 10 + (int)(long)res;
    }
    if (st != 0) {
        return fail_step("/proc/thread-self", st);
    }
    report_held();
    return 0;
}

/**
 * Check that /proc lists `self` and `thread-self` as links, each with the
 * inode lstat gives it, which is neither /proc's nor the other's, as Linux's
 * self_inum and thread_self_inum are each a number of its own. Returns 0, or
 * 1 after printing the failure.
 */
static int self_inodes(void)
{
    struct stat proc, self, thread;
    struct dirent *e;
    DIR *d;
    int seen = 0;

    if (stat("/proc", &proc) != 0 || lstat("/proc/self", &self) != 0 ||
        lstat("/proc/thread-self", &thread) != 0 || self.st_ino == proc.st_ino ||
        thread.st_ino == proc.st_ino || self.st_ino == thread.st_ino) {
        return fail("the inodes of /proc/self and /proc/thread-self");
    }
    d = opendir("/proc");
    if (!d) {
        return fail("the listing of /proc");
    }
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, "self") == 0 && e->d_type == DT_LNK && e->d_ino == self.st_ino) {
            seen |= 1;
        }
        if (strcmp(e->d_name, "thread-self") == 0 && e->d_type == DT_LNK &&
            e->d_ino == thread.st_ino) {
            seen |= 2;
        }
    }
    closedir(d);
    if (seen != 3) {
        return fail_step("the entries of /proc/self and /proc/thread-self", seen);
    }
    report_held();
    return 0;
}

/**
 * Check one self link `path` of a proc mount whose PID namespace does not
 * see the caller, which has lstat'ed /proc's link of the same name into
 * `own`: it lstats as a link with that inode, opens with O_PATH and
 * O_NOFOLLOW and fstats as the same link, and gives ENOENT to readlink, to
 * readlinkat of the descriptor and to stat, which follows it. Returns 0, or
 * the number of the first check that failed.
 */
static int unseen_link(const char *path, const struct stat *own)
{
    struct stat lst, fst;
    char text[32];
    int fd, ok;

    if (lstat(path, &lst) != 0 || !S_ISLNK(lst.st_mode) || lst.st_ino != own->st_ino) {
        return 1;
    }
    fd = open(path, O_PATH | O_NOFOLLOW);
    if (fd < 0) {
        return 2;
    }
    ok = fstat(fd, &fst) == 0 && S_ISLNK(fst.st_mode) && fst.st_ino == lst.st_ino &&
         fst.st_dev == lst.st_dev;
    if (ok && !refused((int)readlinkat(fd, "", text, sizeof(text)), ENOENT)) {
        ok = -1;
    }
    close(fd);
    if (ok != 1) {
        return ok == 0 ? 3 : 4;
    }
    if (!refused((int)readlink(path, text, sizeof(text)), ENOENT)) {
        return 5;
    }
    return refused(stat(path, &lst), ENOENT) ? 0 : 6;
}

/**
 * Check /proc/self and /proc/thread-self of a proc mount whose PID
 * namespace does not see the caller. A child unshares its PID namespace and
 * forks the namespace's first process, which mounts proc on TOP/p in the
 * mount namespace it shares with the probe and waits. To the probe each link
 * of that mount is there, as `unseen_link` checks, since Linux makes the
 * link's inode with the mount and asks for a caller the namespace sees only
 * for its text and its target (fs/proc/self.c and thread_self.c). Returns 0,
 * or 1 after printing the failure.
 */
static int self_other_ns(void)
{
    struct stat self, thread;
    int ready[2], go[2];
    char c = 0;
    pid_t pid, first;
    int st, sent;

    if (lstat("/proc/self", &self) != 0 || lstat("/proc/thread-self", &thread) != 0 ||
        mkdir(TOP "/p", 0755) != 0 || pipe(ready) != 0 || pipe(go) != 0) {
        return fail("the links, the mount point and the pipes");
    }
    pid = fork();
    if (pid == 0) {
        close(ready[0]);
        close(go[1]);
        if (unshare(CLONE_NEWPID) != 0) {
            _exit(2);
        }
        first = fork();
        if (first == 0) {
            if (mount("proc", TOP "/p", "proc", 0, NULL) != 0) {
                _exit(3);
            }
            if (write(ready[1], &c, 1) != 1) {
                _exit(4);
            }
            (void)read(go[0], &c, 1);
            _exit(umount2(TOP "/p", 0) != 0 ? 5 : 0);
        }
        close(ready[1]);
        close(go[0]);
        _exit(first < 0 ? 6 : child_status(first));
    }
    close(ready[1]);
    close(go[0]);
    if (pid < 0 || read(ready[0], &c, 1) != 1) {
        st = let_go(pid, ready[0], go[1]);
        rmdir(TOP "/p");
        return fail_step("the mount of another PID namespace", st);
    }
    st = unseen_link(TOP "/p/self", &self);
    if (st == 0) {
        st = unseen_link(TOP "/p/thread-self", &thread);
        st = st == 0 ? 0 : 10 + st;
    }
    sent = write(go[1], &c, 1) == 1;
    if (let_go(pid, ready[0], go[1]) != 0 || !sent || rmdir(TOP "/p") != 0) {
        return fail("the mount of another PID namespace's removal");
    }
    if (st != 0) {
        return fail_step("a self link the mount's PID namespace does not see", st);
    }
    report_held();
    return 0;
}

/** Whether /proc/self/mountinfo gives the mount on `point` the root `root`
 * within its file system. */
static int shown_root(const char *point, const char *root)
{
    char line[512], top[128], on[128];
    FILE *f = fopen("/proc/self/mountinfo", "r");
    int found = 0;

    if (f == NULL) {
        return 0;
    }
    while (!found && fgets(line, sizeof(line), f) != NULL) {
        found = sscanf(line, "%*d %*d %*s %127s %127s", top, on) == 2 && strcmp(on, point) == 0 &&
                strcmp(top, root) == 0;
    }
    fclose(f);
    return found;
}

/** Whether the directory TOP/u/d, open as `d`, finds its name `e` and is
 * entered by fchdir as TOP/u/d. The working directory is / after it. */
static int below_bind(int d)
{
    int e = openat(d, "e", O_RDONLY | O_DIRECTORY);
    int ok = e >= 0 && fchdir(d) == 0 && is_dir("e") && cwd_is(TOP "/u/d");

    if (e >= 0) {
        close(e);
    }
    return chdir("/") == 0 && ok;
}

/**
 * Check a bind of the directory TOP/m/n on TOP/u and one of the file TOP/m/f
 * on TOP/g while TOP/m takes the name TOP/m2 and then changes names with
 * TOP/x, which has an `n` of its own: the directory open below the first bind
 * is reached as before each time, and mountinfo gives both binds their roots
 * by the names they have now. Returns 0, or 1 after printing the failure.
 */
static int bind_renamed(void)
{
    int d;

    if (mkdir(TOP "/m", 0755) != 0 || mkdir(TOP "/m/n", 0755) != 0 ||
        mkdir(TOP "/m/n/d", 0755) != 0 || mkdir(TOP "/m/n/d/e", 0755) != 0 ||
        mkdir(TOP "/x", 0755) != 0 || mkdir(TOP "/x/n", 0755) != 0 || mkdir(TOP "/u", 0755) != 0 ||
        !put(TOP "/m/f", "bound") || !put(TOP "/g", "") ||
        mount(TOP "/m/n", TOP "/u", NULL, MS_BIND, NULL) != 0 ||
        mount(TOP "/m/f", TOP "/g", NULL, MS_BIND, NULL) != 0 ||
        (d = open(TOP "/u/d", O_PATH | O_DIRECTORY)) < 0) {
        return fail("the binds");
    }
    if (rename(TOP "/m", TOP "/m2") != 0 || !below_bind(d) || !is_dir(TOP "/u/d/e")) {
        return fail("a directory of a bind after a rename above the bind's source");
    }
    report_held();
    if (syscall(SYS_renameat2, AT_FDCWD, TOP "/m2", AT_FDCWD, TOP "/x", 2 /* RENAME_EXCHANGE */) !=
            0 ||
        !below_bind(d) || !is_dir(TOP "/u/d/e")) {
        return fail("a directory of a bind after an exchange above the bind's source");
    }
    report_held();
    if (!shown_root(TOP "/u", "/x/n") || !shown_root(TOP "/g", "/x/f") ||
        !holds(TOP "/g", "bound")) {
        return fail("the root of a bind in mountinfo");
    }
    close(d);
    if (umount2(TOP "/u", 0) != 0 || umount2(TOP "/g", 0) != 0) {
        return fail("the unmount of the binds");
    }
    report_held();
    return 0;
}

/** Whether getcwd, /proc/self/cwd and the link of `fd`, a descriptor on the
 * working directory, all give `want`. */
static int cwd_said(int fd, const char *want)
{
    return cwd_is(want) && reads(AT_FDCWD, "/proc/self/cwd", want) && link_is(fd, want);
}

/** Whether getcwd(2) gives "(unreachable)" and a path, which goes into `path`
 * of PATH_MAX bytes, and the C library's getcwd ENOENT. */
static int cwd_marked(char *path)
{
    static const char mark[] = "(unreachable)";
    size_t len = sizeof(mark) - 1;
    char raw[PATH_MAX];
    long n = syscall(SYS_getcwd, raw, sizeof(raw));

    if (n <= (long)len || n != (long)strlen(raw) + 1 || strncmp(raw, mark, len) != 0) {
        return 0;
    }
    strcpy(path, raw + len);
    return getcwd(raw, sizeof(raw)) == NULL && errno == ENOENT;
}

/** Whether getcwd(2) gives "(unreachable)" and `want`, and the C library's
 * getcwd ENOENT. */
static int cwd_unreachable(const char *want)
{
    char path[PATH_MAX];

    return cwd_marked(path) && strcmp(path, want) == 0;
}

/**
 * Check the path of the working directory after a rename of a directory above
 * it, after one of a directory above the mount it is in, and once that mount
 * is unmounted with MNT_DETACH, below the mount's root and at it: the tops of
 * a tree that no mount table has, as Linux's getcwd and d_path give them
 * (fs/d_path.c). Returns 0, or 1 after printing the failure.
 */
static int cwd_renamed(void)
{
    int fd;

    if (mkdir(TOP "/a", 0755) != 0 || mkdir(TOP "/a/b", 0755) != 0 ||
        mkdir(TOP "/a/b/c", 0755) != 0 || chdir(TOP "/a/b/c") != 0 ||
        (fd = open(".", O_RDONLY | O_DIRECTORY)) < 0 || !cwd_said(fd, TOP "/a/b/c")) {
        return fail("the working directory");
    }
    if (rename(TOP "/a", TOP "/a2") != 0 || !cwd_said(fd, TOP "/a2/b/c")) {
        return fail("the working directory's path after a rename above it");
    }
    close(fd);
    report_held();
    if (mount("none", TOP "/a2/b/c", "tmpfs", 0, NULL) != 0 || mkdir(TOP "/a2/b/c/d", 0755) != 0 ||
        chdir(TOP "/a2/b/c/d") != 0 || (fd = open(".", O_RDONLY | O_DIRECTORY)) < 0) {
        return fail("the working directory in a mount");
    }
    if (rename(TOP "/a2", TOP "/a3") != 0 || !cwd_said(fd, TOP "/a3/b/c/d")) {
        return fail("the working directory's path after a rename above its mount");
    }
    report_held();
    if (umount2(TOP "/a3/b/c", MNT_DETACH) != 0 || !cwd_unreachable("/d") ||
        !reads(AT_FDCWD, "/proc/self/cwd", "/d") || !link_is(fd, "/d") || chdir("..") != 0 ||
        !cwd_unreachable("/") || !reads(AT_FDCWD, "/proc/self/cwd", "/")) {
        return fail("the working directory's path in an unmounted tree");
    }
    close(fd);
    if (chdir("/") != 0) {
        return fail("the way back to the root");
    }
    report_held();
    return 0;
}

/** Whether `path` ends with `end`. */
static int ends_with(const char *path, const char *end)
{
    size_t len = strlen(path), tail = strlen(end);

    return len >= tail && strcmp(path + len - tail, end) == 0;
}

/** Whether the absolute `path`, followed from the top of the mounts, leads to
 * the directory open as `dir`. The working directory, outside the root, climbs
 * to that top, since ".." stops only there and at the root. */
static int leads_from_top(const char *path, int dir)
{
    struct stat want, got;
    int up;

    for (up = 0; !same_file(".", ".."); up++) {
        if (up == PATH_MAX || chdir("..") != 0) {
            return 0;
        }
    }
    return path[0] == '/' && fstat(dir, &want) == 0 && stat(path + 1, &got) == 0 &&
           got.st_dev == want.st_dev && got.st_ino == want.st_ino;
}

/** Check in a child the path of a working directory outside the root that
 * chroot gave it, entered through a descriptor opened before: the path from
 * the top of the mounts, marked by getcwd(2) and plain in the link, which
 * ends with the probe's own path of the directory and leads to it. Returns 0,
 * or 1 after printing the failure. */
static int cwd_outside(void)
{
    char path[PATH_MAX];
    pid_t pid;
    int self, out, st;

    if (mkdir(TOP "/r", 0755) != 0) {
        return fail("the root of a child");
    }
    pid = fork();
    if (pid == 0) {
        self = open("/proc/self", O_RDONLY | O_DIRECTORY);
        out = open(TOP "/a3", O_RDONLY | O_DIRECTORY);
        if (self < 0 || out < 0 || chroot(TOP "/r") != 0 || fchdir(out) != 0) {
            _exit(2);
        }
        if (!cwd_marked(path) || !ends_with(path, TOP "/a3")) {
            _exit(3);
        }
        if (!reads(self, "cwd", path)) {
            _exit(4);
        }
        _exit(leads_from_top(path, out) ? 0 : 5);
    }
    st = pid < 0 ? -1 : child_status(pid);
    if (st != 0) {
        return fail_step("the working directory's path outside the root", st);
    }
    report_held();
    return 0;
}

/** Begin the report and plan its assertions, in the order they are
 * checked. */
static void plan(void)
{
    static const char *const ids[] = {"fd-directory",
                                      "lookup",
                                      "dots",
                                      "create",
                                      "mkdir",
                                      "rename",
                                      "unlink",
                                      "renamed-lookup",
                                      "renamed-mkdir",
                                      "renamed-chdir",
                                      "renamed-file-link",
                                      "moved-file-link",
                                      "deleted-file-link",
                                      "removed-lookup",
                                      "removed-links",
                                      "removed-create",
                                      "removed-cwd",
                                      "removed-dot",
                                      "removed-link",
                                      "removed-dotdot",
                                      "file-notdir",
                                      "pipe-notdir",
                                      "closed-enoent",
                                      "dev-through",
                                      "fd-own-device",
                                      "cwd-root-other",
                                      "cwd-root-self",
                                      "fd-other-root",
                                      "fd-other-same-uid",
                                      "fd-other-eacces",
                                      "fd-dir-owner",
                                      "fd-dir-eacces",
                                      "fd-dir-ended",
                                      "long-link",
                                      "long-removal",
                                      "thread-self",
                                      "self-inodes",
                                      "self-other-ns",
                                      "bind-above-renamed",
                                      "bind-above-swapped",
                                      "bind-root-shown",
                                      "cwd-above-renamed",
                                      "cwd-mount-moved",
                                      "cwd-unmounted",
                                      "cwd-outside-root",
                                      "cleanup"};
    unsigned i;

    report_begin(report_case(environ, "guest.default.proclinkmusl"));
    for (i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        report_plan(ids[i]);
    }
}

/**
 * Mount the tmpfs, run the rows in order, remove the tmpfs and print the
 * result.
 *
 * SIGPIPE is ignored: a held child that has died leaves the write that
 * releases it with no reader, and Linux sends SIGPIPE before EPIPE, which
 * would kill the probe before it reaps the child, removes the tmpfs and
 * prints its failure. Ignored, the write fails and the row says why.
 */
int main(int argc, char **argv)
{
    int d;
    int bad;

    probe_args(argc, argv);
    signal(SIGPIPE, SIG_IGN);
    plan();
    if (!is_dir("/proc/self/fd")) {
        return fail("/proc/self/fd is not a directory");
    }
    report_held();

    mkdir(TOP, 0755);
    if (mount("none", TOP, "tmpfs", 0, NULL) != 0 || chmod(TOP, 0755) != 0 ||
        mkdir(TOP "/d", 0755) != 0 || !put(TOP "/d/f", "one") || !put(TOP "/plain", "x")) {
        return fail("the tmpfs");
    }
    d = open(TOP "/d", O_RDONLY | O_DIRECTORY);
    if (d < 0) {
        return fail("the directory");
    }
    bad = through(d) || renamed(d) || removed_rows() || not_dirs() || cwd_root() ||
          other_process() || fd_dir_search() || long_paths() || thread_self() || self_inodes() ||
          self_other_ns() || bind_renamed() || cwd_renamed() || cwd_outside();
    close(d);
    if (umount2(TOP, 0) != 0 || rmdir(TOP) != 0) {
        return fail("the tmpfs's removal");
    }
    if (bad) {
        return 1;
    }
    report_held();
    report_end();
    printf("PROCLINKMUSL OK\n");
    return 0;
}
