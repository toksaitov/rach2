/*
 * path-heap.c: what 200 turns of each call that takes a path leave in the
 * kernel's heap, on each kind of path: path-heap 0|1|2, with an empty ext2 on
 * /dev/disk0.
 *
 * The number says who calls: root, another user, or root with no free
 * descriptor. A call that leaves 16 bytes a turn is made again on each path
 * alone, and at the end both volumes must unmount, which a count left on a
 * mount would refuse. mkdir and rmdir on ext2 are named too: each turn takes a
 * new block, and the cache of blocks grows until it has them all.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/xattr.h>
#include <unistd.h>
#define T 200

/** The bytes of the kernel's heap in use, after the time its frees may wait.
 * */
static long used(void)
{
    char l[300], n[64];
    unsigned long a, t, z, r = 0;
    FILE *h;
    usleep(150000);
    h = fopen("/proc/slabinfo", "r");
    while (fgets(l, 300, h))
        if (sscanf(l, "%63s %lu %lu %lu", n, &a, &t, &z) == 4 && !strncmp(n, "kmalloc-", 8))
            r += a * z;
    fclose(h);
    return (long)r;
}
static char longname[400], b[4096];
static struct stat st;
static int in, rootfd, bad, oks, fails;
/* clang-format off */
static const char *paths[] = {
    "/dev/null", "/dev", "/dev/none", "/dev/null/x", "/dev/null/", "/dev/pts/none",
    "/dev/../dev/zero", "/sys/devices/system/cpu/online", "/sys/kernel", "/sys/none",
    "/sys/devices/system/cpu/online/x", "/sys/devices/system/cpu/online/", "/sys/kernel/none/y",
    "/proc/self/stat", "/proc/self", "/proc/none", "/proc/self/stat/x", "/proc/self/fd/0",
    "/proc/self/fd/0/x", "/proc/self/exe", "/proc/sys/kernel/ostype", "/proc/self/ns/net",
    "/mnt/e", "/mnt/d", "/mnt/none", "/mnt/e/x", "/mnt/e/", "/mnt/link", "/mnt/link/x",
    "/mnt/loop", "/mnt/dang", "/mnt/zero", "/mnt/shut/x", "/mnt/syslink", "/tmp/e", "/tmp/d",
    "/tmp/none", "/tmp/e/x", "/tmp/e/", "/tmp/link", "/tmp/loop", "/tmp/dang", "/tmp/zero",
    "/tmp/shut/x", "/tmp/syslink", "/sbin/args", "/sbin/none", "/none", "", longname,
    (const char *)8, NULL};
/* clang-format on */

/** The files each path needs, where they are missing. */
static void make(void)
{
    static const char *const r[2] = {"/mnt", "/tmp"};
    int i;
    char p[64];
#define P(x) (snprintf(p, 64, "%s/%s", r[i], x), p)
    for (i = 0; i < 2; i++) {
        int fd = open(P("e"), O_RDWR | O_CREAT, 0644);
        if (fd >= 0)
            close(fd);
        mkdir(P("d"), 0755);
        mkdir(P("shut"), 0700);
        symlink("/dev/null", P("link"));
        symlink("/sys/kernel", P("syslink"));
        symlink("loop", P("loop"));
        symlink("/dang/ling", P("dang"));
        mknod(P("zero"), S_IFCHR | 0666, 0x105);
    }
}

/** Close a descriptor if there is one. */
static int cl(int fd)
{
    if (fd >= 0)
        close(fd);
    return fd;
}

/** Remove the name a call has made. */
static int un(int rc, const char *p)
{
    if (rc == 0) {
        int e = errno;
        unlink(p);
        errno = e;
    }
    return rc;
}
struct how {
    unsigned long long flags, mode, resolve;
};

/** openat2 with rules. */
static int o2(const char *p, int fl, int rs)
{
    struct how h = {0};
    h.flags = fl;
    h.resolve = rs;
    return cl(syscall(SYS_openat2, AT_FDCWD, p, &h, sizeof(h)));
}

