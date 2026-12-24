/*
 * start: the files a start of IDEA opens, reads, lists and follows in /proc,
 * /sys and its cgroup, by the trace of one on Linux, each class done twenty
 * times on a root of ext2 with the cgroups at /sys/fs/cgroup, as the installed
 * system has them, and the times the big lock was taken for each. Then the names
 * that cross those mounts: `..' out of a cgroup and out of /sys/fs/cgroup, a
 * bind of /proc, and a process whose root is a directory with a /proc of its
 * own. Run as init of an ext2 root; powers off.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define CALLS "/sys/kernel/debug/bkl/calls"
static char text[1 << 16], buf[1 << 16];
static int table, taken, classes;

static void zero(void)
{
    char w[32];
    int n = snprintf(w, sizeof(w), "thread %ld", syscall(SYS_gettid));

    if (pwrite(table, w, (size_t)n, 0) != n) {
        printf("start: %s: %s\n", CALLS, strerror(errno));
    }
}

/* Print what the calls since `zero` took, if any took the lock. */
static void tell(const char *what, int err)
{
    unsigned long long calls, wall, held;
    long nr, holds, all = 0;
    char *line;
    int n = (int)pread(table, text, sizeof(text) - 1, 0);

    text[n > 0 ? n : 0] = 0;
    for (line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        if (sscanf(line, "syscall %ld %llu %llu %ld %llu", &nr, &calls, &wall, &holds, &held) == 5 && holds &&
            nr != SYS_pread64 && nr != SYS_pwrite64) {
            printf("start: %s: call %ld: %ld holds in %llu calls, %llu us\n", what, nr, holds, calls, held);
            all += holds;
        }
    }
    classes++;
    taken += all != 0;
    printf("start: %-52s %s%s%s\n", what, all ? "TAKES IT" : "free", err ? ", " : "", err ? strerror(err) : "");
}

static void file(const char *path)
{
    int i, fd, err = 0;

    zero();
    for (i = 0; i < 20; i++) {
        fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            err = errno;
            continue;
        }
        while (read(fd, buf, sizeof(buf)) > 0) {
        }
        close(fd);
    }
    tell(path, err);
}
static void names(const char *path) /* stat, lstat, access, readlink */
{
    struct stat st;
    char what[128];
    int i, err = 0;

    snprintf(what, sizeof(what), "stat, access and readlink of %s", path);
    zero();
    for (i = 0; i < 20; i++) {
        if (stat(path, &st) != 0) {
            err = errno;
        }
        lstat(path, &st);
        access(path, R_OK);
        (void)!readlink(path, buf, sizeof(buf));
    }
    tell(what, err);
}
static void list(const char *path)
{
    char what[128];
    int i, fd, err = 0;

    snprintf(what, sizeof(what), "a listing of %s", path);
    zero();
    for (i = 0; i < 20; i++) {
        fd = open(path, O_RDONLY | O_DIRECTORY);
        if (fd < 0) {
            err = errno;
            continue;
        }
        while (syscall(SYS_getdents64, fd, buf, sizeof(buf)) > 0) {
        }
        close(fd);
    }
    tell(what, err);
}

/* A name that crosses mounts must be the same file as `is`. */
static void same(const char *path, const char *is)
{
    struct stat a, b;
    int ra = stat(path, &a), rb = stat(is, &b);

    printf("start: %s is %s: %s\n", path, is, ra == 0 && rb == 0 && a.st_ino == b.st_ino && a.st_dev == b.st_dev ? "yes" : "NO");
}

