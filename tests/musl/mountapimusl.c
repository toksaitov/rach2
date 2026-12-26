/**
 * mountapimusl: check the system calls that make a mount in steps: fsopen,
 * fsconfig, fsmount, fspick, open_tree, move_mount and mount_setattr.
 *
 * The program works in a mount namespace of its own, made private, on a tmpfs
 * at /tmp/mountapi, under a tmpfs of the namespace's own at /tmp, so that it
 * makes and removes nothing on the machine's file systems. The first checks
 * take the steps systemd takes for a service's credentials: a tmpfs is made and
 * written through its descriptor before it has a place, made read-only, and
 * moved into place. The others copy and move trees, change mounts, and ask for
 * what must be refused, with the errors of Linux 6.12's fs/fsopen.c and
 * fs/namespace.c.
 *
 * User 1000 is the NEW of 1000 when a native run gives `ids=OLD:NEW,...`
 * (tests/native/Readme.md).
 *
 * It must run as root. It prints `MOUNTAPIMUSL OK` and exits 0 on success,
 * and prints `MOUNTAPIMUSL FAIL (detail)` and exits 1 otherwise; the
 * namespace's end takes the mounts. It writes etude's report records
 * (probe_report.h) for the case ETUDE_CASE names.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../probe_args.h"
#include "../probe_report.h"

#define TOP "/tmp/mountapi"

/* The calls, which have one number in every ABI. */
#define NR_OPEN_TREE     428
#define NR_MOVE_MOUNT    429
#define NR_FSOPEN        430
#define NR_FSCONFIG      431
#define NR_FSMOUNT       432
#define NR_FSPICK        433
#define NR_MOUNT_SETATTR 442

#define SET_FLAG    0
#define SET_STRING  1
#define SET_FD      5
#define CREATE      6
#define RECONFIGURE 7

#define CLONE_TREE         1u
#define RECURSIVE          0x8000u
#define F_EMPTY            0x04u
#define T_EMPTY            0x40u
#define ATTR_RDONLY        0x1u
#define ATTR_NOSUID        0x2u
#define ATTR_NODEV         0x4u
#define ATTR_NOEXEC        0x8u
#define ATTR_NOATIME       0x10u
#define ATTR_ATIME         0x70u
#define ATTR_IDMAP         0x100000u
#define ATTR_NOSYMFOLLOW   0x200000u
#define MS_NOSYMFOLLOW_BIT 256
#define STATFS_NOSYMFOLLOW 0x2000

extern char **environ;

/* struct mount_attr, which musl's headers may not have. */
struct attr {
    uint64_t set, clear, propagation, userns;
};

/* The assertions, a check each, in the order the program makes them. */
static const char *const assertion_id[] = {
    "context",         "options",      "create",       "write-unplaced", "read-only",
    "move-into-place", "open-tree",    "clone",        "recursive",      "move-placed",
    "setattr",         "setattr-tree", "setattr-busy", "pick",           "proc-unplaced",
    "cwd-unplaced",    "proc",         "symlinks",     "mount-root",     "user-namespace",
    "unprivileged",    "refused"};

/** Report one failed check, end the report there, and return 1. */
static int fail(const char *what)
{
    printf("MOUNTAPIMUSL FAIL (%s: errno %d)\n", what, errno);
    report_stop(what);
    return 1;
}

/** Whether the call's -1 came with `err`. */
static int refused(long rc, int err)
{
    return rc == -1 && errno == err;
}

/** fsopen(2). */
static int fs_open(const char *type, unsigned flags)
{
    return (int)syscall(NR_FSOPEN, type, flags);
}

/** fsconfig(2). */
static int fs_config(int fd, unsigned cmd, const char *key, const char *value, int aux)
{
    return (int)syscall(NR_FSCONFIG, fd, cmd, key, value, aux);
}

/** fsmount(2). */
static int fs_mount(int fd, unsigned flags, unsigned attr)
{
    return (int)syscall(NR_FSMOUNT, fd, flags, attr);
}

/** open_tree(2). */
static int open_tree_at(int dir, const char *path, unsigned flags)
{
    return (int)syscall(NR_OPEN_TREE, dir, path, flags);
}

/** move_mount(2). */
static int move_mount_to(int from, const char *path, int to, const char *place, unsigned flags)
{
    return (int)syscall(NR_MOVE_MOUNT, from, path, to, place, flags);
}