/** Bind a socket to a path, or connect to it. */
static int sk(const char *p, int how)
{
    struct sockaddr_un u = {0};
    int s = socket(AF_UNIX, SOCK_STREAM, 0), rc;
    if (s < 0)
        return s;
    u.sun_family = AF_UNIX;
    if ((unsigned long)p < 4096 || strlen(p) > 100)
        p = "/mnt/none";
    strcpy(u.sun_path, p);
    rc = how ? connect(s, (void *)&u, sizeof(u)) : bind(s, (void *)&u, sizeof(u));
    close(s);
    return how ? rc : un(rc, p);
}

/** Make the files again after one was removed. */
static int again(int rc)
{
    if (rc == 0)
        make();
    return rc;
}
/* clang-format off */
#define CALLS(X) \
    X(open_r, cl(open(p, O_RDONLY | O_NONBLOCK))) \
    X(open_w, cl(open(p, O_WRONLY | O_NONBLOCK))) \
    X(open_trunc, cl(open(p, O_WRONLY | O_TRUNC))) \
    X(open_dir, cl(open(p, O_RDONLY | O_DIRECTORY))) \
    X(open_nofollow, cl(open(p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK))) \
    X(open_direct, cl(open(p, O_RDONLY | O_DIRECT))) \
    X(open_path, cl(open(p, O_PATH))) \
    X(open_path_nf, cl(open(p, O_PATH | O_NOFOLLOW))) \
    X(open_path_dir, cl(open(p, O_PATH | O_DIRECTORY))) \
    X(open_tmpfile, cl(open(p, O_TMPFILE | O_RDWR, 0600))) \
    X(open_noatime, cl(open(p, O_RDONLY | O_NOATIME))) \
    X(openat2, o2(p, O_RDONLY, 0)) \
    X(openat2_nolink, o2(p, O_RDONLY, 4)) \
    X(openat2_noxdev, o2(p, O_RDONLY, 1)) \
    X(openat2_nomagic, o2(p, O_RDONLY, 2)) \
    X(openat2_beneath, o2(p, O_RDONLY, 8)) \
    X(openat2_root, o2(p, O_RDONLY, 16)) \
    X(openat2_cached, o2(p, O_RDONLY, 32)) \
    X(openat2_path, o2(p, O_PATH, 4)) \
    X(stat, stat(p, &st)) \
    X(lstat, lstat(p, &st)) \
    X(statx, syscall(SYS_statx, AT_FDCWD, p, 0, 0xfff, b)) \
    X(access, access(p, R_OK)) \
    X(access_w, access(p, W_OK)) \
    X(faccessat2, syscall(SYS_faccessat2, AT_FDCWD, p, X_OK, 0x200)) \
    X(readlink, readlink(p, b, 64)) \
    X(readlink_efault, readlink(p, (char *)8, 64)) \
    X(stat_efault, syscall(SYS_statx, AT_FDCWD, p, 0, 0xfff, 8)) \
    X(chdir, chdir(p)) \
    X(chroot, ({ int rc = chroot(p); if (rc == 0) { fchdir(rootfd); chroot("."); } rc; })) \
    X(statfs, syscall(sizeof(long) == 8 ? 137 : 99, p, b)) \
    X(getxattr, getxattr(p, "user.a", b, 64)) \
    X(lgetxattr, lgetxattr(p, "security.capability", b, 64)) \
    X(listxattr, listxattr(p, b, 64)) \
    X(setxattr, setxattr(p, "user.a", "x", 1, 0)) \
    X(removexattr, removexattr(p, "user.a")) \
    X(chmod, ({ int rc = -1; if ((unsigned long)p < 4096 || strncmp(p, "/dev", \
        4)) rc = chmod(p, 0755); else rc = chmod(p, strcmp(p, "/dev") ? 0666 : 0755); rc; })) \
    X(chown, chown(p, -1, -1)) \
    X(lchown, lchown(p, 0, 0)) \
    X(utimensat, utimensat(AT_FDCWD, p, NULL, 0)) \
    X(utimensat_nf, utimensat(AT_FDCWD, p, NULL, AT_SYMLINK_NOFOLLOW)) \
    X(truncate, truncate(p, 0)) \
    X(inotify, ({ int w = inotify_add_watch(in, p, IN_MODIFY); \
        if (w >= 0) inotify_rm_watch(in, w); while (read(in, b, 4096) > 0); w; })) \
    X(handle, ({ int id; *(unsigned *)b = 128; \
        syscall(SYS_name_to_handle_at, AT_FDCWD, p, b, &id, 0); })) \
    X(execve, ({ char *n[1] = {0}; (unsigned long)p > 4096 && !strcmp(p, \
        "/proc/self/exe") ? -1 : execve(p, n, n); })) \
    X(swapoff, syscall(SYS_swapoff, p)) \
    X(bind_unix, sk(p, 0)) \
    X(connect_unix, sk(p, 1)) \
    X(open_tree, cl(syscall(428, AT_FDCWD, p, 0x80000))) \
    X(open_tree_clone, cl(syscall(428, AT_FDCWD, p, 0x80001))) \
    X(fspick, cl(syscall(433, AT_FDCWD, p, 1))) \
    X(mount_from, ({ int rc = mount(p, "/tmp/mp", NULL, MS_BIND, NULL); \
        if (rc == 0) umount2("/tmp/mp", 0); rc; })) \
    X(mount_file, ({ int rc = mount(p, "/tmp/mf", NULL, MS_BIND, NULL); \
        if (rc == 0) umount2("/tmp/mf", 0); rc; })) \
    X(mount_dev, mount(p, "/tmp/mp", "ext2", 0, NULL)) \
    X(mount_on, ({ int rc = mount("/tmp/mf", p, NULL, MS_BIND, NULL); \
        if (rc == 0) umount2(p, 2); rc; })) \
    X(umount, ({ (unsigned long)p < 4096 || !strcmp(p, "/dev") ? -1 : umount2(p, 8); })) \
    X(create, ({ int new = lstat(p, &st), fd = open(p, O_RDWR | O_CREAT | O_NONBLOCK, 0600); \
        if (fd >= 0) { close(fd); if (new) unlink(p); } fd; })) \
    X(create_excl, un(cl(open(p, O_RDWR | O_CREAT | O_EXCL, 0600)) < 0 ? -1 : 0, p)) \
    X(mkdir, ({ int rc = mkdir(p, 0755); if (rc == 0) rmdir(p); rc; })) \
    X(symlink, un(symlink("x", p), p)) \
    X(mknod, un(mknod(p, S_IFIFO | 0600, 0), p)) \
    X(mknod_chr, un(mknod(p, S_IFCHR | 0600, 0x103), p)) \
    X(link_from, un(link(p, "/mnt/t"), "/mnt/t")) \
    X(link_from_tmp, un(link(p, "/tmp/t"), "/tmp/t")) \
    X(link_follow, un(linkat(AT_FDCWD, p, AT_FDCWD, "/mnt/t", AT_SYMLINK_FOLLOW), "/mnt/t")) \
    X(link_to, un(link("/mnt/e", p), p)) \
    X(link_to_tmp, un(link("/tmp/e", p), p)) \
    X(rename_from, ({ int rc = rename(p, "/mnt/t"); if (rc == 0) rename("/mnt/t", p); rc; })) \
    X(rename_from_tmp, ({ int rc = rename(p, "/tmp/t"); if (rc == 0) rename("/tmp/t", p); rc; })) \
    X(rename_to, again(rename("/mnt/e", p))) \
    X(rename_to_tmp, again(rename("/tmp/e", p))) \
    X(rename_noreplace, ({ int rc = syscall(SYS_renameat2, AT_FDCWD, "/mnt/e", AT_FDCWD, p, 1); \
        if (rc == 0) rename(p, "/mnt/e"); rc; })) \
    X(rename_exchange, syscall(SYS_renameat2, AT_FDCWD, "/tmp/d", AT_FDCWD, p, 2)) \
    X(rename_self, rename(p, p)) \
    X(rmdir, again(rmdir(p))) \
    X(unlink, ({ (unsigned long)p > 4096 && !strncmp(p, "/dev", 4) && strcmp(p, "/dev/none") ? unlink("/dev/none/z") : again(unlink(p)); }))
