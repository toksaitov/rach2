/*
 * check.c: process 1 of the virtiofs case, which mounts a read-only share
 * through the virtio file system device, reads, maps and runs its files, and
 * ends the mount after the host's daemon has gone.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/wait.h>
#include <unistd.h>

#define TAG        "share"
#define PLACE      "/s"
#define BIG_BYTES  (3u * 1024u * 1024u + 1000u)
#define MANY       300
#define FUSE_MAGIC 0x65735546
#define HELLO_EXIT 7

/** End a failing check: say which, and power off when this is process 1. */
static void require(int ok, const char *name)
{
    if (!ok) {
        dprintf(2, "VIRTIOFS FAIL: %s: %s\n", name, strerror(errno));
        if (getpid() == 1) {
            reboot(RB_POWER_OFF);
        }
        _exit(1);
    }
}

/** The byte at `at` of the share's file `big`, as run.sh writes it. */
static unsigned char big_byte(unsigned long at)
{
    return (unsigned char)((at * 7u + at / 4096u) & 0xffu);
}

/** Whether `n` bytes at `p` are those of `big` from `at` on. */
static int big_same(const unsigned char *p, unsigned long at, unsigned long n)
{
    unsigned long i;

    for (i = 0; i < n; i++) {
        if (p[i] != big_byte(at + i)) {
            return 0;
        }
    }
    return 1;
}

/** The whole of the small file `name` of the share, which must be `text`. */
static int file_is(const char *name, const char *text)
{
    char buf[256];
    int fd = open(name, O_RDONLY);
    ssize_t n;

    if (fd < 0) {
        return 0;
    }
    n = read(fd, buf, sizeof(buf));
    close(fd);
    return n == (ssize_t)strlen(text) && memcmp(buf, text, (size_t)n) == 0;
}

/** Mounts that must fail, and how. */
static void refusals(void)
{
    require(mount("nosuch", PLACE, "virtiofs", MS_RDONLY, NULL) == -1 && errno == EINVAL,
            "a tag no device has is EINVAL");
    require(mount(TAG, PLACE, "virtiofs", MS_RDONLY, "dax") == -1 && errno == EINVAL,
            "an option is EINVAL");
}

/** The share mounted writable: the host refuses every change. */
static void host_refuses(void)
{
    struct stat st;

    require(mount(TAG, PLACE, "virtiofs", 0, NULL) == 0, "mount writable");
    require(mount(TAG, "/t", "virtiofs", MS_RDONLY, NULL) == -1 && errno == EBUSY,
            "a second mount of the tag is EBUSY");
    require(open(PLACE "/new", O_WRONLY | O_CREAT, 0644) == -1 && errno == EROFS,
            "the host refuses a new file");
    require(open(PLACE "/small", O_WRONLY) == -1 && errno == EROFS, "the host refuses a write");
    require(mkdir(PLACE "/dir", 0755) == -1 && errno == EROFS, "the host refuses a directory");
    require(unlink(PLACE "/small") == -1 && errno == EROFS, "the host refuses a removal");
    require(chmod(PLACE "/small", 0600) == -1 && errno == EROFS, "the host refuses chmod");
    require(stat(PLACE "/small", &st) == 0 && (st.st_mode & 07777) == 0644, "the mode stays");
    require(file_is(PLACE "/small", "virtiofs\n"), "the file stays");
    require(umount(PLACE) == 0, "unmount writable");
}

/** Read a file of many pages by reads of several sizes and at offsets. */
static void read_big(void)
{
    static unsigned char buf[1024 * 1024];
    unsigned long at = 0;
    struct stat st;
    ssize_t n;
    int fd = open(PLACE "/big", O_RDONLY);

    require(fd >= 0 && fstat(fd, &st) == 0 && st.st_size == BIG_BYTES, "big's size");
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        require(big_same(buf, at, (unsigned long)n), "big read in order");
        at += (unsigned long)n;
    }
    require(n == 0 && at == BIG_BYTES, "big read to its end");
    require(pread(fd, buf, 10000, 2000000) == 10000 && big_same(buf, 2000000, 10000),
            "big read at an offset");
    require(pread(fd, buf, 4096, BIG_BYTES - 100) == 100, "big read past its end");
    close(fd);
    fd = open(PLACE "/big", O_RDONLY | O_DIRECT);
    require(fd >= 0 && pread(fd, buf, sizeof(buf), 1048576) == (ssize_t)sizeof(buf) &&
                big_same(buf, 1048576, sizeof(buf)),
            "big read directly");
    close(fd);
}

