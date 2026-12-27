/**
 * mountpropmusl: check how mounts are passed on between mounts that show one
 * place, how they move, and what an unmount takes with it.
 *
 * The program works in a mount namespace of its own, made private, on a tmpfs
 * at /tmp/mountprop, so that nothing it mounts is seen outside; /tmp is a
 * tmpfs of the namespace's own, by which it makes and removes nothing on the
 * machine's file systems. It reads the result in /proc/self/mountinfo and by
 * the files themselves: a file made in a mounted tmpfs is at the other mounts'
 * paths too, or not. The checks, named in `assertion_id`, follow Linux's
 * Documentation/filesystems/sharedsubtree.rst and the order of the errors in
 * fs/namespace.c.
 *
 * It must run as root. It prints `MOUNTPROPMUSL OK` and exits 0 on success,
 * and prints `MOUNTPROPMUSL FAIL (detail)` and exits 1 otherwise; the
 * namespace's end takes the mounts. It writes etude's report records
 * (probe_report.h) for the case ETUDE_CASE names.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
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

#define TOP "/tmp/mountprop"

extern char **environ;

/* The assertions, a check each, in the order the program makes them. */
static const char *const assertion_id[] = {
    "private",         "shared",        "slave",          "slave-shared",   "unbindable",
    "late-bind",       "propagate-off", "unmount-passed", "unmount-busy",   "unmount-lazy",
    "unmount-covered", "unmount-below", "bound-base",     "unmount-flags",  "move",
    "move-shared",     "move-peer",     "move-refused",   "move-root",      "namespace",
    "user-namespace",  "locked-copies", "pivot-refused",  "argument-errors"};

/** Report one failed check, end the report there, and return 1. */
static int fail(const char *what)
{
    printf("MOUNTPROPMUSL FAIL (%s: errno %d)\n", what, errno);
    report_stop(what);
    return 1;
}

/** Whether the call's -1 came with `err`. */
static int refused(int rc, int err)
{
    return rc == -1 && errno == err;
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

/** Whether a mount is at `path`. */
static int mounted(const char *path)
{
    char line[8192];

    return line_of(path, line, sizeof(line));
}

/** The number after `tag`, "shared:" or "master:", on the line of `path`; 0
 * when it has none, and -1 when nothing is mounted there. */
static int group_of(const char *path, const char *tag)
{
    char line[8192];
    const char *at, *end;

    if (!line_of(path, line, sizeof(line))) {
        return -1;
    }
    at = strstr(line, tag);
    end = strstr(line, " - ");
    return at && end && at < end ? atoi(at + strlen(tag)) : 0;
}

/** Whether the mount at `path` is in no group. */
static int private_at(const char *path)
{
    return group_of(path, "shared:") == 0 && group_of(path, "master:") == 0;
}

/** Mount a tmpfs at `path`. */
static int tmpfs(const char *path)
{
    return mount("tmpfs", path, "tmpfs", 0, "");
}

/** mount(2) with the change of propagation `type`. */
static int change(const char *path, unsigned long type)
{
    return mount(NULL, path, NULL, type, NULL);
}

/** Bind `from` on `to`. */
static int bind_on(const char *from, const char *to, unsigned long rec)
{
    return mount(from, to, NULL, MS_BIND | rec, NULL);
}

/** Make the empty file `path`. */
static int touch(const char *path)
{
    int fd = open(path, O_CREAT | O_WRONLY, 0644);

    return fd < 0 ? -1 : close(fd);
}

/** Put the directories a, b and c in `dir`, a tmpfs's. */
static int dirs(const char *dir)
{
    static const char *const names[] = {"a", "b", "c", "a/x", "a/y"};
    char path[128];
    unsigned i;

    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        snprintf(path, sizeof(path), "%s/%s", dir, names[i]);
        if (mkdir(path, 0755) != 0) {
            return -1;
        }
    }
    return 0;
}

/** Take every mount off from `TOP` and put there a tmpfs with the
 * directories of `dirs`, and one at a with x and y in it. */
static int fresh(void)
{
    if (chdir("/") != 0) {
        return -1;
    }
    while (mounted(TOP)) {
        if (umount2(TOP, MNT_DETACH) != 0) {
            return -1;
        }
    }
    if (tmpfs(TOP) != 0 || dirs(TOP) != 0 || tmpfs(TOP "/a") != 0 || mkdir(TOP "/a/x", 0755) != 0 ||
        mkdir(TOP "/a/y", 0755) != 0) {
        return -1;
    }
    return 0;
}

