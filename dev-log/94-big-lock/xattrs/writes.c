/*
 * writes: one process sets, replaces and removes attributes on an ext2, and
 * opens files by their handles, some synced, so that two kernels' logs of the
 * disk's requests compare. Run as init; powers off.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

struct handle { unsigned bytes; int type; unsigned char f[128]; };
static int bad;
static void must(const char *what, long rc) { if (rc < 0) { printf("writes: %s: %s\n", what, strerror(errno)); bad++; } }

int main(void)
{
    static char v[3000], b[4096];
    struct handle h;
    char p[64];
    int i, r, fd, dir, m;
    mkdir("/e", 0755);
    must("mount", mount("/dev/disk0", "/e", "ext2", 0, ""));
    dir = open("/e", O_RDONLY);
    for (i = 0; i < 24; i++) {
        snprintf(p, sizeof(p), "/e/f%d", i);
        if (i % 4 == 3) must("mkdir", mkdir(p, 0755)); else close(open(p, O_CREAT | O_RDWR, 0644));
    }
    sync();
    for (r = 0; r < 6; r++) {
        for (i = 0; i < 24; i++) {
            snprintf(p, sizeof(p), "/e/f%d", i);
            memset(v, 'a' + r, sizeof(v));
            must("setxattr", setxattr(p, "user.a", v, 100 + (r * 700 + i * 31) % 2900, 0));
            must("lsetxattr", lsetxattr(p, "trusted.b", v, 20 + i, 0));
            fd = open(p, O_RDONLY);
            must("fsetxattr", fsetxattr(fd, "security.c", v, i, 0));
            must("getxattr", getxattr(p, "user.a", b, sizeof(b)));
            must("listxattr", listxattr(p, b, sizeof(b)));
            if (setxattr(p, "user.a", v, 1, XATTR_CREATE) == 0) bad++;
            if (i % 5 == r % 5) must("fsync", fsync(fd));
            must("fremovexattr", fremovexattr(fd, "security.c"));
            if (i % 3 == r % 3) { must("removexattr", removexattr(p, "user.a")); must("lremovexattr", lremovexattr(p, "trusted.b")); }
            close(fd);
            h.bytes = 128;
            must("name_to_handle_at", name_to_handle_at(AT_FDCWD, p, (struct file_handle *)&h, &m, 0));
            if (i % 4 != 3) {
                fd = open_by_handle_at(dir, (struct file_handle *)&h, O_RDWR | (r & 1 ? O_TRUNC : 0));
                must("open_by_handle_at", fd);
                must("write", write(fd, v, 500 * r));
                close(fd);
            }
        }
        if (r & 1) sync();
    }
    close(dir);
    must("umount", umount("/e"));
    printf("writes: end, %d failed\n", bad);
    reboot(RB_POWER_OFF);
    return 0;
}
