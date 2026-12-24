/*
 * opens.c: process 1 that opens the same names with every kind of flags by
 * open, openat2 and open_tree, from directories of nine types and through
 * /proc/self/fd/N of every kind of descriptor, and prints a line of what each
 * answered: the error, or the descriptor's file, flags, mount and first read,
 * and what an inotify watch of the directory heard. The setup is dirs.c's.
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
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <mqueue.h>
#include <sys/sysmacros.h>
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


#ifndef SYS_openat2
#define SYS_openat2 437
#endif
struct how { unsigned long long flags, mode, resolve; };
static char *shared; /* unused, but for main */
static int home;

static int number(const char *t, const char *key, int base)
{
    const char *p = strstr(t, key);
    return p ? (int)strtol(p + strlen(key), 0, base) : -1;
}

/* What the descriptor `fd` is, or the error of its making; closes it. */
static void what(const char *op, int fd)
{
    char link[64], text[600], info[400];
    struct stat st;
    int n, i, r, e = errno;

    if (fd < 0) {
        add(" %s=-%d", op, e);
        return;
    }
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    n = readlink(link, text, sizeof(text) - 1);
    text[n < 0 ? 0 : n] = 0;
    if (fstat(fd, &st))
        memset(&st, 0, sizeof(st));
    if (strstr(text, "pipe:") || strstr(text, "socket:") || strstr(text, "mnt:")) {
        st.st_ino = 0;
        text[5] = 0;
    }
    if (strstr(text, "#")) { /* a file with no name: its number is the kernel's */
        st.st_ino = 0;
        *strstr(text, "#") = 0;
    }
    snprintf(link, sizeof(link), "/proc/self/fdinfo/%d", fd);
    i = open(link, O_RDONLY);
    n = read(i, info, sizeof(info) - 1);
    info[n < 0 ? 0 : n] = 0;
    close(i);
    r = fcntl(fd, F_GETFL) & O_NONBLOCK ? read(fd, info + 300, 8) : 0;
    r = r < 0 ? -errno : r > 0;
    add(" %s=%d:%o:%llu:%llx:%s:%o:%d:%d:%d", op, fd, st.st_mode, (unsigned long long)st.st_ino, (unsigned long long)st.st_rdev, text, number(info, "flags:\t", 8), fcntl(fd, F_GETFD),
        number(info, "mnt_id:\t", 10), r);
    close(fd);
}

static int heard = -1;

static void hear(const char *op)
{
    char b[4096] __attribute__((aligned(8)));
    int n, i;

    while ((n = read(heard, b, sizeof(b))) > 0)
        for (i = 0; i < n;) {
            struct inotify_event *v = (void *)(b + i);
            add(" %s%x:%.20s", op, v->mask, v->len ? v->name : "");
            i += sizeof(*v) + v->len;
        }
}

#define NB O_NONBLOCK
static const struct { const char *name; int flags; } kinds[] = {
    {"r", O_RDONLY | NB}, {"w", O_WRONLY | NB}, {"rw", O_RDWR | NB | O_CLOEXEC}, {"3", 3 | NB}, {"nf", O_NOFOLLOW | NB}, {"d", O_DIRECTORY}, {"dw", O_DIRECTORY | O_RDWR}, {"dir", O_DIRECT | NB},
    {"p", O_PATH}, {"pn", O_PATH | O_NOFOLLOW | O_CLOEXEC}, {"pd", O_PATH | O_DIRECTORY}, {"cx", O_CREAT | O_EXCL | O_RDWR | NB}, {"c", O_CREAT | NB}, {"cn", O_CREAT | O_NOFOLLOW | O_RDWR | NB},
    {"ct", O_CREAT | O_TRUNC | O_WRONLY | NB}, {"t", O_TRUNC | O_RDWR | NB}, {"tr", O_TRUNC | NB}, {"ap", O_APPEND | O_WRONLY | O_SYNC | NB}, {"tm", O_TMPFILE | O_RDWR | NB}, {"tx", O_TMPFILE | O_EXCL | O_WRONLY | O_NOFOLLOW},
};
static const struct { const char *name; int flags, resolve; } rules[] = {
    {"xr", NB, 1}, {"xp", O_PATH, 1}, {"xc", O_CREAT | O_RDWR | NB, 1}, {"mr", NB, 2}, {"mp", O_PATH, 2}, {"mn", O_PATH | O_NOFOLLOW, 2}, {"sr", NB, 4}, {"sp", O_PATH | O_NOFOLLOW, 4}, {"sc", O_CREAT | O_EXCL | O_RDWR | NB, 4},
    {"br", NB, 8}, {"bp", O_PATH, 8}, {"bc", O_CREAT | O_RDWR | NB, 8}, {"bt", O_TMPFILE | O_RDWR | NB, 8}, {"ir", NB, 16}, {"ip", O_PATH, 16}, {"ic", O_CREAT | O_TRUNC | O_WRONLY | NB, 16}, {"id", O_DIRECTORY, 16},
    {"i3", 3 | NB, 16}, {"zr", O_RDWR | NB, 7}, {"wp", O_PATH, 9}, {"wd", O_PATH | O_DIRECTORY, 17},
};

