/* Print which files statx calls the root of their mount, by path, by a
 * descriptor and by an O_PATH descriptor: files of /proc, /dev, /sys, a
 * tmpfs and the volume, each as it is and bound to another place, and what
 * fstat says of the same descriptors. In a guest it is the init; on Linux
 * it runs under `unshare -rm` in an empty directory. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#ifndef STATX_ATTR_MOUNT_ROOT
#define STATX_ATTR_MOUNT_ROOT 0x2000
#endif

static unsigned long long path_id;

/** Print one statx's mark, kind and inode, and whether its mount is the one
 * the path's gave. */
static void one(const char *how, int fd, const char *path, int flags)
{
    struct statx sx;

    memset(&sx, 0, sizeof(sx));
    if (fd == -1 || statx(fd, path, flags, STATX_BASIC_STATS | 0x1000, &sx) != 0) {
        printf(" | %s: %s", how, strerror(errno));
        return;
    }
    if (*path)
        path_id = sx.stx_mnt_id;
    printf(" | %s: root %d of %d, mode %o, same mount %d", how,
           !!(sx.stx_attributes & STATX_ATTR_MOUNT_ROOT),
           !!(sx.stx_attributes_mask & STATX_ATTR_MOUNT_ROOT), sx.stx_mode,
           sx.stx_mnt_id == path_id);
}

static void row(const char *path)
{
    int fd = open(path, O_RDONLY | O_NONBLOCK), op = open(path, O_PATH);
    struct stat a, b;

    printf("%s", path);
    one("path", AT_FDCWD, path, 0);
    one("descriptor", fd, "", AT_EMPTY_PATH);
    one("O_PATH", op, "", AT_EMPTY_PATH);
    printf(" | fstat as stat %d\n", fd >= 0 && fstat(fd, &a) == 0 && stat(path, &b) == 0 &&
                                        a.st_ino == b.st_ino && a.st_dev == b.st_dev &&
                                        a.st_mode == b.st_mode && a.st_rdev == b.st_rdev);
    close(fd);
    close(op);
}

int main(void)
{
    static const char *const from[] = {"/proc/version",
                                       "/proc/self/status",
                                       "/proc/sys/kernel/ostype",
                                       "/dev/null",
                                       "/dev/zero",
                                       "/dev/tty",
                                       "/sys/kernel/mm",
                                       "/proc/self",
                                       "/proc",
                                       "t/file",
                                       "t/dir",
                                       "file",
                                       "dir"};
    int init = getpid() == 1, s[2];
    unsigned i;
    char to[32];

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (init) {
        mkdir("/w", 0755);
        if (chdir("/w"))
            return 1;
        mount("proc", "/proc", "proc", 0, NULL);
        mount("sysfs", "/sys", "sysfs", 0, NULL);
        mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    }
    mkdir("t", 0755);
    mkdir("dir", 0755);
    close(open("file", O_CREAT | O_WRONLY, 0644));
    if (mount("tmpfs", "t", "tmpfs", 0, NULL))
        printf("tmpfs: %s\n", strerror(errno));
    mkdir("t/dir", 0755);
    close(open("t/file", O_CREAT | O_WRONLY, 0644));
    row("t");
    for (i = 0; i < sizeof(from) / sizeof(*from); i++) {
        struct stat st;

        row(from[i]);
        snprintf(to, sizeof(to), "bound%u", i);
        if (stat(from[i], &st) == 0 && S_ISDIR(st.st_mode))
            mkdir(to, 0755);
        else
            close(open(to, O_CREAT | O_WRONLY, 0644));
        printf("%s on ", from[i]);
        if (mount(from[i], to, NULL, MS_BIND, NULL))
            printf("%s: %s\n", to, strerror(errno));
        else
            row(to);
    }
    if (pipe(s) == 0) {
        printf("a pipe");
        one("descriptor", s[0], "", AT_EMPTY_PATH);
        printf("\n");
    }
    printf("ROOTS DONE\n");
    if (init) {
        sync();
        reboot(RB_POWER_OFF);
    }
    return 0;
}