/** A mount under a private mount is at no other place. */
static int check_private(void)
{
    if (fresh() != 0 || bind_on(TOP "/a", TOP "/b", 0) != 0 || tmpfs(TOP "/a/x") != 0 ||
        mounted(TOP "/b/x") || !private_at(TOP "/a")) {
        return fail("private");
    }
    report_held();
    return 0;
}

/** A mount under one of two peers is at both, and in a group of its own. */
static int check_shared(void)
{
    if (fresh() != 0 || change(TOP "/a", MS_SHARED) != 0 || bind_on(TOP "/a", TOP "/b", 0) != 0 ||
        group_of(TOP "/a", "shared:") <= 0 ||
        group_of(TOP "/a", "shared:") != group_of(TOP "/b", "shared:") || tmpfs(TOP "/b/x") != 0 ||
        touch(TOP "/a/x/f") != 0 || access(TOP "/b/x/f", F_OK) != 0 ||
        group_of(TOP "/a/x", "shared:") <= 0 ||
        group_of(TOP "/a/x", "shared:") != group_of(TOP "/b/x", "shared:")) {
        return fail("shared");
    }
    report_held();
    return 0;
}

/** A slave gets the mounts and the unmounts of its master and gives none. */
static int check_slave(void)
{
    if (change(TOP "/b", MS_SLAVE) != 0 ||
        group_of(TOP "/b", "master:") != group_of(TOP "/a", "shared:") ||
        group_of(TOP "/b", "shared:") != 0 || tmpfs(TOP "/a/y") != 0 || !mounted(TOP "/b/y") ||
        group_of(TOP "/b/y", "master:") != group_of(TOP "/a/y", "shared:") ||
        umount(TOP "/a/y") != 0 || mounted(TOP "/b/y") || tmpfs(TOP "/b/y") != 0 ||
        mounted(TOP "/a/y")) {
        return fail("slave");
    }
    report_held();
    return 0;
}

/** A slave made shared passes on to its own peers what it receives. */
static int check_slave_shared(void)
{
    if (umount(TOP "/b/y") != 0 || change(TOP "/b", MS_SHARED) != 0 ||
        bind_on(TOP "/b", TOP "/c", 0) != 0 ||
        group_of(TOP "/b", "shared:") != group_of(TOP "/c", "shared:") ||
        group_of(TOP "/b", "shared:") == group_of(TOP "/a", "shared:") ||
        group_of(TOP "/c", "master:") != group_of(TOP "/a", "shared:") || tmpfs(TOP "/a/y") != 0 ||
        !mounted(TOP "/b/y") || !mounted(TOP "/c/y") ||
        group_of(TOP "/b/y", "shared:") != group_of(TOP "/c/y", "shared:") ||
        group_of(TOP "/c/y", "master:") != group_of(TOP "/a/y", "shared:")) {
        return fail("slave-shared");
    }
    report_held();
    return 0;
}

/** The private and the shared mounts, and what a slave gets and gives. */
static int groups(void)
{
    return check_private() || check_shared() || check_slave() || check_slave_shared();
}

/** An unbindable mount refuses a bind, and a bind of its tree leaves it out. */
static int check_unbindable(void)
{
    char line[8192];

    if (fresh() != 0 || tmpfs(TOP "/a/x") != 0 || tmpfs(TOP "/a/y") != 0 ||
        change(TOP "/a/x", MS_UNBINDABLE) != 0 || !line_of(TOP "/a/x", line, sizeof(line)) ||
        !strstr(line, " unbindable - ") || !refused(bind_on(TOP "/a/x", TOP "/c", 0), EINVAL) ||
        bind_on(TOP "/a", TOP "/b", MS_REC) != 0 || mounted(TOP "/b/x") || !mounted(TOP "/b/y")) {
        return fail("unbindable");
    }
    report_held();
    return 0;
}