static void ask(const char *base, int dir, const char *n)
{
    struct how h;
    struct stat st;
    unsigned i;
    int was = !fstatat(dir, n, &st, AT_SYMLINK_NOFOLLOW), wd = -1;

    add("%s %s | %.40s:", who, base, n);
    if (n[0] != '/') {
        char link[64];
        snprintf(link, sizeof(link), "/proc/self/fd/%d", dir);
        heard = inotify_init1(IN_NONBLOCK);
        wd = inotify_add_watch(heard, link, IN_OPEN | IN_MODIFY | IN_CREATE | IN_DELETE | IN_ATTRIB | IN_CLOSE_WRITE);
    }
    for (i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
        what(kinds[i].name, openat(dir, n, kinds[i].flags, 0640));
        if (!was && (kinds[i].flags & O_CREAT))
            unlinkat(dir, n, 0);
        if (wd >= 0)
            hear("~");
    }
    for (i = 0; i < sizeof(rules) / sizeof(rules[0]); i++) {
        h.flags = rules[i].flags, h.resolve = rules[i].resolve;
        h.mode = h.flags & (O_CREAT | (O_TMPFILE & ~O_DIRECTORY)) ? 0604 : 0;
        what(rules[i].name, syscall(SYS_openat2, dir, n, &h, sizeof(h)));
        if (!was && (h.flags & O_CREAT))
            unlinkat(dir, n, 0);
        if (wd >= 0)
            hear("~");
    }
    what("tree", syscall(SYS_open_tree, dir, n, 0));
    what("tnf", syscall(SYS_open_tree, dir, n, 0x100 | O_CLOEXEC));
    what("tcl", syscall(SYS_open_tree, dir, n, 1));
    close(heard);
    done();
}

static const char *names[] = {
    "..", ".", "./", "absent", "absent/", "absent/x", "absent/..", "file", "file/", "file/..", "./file", "../file", "d", "d/", "d/..", "d/file", "d/new", "new", "link", "link/", "link/file", "link/new", "up", "up/x", "lost", "lost/", "tolost",
    "fifo", "sock", "null", "null/", "zero", "node", "disk", "tnode", "lnull", "lfifo", "wonly", "wild", "wild/other", "deep/x/y", "deep/x/../x/new", "shut", "shut/x", "look", "uevent", "lo", "lo/mtu", "mtu", "self", "self/", "self/status", "self/exe", "self/ns/mnt", "self/cwd/file",
    "self/fd/9/file", "self/fd/9/new", "self/fd", "status", "comm", "ns/mnt", "fd/9", "sys/kernel/ostype", "ostype", "full", "random", "tty", "ptmx", "pts/ptmx", "pts/0", "shm/f", "shm/new", "stdin", "fb", "mouse", "fb0", "kmsg", "input/event0", "vda", "disk1", "loop0", "loop-control", "fuse", "net/tun", "bkl/calls",
    "kernel/debug/bkl/calls", "cgroup.procs", "fs/cgroup/cgroup.procs", "size", "queue/scheduler", "in", "\xff\xfe", "", 0};

/* Names of descriptors, asked from one directory. */
static const char *links[] = {"/dev/fb", "/dev/mouse", "fb", "mouse", "/fb", "/t/new", "/e/new", "/o/new", "/m/new", "/e/file", "/o/file", "/o/d/file", "/ot/new", "/proc/self/fd", "/proc/thread-self/ns/pid", "/proc/self/exe", "/proc/self/root", "/proc/self/cwd/e/file", 0};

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
    "/e", "/m", "/o", "/ot", "/dev", "/sys/class/net", "/proc", "/e/d", "/m/d", "/o/d", "/proc/1", "/proc/1/fd", "/sys", "/sys/class/net/lo", "/sys/block/vda", "/sys/kernel/debug", "/sys/fs/cgroup", "/proc/sys/kernel", "/dev/pts", "/dev/shm", "/dev/made", "/t/bdev", "/t/bproc", "/t/ro", "/", 0};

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
    symlink("gone", "lost"), symlink("d/gone2", "tolost"), mkfifo("fifo", 0666), mkfifo("d/fifo", 0600), mknod("sock", S_IFSOCK | 0666, 0), mknod("null", S_IFCHR | 0666, makedev(1, 3)), mknod("zero", S_IFCHR | 0444, makedev(1, 5));
    mknod("node", S_IFCHR | 0666, makedev(9, 77)), mknod("disk", S_IFBLK | 0640, makedev(254, 0)), mknod("tnode", S_IFCHR | 0666, makedev(5, 2)), symlink("null", "lnull"), symlink("/m/fifo", "lfifo"), put("wonly", "w"), chmod("wonly", 0222);
    mkdir("wild", 01777), chmod("wild", 01777), put("wild/other", "o"), chown("wild/other", 77, 77), chmod("wild/other", 0666);
    chdir("/");
    umask(up);
}

