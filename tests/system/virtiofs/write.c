/*
 * write.c: process 1 of the virtiofs suite's write case, which changes a
 * writable share of the host's scratch tree while the host changes it too,
 * and keeps every acknowledged write across the death of the host's daemon
 * and the mount of a new device.
 *
 * At each line VIRTIOFS HOST STEP the host, write.sh, checks or changes its
 * tree and answers on the console with a line whose first byte is k when
 * all went well. virtiofsd serves the share with --cache auto: names and
 * attributes stay valid for a second, an open drops a file's pages, and a
 * changed modification time drops them once the attributes are read again.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TAG       "share"
#define PLACE     "/s"
#define BIG_BYTES (1024u * 1024u + 333u)
#define BIG_WRITE 100000u
#define RECORD    4096u /* bytes of a record of `both` and `durable` */
#define WRITERS   4     /* the guest's writers of `both` and `log` */
#define RECORDS   64    /* records, and lines of `log`, of each writer */
#define DURABLE   16    /* records of `durable` acknowledged before the kill */
#define MTIME     1000000000L
#define LOG_BYTES (4u * 1024u * 1024u) /* room for `log`, whose host lines vary */

/** End a failing check: say which, and power off. */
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

/** Have the host do STEP, and wait for its answer: whether it went well. */
static void host(const char *step)
{
    char c, answer = 0;
    ssize_t n;

    dprintf(1, "VIRTIOFS HOST %s\n", step);
    while ((n = read(0, &c, 1)) == 1 && c != '\n') {
        if (!answer && c != '\r') {
            answer = c;
        }
    }
    errno = n < 0 ? errno : EIO;
    require(answer == 'k', step);
}

/**
 * Sleep past the second for which virtiofsd lets the guest keep a name or
 * attributes, so that what the guest asks next goes to the host. Both ends
 * of the wait are the guest's own clock, as the validity is.
 */
static void lapse(void)
{
    struct timespec t = {2, 0};

    while (nanosleep(&t, &t) != 0 && errno == EINTR) {
    }
}

/** Make `name` hold the text `text` and nothing else. */
static void put(const char *name, const char *text)
{
    size_t n = strlen(text);
    int fd = open(name, O_WRONLY | O_CREAT | O_TRUNC, 0644);

    require(fd >= 0 && write(fd, text, n) == (ssize_t)n && close(fd) == 0, name);
}

/** Whether the file `name` holds the text `text` and nothing else. */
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

/** Whether `name` is absent. */
static int absent(const char *name)
{
    struct stat st;

    return lstat(name, &st) == -1 && errno == ENOENT;
}

/** The byte at `at` of `g/big`, as write.sh computes it too. */
static unsigned char big_byte(unsigned long at)
{
    return (unsigned char)((at * 13u + at / 4096u + 5u) & 0xffu);
}

/**
 * The record `i` of the writer `who`, `g` and a number for the guest's or
 * `d` for `durable`'s: a line naming it, then dots, then a newline, RECORD
 * bytes in all, as write.sh writes the host's.
 */
static void record(char *buf, const char *who, int i)
{
    int n = snprintf(buf, RECORD, "%s %d\n", who, i);

    memset(buf + n, '.', RECORD - 1u - (unsigned)n);
    buf[RECORD - 1u] = '\n';
}

/** Read all of the file `name`, up to `cap` bytes, into `buf`: its length. */
static size_t slurp(const char *name, char *buf, size_t cap)
{
    size_t got = 0;
    ssize_t n;
    int fd = open(name, O_RDONLY);

    require(fd >= 0, name);
    while (got < cap && (n = read(fd, buf + got, cap - got)) > 0) {
        got += (size_t)n;
    }
    close(fd);
    return got;
}

/** Make `g/app` by an open with O_APPEND, and append a second line through it
 * after one the host adds, which the guest has not seen. */
static void append_new(void)
{
    int fd = open(PLACE "/g/app", O_WRONLY | O_CREAT | O_EXCL | O_APPEND, 0644);

    require(fd >= 0 && write(fd, "one\n", 4) == 4, "append to the new g/app");
    host("append");
    require(write(fd, "two\n", 4) == 4 && close(fd) == 0, "append after the host's line");
}

/** Changes the guest makes, which the host must see as soon as they return,
 * and which a new mount of the same device reads back. */
