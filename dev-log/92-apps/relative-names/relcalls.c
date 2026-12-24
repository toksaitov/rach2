/* Time the calls that take a name relative to an open directory, as the
 * guest's init, in a root laid out as bwrap lays it out: a tmpfs with the
 * ext2 volume bound below it. The same calls from the working directory and
 * by absolute paths stand beside them. */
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
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define TURNS 5
#define NAMES 600

static const char *deep = "home/u/.local/share/St/steamrt64/pv-runtime/steam-runtime/var/tmp-ABCDEF";
static char top[512], leafdir[600];

/** End the guest on a failed operation. */
static void fail(const char *what)
{
    printf("FAIL %s: %s\n", what, strerror(errno));
    sync();
    reboot(RB_POWER_OFF);
    _exit(1);
}

/** Make every directory of `path`. */
static void dirs(const char *path)
{
    char buf[700];
    char *p;

    strcpy(buf, path);
    for (p = buf + 1; ; p++) {
        if (*p == '/' || *p == '\0') {
            char was = *p;

            *p = '\0';
            if (mkdir(buf, 0755) && errno != EEXIST)
                fail(buf);
            *p = was;
            if (!was)
                break;
        }
    }
}

static long long ns(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000000000LL + t.tv_nsec;
}

static int cmp(const void *a, const void *b)
{
    long long x = *(const long long *)a, y = *(const long long *)b;

    return (x > y) - (x < y);
}

enum op { PATH_FILE, PATH_LINK, PATH_DIR, PATH_MISS, RD_FILE, RD_DIR, RD_MISS, STAT, ACCESS,
          READLINK, READLINK_FD, MKDIR, LINK, RESOLVE, OPS };
static const char *opname[] = {"O_PATH file+close", "O_PATH link+close", "O_PATH dir+close",
    "O_PATH miss", "read file+close", "read dir+close", "read miss", "stat", "access", "readlink",
    "readlink of a descriptor", "mkdir+rmdir", "link+unlink", "resolve 5 components"};

/** One operation at `dfd`, with `pre` put before each name. */
static int one(enum op op, int dfd, const char *pre, int linkfd)
{
    char a[900], b[900], buf[256];
    struct stat st;
    int fd, rc = 0, i;

    switch (op) {
    case PATH_FILE:
    case PATH_LINK:
    case PATH_DIR:
        snprintf(a, sizeof(a), "%s%s", pre, op == PATH_FILE ? "f7" : op == PATH_LINK ? "l" : "d");
        fd = openat(dfd, a, O_PATH | O_NOFOLLOW | O_CLOEXEC);
        return fd < 0 ? -1 : close(fd);
    case PATH_MISS:
    case RD_MISS:
        snprintf(a, sizeof(a), "%smiss", pre);
        fd = openat(dfd, a, op == PATH_MISS ? O_PATH | O_NOFOLLOW | O_CLOEXEC : O_RDONLY | O_CLOEXEC);
        return fd >= 0 || errno != ENOENT ? -1 : 0;
    case RD_FILE:
    case RD_DIR:
        snprintf(a, sizeof(a), "%s%s", pre, op == RD_FILE ? "f7" : "d");
        fd = openat(dfd, a, O_RDONLY | O_CLOEXEC | (op == RD_DIR ? O_DIRECTORY | O_NOFOLLOW : 0));
        return fd < 0 ? -1 : close(fd);
    case STAT:
        snprintf(a, sizeof(a), "%sf7", pre);
        return fstatat(dfd, a, &st, AT_SYMLINK_NOFOLLOW);
    case ACCESS:
        snprintf(a, sizeof(a), "%sf7", pre);
        return faccessat(dfd, a, R_OK, 0);
    case READLINK:
        snprintf(a, sizeof(a), "%sl", pre);
        return readlinkat(dfd, a, buf, sizeof(buf)) < 0 ? -1 : 0;
    case READLINK_FD:
        return readlinkat(linkfd, "", buf, sizeof(buf)) < 0 ? -1 : 0;
    case MKDIR:
        snprintf(a, sizeof(a), "%snew", pre);
        rc = mkdirat(dfd, a, 0755);
        return rc ? rc : unlinkat(dfd, a, AT_REMOVEDIR);
    case LINK:
        snprintf(a, sizeof(a), "%sf7", pre);
        snprintf(b, sizeof(b), "%snew", pre);
        rc = linkat(dfd, a, dfd, b, 0);
        return rc ? rc : unlinkat(dfd, b, 0);
    default: {
        static const char *part[] = {"d", "e", "f", "g", "h"};
        int fds[6];

        fds[0] = dfd;
        for (i = 0; i < 5; i++) {
            fds[i + 1] = openat(fds[i], part[i], O_PATH | O_NOFOLLOW | O_CLOEXEC);
            if (fds[i + 1] < 0 || readlinkat(fds[i + 1], "", buf, sizeof(buf)) >= 0)
                return -1;
        }
        for (i = 1; i < 6; i++)
            close(fds[i]);
        return 0;
    }
    }
}

