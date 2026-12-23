/**
 * chrootmusl: check chroot, which gives a process a root directory of its
 * own.
 *
 * The refusals come first: a file that is not a directory is ENOTDIR, a missing
 * path ENOENT, a directory below /proc EINVAL, and a caller who is not root
 * EPERM, after the path's own errors; chroot("/") changes nothing. A child
 * that chroots into /proc itself reads its files as /self and stays there on
 * "..", as rtkit-daemon needs. A child that chroots into
 * a directory of mode 0700 and takes another uid fails chdir("/") with
 * EACCES. A child that chroots into a KRFFS directory under /tmp keeps its
 * working directory there, under its path from the new root; reads the root's
 * files by absolute paths and finds nothing of the tree above it; stays at the
 * root on ".."; opens a file through a directory descriptor opened outside, as
 * Linux does, and enters it by fchdir, where getcwd fails with ENOENT and a
 * relative name reaches a file there, until a chdir by an absolute path
 * takes it back inside; and passes the root to a
 * child of fork and to a copy of this program it execs from inside. A child
 * whose working directory is outside the new root finds it moved to the root,
 * and a second chroot inside the first gives the working directory its path
 * from the inner root. In a tmpfs jail an absolute symbolic link and one that
 * climbs past the root by ".." both resolve inside, and the working directory
 * has its path from the root there too. While a process has its root in a
 * directory, rmdir of the directory fails with EBUSY on KRFFS and succeeds
 * once the process is gone. On tmpfs it succeeds at once, as on Linux, and
 * the process keeps a root that is empty, takes no new name and still holds
 * the tmpfs, whose umount2 fails with EBUSY until the process ends.
 *
 * Prints "CHROOTMUSL OK" on success and "CHROOTMUSL FAIL (detail)" otherwise.
 * etude's report (probe_report.h), for the case ETUDE_CASE names, has an
 * assertion for each row, in the order of main's list. The first failure
 * fails its assertion and leaves the rest not run; the copy exec'd inside
 * writes no record.
 * The other uid and gid are 1000, or the NEW of 1000 when a native run gives
 * `ids=OLD:NEW,...` (tests/native/Readme.md).
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../probe_args.h"
#include "../probe_report.h"

#define SELF  "/musl/chrootmusl"
#define JAIL  "/tmp/chrootmusl"
#define EMPTY "/tmp/chrootmusl-e"
#define TJAIL "/tmp/chrootmusl-t"
#define PRIV  "/tmp/chrootmusl-p"

/* The uid and gid the unprivileged children take. */
#define PROBE_ID ((uid_t)probe_id(1000))

/** Report one failed check and return 1, the probe's failure status. */
static int fail(const char *what)
{
    char why[96];

    snprintf(why, sizeof(why), "%s: errno %d", what, errno);
    printf("CHROOTMUSL FAIL (%s)\n", why);
    report_stop(why);
    return 1;
}

/**
 * Report a child that failed at `step`, its exit status (-1 for one that did
 * not exit), and return 1.
 */