static int held[40], nheld;
static void hold(int fd)
{
    held[nheld] = dup2(fd, 20 + nheld);
    if (fd >= 0 && fd != 20 + nheld)
        close(fd);
    nheld++;
}

/* A descriptor of every kind, 20 and on. */
static void kinds_of(void)
{
    int p[2], sv[2];

    hold(open("/e/file", O_RDONLY)), hold(open("/m/file", O_WRONLY)), hold(open("/o/d/file", O_RDONLY)), hold(open("/e/d", O_RDONLY)), hold(open("/e/file", O_PATH)), hold(open("/m/d", O_PATH));
    hold(open("/e/fifo", O_RDWR | NB)), hold(open("/e/fifo", O_PATH)), hold(open("/e/null", O_PATH)), hold(open("/e/null", O_RDONLY)), hold(open("/e/sock", O_PATH)), hold(open("/e/link", O_PATH | O_NOFOLLOW));
    pipe(p), hold(p[0]), hold(p[1]), socketpair(AF_UNIX, SOCK_STREAM, 0, sv), hold(sv[0]), hold(eventfd(0, EFD_NONBLOCK)), hold(epoll_create1(0));
    hold(open("/dev/null", O_RDWR)), hold(open("/dev/null", O_PATH)), hold(open("/dev/vda", O_RDONLY)), hold(open("/dev/ptmx", O_RDWR | NB)), hold(open("/dev/ptmx", O_PATH)), hold(open("/dev/tty", O_PATH));
    hold(open("/proc/self/status", O_RDONLY)), hold(open("/proc/self/status", O_PATH)), hold(open("/proc/1", O_RDONLY)), hold(open("/proc/self", O_PATH | O_NOFOLLOW)), hold(open("/sys/class/net/lo/mtu", O_RDONLY)), hold(open("/sys/class/net/lo/mtu", O_PATH)), hold(open("/sys/class/net", O_RDONLY));
    hold(open("/proc/self/ns/mnt", O_RDONLY)), hold(open("/proc/self/ns/mnt", O_PATH | O_NOFOLLOW)), hold(open("/sys/kernel/debug/bkl/calls", O_RDONLY)), hold(syscall(SYS_memfd_create, "mfd", 0));
    { int f = open("/e/dead", O_RDWR | O_CREAT, 0666); unlink("/e/dead"); hold(f); f = open("/m/dead", O_RDWR | O_CREAT, 0666); unlink("/m/dead"); hold(f); }
    hold((int)mq_open("/q", O_RDWR | O_CREAT | NB, 0666, 0)), hold(open("/m/fifo", O_RDWR | NB)), hold(open("/t/ro/file", O_RDONLY)), hold(open("/e/disk", O_PATH));
}

static void all(int *was, const char **wasname, int nwas)
{
    char name[64];
    int i;

    for (i = 0; i < nheld; i++) {
        snprintf(name, sizeof(name), "/proc/self/fd/%d", 20 + i);
        ask("fd", home, name);
        snprintf(name, sizeof(name), "%d", 20 + i);
        {
            int d = open("/dev/fd", O_RDONLY | O_DIRECTORY);
            ask("dfd", d, name);
            close(d);
        }
    }
    for (i = 0; links[i]; i++)
        ask("link", home, links[i]);
    for (i = 0; bases[i]; i++) {
        int dir = open(bases[i], O_RDONLY | O_DIRECTORY), p = open(bases[i], O_PATH);

        sweep(bases[i], i & 1 ? p : dir);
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
    if (mkdir("/dev/mqueue", 0755) | mount("mq", "/dev/mqueue", "mqueue", 0, 0)) printf("mq %d\n", errno);
    dup2(open("/t", O_RDONLY), 9);
    dup2(open("/e/d/file", O_RDONLY), 8);
    dup2(socket(AF_UNIX, SOCK_DGRAM, 0), 7);
    home = open("/", O_RDONLY);
    mkdir("/t/ro", 0755), mount("/e", "/t/ro", 0, MS_BIND, 0), mount(0, "/t/ro", 0, MS_BIND | MS_REMOUNT | MS_RDONLY, 0);
    chmod("/t", 0777), chmod("/dev/shm", 01777);
    kinds_of();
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
        was[0] = open("/e/d", O_RDONLY), was[1] = open("/sys/class", O_RDONLY), was[2] = open("/t/bproc/1", O_RDONLY), was[3] = open("/", O_RDONLY);
        if (chdir("/t") || chroot("/t"))
            printf("no root\n");
        for (i = 0; i < 4; i++)
            sweep(wasname[i], was[i]);
        nheld = 40;
        all(was, wasname, 0);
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
