/* answers.c: what stat, lstat, readlink, access and open answer for every name below /sys and /dev, by links, `..`, a slash at the
 * end, names that are not there, binds and descriptors, each asked twice, so that two kernels' lists can be compared line by line */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <unistd.h>

static int paths, calls;
static unsigned long long sum;
static FILE *out;

static void line(const char *p, const char *how, const char *text)
{
    char all[9000];
    const char *c;
    snprintf(all, sizeof all, "%s %s %s", p, how, text);
    for (c = all; *c; c++) sum = (sum ^ (unsigned char)*c) * 1099511628211ull;
    if (out) fprintf(out, "%s\n", all);
    calls++;
}

static void st_text(int rc, const struct stat *s, char *t, size_t n)
{
    if (rc) snprintf(t, n, "-%d", errno);
    else snprintf(t, n, "%o %u:%u ino %lu links %lu rdev %x size %ld dev %lx", s->st_mode, s->st_uid, s->st_gid, (long)s->st_ino, (long)s->st_nlink, (unsigned)s->st_rdev, (long)s->st_size, (long)s->st_dev);
}

static void ask(int at, const char *p, const char *as, int opens)
{
    struct stat s; struct statx x; char t[5000], b[4200]; int n, fd, k;
    paths++;
    for (k = 0; k < 2; k++) {
        st_text(fstatat(at, p, &s, 0), &s, t, sizeof t); line(as, "stat", t);
        st_text(fstatat(at, p, &s, AT_SYMLINK_NOFOLLOW), &s, t, sizeof t); line(as, "lstat", t);
        n = syscall(SYS_statx, at, p, 0, 0x17ff, &x);
        if (n) snprintf(t, sizeof t, "-%d", errno);
        else snprintf(t, sizeof t, "%o mask %x attr %llx/%llx mnt %d", x.stx_mode, x.stx_mask, (long long)x.stx_attributes, (long long)x.stx_attributes_mask, ((unsigned long long *)&x)[18] != 0);
        line(as, "statx", t);
        n = readlinkat(at, p, b, sizeof b - 1); if (n >= 0) b[n] = 0;
        snprintf(t, sizeof t, n < 0 ? "-%d" : "%.0d%s", n < 0 ? errno : 0, b); line(as, "readlink", n < 0 ? t : b);
        for (n = 0; n < 8; n++) { snprintf(t, sizeof t, "%d %d", n, faccessat(at, p, n, 0) ? -errno : 0); line(as, "access", t); }
        if (!opens) continue;
        fd = openat(at, p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) { snprintf(t, sizeof t, "-%d", errno); line(as, "open", t); }
        else {
            char l[64]; ssize_t r;
            st_text(fstat(fd, &s), &s, t, sizeof t); line(as, "open", t);
            snprintf(l, sizeof l, "/proc/self/fd/%d", fd); r = readlink(l, b, sizeof b - 1); b[r < 0 ? 0 : r] = 0; line(as, "fdpath", b);
            if (S_ISREG(s.st_mode)) { r = read(fd, b, sizeof b - 1); if (r > 0 && !strstr(as, "stat") && !strstr(as, "uptime") && !strstr(as, "time")) { b[r] = 0; line(as, "text", b); } }
            close(fd);
        }
        fd = openat(at, p, O_PATH | O_NOFOLLOW | O_CLOEXEC); snprintf(t, sizeof t, "%d", fd < 0 ? -errno : 0); line(as, "opath", t); if (fd >= 0) close(fd);
        fd = openat(at, p, O_RDONLY | O_DIRECTORY | O_CLOEXEC); snprintf(t, sizeof t, "%d", fd < 0 ? -errno : 0); line(as, "odir", t); if (fd >= 0) close(fd);
        fd = openat(at, p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC); snprintf(t, sizeof t, "%d", fd < 0 ? -errno : 0); line(as, "onofollow", t); if (fd >= 0) close(fd);
    }
}

static int cmp(const void *a, const void *b) { return strcmp(*(char **)a, *(char **)b); }