/* clang-format on */
#define X(n, e)                      \
    static long f_##n(const char *p) \
    {                                \
        return (long)(e);            \
    }
CALLS(X)
#undef X
#define X(n, e) {#n, f_##n},
static const struct {
    const char *name;
    long (*f)(const char *);
} calls[] = {CALLS(X)};
static const char *const as[3] = {"root", "user", "full"};
static int user;

/** T turns of call `c` on `p`: as root, as another user, or with no free
 * descriptor. */
static void turns(int c, const char *p, int who)
{
    struct rlimit o, l;
    int i;
    getrlimit(RLIMIT_NOFILE, &o);
    l = o;
    l.rlim_cur = 0;
    if (who == 1)
        seteuid(65534);
    if (who == 2)
        setrlimit(RLIMIT_NOFILE, &l);
    for (i = 0; i < T; i++) {
        if (calls[c].f(p) >= 0)
            oks++;
        else
            fails++;
    }
    if (who == 1)
        seteuid(0);
    if (who == 2)
        setrlimit(RLIMIT_NOFILE, &o);
    chdir("/");
}

/** Each call on all paths, then on each path alone where bytes are missing. */
int main(int argc, char **argv)
{
    int c, i, who;
    long a, d;
    (void)user;
    setvbuf(stdout, NULL, _IOLBF, 0);
    mount("/dev/disk0", "/mnt", "ext2", 0, NULL);
    mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
    chmod("/mnt", 0777);
    chmod("/tmp", 0777);
    memset(longname, 'n', 300);
    longname[0] = '/';
    umask(0);
    make();
    mkdir("/tmp/mp", 0755);
    cl(open("/tmp/mf", O_CREAT | O_RDWR, 0644));
    in = inotify_init1(IN_NONBLOCK);
    rootfd = open("/", O_RDONLY | O_DIRECTORY);
    for (who = atoi(argv[1]); who < atoi(argv[1]) + 1; who++)
        for (c = 0; c < (int)(sizeof(calls) / sizeof(calls[0])); c++) {
            for (i = 0; i == 0 || paths[i]; i++)
                calls[c].f(paths[i]);
            chdir("/");
            oks = fails = 0;
            a = used();
            for (i = 0; paths[i]; i++)
                turns(c, paths[i], who);
            d = used() - a;
            if (c % 12 == 0 || d > T * 16)
                printf("path-heap: %s %-18s %8ld bytes, %d done, %d refused %s\n", as[who],
                       calls[c].name, d, oks, fails, d > T * 16 ? "MORE" : "");
            if (d > T * 16)
                for (i = 0; paths[i]; i++) {
                    a = used();
                    turns(c, paths[i], who);
                    d = used() - a;
                    if (d > T * 16) {
                        bad++;
                        printf("path-heap: %s %s %s %ld bytes LOST\n", as[who], calls[c].name,
                               (unsigned long)paths[i] < 4096             ? "a bad address"
                               : paths[i][1] == 'n' && paths[i][2] == 'n' ? "a long name"
                                                                          : paths[i],
                               d);
                    }
                }
        }
    close(in);
    close(rootfd);
    if (umount("/mnt")) {
        bad++;
        printf("path-heap: umount /mnt: %s\n", strerror(errno));
    }
    if (umount("/tmp")) {
        bad++;
        printf("path-heap: umount /tmp: %s\n", strerror(errno));
    }
    printf("path-heap: %d calls, %d paths: %s\n", c, i, bad ? "LOST" : "OK");
    return bad != 0;
}