/** mount_setattr(2). */
static int set_attr(int dir, const char *path, unsigned flags, struct attr *a)
{
    return (int)syscall(NR_MOUNT_SETATTR, dir, path, flags, a, sizeof(*a));
}

/** The change of attributes that sets `set` and clears `clear`. */
static struct attr attr_of(unsigned set, unsigned clear)
{
    struct attr a = {0, 0, 0, 0};

    a.set = set;
    a.clear = clear;
    return a;
}

/** Copy the mountinfo line of the mount made last at `path` into `out`, and
 * return whether there is one. */
static int line_of(const char *path, char *out, size_t size)
{
    FILE *f = fopen("/proc/self/mountinfo", "r");
    char line[8192], at[4096];
    int found = 0;

    if (!f) {
        return 0;
    }
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%*s %*s %*s %*s %4095s", at) == 1 && strcmp(at, path) == 0) {
            snprintf(out, size, "%s", line);
            found = 1;
        }
    }
    fclose(f);
    return found;
}

/** Whether the mountinfo line of the mount at `path` has `text`. */
static int shows(const char *path, const char *text)
{
    char line[8192];

    return line_of(path, line, sizeof(line)) && strstr(line, text) != NULL;
}

/** The mounts the caller sees. */
static int mounts_seen(void)
{
    FILE *f = fopen("/proc/self/mountinfo", "r");
    int c, n = 0;

    while (f && (c = fgetc(f)) != EOF) {
        n += c == '\n';
    }
    if (f) {
        fclose(f);
    }
    return n;
}

