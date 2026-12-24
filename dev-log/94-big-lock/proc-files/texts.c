/*
 * texts.c: what every file of /proc, one process, /sys and a cgroup says:
 * for each its stat, its fstat, its link's target or its names or its text's
 * first bytes, a line each, for a diff of two kernels. Run as init; powers off.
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

static char buf[1 << 17];

static int skip(const char *p)
{
    return strstr(p, "/kmsg") || strstr(p, "acpi/call") || strstr(p, "/debug") || strstr(p, "trace");
}

static void put(const char *s, long n)
{
    for (; n-- > 0; s++)
        *s == '\n' ? printf("|") : *s < ' ' || *s > '~' ? printf("\\%02x", (unsigned char)*s) : putchar(*s);
}

static void visit(const char *p, int depth)
{
    struct stat st, sb, fo;
    char *names = 0, rel[1100];
    size_t len = 0, i;
    long n;
    int fd, by, at;

    if (skip(p))
        return;
    if (lstat(p, &st))
        return (void)printf("T %s lstat %d\n", p, errno);
    printf("T %s %o %d:%d %lx:%lu %ld nl%ld a%d%d", p, st.st_mode, st.st_uid, st.st_gid, (long)st.st_dev,
           (long)st.st_ino, (long)st.st_size, (long)st.st_nlink, access(p, R_OK), access(p, W_OK));
    if (S_ISLNK(st.st_mode)) {
        n = readlink(p, buf, sizeof(buf) - 1);
        buf[n < 0 ? 0 : n] = 0;
        printf(" -> %s %d", buf, n < 0 ? errno : 0);
        n = stat(p, &fo);
        printf(" to %d %o %lu\n", n ? errno : 0, n ? 0 : fo.st_mode, n ? 0 : (long)fo.st_ino);
        return;
    }
    fd = open(p, O_RDONLY | O_NONBLOCK);
    if (fd < 0)
        return (void)printf(" open %d\n", errno);
    fstat(fd, &sb);
    snprintf(rel, sizeof(rel), "/proc/self/fd/%d", fd);
    n = readlink(rel, buf, sizeof(buf));
    printf(" f %d", st.st_ino == sb.st_ino && st.st_mode == sb.st_mode && st.st_uid == sb.st_uid &&
                        st.st_size == sb.st_size && st.st_dev == sb.st_dev);
    if (n != (long)strlen(p) || memcmp(buf, p, n)) {
        printf(" fd ");
        put(buf, n);
    }
    if (S_ISDIR(st.st_mode)) {
        int pid = 0;
        while ((n = syscall(SYS_getdents64, fd, buf, 4096)) > 0)
            for (at = 0; at < n; at += by) {
                struct dirent *d = (void *)(buf + at);
                by = d->d_reclen;
                printf(" %s:%d:%lu", d->d_name, d->d_type, (long)d->d_ino);
                if (!strcmp(d->d_name, ".") || !strcmp(d->d_name, "..") ||
                    (!strcmp(p, "/proc") && d->d_name[0] >= '0' && d->d_name[0] <= '9' && pid++ > 0))
                    continue;
                names = realloc(names, len + strlen(d->d_name) + 1);
                strcpy(names + len, d->d_name);
                len += strlen(d->d_name) + 1;
            }
        printf(" end %ld\n", n);
    } else {
        n = read(fd, buf, sizeof(buf));
        printf(" n %ld %d ", n > 600 ? 600 : n, n < 0 ? errno : 0);
        put(buf, n > 200 ? 200 : n);
        printf("\n");
    }
    close(fd);
    for (i = 0; i < len && depth < 9; i += strlen(names + i) + 1) {
        char sub[1024];
        snprintf(sub, sizeof(sub), "%s/%s", p, names + i);
        visit(sub, depth + 1);
    }
    free(names);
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

int main(void)
{
    static const char *odd[] = {"/proc/self/fd/0", "/proc/self/../version", "/sys/kernel/../fs", "/sys/kernel/debug/.",
        "/sys/kernel/mm/../debug/kvm", "/sys/kernel/./debug", "/sys//kernel//debug", "/sys/kernel/debug/../mm", "/sys/kernel/nothing",
        "/sys/kernel/debug", "/sys/kernel/uevent_seqnum/x", "/proc/version/x", "/proc/99999/stat", "/proc/self/task/../stat",
        "/proc/1/cwd/proc/uptime", "/proc/self/root/sys/kernel", "/proc/self/exe", "/proc/self/ns/mnt", "/proc/self/ns/mnt/x",
        "/sys/class/net/lo/../../net", "/sys/class/net/none", "/sys/block/none/size", "/dev/null", "/dev/none", "/proc/sys/net/ipv4/conf/none",
        "/sys/bus/pci/devices/0000:00:01.0/vendor", "/sys/bus/pci/devices/0000:00:01.0/../0000:00:02.0", "/sys/kernel/debug/bkl/../bkl"};
    unsigned i;

    begin();
    mkdir("/tmp/cg", 0755);
    mount("cgroup2", "/tmp/cg", "cgroup2", 0, 0);
    mkdir("/tmp/cg/a", 0755);
    {
        int sc = open("/tmp/cg/cgroup.subtree_control", O_WRONLY);
        if (write(sc, "+cpu +memory +pids", 18) != 18)
            perror("subtree_control");
        close(sc);
    }
    visit("/proc", 0), visit("/proc/self", 0), visit("/sys", 0), visit("/tmp/cg", 0);
    for (i = 0; i < sizeof(odd) / sizeof(odd[0]); i++) {
        struct stat a, b;
        int ra = lstat(odd[i], &a) ? errno : 0, rb = stat(odd[i], &b) ? errno : 0, fd = open(odd[i], O_RDONLY | O_NONBLOCK), fe = fd < 0 ? errno : 0;
        int pf = open(odd[i], O_PATH), pe = pf < 0 ? errno : 0;
        char rel[64];
        long n = -1;
        if (fd >= 0) {
            snprintf(rel, sizeof(rel), "/proc/self/fd/%d", fd);
            n = readlink(rel, buf, sizeof(buf));
        }
        printf("O %s l %d %o %lu s %d %o %lu o %d p %d a %d ", odd[i], ra, ra ? 0 : a.st_mode, ra ? 0 : (long)a.st_ino, rb, rb ? 0 : b.st_mode,
               rb ? 0 : (long)b.st_ino, fe, pe, access(odd[i], R_OK) ? errno : 0);
        put(buf, n);
        printf("\n");
        close(fd), close(pf);
    }
    printf("texts: end\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 0;
}
