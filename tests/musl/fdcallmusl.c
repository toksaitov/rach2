/**
 * fdcallmusl: check the descriptor forms of the calls that take a path.
 *
 * GNU libc's fstat and futimens are these forms: fstatat64 with an empty path
 * and AT_EMPTY_PATH, and utimensat with a NULL path. musl makes few of them:
 * on x86-64 its fstat is fstat and its fstatat makes an empty path with
 * AT_EMPTY_PATH an fstat too, and on i686 both make statx. So the rows call
 * the kernel by number, with the layout the kernel writes, and require the
 * empty-path form to report what fstat64 reports for the same descriptor,
 * byte for byte, on each kind of descriptor there is: a file, a directory, a
 * pipe, a socket, a device and the terminal. With AT_FDCWD the empty path is
 * the working directory, which must report what a path to it reports.
 *
 * utimensat with a NULL path sets the times of the file the descriptor is
 * open on, and so does an empty path with AT_EMPTY_PATH; musl's futimens is
 * the same call. The rows set explicit times and read them back, and check
 * each error Linux returns for a NULL path: a flag, AT_FDCWD, a descriptor
 * that is not open, and a nanosecond count out of range, besides the pipe
 * that has no times to set. Two UTIME_OMIT return 0 before anything else is
 * looked at.
 *
 * /dev/fd/N and /proc/self/fd/N open what descriptor N is open on: a pipe's
 * read end opened by its link reads what the pipe's writer wrote, as bash's
 * process substitution reads it; opened for writing it is a new write end of
 * the pipe, as glibc's freopen of a stream on a pipe opens it, and the write
 * end opened for reading and writing with O_NONBLOCK is a new end of both
 * kinds with a description of its own; a file opened by its link starts a
 * description of its own at offset 0, and so does a device, whose new
 * description may have more access and other status flags than the first,
 * as a DRM program's second file of one device needs; /dev/stdin is
 * descriptor 0's file. A device opened through a node of its own, one of
 * /dev/null's numbers with mode 0600 on a private tmpfs, since the KRFFS root
 * the test image boots makes no device node, is opened again by the node's
 * mode, as Linux follows the descriptor's path: uid 1000, which inherits the
 * descriptor, is refused with EACCES though /dev/null is 0666, and root
 * opens it again once the node has lost its name. User 1000 is the NEW of
 * 1000 when a native run gives `ids=OLD:NEW,...` (tests/native/Readme.md).
 *
 * Prints `FDCALLMUSL OK` and exits 0 on success, and prints
 * `FDCALLMUSL FAIL (detail)` and exits 1 otherwise.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../probe_args.h"

/* The file and the directory the time rows make and remove. */
#define FILE_PATH "/fdcall.tmp"
#define DIR_PATH  "/fdcalldir"
/* The private tmpfs the node rows mount, without MS_NODEV, since KRFFS
 * makes no device node and /dev/shm and /tmp are nodev, and their node. */
#define NODE_MNT  "/fdcall.mnt"
#define NODE_PATH NODE_MNT "/null"

/* An instant with a nanosecond part, so a store that drops it shows. */
#define WHEN_SEC  1786712707L
#define WHEN_NSEC 123456789L

/*
 * The stat the kernel writes (man/man2/stat.2): i386's stat64, through
 * fstat64, stat64 and fstatat64, and x86-64's stat, through fstat, stat and
 * newfstatat.
 */
#if defined __x86_64__
struct kstat {
    unsigned long st_dev;
    unsigned long st_ino;
    unsigned long st_nlink;
    unsigned int st_mode;
    unsigned int st_uid;
    unsigned int st_gid;
    unsigned int pad0;
    unsigned long st_rdev;
    long st_size;
    long st_blksize;
    long st_blocks;
    unsigned long st_atime_sec;
    unsigned long st_atime_nsec;
    unsigned long st_mtime_sec;
    unsigned long st_mtime_nsec;
    unsigned long st_ctime_sec;
    unsigned long st_ctime_nsec;
    long unused[3];
};
#define SYS_FSTAT   SYS_fstat
#define SYS_STAT    SYS_stat
#define SYS_FSTATAT SYS_newfstatat
#else
struct kstat {
    unsigned long long st_dev;
    unsigned char pad0[4];
    unsigned long old_st_ino;
    unsigned int st_mode;
    unsigned int st_nlink;
    unsigned long st_uid;
    unsigned long st_gid;
    unsigned long long st_rdev;
    unsigned char pad3[4];
    long long st_size;
    unsigned long st_blksize;
    unsigned long long st_blocks;
    unsigned long st_atime_sec;
    unsigned long st_atime_nsec;
    unsigned long st_mtime_sec;
    unsigned long st_mtime_nsec;
    unsigned long st_ctime_sec;
    unsigned long st_ctime_nsec;
    unsigned long long st_ino;
};
#define SYS_FSTAT   SYS_fstat64
#define SYS_STAT    SYS_stat64
#define SYS_FSTATAT SYS_fstatat64
#endif

