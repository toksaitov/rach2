/**
 * synthmntmusl: check that each mount of devpts, proc and sysfs is one of its
 * own, with its options, and that other mounts go beneath it.
 *
 * The program works in a mount namespace of its own, made private, on a tmpfs
 * at /tmp/synthmnt, under a tmpfs of the namespace's own at /tmp, so that it
 * makes and removes nothing on the machine's file systems. The checks of devpts
 * follow what a container's runtime and Nix's sandbox do: a devpts of their own
 * with numbers from 0, a ptmx beside it, and the slave opened from the master.
 * Those of proc are of hidepid= and subset=, which systemd gives a service, and
 * those of sysfs of the attributes a service writes, which a read-only mount
 * refuses. The errors are those of Linux 6.12's fs/devpts/inode.c and
 * fs/proc/root.c.
 *
 * User 1000 and group 1001 are their NEWs when a native run gives
 * `ids=OLD:NEW,...` (tests/native/Readme.md).
 *
 * It must run as root. It prints `SYNTHMNTMUSL OK` and exits 0 on success,
 * and prints `SYNTHMNTMUSL FAIL (detail)` and exits 1 otherwise; the
 * namespace's end takes the mounts. It writes etude's report records
 * (probe_report.h) for the case ETUDE_CASE names.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include "../probe_args.h"
#include "../probe_report.h"

#define TOP "/tmp/synthmnt"
#define THP "kernel/mm/transparent_hugepage/enabled"

/* The type statfs gives a devpts, as linux/magic.h. */
#define DEVPTS_MAGIC 0x1cd1

#ifndef TIOCGPTPEER
#define TIOCGPTPEER 0x5441
#endif

extern char **environ;

/* The assertions, a check each, in the order the program makes them. */
static const char *const assertion_id[] = {
    "pts-own",       "pts-options", "pts-data",  "pts-peer",     "pts-beside",  "pts-busy",
    "proc-cover",    "proc-dotdot", "proc-hide", "proc-options", "proc-subset", "sysfs-own",
    "sysfs-written", "sysfs-cover", "devtmpfs",  "filesystems",  "user-mounts"};

/** Report one failed check, end the report there, and return 1. */
static int fail(const char *what)
{
    printf("SYNTHMNTMUSL FAIL (%s: errno %d)\n", what, errno);
    report_stop(what);
    return 1;
}

/** Whether the call's -1 came with `err`. */
static int refused(long rc, int err)
{
    return rc == -1 && errno == err;
}

/** Mount a file system of `type` with `options` at `path`, made if it is
 * not there. */
static int at(const char *type, const char *path, unsigned long flags, const char *options)
{
    return (mkdir(path, 0755) == 0 || errno == EEXIST) ? mount(type, path, type, flags, options)
                                                       : -1;
}

/** Whether the mountinfo line of the mount made last at `path` has `text`. */
static int shows(const char *path, const char *text)
{
    FILE *f = fopen("/proc/self/mountinfo", "r");
    char line[4096], place[1024];
    int found = 0;

    while (f && fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%*s %*s %*s %*s %1023s", place) == 1 && strcmp(place, path) == 0) {
            found = strstr(line, text) != NULL;
        }
    }
    if (f) {
        fclose(f);
    }
    return found;
}

/** Put the names in the directory `path` in `out`, each after a blank, in
 * the order it lists them. */
static const char *names(const char *path, char *out, size_t size)
{
    DIR *d = opendir(path);
    struct dirent *e;
    size_t n = 0;

    out[0] = '\0';
    while (d && (e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0 && n + 300 < size) {
            n += (size_t)snprintf(out + n, size - n, " %s", e->d_name);
        }
    }
    if (d) {
        closedir(d);
    }
    return out;
}

/** Whether `path` can be listed and contains only dot and dot-dot. */
static int empty_dir(const char *path)
{
    DIR *d = opendir(path);
    struct dirent *e;
    int empty;

    if (!d) {
        return 0;
    }
    do {
        errno = 0;
        e = readdir(d);
    } while (e && (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0));
    empty = e == NULL && errno == 0;
    return closedir(d) == 0 && empty;
}

