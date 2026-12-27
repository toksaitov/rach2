/**
 * mountinfomusl: check that /proc/PID/mountinfo and mounts are of the process
 * they name, that they tell a poll of every change, and that they and
 * /proc/PID/environ give long text whole.
 *
 * The program works in a mount namespace of its own, made private, on a tmpfs
 * at /tmp/mountinfo, under a tmpfs of the namespace's own at /tmp, so that it
 * makes and removes nothing on the machine's file systems. Children with a
 * namespace or a root of their own wait at a pipe while the program reads their
 * tables. A poll of an open table answers POLLERR and POLLPRI once after each
 * change of its namespace's mounts, as Linux's `mounts_poll` does
 * (fs/proc_namespace.c), to poll and to epoll, among them a set that takes the
 * edges and that another watches, as systemd watches the set of libmount's
 * monitor.
 *
 * Its child that waits is user 1000 and group 1001, or their NEWs when a
 * native run gives `ids=OLD:NEW,...` (tests/native/Readme.md), which the
 * program passes to the child it executes.
 *
 * It must run as root. It prints `MOUNTINFOMUSL OK` and exits 0 on success,
 * and prints `MOUNTINFOMUSL FAIL (detail)` and exits 1 otherwise; the
 * namespace's end takes the mounts. It writes etude's report records
 * (probe_report.h) for the case ETUDE_CASE names.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../probe_args.h"
#include "../probe_report.h"
#include "pollwait.h"

#define TOP "/tmp/mountinfo"

/* The variables of the long environment, and the bytes of each with its
 * NUL: 320 KiB in all. */
#define VARS      5
#define VAR_BYTES 65536

extern char **environ;

/* The assertions, a check each, in the order the program makes them. */
static const char *const assertion_id[] = {
    "other-namespace", "other-root", "held-table",   "renamed-root", "poll-quiet",  "poll-change",
    "poll-wakes",      "poll-other", "epoll-change", "epoll-nested", "long-fields", "escapes",
    "environ-whole",   "environ-at", "identity",     "inodes"};

static char table[65536];

/** Report one failed check, end the report there, and return 1. */
static int fail(const char *what)
{
    printf("MOUNTINFOMUSL FAIL (%s: errno %d)\n", what, errno);
    report_stop(what);
    return 1;
}

/** Read the open table `fd` from its start into `table`; return its length,
 * or -1. */
static int table_of(int fd)
{
    int len = 0, n;

    if (lseek(fd, 0, SEEK_SET) != 0) {
        return -1;
    }
    while ((n = (int)read(fd, table + len, sizeof(table) - 1 - (size_t)len)) > 0) {
        len += n;
    }
    table[len] = '\0';
    return n < 0 ? -1 : len;
}

/** Open the table `name` of the process `pid`. */
static int table_open(pid_t pid, const char *name)
{
    char path[64];

    snprintf(path, sizeof(path), "/proc/%d/%s", (int)pid, name);
    return open(path, O_RDONLY);
}

/** Whether the table `name` of `pid` has ` PLACE `; -1 when it does not
 * read. */
static int shows(pid_t pid, const char *name, const char *place)
{
    int fd = table_open(pid, name);
    int len = fd < 0 ? -1 : table_of(fd);
    char want[128];

    close(fd);
    snprintf(want, sizeof(want), " %s ", place);
    return len < 0 ? -1 : strstr(table, want) != NULL;
}

/** Mount a tmpfs at `path`. */
static int tmpfs(const char *path)
{
    return mount("tmpfs", path, "tmpfs", 0, "");
}

/* A child that has made its mounts and waits: its pid and the pipe whose
 * close lets it end. */
struct held {
    pid_t pid;
    int go;
};

/** Start a child that runs `work`, says whether it returned 0, and waits for
 * `held_end`. Returns 0 once the work is done. */
static int held_start(struct held *h, int (*work)(void))
{
    int done[2], go[2];
    char byte = 1;

    if (pipe(done) != 0 || pipe(go) != 0 || (h->pid = fork()) < 0) {
        return -1;
    }
    if (h->pid == 0) {
        close(go[1]);
        byte = (char)(work() != 0);
        if (write(done[1], &byte, 1) == 1 && read(go[0], &byte, 1) == 0) {
            _exit(0);
        }
        _exit(1);
    }
    close(done[1]);
    close(go[0]);
    h->go = go[1];
    if (read(done[0], &byte, 1) != 1) {
        byte = 1;
    }
    close(done[0]);
    return byte;
}