/* The timespec utimensat takes, with seconds of a long's width: 32 bits on
 * i386, whose call is 320, and 64 on x86-64. */
struct ktimespec {
    long tv_sec;
    long tv_nsec;
};

/** Report one failed check and return 1, the probe's failure status. */
static int fail(const char *what)
{
    printf("FDCALLMUSL FAIL (%s)\n", what);

    return 1;
}

/** Whether a raw call returned -1 with `err`. */
static int refused(long rc, int err)
{
    return rc == -1 && errno == err;
}

/**
 * Whether fstatat64 of `fd` with an empty path and AT_EMPTY_PATH reports what
 * fstat64 reports, and the file type is `type`. Each buffer starts with its
 * own fill, so a field the call leaves alone shows as a difference.
 */
static int same_as_fstat(int fd, unsigned int type, const char *path)
{
    struct kstat by_fd, by_empty;

    memset(&by_fd, 0xAA, sizeof(by_fd));
    memset(&by_empty, 0x55, sizeof(by_empty));
    if (syscall(SYS_FSTAT, fd, &by_fd) != 0) {
        return 0;
    }
    if (syscall(SYS_FSTATAT, fd, path, &by_empty, AT_EMPTY_PATH) != 0) {
        return 0;
    }
    return memcmp(&by_fd, &by_empty, sizeof(by_fd)) == 0 && (by_fd.st_mode & 0170000) == type;
}

/**
 * Check fstatat with an empty path on each kind of descriptor, with AT_FDCWD,
 * and its errors. Returns 0, or 1 once the failure is reported.
 */
static int stat_rows(void)
{
    struct kstat by_path, by_empty;
    int pipefd[2];
    int fd;
    int ok;

    fd = open("/hello.txt", O_RDONLY);
    ok = fd >= 0 && same_as_fstat(fd, 0100000, "");
    close(fd);
    if (!ok) {
        return fail("a regular file");
    }
    fd = open("/", O_RDONLY | O_DIRECTORY);
    ok = fd >= 0 && same_as_fstat(fd, 0040000, "");
    close(fd);
    if (!ok) {
        return fail("a directory");
    }
    if (pipe(pipefd) != 0) {
        return fail("pipe");
    }
    ok = same_as_fstat(pipefd[0], 0010000, "") && same_as_fstat(pipefd[1], 0010000, "");
    close(pipefd[0]);
    close(pipefd[1]);
    if (!ok) {
        return fail("a pipe");
    }
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    ok = fd >= 0 && same_as_fstat(fd, 0140000, "");
    close(fd);
    if (!ok) {
        return fail("a socket");
    }
    fd = open("/dev/null", O_RDWR);
    ok = fd >= 0 && same_as_fstat(fd, 0020000, "");
    close(fd);
    if (!ok) {
        return fail("a device");
    }
    if (!same_as_fstat(1, 0020000, "")) {
        return fail("the terminal");
    }
    fd = open("/hello.txt", O_RDONLY);
    ok = fd >= 0 && same_as_fstat(fd, 0100000, NULL);
    close(fd);
    if (!ok) {
        return fail("a null path with AT_EMPTY_PATH is not the descriptor");
    }

    /* AT_FDCWD: the working directory, as a path to it reports it. */
    if (chdir("/dev") != 0) {
        return fail("chdir to /dev");
    }
    memset(&by_path, 0xAA, sizeof(by_path));
    memset(&by_empty, 0x55, sizeof(by_empty));
    ok = syscall(SYS_STAT, "/dev", &by_path) == 0 &&
         syscall(SYS_FSTATAT, AT_FDCWD, "", &by_empty, AT_EMPTY_PATH) == 0 &&
         memcmp(&by_path, &by_empty, sizeof(by_path)) == 0;
    chdir("/");
    if (!ok) {
        return fail("an empty path with AT_FDCWD is not the working directory");
    }

    /* A path that is not empty is looked up as ever, the flag or not. */
    memset(&by_path, 0xAA, sizeof(by_path));
    memset(&by_empty, 0x55, sizeof(by_empty));
    if (syscall(SYS_STAT, "/hello.txt", &by_path) != 0 ||
        syscall(SYS_FSTATAT, AT_FDCWD, "/hello.txt", &by_empty, AT_EMPTY_PATH) != 0 ||
        memcmp(&by_path, &by_empty, sizeof(by_path)) != 0) {
        return fail("a path with AT_EMPTY_PATH is not looked up");
    }

    if (!refused(syscall(SYS_FSTATAT, 0, "", &by_empty, 0), ENOENT)) {
        return fail("an empty path without AT_EMPTY_PATH is not ENOENT");
    }
    if (!refused(syscall(SYS_FSTATAT, 999, "", &by_empty, AT_EMPTY_PATH), EBADF)) {
        return fail("AT_EMPTY_PATH on a descriptor that is not open is not EBADF");
    }
    if (!refused(syscall(SYS_FSTATAT, AT_FDCWD, "/", &by_empty, 0x8000), EINVAL)) {
        return fail("an unknown flag with the root's path is not EINVAL");
    }
    return 0;
}