/** Whether the text of the file `path` begins with `text`. */
static int reads(const char *path, const char *text)
{
    char got[256];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? -1 : read(fd, got, sizeof(got) - 1);

    if (fd >= 0) {
        close(fd);
    }
    got[n > 0 ? n : 0] = '\0';
    return n >= 0 && strncmp(got, text, strlen(text)) == 0;
}

/** Write `text` to the file `path`: 0, or -1 with errno. */
static int say(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? -1 : write(fd, text, strlen(text));
    int err = errno;

    if (fd >= 0) {
        close(fd);
    }
    errno = err;
    return n == (ssize_t)strlen(text) ? 0 : -1;
}

/** The number of the slave of the master `fd`, or -1. */
static int number(int fd)
{
    int n;

    return ioctl(fd, TIOCGPTN, &n) == 0 ? n : -1;
}

/** Let the slave of the master `fd` be opened. */
static int unlock(int fd)
{
    int no = 0;

    return ioctl(fd, TIOCSPTLCK, &no);
}

/** Whether the slaves and the ptmx of TOP/a and TOP/b have the modes, the
 * group and the numbers the options of the two mounts give. */
static int nodes_right(void)
{
    struct stat a, b, n;

    if (stat(TOP "/a/0", &a) != 0 || stat(TOP "/b/0", &b) != 0 || stat("/dev/pts", &n) != 0 ||
        a.st_rdev != makedev(136, 0) || b.st_rdev != a.st_rdev || a.st_dev == b.st_dev ||
        a.st_dev == n.st_dev || (a.st_mode & 07777) != 0620 || a.st_gid != 5 ||
        (b.st_mode & 07777) != 0600 || b.st_gid != 0) {
        return 0;
    }
    return stat(TOP "/a/ptmx", &a) == 0 && stat(TOP "/b/ptmx", &b) == 0 &&
           a.st_rdev == makedev(5, 2) && (a.st_mode & 07777) == 0666 && (b.st_mode & 07777) == 0;
}

/** Whether mountinfo shows the options of TOP/a and TOP/b, a bad one is
 * refused, and a remount of TOP/b changes its own. */
static int options_right(void)
{
    return shows(TOP "/a", " - devpts devpts rw,gid=5,mode=620,ptmxmode=666\n") &&
           shows(TOP "/b", " - devpts devpts rw,mode=600,ptmxmode=000\n") &&
           refused(at("devpts", TOP "/c", 0, "nosuch=1"), EINVAL) &&
           refused(at("devpts", TOP "/c", 0, "mode=9"), EINVAL) &&
           mount(NULL, TOP "/b", NULL, MS_REMOUNT, "max=1,ptmxmode=600") == 0 &&
           refused(open(TOP "/b/ptmx", O_RDWR | O_NOCTTY), ENOSPC) &&
           shows(TOP "/b", ",ptmxmode=600,max=1\n");
}

/** Check that two mounts of devpts number their terminals apart, and what
 * their options give. */
static int instances(void)
{
    char got[1024], was[1024], now[1024];
    int m[3];

    names("/dev/pts", was, sizeof(was));
    if (at("devpts", TOP "/a", MS_NOSUID | MS_NOEXEC,
           "newinstance,ptmxmode=0666,mode=0620,gid=5") != 0 ||
        at("devpts", TOP "/b", 0, NULL) != 0 ||
        strcmp(names(TOP "/a", got, sizeof(got)), " ptmx") != 0) {
        return fail("two mounts of devpts");
    }
    m[0] = open(TOP "/a/ptmx", O_RDWR | O_NOCTTY);
    m[1] = open(TOP "/a/ptmx", O_RDWR | O_NOCTTY);
    m[2] = open(TOP "/b/ptmx", O_RDWR | O_NOCTTY);
    if (number(m[0]) != 0 || number(m[1]) != 1 || number(m[2]) != 0 ||
        strcmp(names(TOP "/a", got, sizeof(got)), " ptmx 0 1") != 0 ||
        strcmp(names(TOP "/b", got, sizeof(got)), " ptmx 0") != 0 ||
        strcmp(names("/dev/pts", now, sizeof(now)), was) != 0 || access(TOP "/b/1", F_OK) == 0 ||
        access(TOP "/a/1048576", F_OK) == 0) {
        return fail("terminals of two mounts");
    }
    report_held();
    if (!nodes_right()) {
        return fail("modes and numbers");
    }
    if (!options_right()) {
        return fail("options of devpts");
    }
    close(m[0]);
    close(m[1]);
    close(m[2]);
    if (strcmp(names(TOP "/a", got, sizeof(got)), " ptmx") != 0) {
        return fail("terminals closed");
    }
    report_held();
    return 0;
}

