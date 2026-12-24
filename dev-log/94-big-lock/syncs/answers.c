/*
 * answers: what sync, syncfs, sync_file_range, fsync and fdatasync answer for
 * each kind of descriptor, for odd arguments, on a volume that fails, and what
 * a remount of it answers, for a comparison of two kernels. Run as init.
 */
#define _GNU_SOURCE
#include "../last-places/crew.h"
#include "vol.h"
#include <sys/epoll.h>
#include <sys/eventfd.h>

static void say(const char *what, const char *call, long rc)
{
    int e = rc < 0 ? errno : 0;
    printf("answers: %-24s %-28s %ld %s\n", what, call, rc < 0 ? -1L : rc, e ? strerror(e) : "");
}
static void all(const char *what, int fd)
{
    static const struct { long off, len; unsigned flags; } r[] = {
        {0, 0, 0}, {0, 0, 7}, {0, 0, 8}, {-1, 0, 2}, {0, -1, 2}, {4096, 100, 2}, {1 << 30, 1 << 30, 1}, {5, 5, 4},
    };
    char name[64];
    unsigned i;
    say(what, "syncfs", syncfs(fd));
    say(what, "fsync", fsync(fd));
    say(what, "fdatasync", fdatasync(fd));
    for (i = 0; i < sizeof(r) / sizeof(r[0]); i++) {
        snprintf(name, sizeof(name), "sync_file_range %ld %ld %u", r[i].off, r[i].len, r[i].flags);
        say(what, name, sync_file_range(fd, r[i].off, r[i].len, r[i].flags));
    }
    say(what, "the largest range", sync_file_range(fd, 0x7fffffffffffffffLL, 1, 2));
    say(what, "syncfs again", syncfs(fd));
}
static void path(const char *p, int flags)
{
    char what[64];
    int fd = open(p, flags | O_CLOEXEC, 0644);
    snprintf(what, sizeof(what), "%s %x", p, flags & ~O_CLOEXEC & 0xffffff);
    if (fd < 0) { say(what, "open", -1); return; }
    all(what, fd);
    close(fd);
}
/* The line of /proc/mounts for `at`, without the device. */
static void mounted(const char *at)
{
    static char b[8192];
    char key[32], *w, *e;
    slurp("/proc/mounts", b, sizeof(b));
    snprintf(key, sizeof(key), " %s ", at);
    if ((w = strstr(b, key)) == NULL) { printf("answers: %s is not mounted\n", at); return; }
    if ((e = strchr(w, '\n'))) *e = 0;
    printf("answers:%s\n", w);
}
static void failure(const char *type, int disk)
{
    static char b[65536];
    struct vol v;
    int f, g, d, fresh;
    vol_make(&v, disk, type);
    f = open("/l/f", O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    g = open("/l/g", O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    d = open("/l", O_RDONLY | O_CLOEXEC);
    must("write", write(g, b, 4096));
    sync();
    mounted("/l");
    say(type, "write", write(f, b, sizeof(b)));
    vol_fill();
    say(type, "pwrite past it", pwrite(f, b, sizeof(b), 1 << 20) > 0 ? 1 : -1);
    say(type, "fsync of the file", fsync(f)); say(type, "again", fsync(f));
    say(type, "fsync of another", fsync(g)); say(type, "again", fsync(g));
    say(type, "syncfs", syncfs(d)); say(type, "again", syncfs(d));
    fresh = open("/l/g", O_RDONLY | O_CLOEXEC);
    say(type, "syncfs of a new open", syncfs(fresh)); say(type, "fsync of it", fsync(fresh));
    say(type, "sync_file_range", sync_file_range(f, 0, 0, 7));
    mounted("/l");
    say(type, "remount", mount(NULL, "/l", NULL, MS_REMOUNT, ""));
    say(type, "remount with noatime", mount(NULL, "/l", NULL, MS_REMOUNT | MS_NOATIME, ""));
    say(type, "remount read-only", mount(NULL, "/l", NULL, MS_REMOUNT | MS_RDONLY, ""));
    say(type, "remount of the mount", mount(NULL, "/l", NULL, MS_REMOUNT | MS_BIND | MS_NOEXEC, ""));
    mounted("/l");
    say(type, "open to write", open("/l/f", O_WRONLY | O_CLOEXEC));
    say(type, "mkdir", mkdir("/l/d", 0755)); say(type, "unlink", unlink("/l/g"));
    close(f); close(g); close(d); close(fresh);
    sync();
    vol_end(&v);
}
static void row_all(void)
{
    int p[2], s, fd;
    mkdir("/e", 0755); mkdir("/k", 0755); mkdir("/o", 0755); mkdir("/tmp/low", 0755); mkdir("/tmp/up", 0755); mkdir("/tmp/work", 0755);
    must("mount ext2", mount("/dev/disk0", "/e", "ext2", 0, ""));
    must("mount krffs", mount("/dev/disk2", "/k", "krffs", 0, ""));
    must("mount overlay", mount("o", "/o", "overlay", 0, "lowerdir=/tmp/low,upperdir=/tmp/up,workdir=/tmp/work"));
    path("/e/f", O_CREAT | O_RDWR); path("/e", O_RDONLY); path("/e/f", O_PATH); path("/e/f", O_RDONLY);
    path("/k/f", O_CREAT | O_RDWR); path("/k", O_RDONLY); path("/tmp/f", O_CREAT | O_RDWR); path("/tmp", O_RDONLY);
    path("/o/f", O_CREAT | O_RDWR); path("/o", O_RDONLY); path("/root-file", O_CREAT | O_RDWR); path("/", O_RDONLY);
    path("/proc/mounts", O_RDONLY); path("/proc", O_RDONLY); path("/sys", O_RDONLY); path("/dev", O_RDONLY);
    path("/dev/null", O_RDWR); path("/dev/console", O_RDWR); path("/dev/disk0", O_RDONLY); path("/dev/loop0", O_RDONLY);
    must("pipe", pipe(p)); all("a pipe", p[0]); all("its other end", p[1]); close(p[0]);
    all("closed", p[0]); all("-1", -1); all("100000", 100000); close(p[1]);
    s = socket(AF_UNIX, SOCK_STREAM, 0); all("a socket", s); close(s);
    fd = epoll_create1(0); all("epoll", fd); close(fd);
    fd = eventfd(0, 0); all("eventfd", fd); close(fd);
    fd = syscall(SYS_memfd_create, "m", 0); all("memfd", fd); close(fd);
    must("umount overlay", umount("/o")); must("umount krffs", umount("/k")); must("umount ext2", umount("/e"));
    failure("ext2", 0);
    failure("vfat", 1);
}
int main(void)
{
    static const struct row rows_[] = {{"all", row_all}};
    return crew_main("answers", rows_, 1);
}