/** A bind of a shared tree passes on a mount made after it. */
static int check_late_bind(void)
{
    if (fresh() != 0 || change(TOP "/a", MS_SHARED) != 0 || tmpfs(TOP "/a/x") != 0 ||
        mkdir(TOP "/a/x/d", 0755) != 0 || tmpfs(TOP "/a/x/d") != 0 || touch(TOP "/a/x/d/f") != 0 ||
        bind_on(TOP "/a", TOP "/b", MS_REC) != 0 || access(TOP "/b/x/d/f", F_OK) != 0 ||
        bind_on(TOP "/b/x", TOP "/c", MS_REC) != 0 || access(TOP "/c/d/f", F_OK) != 0 ||
        mkdir(TOP "/c/e", 0755) != 0 || tmpfs(TOP "/c/e") != 0 || !mounted(TOP "/a/x/e") ||
        !mounted(TOP "/b/x/e")) {
        return fail("late-bind");
    }
    report_held();
    return 0;
}

/** A tree made private passes on no more, and its old peer stays shared. */
static int check_propagate_off(void)
{
    if (change(TOP "/a", MS_PRIVATE | MS_REC) != 0 || !private_at(TOP "/a") ||
        !private_at(TOP "/a/x/d") || tmpfs(TOP "/a/y") != 0 || mounted(TOP "/b/y") ||
        group_of(TOP "/b", "shared:") <= 0) {
        return fail("propagate-off");
    }
    report_held();
    return 0;
}

/** Unbindable mounts, binds of trees, and the end of sharing. */
static int binds(void)
{
    return check_unbindable() || check_late_bind() || check_propagate_off();
}

/** An unmount at one mount takes the copies at its peers and slaves. */
static int check_unmount_passed(void)
{
    if (fresh() != 0 || change(TOP "/a", MS_SHARED) != 0 || bind_on(TOP "/a", TOP "/b", 0) != 0 ||
        bind_on(TOP "/a", TOP "/c", 0) != 0 || change(TOP "/c", MS_SLAVE) != 0 ||
        tmpfs(TOP "/a/x") != 0 || !mounted(TOP "/c/x") || umount(TOP "/b/x") != 0 ||
        mounted(TOP "/a/x") || mounted(TOP "/b/x") || mounted(TOP "/c/x") ||
        rmdir(TOP "/a/x") != 0 || mkdir(TOP "/a/x", 0755) != 0) {
        return fail("unmount-passed");
    }
    report_held();
    return 0;
}

/** A file open in one copy refuses the unmount of all. */
static int check_unmount_busy(void)
{
    int fd;

    if (tmpfs(TOP "/a/x") != 0 || touch(TOP "/a/x/f") != 0 ||
        (fd = open(TOP "/c/x/f", O_RDONLY)) < 0 || !refused(umount(TOP "/a/x"), EBUSY) ||
        !mounted(TOP "/a/x") || !mounted(TOP "/c/x") || close(fd) != 0 || umount(TOP "/a/x") != 0 ||
        mounted(TOP "/c/x")) {
        return fail("unmount-busy");
    }
    report_held();
    return 0;
}

/** A lazy unmount takes every copy with the mounts below, and an open file
 * still works. */
static int check_unmount_lazy(void)
{
    int fd;

    if (tmpfs(TOP "/a/x") != 0 || mkdir(TOP "/a/x/d", 0755) != 0 || tmpfs(TOP "/a/x/d") != 0 ||
        touch(TOP "/a/x/d/f") != 0 || (fd = open(TOP "/b/x/d/f", O_RDWR)) < 0 ||
        !refused(umount(TOP "/a/x"), EBUSY) || umount2(TOP "/a/x", MNT_DETACH) != 0 ||
        mounted(TOP "/a/x") || mounted(TOP "/b/x") || mounted(TOP "/b/x/d") ||
        mounted(TOP "/c/x/d") || write(fd, "z", 1) != 1 || close(fd) != 0) {
        return fail("unmount-lazy");
    }
    report_held();
    return 0;
}

/** A copy that another mount covers stays as that mount is. */
static int check_unmount_covered(void)
{
    if (tmpfs(TOP "/a/x") != 0 || tmpfs(TOP "/c/x") != 0 || touch(TOP "/c/x/mine") != 0 ||
        umount(TOP "/a/x") != 0 || mounted(TOP "/a/x") || !mounted(TOP "/c/x") ||
        access(TOP "/c/x/mine", F_OK) != 0 || umount(TOP "/c/x") != 0 || mounted(TOP "/c/x")) {
        return fail("unmount-covered");
    }
    report_held();
    return 0;
}

/** A lazy unmount of a tree leaves a slave the copy below which it has a mount
 * of its own, so that this mount keeps its place, as Linux's
 * `trim_ancestors` (fs/pnode.c) does. */