/** Let the child end and reap it; 0 when it ended well. */
static int held_end(struct held *h)
{
    int status;

    close(h->go);
    return waitpid(h->pid, &status, 0) == h->pid && status == 0 ? 0 : -1;
}

/** A child's work: a mount in a namespace of its own. */
static int own_namespace(void)
{
    return unshare(CLONE_NEWNS) != 0 || tmpfs(TOP "/ns") != 0;
}

/** A child's work: a root below which one mount is. */
static int own_root(void)
{
    return chroot(TOP "/r") != 0 || chdir("/") != 0;
}

/** Whose mounts a table shows. */
static int tables(void)
{
    struct held h;
    int fd, rc;

    if (held_start(&h, own_namespace) != 0 || shows(h.pid, "mountinfo", TOP "/ns") != 1 ||
        shows(h.pid, "mounts", TOP "/ns") != 1 || shows(getpid(), "mountinfo", TOP "/ns") != 0 ||
        (fd = table_open(h.pid, "mountinfo")) < 0 || held_end(&h) != 0) {
        return fail("other-namespace");
    }
    report_held();
    if (tmpfs(TOP "/r") != 0 || mkdir(TOP "/r/m", 0755) != 0 || tmpfs(TOP "/r/m") != 0 ||
        held_start(&h, own_root) != 0 || shows(h.pid, "mountinfo", "/m") != 1 ||
        shows(h.pid, "mountinfo", "/proc") != 0 || strstr(table, TOP) != NULL ||
        shows(h.pid, "mounts", "/m") != 1 || held_end(&h) != 0 ||
        umount2(TOP "/r", MNT_DETACH) != 0) {
        return fail("other-root");
    }
    report_held();
    rc = table_of(fd);
    if (rc <= 0 || strstr(table, " " TOP "/ns ") == NULL) {
        return fail("held-table");
    }
    close(fd);
    report_held();
    return 0;
}

/** A child's work: a root that is no mount's, below which one mount is. */
static int plain_root(void)
{
    return chroot(TOP "/p/r") != 0 || chdir("/") != 0;
}

/** The table of a process whose root is a directory of a file system, held open
 * over the rename of the directory above that root: it has the mount below the
 * root still, at the same place. */
static int renamed_root(void)
{
    struct held h;
    int fd;

    if (mkdir(TOP "/p", 0755) != 0 || mkdir(TOP "/p/r", 0755) != 0 ||
        mkdir(TOP "/p/r/m", 0755) != 0 || tmpfs(TOP "/p/r/m") != 0 ||
        held_start(&h, plain_root) != 0 || (fd = table_open(h.pid, "mountinfo")) < 0 ||
        table_of(fd) <= 0 || strstr(table, " /m ") == NULL || rename(TOP "/p", TOP "/q") != 0 ||
        table_of(fd) <= 0 || strstr(table, " /m ") == NULL || strstr(table, TOP) != NULL ||
        shows(getpid(), "mountinfo", TOP "/q/r/m") != 1 || close(fd) != 0 || held_end(&h) != 0 ||
        umount(TOP "/q/r/m") != 0) {
        return fail("renamed-root");
    }
    report_held();
    return 0;
}

/** What a poll of `fd` for `events` answers after at most `ms`. */
static int polled(int fd, int events, int ms)
{
    struct pollfd p;

    p.fd = fd;
    p.events = (short)events;
    p.revents = 0;
    return poll(&p, 1, ms) < 0 ? -1 : p.revents;
}

/** Whether a poll of the table tells of one change, and then of none. */
static int told_once(int fd)
{
    return polled(fd, POLLPRI, 0) == (POLLPRI | POLLERR) && polled(fd, POLLPRI, 0) == 0;
}

/* A table opened before the fork, whose poll a child waits in. */
static int watched = -1;

/** Whether the wait ended otherwise than with a change. */
static int wait_for_change(void)
{
    return polled(watched, POLLPRI, -1) != (POLLPRI | POLLERR);
}

/** A new descriptor has nothing to tell, and is always readable. */
static int check_poll_quiet(void)
{
    if ((watched = open("/proc/self/mountinfo", O_RDONLY)) < 0 ||
        polled(watched, POLLPRI, 0) != 0 || polled(watched, POLLIN | POLLPRI, 0) != POLLIN) {
        return fail("poll-quiet");
    }
    report_held();
    return 0;
}

/** A mount, a change of flags, a change of propagation each way and an
 * unmount are each told once. */
