/**
 * opathmusl: check O_PATH descriptors, which refer to a file and open nothing.
 *
 * The rows open a file of the boot root, a directory, /dev/null, /dev/ptmx,
 * /proc/meminfo, /dev and /proc/self with O_PATH, and require what Linux
 * gives: fstat and fstatfs report the file, fchdir enters a directory, the
 * *at calls resolve against one, utimensat with an empty path sets a file's
 * times, the duplications and F_GETFD, F_SETFD and F_GETFL work, and
 * F_GETFL reports O_PATH, on a duplicate made by F_DUPFD or dup too, where
 * F_SETFL, read and write stay EBADF. Read, write, a zero-byte read, pread,
 * lseek, getdents64, fsync, ftruncate, fchmod, fchown, futimens, ioctl and
 * the other fcntl commands are EBADF, and poll reports POLLNVAL. The other
 * open flags are dropped, so nothing is created or truncated; a file with no
 * permission bits opens for an unprivileged caller; /dev/ptmx allocates no
 * terminal; and O_NOFOLLOW opens the /proc/self link itself.
 *
 * The unprivileged caller is uid and gid 1000, or the NEW of 1000 when a
 * native run gives `ids=OLD:NEW,...` (tests/native/Readme.md). Given
 * `machine=native`, it leaves out the count of /dev/pts around the open of
 * /dev/ptmx, since other logins move it.
 *
 * Prints `OPATHMUSL OK` and exits 0 on success, and prints
 * `OPATHMUSL FAIL (detail)` and exits 1 otherwise. etude's report
 * (probe_report.h), for the case ETUDE_CASE names, has an assertion for
 * each row in order: `trunc-dropped`, with the making of the file,
 * `getfl-path`, `file-refuses-io`, `fd-flags`, `dupfd-path`, `dup-path`,
 * `utimensat-empty`, `close`, `creat-dropped`, `cloexec-kept`,
 * `directory-checked`, `no-permission`, `dir-refuses-io`, with the making of
 * the directory, `at-calls`, `fchdir`, `dev-null`, `ptmx-no-terminal`,
 * `ptmx-refuses-io`, `proc-meminfo`, `dev-dir`, `nofollow-self`,
 * `nofollow-fd-link` and `proc-self-followed`. The first failure fails its
 * assertion and leaves the rest not run. A native run reports
 * `ptmx-no-terminal` not run, since it leaves the count out.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../probe_args.h"
#include "../probe_report.h"

/* fchown of 32-bit ids: fchown32 on i386, whose fchown takes 16-bit ones,
 * and fchown on x86-64, which has only that. */
#ifndef SYS_fchown32
#define SYS_fchown32 SYS_fchown
#endif

/* The file and the directory the rows make and remove. */
#define FILE_PATH "/opath.tmp"
#define DIR_PATH  "/opathdir"

/* The file systems fstatfs names (man/man2/statfs.2). */
#define DEVFS_MAGIC 0x1373
#define PROC_MAGIC  0x9fa0

/** Report one failed check and return 1, the probe's failure status. */
static int fail(const char *what)
{
    printf("OPATHMUSL FAIL (%s)\n", what);
    report_stop(what);

    return 1;
}

/** Whether a call returned -1 with `err`. */
static int refused(long rc, int err)
{
    return rc == -1 && errno == err;
}

/** Whether fstat of `fd` and stat of `path` report the same file. */
static int same_file(int fd, const char *path)
{
    struct stat a, b;

    return fstat(fd, &a) == 0 && stat(path, &b) == 0 && a.st_dev == b.st_dev &&
           a.st_ino == b.st_ino && a.st_mode == b.st_mode && a.st_rdev == b.st_rdev;
}

/** Whether fstatfs of `fd` names the file system `magic`. */
static int on_fs(int fd, long magic)
{
    struct statfs sf;

    return fstatfs(fd, &sf) == 0 && (long)sf.f_type == magic;
}

/** The number of names in /dev/pts, or -1; 0 in a native run, which leaves
 * the count out. */
static int pts_count(void)
{
    DIR *d;
    struct dirent *de;
    int n = 0;

    if (probe_native()) {
        return 0;
    }
    d = opendir("/dev/pts");
    if (!d) {
        return -1;
    }
    while ((de = readdir(d)) != NULL) {
        n++;
    }
    closedir(d);
    return n;
}

/**
 * Whether every call that must fail with EBADF on a path descriptor does so
 * on `fd`, and poll reports POLLNVAL. fchmod and fchown are called by number,
 * since musl's wrappers retry an EBADF through /proc/self/fd, which is how
 * musl serves an O_PATH descriptor on a kernel that fails them.
 */
