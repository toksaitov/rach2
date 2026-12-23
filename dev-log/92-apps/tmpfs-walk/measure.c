/* Time one thread's calls on a file of ext2 by its plain path and through a
 * root in a tmpfs that is laid out as bubblewrap lays out Steam's; run as
 * init, it powers the guest off at its end. With `measure.watch` on the
 * kernel's command line an inotify watch stands on a directory of each file
 * system, as a desktop's do, and the rows are of the form WROW. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define TURNS 11
#define CALLS 50000 /* in each turn */

/* A directory of a Nix store's length, which makes a link into it one of 92
 * bytes, the middle length in Steam's own tree there. */
#define STORE "3d2c80mqdnmx5im9aw2iilxxp9vsmkzc-llvm-21.1.8-lib-of-the-store"

/* What a file manager asks of a directory it shows. */
#define EVENTS                                                                          \
    (IN_MODIFY | IN_ATTRIB | IN_CLOSE_WRITE | IN_MOVED_FROM | IN_MOVED_TO | IN_CREATE | \
     IN_DELETE | IN_DELETE_SELF | IN_MOVE_SELF)

static int watches = -1; /* the inotify descriptor, -1 without watches */

enum { STAT, ACCESS, READLINK, OPEN, OPS };

static const char *const op_names[OPS] = {"stat", "access", "readlink", "openat+close"};

/** Report a failed step and end the guest. */
static void fail(const char *what)
{
    perror(what);
    sync();
    reboot(RB_POWER_OFF);
    _exit(1);
}

/** Make the directory `path` unless it is there. */
static void dir(const char *path)
{
    if (mkdir(path, 0755) != 0 && errno != EEXIST) {
        fail(path);
    }
}

/** Make the symbolic link `path` to `target` unless it is there. */
static void link_to(const char *target, const char *path)
{
    if (symlink(target, path) != 0 && errno != EEXIST) {
        fail(path);
    }
}

/** Bind `from` over the directory `to`, which is made. */
static void bind(const char *from, const char *to)
{
    dir(to);
    if (mount(from, to, NULL, MS_BIND | MS_REC, NULL) != 0) {
        fail(to);
    }
}

/** Watch the directory `path`, which is made, if the run has watches. */
static void watch(const char *path)
{
    if (watches >= 0) {
        dir(path);
        if (inotify_add_watch(watches, path, EVENTS) < 0) {
            fail(path);
        }
    }
}

/** Open the inotify descriptor if the kernel's command line asks for it. */
static void watches_open(void)
{
    char line[1024];
    ssize_t n;
    int fd = open("/proc/cmdline", O_RDONLY);

    if (fd < 0 || (n = read(fd, line, sizeof(line) - 1)) < 0 || close(fd) != 0) {
        fail("cmdline");
    }
    line[n] = '\0';
    if (strstr(line, "measure.watch") != NULL && (watches = inotify_init1(IN_CLOEXEC)) < 0) {
        fail("inotify");
    }
}

/** The tree on ext2: a runtime's /usr with a file and a link in the library
 * directory, and a directory of links into /run/host, as the container's
 * overrides are. */
static void tree(void)
{
    int fd;

    dir("/rt");
    dir("/rt/usr");
    dir("/rt/usr/lib");
    dir("/rt/usr/lib/x86");
    dir("/rt/usr/lib/over");
    dir("/rt/usr/lib/" STORE);
    fd = open("/rt/usr/lib/x86/file", O_CREAT | O_RDWR, 0644);
    if (fd < 0 || close(fd) != 0) {
        fail("file");
    }
    fd = open("/rt/usr/lib/" STORE "/file", O_CREAT | O_RDWR, 0644);
    if (fd < 0 || close(fd) != 0) {
        fail("store file");
    }
    link_to("/run/host/usr/lib/" STORE "/file", "/rt/usr/lib/over/long");
    link_to("/rt/usr/lib/" STORE "/file", "/rt/usr/lib/over/plain");
    link_to("file", "/rt/usr/lib/x86/link");
    link_to("/run/host/usr/lib/x86/file", "/rt/usr/lib/over/file");
}

/** Read the monotonic clock in nanoseconds. */
static long long now(void)
{
    struct timespec t;

    if (clock_gettime(CLOCK_MONOTONIC, &t) != 0) {
        fail("clock");
    }
    return (long long)t.tv_sec * 1000000000LL + t.tv_nsec;
}

/** Order two durations. */
static int by_time(const void *a, const void *b)
{
    long long x = *(const long long *)a, y = *(const long long *)b;

    return (x > y) - (x < y);
}