/** Map a file privately and shared, read-only. */
static void map_big(void)
{
    int fd = open(PLACE "/big", O_RDONLY);
    unsigned char *p, *q;

    require(fd >= 0, "open big to map");
    p = mmap(NULL, BIG_BYTES, PROT_READ, MAP_PRIVATE, fd, 0);
    require(p != MAP_FAILED && big_same(p, 0, BIG_BYTES), "big mapped privately");
    q = mmap(NULL, 8192, PROT_READ, MAP_SHARED, fd, 1048576);
    require(q != MAP_FAILED && big_same(q, 1048576, 8192), "big mapped shared");
    require(mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED,
            "no writable shared map of a read-only file");
    munmap(p, BIG_BYTES);
    munmap(q, 8192);
    close(fd);
}

/** List a directory of many names. */
static void list_many(void)
{
    DIR *d = opendir(PLACE "/many");
    struct dirent *e;
    int names = 0;

    require(d != NULL, "open many");
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) {
            names++;
        }
    }
    closedir(d);
    require(names == MANY, "many's names");
    require(file_is(PLACE "/many/n123", "123\n"), "a name of many");
}

/** Run the share's program `hello`, a copy of this one, and see it end. */
static void run_hello(void)
{
    char *argv[] = {PLACE "/hello", "hello", NULL};
    char *envp[] = {NULL};
    int status;
    pid_t pid = fork();

    require(pid >= 0, "fork for hello");
    if (pid == 0) {
        execve(argv[0], argv, envp);
        _exit(127);
    }
    require(waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
                WEXITSTATUS(status) == HELLO_EXIT,
            "hello ran from the share");
}

/** Print `line`, and read the host's answer to it, a line on the console:
 * its first byte, or 0 for none. */
static char host_answer(const char *line)
{
    char c, answer = 0;

    dprintf(1, "%s\n", line);
    while (read(0, &c, 1) == 1 && c != '\n') {
        if (!answer && c != '\r') {
            answer = c;
        }
    }
    return answer;
}

/** What the read-only mount gives, and the request a sync sends while the
 * share is mounted. */
static void read_only(void)
{
    struct statfs fs;
    struct stat st;
    char link[64];
    ssize_t n;

    require(mount(TAG, PLACE, "virtiofs", MS_RDONLY, NULL) == 0, "mount read-only");
    require(open(PLACE "/new", O_WRONLY | O_CREAT, 0644) == -1 && errno == EROFS,
            "the guest refuses a new file");
    require(file_is(PLACE "/small", "virtiofs\n"), "small's text");
    require(stat(PLACE "/small", &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 9,
            "small's attributes");
    n = readlink(PLACE "/link", link, sizeof(link));
    require(n == 5 && memcmp(link, "small", 5) == 0, "link's target");
    require(file_is(PLACE "/link", "virtiofs\n"), "through the link");
    require(statfs(PLACE, &fs) == 0 && fs.f_type == FUSE_MAGIC, "statfs");
    read_big();
    map_big();
    list_many();
    run_hello();
    sync();
    require(host_answer("VIRTIOFS SYNCED") == 'k', "sync sends the daemon SYNCFS");
}

/** Whether process `pid` sleeps in the wait named `name` (/proc/PID/wchan). */
static int sleeps_in(pid_t pid, const char *name)
{
    char path[64], wchan[64];
    ssize_t n;
    int fd;

    snprintf(path, sizeof(path), "/proc/%d/wchan", (int)pid);
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        return 0;
    }
    n = read(fd, wchan, sizeof(wchan) - 1);
    close(fd);
    wchan[n > 0 ? n : 0] = '\0';
    return strcmp(wchan, name) == 0;
}