static int refuses_io(int fd)
{
    char buf[8];
    struct timespec ts[2];
    struct pollfd pfd;
    fd_set set;
    struct timeval tv;
    int avail;

    ts[0].tv_sec = ts[1].tv_sec = 0;
    ts[0].tv_nsec = ts[1].tv_nsec = UTIME_NOW;
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    FD_ZERO(&set);
    FD_SET(fd, &set);
    tv.tv_sec = 0;
    tv.tv_usec = 0;
    return refused(read(fd, buf, sizeof(buf)), EBADF) && refused(read(fd, buf, 0), EBADF) &&
           refused(write(fd, "x", 1), EBADF) && refused(pread(fd, buf, 1, 0), EBADF) &&
           refused(lseek(fd, 0, SEEK_SET), EBADF) && refused(fsync(fd), EBADF) &&
           refused(ftruncate(fd, 0), EBADF) && refused(syscall(SYS_fchmod, fd, 0644), EBADF) &&
           refused(syscall(SYS_fchown32, fd, 0, 0), EBADF) && refused(futimens(fd, ts), EBADF) &&
           refused(ioctl(fd, FIONREAD, &avail), EBADF) &&
           refused(fcntl(fd, F_SETFL, O_NONBLOCK), EBADF) &&
           refused(syscall(SYS_getdents64, fd, buf, sizeof(buf)), EBADF) && poll(&pfd, 1, 0) == 1 &&
           pfd.revents == POLLNVAL && refused(select(fd + 1, &set, NULL, NULL, &tv), EBADF);
}

/** Whether `fd` is a path descriptor still: F_GETFL reports O_PATH, and
 * F_SETFL, read and write are EBADF. */
static int keeps_path(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    char c;

    return flags != -1 && (flags & O_PATH) == O_PATH &&
           refused(fcntl(fd, F_SETFL, O_NONBLOCK), EBADF) && refused(read(fd, &c, 1), EBADF) &&
           refused(write(fd, "x", 1), EBADF);
}

/**
 * Check an O_PATH descriptor on a file of the boot root, its duplicates, and
 * the flags O_PATH drops and keeps. Leaves `FILE_PATH` for the later rows.
 * Returns 0, or 1 once the failure is reported.
 */
static int file_rows(void)
{
    struct timespec ts[2];
    struct stat st;
    int fd, dup_fd, flags;

    unlink(FILE_PATH);
    fd = open(FILE_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || write(fd, "abc", 3) != 3) {
        return fail("make the file");
    }
    close(fd);
    fd = open(FILE_PATH, O_PATH | O_RDWR | O_TRUNC | O_APPEND);
    if (fd < 0 || stat(FILE_PATH, &st) != 0 || st.st_size != 3) {
        return fail("O_TRUNC is dropped");
    }
    report_held();
    flags = fcntl(fd, F_GETFL);
    if (flags == -1 || (flags & O_PATH) != O_PATH || (flags & 3) != O_RDONLY ||
        (flags & O_APPEND) != 0) {
        return fail("F_GETFL reports O_PATH and nothing else");
    }
    report_held();
    if (!same_file(fd, FILE_PATH) || !refuses_io(fd)) {
        return fail("a file of the boot root");
    }
    report_held();
    if (fcntl(fd, F_GETFD) != 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) != 0 ||
        fcntl(fd, F_GETFD) != FD_CLOEXEC) {
        return fail("F_GETFD and F_SETFD");
    }
    report_held();
    dup_fd = fcntl(fd, F_DUPFD, 10);
    if (dup_fd < 10 || fcntl(dup_fd, F_GETFD) != 0 || !same_file(dup_fd, FILE_PATH) ||
        !keeps_path(dup_fd)) {
        return fail("F_DUPFD keeps O_PATH");
    }
    report_held();
    close(dup_fd);
    dup_fd = dup(fd);
    if (dup_fd < 0 || !keeps_path(dup_fd)) {
        return fail("dup keeps O_PATH");
    }
    report_held();
    close(dup_fd);
    ts[0].tv_sec = ts[1].tv_sec = 1786712707;
    ts[0].tv_nsec = ts[1].tv_nsec = 0;
    if (utimensat(fd, "", ts, AT_EMPTY_PATH) != 0 || stat(FILE_PATH, &st) != 0 ||
        st.st_mtime != 1786712707) {
        return fail("utimensat with AT_EMPTY_PATH");
    }
    report_held();
    if (close(fd) != 0 || !refused(close(fd), EBADF)) {
        return fail("close");
    }
    report_held();
    unlink("/opath.none");
    if (!refused(open("/opath.none", O_PATH | O_CREAT | O_WRONLY, 0644), ENOENT) ||
        access("/opath.none", F_OK) == 0) {
        return fail("O_CREAT is dropped");
    }
    report_held();
    fd = open(FILE_PATH, O_PATH | O_CLOEXEC);
    if (fd < 0 || fcntl(fd, F_GETFD) != FD_CLOEXEC) {
        return fail("O_CLOEXEC is kept");
    }
    report_held();
    close(fd);
    if (!refused(open(FILE_PATH, O_PATH | O_DIRECTORY), ENOTDIR)) {
        return fail("O_DIRECTORY is checked");
    }
    report_held();
    return 0;
}