static int check_unmount_below(void)
{
    if (tmpfs(TOP "/a/x") != 0 || mkdir(TOP "/a/x/d", 0755) != 0 || tmpfs(TOP "/a/x/d") != 0 ||
        tmpfs(TOP "/c/x/d") != 0 || touch(TOP "/c/x/d/mine") != 0 ||
        umount2(TOP "/a/x", MNT_DETACH) != 0 || mounted(TOP "/a/x") || mounted(TOP "/b/x") ||
        !mounted(TOP "/c/x") || access(TOP "/c/x/mine", F_OK) == 0 ||
        access(TOP "/c/x/d/mine", F_OK) != 0 || umount(TOP "/c/x/d") != 0 ||
        mounted(TOP "/c/x/d") || umount(TOP "/c/x") != 0 || mounted(TOP "/c/x")) {
        return fail("unmount-below");
    }
    report_held();
    return 0;
}

/** A bind outlives the mount its source was on. */
static int check_bound_base(void)
{
    if (fresh() != 0 || touch(TOP "/a/f") != 0 || bind_on(TOP "/a", TOP "/b", 0) != 0 ||
        umount(TOP "/a") != 0 || mounted(TOP "/a") || access(TOP "/b/f", F_OK) != 0 ||
        access(TOP "/a/x", F_OK) != 0 || touch(TOP "/b/g") != 0 || umount(TOP "/b") != 0) {
        return fail("bound-base");
    }
    report_held();
    return 0;
}

/** umount2's flags. */
static int check_unmount_flags(void)
{
    if (tmpfs(TOP "/a") != 0 || symlink("a", TOP "/ln") != 0 ||
        !refused(umount2(TOP "/ln", UMOUNT_NOFOLLOW), EINVAL) || !mounted(TOP "/a") ||
        umount2(TOP "/a", UMOUNT_NOFOLLOW | MNT_FORCE) != 0 || tmpfs(TOP "/a") != 0 ||
        umount2(TOP "/ln/", UMOUNT_NOFOLLOW) != 0 || mounted(TOP "/a") ||
        !refused(umount2(TOP "/a", 16), EINVAL)) {
        return fail("unmount-flags");
    }
    report_held();
    return 0;
}

/** What an unmount takes on the other mounts of a group. */
static int unmounts(void)
{
    return check_unmount_passed() || check_unmount_busy() || check_unmount_lazy() ||
           check_unmount_covered() || check_unmount_below() || check_bound_base() ||
           check_unmount_flags();
}

/** A move takes the mounts below along, with the open files and the working
 * directory in them. */
static int check_move(void)
{
    char cwd[256];
    int fd;

    if (fresh() != 0 || tmpfs(TOP "/a/x") != 0 || mkdir(TOP "/a/x/d", 0755) != 0 ||
        tmpfs(TOP "/a/x/d") != 0 || mkdir(TOP "/a/x/d/in", 0755) != 0 ||
        (fd = open(TOP "/a/x/d/f", O_CREAT | O_RDWR, 0644)) < 0 || chdir(TOP "/a/x/d/in") != 0 ||
        mount(TOP "/a", TOP "/b", NULL, MS_MOVE, NULL) != 0 || mounted(TOP "/a") ||
        mounted(TOP "/a/x/d") || !mounted(TOP "/b") || !mounted(TOP "/b/x/d") ||
        write(fd, "z", 1) != 1 || close(fd) != 0 || access(TOP "/b/x/d/f", F_OK) != 0 ||
        !getcwd(cwd, sizeof(cwd)) || strcmp(cwd, TOP "/b/x/d/in") != 0 ||
        access("../f", F_OK) != 0 || chdir("../../../..") != 0 || !getcwd(cwd, sizeof(cwd)) ||
        strcmp(cwd, TOP) != 0) {
        return fail("move");
    }
    report_held();
    return 0;
}

/** A mount moved under a shared one is at its peers too. */
static int check_move_shared(void)
{
    if (fresh() != 0 || change(TOP "/a", MS_SHARED) != 0 || bind_on(TOP "/a", TOP "/b", 0) != 0 ||
        tmpfs(TOP "/c") != 0 || mkdir(TOP "/c/d", 0755) != 0 || tmpfs(TOP "/c/d") != 0 ||
        touch(TOP "/c/d/f") != 0 || mount(TOP "/c", TOP "/a/x", NULL, MS_MOVE, NULL) != 0 ||
        access(TOP "/b/x/d/f", F_OK) != 0 || mounted(TOP "/c") ||
        group_of(TOP "/b/x/d", "shared:") != group_of(TOP "/a/x/d", "shared:")) {
        return fail("move-shared");
    }
    report_held();
    return 0;
}

