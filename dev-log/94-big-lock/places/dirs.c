/*
 * dirs.c: process 1 that asks chdir, fchdir, chroot and inotify_add_watch the
 * same questions of the directories of /sys, /proc, /dev and four other types,
 * and prints one line of answers for each directory and name. It is tabs.c but
 * for the questions and what the end of `main` adds.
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
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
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
static int part;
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

static char *shared; /* the answer of a child */
static int home;

/* Where the caller is after a call that answered `rc`: its error, or its
 * working directory's path and inode. */
static int where(char *to, const char *op, int rc)
{
    char cwd[5000];
    struct stat st;
    int e = errno;

    if (rc)
        return sprintf(to, " %s=-%d", op, e);
    errno = 0;
    if (!getcwd(cwd, sizeof(cwd)))
        sprintf(cwd, "-%d", errno);
    if (stat(".", &st))
        st.st_mode = st.st_ino = 0;
    return sprintf(to, " %s=%.200s:%o:%llu", op, cwd, st.st_mode, (unsigned long long)st.st_ino);
}

static void watch(const char *n)
{
    static const unsigned how[] = {0, IN_DONT_FOLLOW, IN_ONLYDIR, IN_DONT_FOLLOW | IN_ONLYDIR};
    char text[400];
    int i, f, wd, in = inotify_init();

    for (i = 0; i < 4; i++) {
        wd = inotify_add_watch(in, n, IN_MODIFY | how[i]);
        if (wd < 0) {
            add(" w%d=-%d", i, errno);
            continue;
        }
        /* the same file by its descriptor: EEXIST */
        f = open(n, O_PATH | ((how[i] & IN_DONT_FOLLOW) ? O_NOFOLLOW : 0));
        snprintf(text, sizeof(text), "/proc/self/fd/%d", f);
        add(" w%d=%d", i, inotify_add_watch(in, text, IN_MODIFY | IN_MASK_CREATE) < 0 ? errno : 0);
        close(f);
        inotify_rm_watch(in, wd);
    }
    close(in);
}

static void ask(const char *base, int dir, const char *n)
{
    struct stat st;
    int f, rc, end;
    pid_t kid;

    add("%s %s | %.40s:", who, base, n);
    if (fchdir(dir)) {
        add(" base=-%d", errno);
        done();
        return;
    }
    at += where(line + at, "cd", chdir(n));
    fchdir(dir);
    f = open(n, O_PATH);
    at += where(line + at, "fp", f < 0 ? -1 : fchdir(f));
    close(f);
    fchdir(dir);
    f = open(n, O_RDONLY | O_DIRECTORY | O_NONBLOCK);
    at += where(line + at, "fd", f < 0 ? -1 : fchdir(f));
    close(f);
    fchdir(dir);
    watch(n);
    if (!(kid = fork())) {
        rc = chroot(n);
        end = where(shared, "cr", rc);
        if (!rc) {
            end += sprintf(shared + end, ":%o:%llu", stat("/", &st) ? 0 : st.st_mode, (unsigned long long)(stat("/..", &st) ? 0 : st.st_ino));
            end += where(shared + end, "cr1", chdir("/"));
            end += where(shared + end, "cro", fchdir(home));
            end += where(shared + end, "cru", chdir(".."));
            end += where(shared + end, "crt", chdir("t/d"));
        }
        _exit(0);
    }
    waitpid(kid, 0, 0);
    add("%s", shared);
    shared[0] = 0;
    fchdir(home);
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
    "/proc/self/fd/9", "/proc/self/fd/9/", "/proc/self/fd/9/d", "/proc/self/fd/8", "/proc/self/fd/7", "/proc/self/cwd", "/proc/self/cwd/..", "/proc/self/root/t", "/dev/fd/9", "/", "//", "up", "up/x", "link", "link/", "deep/x/y", "made", "made/in", "made/..", "made/../null", "mlink", "mlink/x", "in", "file", "d", "d/..", "\xff\xfe", "", 0};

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
    "/t/bsys", "/t/bnet", "/t/blo", "/t/bproc", "/t/bone", "/t/bdev", "/t/bps", "/", "/e", "/e/d", "/e/deep/x", "/o", "/o/d", "/ot", "/m", "/m/d", "/t", "/t/d", 0};

