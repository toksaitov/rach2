/*
 * holds: how often each call on extended attributes and file handles takes the
 * big lock. Run as init of a guest whose second disk is an empty ext2 and whose
 * root is a KRFFS: makes each call 100 times on five file systems, reads the
 * thread's row of debugfs's bkl/calls after each, prints calls and holds, and
 * powers off.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <unistd.h>

static char text[1 << 18];
static int calls, failed;
struct handle { unsigned bytes; int type; unsigned char f[128]; };

static void count(const char *where, const char *name, int nr, int bad)
{
    unsigned n, seen = 0, held = 0, c, w, h, us;
    ssize_t got = pread(calls, text, sizeof(text) - 1, 0);
    char kind[16], *at;
    text[got > 0 ? got : 0] = 0;
    for (at = strtok(text, "\n"); at; at = strtok(NULL, "\n"))
        if (sscanf(at, "%15s %u %u %u %u %u", kind, &n, &c, &w, &h, &us) == 6 && !strcmp(kind, "syscall") && (int)n == nr) { seen = c; held = h; }
    printf("holds: %-8s %-22s %4u calls %4u holds%s%s\n", where, name, seen, held, bad ? " " : "", bad ? strerror(bad) : "");
    failed += bad != 0;
}
#define COUNT(name, nr, call) do { \
        char l_[32]; int i_, f_ = 0; \
        snprintf(l_, sizeof(l_), "thread %d", (int)syscall(SYS_gettid)); \
        if (write(calls, l_, strlen(l_)) < 0) printf("holds: bkl/calls: %d\n", errno); \
        for (i_ = 0; i_ < 100; i_++) if ((long)(call) < 0) f_ = errno; \
        count(where, name, nr, f_); \
    } while (0)

static long reopen(int at, struct handle *h, int flags)
{
    int fd = open_by_handle_at(at, (struct file_handle *)h, flags);
    if (fd >= 0) close(fd);
    return fd;
}
static void one(const char *where, const char *dir)
{
    char f[64], l[64], b[256];
    struct handle h;
    int fd, d, m;
    snprintf(f, sizeof(f), "%s/f", dir); snprintf(l, sizeof(l), "%s/l", dir);
    if (*dir != '/' || dir[1] != 'd') { close(open(f, O_CREAT | O_RDWR, 0644)); symlink("f", l); }
    else { strcpy(f, "/dev/null"); strcpy(l, "/dev/zero"); }
    fd = open(f, O_RDONLY); d = open(dir, O_RDONLY);
    COUNT("setxattr", SYS_setxattr, setxattr(f, "trusted.a", "0123456789", 10, 0));
    COUNT("lsetxattr", SYS_lsetxattr, lsetxattr(f, "trusted.b", b, 10, 0));
    COUNT("fsetxattr", SYS_fsetxattr, fsetxattr(fd, "trusted.c", b, 10, 0));
    COUNT("getxattr", SYS_getxattr, getxattr(f, "trusted.a", b, sizeof(b)));
    COUNT("getxattr of none", SYS_getxattr, getxattr(f, "security.capability", b, sizeof(b)));
    COUNT("getxattr of an ACL", SYS_getxattr, getxattr(l, "system.posix_acl_access", b, sizeof(b)));
    COUNT("lgetxattr", SYS_lgetxattr, lgetxattr(f, "trusted.a", b, sizeof(b)));
    COUNT("fgetxattr", SYS_fgetxattr, fgetxattr(fd, "trusted.a", b, sizeof(b)));
    COUNT("listxattr", SYS_listxattr, listxattr(l, b, sizeof(b)));
    COUNT("llistxattr", SYS_llistxattr, llistxattr(f, b, sizeof(b)));
    COUNT("flistxattr", SYS_flistxattr, flistxattr(fd, b, sizeof(b)));
    COUNT("removexattr", SYS_removexattr, removexattr(f, "trusted.a"));
    COUNT("lremovexattr", SYS_lremovexattr, lremovexattr(f, "trusted.b"));
    COUNT("fremovexattr", SYS_fremovexattr, fremovexattr(fd, "trusted.c"));
    h.bytes = 128;
    COUNT("name_to_handle_at", SYS_name_to_handle_at, name_to_handle_at(AT_FDCWD, f, (struct file_handle *)&h, &m, 0));
    COUNT("the same of a link", SYS_name_to_handle_at, name_to_handle_at(d, "l", (struct file_handle *)&h, &m, AT_SYMLINK_FOLLOW));
    COUNT("the same, empty path", SYS_name_to_handle_at, name_to_handle_at(fd, "", (struct file_handle *)&h, &m, AT_EMPTY_PATH));
    COUNT("open_by_handle_at", SYS_open_by_handle_at, reopen(d, &h, O_RDONLY));
    COUNT("the same, to write", SYS_open_by_handle_at, reopen(d, &h, O_RDWR));
    COUNT("the same, to truncate", SYS_open_by_handle_at, reopen(d, &h, O_RDWR | O_TRUNC));
    COUNT("the same, O_PATH", SYS_open_by_handle_at, reopen(d, &h, O_PATH));
    close(fd); close(d);
}
int main(void)
{
    static const char *dirs[] = {"/e", "/t", "/o", "/t/low", "/dev", "/g", "/k", "/proc"};
    unsigned i;
    for (i = 0; i < 8; i++) mkdir(dirs[i], 0755);
    if (mount("/dev/disk0", "/e", "ext2", 0, "") != 0) printf("holds: ext2 %d\n", errno);
    mount("dev", "/dev", "devtmpfs", 0, 0);
    mount("t", "/t", "tmpfs", 0, ""); mkdir("/t/low", 0755); mkdir("/t/up", 0755); mkdir("/t/work", 0755);
    if (mount("o", "/o", "overlay", 0, "lowerdir=/t/low,upperdir=/t/up,workdir=/t/work") != 0) printf("holds: overlay %d\n", errno);
    mount("g", "/g", "debugfs", 0, "");
    calls = open("/g/bkl/calls", O_RDWR);
    one("ext2", "/e"); one("tmpfs", "/t"); one("overlay", "/o"); one("devtmpfs", "/dev"); one("krffs", "/k");
    printf("holds: end, %d failed\n", failed);
    sync(); reboot(RB_POWER_OFF);
    return 0;
}