/** A mount moved onto its peer has a copy of itself on it, as the peers that
 * stay where they are, and one that only receives has a copy that only
 * receives. */
static int check_move_peer(void)
{
    if (fresh() != 0 || change(TOP "/a", MS_SHARED) != 0 || bind_on(TOP "/a", TOP "/b", 0) != 0 ||
        bind_on(TOP "/a", TOP "/c", 0) != 0 ||
        mount(TOP "/b", TOP "/a/x", NULL, MS_MOVE, NULL) != 0 || mounted(TOP "/b") ||
        !mounted(TOP "/a/x/x") || mounted(TOP "/a/x/x/x") || !mounted(TOP "/c/x") ||
        mounted(TOP "/c/x/x") || group_of(TOP "/a/x/x", "shared:") <= 0 ||
        group_of(TOP "/a/x/x", "shared:") != group_of(TOP "/a", "shared:")) {
        return fail("move-peer");
    }
    if (fresh() != 0 || change(TOP "/a", MS_SHARED) != 0 || bind_on(TOP "/a", TOP "/b", 0) != 0 ||
        change(TOP "/b", MS_SLAVE) != 0 || mount(TOP "/b", TOP "/a/x", NULL, MS_MOVE, NULL) != 0 ||
        !mounted(TOP "/a/x/x") || group_of(TOP "/a/x", "shared:") <= 0 ||
        group_of(TOP "/a/x/x", "shared:") != 0 ||
        group_of(TOP "/a/x/x", "master:") != group_of(TOP "/a/x", "shared:")) {
        return fail("move-peer");
    }
    report_held();
    return 0;
}

/** The moves Linux refuses. */
static int check_move_refused(void)
{
    if (!refused(mount(TOP "/a/x", TOP "/c", NULL, MS_MOVE, NULL), EINVAL) ||
        !refused(mount(TOP "/a/y", TOP "/c", NULL, MS_MOVE, NULL), EINVAL) ||
        !refused(mount(TOP, TOP "/c", NULL, MS_MOVE, NULL), ELOOP) || tmpfs(TOP "/c") != 0 ||
        change(TOP "/c", MS_UNBINDABLE) != 0 ||
        !refused(mount(TOP "/c", TOP "/a/y", NULL, MS_MOVE, NULL), EINVAL)) {
        return fail("move-refused");
    }
    report_held();
    return 0;
}

/** MS_MOVE within the namespace. */
static int moves(void)
{
    return check_move() || check_move_shared() || check_move_peer() || check_move_refused();
}