static void walk(const char *dir, int depth, int opens)
{
    DIR *d = opendir(dir); struct dirent *e; char *names[4096]; int n = 0, i; char p[4096]; struct stat s;
    if (!d) return;
    while ((e = readdir(d)) && n < 4096) if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) names[n++] = strdup(e->d_name);
    closedir(d); qsort(names, n, sizeof *names, cmp);
    for (i = 0; i < n; i++) {
        snprintf(p, sizeof p, "%s/%s", dir, names[i]); ask(AT_FDCWD, p, p, opens);
        snprintf(p, sizeof p, "%s/%s/", dir, names[i]); ask(AT_FDCWD, p, p, 0);
        snprintf(p, sizeof p, "%s/%s/../%s", dir, names[i], names[i]); ask(AT_FDCWD, p, p, 0);
        snprintf(p, sizeof p, "%s/%s/not-there", dir, names[i]); ask(AT_FDCWD, p, p, 0);
        snprintf(p, sizeof p, "%s/%s", dir, names[i]);
        if (!lstat(p, &s) && (S_ISDIR(s.st_mode) || (S_ISLNK(s.st_mode) && depth < 4)) && depth < 9) walk(p, S_ISLNK(s.st_mode) ? depth + 4 : depth + 1, opens);
        free(names[i]);
    }
}

static void phase(const char *what) { if (out) { fprintf(out, "== %s\n", what); fflush(out); } printf("answers: %-28s %6d paths %7d answers %016llx\n", what, paths, calls, sum); fflush(stdout); }

