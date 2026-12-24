/*
 * files.c: which files of /proc, /sys and a cgroup take the big lock: files
 * [DIR...], by default /proc, /sys and /tmp/cg, a cgroup2 mount it makes.
 *
 * Opens, reads whole, closes, stats and, for a directory or a link, lists or
 * reads each file under DIR TURNS times, and prints the holds and the time
 * held that /sys/kernel/debug/bkl/calls charges to this thread's calls, a
 * turn: `file: PATH open H US read H US close H stat H list H US link H US`.
 * Run as init; powers off.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define TURNS 20
#define CALLS "/sys/kernel/debug/bkl/calls"
#ifdef __i386__
#define LSTAT SYS_statx /* what musl's lstat calls there */
#else
#define LSTAT SYS_lstat
#endif
static char text[1 << 17], buf[1 << 16];
static int counts;
static long own; /* the holds of the open of the table itself */
struct cost { long holds; unsigned long long held; };

/** Count this thread's calls from zero. */
static void zero(void)
{
    char word[32];
    int n = snprintf(word, sizeof(word), "thread %ld", syscall(SYS_gettid));

    if (pwrite(counts, word, n, 0) != n)
        perror("files: " CALLS), _exit(1);
}

/** Read the table of the calls since `zero` into `text`. */
static void take(void)
{
    long got = 0, n;
    int fd = open(CALLS, O_RDONLY);

    while ((n = read(fd, text + got, sizeof(text) - 1 - got)) > 0)
        got += n;
    close(fd);
    text[got] = 0;
}

/** The holds of system call `nr` in `text`. */
static struct cost cost(long nr)
{
    struct cost c = {0, 0};
    char key[32], *at;
    unsigned long long calls, wall;

    snprintf(key, sizeof(key), "syscall %ld ", nr);
    at = !strncmp(text, key, strlen(key)) ? text : strstr(text, key);
    if (at)
        sscanf(at + strlen(key), "%llu %llu %ld %llu", &calls, &wall, &c.holds, &c.held);
    return c;
}

/** Whether a name is one to pass by: it waits, or does something. */
static int skip(const char *p)
{
    return strstr(p, "/kmsg") || strstr(p, "acpi/call") || strstr(p, "/debug") || strstr(p, "trace");
}

/** Print what each call on `p` cost and go down a directory. */
static void visit(const char *p, int depth)
{
    struct stat st, sb;
    struct cost o, r, c, s, g, l;
    int i, fd, err = 0;
    char *names = 0;
    size_t len = 0;

    if (skip(p) || lstat(p, &st))
        return;
    zero();
    for (i = 0; i < TURNS; i++) {
        lstat(p, &sb);
        if (S_ISLNK(st.st_mode)) {
            if (readlink(p, buf, sizeof(buf)) < 0)
                err = errno;
            continue;
        }
        fd = open(p, O_RDONLY | O_NONBLOCK);
        if (fd < 0) {
            err = errno;
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            while (syscall(SYS_getdents64, fd, buf, sizeof(buf)) > 0) {
            }
        } else {
            long n;
            while ((n = read(fd, buf, sizeof(buf))) > 0) {
            }
            err = n < 0 ? errno : err;
        }
        fstat(fd, &sb);
        close(fd);
    }
    take();
    o = cost(SYS_open), o.holds -= own, r = cost(SYS_read), c = cost(SYS_close), s = cost(LSTAT);
    g = cost(SYS_getdents64), l = cost(SYS_readlink);
    s.holds += cost(SYS_fstat).holds;
    if (o.holds | r.holds | c.holds | s.holds | g.holds | l.holds)
        printf("file: %s open %ld %.2f read %ld %.2f close %ld stat %ld list %ld %.2f link %ld %.2f err %d\n", p,
               o.holds, o.held / (double)TURNS, r.holds, r.held / (double)TURNS, c.holds, s.holds, g.holds,
               g.held / (double)TURNS, l.holds, l.held / (double)TURNS, err);
    else
        printf("free: %s\n", p);
    if (S_ISDIR(st.st_mode) && depth < 9) {
        DIR *d = opendir(p);
        struct dirent *e;
        int pid = 0;
        while (d && (e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
                continue;
            if (!strcmp(p, "/proc") && e->d_name[0] >= '0' && e->d_name[0] <= '9' && pid++ > 0)
                continue;
            names = realloc(names, len + strlen(e->d_name) + 2);
            len += sprintf(names + len, "%s", e->d_name) + 1;
        }
        if (d)
            closedir(d);
        for (i = 0; (size_t)i < len; i += strlen(names + i) + 1) {
            char sub[1024];
            snprintf(sub, sizeof(sub), "%s/%s", p, names + i);
            visit(sub, depth + 1);
        }
        free(names);
    }
}

/** What the init of a guest finds mounted. */
static void begin(void)
{
    mkdir("/proc", 0555), mkdir("/sys", 0555), mkdir("/dev", 0755), mkdir("/tmp", 01777);
    mount("devtmpfs", "/dev", "devtmpfs", 0, 0);
    mount("proc", "/proc", "proc", 0, 0);
    mount("sysfs", "/sys", "sysfs", 0, 0);
    mount("debugfs", "/sys/kernel/debug", "debugfs", 0, 0);
    mount("tmpfs", "/tmp", "tmpfs", 0, 0); /* a walk of KRFFS takes the big lock */
}

int main(int argc, char **argv)
{
    static char *all[] = {"/proc", "/proc/self", "/sys", "/tmp/cg"};
    int i, n = argc > 1 ? argc - 1 : 4;

    begin();
    counts = open(CALLS, O_RDWR);
    if (counts < 0)
        return perror("files: " CALLS), 1;
    mkdir("/tmp/cg", 0755);
    if (mount("cgroup2", "/tmp/cg", "cgroup2", 0, 0))
        perror("files: cgroup2");
    mkdir("/tmp/cg/a", 0755);
    {
        int sc = open("/tmp/cg/cgroup.subtree_control", O_WRONLY);
        if (write(sc, "+cpu +memory +pids", 18) != 18)
            perror("subtree_control");
        close(sc);
    }
    zero();
    getppid();
    take();
    own = cost(SYS_open).holds;
    printf("files: head: %.200s own %ld\n", text, own);
    for (i = 0; i < n; i++)
        visit(argc > 1 ? argv[i + 1] : all[i], 0);
    printf("files: end\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 0;
}