/** Whether the file at `path`, or open on `fd` when `path` is NULL, has
 * the access and modification times `sec` and `nsec`. */
static int times_are(int fd, const char *path, long sec, long nsec)
{
    struct kstat st;
    long rc = path ? syscall(SYS_STAT, path, &st) : syscall(SYS_FSTAT, fd, &st);

    return rc == 0 && (long)st.st_atime_sec == sec && (long)st.st_atime_nsec == nsec &&
           (long)st.st_mtime_sec == sec && (long)st.st_mtime_nsec == nsec;
}

/** Set both times of `kt` to `sec` and `nsec`. */
static void set_both(struct ktimespec *kt, long sec, long nsec)
{
    kt[0].tv_sec = sec;
    kt[0].tv_nsec = nsec;
    kt[1].tv_sec = sec;
    kt[1].tv_nsec = nsec;
}

/**
 * Check utimensat with a NULL path, and with an empty one and AT_EMPTY_PATH,
 * on `fd`, a descriptor open on `FILE_PATH`, and the errors for a NULL path.
 * Makes `DIR_PATH` for the working-directory row. Returns 0, or 1 once the
 * failure is reported.
 */
static int utimens_rows(int fd)
{
    struct ktimespec kt[2];
    struct timespec ts[2];
    struct kstat st;
    int pipefd[2];
    long before;
    long after;
    long rc;

    set_both(kt, WHEN_SEC, WHEN_NSEC);
    if (syscall(SYS_utimensat, fd, NULL, kt, 0) != 0 || !times_are(fd, NULL, WHEN_SEC, WHEN_NSEC)) {
        return fail("a null path does not set the times of the descriptor's file");
    }
    ts[0].tv_sec = WHEN_SEC + 60;
    ts[0].tv_nsec = 0;
    ts[1] = ts[0];
    if (futimens(fd, ts) != 0 || !times_are(fd, NULL, WHEN_SEC + 60, 0)) {
        return fail("musl's futimens does not set the times");
    }
    set_both(kt, WHEN_SEC + 120, 5);
    if (syscall(SYS_utimensat, fd, "", kt, AT_EMPTY_PATH) != 0 ||
        !times_are(fd, NULL, WHEN_SEC + 120, 5)) {
        return fail("an empty path with AT_EMPTY_PATH does not set the descriptor's times");
    }
    before = (long)time(NULL);
    if (syscall(SYS_utimensat, fd, NULL, NULL, 0) != 0 || syscall(SYS_FSTAT, fd, &st) != 0) {
        return fail("a null path with null times");
    }
    after = (long)time(NULL);
    if ((long)st.st_mtime_sec < before || (long)st.st_mtime_sec > after) {
        return fail("a null path with null times does not set the time to now");
    }

    if (!refused(syscall(SYS_utimensat, fd, NULL, kt, AT_SYMLINK_NOFOLLOW), EINVAL)) {
        return fail("a null path with AT_SYMLINK_NOFOLLOW is not EINVAL");
    }
    if (!refused(syscall(SYS_utimensat, AT_FDCWD, NULL, kt, 0), EFAULT)) {
        return fail("a null path with AT_FDCWD is not EFAULT");
    }
    if (!refused(syscall(SYS_utimensat, 999, NULL, kt, 0), EBADF)) {
        return fail("a null path on a descriptor that is not open is not EBADF");
    }
    if (!refused(syscall(SYS_utimensat, AT_FDCWD, FILE_PATH, kt, 0x8000), EINVAL)) {
        return fail("an unknown flag is not EINVAL");
    }
    kt[1].tv_nsec = 1000000000L;
    if (!refused(syscall(SYS_utimensat, fd, NULL, kt, 0), EINVAL)) {
        return fail("a nanosecond count out of range is not EINVAL");
    }
    kt[0].tv_nsec = UTIME_OMIT;
    kt[1].tv_nsec = UTIME_OMIT;
    if (syscall(SYS_utimensat, 999, NULL, kt, 0x8000) != 0) {
        return fail("two UTIME_OMIT look at the descriptor and the flags");
    }
    if (pipe(pipefd) != 0) {
        return fail("pipe");
    }
    rc = syscall(SYS_utimensat, pipefd[0], NULL, NULL, 0);
    close(pipefd[0]);
    close(pipefd[1]);
    if (!refused(rc, EROFS)) {
        return fail("a pipe, which has no times, is not EROFS");
    }

    /* AT_FDCWD with AT_EMPTY_PATH: the working directory. */
    if (mkdir(DIR_PATH, 0755) != 0 || chdir(DIR_PATH) != 0) {
        return fail("the working directory for the time rows");
    }
    set_both(kt, WHEN_SEC, WHEN_NSEC);
    rc = syscall(SYS_utimensat, AT_FDCWD, "", kt, AT_EMPTY_PATH);
    chdir("/");
    if (rc != 0 || !times_are(-1, DIR_PATH, WHEN_SEC, WHEN_NSEC)) {
        return fail("an empty path with AT_FDCWD does not set the working directory's times");
    }
    return 0;
}