static int fail_step(const char *what, int step)
{
    char why[96];

    snprintf(why, sizeof(why), "%s: step %d", what, step);
    printf("CHROOTMUSL FAIL (%s)\n", why);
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

/** Copy the file `from` to `to`, created with mode 0755; 1, or 0. */
static int copy(const char *from, const char *to)
{
    char buf[4096];
    int in = open(from, O_RDONLY);
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    ssize_t n = 0;
    int ok = in >= 0 && out >= 0;

    while (ok && (n = read(in, buf, sizeof(buf))) > 0) {
        ok = write(out, buf, (size_t)n) == n;
    }
    if (in >= 0) {
        close(in);
    }
    if (out >= 0) {
        close(out);
    }
    return ok && n == 0;
}

/** Whether the working directory is `want`. */
static int cwd_is(const char *want)
{
    char buf[64];

    return getcwd(buf, sizeof(buf)) != NULL && strcmp(buf, want) == 0;
}

/** Whether getcwd fails with ENOENT, as for a working directory outside
 * the root. */
static int cwd_unreachable(void)
{
    char buf[64];

    return getcwd(buf, sizeof(buf)) == NULL && errno == ENOENT;
}

/** Whether `a` and `b` name one file. */
static int same_file(const char *a, const char *b)
{
    struct stat sa, sb;

    return stat(a, &sa) == 0 && stat(b, &sb) == 0 && sa.st_dev == sb.st_dev &&
           sa.st_ino == sb.st_ino;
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

/**
 * Check, in a process whose root is JAIL, that it reads the root's own file
 * by an absolute path, finds nothing of the tree above it, and stays at the
 * root on "..". Returns 0 when all pass, or the number of the one that failed.
 */
static int inside(void)
{
    if (!holds("/marker", "inside")) {
        return 1;
    }
    if (!refused(access("/musl", F_OK), ENOENT) || !refused(access("/tmp", F_OK), ENOENT)) {
        return 2;
    }
    if (!same_file("/..", "/") || !same_file("/dir/../..", "/") ||
        !same_file("/../../dir", "/dir")) {
        return 3;
    }
    return 0;
}

/**
 * Make JAIL on the KRFFS root, with a marker file and a copy of this program
 * in it. Directories left from an earlier run are reused. Returns 0, or 1
 * after printing the failure.
 */
static int build_jail(void)
{
    mkdir(JAIL, 0755);
    mkdir(JAIL "/dir", 0755);
    mkdir(JAIL "/dir/sub", 0755);
    mkdir(JAIL "/bin", 0755);
    if (!put(JAIL "/marker", "inside") || !copy(SELF, JAIL "/bin/probe")) {
        return fail("the KRFFS jail");
    }
    report_held();
    return 0;
}

/** The status of a child whose root is /proc, which finds its files there
 * and nothing above: 0, or the step that failed. */
static int proc_root(void)
{
    pid_t pid = fork();

    if (pid == 0) {
        if (chroot("/proc") != 0 || chdir("/") != 0 || !cwd_is("/")) {
            _exit(2);
        }
        if (access("/self/stat", R_OK) != 0 || access("/../self/stat", R_OK) != 0 ||
            access("../../uptime", R_OK) != 0) {
            _exit(3);
        }
        _exit(refused(access("/proc", F_OK), ENOENT) ? 0 : 4);
    }
    return child_status(pid);
}

/**
 * Check the refusals, in Linux's order, and that chroot("/") changes nothing.
 * Returns 0, or 1 after printing the failure.
 */
static int refusals(void)
{
    pid_t pid;
    int st;

    if (!refused(chroot(SELF), ENOTDIR) || !refused(chroot("/chrootmusl-none"), ENOENT) ||
        !refused(chroot("/proc/self"), EINVAL) || !refused(chroot("/proc/sys"), EINVAL)) {
        return fail("the refusals");
    }
    report_held();
    st = proc_root();
    if (st != 0) {
        return fail_step("a root of /proc", st);
    }
    report_held();
    if (chdir(JAIL "/dir") != 0 || chroot("/") != 0 || !cwd_is(JAIL "/dir") ||
        !holds(JAIL "/marker", "inside") || chdir("/") != 0) {
        return fail("chroot of /");
    }
    report_held();
    pid = fork();
    if (pid == 0) {
        if (setgid(PROBE_ID) != 0 || setuid(PROBE_ID) != 0) {
            _exit(2);
        }
        if (!refused(chroot("/chrootmusl-none"), ENOENT) || !refused(chroot(SELF), ENOTDIR)) {
            _exit(3);
        }
        _exit(refused(chroot(JAIL), EPERM) ? 0 : 4);
    }
    st = child_status(pid);
    return st == 0 ? 0 : fail_step("a caller who is not root", st);
}

/**
 * Check a root the caller may not search: a child that chroots into a
 * directory of mode 0700 owned by root and then takes uid 1000 fails
 * chdir("/") with EACCES, as it fails for any directory it may not search.
 * Returns 0, or 1 after printing the failure.
 */
static int private_root(void)
{
    pid_t pid;
    int st;

    mkdir(PRIV, 0700);
    if (chmod(PRIV, 0700) != 0) {
        return fail("the private root");
    }
    pid = fork();
    if (pid == 0) {
        if (chroot(PRIV) != 0 || setgid(PROBE_ID) != 0 || setuid(PROBE_ID) != 0) {
            _exit(2);
        }
        _exit(refused(chdir("/"), EACCES) ? 0 : 3);
    }
    st = child_status(pid);
    if (rmdir(PRIV) != 0) {
        return fail("the private root's removal");
    }
    return st == 0 ? 0 : fail_step("a root the caller may not search", st);
}

/**
 * Check a root on KRFFS: the child keeps a working directory inside under its
 * new path, reaches the tree outside through a directory descriptor opened
 * there and by fchdir to it, where getcwd fails with ENOENT and a relative
 * name reaches a file, comes back by chdir to an absolute path, stays at the
 * root on "..", and
 * passes the root to a child of fork and to the copy of this program it
 * execs. Returns 0, or 1 after printing the failure.
 */
static int krffs_root(void)
{
    pid_t pid = fork();
    int st;

    if (pid == 0) {
        int out = open("/musl", O_RDONLY | O_DIRECTORY);
        int through;
        pid_t grandchild;

        if (out < 0 || chdir(JAIL "/dir") != 0 || chroot(JAIL) != 0) {
            _exit(2);
        }
        if (!cwd_is("/dir")) {
            _exit(3);
        }
        st = inside();
        if (st != 0) {
            _exit(10 + st);
        }
        through = openat(out, "chrootmusl", O_RDONLY);
        if (through < 0 || close(through) != 0 || fchdir(out) != 0 || !cwd_unreachable() ||
            access("chrootmusl", R_OK) != 0 || chdir("/dir") != 0 || !cwd_is("/dir")) {
            _exit(4);
        }
        if (chdir("..") != 0 || !cwd_is("/") || chdir("..") != 0 || !cwd_is("/")) {
            _exit(5);
        }
        grandchild = fork();
        if (grandchild == 0) {
            _exit(inside());
        }
        if (child_status(grandchild) != 0) {
            _exit(6);
        }
        if (chdir("/dir") != 0) {
            _exit(7);
        }
        execl("/bin/probe", "probe", "inside", (char *)NULL);
        _exit(8);
    }
    st = child_status(pid);
    return st == 0 ? 0 : fail_step("a root on KRFFS", st);
}

/**
 * Check that a working directory outside the new root moves to it, and that a
 * second chroot inside the first leaves the working directory under its path
 * from the inner root. Returns 0, or 1 after printing the failure.
 */
static int moved_cwd(void)
{
    pid_t pid = fork();
    int st;

    if (pid == 0) {
        if (chdir("/musl") != 0 || chroot(JAIL) != 0) {
            _exit(2);
        }
        if (!cwd_is("/") || !holds("marker", "inside")) {
            _exit(3);
        }
        if (chdir("/dir/sub") != 0 || chroot("/dir") != 0 || !cwd_is("/sub")) {
            _exit(4);
        }
        if (!refused(access("/marker", F_OK), ENOENT) || !same_file("/..", "/") ||
            !same_file("..", "/")) {
            _exit(5);
        }
        _exit(0);
    }
    st = child_status(pid);
    return st == 0 ? 0 : fail_step("a working directory outside the root", st);
}

/**
 * Check a root on a tmpfs mounted at TJAIL: an absolute link and a relative
 * one that climbs past the root resolve inside, and the working directory has
 * its path from the root on that file system too. Returns 0, or 1 after
 * printing the failure.
 */
static int tmpfs_root(void)
{
    char target[16];
    pid_t pid;
    int st;

    mkdir(TJAIL, 0755);
    if (mount("none", TJAIL, "tmpfs", 0, NULL) != 0 || mkdir(TJAIL "/a", 0755) != 0 ||
        mkdir(TJAIL "/b", 0755) != 0 || mkdir(TJAIL "/b/dir", 0755) != 0 ||
        mkdir(TJAIL "/b/dir/sub", 0755) != 0 || !put(TJAIL "/b/marker", "inside") ||
        symlink("/marker", TJAIL "/b/abs") != 0 ||
        symlink("../../../../marker", TJAIL "/b/dir/sub/up") != 0) {
        return fail("the tmpfs jail");
    }
    pid = fork();
    if (pid == 0) {
        if (chdir(TJAIL "/b/dir") != 0 || chroot(TJAIL "/b") != 0 || !cwd_is("/dir")) {
            _exit(2);
        }
        if (!holds("/abs", "inside") || readlink("/abs", target, sizeof(target)) != 7 ||
            memcmp(target, "/marker", 7) != 0) {
            _exit(3);
        }
        if (!holds("/dir/sub/up", "inside") || !holds("sub/up", "inside")) {
            _exit(4);
        }
        _exit(same_file("/..", "/") && same_file("../..", "/") ? 0 : 5);
    }
    st = child_status(pid);
    return st == 0 ? 0 : fail_step("a root on tmpfs", st);
}

/** Exit the child whose root was removed under it: 0 when the root is an
 * empty directory with no link that takes no new name, and the working
 * directory in it has no path. */
static void removed_root(void)
{
    char path[64];
    struct stat st;

    if (stat("/", &st) != 0 || !S_ISDIR(st.st_mode) || st.st_nlink != 0) {
        _exit(4);
    }
    if (!refused(open("/new", O_CREAT | O_WRONLY, 0600), ENOENT) ||
        !refused(mkdir("new", 0700), ENOENT) || !refused(open("/dir", O_RDONLY), ENOENT)) {
        _exit(5);
    }
    if (getcwd(path, sizeof(path)) != NULL || errno != ENOENT) {
        _exit(6);
    }
    _exit(0);
}

/**
 * Check what becomes of `dir` while a child has its root and its working
 * directory there. With `mnt` NULL, on KRFFS, rmdir of `dir` is EBUSY and
 * succeeds after the child ends. Otherwise `mnt` is the mount that holds
 * `dir`: the rmdir succeeds, the child keeps its root (`removed_root`), and
 * umount2 of `mnt` is EBUSY. Two pipes hold the child in place while the
 * parent tries. Returns 0, or 1 after printing the failure.
 */
static int rooted(const char *dir, const char *mnt)
{
    int ready[2], go[2];
    char c = 0;
    pid_t pid;
    int held;

    if (pipe(ready) != 0 || pipe(go) != 0) {
        return fail("the pipes");
    }
    pid = fork();
    if (pid == 0) {
        close(ready[0]);
        close(go[1]);
        if (chroot(dir) != 0 || chdir("/") != 0) {
            _exit(2);
        }
        if (write(ready[1], &c, 1) != 1 || read(go[0], &c, 1) != 1) {
            _exit(3);
        }
        if (mnt) {
            removed_root();
        }
        _exit(0);
    }
    close(ready[1]);
    close(go[0]);
    held = read(ready[0], &c, 1) == 1 &&
           (mnt ? rmdir(dir) == 0 && refused(umount2(mnt, 0), EBUSY) : refused(rmdir(dir), EBUSY));
    if (write(go[1], &c, 1) != 1 || child_status(pid) != 0 || !held) {
        return fail(dir);
    }
    close(ready[0]);
    close(go[1]);
    if (!mnt && rmdir(dir) != 0) {
        return fail("the rmdir after the process ended");
    }
    return 0;
}

/** Unmount and remove the jails; 0, or 1 after printing the failure. */
static int clean(void)
{
    if (umount2(TJAIL, 0) != 0 || rmdir(TJAIL) != 0) {
        return fail("the tmpfs jail's unmount");
    }
    if (unlink(JAIL "/bin/probe") != 0 || unlink(JAIL "/marker") != 0 || rmdir(JAIL "/bin") != 0 ||
        rmdir(JAIL "/dir/sub") != 0 || rmdir(JAIL "/dir") != 0 || rmdir(JAIL) != 0) {
        return fail("the KRFFS jail's removal");
    }
    return 0;
}

/** Report the path's next assertion held when `failed`, a row's result, is
 * 0, and return `failed`. */
static int held(int failed)
{
    if (!failed) {
        report_held();
    }
    return failed;
}

/**
 * Run every check, or, with the argument `inside`, the checks of the copy
 * exec'd inside JAIL.
 */
int main(int argc, char **argv)
{
    static const char *const ids[] = {"jail",          "refusals",     "proc-root",  "chroot-root",
                                      "eperm-nonroot", "private-root", "krffs-root", "moved-cwd",
                                      "tmpfs-root",    "busy-krffs",   "busy-tmpfs", "cleanup"};
    unsigned i;

    probe_args(argc, argv);
    if (argc == 2 && strcmp(argv[1], "inside") == 0) {
        int st = inside();

        if (st != 0 || !cwd_is("/dir")) {
            return fail_step("the program exec'd inside", st);
        }
        return 0;
    }
    report_begin(report_case(environ, "guest.default.chrootmusl"));
    for (i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        report_plan(ids[i]);
    }
    mkdir(EMPTY, 0755);
    if (build_jail() || held(refusals()) || held(private_root()) || held(krffs_root()) ||
        held(moved_cwd()) || held(tmpfs_root()) || held(rooted(EMPTY, NULL)) ||
        held(rooted(TJAIL "/a", TJAIL)) || held(clean())) {
        return 1;
    }
    report_end();
    printf("CHROOTMUSL OK\n");
    return 0;
}