static int check_poll_change(void)
{
    if (tmpfs(TOP "/a") != 0 || !told_once(watched) ||
        mount(NULL, TOP "/a", NULL, MS_REMOUNT | MS_BIND | MS_NOEXEC, NULL) != 0 ||
        !told_once(watched) || mount(NULL, TOP "/a", NULL, MS_SHARED, NULL) != 0 ||
        !told_once(watched) || mount(NULL, TOP "/a", NULL, MS_PRIVATE, NULL) != 0 ||
        !told_once(watched) || umount(TOP "/a") != 0 || !told_once(watched)) {
        return fail("poll-change");
    }
    report_held();
    return 0;
}

/** Wait until child `pid` sleeps in poll: 0, or -1 after reaping it
 * when the child ends first or its wait channel cannot be read. */
static int await_poll(pid_t pid)
{
    int asleep;
    pid_t ended;

    for (;;) {
        asleep = asleep_in_poll(pid);
        if (asleep > 0) {
            return 0;
        }
        ended = waitpid(pid, NULL, WNOHANG);
        if (ended < 0 && errno == EINTR) {
            continue;
        }
        if (ended != 0) {
            return -1;
        }
        if (asleep < 0) {
            kill(pid, SIGKILL);
            while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
            }
            return -1;
        }
        sched_yield();
    }
}

/** A change wakes a process that waits in poll, which the kernel shows asleep
 * there before the mount, so that a change it saw before it slept cannot
 * pass for a wakeup. */
static int check_poll_wakes(void)
{
    pid_t pid;
    pid_t ended;
    int mounted, status;

    pid = fork();
    if (pid == 0) {
        _exit(wait_for_change());
    }
    if (pid < 0 || await_poll(pid) != 0) {
        return fail("poll-wakes");
    }
    mounted = tmpfs(TOP "/a") == 0;
    if (!mounted) {
        kill(pid, SIGKILL);
    }
    do {
        ended = waitpid(pid, &status, 0);
    } while (ended < 0 && errno == EINTR);
    if (!mounted || ended != pid || status != 0 || polled(watched, POLLPRI, 0) != 0) {
        return fail("poll-wakes");
    }
    report_held();
    return 0;
}

/** Another namespace's changes are not told. */
static int check_poll_other(void)
{
    struct held h;

    if (held_start(&h, own_namespace) != 0 || polled(watched, POLLPRI, 0) != 0 ||
        held_end(&h) != 0 || polled(watched, POLLPRI, 0) != 0) {
        return fail("poll-other");
    }
    report_held();
    return 0;
}

/** An epoll set tells a change once. `inner` is the set. */
static int check_epoll_change(int inner)
{
    struct epoll_event ev;

    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLPRI;
    if (inner < 0 || epoll_ctl(inner, EPOLL_CTL_ADD, watched, &ev) != 0 ||
        epoll_wait(inner, &ev, 1, 0) != 0 || umount(TOP "/a") != 0 ||
        epoll_wait(inner, &ev, 1, 0) != 1 || ev.events != (EPOLLPRI | EPOLLERR) ||
        epoll_wait(inner, &ev, 1, 0) != 0) {
        return fail("epoll-change");
    }
    report_held();
    return 0;
}

/** A change reaches a set `outer` that holds the set `inner`, as systemd's
 * loop holds libmount's. */
static int check_epoll_nested(int inner, int outer)
{
    struct epoll_event ev;

    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | EPOLLET;
    if (outer < 0 || epoll_ctl(inner, EPOLL_CTL_MOD, watched, &ev) != 0 ||
        epoll_wait(inner, &ev, 1, 0) != 1) {
        return fail("epoll-nested");
    }
    ev.events = EPOLLIN;
    if (epoll_ctl(outer, EPOLL_CTL_ADD, inner, &ev) != 0 || epoll_wait(outer, &ev, 1, 0) != 0 ||
        tmpfs(TOP "/a") != 0 || epoll_wait(outer, &ev, 1, -1) != 1 ||
        epoll_wait(inner, &ev, 1, 0) != 1 || !(ev.events & EPOLLIN) ||
        epoll_wait(inner, &ev, 1, 0) != 0 || epoll_wait(outer, &ev, 1, 0) != 0 ||
        umount(TOP "/a") != 0) {
        return fail("epoll-nested");
    }
    report_held();
    return 0;
}

/** The changes through epoll. */
static int epoll_notices(void)
{
    int inner = epoll_create1(0);
    int outer = epoll_create1(0);
    int rc = check_epoll_change(inner) || check_epoll_nested(inner, outer);

    close(outer);
    close(inner);
    close(watched);
    return rc;
}

