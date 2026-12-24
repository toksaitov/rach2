/*
 * tabs.c: process 1 that asks every call which takes a name below a
 * directory the same questions of the directories of /sys, /proc and /dev, and
 * prints one line of answers for each directory and name.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include <grp.h>

#ifndef SYS_open_tree
#define SYS_open_tree 428
#endif
#ifndef SYS_faccessat2
#define SYS_faccessat2 439
#endif
#define EMPTY 0x1000

static char line[65536];
static int at;
static const char *who = "root";

static void add(const char *f, ...)
{
    va_list v;
    va_start(v, f);
    at += vsnprintf(line + at, sizeof(line) - at, f, v);
    va_end(v);
}

static void done(void)
{
    line[at++] = '\n';
    fwrite(line, 1, at, stdout);
    at = 0;
}

/* What the descriptor `fd` is, or the error of its making; closes it. */
static void what(const char *op, int fd)
{
    char link[64], text[300];
    struct stat st;
    int n, e = errno;

    if (fd < 0) {
        add(" %s=-%d", op, e);
        return;
    }
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    n = readlink(link, text, sizeof(text) - 1);
    text[n < 0 ? 0 : n] = 0;
    if (fstat(fd, &st))
        st.st_mode = st.st_ino = 0;
    if (strstr(text, "pipe:") || strstr(text, "socket:"))
        st.st_ino = 0;
    add(" %s=%o:%llu:%s", op, st.st_mode, (unsigned long long)st.st_ino, text);
    add(":%d%d%d", (int)syscall(SYS_faccessat2, fd, "", F_OK, EMPTY) ? errno : 0,
        (int)syscall(SYS_faccessat2, fd, "", W_OK, EMPTY) ? errno : 0,
        (int)syscall(SYS_faccessat2, fd, "", X_OK, EMPTY | AT_EACCESS) ? errno : 0);
    close(fd);
}

static int opens(const char *n)
{
    return !strstr(n, "ptmx") && !strstr(n, "watchdog") && !strstr(n, "tty") && !strstr(n, "kmsg") && !strstr(n, "console") && !strstr(n, "/fd/") && strncmp(n, "fd/", 3);
}

/* Whether the calls that take a name away are asked of it. */
static int goes(const char *n)
{
    static const char *some[] = {"absent", "absent/", "absent/x", "uevent", "subsystem", "self", "status", "lo", "..", ".", "hidden", "ns/mnt", "kernel", "mtu", "shm", "pts", 0};
    int i;

    for (i = 0; some[i]; i++)
        if (!strcmp(some[i], n))
            return 1;
    return 0;
}