/** Print the middle of the turns for each operation from three starts. */
static void rows(const char *vol, const char *dir)
{
    static const char *hows[] = {"descriptor", "working directory", "absolute"};
    char pre[700], link[700];
    int how, op, t, i, dfd, linkfd;

    dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0 || chdir(dir))
        fail(dir);
    snprintf(link, sizeof(link), "%s/l", dir);
    linkfd = open(link, O_PATH | O_NOFOLLOW);
    snprintf(pre, sizeof(pre), "%s/", dir);
    for (op = 0; op < OPS; op++) {
        printf("ROW %s|%s", vol, opname[op]);
        for (how = 0; how < 3; how++) {
            long long times[TURNS], a;
            int n = op == MKDIR || op == LINK ? 30 : op == RESOLVE ? 600 : 3000;

            if ((op == RESOLVE || op == READLINK_FD) && how) {
                printf("|-");
                continue;
            }
            for (t = -1; t < TURNS; t++) {
                a = ns();
                for (i = 0; i < n; i++)
                    if (one(op, how ? AT_FDCWD : dfd, how == 2 ? pre : "", linkfd))
                        fail(opname[op]);
                if (t >= 0)
                    times[t] = ns() - a;
            }
            qsort(times, TURNS, sizeof(times[0]), cmp);
            printf("|%.3f", (double)times[TURNS / 2] / n / 1000.0);
            (void)hows;
        }
        printf("\n");
    }
    close(linkfd);
    close(dfd);
}

/** Fill `dir` with NAMES files, a link and a chain of directories. */
static void fill(const char *dir)
{
    char p[900];
    int i, fd;

    dirs(dir);
    for (i = 0; i < NAMES; i++) {
        snprintf(p, sizeof(p), "%s/f%d", dir, i);
        fd = open(p, O_CREAT | O_RDWR, 0644);
        if (fd < 0 || close(fd))
            fail(p);
    }
    snprintf(p, sizeof(p), "%s/l", dir);
    if (symlink("f7", p) && errno != EEXIST)
        fail(p);
    snprintf(p, sizeof(p), "%s/d/e/f/g/h", dir);
    dirs(p);
}

int main(void)
{
    char p[700];

    setvbuf(stdout, NULL, _IONBF, 0);
    snprintf(top, sizeof(top), "/vol/%s", deep);
    snprintf(leafdir, sizeof(leafdir), "%s/usr/lib/x86_64-linux-gnu", top);
    fill(leafdir);
    mkdir("/box", 0755);
    if (unshare(CLONE_NEWNS))
        fail("unshare");
    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
    if (mount("tmpfs", "/box", "tmpfs", 0, NULL))
        fail("tmpfs");
    mkdir("/box/home", 0755);
    mkdir("/box/old", 0755);
    snprintf(p, sizeof(p), "/vol/home");
    if (mount(p, "/box/home", NULL, MS_BIND | MS_REC, NULL))
        fail("bind");
    if (syscall(SYS_pivot_root, "/box", "/box/old"))
        fail("pivot_root");
    if (chdir("/") || umount2("/old", MNT_DETACH))
        fail("old root");
    snprintf(p, sizeof(p), "/mem/%s/usr/lib/x86_64-linux-gnu", "a/b/c/d/e/f");
    fill(p);
    printf("COLUMNS volume|call|descriptor|working directory|absolute, us\n");
    rows("ext2 bound", leafdir + 4);
    rows("tmpfs root", p);
    puts("MEASURE DONE");
    sync();
    reboot(RB_POWER_OFF);
    return 1;
}
