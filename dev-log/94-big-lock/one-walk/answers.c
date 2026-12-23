/*
 * answers.c: what 15 calls by path answer for each path of /sys, /dev and /proc
 * and of a tree made on a tmpfs and on an ext2 volume, with 13 ends each, as
 * root and as a user. A guest's process 1; the answers go to the volume, a line
 * for each path, so that a sort and diff compare two kernels.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static FILE *out;
static long asked, uneven;
static const char *const ends[] = {"",       "/",      "/.",       "/..",       "//",
                                   "/none",  "/none/", "/none/x",  "/./",       "/../",
                                   "/../.",  "/.//.",  "/../none"};

/** A word that tells the answer of a stat: the error, or a hash of the file's
 * mode, owners and device, and of its inode's number with `inos`. */
static int st_word(int rc, const struct stat *st, int inos)
{
    unsigned h = 2166136261u;

    if (rc != 0)
        return -errno;
    h = (h ^ st->st_mode) * 16777619u;
    h = (h ^ st->st_uid) * 16777619u;
    h = (h ^ st->st_gid) * 16777619u;
    h = (h ^ (unsigned)st->st_rdev) * 16777619u;
    if (inos)
        h = (h ^ (unsigned)st->st_ino) * 16777619u;
    return (int)(h >> 1);
}

/** The answers for the path `p` from the directory `at` in `r`. `inos` is 0 on
 * a type that numbers its inodes as they come, where nothing is opened. */