/** Make the call `op` on `path`: 0, or -1 with errno set. */
static int call(int op, const char *path)
{
    struct stat st;
    char buf[256];
    int fd;

    switch (op) {
    case STAT:
        return stat(path, &st);
    case ACCESS:
        return access(path, R_OK);
    case READLINK:
        return readlink(path, buf, sizeof(buf)) < 0 ? -1 : 0;
    default:
        fd = openat(AT_FDCWD, path, O_RDONLY | O_CLOEXEC);
        return fd < 0 ? -1 : close(fd);
    }
}

/** Print the middle, least and greatest microseconds of a call `op` on
 * `path` in `where`, over TURNS turns after a warm one. */
static void row(const char *where, int op, const char *path, int missing)
{
    long long t[TURNS], a;
    int turn, i;

    for (turn = -1; turn < TURNS; turn++) {
        a = now();
        for (i = 0; i < CALLS; i++) {
            if (call(op, path) != 0 ? !missing || errno != ENOENT : missing) {
                fail(path);
            }
        }
        if (turn >= 0) {
            t[turn] = now() - a;
        }
    }
    qsort(t, TURNS, sizeof(t[0]), by_time);
    printf("%s %-10s %-12s %-28s %7.3f %7.3f %7.3f\n", watches < 0 ? "ROW" : "WROW", where,
           op_names[op], path, (double)t[TURNS / 2] / CALLS / 1000.0, (double)t[0] / CALLS / 1000.0,
           (double)t[TURNS - 1] / CALLS / 1000.0);
}

/** The four calls on `base`/file, `readlink` on `base`/link, and `stat` and
 * `openat` on a name that is not there. */
static void rows(const char *where, const char *base)
{
    char path[128];
    int op;

    for (op = 0; op < OPS; op++) {
        snprintf(path, sizeof(path), "%s/%s", base, op == READLINK ? "link" : "file");
        row(where, op, path, 0);
    }
    snprintf(path, sizeof(path), "%s/none", base);
    row(where, STAT, path, 1);
    row(where, OPEN, path, 1);
}

/** Give the process a root in a tmpfs by bubblewrap's own steps: a tmpfs
 * with `newroot`, bound over itself, and `oldroot`; the binds, directories
 * and links made in the new root; and two calls of pivot_root. */
static void contain(void)
{
    if (unshare(CLONE_NEWNS) != 0 || mount(NULL, "/", NULL, MS_SLAVE | MS_REC, NULL) != 0) {
        fail("unshare");
    }
    dir("/tmp");
    if (mount("tmpfs", "/tmp", "tmpfs", MS_NODEV | MS_NOSUID, NULL) != 0 || chdir("/tmp") != 0) {
        fail("tmpfs");
    }
    dir("newroot");
    if (mount("newroot", "newroot", NULL, MS_BIND | MS_REC, NULL) != 0) {
        fail("newroot");
    }
    dir("oldroot");
    if (syscall(SYS_pivot_root, "/tmp", "oldroot") != 0 || chdir("/") != 0) {
        fail("pivot_root");
    }
    bind("/oldroot/rt/usr", "/newroot/usr");
    link_to("usr/lib", "/newroot/lib");
    dir("/newroot/run");
    dir("/newroot/run/host");
    bind("/oldroot/rt/usr", "/newroot/run/host/usr");
    bind("/oldroot/proc", "/newroot/proc");
    dir("/newroot/etc");
    watch("/newroot/watched");
    if (umount2("/oldroot", MNT_DETACH) != 0 || chdir("/newroot") != 0 ||
        syscall(SYS_pivot_root, ".", ".") != 0 || umount2(".", MNT_DETACH) != 0 ||
        chdir("/") != 0) {
        fail("second pivot_root");
    }
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    dir("/proc");
    mount("proc", "/proc", "proc", 0, NULL);
    tree();
    watches_open();
    watch("/rt/watched");
    printf("ROW where      call         path                          middle   least    most\n");
    rows("plain", "/rt/usr/lib/x86");
    row("plainlong", STAT, "/rt/usr/lib/over/plain", 0);
    row("plainlong", OPEN, "/rt/usr/lib/over/plain", 0);
    contain();
    rows("usr", "/usr/lib/x86");
    rows("liblink", "/lib/x86");
    rows("run/host", "/run/host/usr/lib/x86");
    row("override", STAT, "/usr/lib/over/file", 0);
    row("override", ACCESS, "/usr/lib/over/file", 0);
    row("override", OPEN, "/usr/lib/over/file", 0);
    row("long", STAT, "/usr/lib/over/long", 0);
    row("long", ACCESS, "/usr/lib/over/long", 0);
    row("long", READLINK, "/usr/lib/over/long", 0);
    row("long", OPEN, "/usr/lib/over/long", 0);
    row("tmpfs", READLINK, "/lib", 0);
    row("tmpfs", STAT, "/etc", 0);
    row("tmpfs", STAT, "/etc/none", 1);
    row("tmpfs", OPEN, "/etc/none", 1);
    puts("MEASURE DONE");
    sync();
    reboot(RB_POWER_OFF);
    return 1;
}