/**
 * Check that a forked child that has become uid 1000 opens a file with no
 * permission bits with O_PATH and not with O_RDONLY. Returns 0, or 1 once the
 * failure is reported.
 */
static int permission_rows(void)
{
    pid_t pid;
    int status;

    if (chmod(FILE_PATH, 0) != 0) {
        return fail("chmod 0");
    }
    pid = fork();
    if (pid == 0) {
        int fd;

        if (setgid((gid_t)probe_id(1000)) != 0 || setuid((uid_t)probe_id(1000)) != 0) {
            _exit(2);
        }
        if (!refused(open(FILE_PATH, O_RDONLY), EACCES)) {
            _exit(3);
        }
        fd = open(FILE_PATH, O_PATH);
        _exit(fd >= 0 && same_file(fd, FILE_PATH) ? 0 : 4);
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        return fail("no permission on the file itself");
    }
    report_held();
    return 0;
}

/**
 * Check an O_PATH descriptor on a directory: the calls that fail on it,
 * fchdir, and the *at calls against it. Returns 0, or 1 once the failure is
 * reported.
 */
static int dir_rows(void)
{
    char cwd[64];
    struct stat st;
    int dfd, fd;

    rmdir(DIR_PATH);
    if (mkdir(DIR_PATH, 0755) != 0) {
        return fail("make the directory");
    }
    fd = open(DIR_PATH "/inner", O_WRONLY | O_CREAT, 0644);
    close(fd);
    dfd = open(DIR_PATH, O_PATH | O_DIRECTORY);
    if (dfd < 0 || !same_file(dfd, DIR_PATH) || !refuses_io(dfd)) {
        return fail("a directory of the boot root");
    }
    report_held();
    fd = openat(dfd, "inner", O_RDONLY);
    if (fd < 0 || fstatat(dfd, "inner", &st, 0) != 0 || !S_ISREG(st.st_mode)) {
        return fail("the *at calls against it");
    }
    report_held();
    close(fd);
    if (fchdir(dfd) != 0 || !getcwd(cwd, sizeof(cwd)) || strcmp(cwd, DIR_PATH) != 0 ||
        chdir("/") != 0) {
        return fail("fchdir");
    }
    report_held();
    close(dfd);
    unlink(DIR_PATH "/inner");
    rmdir(DIR_PATH);
    return 0;
}

/**
 * Check that an O_PATH open of /dev/ptmx allocates no terminal, by the count
 * of /dev/pts that a native run leaves out, and refuses I/O. Returns 0, or 1
 * once the failure is reported.
 */
static int ptmx_rows(void)
{
    int fd, before;

    before = pts_count();
    fd = open("/dev/ptmx", O_PATH | O_RDWR);
    if (fd < 0 || before < 0 || pts_count() != before) {
        return fail("/dev/ptmx allocates no terminal");
    }
    if (!probe_native()) {
        report_held();
    }
    if (!refuses_io(fd)) {
        return fail("/dev/ptmx allocates no terminal");
    }
    report_held();
    close(fd);
    return 0;
}

/**
 * Open `path` with O_PATH and `more`, and that descriptor again by its link
 * in /proc/self/fd with `flags`. Returns whether the second open gives a
 * descriptor that does I/O, for an `err` of 0, or fails with `err`. errno is
 * then the error of the call that failed, or 0 for a second open that gave a
 * descriptor in place of `err`.
 */
static int reopens(const char *path, int more, int flags, int err)
{
    char link[32], c;
    int at = open(path, O_PATH | more), fd = -1, ok = 0, e = errno;

    if (at >= 0) {
        snprintf(link, sizeof(link), "/proc/self/fd/%d", at);
        fd = open(link, flags);
        e = fd < 0 ? errno : 0;
        if (err) {
            ok = e == err;
        } else if (fd >= 0) {
            errno = 0;
            ok = (fcntl(fd, F_GETFL) & O_PATH) == 0 && read(fd, &c, 1) >= 0;
            e = ok ? 0 : errno;
        }
    }
    if (fd >= 0) {
        close(fd);
    }
    if (at >= 0) {
        close(at);
    }
    errno = e;
    return ok;
}

/** Check that an O_PATH descriptor on /dev or /proc opens again by its link,
 * with the errors of the node. Returns 0, or 1 once the failure, which names
 * the node and the errno, is reported. */