static void guest_writes(void)
{
    static unsigned char buf[BIG_WRITE];
    unsigned long at = 0;
    struct timeval times[2] = {{MTIME, 0}, {MTIME, 0}};
    struct stat st, hard;
    char target[16];
    unsigned i;
    int fd;

    require(mkdir(PLACE "/g", 0755) == 0, "mkdir g");
    put(PLACE "/g/new", "guest\n");
    fd = open(PLACE "/g/big", O_WRONLY | O_CREAT | O_EXCL, 0644);
    require(fd >= 0, "create g/big");
    while (at < BIG_BYTES) {
        unsigned n = BIG_BYTES - at < BIG_WRITE ? BIG_BYTES - at : BIG_WRITE;

        for (i = 0; i < n; i++) {
            buf[i] = big_byte(at + i);
        }
        require(write(fd, buf, n) == (ssize_t)n, "write g/big");
        at += n;
    }
    require(fsync(fd) == 0 && close(fd) == 0, "fsync g/big");
    require(symlink("new", PLACE "/g/link") == 0, "symlink g/link");
    require(link(PLACE "/g/new", PLACE "/g/hard") == 0, "link g/hard");
    put(PLACE "/g/tmp", "moved\n");
    require(rename(PLACE "/g/tmp", PLACE "/g/renamed") == 0, "rename g/tmp");
    require(chmod(PLACE "/g/new", 0600) == 0, "chmod g/new");
    require(utimes(PLACE "/g/new", times) == 0, "utimes g/new");
    fd = open(PLACE "/g/cut", O_WRONLY | O_CREAT | O_EXCL, 0644);
    memset(buf, 'c', 10000);
    require(fd >= 0 && write(fd, buf, 10000) == 10000 && close(fd) == 0, "write g/cut");
    require(truncate(PLACE "/g/cut", 100) == 0, "truncate g/cut");
    put(PLACE "/g/gone", "gone\n");
    require(unlink(PLACE "/g/gone") == 0, "unlink g/gone");
    require(mkdir(PLACE "/g/empty", 0755) == 0 && rmdir(PLACE "/g/empty") == 0, "rmdir g/empty");
    require(mkdir(PLACE "/g/sub", 0700) == 0, "mkdir g/sub");
    put(PLACE "/g/sub/deep", "deep\n");
    fd = open(PLACE "/hpatch", O_WRONLY);
    require(fd >= 0 && pwrite(fd, "AB", 2, 4) == 2 && close(fd) == 0, "patch hpatch");
    append_new();
    require(umount(PLACE) == 0 && mount(TAG, PLACE, "virtiofs", 0, NULL) == 0,
            "mount the share again");

    require(stat(PLACE "/g/new", &st) == 0 && stat(PLACE "/g/hard", &hard) == 0 &&
                st.st_ino == hard.st_ino && st.st_nlink == 2 && (st.st_mode & 07777) == 0600 &&
                st.st_mtime == MTIME,
            "g/new's attributes");
    require(readlink(PLACE "/g/link", target, sizeof(target)) == 3 && memcmp(target, "new", 3) == 0,
            "g/link's target");
    require(file_is(PLACE "/g/link", "guest\n") && file_is(PLACE "/g/renamed", "moved\n") &&
                file_is(PLACE "/g/sub/deep", "deep\n") && file_is(PLACE "/hpatch", "0123AB6789\n"),
            "the guest's files");
    require(absent(PLACE "/g/tmp") && absent(PLACE "/g/gone") && absent(PLACE "/g/empty"),
            "the guest's removals");
    require(stat(PLACE "/g/cut", &st) == 0 && st.st_size == 100, "g/cut's size");
    fd = open(PLACE "/g/big", O_RDONLY);
    require(fd >= 0, "open g/big");
    for (at = 0; at < BIG_BYTES;) {
        ssize_t n = read(fd, buf, sizeof(buf));

        require(n > 0, "read g/big");
        for (i = 0; i < (unsigned)n; i++) {
            require(buf[i] == big_byte(at + i), "g/big's bytes");
        }
        at += (unsigned long)n;
    }
    close(fd);
    host("guest");
}

/**
 * Changes the host makes. An open drops the pages the guest kept, so a file
 * the host rewrote reads anew at once; its size, the names the host made,
 * moved and removed, and the pages of a file the guest held open all follow
 * once the second of their validity has lapsed.
 */