/** The waits of poll for a change. */
static int notices(void)
{
    return check_poll_quiet() || check_poll_change() || check_poll_wakes() || check_poll_other();
}

/** A mount's long place, source and options, and the characters its fields
 * escape. */
static int fields(void)
{
    static char place[1024], source[1024], options[1024];
    size_t n = strlen(TOP);
    int i;

    strcpy(place, TOP);
    for (i = 0; i < 3; i++) {
        place[n] = '/';
        memset(place + n + 1, 'd', 200);
        n += 201;
        place[n] = '\0';
        if (mkdir(place, 0755) != 0) {
            return fail("long-fields");
        }
    }
    memset(source, 's', 900);
    for (i = 0; i < 60; i++) {
        strcat(options, "size=64k,");
    }
    strcat(options, "mode=750");
    if (mount(source, place, "tmpfs", 0, options) != 0 || shows(getpid(), "mountinfo", "/") != 1 ||
        strstr(table, place) == NULL || strstr(table, source) == NULL ||
        strstr(table, "mode=750") == NULL || umount(place) != 0) {
        return fail("long-fields");
    }
    report_held();
    if (mkdir(TOP "/a b\tc\nd\\e", 0755) != 0 ||
        mount("s p#", TOP "/a b\tc\nd\\e", "tmpfs", 0, "") != 0 ||
        shows(getpid(), "mountinfo", TOP "/a\\040b\\011c\\012d\\134e") != 1 ||
        strstr(table, " s\\040p\\043 ") == NULL ||
        shows(getpid(), "mounts", TOP "/a\\040b\\011c\\012d\\134e") != 1 ||
        umount(TOP "/a b\tc\nd\\e") != 0) {
        return fail("escapes");
    }
    report_held();
    return 0;
}

/** Read `len` bytes at `at` of `fd` into `out`; how many there were. */
static size_t read_at(int fd, char *out, size_t len, off_t at)
{
    size_t got = 0;
    ssize_t n;

    while (got < len && (n = pread(fd, out + got, len - got, at + (off_t)got)) > 0) {
        got += (size_t)n;
    }
    return got;
}

/** Check the directory `dir` of the process `pid`, "" for its own: each
 * entry's inode is the one lstat gives, and no two are the same, nor the
 * directory's. Returns the number of entries, or 0 for a failed check. */
static int own_inodes(pid_t pid, const char *dir)
{
    static ino_t seen[256];
    char path[64], name[384];
    struct dirent *e;
    struct stat st;
    int i, n = 1;
    DIR *d;

    snprintf(path, sizeof(path), "/proc/%d%s", (int)pid, dir);
    if (stat(path, &st) != 0 || !(d = opendir(path))) {
        return 0;
    }
    seen[0] = st.st_ino;
    while (n > 0 && (e = readdir(d)) != NULL) {
        snprintf(name, sizeof(name), "%s/%s", path, e->d_name);
        if (e->d_name[0] == '.') {
            continue;
        }
        if (n == 256 || lstat(name, &st) != 0 || st.st_ino != e->d_ino) {
            printf("inodes: %s\n", name);
            n = 0;
        }
        for (i = 0; i < n; i++) {
            if (seen[i] == st.st_ino) {
                printf("inodes: %s is entry %d\n", name, i);
                n = 0;
            }
        }
        if (n > 0) {
            seen[n++] = st.st_ino;
        }
    }
    closedir(d);
    return n;
}

/** The inodes under /proc/PID: each entry has its own, the directory of the
 * thread is not the process's, and an open file has its path's. */
static int inodes(pid_t pid)
{
    char task[32], path[64];
    struct stat a, b;
    int fd;

    snprintf(task, sizeof(task), "/task/%d", (int)pid);
    if (own_inodes(pid, "") < 20 || own_inodes(pid, "/fd") < 3 || own_inodes(pid, "/ns") < 6 ||
        own_inodes(pid, task) < 20) {
        return fail("inodes");
    }
    snprintf(path, sizeof(path), "/proc/%d", (int)pid);
    if (stat(path, &a) != 0) {
        return fail("inodes");
    }
    strcat(path, task);
    if (stat(path, &b) != 0 || a.st_ino == b.st_ino) {
        return fail("inodes");
    }
    fd = table_open(pid, "stat");
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    if (fd < 0 || fstat(fd, &a) != 0 || stat(path, &b) != 0 || a.st_ino != b.st_ino ||
        close(fd) != 0) {
        return fail("inodes");
    }
    report_held();
    return 0;
}

