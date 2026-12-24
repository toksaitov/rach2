/* The listing of an overlay's directories against what their names say, with
 * buffers of every size, seeks, and removals while it is read: process 1 of a
 * guest, or as root in a mount namespace of a Linux. */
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
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>
#define NAMES 300
static int bad, rows;
static char base[3][32];
static void must(int ok, const char *w)
{
    if (!ok) {
        printf("olist: stop: %s: %s\n", w, strerror(errno));
        if (getpid() == 1)
            reboot(RB_POWER_OFF);
        _exit(1);
    }
}
static void row(int ok, const char *what, int a, int b)
{
    rows++;
    if (!ok) {
        bad++;
        printf("BAD %s %d %d\n", what, a, b);
    }
}
static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
static unsigned long long seed = 1;
static unsigned rnd(void)
{
    seed = seed * 6364136223846793005ull + 1442695040888963407ull;
    return (unsigned)(seed >> 33);
}
/* Read the directory with a buffer of `size`; count each name, check inode
 * and type against lstat; -1 for an error. */
static int seen[NAMES + 2];
static int list(const char *dir, unsigned size, int look)
{
    static char b[65536] __attribute__((aligned(8)));
    int fd = open(dir, O_RDONLY | O_DIRECTORY), total = 0;
    long n, at;
    char path[300];
    struct stat st;

    memset(seen, 0, sizeof(seen));
    if (fd < 0)
        return -1;
    while ((n = syscall(SYS_getdents64, fd, b, size)) > 0) {
        for (at = 0; at < n;) {
            struct dirent *e = (void *)(b + at);
            int k;
            at += e->d_reclen;
            total++;
            if (!strcmp(e->d_name, "."))
                k = NAMES;
            else if (!strcmp(e->d_name, ".."))
                k = NAMES + 1;
            else if (sscanf(e->d_name, "n%d", &k) != 1 || k < 0 || k >= NAMES) {
                printf("strange name %s\n", e->d_name);
                return -1;
            }
            seen[k]++;
            if (look && k < NAMES) {
                sprintf(path, "%s/%s", dir, e->d_name);
                if (lstat(path, &st) != 0 || (st.st_mode >> 12 & 15) != e->d_type)
                    return -1;
                if (st.st_ino != e->d_ino)
                    row(0, "inode number", k, (int)size);
            }
        }
    }
    close(fd);
    return n < 0 ? -1 : total;
}
int main(int argc, char **argv)
{
    static unsigned sizes[] = {23, 24, 32, 48, 64, 100, 200, 333, 1000, 4096, 5000, 32768};
    char path[200], line[256] = "", opt[256];
    const char *disk = "/dev/disk0";
    int kind = 0, i, d, l, fd, s, linux_ = 0;
    static int want[NAMES];
    double t0, t1, t2;
    int removed = 0;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/tmp", 0755);
    if (getpid() != 1) {
        linux_ = 1;
        kind = argc > 1 && !strcmp(argv[1], "ext2");
        disk = getenv("DISK");
    } else {
        fd = open("/proc/cmdline", O_RDONLY);
        must(fd >= 0 && read(fd, line, sizeof(line) - 1) > 0, "cmdline");
        kind = strstr(line, "layers=ext2") != NULL;
    }
    (void)linux_;
    mkdir("/tmp/back", 0755);
    mkdir("/tmp/merged", 0755);
    must(mount(kind ? disk : "tmpfs", "/tmp/back", kind ? (linux_ ? "ext4" : "ext2") : "tmpfs", 0, NULL) == 0, "mount");
    mkdir("/tmp/back/work", 0755);
    strcpy(base[0], "/tmp/back/up");
    strcpy(base[1], "/tmp/back/one");
    strcpy(base[2], "/tmp/back/two");
    for (l = 0; l < 3; l++)
        must(mkdir(base[l], 0755) == 0, base[l]);
    for (d = 0; d < 40; d++) {
        int in = d < 7 ? d + 1 : (int)(rnd() % 7) + 1; /* the layers that have the directory */
        int full = rnd() % 100;
        for (l = 0; l < 3; l++) {
            if (!(in & 1 << l))
                continue;
            sprintf(path, "%s/d%d", base[l], d);
            must(mkdir(path, 0755) == 0, path);
            for (i = 0; i < NAMES; i++) {
                if ((int)(rnd() % 100) >= full)
                    continue;
                sprintf(path, "%s/d%d/n%d", base[l], d, i);
                switch (rnd() % 8) {
                case 0:
                    must(mkdir(path, 0755) == 0, path);
                    break;
                case 1:
                    must(symlink("x", path) == 0, path);
                    break;
                case 2:
                    must(mknod(path, S_IFCHR | 0600, makedev(0, 0)) == 0, path); /* a whiteout */
                    break;
                case 3:
                    must(mknod(path, S_IFCHR | 0600, makedev(1, 3)) == 0, path);
                    break;
                default:
                    fd = open(path, O_CREAT | O_WRONLY, 0644);
                    must(fd >= 0, path);
                    close(fd);
                }
            }
        }
    }
    sprintf(opt, "lowerdir=%s:%s,upperdir=%s,workdir=/tmp/back/work", base[1], base[2], base[0]);
    must(mount("overlay", "/tmp/merged", "overlay", 0, opt) == 0, "overlay");
    t0 = now();
    for (d = 0; d < 40; d++) {
        char dir[64];
        int names = 0;
        struct stat st;

        sprintf(dir, "/tmp/merged/d%d", d);
        for (i = 0; i < NAMES; i++) {
            sprintf(path, "%s/n%d", dir, i);
            want[i] = lstat(path, &st) == 0;
            names += want[i];
        }
        for (s = 0; s < (int)(sizeof(sizes) / sizeof(sizes[0])); s++) {
            int got = list(dir, sizes[s], s == 8 || s == 11), wrong = 0;
            if (sizes[s] < 24) {
                row(got == -1, "a buffer too small", d, got);
                continue;
            }
            for (i = 0; i < NAMES; i++)
                wrong += seen[i] != want[i];
            row(got == names + 2 && !wrong && seen[NAMES] == 1 && seen[NAMES + 1] == 1,
                "listing", d, (int)sizes[s] * 1000 + wrong);
        }
        /* seeks: remember the place after each entry, and go back to some */
        {
            DIR *h = opendir(dir);
            static long at[NAMES + 4];
            static char nm[NAMES + 4][16];
            struct dirent *e;
            int n = 0, k;
            must(h != NULL, "opendir");
            for (;;) {
                at[n] = telldir(h);
                e = readdir(h);
                if (!e)
                    break;
                snprintf(nm[n++], 16, "%s", e->d_name);
            }
            for (k = 0; k < 30 && n; k++) {
                i = (int)(rnd() % (unsigned)n);
                seekdir(h, at[i]);
                e = readdir(h);
                row(e && !strcmp(e->d_name, nm[i]), "seek", d, i);
                e = readdir(h);
                row(i + 1 < n ? e && !strcmp(e->d_name, nm[i + 1]) : !e, "and on", d, i);
            }
            rewinddir(h);
            e = readdir(h);
            row(e && !strcmp(e->d_name, nm[0]), "rewind", d, 0);
            closedir(h);
        }
    }
    /* change the owner of every name, which copies it up, behind the first
     * buffer of a listing: the rest shows each name once all the same */
    for (d = 0; d < 40; d++) {
        static char b[4096] __attribute__((aligned(8)));
        unsigned size = d % 3 == 0 ? 64 : d % 3 == 1 ? 300 : 1000;
        int first = 1, wrong = 0;
        struct stat st;
        long n, at;

        memset(seen, 0, sizeof(seen));
        sprintf(path, "/tmp/merged/d%d", d);
        fd = open(path, O_RDONLY | O_DIRECTORY);
        must(fd >= 0, path);
        for (i = 0; i < NAMES; i++) {
            sprintf(path, "/tmp/merged/d%d/n%d", d, i);
            want[i] = lstat(path, &st) == 0;
        }
        while ((n = syscall(SYS_getdents64, fd, b, size)) > 0) {
            for (at = 0; at < n;) {
                struct dirent *e = (void *)(b + at);
                int k;
                at += e->d_reclen;
                if (sscanf(e->d_name, "n%d", &k) == 1)
                    seen[k]++;
            }
            for (i = 0; first && i < NAMES; i++) {
                sprintf(path, "/tmp/merged/d%d/n%d", d, i);
                must(!want[i] || lchown(path, (uid_t)d + 1, 0) == 0, path);
            }
            first = 0;
        }
        row(n == 0, "end of a listing beside copies", d, errno);
        close(fd);
        for (i = 0; i < NAMES; i++)
            wrong += seen[i] != want[i];
        row(!wrong, "each name once beside copies", d, wrong);
    }
    t1 = now();
    /* rm -r: remove each name as it is listed, with small buffers */
    for (d = 0; d < 40; d++) {
        static char b[4096] __attribute__((aligned(8)));
        unsigned size = d % 3 == 0 ? 64 : d % 3 == 1 ? 300 : 4096;
        long n, at;
        int left;

        sprintf(path, "/tmp/merged/d%d", d);
        fd = open(path, O_RDONLY | O_DIRECTORY);
        must(fd >= 0, path);
        while ((n = syscall(SYS_getdents64, fd, b, size)) > 0) {
            for (at = 0; at < n;) {
                struct dirent *e = (void *)(b + at);
                at += e->d_reclen;
                if (e->d_name[0] == '.')
                    continue;
                removed++;
                row(unlinkat(fd, e->d_name, e->d_type == DT_DIR ? AT_REMOVEDIR : 0) == 0, "remove", d, errno);
            }
        }
        close(fd);
        left = list(path, 4096, 0);
        printf("rm -r of d%d with %u bytes left %d\n", d, size, left - 2);
    }
    t2 = now();
    printf("times: listings %.3f s, %d removals %.3f s\n", t1 - t0, removed, t2 - t1);
    row(umount("/tmp/merged") == 0, "unmount", errno, 0);
    printf("OLIST %s %s: %d rows, %d bad\n", bad ? "FAIL" : "OK", kind ? "ext2" : "tmpfs", rows, bad);
    if (getpid() == 1)
        reboot(RB_POWER_OFF);
    return bad != 0;
}