/** Wait until the child `pid` sleeps in the wait named `name`; fail as
 * `what` when it ends first, with its exit status as the error. */
static void wait_asleep(pid_t pid, const char *name, const char *what)
{
    int status;
    pid_t got;

    while (!sleeps_in(pid, name)) {
        got = waitpid(pid, &status, WNOHANG);
        if (got != 0) {
            errno = got == pid && WIFEXITED(status) ? WEXITSTATUS(status) : errno;
            require(0, what);
        }
        sched_yield();
    }
}

/** Whether a line of /proc/mounts names the tag. */
static int tag_mounted(void)
{
    char buf[4096];
    ssize_t n;
    int fd = open("/proc/mounts", O_RDONLY);

    require(fd >= 0, "open /proc/mounts");
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    require(n >= 0, "read /proc/mounts");
    buf[n] = '\0';
    return strstr(buf, TAG " " PLACE " virtiofs") != NULL;
}

/**
 * The host's daemon goes: run.sh stops virtiofsd when it reads the line
 * VIRTIOFS STOP, and answers on the console once it has. A lookup then waits
 * for an answer that cannot come, and a forced unmount ends it with
 * ECONNABORTED, or EBUSY when the walk the abort disturbed is tried again on
 * the mount being unmounted. The unmount resets the device, and a new mount
 * either fails or waits for an INIT that cannot come until SIGKILL ends it.
 */
static void daemon_goes(void)
{
    int status, ended = 0;
    pid_t pid;

    require(tag_mounted(), "the share in /proc/mounts");
    require(host_answer("VIRTIOFS STOP") == 'k', "the host's answer");
    pid = fork();
    require(pid >= 0, "fork a reader");
    if (pid == 0) {
        _exit(open(PLACE "/late", O_RDONLY) < 0 ? errno : 0);
    }
    wait_asleep(pid, "request_wait_answer", "the reader waits for the gone daemon");
    require(umount2(PLACE, MNT_FORCE) == 0 || errno == EBUSY, "a forced unmount");
    require(waitpid(pid, &status, 0) == pid, "wait for the reader");
    if (!WIFEXITED(status) || (WEXITSTATUS(status) != ECONNABORTED &&
                               WEXITSTATUS(status) != ENOTCONN && WEXITSTATUS(status) != EBUSY)) {
        errno = WIFEXITED(status) ? WEXITSTATUS(status) : 0;
        require(0, "the reader ended by the forced unmount");
    }
    require(umount(PLACE) == 0 || errno == EINVAL, "unmount after the daemon went");
    require(!tag_mounted(), "the share unmounted");
    pid = fork();
    require(pid >= 0, "fork a mounter");
    if (pid == 0) {
        _exit(mount(TAG, PLACE, "virtiofs", MS_RDONLY, NULL) == 0 ? 0 : errno);
    }
    while (!sleeps_in(pid, "fuse_wait_init")) {
        if (waitpid(pid, &status, WNOHANG) == pid) {
            ended = 1;
            break;
        }
        sched_yield();
    }
    if (ended) {
        require(WIFEXITED(status) && WEXITSTATUS(status) != 0, "a mount without a daemon fails");
    } else {
        kill(pid, SIGKILL);
        require(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) &&
                    WTERMSIG(status) == SIGKILL,
                "a mount without a daemon ended by SIGKILL");
    }
    require(!tag_mounted(), "no mount left");
}

int main(int argc, char **argv)
{
    if (getpid() != 1) {
        return argc == 2 && strcmp(argv[1], "hello") == 0 ? HELLO_EXIT : 1;
    }
    require((mkdir("/proc", 0555) == 0 || errno == EEXIST) &&
                mount("proc", "/proc", "proc", 0, NULL) == 0,
            "mount proc");
    require(mkdir(PLACE, 0755) == 0 && mkdir("/t", 0755) == 0, "mount points");
    refusals();
    host_refuses();
    read_only();
    daemon_goes();
    dprintf(1, "VIRTIOFS OK\n");
    reboot(RB_POWER_OFF);
    require(0, "power off");
    return 1;
}