static void ask(int at, const char *p, int inos, int *r)
{
    struct stat st;
    char buf[4096];
    int fd, i, n = 0, k;
    static const int how[] = {O_PATH, O_PATH | O_NOFOLLOW, O_PATH | O_DIRECTORY,
                              O_PATH | O_DIRECTORY | O_NOFOLLOW};
    static const int acc[] = {F_OK, R_OK, W_OK, X_OK, R_OK | X_OK};

    r[n++] = st_word(fstatat(at, p, &st, 0), &st, inos);
    r[n++] = st_word(fstatat(at, p, &st, AT_SYMLINK_NOFOLLOW), &st, inos);
    for (i = 0; i < 5; i++)
        r[n++] = faccessat(at, p, acc[i], 0) ? -errno : 0;
    k = readlinkat(at, p, buf, sizeof(buf));
    if (k < 0) {
        r[n++] = -errno;
    } else {
        unsigned h = 2166136261u;
        for (i = 0; i < k; i++)
            h = (h ^ (unsigned char)buf[i]) * 16777619u;
        r[n++] = (int)(h >> 1);
    }
    for (i = 0; i < 4; i++) {
        fd = openat(at, p, how[i] | O_CLOEXEC);
        if (fd < 0) {
            r[n++] = -errno;
            continue;
        }
        r[n++] = st_word(fstat(fd, &st), &st, inos);
        close(fd);
    }
    if (inos) {
        for (i = 0; i < 2; i++) {
            fd = openat(at, p, (i ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NONBLOCK);
            r[n++] = fd < 0 ? -errno : st_word(fstat(fd, &st), &st, inos);
            if (fd >= 0)
                close(fd);
        }
        r[n++] = mkdirat(at, p, 0700) ? -errno : unlinkat(at, p, AT_REMOVEDIR) ? -errno : 1;
    }
    while (n < 16)
        r[n++] = 0;
    asked += 15;
}

/** Write the answers for `p` with each end, asked twice, the second time from
 * the name cache, and note a pair that differs. */
static void about(int at, const char *who, const char *p, int inos)
{
    char full[4096];
    int a[16], b[16];
    unsigned e, i;

    for (e = 0; e < sizeof(ends) / sizeof(ends[0]); e++) {
        snprintf(full, sizeof(full), "%s%s", p, ends[e]);
        ask(at, full, inos, a);
        ask(at, full, inos, b);
        if (memcmp(a, b, sizeof(a)) != 0) {
            uneven++;
            fprintf(out, "U %s %s\n", who, full);
        }
        fprintf(out, "A %s %s", who, full);
        for (i = 0; i < 15; i++)
            fprintf(out, " %d", b[i]);
        fputc('\n', out);
    }
}

static int left; /* the paths `tree` may still ask about */

/** The answers for `root` and all below it to `depth`, while `left` lasts. */
static void tree(int at, const char *who, const char *root, int depth, int inos)
{
    DIR *d;
    struct dirent *de;
    char *names[4096];
    char p[4096];
    struct stat st;
    int n = 0, i;

    if (left-- <= 0)
        return;
    about(at, who, root, inos);
    if (fstatat(at, root, &st, AT_SYMLINK_NOFOLLOW) || !S_ISDIR(st.st_mode) || depth == 0)
        return;
    i = openat(at, root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    d = i < 0 ? NULL : fdopendir(i);
    if (!d)
        return;
    while ((de = readdir(d)) != NULL && n < 4096)
        if (strcmp(de->d_name, ".") && strcmp(de->d_name, ".."))
            names[n++] = strdup(de->d_name);
    closedir(d);
    for (i = 0; i < n; i++) {
        snprintf(p, sizeof(p), "%s/%s", root, names[i]);
        tree(at, who, p, depth - 1, inos);
        free(names[i]);
    }
}

/** Make the file `p` with a mode and an owner. */
static void put(const char *p, int mode, int uid)
{
    int fd = open(p, O_CREAT | O_WRONLY, 0600);

    if (fd < 0 || fchmod(fd, mode) || fchown(fd, uid, uid))
        printf("answers: put %s: %d\n", p, errno);
    close(fd);
}

/** Make the directory `p` with a mode and an owner. */
static void dir(const char *p, int mode, int uid)
{
    if (mkdir(p, 0700) || chmod(p, mode) || chown(p, uid, uid))
        printf("answers: dir %s: %d\n", p, errno);
}

/** Make the link `p` to the text `to` with an owner. */
static void link_to(const char *to, const char *p, int uid)
{
    if (symlink(to, p) || lchown(p, uid, uid))
        printf("answers: link %s: %d\n", p, errno);
}

/** Make the tree at `root`: shut, listed and sticky directories, links of every
 * kind, a mount, and binds of a directory, a file and /sys. */
static void make(const char *root)
{
    char abs[256];
    int i;

    if (chdir(root))
        printf("answers: chdir %s: %d\n", root, errno);
    chmod(".", 0755);
    dir("d", 0755, 0);
    dir("d/e", 0755, 1000);
    dir("d/e/f", 0755, 0);
    put("d/e/f/file", 0644, 0);
    put("d/e/f/own", 0600, 1000);
    put("d/e/f/none", 0000, 0);
    put("d/run", 0755, 0);
    dir("shut", 0700, 0);
    put("shut/in", 0644, 0);
    dir("shut/sub", 0755, 0);
    put("shut/sub/x", 0644, 1000);
    dir("list", 0744, 0);
    put("list/in", 0644, 0);
    dir("pass", 0711, 0);
    put("pass/in", 0644, 0);
    dir("sticky", 01777, 0);
    link_to("../d", "sticky/byroot", 0);
    link_to("../d", "sticky/byuser", 1000);
    link_to("../d", "sticky/byother", 1001);
    link_to("d/e", "ldir", 0);
    link_to("d/e/f/file", "lfile", 0);
    link_to("nowhere", "lnone", 0);
    link_to("nowhere/at/all", "lnone2", 0);
    link_to("shut/in", "lshut", 0);
    link_to("loop2", "loop1", 0);
    link_to("loop1", "loop2", 0);
    link_to(".", "ldot", 0);
    link_to("..", "lup", 0);
    link_to("ldir/", "lslash", 0);
    link_to("lfile/", "lfslash", 0);
    link_to("/", "lroot", 0);
    link_to("/proc/self/fd", "lproc", 0);
    link_to("/dev/null", "lnull", 0);
    snprintf(abs, sizeof(abs), "%s/ldir/f", root);
    link_to(abs, "labs", 0);
    dir("m", 0755, 0);
    put("m/under", 0644, 0);
    if (mount("none", "m", "tmpfs", 0, "size=1m"))
        printf("answers: tmpfs: %d\n", errno);
    chmod("m", 0755);
    dir("m/over", 0755, 0);
    put("m/over/file", 0644, 0);
    link_to("../d", "m/lout", 0);
    dir("b", 0755, 0);
    if (mount("d", "b", NULL, MS_BIND, NULL))
        printf("answers: bind: %d\n", errno);
    put("fb", 0600, 0);
    if (mount("d/run", "fb", NULL, MS_BIND, NULL))
        printf("answers: bind of a file: %d\n", errno);
    dir("s", 0755, 0);
    if (mount("/sys", "s", NULL, MS_BIND, NULL))
        printf("answers: bind of sys: %d\n", errno);
    memset(abs, 'n', 255);
    abs[255] = '\0';
    put(abs, 0644, 0);
    for (i = 0; i < 3; i++)
        if (stat(abs, &(struct stat){0}))
            printf("answers: long: %d\n", errno);
}

/** All answers for the caller, whom `who` names. */
static void all(const char *who)
{
    static const char *const trees[] = {"/mnt/t", "/mnt/e/w"};
    char name[300];
    int i, fd;

    left = 1 << 30;
    for (i = 0; i < 2; i++) {
        tree(AT_FDCWD, who, trees[i], 3, 1);
        fd = open(trees[i], O_PATH | O_DIRECTORY);
        about(fd, "at", "d", 1);
        about(fd, "at", "ldir/f/file", 1);
        about(fd, "at", "./d//e/../e/f", 1);
        about(fd, "at", "m/../m/over", 1);
        about(fd, "at", "b/e/../../b/run", 1);
        about(fd, "at", "", 1);
        memset(name, 'n', 256);
        name[256] = '\0';
        about(fd, "at", name, 1);
        close(fd);
        if (chdir(trees[i]) == 0) {
            tree(AT_FDCWD, "cwd", "d", 4, 1);
            tree(AT_FDCWD, "cwd", "m", 4, 1);
            tree(AT_FDCWD, "cwd", "..", 0, 1);
            tree(AT_FDCWD, "cwd", ".", 1, 1);
        }
    }
    fflush(out);
    chdir("/");
    left = 1500;
    tree(AT_FDCWD, who, "/sys", 9, 0);
    left = 400;
    tree(AT_FDCWD, who, "/sys/class", 3, 0);
    left = 400;
    tree(AT_FDCWD, who, "/sys/block", 3, 0);
    left = 600;
    tree(AT_FDCWD, who, "/dev", 4, 0);
    left = 200;
    tree(AT_FDCWD, who, "/mnt/t/s", 2, 0);
    left = 300;
    tree(AT_FDCWD, who, "/proc/sys", 5, 0);
    left = 150;
    tree(AT_FDCWD, who, "/proc/self", 2, 0);
    left = 60;
    tree(AT_FDCWD, who, "/proc/1", 1, 0);
    if (chdir("/sys/class") == 0) {
        left = 200;
        tree(AT_FDCWD, "cwd", ".", 2, 0);
        left = 5;
        tree(AT_FDCWD, "cwd", "..", 0, 0);
    }
    chdir("/");
    fflush(out);
}

int main(void)
{
    pid_t p;
    int s;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (getpid() != 1)
        return 1;
    mkdir("/dev", 0755);
    mkdir("/sys", 0755);
    mkdir("/proc", 0755);
    if (mount("none", "/dev", "devtmpfs", 0, NULL) || mount("none", "/sys", "sysfs", 0, NULL) ||
        mount("none", "/proc", "proc", 0, NULL))
        printf("answers: tables: %d\n", errno);
    mkdir("/mnt/t", 0755);
    mkdir("/mnt/e", 0755);
    if (mount("/dev/vda", "/mnt/e", "ext2", 0, NULL) && mount("/dev/disk0", "/mnt/e", "ext2", 0, NULL))
        printf("answers: ext2: %d\n", errno);
    if (mount("none", "/mnt/t", "tmpfs", 0, NULL))
        printf("answers: tmpfs: %d\n", errno);
    chmod("/mnt/e", 0755);
    mkdir("/mnt/e/w", 0755);
    make("/mnt/t");
    make("/mnt/e/w");
    chdir("/");
    out = fopen("/mnt/e/out", "w");
    if (!out)
        printf("answers: out: %d\n", errno);
    all("root");
    p = fork();
    if (p == 0) {
        asked = uneven = 0;
        if (setgid(1000) || setuid(1000))
            printf("answers: setuid: %d\n", errno);
        all("user");
        fclose(out);
        printf("answers: user: asked %ld, uneven %ld\n", asked, uneven);
        _exit(0);
    }
    waitpid(p, &s, 0);
    fclose(out);
    printf("answers: done: asked %ld, uneven %ld, user %x\n", asked, uneven, s);
    chdir("/");
    sync();
    reboot(RB_POWER_OFF);
    for (;;)
        pause();
}