/**
 * Check that /proc/self/fd/N of the read end `p[0]` of an empty pipe opens a
 * write end of it for O_WRONLY, and that of the write end `p[1]` an end of
 * both kinds for O_RDWR, whose O_NONBLOCK is its own. Returns 0, or 1 once
 * the failure is reported.
 */
static int pipe_reopen_rows(const int p[2])
{
    char path[32], buf[8];
    int w;

    snprintf(path, sizeof(path), "/proc/self/fd/%d", p[0]);
    w = open(path, O_WRONLY);
    if (w < 0 || write(w, "end", 3) != 3 || read(p[0], buf, 3) != 3 || memcmp(buf, "end", 3) != 0) {
        return fail("a pipe's read end opened for writing by /proc/self/fd/N did not write it");
    }
    close(w);
    snprintf(path, sizeof(path), "/proc/self/fd/%d", p[1]);
    w = open(path, O_RDWR | O_NONBLOCK);
    if (w < 0 || (fcntl(w, F_GETFL) & (O_ACCMODE | O_NONBLOCK)) != (O_RDWR | O_NONBLOCK) ||
        (fcntl(p[1], F_GETFL) & O_NONBLOCK) != 0 || read(w, buf, 1) != -1 || errno != EAGAIN ||
        write(p[1], "two", 3) != 3 || read(w, buf, 3) != 3 || memcmp(buf, "two", 3) != 0) {
        return fail(
            "a pipe's write end opened for both by /proc/self/fd/N was not an end of its own");
    }
    close(w);
    return 0;
}

/**
 * Check opens of descriptors by their links in /dev/fd and /proc/self/fd, and
 * /dev/stdin. Returns 0, or 1 once the failure is reported.
 */