static void ask(const char *base, int dir, const char *n)
{
    char text[300];
    struct stat st;
    int rc, f;

    add("%s %s | %.40s:", who, base, n);
    if (opens(n)) {
        what("ro", openat(dir, n, O_RDONLY | O_NONBLOCK | O_CLOEXEC));
        what("nf", openat(dir, n, O_RDONLY | O_NONBLOCK | O_NOFOLLOW));
        what("dir", openat(dir, n, O_RDONLY | O_DIRECTORY));
        what("cr", openat(dir, n, O_RDONLY | O_CREAT | O_EXCL | O_NONBLOCK, 0600));
    }
    what("path", openat(dir, n, O_PATH));
    what("pnf", openat(dir, n, O_PATH | O_NOFOLLOW));
    what("tree", syscall(SYS_open_tree, dir, n, 0));
    what("tnf", syscall(SYS_open_tree, dir, n, 0x100));
    for (f = 0; f < 2; f++) {
        rc = fstatat(dir, n, &st, f ? AT_SYMLINK_NOFOLLOW : 0);
        if (rc)
            add(" st=-%d", errno);
        else
            add(" st=%o:%llu:%u:%u:%llu", st.st_mode, (unsigned long long)st.st_ino, st.st_uid, st.st_gid, (unsigned long long)st.st_size);
    }
    rc = readlinkat(dir, n, text, sizeof(text) - 1);
    text[rc < 0 ? 0 : rc] = 0;
    add(" rl=%d:%s", rc < 0 ? -errno : rc, strchr(text, '[') ? "[]" : text);
    add(" ac=%d", faccessat(dir, n, F_OK, 0) ? errno : 0);
    add(",%d", faccessat(dir, n, W_OK, 0) ? errno : 0);
    add(",%d", (int)syscall(SYS_faccessat2, dir, n, X_OK, AT_SYMLINK_NOFOLLOW) ? errno : 0);
    add(" mk=%d", mkdirat(dir, n, 0700) ? errno : 0);
    add(" sl=%d", symlinkat("to", dir, n) ? errno : 0);
    if (goes(n)) {
        add(" un=%d", unlinkat(dir, n, 0) ? errno : 0);
        add(" rd=%d", unlinkat(dir, n, AT_REMOVEDIR) ? errno : 0);
        add(" mv=%d", renameat(dir, n, dir, "moved") ? errno : 0);
    }
    add(" ln=%d", linkat(dir, n, AT_FDCWD, "/t/linked", 0) ? errno : 0);
    add(" ch=%d", fchmodat(dir, n, 0777, 0) ? errno : 0);
    add(" ow=%d", fchownat(dir, n, 5, 5, AT_SYMLINK_NOFOLLOW) ? errno : 0);
    fchownat(dir, n, 0, 0, AT_SYMLINK_NOFOLLOW);
    unlink("/t/linked");
    done();
}

static const char *names[] = {
    "..", "../..", "../../..", "../../../../../../..", ".", "./", "./.", "./../sys", "absent", "absent/", "absent/x", "absent/..", "uevent",
    "uevent/", "uevent/x", "uevent/..", "subsystem", "subsystem/", "subsystem/..", "subsystem/../..", "subsystem/lo", "device",
    "device/driver", "device/uevent", "cgroup", "cgroup/", "cgroup/..", "cgroup/cgroup.procs", "fs/cgroup", "fs/cgroup/cgroup.procs",
    "fs/cgroup/..", "fs/./cgroup", "fs/../fs/cgroup", "kernel", "kernel/debug", "kernel/debug/bkl", "kernel/debug/..", "debug", "debug/bkl", "debug/../debug",
    "class/net/lo", "class/net/lo/..", "class/net/lo/mtu", "class/net/../net/lo/mtu", "net/lo", "lo", "lo/mtu", "lo/../lo/mtu", "lo/subsystem",
    "lo/device", "mtu", "address", "power", "power/control", "self", "self/", "self/status", "self/exe", "self/exe/", "self/exe/x", "self/root",
    "self/root/t", "self/cwd", "self/ns/mnt", "self/fd", "self/fd/9", "self/fd/9/x", "self/fd/77", "thread-self", "thread-self/comm", "exe", "cwd", "cwd/..", "root", "root/t",
    "ns", "ns/mnt", "ns/../status", "status", "status/", "comm", "maps", "fd", "fd/9", "fd/9/x", "fd/9/file", "fd/77", "fd/../comm", "fdinfo/9", "task", "task/1", "task/1/comm",
    "task/77", "mounts", "net", "net/dev", "1", "1/status", "1/root/t/file", "99999", "sys/kernel/ostype", "kernel/ostype", "ostype", "ostype/..", "hidden", "hidden/in",
    "null", "null/", "null/x", "zero", "full", "stdin", "pts", "pts/", "pts/0", "pts/ptmx", "pts/..", "shm", "shm/", "shm/..", "shm/f", "shm/../null", "shm/../../t/file",
    "input", "input/event0", "input/..", "block", "char", "block/254:0", "char/1:3", "char/1:3/", "char/1:3/..", "1:3", "1:3/uevent", "254:0", "254:0/size", "vda", "vda/size", "vda/vda1", "vda/vda1/..", "vda/vda1/../../vda", "disk0", "disk1", "disk1/x",
    "made", "made/in", "made/..", "made/../null", "mlink", "mlink/x", "in", "file", "d", "d/..", "\xff\xfe", "", 0};