static void host_writes(void)
{
    char buf[64];
    int fd;

    require(file_is(PLACE "/hfile", "host-one\n") && file_is(PLACE "/hgrow", "short\n") &&
                !absent(PLACE "/hgone") && !absent(PLACE "/hmove") && absent(PLACE "/hnew"),
            "the host's files before its changes");
    fd = open(PLACE "/hopen", O_RDONLY);
    require(fd >= 0 && read(fd, buf, sizeof(buf)) == 9 && memcmp(buf, "keep-one\n", 9) == 0,
            "hopen before the host's change");
    host("host");
    require(file_is(PLACE "/hfile", "host-two\n"), "an open reads the host's rewrite at once");
    lapse();
    require(file_is(PLACE "/hgrow", "longer than it was\n"), "the host's longer file");
    require(absent(PLACE "/hgone"), "the host's removal");
    require(file_is(PLACE "/hnew", "new\n"), "the host's new file");
    require(absent(PLACE "/hmove") && file_is(PLACE "/hmoved", "move\n"), "the host's rename");
    require(pread(fd, buf, sizeof(buf), 0) == 9 && memcmp(buf, "keep-two\n", 9) == 0,
            "an open file reads the host's rewrite");
    close(fd);
}

/** One of the guest's writers: its records of `both` at their places, and
 * its lines of `log` each appended by one write. */
static void writer(int who)
{
    char rec[RECORD], line[32], name[8];
    int both = open(PLACE "/both", O_WRONLY);
    int lines = open(PLACE "/log", O_WRONLY | O_APPEND);
    int i, n;

    require(both >= 0 && lines >= 0, "a writer's opens");
    snprintf(name, sizeof(name), "g%d", who);
    for (i = 0; i < RECORDS; i++) {
        record(rec, name, i);
        require(pwrite(both, rec, RECORD, (off_t)(who * RECORDS + i) * RECORD) == RECORD,
                "a writer's record");
        n = snprintf(line, sizeof(line), "g%d %d\n", who, i);
        require(write(lines, line, (size_t)n) == n, "a writer's line");
    }
    _exit(0);
}

/**
 * Check `both` and `log` as the guest's writers and the host's left them:
 * each guest record whole at its place; each of the host's records, after
 * the guest's, whole, at its place and of the host's last round, which the
 * count of its lines, `lines`, gives, since it writes whole rounds; every
 * line of `log` whole, each writer's in order, the guest's all there, and
 * the host's as many as the host wrote.
 */
static void check_together(long lines)
{
    static char both[(WRITERS + 1) * RECORDS * RECORD];
    static char text[LOG_BYTES];
    char rec[RECORD], name[24];
    int next[WRITERS] = {0};
    long host_next = 0;
    size_t n = slurp(PLACE "/both", both, sizeof(both)), at;
    int i, w;

    require(n == sizeof(both), "both's size");
    for (w = 0; w < WRITERS; w++) {
        snprintf(name, sizeof(name), "g%d", w);
        for (i = 0; i < RECORDS; i++) {
            record(rec, name, i);
            require(memcmp(both + (size_t)(w * RECORDS + i) * RECORD, rec, RECORD) == 0,
                    "a guest record of both");
        }
    }
    errno = 0;
    require(lines > 0 && lines % RECORDS == 0, "the host's lines are whole rounds");
    snprintf(name, sizeof(name), "h%ld", lines / RECORDS - 1);
    for (i = 0; i < RECORDS; i++) {
        record(rec, name, i);
        require(memcmp(both + (size_t)(WRITERS * RECORDS + i) * RECORD, rec, RECORD) == 0,
                "a host record of both, of the host's last round");
    }
    n = slurp(PLACE "/log", text, sizeof(text));
    require(n < sizeof(text), "log's size");
    for (at = 0; at < n;) {
        char *end = memchr(text + at, '\n', n - at);
        int who = -1, num = -1;
        long r = -1;

        require(end != NULL, "log ends with a whole line");
        *end = '\0';
        if (sscanf(text + at, "g%d %d", &who, &num) == 2) {
            require(who >= 0 && who < WRITERS && num == next[who], "a guest line of log");
            next[who]++;
        } else {
            require(sscanf(text + at, "h%ld %d", &r, &num) == 2 && r * RECORDS + num == host_next,
                    "a host line of log");
            host_next++;
        }
        at = (size_t)(end - text) + 1u;
    }
    for (w = 0; w < WRITERS; w++) {
        require(next[w] == RECORDS, "every guest line of log");
    }
    errno = 0;
    require(host_next == lines, "every host line of log");
}

/** Read the host's count of its lines of `log`, a number on the console. */
static long host_lines(void)
{
    char buf[32], c;
    size_t n = 0;

    while (read(0, &c, 1) == 1 && c != '\n') {
        if (c >= '0' && c <= '9' && n < sizeof(buf) - 1u) {
            buf[n++] = c;
        }
    }
    buf[n] = '\0';
    errno = EIO;
    require(n > 0, "the host's count of its lines");
    return strtol(buf, NULL, 10);
}