static int put(const char *p, const char *s)
{
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    int rc = fd < 0 ? -1 : (int)write(fd, s, strlen(s));
    close(fd);
    return rc;
}

static void bound(const char *from, const char *to)
{
    mkdir(to, 0755);
    if (mount(from, to, 0, MS_BIND, 0))
        printf("bind %s: %s\n", from, strerror(errno));
}

/* A tree of the same names on ext2, a KRFFS volume or a tmpfs at `to`. */
static void tree(const char *to, const char *dev)
{
    int up = umask(0);

    mkdir(to, 0755);
    if (dev ? mount(dev, to, "ext2", 0, "") && mount(dev, to, "krffs", 0, "") : mount("m", to, "tmpfs", 0, 0))
        printf("mount %s: %d\n", to, errno);
    chdir(to);
    mkdir("d", 0755), mkdir("deep", 0755), mkdir("deep/x", 0755), mkdir("deep/x/y", 0755), mkdir("shut", 0700), mkdir("look", 0711);
    put("file", "file"), put("d/file", "file"), symlink("d", "link"), symlink("..", "up"), symlink("/t/d", "self");
    chdir("/");
    umask(up);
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
    fd = open("/proc/cmdline", O_RDONLY);
    read(fd, line, 4000);
    close(fd);
    part = strstr(line, "part=") ? atoi(strstr(line, "part=") + 5) : -1;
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
    bound("/sys", "/t/bsys");
    bound("/sys/class", "/t/bnet");
    bound("/sys/devices/virtual/net/lo", "/t/blo");
    bound("/proc", "/t/bproc");
    bound("/proc/1", "/t/bone");
    bound("/dev", "/t/bdev");
    bound("/proc/sys/net", "/t/bps");
    tree("/e", "/dev/disk1");
    tree("/m", 0);
    mkdir("/t/up", 0777), mkdir("/t/up2", 0777), mkdir("/t/wk2", 0777), mkdir("/t/low", 0777), mkdir("/t/wk", 0777), mkdir("/t/low/d", 0755);
    mkdir("/o", 0755), mkdir("/ot", 0755);
    if (mount("o", "/o", "overlay", 0, "lowerdir=/e,upperdir=/t/up,workdir=/t/wk"))
        printf("overlay %d\n", errno);
    if (mount("o", "/ot", "overlay", 0, "lowerdir=/t/low,upperdir=/t/up2,workdir=/t/wk2"))
        printf("overlay %d\n", errno);
    symlink("/t/d", "/t/link");
    dup2(open("/t", O_RDONLY), 9);
    dup2(open("/e/d/file", O_RDONLY), 8);
    dup2(socket(AF_UNIX, SOCK_DGRAM, 0), 7);
    home = open("/", O_RDONLY);
    shared = mmap(0, 65536, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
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
    if ((part < 0 || !part) && !(kid = fork())) {
        all(was, wasname, 10);
        fflush(stdout);
        _exit(0);
    }
    waitpid(kid, 0, 0);
    if ((part < 0 || part == 2) && !(kid = fork())) {
        who = "rooted";
        was[0] = open("/e/d", O_RDONLY), was[1] = open("/sys/class", O_RDONLY), was[2] = open("/t/bproc/1", O_RDONLY);
        if (chdir("/t") || chroot("/t"))
            printf("no root\n");
        for (i = 0; i < 3; i++)
            sweep(wasname[i], was[i]);
        fflush(stdout);
        _exit(0);
    }
    waitpid(kid, 0, 0);
    if ((part < 0 || part == 1) && !(kid = fork())) {
        who = "user";
        setgroups(0, 0);
        if (setresgid(1000, 1000, 1000) || setresuid(1000, 1000, 1000))
            printf("no user\n");
        all(was, wasname, 10);
        fflush(stdout);
        _exit(0);
    }
    waitpid(kid, 0, 0);
    printf("done\n");
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