static char big1[260], big2[4090];

static void sweep(const char *base, int dir)
{
    int i;

    if (dir < 0) {
        add("%s %s: none, %d", who, base, errno);
        done();
        return;
    }
    for (i = 0; names[i]; i++)
        ask(base, dir, names[i]);
    ask(base, dir, big1);
    ask(base, dir, big2);
}

/* The first names a directory lists, but for /dev's and /proc's own. */
static void listed(const char *base, int dir)
{
    DIR *d = fdopendir(openat(dir, ".", O_RDONLY | O_DIRECTORY));
    struct dirent *e;
    int n = 0;

    while (d && (e = readdir(d)) && n < 14) {
        if (e->d_name[0] != '.' && n++ >= 0)
            ask(base, dir, e->d_name);
    }
    if (d)
        closedir(d);
}

static const char *bases[] = {
    "/sys", "/sys/class", "/sys/class/net", "/sys/class/net/lo", "/sys/class/net/lo/power", "/sys/devices", "/sys/devices/virtual", "/sys/devices/virtual/net", "/sys/class/tty",
    "/sys/dev", "/sys/dev/char", "/sys/dev/block", "/sys/block", "/sys/block/vda", "/sys/block/vda/vda1", "/sys/block/vda/queue", "/sys/bus", "/sys/bus/pci", "/sys/bus/pci/devices",
    "/sys/fs", "/sys/fs/cgroup", "/sys/kernel", "/sys/kernel/debug", "/sys/kernel/mm", "/sys/firmware", "/sys/module", "/sys/power",
    "/proc", "/proc/self", "/proc/1", "/proc/1/fd", "/proc/1/fdinfo", "/proc/1/ns", "/proc/1/task", "/proc/1/task/1", "/proc/sys", "/proc/sys/kernel", "/proc/sys/net/ipv4", "/proc/net", "/proc/irq", "/proc/fs", "/proc/asound",
    "/dev", "/dev/pts", "/dev/shm", "/dev/input", "/dev/block", "/dev/char", "/dev/made", "/dev/disk",
    "/t/bsys", "/t/bnet", "/t/blo", "/t/bproc", "/t/bone", "/t/bdev", "/t/bps", 0};

static int put(const char *p, const char *s)
{
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    int rc = fd < 0 ? -1 : (int)write(fd, s, strlen(s));
    close(fd);
    return rc;
}

static void bind(const char *from, const char *to)
{
    mkdir(to, 0755);
    if (mount(from, to, 0, MS_BIND, 0))
        printf("bind %s: %s\n", from, strerror(errno));
}

static void all(int *was, const char **wasname, int nwas)
{
    int i;

    for (i = 0; bases[i]; i++) {
        int dir = open(bases[i], O_RDONLY | O_DIRECTORY), p = open(bases[i], O_PATH);

        sweep(bases[i], dir);
        if (dir >= 0 && strcmp(bases[i], "/dev") && strcmp(bases[i], "/proc") && !strstr(bases[i], "fd"))
            listed(bases[i], dir);
        if (p >= 0 && i % 4 == 0) {
            add("O_PATH ");
            sweep(bases[i], p);
        }
        close(dir);
        close(p);
    }
    for (i = 0; i < nwas; i++)
        sweep(wasname[i], was[i]);
}