/**
 * The guest's writers and the host's write `both` and `log` at once: the
 * host rewrites its records and appends its lines from the moment it answers
 * until the guest's writers have ended. Both sides then find every record
 * and every line whole.
 */
static void together(void)
{
    int fd, w, status;
    long lines;
    pid_t pid[WRITERS];

    fd = open(PLACE "/both", O_WRONLY | O_CREAT | O_EXCL, 0644);
    require(fd >= 0 && close(fd) == 0, "create both");
    fd = open(PLACE "/log", O_WRONLY | O_CREAT | O_EXCL, 0644);
    require(fd >= 0 && close(fd) == 0, "create log");
    host("together");
    for (w = 0; w < WRITERS; w++) {
        pid[w] = fork();
        require(pid[w] >= 0, "fork a writer");
        if (pid[w] == 0) {
            writer(w);
        }
    }
    for (w = 0; w < WRITERS; w++) {
        require(waitpid(pid[w], &status, 0) == pid[w] && WIFEXITED(status) &&
                    WEXITSTATUS(status) == 0,
                "a writer's end");
    }
    host("apart");
    lines = host_lines();
    lapse();
    check_together(lines);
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

/** Whether `durable` holds its first `count` records and nothing else. */
static int durable_is(int count)
{
    static char buf[(DURABLE + 2) * RECORD];
    char rec[RECORD];
    size_t n = slurp(PLACE "/durable", buf, sizeof(buf));
    int i;

    if (n != (size_t)count * RECORD) {
        return 0;
    }
    for (i = 0; i < count; i++) {
        record(rec, "d", i);
        if (memcmp(buf + (size_t)i * RECORD, rec, RECORD) != 0) {
            return 0;
        }
    }
    return 1;
}

/**
 * The host's daemon dies after the guest's writes of `durable` were
 * answered, and under one that waits. Taking the device out ends the wait
 * with an error and leaves the mount, which says ENOTCONN until it is
 * unmounted. A new device with the same tag then mounts, and the host and
 * the guest find every answered write and none of the one that waited; the
 * guest writes it again through the new mount.
 */
static void daemon_dies(void)
{
    char rec[RECORD];
    struct stat st;
    int fd, i, status;
    pid_t pid;

    fd = open(PLACE "/durable", O_WRONLY | O_CREAT | O_APPEND, 0644);
    require(fd >= 0, "create durable");
    for (i = 0; i < DURABLE; i++) {
        record(rec, "d", i);
        require(write(fd, rec, RECORD) == RECORD, "write durable");
    }
    host("kill");
    pid = fork();
    require(pid >= 0, "fork a late writer");
    if (pid == 0) {
        record(rec, "d", DURABLE);
        _exit(write(fd, rec, RECORD) < 0 ? errno : 0);
    }
    wait_asleep(pid, "request_wait_answer", "the late writer waits for the dead daemon");
    host("unplug");
    require(waitpid(pid, &status, 0) == pid && WIFEXITED(status), "the late writer's end");
    errno = WEXITSTATUS(status);
    require(errno == ECONNABORTED || errno == ENOTCONN, "the late write ends with an error");
    close(fd);
    require(stat(PLACE "/never", &st) == -1 && errno == ENOTCONN, "the mount says ENOTCONN");
    require(umount(PLACE) == 0, "unmount the share whose device went");
    host("plug");
    while (mount(TAG, PLACE, "virtiofs", 0, NULL) != 0) {
        require(errno == EINVAL, "mount the new device");
        sched_yield();
    }
    require(durable_is(DURABLE), "durable holds every answered write and no other");
    fd = open(PLACE "/durable", O_WRONLY | O_APPEND);
    record(rec, "d", DURABLE);
    require(fd >= 0 && write(fd, rec, RECORD) == RECORD && fsync(fd) == 0 && close(fd) == 0,
            "write durable again");
    require(durable_is(DURABLE + 1), "durable after the new mount");
    host("again");
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    require(getpid() == 1, "process 1");
    require((mkdir("/proc", 0555) == 0 || errno == EEXIST) &&
                mount("proc", "/proc", "proc", 0, NULL) == 0,
            "mount proc");
    require(mkdir(PLACE, 0755) == 0, "the mount point");
    require(mount(TAG, PLACE, "virtiofs", 0, NULL) == 0, "mount the share writable");
    guest_writes();
    host_writes();
    together();
    daemon_dies();
    require(umount(PLACE) == 0, "unmount");
    dprintf(1, "VIRTIOFS OK\n");
    reboot(RB_POWER_OFF);
    require(0, "power off");
    return 1;
}