static void inside(void)
{
    static const char *const reads[] = {"/proc/self/stat", "/proc/self/cmdline", "/proc/self/maps", "/proc/self/mounts", "/proc/self/mountinfo",
        "/proc/self/cgroup", "/proc/self/status", "/proc/self/smaps", "/proc/self/coredump_filter", "/proc/self/task/%d/stat", "/proc/self/task/%d/comm",
        "/proc/%d/stat", "/proc/%d/cmdline", "/proc/stat", "/proc/meminfo", "/proc/cpuinfo", "/proc/version", "/proc/filesystems",
        "/proc/net/if_inet6", "/proc/net/ipv6_route", "/proc/sys/kernel/random/boot_id", "/proc/sys/vm/overcommit_memory",
        "/proc/sys/vm/max_map_count", "/proc/sys/kernel/pid_max", "/proc/sys/kernel/threads-max", "/proc/sys/net/core/somaxconn",
        "/sys/devices/system/cpu/possible", "/sys/devices/system/cpu/online", "/sys/devices/system/cpu/cpu0/cpu_capacity",
        "/sys/kernel/mm/transparent_hugepage/enabled", "/sys/fs/cgroup/cgroup.controllers", "/sys/fs/cgroup/app/cpu.max",
        "/sys/fs/cgroup/app/memory.max", "/sys/fs/cgroup/app/memory.current", "/sys/fs/cgroup/app/cgroup.procs",
        "/sys/fs/cgroup/app/cpu.stat", "/sys/fs/cgroup/app/memory.stat", 0};
    static const char *const looks[] = {"/proc/self/exe", "/proc/self/cwd", "/proc/self/root", "/proc/self/fd/0", "/proc/%d/exe", "/proc/%d",
        "/sys/dev/char/1:3", "/sys/devices/system/cpu/cpu0", "/sys/fs/cgroup/app", "/sys/fs/cgroup", 0};
    static const char *const lists[] = {"/proc", "/proc/self/fd", "/proc/self/task", "/proc/%d/fd", "/sys/devices/system/cpu", "/sys/fs/cgroup",
        "/sys/fs/cgroup/app", 0};
    char path[128];
    pid_t child = fork();
    int i, st, fd;

    if (child == 0) {
        for (;;) {
            pause();
        }
    }
    table = open(CALLS, O_RDWR);
    for (i = 0; reads[i]; i++) {
        snprintf(path, sizeof(path), reads[i], strstr(reads[i], "task") ? getpid() : child);
        file(path);
    }
    for (i = 0; looks[i]; i++) {
        snprintf(path, sizeof(path), looks[i], child);
        names(path);
    }
    for (i = 0; lists[i]; i++) {
        snprintf(path, sizeof(path), lists[i], child);
        list(path);
    }
    printf("start: %d classes, %d take the big lock\n", classes, taken);

    same("/sys/fs/cgroup/app/..", "/sys/fs/cgroup");
    same("/sys/fs/cgroup/..", "/sys/fs");
    same("/sys/fs/cgroup/app/../../../kernel", "/sys/kernel");
    chdir("/sys/fs/cgroup/app");
    same("../../cgroup/app", ".");
    same("../../../../proc/version", "/proc/version");
    printf("start: the directory is %s\n", getcwd(buf, sizeof(buf)));
    chdir("/");
    mkdir("/b", 0755);
    printf("start: a bind of /proc: %s\n", mount("/proc", "/b", 0, MS_BIND, 0) == 0 ? "made" : strerror(errno));
    snprintf(path, sizeof(path), "/b/%d/stat", child);
    file(path);
    same("/b/..", "/");
    same("/b/version", "/proc/version");
    same("/b/self/root/proc/self/status", "/proc/self/status");
    mkdir("/r", 0755), mkdir("/r/proc", 0755);
    if (fork() == 0) {
        chroot("/r");
        chdir("/");
        mount("proc", "/proc", "proc", 0, 0);
        same("/proc/..", "/");
        same("/proc/self/root", "/");
        file("/proc/self/stat");
        file("/proc/self/mountinfo");
        fd = open("/proc/self/mountinfo", O_RDONLY);
        buf[read(fd, buf, sizeof(buf) - 1)] = 0;
        printf("start: the table in the root /r: %s", buf);
        fflush(stdout);
        _exit(0);
    }
    kill(child, SIGKILL);
    while (wait(&st) > 0) {
    }
}

int main(int argc, char **argv)
{
    int out;

    setvbuf(stdout, NULL, _IOLBF, 0);
    (void)argc, (void)argv;
    mount("proc", "/proc", "proc", 0, 0);
    mount("sysfs", "/sys", "sysfs", 0, 0);
    mount("debugfs", "/sys/kernel/debug", "debugfs", 0, 0);
    if (mount("cgroup2", "/sys/fs/cgroup", "cgroup2", 0, 0) != 0) {
        printf("start: cgroup2: %s\n", strerror(errno));
    }
    out = open("/sys/fs/cgroup/cgroup.subtree_control", O_WRONLY);
    (void)!write(out, "+cpu +memory", 12);
    close(out);
    mkdir("/sys/fs/cgroup/app", 0755);
    inside();
    printf("start: end\n");
    reboot(RB_POWER_OFF);
    return 0;
}