static int reopen_rows(void)
{
    char why[96];
    const char *path = "/dev/null";

    if (reopens(path, 0, O_RDWR, 0) && reopens(path = "/proc/meminfo", 0, O_RDONLY, 0) &&
        reopens(path = "/proc/self/stat", 0, O_RDONLY, 0) &&
        reopens(path = "/proc/meminfo", 0, O_RDONLY | O_DIRECTORY, ENOTDIR) &&
        reopens(path = "/proc/self", O_NOFOLLOW, O_RDONLY, ELOOP)) {
        report_held();
        return 0;
    }
    snprintf(why, sizeof(why), "an O_PATH descriptor of %s opened by its link: errno %d", path,
             errno);
    return fail(why);
}

/**
 * Check O_PATH descriptors on /dev and /proc: devices, a /proc file, a
 * directory and two links, followed and not. Returns 0, or 1 once the failure
 * is reported.
 */
static int synth_rows(void)
{
    char buf[64], cwd[64], want[64];
    struct stat st;
    int fd;
    ssize_t n;

    fd = open("/dev/null", O_PATH);
    snprintf(want, sizeof(want), "/proc/self/fd/%d", fd);
    n = readlink(want, buf, sizeof(buf) - 1);
    if (fd < 0 || !same_file(fd, "/dev/null") || !on_fs(fd, DEVFS_MAGIC) || !refuses_io(fd) ||
        n != 9 || memcmp(buf, "/dev/null", 9) != 0) {
        return fail("/dev/null");
    }
    report_held();
    close(fd);
    if (ptmx_rows() != 0) {
        return 1;
    }
    fd = open("/proc/meminfo", O_PATH);
    if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || !on_fs(fd, PROC_MAGIC) ||
        !refuses_io(fd)) {
        return fail("/proc/meminfo");
    }
    report_held();
    close(fd);
    fd = open("/dev", O_PATH | O_DIRECTORY);
    if (fd < 0 || !same_file(fd, "/dev") || !refuses_io(fd) || fstatat(fd, "null", &st, 0) != 0 ||
        !S_ISCHR(st.st_mode) || fchdir(fd) != 0 || !getcwd(cwd, sizeof(cwd)) ||
        strcmp(cwd, "/dev") != 0 || chdir("/") != 0) {
        return fail("/dev");
    }
    report_held();
    close(fd);
    fd = open("/proc/self", O_PATH | O_NOFOLLOW);
    if (fd < 0 || fstat(fd, &st) != 0 || !S_ISLNK(st.st_mode)) {
        return fail("O_NOFOLLOW names /proc/self");
    }
    report_held();
    close(fd);
    fd = open("/proc/self/fd/1", O_PATH | O_NOFOLLOW);
    if (fd < 0 || fstat(fd, &st) != 0 || !S_ISLNK(st.st_mode)) {
        return fail("O_NOFOLLOW names a descriptor link");
    }
    report_held();
    close(fd);
    snprintf(want, sizeof(want), "/proc/%d", (int)getpid());
    fd = open("/proc/self", O_PATH);
    if (fd < 0 || fchdir(fd) != 0 || !getcwd(cwd, sizeof(cwd)) || strcmp(cwd, want) != 0 ||
        chdir("/") != 0) {
        return fail("/proc/self followed");
    }
    report_held();
    close(fd);
    return reopen_rows();
}

/** Begin the report and plan its assertions, in the order they are
 * checked; a native run leaves out the count of /dev/pts, whose assertion
 * is not run. */
static void plan(void)
{
    static const char *const ids[] = {"trunc-dropped",
                                      "getfl-path",
                                      "file-refuses-io",
                                      "fd-flags",
                                      "dupfd-path",
                                      "dup-path",
                                      "utimensat-empty",
                                      "close",
                                      "creat-dropped",
                                      "cloexec-kept",
                                      "directory-checked",
                                      "no-permission",
                                      "dir-refuses-io",
                                      "at-calls",
                                      "fchdir",
                                      "dev-null",
                                      "ptmx-no-terminal",
                                      "ptmx-refuses-io",
                                      "proc-meminfo",
                                      "dev-dir",
                                      "nofollow-self",
                                      "nofollow-fd-link",
                                      "proc-self-followed",
                                      "synth-reopened"};
    unsigned i;

    report_begin(report_case(environ, "guest.default.opathmusl"));
    for (i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        if (probe_native() && strcmp(ids[i], "ptmx-no-terminal") == 0) {
            report_notrun(ids[i], "a native run leaves out the count of /dev/pts");
        } else {
            report_plan(ids[i]);
        }
    }
}

int main(int argc, char **argv)
{
    probe_args(argc, argv);
    plan();
    if (file_rows() != 0 || permission_rows() != 0 || dir_rows() != 0 || synth_rows() != 0) {
        unlink(FILE_PATH);
        return 1;
    }
    unlink(FILE_PATH);
    report_end();
    printf("OPATHMUSL OK\n");
    return 0;
}