/** Make the file `name` of the directory `dir` with the text `text`. */
static int put(int dir, const char *name, const char *text)
{
    int fd = openat(dir, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    ssize_t n = fd < 0 ? -1 : write(fd, text, strlen(text));

    if (fd >= 0) {
        close(fd);
    }
    return n == (ssize_t)strlen(text) ? 0 : -1;
}

/** Whether the file `name` of the directory `dir` has the text `text`. */
static int has(int dir, const char *name, const char *text)
{
    char got[64];
    int fd = openat(dir, name, O_RDONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? -1 : read(fd, got, sizeof(got) - 1);

    if (fd >= 0) {
        close(fd);
    }
    if (n < 0) {
        return 0;
    }
    got[n] = '\0';
    return strcmp(got, text) == 0;
}

/** A new tmpfs at the directory `path`, which is made. */
static int tmpfs_at(const char *path)
{
    return (mkdir(path, 0755) == 0 || errno == EEXIST) ? mount("none", path, "tmpfs", 0, NULL) : -1;
}

/** Check the options of the tmpfs context `fs`: the probe systemd makes, an
 * unknown one and its message, and those a credentials store gives. */
static int option_checks(int fs)
{
    char text[128];
    ssize_t n;

    if (!refused(fs_config(fs, SET_FD, "adefinitelynotexistingmountoption", NULL, 0), EINVAL)) {
        return fail("an option that cannot be");
    }
    if (read(fs, text, sizeof(text)) <= 0 || !refused(read(fs, text, sizeof(text)), ENODATA)) {
        return fail("its message");
    }
    if (!refused(fs_config(fs, SET_STRING, "nosuch", "1", 0), EINVAL) ||
        !refused(read(fs, text, 4), EMSGSIZE)) {
        return fail("a message in a short buffer");
    }
    n = read(fs, text, sizeof(text) - 1);
    text[n > 0 ? n : 0] = '\0';
    if (strncmp(text, "e tmpfs: ", 9) != 0 || !strstr(text, "'nosuch'\n")) {
        return fail("the text of a message");
    }
    if (!refused(fs_config(fs, SET_STRING, "size", "much", 0), EINVAL) ||
        !refused(fs_config(fs, SET_FLAG, "size", NULL, 0), EINVAL) ||
        !refused(fs_config(fs, SET_STRING, "mode", "0700,uid=1", 0), EINVAL) ||
        !refused(fs_config(fs, SET_FLAG, "noswap", "x", 0), EINVAL) ||
        !refused(fs_config(fs, SET_STRING, NULL, "x", 0), EINVAL) ||
        !refused(fs_config(fs, 77, NULL, NULL, 0), EOPNOTSUPP)) {
        return fail("bad options");
    }
    if (fs_config(fs, SET_STRING, "mode", "0700", 0) != 0 ||
        fs_config(fs, SET_STRING, "size", "1M", 0) != 0 ||
        fs_config(fs, SET_STRING, "nr_inodes", "64", 0) != 0 ||
        fs_config(fs, SET_FLAG, "noswap", NULL, 0) != 0 ||
        fs_config(fs, SET_STRING, "source", "credentials", 0) != 0 ||
        !refused(fs_config(fs, SET_STRING, "source", "again", 0), EINVAL)) {
        return fail("a store's options");
    }
    report_held();
    return 0;
}

/** Check the tmpfs of the mount `mnt`, whose context is `fs`, before it has
 * a place, then make it read-only and move it to TOP/unit. */
static int placing(int fs, int mnt)
{
    int seen = mounts_seen();
    struct statfs st;
    struct stat sb;
    int fd;

    if (put(mnt, "secret", "sesame") != 0 || mkdirat(mnt, "more", 0700) != 0 ||
        put(mnt, "more/key", "two") != 0 || !has(mnt, "secret", "sesame") || fstat(mnt, &sb) != 0 ||
        (sb.st_mode & 07777) != 0700 || fstatfs(mnt, &st) != 0 ||
        !(st.f_flags & STATFS_NOSYMFOLLOW)) {
        return fail("writes before a place");
    }
    report_held();
    if (fs_config(fs, SET_FLAG, "ro", NULL, 0) != 0 ||
        fs_config(fs, RECONFIGURE, NULL, NULL, 0) != 0 ||
        !refused(openat(mnt, "late", O_WRONLY | O_CREAT, 0600), EROFS) ||
        !refused(fs_mount(fs, 0, 0), EBUSY)) {
        return fail("made read-only");
    }
    report_held();
    if (mkdir(TOP "/unit", 0755) != 0 || mounts_seen() != seen ||
        !refused(move_mount_to(mnt, "", AT_FDCWD, TOP "/unit", 0), ENOENT) ||
        move_mount_to(mnt, "", AT_FDCWD, TOP "/unit", F_EMPTY) != 0) {
        return fail("the move");
    }
    close(fs);
    fd = mounts_seen() == seen + 1 ? open(TOP "/unit", O_RDONLY | O_DIRECTORY) : -1;
    if (fd < 0 || !has(fd, "secret", "sesame") || !has(AT_FDCWD, TOP "/unit/more/key", "two") ||
        !shows(TOP "/unit", " rw,nosuid,nodev,noexec,relatime,nosymfollow ") ||
        !shows(TOP "/unit", " - tmpfs credentials ro,size=1024k,nr_inodes=64,mode=700,noswap")) {
        return fail("the mount in its place");
    }
    close(fd);
    close(mnt);
    if (!has(AT_FDCWD, TOP "/unit/secret", "sesame") || umount(TOP "/unit") != 0) {
        return fail("the mount once its descriptor closed");
    }
    report_held();
    return 0;
}

/** Make a file system in steps, as systemd makes a credentials store. */
static int contexts(void)
{
    int fs, mnt, flags;

    if (!refused(fs_open("nosuchfs", 0), ENODEV) || !refused(fs_open("tmpfs", 2), EINVAL) ||
        !refused(fs_open(NULL, 0), EFAULT) || (fs = fs_open("tmpfs", 1)) < 0 ||
        fcntl(fs, F_GETFD) != FD_CLOEXEC) {
        return fail("a context");
    }
    report_held();
    if (option_checks(fs)) {
        return 1;
    }
    if (!refused(fs_mount(fs, 0, 0), EINVAL) ||
        !refused(fs_config(fs, RECONFIGURE, NULL, NULL, 0), EBUSY) ||
        fs_config(fs, CREATE, NULL, NULL, 0) != 0 ||
        !refused(fs_config(fs, CREATE, NULL, NULL, 0), EBUSY) ||
        !refused(fs_config(fs, SET_FLAG, "ro", NULL, 0), EBUSY) ||
        !refused(fs_mount(fs, 0, ATTR_IDMAP), EINVAL) || !refused(fs_mount(fs, 2, 0), EINVAL)) {
        return fail("the order of the steps");
    }
    mnt = fs_mount(fs, 1, ATTR_NOSUID | ATTR_NODEV | ATTR_NOEXEC | ATTR_NOSYMFOLLOW);
    if (mnt < 0 || (flags = fcntl(mnt, F_GETFL)) < 0 || (flags & O_PATH) == 0) {
        return fail("the mount");
    }
    report_held();
    return placing(fs, mnt);
}

/** Whether open_tree of `path` without a copy is an O_PATH open of it. */
static int path_opens(const char *path)
{
    int fd = open_tree_at(AT_FDCWD, path, O_CLOEXEC | AT_SYMLINK_NOFOLLOW);
    struct stat a, b;
    int flags;
    int same = fd >= 0 && fstat(fd, &a) == 0 && lstat(path, &b) == 0 && a.st_ino == b.st_ino &&
               a.st_dev == b.st_dev && (flags = fcntl(fd, F_GETFL)) >= 0 && (flags & O_PATH) != 0;

    if (fd >= 0) {
        close(fd);
    }
    return same;
}

/** Check that open_tree without a copy opens a place and mounts nothing. */
static int plain_opens(void)
{
    int seen = mounts_seen();

    if (!path_opens(TOP) || !path_opens("/proc/self/status") || !path_opens("/sys") ||
        !path_opens("/proc/self") || mounts_seen() != seen ||
        !refused(open_tree_at(AT_FDCWD, TOP, RECURSIVE), EINVAL)) {
        return fail("open_tree with no copy");
    }
    report_held();
    return 0;
}

/** Make the tree the copies are of: a tmpfs at TOP/a, and one in its
 * directory. */
static int tree_made(void)
{
    if (tmpfs_at(TOP "/a") != 0 || mkdir(TOP "/a/dir", 0755) != 0 ||
        tmpfs_at(TOP "/a/dir/in") != 0 || put(AT_FDCWD, TOP "/a/dir/f", "outer") != 0 ||
        put(AT_FDCWD, TOP "/a/dir/in/g", "inner") != 0 || mkdir(TOP "/b", 0755) != 0) {
        return fail("the tree to copy");
    }
    return 0;
}

/** Copy one mount of the tree and put the copy in place. */
static int copy_one(void)
{
    int seen = mounts_seen();
    int one = open_tree_at(AT_FDCWD, TOP "/a/dir", CLONE_TREE | O_CLOEXEC);

    if (one < 0 || !has(one, "f", "outer") || has(one, "in/g", "inner") || mounts_seen() != seen ||
        move_mount_to(one, "", AT_FDCWD, TOP "/b", F_EMPTY) != 0) {
        return fail("a copy of one mount");
    }
    if (!has(AT_FDCWD, TOP "/b/f", "outer") || !shows(TOP "/b", " /dir " TOP "/b ") ||
        !refused(umount(TOP "/b"), EBUSY) || close(one) != 0 || umount(TOP "/b") != 0) {
        return fail("the copy in its place");
    }
    report_held();
    return 0;
}

/** Copy the whole tree, move the copy between two descriptors, and then
 * from its place to another. */
static int copy_all(void)
{
    int all = open_tree_at(AT_FDCWD, TOP "/a/dir", CLONE_TREE | RECURSIVE);
    int to = open(TOP "/b", O_PATH | O_DIRECTORY);

    if (all < 0 || !has(all, "in/g", "inner") || !has(all, "in/../f", "outer") || to < 0 ||
        !refused(open_tree_at(all, "", CLONE_TREE | AT_EMPTY_PATH), EINVAL) ||
        !refused(move_mount_to(all, "in", to, "", T_EMPTY), EINVAL)) {
        return fail("a copy of a tree");
    }
    if (umount(TOP "/a/dir/in") != 0 || move_mount_to(all, "", to, "", F_EMPTY | T_EMPTY) != 0 ||
        !shows(TOP "/b/in", "tmpfs") || close(all) != 0 || close(to) != 0 ||
        !has(AT_FDCWD, TOP "/b/in/g", "inner")) {
        return fail("the tree in its place");
    }
    report_held();
    if (mkdir(TOP "/c", 0755) != 0 ||
        move_mount_to(AT_FDCWD, TOP "/b", AT_FDCWD, TOP "/c", 0) != 0 ||
        !has(AT_FDCWD, TOP "/c/in/g", "inner") || shows(TOP "/b", "tmpfs") ||
        umount2(TOP "/c", MNT_DETACH) != 0 || umount(TOP "/a") != 0) {
        return fail("a mount moved from its place");
    }
    report_held();
    return 0;
}

/** Copy trees of mounts and put them in place. */
static int trees(void)
{
    return plain_opens() || tree_made() || copy_one() || copy_all();
}

/** Change the attributes of one mount, TOP/s, with another on it. */
static int one_changed(void)
{
    struct attr a = attr_of(ATTR_NOSUID | ATTR_NODEV | ATTR_NOEXEC, 0);

    if (tmpfs_at(TOP "/s") != 0 || tmpfs_at(TOP "/s/in") != 0 || mkdir(TOP "/s/d", 0755) != 0) {
        return fail("the mounts to change");
    }
    if (!refused(syscall(NR_MOUNT_SETATTR, -1, NULL, 0, NULL, 0), EINVAL) ||
        !refused(syscall(NR_MOUNT_SETATTR, -1, NULL, 0, &a, 8192), E2BIG) ||
        !refused(set_attr(AT_FDCWD, TOP "/s/d", 0, &a), EINVAL) ||
        set_attr(AT_FDCWD, TOP "/s", 0, &a) != 0 ||
        !shows(TOP "/s", " rw,nosuid,nodev,noexec,relatime ") ||
        !shows(TOP "/s/in", " rw,relatime ")) {
        return fail("one mount's attributes");
    }
    a = attr_of(ATTR_NOATIME, 0);
    if (!refused(set_attr(AT_FDCWD, TOP "/s", 0, &a), EINVAL)) {
        return fail("an access time set and not cleared");
    }
    a = attr_of(ATTR_NOATIME, ATTR_ATIME | ATTR_NOEXEC);
    if (set_attr(AT_FDCWD, TOP "/s", 0, &a) != 0 || !shows(TOP "/s", " rw,nosuid,nodev,noatime ")) {
        return fail("the access time");
    }
    report_held();
    return 0;
}

/** Change the attributes of TOP/s and the mount on it together, and back,
 * and then with a file of the second open for writing. */
static int tree_changed(void)
{
    struct attr a = attr_of(ATTR_RDONLY, 0);
    int fd = open(TOP "/s", O_PATH);

    a.propagation = MS_SHARED;
    if (set_attr(fd, "", AT_EMPTY_PATH | RECURSIVE, &a) != 0 || !shows(TOP "/s/in", " shared:") ||
        !refused(mkdir(TOP "/s/in/x", 0755), EROFS) || !refused(mkdir(TOP "/s/x", 0755), EROFS)) {
        return fail("a tree's attributes");
    }
    close(fd);
    a = attr_of(0, ATTR_RDONLY);
    a.propagation = MS_PRIVATE;
    if (set_attr(AT_FDCWD, TOP "/s", RECURSIVE, &a) != 0 || shows(TOP "/s/in", " shared:") ||
        mkdir(TOP "/s/in/x", 0755) != 0) {
        return fail("a tree's attributes taken back");
    }
    report_held();
    a = attr_of(ATTR_RDONLY, 0);
    fd = open(TOP "/s/in/w", O_WRONLY | O_CREAT, 0644);
    if (fd < 0 || !refused(set_attr(AT_FDCWD, TOP "/s", RECURSIVE, &a), EBUSY) ||
        mkdir(TOP "/s/y", 0755) != 0 || close(fd) != 0 ||
        set_attr(AT_FDCWD, TOP "/s", RECURSIVE, &a) != 0) {
        return fail("a tree with a writer");
    }
    report_held();
    return 0;
}

/** Change the file system of TOP/s through fspick, and unmount it while the
 * context is open; then pick /dev's. */
static int picked(void)
{
    int fs = (int)syscall(NR_FSPICK, AT_FDCWD, TOP "/s", 1);

    if (fs < 0 || !refused(syscall(NR_FSPICK, AT_FDCWD, TOP "/s/d", 0), EINVAL) ||
        fs_config(fs, SET_STRING, "size", "2M", 0) != 0 ||
        !refused(fs_config(fs, CREATE, NULL, NULL, 0), EBUSY) ||
        fs_config(fs, RECONFIGURE, NULL, NULL, 0) != 0 || !shows(TOP "/s", " rw,size=2048k") ||
        !shows(TOP "/s", " ro,nosuid,nodev,noatime ")) {
        return fail("a file system picked");
    }
    if (umount(TOP "/s/in") != 0 || umount(TOP "/s") != 0 || close(fs) != 0) {
        return fail("its unmount");
    }
    /* /dev's type has another name than mount(2) knows it by. */
    fs = (int)syscall(NR_FSPICK, AT_FDCWD, "/dev", 1);
    if (fs < 0 || fs_config(fs, SET_FLAG, "rw", NULL, 0) != 0 ||
        fs_config(fs, SET_STRING, "mode", "755", 0) != 0 ||
        !refused(fs_config(fs, SET_STRING, "nosuch", "1", 0), EINVAL) ||
        fs_config(fs, RECONFIGURE, NULL, NULL, 0) != 0 || close(fs) != 0) {
        return fail("the file system of /dev picked");
    }
    report_held();
    return 0;
}

/** Change the attributes of mounts and of their file systems. */
static int attributes(void)
{
    return one_changed() || tree_changed() || picked();
}

/** Whether `name`, looked up from the directory `dir` opened on the mount
 * `mnt`, is the file that the path of both gives from the mount's root. */
static int same_below(int mnt, const char *dir, const char *name)
{
    struct stat whole, got;
    char path[96];
    int at = openat(mnt, dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int fd = at < 0 ? -1 : openat(at, name, O_PATH | O_CLOEXEC);
    int same;

    snprintf(path, sizeof(path), "%s/%s", dir, name);
    same = fd >= 0 && fstat(fd, &got) == 0 && fstatat(mnt, path, &whole, 0) == 0 &&
           got.st_ino == whole.st_ino && got.st_mode == whole.st_mode;
    if (fd >= 0) {
        close(fd);
    }
    if (at >= 0) {
        close(at);
    }
    return same;
}

/** Whether a file of the proc `mnt`, held by an O_PATH descriptor, opens to be
 * read by the descriptor's name in that proc, as runc reads the stat of a
 * container's process. */
static int opens_again(int mnt)
{
    char name[16], got[4] = "";
    int held = openat(mnt, "1/stat", O_PATH | O_CLOEXEC);
    int self = openat(mnt, "thread-self", O_PATH | O_DIRECTORY | O_CLOEXEC);
    int fds = self < 0 ? -1 : openat(self, "fd", O_PATH | O_DIRECTORY | O_CLOEXEC);
    int fd, read_it;

    snprintf(name, sizeof(name), "%d", held);
    fd = held < 0 || fds < 0 ? -1 : openat(fds, name, O_RDONLY | O_CLOEXEC);
    read_it = fd >= 0 && read(fd, got, 3) == 3 && strcmp(got, "1 (") == 0;
    if (fd >= 0) {
        close(fd);
    }
    if (fds >= 0) {
        close(fds);
    }
    if (self >= 0) {
        close(self);
    }
    if (held >= 0) {
        close(held);
    }
    return read_it;
}

/** Look names up from the directories of a proc and a sysfs that have no place:
 * of one letter and of more, below the root, a directory and one in that. */
static int unplaced(int proc)
{
    int fs = fs_open("sysfs", 1), sys;
    int all = same_below(proc, ".", "uptime") && same_below(proc, "1", "stat") &&
              same_below(proc, "1/task", "1") && same_below(proc, "1/task/1", "fd") &&
              same_below(proc, "sys/kernel", "ostype") && opens_again(proc);

    if (fs < 0 || fs_config(fs, CREATE, NULL, NULL, 0) != 0 || (sys = fs_mount(fs, 1, 0)) < 0) {
        return fail("a sysfs of its own");
    }
    all = all && same_below(sys, ".", "kernel") && same_below(sys, "kernel", "mm");
    close(sys);
    close(fs);
    if (!all) {
        return fail("a name below a directory of a mount with no place");
    }
    report_held();
    return 0;
}

/** Whether a working directory at the root of the mount `mnt`, which has no
 * place, entered by a descriptor opened there, is "(unreachable)/" to
 * getcwd(2), and "/" to its link in /proc/self, as Linux gives them. The
 * program is left in "/". */
static int root_unreachable(int mnt)
{
    char path[64], link[64];
    int dir = openat(mnt, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    long got = dir >= 0 && fchdir(dir) == 0 ? syscall(SYS_getcwd, path, sizeof(path)) : -1;
    ssize_t len = got > 0 ? readlink("/proc/self/cwd", link, sizeof(link)) : -1;

    if (dir >= 0) {
        close(dir);
    }
    if (chdir("/") != 0 || got <= 0 || strcmp(path, "(unreachable)/") != 0 || len != 1 ||
        link[0] != '/') {
        printf("mountapimusl: cwd %s, link of %ld bytes\n", got > 0 ? path : "none", (long)len);
        return 0;
    }
    return 1;
}

/** Check the working directory's path at the root of the proc `proc`, and of a
 * sysfs, a devpts and a tmpfs that have no place either. */
static int cwd_unplaced(int proc)
{
    static const char *const types[] = {"sysfs", "devpts", "tmpfs"};
    int all = root_unreachable(proc), i, fs, mnt;

    for (i = 0; i < 3 && all; i++) {
        fs = fs_open(types[i], 1);
        mnt = fs >= 0 && fs_config(fs, CREATE, NULL, NULL, 0) == 0 ? fs_mount(fs, 1, 0) : -1;
        all = mnt >= 0 && root_unreachable(mnt);
        close(mnt);
        close(fs);
    }
    if (!all) {
        return fail("the working directory's path in a mount with no place");
    }
    report_held();
    return 0;
}

/** Give a root a proc of its own, as systemd does for a service. */
static int procs(void)
{
    int fs = fs_open("proc", 1), mnt;

    if (fs < 0 || !refused(fs_config(fs, SET_STRING, "nosuch", "1", 0), EINVAL) ||
        fs_config(fs, CREATE, NULL, NULL, 0) != 0 ||
        (mnt = fs_mount(fs, 1, ATTR_NOSUID | ATTR_NODEV | ATTR_NOEXEC)) < 0 ||
        faccessat(mnt, "self/status", R_OK, 0) != 0 || faccessat(mnt, "sys/kernel", R_OK, 0) != 0) {
        return fail("a proc of its own");
    }
    if (unplaced(mnt) || cwd_unplaced(mnt)) {
        return 1;
    }
    if (mkdir(TOP "/proc", 0755) != 0 ||
        move_mount_to(mnt, "", AT_FDCWD, TOP "/proc", F_EMPTY) != 0 ||
        access(TOP "/proc/self/status", R_OK) != 0 || !shows(TOP "/proc", " - proc ") ||
        close(mnt) != 0 || umount(TOP "/proc") != 0) {
        return fail("a proc of its own in its place");
    }
    close(fs);
    report_held();
    return 0;
}

/** Check that no link is followed on a mount that says so, and what statx
 * says of a mount's root. */
static int links(void)
{
    char to[32];
    int all = 1;

    if (mkdir(TOP "/l", 0755) != 0 ||
        mount("none", TOP "/l", "tmpfs", MS_NOSYMFOLLOW_BIT, NULL) != 0 ||
        mkdir(TOP "/l/d", 0755) != 0 || put(AT_FDCWD, TOP "/l/d/f", "x") != 0 ||
        symlink("d", TOP "/l/link") != 0 || symlink(TOP "/l/d", TOP "/out") != 0) {
        return fail("the links");
    }
    if (!refused(access(TOP "/l/link", F_OK), ELOOP) ||
        !refused(access(TOP "/l/link/f", F_OK), ELOOP) ||
        !refused(access(TOP "/l/link/f", F_OK), ELOOP) ||
        readlink(TOP "/l/link", to, sizeof(to)) != 1 || access(TOP "/out/f", F_OK) != 0 ||
        mount(NULL, TOP "/l", NULL, MS_REMOUNT | MS_BIND, NULL) != 0 ||
        access(TOP "/l/link/f", F_OK) != 0) {
        return fail("links not followed");
    }
    report_held();
#ifdef STATX_TYPE
    {
        struct statx a, b, c;

        all = statx(AT_FDCWD, TOP "/l", 0, 0, &a) == 0 &&
              statx(AT_FDCWD, TOP "/l/d", 0, 0, &b) == 0 &&
              statx(AT_FDCWD, "/proc", 0, 0, &c) == 0 && (a.stx_attributes_mask & 0x2000) &&
              (a.stx_attributes & 0x2000) && !(b.stx_attributes & 0x2000) &&
              (c.stx_attributes & 0x2000);
    }
#endif
    if (!all || umount(TOP "/l") != 0) {
        return fail("the root of a mount in statx");
    }
    report_held();
    return 0;
}

/** Write `text` to the file `path`. */
static int say(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? -1 : write(fd, text, strlen(text));

    if (fd >= 0) {
        close(fd);
    }
    return n == (ssize_t)strlen(text) ? 0 : -1;
}

/** In a child: make and place a tmpfs as the root of a user namespace. */
static int in_userns(void)
{
    char map[32];
    int fs, mnt;

    snprintf(map, sizeof(map), "0 %d 1", (int)getuid());
    if (unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0 || say("/proc/self/uid_map", map) != 0) {
        return 2;
    }
    fs = fs_open("tmpfs", 0);
    if (fs < 0 || fs_config(fs, SET_STRING, "size", "50%", 0) != 0 ||
        fs_config(fs, CREATE, NULL, NULL, 0) != 0 || (mnt = fs_mount(fs, 0, 0)) < 0) {
        return 3;
    }
    if (put(mnt, "f", "mine") != 0 || move_mount_to(mnt, "", AT_FDCWD, TOP "/b", F_EMPTY) != 0 ||
        !has(AT_FDCWD, TOP "/b/f", "mine")) {
        return 4;
    }
    fs = fs_open("ext2", 0);
    return refused(fs_config(fs, CREATE, NULL, NULL, 0), EPERM) ? 0 : 5;
}

/** In a child: ask for each call as a user with no privilege. */
static int as_user(void)
{
    struct attr a = attr_of(ATTR_NOSUID, 0);
    int fd;

    if (setgid((gid_t)probe_id(1000)) != 0 || setuid((uid_t)probe_id(1000)) != 0) {
        return 2;
    }
    if (!refused(fs_open("tmpfs", 0), EPERM) || !refused(fs_mount(0, 0, 0), EPERM) ||
        !refused(open_tree_at(AT_FDCWD, "/", CLONE_TREE), EPERM) ||
        !refused(move_mount_to(AT_FDCWD, TOP, AT_FDCWD, "/", 0), EPERM) ||
        !refused(syscall(NR_FSPICK, AT_FDCWD, "/", 0), EPERM) ||
        !refused(set_attr(AT_FDCWD, "/", 0, &a), EPERM)) {
        return 3;
    }
    fd = open_tree_at(AT_FDCWD, "/", O_CLOEXEC);
    return fd >= 0 ? 0 : 4;
}

/** Run `check` in a child: 0 when it returns 0. */
static int in_child(int (*check)(void))
{
    int status;
    pid_t pid = fork();

    if (pid == 0) {
        _exit(check());
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) {
        return -1;
    }
    errno = WEXITSTATUS(status);
    return WEXITSTATUS(status);
}

/** Check who may use the calls, and what they refuse to anyone. */
static int refusals(void)
{
    int tree, fs, null;

    if (in_child(in_userns) != 0 || has(AT_FDCWD, TOP "/b/f", "mine")) {
        return fail("in a user namespace");
    }
    report_held();
    if (in_child(as_user) != 0) {
        return fail("without privilege");
    }
    report_held();
    fs = fs_open("tmpfs", 0);
    null = open("/dev/null", O_RDWR);
    tree = open_tree_at(AT_FDCWD, TOP, CLONE_TREE);
    if (fs < 0 || null < 0 || tree < 0 ||
        !refused(fs_config(null, CREATE, NULL, NULL, 0), EINVAL) ||
        !refused(fs_config(-1, CREATE, NULL, NULL, 0), EINVAL) ||
        !refused(fs_config(99, CREATE, NULL, NULL, 0), EBADF) ||
        !refused(move_mount_to(tree, "", AT_FDCWD, TOP "/none", F_EMPTY), ENOENT) ||
        !refused(move_mount_to(tree, "", AT_FDCWD, TOP "/b", F_EMPTY | 0x200), EINVAL) ||
        !refused(move_mount_to(tree, "", tree, "", F_EMPTY | T_EMPTY), EINVAL) ||
        !refused(move_mount_to(tree, "b", AT_FDCWD, TOP "/b", 0), EINVAL) ||
        mount(NULL, TOP, NULL, MS_UNBINDABLE, NULL) != 0 ||
        !refused(open_tree_at(AT_FDCWD, TOP, CLONE_TREE), EINVAL)) {
        return fail("refused to anyone");
    }
    close(tree);
    close(null);
    close(fs);
    report_held();
    return 0;
}

int main(int argc, char **argv)
{
    unsigned i;
    int rc;

    probe_args(argc, argv);
    setvbuf(stdout, NULL, _IONBF, 0);
    report_begin(report_case(environ, "guest.default.mountapimusl"));
    for (i = 0; i < sizeof(assertion_id) / sizeof(assertion_id[0]); i++) {
        report_plan(assertion_id[i]);
    }
    if (unshare(CLONE_NEWNS) != 0 || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
        mount("none", "/tmp", "tmpfs", 0, NULL) != 0 || tmpfs_at(TOP) != 0) {
        rc = fail("a namespace of its own");
    } else {
        rc = contexts() || trees() || attributes() || procs() || links() || refusals();
        chdir("/");
        umount2(TOP, MNT_DETACH);
    }
    if (rc) {
        return 1;
    }
    printf("MOUNTAPIMUSL OK\n");
    report_end();
    return 0;
}