/** Wait for the child `pid`: whether it exited with 0. */
static int child_ok(pid_t pid)
{
    int status;
    pid_t ended;

    if (pid <= 0) {
        return 0;
    }
    do {
        ended = waitpid(pid, &status, 0);
    } while (ended < 0 && errno == EINTR);
    return ended == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/** What the process sees once the tmpfs is its root: the step of
 * `switch_root` that failed, 0 for none. */
static int root_moved(void)
{
    char cwd[256];

    if (access("/newroot", F_OK) != 0 || access("/musl", F_OK) == 0 || !getcwd(cwd, sizeof(cwd)) ||
        strcmp(cwd, "/") != 0) {
        return 4;
    }
    if (access("/proc/self/stat", R_OK) != 0 || access("/dev/null", W_OK) != 0 ||
        access("/dev/shm", F_OK) != 0 || !mounted("/") || !mounted("/proc") ||
        !mounted("/dev/shm") || mounted(TOP)) {
        return 5;
    }
    return mkdir("/m", 0755) != 0 || tmpfs("/m") != 0 || !mounted("/m") || umount("/m") != 0 ? 6
                                                                                             : 0;
}

/** In a namespace of its own, make a tmpfs the root as switch_root does: the
 * kernel's mounts move into it, it moves over the root, and chroot enters
 * it. Returns the step that failed, 0 for none. */
static int switch_root(void)
{
    if (unshare(CLONE_NEWNS) != 0 || change("/", MS_REC | MS_PRIVATE) != 0 || fresh() != 0) {
        return 1;
    }
    if (mkdir(TOP "/a/proc", 0755) != 0 || mkdir(TOP "/a/dev", 0755) != 0 ||
        touch(TOP "/a/newroot") != 0 || mount("/proc", TOP "/a/proc", NULL, MS_MOVE, NULL) != 0 ||
        mount("/dev", TOP "/a/dev", NULL, MS_MOVE, NULL) != 0) {
        return 2;
    }
    if (chdir(TOP "/a") != 0 || mount(".", "/", NULL, MS_MOVE, NULL) != 0 || chroot(".") != 0 ||
        chdir("/") != 0) {
        return 3;
    }
    return root_moved();
}

/** In a copy of the namespace, where TOP/a is shared: mounts pass both ways
 * until the copy's root is made a slave. `go` and `back` carry the turns.
 * Returns the step that failed, 0 for none. */
static int copied(int go, int back)
{
    char c;

    if (unshare(CLONE_NEWNS) != 0 || write(back, "", 1) != 1 || read(go, &c, 1) != 1 ||
        !mounted(TOP "/a/x")) {
        return 1;
    }
    if (tmpfs(TOP "/a/y") != 0 || write(back, "", 1) != 1 || read(go, &c, 1) != 1 ||
        mounted(TOP "/a/y")) {
        return 2;
    }
    if (change("/", MS_REC | MS_SLAVE) != 0 || group_of(TOP "/a", "master:") <= 0 ||
        tmpfs(TOP "/a/y") != 0 || write(back, "", 1) != 1) {
        return 3;
    }
    return 0;
}

/** Wait for a turn from `fd`. */
static int turn(int fd)
{
    char c;

    return read(fd, &c, 1) == 1;
}

/** The turns of the program beside `copied`: whether each came out right. */
static int beside_copied(int go, int back)
{
    return turn(back) && tmpfs(TOP "/a/x") == 0 && write(go, "", 1) == 1 && turn(back) &&
           mounted(TOP "/a/y") && umount(TOP "/a/y") == 0 && write(go, "", 1) == 1 && turn(back) &&
           !mounted(TOP "/a/y");
}

/** Run `child` in a child, which gives the step that failed, 0 for none, beside
 * `own` here, with the pipes that carry their turns: whether both came out
 * right. */
static int beside(int (*child)(int go, int back), int (*own)(int go, int back))
{
    void (*old_pipe)(int);
    int go[2], back[2], held, reaped;
    pid_t pid;

    if (pipe(go) != 0) {
        return 0;
    }
    if (pipe(back) != 0) {
        close(go[0]);
        close(go[1]);
        return 0;
    }
    pid = fork();
    if (pid == 0) {
        close(go[1]);
        close(back[0]);
        _exit(child(go[0], back[1]));
    }
    close(go[0]);
    close(back[1]);
    old_pipe = signal(SIGPIPE, SIG_IGN);
    held = pid > 0 && own(go[1], back[0]);
    close(go[1]);
    close(back[0]);
    signal(SIGPIPE, old_pipe);
    reaped = child_ok(pid);
    return held && reaped;
}

/** Mounts passed between mount namespaces. */
static int namespaces(void)
{
    if (fresh() != 0 || change(TOP "/a", MS_SHARED) != 0 || !beside(copied, beside_copied)) {
        return fail("namespace");
    }
    report_held();
    return 0;
}

/** In a namespace of a new user namespace, whose copies are locked together:
 * those of the tree at TOP/a/x go when the program takes that tree away.
 * Returns the step that failed, 0 for none. */
static int copies_go(int go, int back)
{
    if (unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0 || !mounted(TOP "/a/x/d")) {
        return 1;
    }
    if (write(back, "", 1) != 1 || !turn(go)) {
        return 2;
    }
    return mounted(TOP "/a/x/d") || mounted(TOP "/a/x") ? 3 : 0;
}

/** The turn of the program beside `copies_go`. */
static int beside_copies_go(int go, int back)
{
    return turn(back) && umount2(TOP "/a/x", MNT_DETACH) == 0 && write(go, "", 1) == 1;
}

/** The lock on copies in another user namespace holds against the processes
 * there, and not against the unmount of what they are copies of. */
static int check_locked_copies(void)
{
    if (fresh() != 0 || change(TOP "/a", MS_SHARED) != 0 || tmpfs(TOP "/a/x") != 0 ||
        mkdir(TOP "/a/x/d", 0755) != 0 || tmpfs(TOP "/a/x/d") != 0 ||
        !beside(copies_go, beside_copies_go)) {
        return fail("locked-copies");
    }
    report_held();
    return 0;
}

/** In a namespace of a new user namespace: what was shared only receives,
 * and the mounts it was given cannot be taken off, moved, or uncovered by a
 * bind that leaves them out, while its own can. Returns the step that
 * failed, 0 for none. */
static int confined(void)
{
    if (unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0) {
        return 1;
    }
    if (group_of(TOP "/a", "shared:") != 0 || group_of(TOP "/a", "master:") <= 0) {
        return 2;
    }
    if (!refused(umount(TOP "/a/x"), EINVAL) || !refused(umount2(TOP "/a", MNT_DETACH), EINVAL) ||
        !refused(mount(TOP "/a/x", TOP "/c", NULL, MS_MOVE, NULL), EINVAL)) {
        return 3;
    }
    if (!refused(bind_on(TOP "/a", TOP "/c", 0), EINVAL) ||
        bind_on(TOP "/a", TOP "/c", MS_REC) != 0 || !refused(umount(TOP "/c/x"), EINVAL) ||
        umount2(TOP "/c", MNT_DETACH) != 0) {
        return 4;
    }
    return tmpfs(TOP "/a/x") != 0 || umount(TOP "/a/x") != 0 ? 5 : 0;
}

/** The moves and the namespaces that need a child. */
static int children(void)
{
    pid_t pid = fork();
    int status;

    if (pid == 0) {
        _exit(switch_root());
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid || status != 0) {
        printf("switch_root: status %#x\n", status);
        return fail("move-root");
    }
    report_held();
    if (namespaces() != 0) {
        return 1;
    }
    if (fresh() != 0 || change(TOP "/a", MS_SHARED) != 0 || tmpfs(TOP "/a/x") != 0) {
        return fail("user-namespace");
    }
    pid = fork();
    if (pid == 0) {
        _exit(confined());
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid || status != 0) {
        printf("confined: status %#x\n", status);
        return fail("user-namespace");
    }
    report_held();
    return check_locked_copies();
}

/** The refusals of pivot_root and of mount(2)'s flags. */
static int refusals(void)
{
    if (fresh() != 0 || mkdir(TOP "/a/old", 0755) != 0 || change(TOP, MS_SHARED) != 0 ||
        !refused((int)syscall(SYS_pivot_root, TOP "/a", TOP "/a/old"), EINVAL) ||
        change(TOP, MS_PRIVATE) != 0 || change(TOP "/a", MS_SHARED) != 0 ||
        !refused((int)syscall(SYS_pivot_root, TOP "/a", TOP "/a/old"), EINVAL)) {
        return fail("pivot-refused");
    }
    report_held();
    if (!refused(change(TOP "/b", MS_SHARED), EINVAL) ||
        !refused(change(TOP "/a", MS_SHARED | MS_PRIVATE), EINVAL) ||
        !refused(change(TOP "/a", MS_SHARED | MS_NOSUID), EINVAL) ||
        !refused(change(TOP "/none", MS_SHARED), ENOENT) ||
        !refused(mount("tmpfs", TOP "/b", NULL, 0, NULL), EINVAL) ||
        !refused(mount("none", TOP "/b", "nosuchfs", 0, NULL), ENODEV) ||
        mount(NULL, TOP "/b", "tmpfs", MS_MGC_VAL, NULL) != 0 || umount(TOP "/b") != 0) {
        return fail("argument-errors");
    }
    report_held();
    return 0;
}

int main(void)
{
    unsigned i;
    int rc;

    setvbuf(stdout, NULL, _IONBF, 0);
    report_begin(report_case(environ, "guest.default.mountpropmusl"));
    for (i = 0; i < sizeof(assertion_id) / sizeof(assertion_id[0]); i++) {
        report_plan(assertion_id[i]);
    }
    if (unshare(CLONE_NEWNS) != 0 || change("/", MS_REC | MS_PRIVATE) != 0 || tmpfs("/tmp") != 0 ||
        mkdir(TOP, 0755) != 0) {
        rc = fail("a namespace of its own");
    } else {
        rc = groups() || binds() || unmounts() || moves() || children() || refusals();
        chdir("/");
        umount2(TOP, MNT_DETACH);
    }
    if (rc) {
        return 1;
    }
    printf("MOUNTPROPMUSL OK\n");
    report_end();
    return 0;
}