static int fd_link_rows(void)
{
    char path[32], buf[8];
    struct stat a, b;
    int p[2], r, f, g;

    if (pipe(p) != 0 || write(p[1], "sub", 3) != 3) {
        return fail("a pipe for /dev/fd");
    }
    snprintf(path, sizeof(path), "/dev/fd/%d", p[0]);
    r = open(path, O_RDONLY);
    if (r < 0 || read(r, buf, 3) != 3 || memcmp(buf, "sub", 3) != 0) {
        return fail("a pipe opened by /dev/fd/N did not read the pipe");
    }
    close(r);
    if (pipe_reopen_rows(p) != 0) {
        return 1;
    }
    close(p[0]);
    close(p[1]);
    f = open(FILE_PATH, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (f < 0 || write(f, "abc", 3) != 3) {
        return fail("a file for /proc/self/fd");
    }
    snprintf(path, sizeof(path), "/proc/self/fd/%d", f);
    g = open(path, O_RDONLY);
    if (g < 0 || read(g, buf, 3) != 3 || memcmp(buf, "abc", 3) != 0 || lseek(f, 0, SEEK_CUR) != 3) {
        return fail("a file opened by /proc/self/fd/N was not a description of its own");
    }
    close(g);
    close(f);
    f = open("/dev/null", O_RDONLY);
    snprintf(path, sizeof(path), "/proc/self/fd/%d", f);
    g = open(path, O_RDWR | O_NONBLOCK);
    if (f < 0 || g < 0 || (fcntl(f, F_GETFL) & (O_ACCMODE | O_NONBLOCK)) != O_RDONLY ||
        (fcntl(g, F_GETFL) & (O_ACCMODE | O_NONBLOCK)) != (O_RDWR | O_NONBLOCK) ||
        write(g, "x", 1) != 1) {
        return fail("a device opened by /proc/self/fd/N was not a description of its own");
    }
    close(g);
    close(f);
    if (stat("/dev/stdin", &a) != 0 || fstat(0, &b) != 0 || a.st_ino != b.st_ino ||
        a.st_rdev != b.st_rdev || stat("/dev/fd", &a) != 0 || !S_ISDIR(a.st_mode)) {
        return fail("/dev/stdin is not descriptor 0's file, or /dev/fd no directory");
    }
    return 0;
}

/**
 * Remove the node rows' node and the tmpfs under it, whichever of them is
 * there.
 */
static void node_cleanup(void)
{
    unlink(NODE_PATH);
    umount2(NODE_MNT, 0);
    rmdir(NODE_MNT);
}

/**
 * Check that /proc/self/fd/N of a device opened through a device node of a
 * tmpfs mounted without MS_NODEV checks that node's mode, not /dev's, and
 * still opens the device once the node is unlinked. The caller removes the
 * node and the mount (`node_cleanup`). Returns 0, or 1 once the failure is
 * reported.
 */
static int node_link_rows(void)
{
    char path[32];
    int f, g, status = -1;
    pid_t pid;

    if (mkdir(NODE_MNT, 0755) != 0 || mount("tmpfs", NODE_MNT, "tmpfs", 0, NULL) != 0) {
        return fail("could not mount a tmpfs for a device node");
    }
    if (mknod(NODE_PATH, S_IFCHR | 0600, makedev(1, 3)) != 0 || chmod(NODE_PATH, 0600) != 0) {
        return fail("could not make a node of /dev/null's numbers");
    }
    f = open(NODE_PATH, O_RDONLY);
    if (f < 0) {
        return fail("root could not open its node of /dev/null");
    }
    snprintf(path, sizeof(path), "/proc/self/fd/%d", f);
    pid = fork();
    if (pid == 0) {
        if (setuid((uid_t)probe_id(1000)) != 0) {
            _exit(2);
        }
        g = open(path, O_RDONLY);
        _exit(g < 0 && errno == EACCES ? 0 : 1);
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        close(f);
        return fail("uid 1000 opened a 0600 node's device again by /proc/self/fd/N");
    }
    unlink(NODE_PATH);
    g = open(path, O_WRONLY);
    if (g < 0 || write(g, "x", 1) != 1) {
        if (g >= 0) {
            close(g);
        }
        close(f);
        return fail("root could not open an unlinked node's device by /proc/self/fd/N");
    }
    close(g);
    close(f);
    return 0;
}

int main(int argc, char **argv)
{
    int rc;
    int fd;

    probe_args(argc, argv);
    rc = stat_rows();
    if (rc == 0) {
        rc = fd_link_rows();
    }
    if (rc == 0) {
        rc = node_link_rows();
    }
    node_cleanup();
    unlink(FILE_PATH);
    rmdir(DIR_PATH);
    if (rc == 0) {
        fd = open(FILE_PATH, O_RDWR | O_CREAT | O_TRUNC, 0644);
        rc = fd < 0 ? fail("could not create the file") : utimens_rows(fd);
        close(fd);
    }
    unlink(FILE_PATH);
    rmdir(DIR_PATH);
    if (rc == 0) {
        printf("FDCALLMUSL OK\n");
    }
    return rc;
}