/** Kill the child `pid` and reap it, keeping errno; a `pid` below 1 names no
 * child, and kill would take it for a group or for every process. */
static void child_end(pid_t pid)
{
    int saved = errno;

    if (pid > 0) {
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
    }
    errno = saved;
}

/** A process's environment of VARS variables, read whole and in part, and
 * who the process is: its directory its user's and group's, user 1000's and
 * group 1001's as a native run maps them, and its files root's, since a
 * process that changed its user ids is not dumpable. */
static int process_files(const char *self)
{
    size_t size = (size_t)VARS * VAR_BYTES;
    char *text = malloc(size), *back = malloc(size + 1), *env[VARS + 1];
    char *argv[5], line[32], uid[24], gid[24];
    long user = probe_id(1000), group = probe_id(1001);
    int up[2], fd, i, parent;
    struct stat st;
    pid_t pid;
    char byte;

    if (!text || !back || pipe(up) != 0) {
        return fail("environ-whole");
    }
    for (i = 0; i < VARS; i++) {
        env[i] = text + (size_t)i * VAR_BYTES;
        memset(env[i], 'a' + i, VAR_BYTES);
        memcpy(env[i], "V0=", 3);
        env[i][1] = (char)('0' + i);
        env[i][VAR_BYTES - 1] = '\0';
    }
    env[VARS] = NULL;
    snprintf(uid, sizeof(uid), "%ld", user);
    snprintf(gid, sizeof(gid), "%ld", group);
    argv[0] = (char *)"mountinfomusl";
    argv[1] = (char *)"wait";
    argv[2] = uid;
    argv[3] = gid;
    argv[4] = NULL;
    pid = fork();
    if (pid < 0) {
        return fail("environ-whole");
    }
    if (pid == 0) {
        dup2(up[1], 1);
        close(up[0]);
        close(up[1]);
        execve(self, argv, env);
        _exit(1);
    }
    close(up[1]);
    if (read(up[0], &byte, 1) != 1 || (fd = table_open(pid, "environ")) < 0 ||
        read_at(fd, back, size + 1, 0) != size || memcmp(back, text, size) != 0) {
        child_end(pid);
        return fail("environ-whole");
    }
    report_held();
    if (read_at(fd, back, 5000, 200001) != 5000 || memcmp(back, text + 200001, 5000) != 0 ||
        read_at(fd, back, 16, (off_t)size) != 0) {
        child_end(pid);
        return fail("environ-at");
    }
    close(fd);
    report_held();
    fd = table_open(pid, "stat");
    snprintf(line, sizeof(line), "/proc/%d", (int)pid);
    if (fd < 0 || table_of(fd) <= 0 || sscanf(table, "%d (%*[^)]) %*c %d", &i, &parent) != 2 ||
        i != pid || parent != getpid() || fstat(fd, &st) != 0 || st.st_uid != 0 ||
        stat(line, &st) != 0 || (long)st.st_uid != user || (long)st.st_gid != group) {
        child_end(pid);
        return fail("identity");
    }
    close(fd);
    report_held();
    i = inodes(pid);
    child_end(pid);
    if (i != 0) {
        return 1;
    }
    free(text);
    free(back);
    return 0;
}

int main(int argc, char **argv)
{
    static const char *const names[] = {TOP "/ns", TOP "/r", TOP "/a"};
    unsigned i;
    int rc;

    if (argc == 4 && strcmp(argv[1], "wait") == 0) {
        if (setgid((gid_t)atol(argv[3])) != 0 || setuid((uid_t)atol(argv[2])) != 0 ||
            write(1, "r", 1) != 1) {
            return 1;
        }
        pause();
        return 0;
    }
    probe_args(argc, argv);
    setvbuf(stdout, NULL, _IONBF, 0);
    report_begin(report_case(environ, "guest.default.mountinfomusl"));
    for (i = 0; i < sizeof(assertion_id) / sizeof(assertion_id[0]); i++) {
        report_plan(assertion_id[i]);
    }
    if (unshare(CLONE_NEWNS) != 0 || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
        tmpfs("/tmp") != 0 || mkdir(TOP, 0755) != 0 || tmpfs(TOP) != 0) {
        rc = fail("a namespace of its own");
    } else {
        for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
            mkdir(names[i], 0755);
        }
        rc = tables() || renamed_root() || notices() || epoll_notices() || fields() ||
             process_files("/proc/self/exe");
        umount2(TOP, MNT_DETACH);
    }
    if (rc) {
        return 1;
    }
    printf("MOUNTINFOMUSL OK\n");
    report_end();
    return 0;
}