int main(int argc, char **argv)
{
    static const char *wasname[] = {"was /sys/fs", "was /sys/fs/cgroup", "was /sys/kernel/debug", "was /proc/ended", "was /proc/ended/ns", "was /sys/firmware", "was /proc/sys/kernel", "was unmounted sysfs", "was unmounted deep", "was moved proc"};
    int was[10], i, fd, gate[2];
    char path[64];
    pid_t kid;

    if (!freopen("/out", "w", stdout))
        return 1;
    memset(big1, 'n', 256);
    memset(big2, 'n', 4080);
    for (i = 200; i < 4080; i += 200)
        big2[i] = '/';
    mount("dev", "/dev", "devtmpfs", 0, 0);
    mount("proc", "/proc", "proc", 0, 0);
    mount("sys", "/sys", "sysfs", 0, 0);
    mkdir("/dev/shm", 01777);
    mkdir("/dev/pts", 0755);
    mount("t", "/t", "tmpfs", 0, 0);
    was[0] = open("/sys/fs", O_RDONLY);
    was[1] = open("/sys/fs/cgroup", O_RDONLY);
    was[2] = open("/sys/kernel/debug", O_RDONLY);
    was[5] = open("/sys/firmware", O_RDONLY);
    was[6] = open("/proc/sys/kernel", O_RDONLY);
    mkdir("/t/s", 0755);
    mount("s", "/t/s", "sysfs", 0, 0);
    was[7] = open("/t/s", O_RDONLY);
    was[8] = open("/t/s/class/net", O_RDONLY);
    umount2("/t/s", MNT_DETACH);
    mkdir("/t/p", 0755);
    mkdir("/t/q", 0755);
    mount("p", "/t/p", "proc", 0, 0);
    was[9] = open("/t/p/1", O_RDONLY);
    mount("/t/p", "/t/q", 0, MS_MOVE, 0);
    mount("s", "/dev/shm", "tmpfs", 0, 0);
    put("/dev/shm/f", "f");
    mount("devpts", "/dev/pts", "devpts", 0, "ptmxmode=666");
    mount("cg", "/sys/fs/cgroup", "cgroup2", 0, 0);
    mount("dbg", "/sys/kernel/debug", "debugfs", 0, 0);
    if (mount("fw", "/sys/firmware", "tmpfs", 0, 0) || put("/sys/firmware/in", "in") < 0)
        printf("firmware: %s\n", strerror(errno));
    if (mount("hid", "/proc/sys/kernel", "tmpfs", 0, 0) || put("/proc/sys/kernel/in", "in") < 0)
        printf("kernel: %s\n", strerror(errno));
    put("/t/file", "file");
    mkdir("/t/d", 0755);
    mkdir("/dev/made", 0755);
    mkdir("/dev/made/d", 0755);
    symlink("made/d", "/dev/mlink");
    bind("/sys", "/t/bsys");
    bind("/sys/class", "/t/bnet");
    bind("/sys/devices/virtual/net/lo", "/t/blo");
    bind("/proc", "/t/bproc");
    bind("/proc/1", "/t/bone");
    bind("/dev", "/t/bdev");
    bind("/proc/sys/net", "/t/bps");
    dup2(open("/t", O_RDONLY), 9);
    pipe(gate);
    if (!(kid = fork())) {
        close(gate[1]);
        read(gate[0], path, 1);
        _exit(0);
    }
    snprintf(path, sizeof(path), "/proc/%d", kid);
    was[3] = open(path, O_RDONLY);
    strcat(path, "/ns");
    was[4] = open(path, O_RDONLY);
    close(gate[1]);
    waitpid(kid, 0, 0);
    close(gate[0]);
    fflush(stdout);
    if (!(kid = fork())) {
        all(was, wasname, 10);
        fflush(stdout);
        _exit(0);
    }
    waitpid(kid, 0, 0);
    if (!(kid = fork())) {
        who = "user";
        setgroups(0, 0);
        if (setresgid(1000, 1000, 1000) || setresuid(1000, 1000, 1000))
            printf("no user\n");
        all(was, wasname, 10);
        fflush(stdout);
        _exit(0);
    }
    waitpid(kid, 0, 0);
    fd = open("/proc/self/mountinfo", O_RDONLY);
    while ((i = read(fd, line, sizeof(line))) > 0)
        fwrite(line, 1, i, stdout);
    printf("done\n");
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
