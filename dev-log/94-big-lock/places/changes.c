/*
 * changes.c: process 1 that asks every call which makes, moves or takes away a name the same questions, in
 * directories of each kind and for root, a user and the sticky bit, and prints the answer and what the directory
 * then holds, one line each. Two kernels must print the same lines.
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
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <grp.h>

static char longest[256], over[257];
static const char *who;
static int part;
static void rm(int at, const char *n)
{
    int f;
    if (!unlinkat(at, n, 0) || errno == ENOENT || !unlinkat(at, n, AT_REMOVEDIR)) return;
    f = openat(at, n, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (f >= 0) {
        DIR *d = fdopendir(f); struct dirent *e;
        while (d && (e = readdir(d))) if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) rm(f, e->d_name);
        closedir(d);
    }
    unlinkat(at, n, AT_REMOVEDIR);
}
static void empty(const char *dir)
{
    char names[64][300]; int n = 0, i; DIR *d = opendir(dir); struct dirent *e;
    if (!d) return;
    while (n < 64 && (e = readdir(d))) if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) strcpy(names[n++], e->d_name);
    for (i = 0; i < n; i++) rm(dirfd(d), names[i]);
    closedir(d);
}
static void fresh(int at)
{
    int f;
    if ((f = openat(at, "old", O_CREAT | O_WRONLY, 0644)) >= 0) { write(f, "old", 3); close(f); }
    mkdirat(at, "dir", 0755); mkdirat(at, "full", 0755);
    if ((f = openat(at, "full/x", O_CREAT | O_WRONLY, 0644)) >= 0) close(f); else mkdirat(at, "full/x", 0755);
    symlinkat("old", at, "link"); symlinkat("dir", at, "dlink"); symlinkat("nowhere", at, "dangling"); symlinkat("full/x", at, "deep");
}
static int cmp(const void *a, const void *b) { return strcmp(a, b); }
static unsigned held(int at, char *text, int cap)
{
    static char names[64][300]; char to[300]; int n = 0, i, k; unsigned h = 2166136261u; DIR *d; struct dirent *e; struct stat s, o; int used = 0;
    int f = openat(at, ".", O_RDONLY | O_DIRECTORY);
    text[0] = 0;
    if (f < 0 || !(d = fdopendir(f))) return 0;
    while (n < 64 && (e = readdir(d))) if (strcmp(e->d_name, "..")) snprintf(names[n++], 300, "%s", e->d_name);
    qsort(names, n, 300, cmp);
    if (fstatat(f, "old", &o, 0)) o.st_ino = 0;
    for (i = 0; i < n; i++) {
        char one[700];
        if (fstatat(f, names[i], &s, AT_SYMLINK_NOFOLLOW)) { s.st_mode = 0; s.st_nlink = 0; }
        k = readlinkat(f, names[i], to, 299); to[k < 0 ? 0 : k] = 0;
        snprintf(one, sizeof(one), " %.12s=%o,%d,%d,%x,%d%s%s", names[i], s.st_mode, (int)s.st_nlink, S_ISDIR(s.st_mode) ? 0 : (int)s.st_size, (int)s.st_rdev, (int)s.st_uid, s.st_ino == o.st_ino ? "!" : "", to);
        for (k = 0; one[k]; k++) h = (h ^ (unsigned char)one[k]) * 16777619u;
        used += snprintf(text + used, used < cap ? cap - used : 0, "%s", one); if (used > cap) used = cap;
    }
    closedir(d);
    return h;
}
static const char *parents[] = {"/t/w", "/t/s", "/e/w", "/e/s", "/o/w", "/ot/w", "/dev/w", "/ro/w", "/proc/self", "/proc", "/sys", "/sys/kernel", "/dev/pts", "/q", "/f", 0};
static const char *names[] = {"new", "new/", "new/.", "new/..", ".", "./", "..", "old", "old/", "old/.", "old/x", "dir", "dir/", "dir/.", "dir/..", "dir/new", "dir/../new", "full", "full/x", "link", "link/", "dlink", "dlink/", "dlink/new", "deep", "dangling", "dangling/", "missing/x", "", "/", "self", "status", "kernel", "/proc/self/root/t/w/old", "/proc/self/fd/40", "/proc/self/fd/40/old", 0};
static int call(int op, int at, const char *n, const char *base)
{
    char path[600]; struct sockaddr_un u; int s, rc, e;
    switch (op) {
    case 0: return mkdirat(at, n, 0751);
    case 1: return unlinkat(at, n, AT_REMOVEDIR);
    case 2: return unlinkat(at, n, 0);
    case 3: return syscall(SYS_mknodat, at, n, S_IFREG | 0640, 0);
    case 4: return syscall(SYS_mknodat, at, n, S_IFIFO | 0640, 0);
    case 5: return syscall(SYS_mknodat, at, n, S_IFCHR | 0640, makedev(1, 3));
    case 6: return syscall(SYS_mknodat, at, n, S_IFCHR | 0640, 0);
    case 7: return syscall(SYS_mknodat, at, n, S_IFDIR | 0640, 0);
    case 8: return symlinkat("dir/target", at, n);
    case 9: return linkat(at, "old", at, n, 0);
    case 10: return linkat(at, n, at, "made", 0);
    case 11: return linkat(at, n, at, "made", AT_SYMLINK_FOLLOW);
    case 12: return linkat(41, "", at, n, AT_EMPTY_PATH);
    case 13: return linkat(AT_FDCWD, "/proc/self/fd/41", at, n, AT_SYMLINK_FOLLOW);
    case 14: return linkat(AT_FDCWD, "", at, n, AT_EMPTY_PATH);
    case 15: case 16: case 17: case 18: return syscall(SYS_renameat2, at, "old", at, n, op == 15 ? 0 : 1 << (op - 16));
    case 19: case 20: case 21: return syscall(SYS_renameat2, at, n, at, "to", op == 19 ? 0 : 1 << (op - 20));
    case 22: return syscall(SYS_renameat2, at, "dir", at, n, 0);
    case 23: return syscall(SYS_renameat2, at, n, at, "dir", 0);
    case 24: return syscall(SYS_renameat2, at, n, AT_FDCWD, "/t/other", 0);
    case 25: case 26:
        memset(&u, 0, sizeof(u)); u.sun_family = AF_UNIX;
        if (at != AT_FDCWD) snprintf(path, sizeof(path), "%s%s%s", *n == '/' ? "" : base, *n == '/' ? "" : "/", n); else strcpy(path, n);
        if (strlen(path) > 100) { errno = 999; return -1; }
        strcpy(u.sun_path, path); s = socket(AF_UNIX, SOCK_DGRAM, 0);
        rc = op == 25 ? bind(s, (void *)&u, sizeof(u)) : connect(s, (void *)&u, sizeof(u)); e = errno; close(s); errno = e; return rc;
    case 27: rc = openat(at, n, O_CREAT | O_EXCL | O_WRONLY, 0600); if (rc >= 0) { close(rc); rc = 0; } return rc;
    case 28: rc = openat(at, n, O_CREAT | O_WRONLY | O_TRUNC, 0600); if (rc >= 0) { close(rc); rc = 0; } return rc;
    }
    return -2;
}
static void round_of(int way)
{
    static char text[4000]; int p, i, op, d, at, rc, e; unsigned h;
    for (p = 0; parents[p]; p++) {
        int calm = !strstr(parents[p], "/w") && !strstr(parents[p], "/s/") && strcmp(parents[p] + 2, "/s");
        if (chdir(parents[p])) { printf("%s %s: -%d\n", who, parents[p], errno); continue; }
        d = open(".", O_RDONLY | O_DIRECTORY); dup2(d, 40); close(d);
        at = way ? 40 : AT_FDCWD;
        for (i = 0; i < 200; i++) {
            const char *n = i < (int)(sizeof(names) / sizeof(names[0])) - 1 ? names[i] : i == 50 ? longest : i == 51 ? over : 0;
            if (!n) { if (i > 51) break; continue; }
            printf("%s%d %s | %.40s:", who, way, parents[p], n); h = 0;
            for (op = 0; op < 29; op++) {
                if (!calm) { empty("."); fresh(AT_FDCWD); }
                e = open("old", O_RDONLY); if (e < 0) e = open("/t/file", O_RDONLY); dup2(e, 41); close(e);
                errno = 0; rc = call(op, at, n, parents[p]); e = rc ? errno : 0;
                printf(" %d", e);
                if (!calm) printf(",%x", held(40, text, sizeof(text)) & 0xffff);
                close(41);
                if (!strcmp(parents[p], "/q") || !strcmp(parents[p], "/f")) { unlink("new"); unlink("made"); unlink("to"); rmdir("new"); }
                rm(AT_FDCWD, "/t/other");
            }
            printf("\n");
        }
        if (!calm) empty(".");
    }
}
int main(void)
{
    int f, k;
    memset(longest, 'a', 255); memset(over, 'b', 256);
    mount("proc", "/proc", "proc", 0, 0); mount("dev", "/dev", "devtmpfs", 0, 0); mount("sys", "/sys", "sysfs", 0, 0);
    f = open("/out", O_WRONLY | O_CREAT | O_TRUNC, 0644); dup2(f, 1); dup2(f, 2); setvbuf(stdout, 0, _IOFBF, 1 << 16);
    mkdir("/dev/pts", 0755); mount("pts", "/dev/pts", "devpts", 0, 0); mkdir("/e", 0755); mkdir("/ro", 0755); mkdir("/o", 0755); mkdir("/ot", 0755); mkdir("/q", 0755); mkdir("/f", 0755);
    if (mount("tmp", "/t", "tmpfs", 0, 0) | mount("/dev/disk1", "/e", "ext2", 0, "")) printf("mounts %d\n", errno);
    close(open("/t/file", O_CREAT | O_WRONLY, 0666));
    if (mount("mq", "/q", "mqueue", 0, 0)) printf("mqueue %d\n", errno);
    mkdir("/t/w", 0777); mkdir("/t/s", 0777); mkdir("/e/w", 0777); mkdir("/e/s", 0777); mkdir("/e/up", 0777); mkdir("/e/low", 0777); mkdir("/e/wk", 0777); mkdir("/t/up", 0777); mkdir("/t/low", 0777); mkdir("/t/wk", 0777); mkdir("/dev/w", 0777);
    mkdir("/e/r", 0777); mkdir("/e/r/w", 0777); f = open("/e/r/w", O_RDONLY); fresh(f); close(f);
    if (mount("/e/r", "/ro", 0, MS_BIND, 0) | mount(0, "/ro", 0, MS_BIND | MS_REMOUNT | MS_RDONLY, 0)) printf("ro %d\n", errno);
    if (mount("o", "/o", "overlay", 0, "lowerdir=/e/low,upperdir=/e/up,workdir=/e/wk") | mount("o", "/ot", "overlay", 0, "lowerdir=/t/low,upperdir=/t/up,workdir=/t/wk")) printf("overlay %d\n", errno);
    mkdir("/o/w", 0777); mkdir("/ot/w", 0777);
    for (k = 0; parents[k]; k++) if (strstr(parents[k], "/w")) chmod(parents[k], 0777); else if (strstr(parents[k] + 1, "/s") && strncmp(parents[k], "/proc", 5)) chmod(parents[k], 01777);
    { static char line[4096]; int c = open("/proc/cmdline", O_RDONLY); read(c, line, 4095); close(c); part = strstr(line, "part=") ? atoi(strstr(line, "part=") + 5) : -1; }
    for (k = 0; k < 4; k++) {
        if (part >= 0 && part != k) continue;
        fflush(stdout);
        if (!fork()) {
            who = k < 2 ? "root" : "user";
            if (k >= 2) { setgroups(0, 0); setgid(1000); setuid(1000); }
            round_of(k & 1); fflush(stdout); _exit(0);
        }
        wait(&f); printf("child %x\n", f);
    }
    printf("end\n"); fflush(stdout); sync(); reboot(RB_POWER_OFF); return 0;
}
