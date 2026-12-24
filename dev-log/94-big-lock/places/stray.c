/*
 * stray.c: process 1 whose threads walk to files on and beside /k, on which
 * another mounts and unmounts a KRFFS volume without end. Words: secs=N, and
 * `change` for the calls that change names and attributes, `dirs` for those on
 * directories and watches or `opens`, in place of those that read.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <sys/inotify.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
static char line[4096], first[160];
static volatile int stop;
static double secs = 3;
static volatile unsigned long mounts, busy, on, off, made, wrong;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void bad(const char *w, long v) { if (__sync_fetch_and_add(&wrong, 1) == 0) snprintf(first, sizeof(first), "first: %s %ld", w, v); }
#define INC(x) __sync_fetch_and_add(&x, 1)
static void see(const char *p)
{
    struct stat st;
    if (stat(p, &st)) { if (errno != ENOENT) bad(p, errno); else INC(off); }
    else if (st.st_size == 7) INC(on);
    else if (st.st_size == 3) INC(off);
    else bad("size", st.st_size);
}
static int change;
static const char allowed[] = {ENOENT, EEXIST, EPERM, EXDEV, ENOTDIR, EISDIR, ENOTEMPTY, EBUSY, EADDRINUSE, ECONNREFUSED, 0};
static volatile unsigned long done;
/* Every call that changes a name or its attributes, on names of the thread's own on /k and on the file all read. */
static void changes(int k)
{
    char d[64], e[64], l[64]; struct timespec t[2] = {{1, 0}, {2, 0}}; struct sockaddr_un u; int s;
    snprintf(d, 64, "../../k/m%d", k); snprintf(e, 64, "../../k/r%d", k); snprintf(l, 64, "/k/d/l%d", k);
#define DO(x, a, b, c) do { usleep(rand() % 800); if ((x) && !strchr(allowed, errno)) bad(#x, errno); else INC(done); } while (0)
    DO(mkdir(d, 0700), EEXIST, 0, 0); DO(chmod(d, 0750), 0, 0, 0); DO(chown(d, 3, 4), 0, 0, 0); DO(utimensat(AT_FDCWD, d, t, 0), 0, 0, 0);
    DO(rename(d, e), EPERM, EEXIST, ENOTEMPTY); DO(rmdir(e), EBUSY, ENOTEMPTY, 0); DO(rmdir(d), EBUSY, 0, 0);
    DO(mknod(l, S_IFREG | 0600, 0), EEXIST, 0, 0); DO(truncate(l, 100), 0, 0, 0); DO(link(l, d), EPERM, EEXIST, EXDEV); DO(symlink("x", d), EPERM, EEXIST, 0);
    DO(unlink(d), EISDIR, EPERM, 0); DO(unlink(l), 0, 0, 0); DO(chmod("../../k/d/f", 0644), 0, 0, 0); DO(chmod("/k/d/f", 0644), 0, 0, 0);
    memset(&u, 0, sizeof(u)); u.sun_family = AF_UNIX; strcpy(u.sun_path, d); s = socket(AF_UNIX, SOCK_DGRAM, 0);
    DO(bind(s, (void *)&u, sizeof(u)), EADDRINUSE, EPERM, 0); DO(connect(s, (void *)&u, sizeof(u)), ECONNREFUSED, 0, 0); close(s); DO(unlink(d), EISDIR, EPERM, 0);
}
static int dirs;
/* The calls that take a directory or a watch, in a thread with directories of its own. */
static void places(int k, int root, int in)
{
    char cwd[128], link[64]; int f, w;
    const char *d = k & 1 ? "../../k/d" : "/k/d";
#define AT(x, name, p) do { const char *at_ = p; (void)at_; usleep(rand() % 800); if (x) { if (errno != ENOENT) bad(#x, errno); } else { INC(done); see(name); if (p) { if (!getcwd(cwd, 128) || strcmp(cwd, p)) bad("getcwd", errno); } } if (p && chdir("/t/a")) bad("back", errno); } while (0)
    AT(chdir(d), "f", "/k/d");
    f = open(d, O_PATH | O_DIRECTORY); if (f < 0 && errno != ENOENT) bad("open", errno);
    if (f >= 0) { AT(fchdir(f), "f", "/k/d"); close(f); }
    AT(chroot(d), "/f", 0); if (fchdir(root) || chroot(".") || chdir("/t/a")) bad("up", errno);
    w = inotify_add_watch(in, k & 1 ? "../../k/d/f" : "/k/d/f", IN_MODIFY); if (w < 0 && errno != ENOENT) bad("watch", errno); else if (w >= 0) { INC(done); inotify_rm_watch(in, w); }
    f = open("/k/d/f", O_PATH); snprintf(link, 64, "/proc/self/fd/%d", f);
    if (f >= 0) { w = inotify_add_watch(in, link, IN_MODIFY); if (w < 0) bad("watch fd", errno); else { INC(done); inotify_rm_watch(in, w); } close(f); }
}
static int opens;
struct how { unsigned long long flags, mode, resolve; };
static int o2(int dir, const char *n, int flags, int mode, int resolve) { struct how h = {flags, mode, resolve}; return syscall(437, dir, n, &h, sizeof(h)); }
/* The file `f` of /k/d/f, of ext2 or of the KRFFS, read whole; closes it. */
static void whole(const char *w, int f, int reads)
{
    char b[64]; struct stat st; ssize_t r;
    if (f < 0) { if (errno != ENOENT) bad(w, errno); return; }
    INC(done);
    if (fstat(f, &st) || (st.st_size != 7 && st.st_size != 3)) bad(w, st.st_size);
    if (reads) { r = read(f, b, sizeof(b)); if (r == 7 ? memcmp(b, "krffs!\n", 7) : r != 3 || memcmp(b, "ab\n", 3)) bad(w, r); if (r != st.st_size) bad("other file", r); }
    close(f);
}
/* Every way to open a file of /k, by a name, by a directory of it and by a descriptor's link. */
static void openers(int k, int root)
{
    char link[64], n[64]; int f, d, g;
#define PAUSE usleep(rand() % 500)
    PAUSE; whole("open", open(k & 1 ? "../../k/d/f" : "/k/d/f", O_RDONLY), 1);
    PAUSE; whole("open rw", open("/k/d/f", O_RDWR), 1);
    PAUSE; whole("open creat", open("../../k/d/f", O_RDWR | O_CREAT, 0600), 1);
    PAUSE; whole("beneath", o2(root, "k/d/f", O_RDONLY, 0, 8), 1);
    PAUSE; whole("in root", o2(root, "/k/d/../d/f", O_RDWR, 0, 16), 1);
    PAUSE; whole("path", open("/k/d/f", O_PATH), 0);
    PAUSE; whole("tree", syscall(428, AT_FDCWD, "/k/d/f", 0), 0);
    PAUSE; f = open("/k/d/f", rand() & 1 ? O_PATH : O_RDONLY); snprintf(link, 64, "/proc/self/fd/%d", f);
    if (f >= 0) { PAUSE; whole("link", open(link, O_RDONLY), 1); whole("link rw", open(link, O_RDWR), 1); whole("link path", open(link, O_PATH), 0); whole("tree fd", syscall(428, f, "", 0x1000), 0); close(f); }
    PAUSE; d = open(k & 1 ? "../../k/d" : "/k/d", rand() & 1 ? O_PATH | O_DIRECTORY : O_RDONLY | O_DIRECTORY);
    if (d < 0) { if (errno != ENOENT) bad("dir", errno); return; }
    PAUSE; whole("at", openat(d, "f", O_RDONLY), 1); whole("at up", openat(d, "../d/f", O_RDWR), 1); whole("at beneath", o2(d, "f", O_RDONLY, 0, 8), 1);
    snprintf(n, 64, "n%d", k);
    PAUSE; g = openat(d, n, O_CREAT | O_EXCL | O_RDWR, 0600); if (g < 0) bad("new", errno); else { INC(done); if (write(g, "x", 1) != 1) bad("new write", errno); close(g); }
    PAUSE; g = o2(d, n, O_CREAT | O_TRUNC | O_WRONLY, 0600, 8); if (g < 0) bad("cut", errno); else { struct stat st; INC(done); if (fstat(g, &st) || st.st_size) bad("cut size", st.st_size); close(g); }
    if (unlinkat(d, n, 0)) bad("unlink new", errno);
    PAUSE; g = openat(d, "p", O_RDWR | O_NONBLOCK); if (g < 0) bad("fifo", errno); else { char c = 0; if (write(g, "z", 1) != 1 || read(g, &c, 1) != 1) { if (errno != EAGAIN) bad("fifo", errno); } INC(done); close(g); }
    PAUSE; g = openat(d, ".", O_TMPFILE | O_RDWR, 0600); if (g < 0 && errno != EOPNOTSUPP) bad("tmpfile", errno); close(g);
    close(d);
}
static void *walk(void *a)
{
    int k = (int)(uintptr_t)a, f;
    char b[64], n[64];
    snprintf(n, sizeof(n), "../../k/new%d", k);
    int root = open("/", O_PATH), in = inotify_init();
    if (dirs && unshare(CLONE_FS)) bad("unshare", errno);
    while (!stop) {
        if (dirs) { usleep(rand() % 2000); places(k, root, in); continue; }
        if (opens) { usleep(rand() % 1000); openers(k, root); continue; }
        usleep(1000 + rand() % 3000);
        see(k & 1 ? "../../k/d/f" : "/t/a/../../k/d/f");
        see("/proc/self/root/k/d/f");
        if (access(k & 1 ? "../../k/d/f" : "/k/d/f", R_OK) && errno != ENOENT) bad("access", errno);
        { struct statfs fs; if (statfs("../../k", &fs)) bad("statfs", errno); else if (fs.f_type == 0) bad("statfs type", 0); }
        if (readlink("../../k/d/f", b, sizeof(b)) >= 0 || (errno != EINVAL && errno != ENOENT)) bad("readlink", errno);
        f = open("../../k/d/f", O_RDONLY);
        if (f >= 0) {
            ssize_t r = read(f, b, sizeof(b));
            if (r == 7 ? memcmp(b, "krffs!\n", 7) : r != 3 || memcmp(b, "ab\n", 3)) bad("read", r);
            close(f);
        } else if (errno != ENOENT) bad("open", errno);
        if (change) changes(k);
        f = open(n, O_CREAT | O_EXCL | O_WRONLY, 0600);
        if (f >= 0) { INC(made); close(f); if (unlink(n) && errno != ENOENT) bad("unlink", errno); }
        else if (errno != EEXIST) bad("create", errno);
    }
    return 0;
}
int main(void)
{
    pthread_t th[2];
    int f, i;
    double t;
    mount("proc", "/proc", "proc", 0, 0); mount("dev", "/dev", "devtmpfs", 0, 0);
    f = open("/proc/cmdline", O_RDONLY); if (f >= 0) { read(f, line, sizeof(line) - 1); close(f); }
    if (strstr(line, "secs=")) secs = atof(strstr(line, "secs=") + 5);
    change = !!strstr(line, "change"); dirs = !!strstr(line, "dirs"); opens = !!strstr(line, "opens");
    f = open("/out", O_WRONLY | O_CREAT | O_TRUNC, 0644); dup2(f, 1); dup2(f, 2);
    mkdir("/t/a", 0755); mkdir("/k", 0755); mkdir("/k/d", 0755);
    f = open("/k/d/f", O_WRONLY | O_CREAT, 0644); write(f, "ab\n", 3); close(f); mkfifo("/k/d/p", 0600);
    if (mount("/dev/disk1", "/k", "krffs", 0, "")) printf("mount %d\n", errno);
    mkdir("/k/d", 0755); f = open("/k/d/f", O_WRONLY | O_CREAT, 0644); if (write(f, "krffs!\n", 7) != 7) printf("write %d\n", errno); close(f); if (mkfifo("/k/d/p", 0600)) printf("mkfifo %d\n", errno);
    if (umount("/k")) printf("umount %d\n", errno);
    if (chdir("/t/a")) printf("chdir %d\n", errno);
    for (i = 0; i < 2; i++) pthread_create(&th[i], 0, walk, (void *)(uintptr_t)i);
    for (t = now() + secs; now() < t;) {
        if (mount("/dev/disk1", "/k", "krffs", 0, "")) { bad("mount", errno); break; }
        mounts++;
        usleep(300);
        while (umount("/k")) { if (errno != EBUSY) { bad("umount", errno); break; } busy++; if (now() > t + 5) break; usleep(50); }
        usleep(300);
    }
    stop = 1;
    for (i = 0; i < 2; i++) pthread_join(th[i], 0);
    printf("stray: mounts=%lu busy=%lu on=%lu off=%lu made=%lu done=%lu wrong=%lu %s\nend\n", mounts, busy, on, off, made, done, wrong, first);
    fflush(stdout); sync();
    reboot(RB_POWER_OFF);
    return 0;
}