int main(void)
{
    int d;
    if (getpid() == 1) {
        mkdir("/proc", 0755); mkdir("/sys", 0755); mkdir("/dev", 0755); mkdir("/tmp", 0755);
        mount("proc", "/proc", "proc", 0, 0); mount("sysfs", "/sys", "sysfs", 0, 0); mount("dev", "/dev", "devtmpfs", 0, 0);
        mount("cg", "/sys/fs/cgroup", "cgroup2", 0, 0); mount("dbg", "/sys/kernel/debug", "debugfs", 0, 0);
        mkdir("/mnt", 0755);
        if (mount("/dev/disk0", "/mnt", "ext2", 0, 0) && mount("/dev/disk1", "/mnt", "ext2", 0, 0) && mount("/dev/vda", "/mnt", "ext2", 0, 0)) printf("answers: no disk: %d\n", errno);
        out = fopen("/mnt/answers", "w");
        if (!fork()) {
            walk("/sys", 0, 1); phase("/sys");
            walk("/dev", 0, 0); phase("/dev");
            ask(AT_FDCWD, "/dev/null", "/dev/null", 1); ask(AT_FDCWD, "/dev/zero", "/dev/zero", 1); ask(AT_FDCWD, "/dev/nothing", "/dev/nothing", 1); ask(AT_FDCWD, "/dev/null/x", "/dev/null/x", 1);
            ask(AT_FDCWD, "/dev", "/dev", 1); ask(AT_FDCWD, "/sys", "/sys", 1); ask(AT_FDCWD, "/sys/", "/sys/", 1); ask(AT_FDCWD, "/sys/..", "/sys/..", 0); ask(AT_FDCWD, "/dev/stdin", "/dev/stdin", 1); ask(AT_FDCWD, "/dev/fd", "/dev/fd", 1); ask(AT_FDCWD, "/dev/input/event0", "/dev/input/event0", 1);
            ask(AT_FDCWD, "/sys/fs/cgroup/cgroup.procs", "cgroup.procs", 0); ask(AT_FDCWD, "/sys/kernel/debug", "debug", 1); ask(AT_FDCWD, "/sys/fs", "/sys/fs", 1); ask(AT_FDCWD, "/sys/kernel", "/sys/kernel", 1); ask(AT_FDCWD, "/sys/kernel/debug/..", "debug..", 0);
            phase("single names");
            d = open("/sys/class", O_RDONLY | O_DIRECTORY); ask(d, "tty", "class:tty", 1); ask(d, "tty/tty0/dev", "class:tty/tty0/dev", 1); ask(d, "../dev/char", "class:../dev/char", 1); ask(d, "..", "class:..", 1); ask(d, ".", "class:.", 1); ask(d, "none", "class:none", 1);
            if (chdir("/sys/dev/char")) puts("answers: chdir failed"); ask(AT_FDCWD, "4:0/uevent", "cwd:4:0/uevent", 1); ask(AT_FDCWD, "../char/4:0/subsystem/..", "cwd:..", 1); ask(AT_FDCWD, "", "cwd:empty", 1); if (chdir("/")) return 1;
            phase("descriptors and cwd");
            mkdir("/tmp/s", 0755); mkdir("/tmp/c", 0755); mkdir("/tmp/n", 0755); close(open("/tmp/nul", O_CREAT | O_WRONLY, 0644));
            mount("/sys", "/tmp/s", 0, MS_BIND, 0); mount("/sys/class", "/tmp/c", 0, MS_BIND, 0); mount("/dev/null", "/tmp/nul", 0, MS_BIND, 0); mount("sysfs", "/tmp/n", "sysfs", MS_RDONLY, 0);
            walk("/tmp/s/class/tty", 2, 1); ask(AT_FDCWD, "/tmp/s/dev/char/4:0/uevent", "s:uevent", 1); ask(AT_FDCWD, "/tmp/s/fs/cgroup", "s:cgroup", 1); ask(AT_FDCWD, "/tmp/c/tty/tty0", "c:tty0", 1); ask(AT_FDCWD, "/tmp/c/tty/tty0/uevent", "c:tty0/uevent", 1); ask(AT_FDCWD, "/tmp/c/..", "c:..", 1); ask(AT_FDCWD, "/tmp/nul", "nul", 1); ask(AT_FDCWD, "/tmp/n/dev/char/4:0/uevent", "n:uevent", 1);
            d = open("/tmp/n/dev/char/4:0/uevent", O_WRONLY); line("n:uevent", "write", d < 0 ? strerror(errno) : "opened"); d = open("/dev/null", O_WRONLY | O_CREAT | O_TRUNC, 0644); line("null", "create", d < 0 ? strerror(errno) : "opened"); if (d >= 0) line("null", "writes", write(d, "x", 1) == 1 ? "1" : "no");
            d = open("/dev/new", O_WRONLY | O_CREAT, 0644); line("new", "create", d < 0 ? strerror(errno) : "opened"); mkdir("/dev/made", 0755); ask(AT_FDCWD, "/dev/made", "made", 1); symlink("null", "/dev/ln"); ask(AT_FDCWD, "/dev/ln", "ln", 1); unlink("/dev/ln"); ask(AT_FDCWD, "/dev/ln", "ln gone", 1); rmdir("/dev/made"); ask(AT_FDCWD, "/dev/made", "made gone", 1);
            symlink("made2", "/dev/null2"); ask(AT_FDCWD, "/dev/null2", "null2", 1);
            phase("binds and made names");
            if (chroot("/tmp/s") == 0 && chdir("/") == 0) { ask(AT_FDCWD, "/dev/char/4:0", "root:4:0", 1); ask(AT_FDCWD, "/dev/char/4:0/uevent", "root:uevent", 1); ask(AT_FDCWD, "/..", "root:..", 1); }
            phase("a root on /sys");
            if (chroot("/class") == 0 && chdir("/") == 0) { ask(AT_FDCWD, "/tty", "root2:tty", 1); ask(AT_FDCWD, "/tty/tty0", "root2:tty0", 1); }
            phase("a root inside /sys");
            if (setresuid(1000, 1000, 1000)) return 1;
            ask(AT_FDCWD, "/tty", "user:tty", 1);
            fflush(out); _exit(0);
        }
        while (wait(0) > 0) ;
        if (!fork()) { if (setresgid(1000, 1000, 1000) || setresuid(1000, 1000, 1000)) _exit(1); sum = 0; walk("/sys/class", 1, 1); ask(AT_FDCWD, "/dev/null", "u:null", 1); ask(AT_FDCWD, "/dev/kmsg", "u:kmsg", 1); phase("as a user"); fflush(out); _exit(0); }
        while (wait(0) > 0) ;
        umount("/mnt"); printf("answers: done\n"); fflush(stdout);
        reboot(RB_POWER_OFF);
    }
    return 0;
}