/** Whether a line written to the slave `s` comes out of the master `m`. */
static int carries(int m, int s)
{
    char got[16];

    return write(s, "hello\n", 6) == 6 && read(m, got, sizeof(got)) == 7 &&
           memcmp(got, "hello\r\n", 7) == 0;
}

/** Check a terminal of a mounted devpts, and its slave opened by the master
 * alone. */
static int terminals(void)
{
    char link[64], name[64];
    int m = open(TOP "/a/ptmx", O_RDWR | O_NOCTTY);
    int s = open(TOP "/a/0", O_RDWR | O_NOCTTY), peer;
    struct stat by_fd, by_name;
    struct statfs fs, slave_fs;
    ssize_t n;

    if (m < 0 || !refused(s, EIO) || unlock(m) != 0 ||
        (s = open(TOP "/a/0", O_RDWR | O_NOCTTY)) < 0 || !carries(m, s) || !isatty(s) ||
        fstat(s, &by_fd) != 0 || stat(TOP "/a/0", &by_name) != 0 ||
        by_fd.st_dev != by_name.st_dev || by_fd.st_ino != by_name.st_ino ||
        statfs(TOP "/a", &fs) != 0 || fs.f_type != DEVPTS_MAGIC || fstatfs(s, &slave_fs) != 0 ||
        slave_fs.f_type != DEVPTS_MAGIC) {
        return fail("a terminal of a devpts");
    }
    snprintf(link, sizeof(link), "/proc/self/fd/%d", s);
    n = readlink(link, name, sizeof(name) - 1);
    name[n > 0 ? n : 0] = '\0';
    if (n < 2 || strcmp(name + n - 2, "/0") != 0) {
        return fail("the name of a terminal");
    }
    report_held();
    peer = ioctl(m, TIOCGPTPEER, O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (peer < 0 || fcntl(peer, F_GETFD) != FD_CLOEXEC || !carries(m, peer)) {
        return fail("the slave by its master");
    }
    close(peer);
    close(s);
    close(m);
    report_held();
    return 0;
}

/** Check that a ptmx opens a terminal of the devpts beside it, and that an
 * open terminal keeps its mount. */
static int beside(void)
{
    int m, d, held;

    if (at("tmpfs", TOP "/dev", 0, NULL) != 0 ||
        mknod(TOP "/dev/ptmx", S_IFCHR | 0666, makedev(5, 2)) != 0 ||
        at("devpts", TOP "/dev/pts", 0, "mode=0620") != 0 ||
        (held = open(TOP "/dev/ptmx", O_RDWR | O_NOCTTY)) < 0 || number(held) != 0 ||
        access(TOP "/dev/pts/0", F_OK) != 0) {
        return fail("a ptmx beside a devpts");
    }
    if (mount("devpts", "/dev/pts", "devpts", 0, "gid=5,mode=620,ptmxmode=666") != 0 ||
        (m = open("/dev/ptmx", O_RDWR | O_NOCTTY)) < 0 || number(m) != 0 ||
        access("/dev/pts/0", F_OK) != 0) {
        return fail("/dev/ptmx beside a devpts");
    }
    close(m);
    if (umount("/dev/pts") != 0) {
        return fail("/dev/pts as it was");
    }
    close(held);
    report_held();
    m = open(TOP "/a/ptmx", O_RDWR | O_NOCTTY);
    d = m < 0 || unlock(m) != 0 ? -1 : open(TOP "/a/0", O_RDWR | O_NOCTTY);
    if (d < 0 || !refused(umount(TOP "/a"), EBUSY) || umount2(TOP "/a", MNT_DETACH) != 0 ||
        !carries(m, d)) {
        return fail("a terminal past its mount");
    }
    close(d);
    close(m);
    if (umount(TOP "/b") != 0) {
        return fail("an unmount");
    }
    report_held();
    return 0;
}

/** Check mounts beneath a proc, as a container hides and protects parts. */
static int covered(void)
{
    char got[64];
    int d, fd;
    ssize_t n;

    if (at("proc", TOP "/proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) != 0 ||
        mount("/dev/null", TOP "/proc/interrupts", NULL, MS_BIND, NULL) != 0 ||
        mount("tmpfs", TOP "/proc/acpi", "tmpfs", MS_RDONLY, "size=0k") != 0 ||
        mount(TOP "/proc/sys", TOP "/proc/sys", NULL, MS_BIND, NULL) != 0 ||
        mount(NULL, TOP "/proc/sys", NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL) != 0) {
        return fail("mounts beneath a proc");
    }
    fd = open(TOP "/proc/interrupts", O_RDONLY);
    if (fd < 0 || read(fd, got, sizeof(got)) != 0 || reads("/proc/interrupts", "") == 0 ||
        !empty_dir(TOP "/proc/acpi") ||
        !refused(say(TOP "/proc/sys/kernel/hostname", "x"), EROFS) ||
        !reads(TOP "/proc/version", "")) {
        return fail("what they hide");
    }
    close(fd);
    report_held();
    d = open(TOP "/proc/acpi", O_RDONLY | O_DIRECTORY);
    fd = d < 0 ? -1 : openat(d, "../uptime", O_RDONLY);
    n = fd < 0 ? -1 : read(fd, got, sizeof(got));
    if (n <= 0 || !reads(TOP "/proc/sys/../self/comm", "synthmntmusl") ||
        umount2(TOP "/proc", MNT_DETACH) != 0) {
        return fail("the way out of them");
    }
    close(fd);
    close(d);
    report_held();
    return 0;
}

/* The group whose members a mount's gid= lets see every process: 1001, or
 * what a native run maps it to, as it maps user 1000. */
static gid_t seer;

/* The files of the first process a mount with hidepid= lets user 1000
 * reach. */
struct seen {
    int stat;   /* the errno of a stat of /proc/1, 0 for none */
    int open;   /* that of an open of /proc/1/status */
    int listed; /* whether the directory lists 1 */
};

/** In a child: become user 1000, with the group `group` when it is not 0,
 * and see whether TOP/proc answers as `want` says and serves the child its
 * own files. */
static int look(const struct seen *want, gid_t group)
{
    char *list = malloc(65536), mine[32];
    struct stat st;
    int fd, bad = 0;

    if (!list || setgroups(group ? 1 : 0, &group) != 0 || setgid((gid_t)probe_id(1000)) != 0 ||
        setuid((uid_t)probe_id(1000)) != 0) {
        return 1;
    }
    bad |= (stat(TOP "/proc/1", &st) == 0 ? 0 : errno) != want->stat ? 2 : 0;
    fd = open(TOP "/proc/1/status", O_RDONLY);
    bad |= (fd >= 0 ? 0 : errno) != want->open ? 4 : 0;
    names(TOP "/proc", list, 65536);
    strcat(list, " ");
    bad |= (strstr(list, " 1 ") != NULL) != want->listed ? 8 : 0;
    snprintf(mine, sizeof(mine), " %d ", (int)getpid());
    bad |= !strstr(list, mine) || !reads(TOP "/proc/self/status", "Name:") ? 16 : 0;
    return bad;
}

/** Run `look` in a child: what it returns. */
static int look_in_child(const struct seen *want, gid_t group)
{
    int status;
    pid_t pid = fork();

    if (pid == 0) {
        _exit(look(want, group));
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) {
        return -1;
    }
    errno = WEXITSTATUS(status);
    return WEXITSTATUS(status);
}

/** Check what hidepid= hides from a user of the first process, and the
 * other options of proc. */
static int hidden(void)
{
    static const struct seen all = {0, 0, 1}, outside = {0, EPERM, 1}, none = {ENOENT, ENOENT, 0};
    char options[48], gid[24], line[48], kept[48];

    snprintf(options, sizeof(options), "hidepid=invisible,gid=%ld", (long)seer);
    snprintf(gid, sizeof(gid), "gid=%ld", (long)seer);
    snprintf(line, sizeof(line), " - proc proc rw,gid=%ld\n", (long)seer);
    snprintf(kept, sizeof(kept), ",gid=%ld,hidepid=invisible\n", (long)seer);
    if (at("proc", TOP "/proc", 0, options) != 0 || look_in_child(&none, 0) != 0 ||
        look_in_child(&all, seer) != 0 || !reads(TOP "/proc/1/status", "Name:") ||
        mount(NULL, TOP "/proc", NULL, MS_REMOUNT, "hidepid=1") != 0 ||
        look_in_child(&outside, 0) != 0 || look_in_child(&all, seer) != 0 ||
        mount(NULL, TOP "/proc", NULL, MS_REMOUNT, "hidepid=ptraceable") != 0 ||
        look_in_child(&none, seer) != 0 ||
        mount(NULL, TOP "/proc", NULL, MS_REMOUNT, "hidepid=0") != 0 ||
        look_in_child(&all, 0) != 0) {
        return fail("hidden processes");
    }
    report_held();
    if (!shows(TOP "/proc", line) || shows("/proc", gid) ||
        mount(NULL, TOP "/proc", NULL, MS_REMOUNT, "hidepid=2") != 0 || !shows(TOP "/proc", kept) ||
        umount(TOP "/proc") != 0 || !refused(at("proc", TOP "/proc", 0, "hidepid=3"), EINVAL) ||
        !refused(at("proc", TOP "/proc", 0, "subset=net"), EINVAL) ||
        !refused(at("proc", TOP "/proc", 0, "nosuch"), EINVAL)) {
        return fail("options of proc");
    }
    report_held();
    return 0;
}

/** Check a proc that shows the processes alone. */
static int processes(void)
{
    char got[65536];

    if (at("proc", TOP "/proc", 0, "subset=pid") != 0 ||
        !refused(access(TOP "/proc/version", F_OK), ENOENT) ||
        !refused(access(TOP "/proc/sys/kernel", F_OK), ENOENT) ||
        !reads(TOP "/proc/self/comm", "synthmntmusl") ||
        strncmp(names(TOP "/proc", got, sizeof(got)), " self thread-self ", 18) != 0 ||
        !shows(TOP "/proc", " - proc proc rw,subset=pid\n") || umount(TOP "/proc") != 0) {
        return fail("a proc of processes alone");
    }
    report_held();
    return 0;
}

/** Put in `out` the word in brackets in the attribute THP of /sys, the
 * choice in force, which the checks write back so that nothing changes. */
static void chosen(char *out, size_t size)
{
    FILE *f = fopen("/sys/" THP, "r");
    char line[128];
    const char *from = f && fgets(line, sizeof(line), f) ? strchr(line, '[') : NULL;

    snprintf(out, size, "%.*s", from ? (int)strcspn(from + 1, "]") : 0, from ? from + 1 : "");
    if (f) {
        fclose(f);
    }
}

/** Check a sysfs of its own, what is written to it, and mounts beneath. */
static int systems(void)
{
    struct statvfs st;
    char mode[32];

    chosen(mode, sizeof(mode));

    if (at("sysfs", TOP "/sys", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) != 0 ||
        access(TOP "/sys/class/net/lo/address", R_OK) != 0 || access("/sys", W_OK) != 0 ||
        statvfs("/sys", &st) != 0 || (st.f_flag & ST_RDONLY) ||
        !refused(at("sysfs", TOP "/c", 0, "nosuch"), EINVAL)) {
        return fail("a sysfs of its own");
    }
    report_held();
    if (say(TOP "/sys/" THP, mode) != 0 || say("/sys/" THP, mode) != 0 ||
        mount(NULL, TOP "/sys", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL) != 0 ||
        !refused(say(TOP "/sys/" THP, mode), EROFS) ||
        !refused(access(TOP "/sys/" THP, W_OK), EROFS) ||
        !refused(chmod(TOP "/sys/" THP, 0600), EROFS) || say("/sys/" THP, mode) != 0) {
        return fail("attributes written");
    }
    report_held();
    return 0;
}

/** Check a mount beneath the sysfs at TOP/sys, and a devtmpfs. */
static int devices(void)
{
    int d;

    if (mount("tmpfs", TOP "/sys/kernel", "tmpfs", 0, NULL) != 0 || !empty_dir(TOP "/sys/kernel") ||
        (d = open(TOP "/sys/kernel", O_RDONLY | O_DIRECTORY)) < 0 ||
        faccessat(d, "../class/net", F_OK, 0) != 0 || access("/sys/" THP, F_OK) != 0 ||
        close(d) != 0 || umount(TOP "/sys/kernel") != 0 || umount(TOP "/sys") != 0) {
        return fail("a mount beneath a sysfs");
    }
    report_held();
    if (at("devtmpfs", TOP "/devfs", MS_NOSUID, "size=10%,nr_inodes=1k,mode=755") != 0 ||
        say(TOP "/devfs/null", "x") != 0 || umount(TOP "/devfs") != 0 ||
        !refused(at("devtmpfs", TOP "/devfs", 0, "nosuch=1"), EINVAL)) {
        return fail("a devtmpfs");
    }
    report_held();
    return 0;
}

/** Whether /proc/filesystems has the line `line`. */
static int listed(const char *line)
{
    FILE *f = fopen("/proc/filesystems", "r");
    char got[128];
    int found = 0;

    while (f && fgets(got, sizeof(got), f)) {
        found |= strcmp(got, line) == 0;
    }
    if (f) {
        fclose(f);
    }
    return found;
}

/** In a child: what root of a user namespace may mount, first with the
 * system's processes and network and then with its own. */
static int as_root_of_a_namespace(void)
{
    char map[32];
    int status, m;
    pid_t pid;

    snprintf(map, sizeof(map), "0 %d 1", (int)getuid());
    if (unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0 || say("/proc/self/uid_map", map) != 0) {
        return 2;
    }
    if (!refused(at("proc", TOP "/proc", 0, NULL), EPERM) ||
        !refused(at("sysfs", TOP "/sys", 0, NULL), EPERM) ||
        !refused(at("devtmpfs", TOP "/devfs", 0, NULL), EPERM)) {
        return 3;
    }
    if (!refused(at("devpts", TOP "/c", 0, "gid=5"), EINVAL) ||
        at("devpts", TOP "/c", 0, "newinstance,mode=0620,ptmxmode=0666") != 0 ||
        (m = open(TOP "/c/ptmx", O_RDWR | O_NOCTTY)) < 0 || number(m) != 0) {
        return 4;
    }
    if (unshare(CLONE_NEWPID | CLONE_NEWNET) != 0 || (pid = fork()) < 0) {
        return 5;
    }
    if (pid == 0) {
        _exit(at("proc", TOP "/proc", 0, NULL) != 0 || at("sysfs", TOP "/sys", 0, NULL) != 0 ||
              !reads(TOP "/proc/1/comm", "synthmntmusl"));
    }
    return waitpid(pid, &status, 0) == pid && status == 0 ? 0 : 6;
}

/** Check the types /proc/filesystems names and a user namespace's mounts. */
static int namespaces(void)
{
    int status;
    pid_t pid;

    if (!listed("nodev\tsysfs\n") || !listed("nodev\tdevpts\n") || !listed("nodev\tproc\n") ||
        !listed("nodev\tdevtmpfs\n")) {
        return fail("/proc/filesystems");
    }
    report_held();
    pid = fork();
    if (pid == 0) {
        _exit(as_root_of_a_namespace());
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid || status != 0) {
        errno = WEXITSTATUS(status);
        return fail("mounts of a user namespace");
    }
    report_held();
    return 0;
}

int main(int argc, char **argv)
{
    unsigned i;
    int rc;

    probe_args(argc, argv);
    seer = (gid_t)probe_id(1001);
    setvbuf(stdout, NULL, _IONBF, 0);
    report_begin(report_case(environ, "guest.default.synthmntmusl"));
    for (i = 0; i < sizeof(assertion_id) / sizeof(assertion_id[0]); i++) {
        report_plan(assertion_id[i]);
    }
    if (unshare(CLONE_NEWNS) != 0 || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
        at("tmpfs", "/tmp", 0, NULL) != 0 || at("tmpfs", TOP, 0, NULL) != 0) {
        rc = fail("a namespace of its own");
    } else {
        rc = instances() || terminals() || beside() || covered() || hidden() || processes() ||
             systems() || devices() || namespaces();
        umount2(TOP, MNT_DETACH);
    }
    if (rc) {
        return 1;
    }
    printf("SYNTHMNTMUSL OK\n");
    report_end();
    return 0;
}
