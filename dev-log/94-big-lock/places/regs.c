/*
 * regs.c: process 1 that stats, lists and opens the nodes of /dev a driver registers,
 * while the kernel's file g9 registers and withdraws them. Words: secs=N, noopen.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>
static char line[4096], first[160];
static double secs = 1;
static volatile int stop;
static volatile unsigned long calls, found, wrong, made, opened;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void bad(const char *what, long v) { if (__sync_fetch_and_add(&wrong, 1) == 0) snprintf(first, sizeof(first), "first: %s %lo", what, v); }
static const char *name[2] = {"/dev/g9a", "/dev/g9b"}, *node[2] = {"/t/na", "/t/nb"};
static const unsigned mode[2][2] = {{020640, 020600}, {020604, 020606}};
static int may(const char *what, int r)
{
    r = r < 0 ? -errno : r;
    __sync_fetch_and_add(&calls, 1);
    if (r >= 0) __sync_fetch_and_add(&found, 1);
    else if (r != -ENOENT && r != -ENXIO) bad(what, r);
    return r;
}
static void *look(void *a)
{
    unsigned seed = (unsigned)(uintptr_t)a * 7919 + 1;
    int noopen = strstr(line, "noopen") != 0;
    struct stat st;
    struct dirent *e;
    char c;
    DIR *d;

    while (!stop) {
        int i = rand_r(&seed) & 1, k = rand_r(&seed) % 6, f;
        if (k < 2) {
            if (may("stat", stat(name[i], &st)) == 0) {
                if (st.st_rdev != makedev(250, 10 + 10 * i)) bad("number", st.st_rdev);
                if (st.st_mode != mode[i][0] && st.st_mode != mode[i][1]) bad("mode", st.st_mode);
            }
        } else if (k == 2) {
            may("chmod", chmod(name[i], mode[i][1] & 07777));
        } else if (k == 3) {
            d = opendir("/dev");
            while (d && (e = readdir(d)) != 0)
                if (e->d_name[0] == 'g' && e->d_name[1] == '9' && (strlen(e->d_name) != 3 || e->d_name[2] < 'a' || e->d_name[2] > 'c')) bad("listed", e->d_name[2]);
            if (d) closedir(d);
        } else if (!noopen) {
            f = may("open", open(k == 4 ? name[i] : node[i], O_RDONLY | O_CLOEXEC));
            if (f < 0) continue;
            __sync_fetch_and_add(&opened, 1);
            if (read(f, &c, 1) != 1) bad("read", errno);
            else if (c != 10 + 10 * i) bad(k == 4 ? "opened by name" : "opened by number", c);
            if (fstat(f, &st)) bad("fstat", errno);
            else if (st.st_rdev != makedev(250, 10) && st.st_rdev != makedev(250, 20) && st.st_rdev != makedev(250, 30)) bad("fstat number", st.st_rdev);
            close(f);
        }
    }
    return 0;
}
static void *make(void *a)
{
    int f = open("/sys/kernel/debug/g9", O_WRONLY), i = (int)(uintptr_t)a;
    while (!stop) { if (pwrite(f, i == 0 ? "a" : "c", 1, 0) != 1) bad("g9", errno); __sync_fetch_and_add(&made, 40); }
    close(f);
    return 0;
}
int main(void)
{
    pthread_t th[8];
    char b[200] = "";
    int f, i, n;

    mount("proc", "/proc", "proc", 0, 0); mount("sys", "/sys", "sysfs", 0, 0); mount("dev", "/dev", "devtmpfs", 0, 0);
    f = open("/proc/cmdline", O_RDONLY); if (f >= 0) { read(f, line, sizeof(line) - 1); close(f); }
    if (strstr(line, "secs=")) secs = atof(strstr(line, "secs=") + 5);
    f = open("/out", O_WRONLY | O_CREAT | O_TRUNC, 0644); dup2(f, 1); dup2(f, 2);
    mount("d", "/sys/kernel/debug", "debugfs", 0, 0);
    if (mount("t", "/t", "tmpfs", 0, "")) printf("tmpfs %d\n", errno);
    umask(0);
    for (i = 0; i < 2; i++) if (mknod(node[i], S_IFCHR | 0666, makedev(250, 10 + 10 * i))) printf("mknod %d\n", errno);
    for (i = 0; i < 8; i++) pthread_create(&th[i], 0, i < 3 ? make : look, (void *)(uintptr_t)i);
    { double t = now() + secs; while (now() < t) usleep(10000); }
    stop = 1;
    for (i = 0; i < 8; i++) pthread_join(th[i], 0);
    f = open("/sys/kernel/debug/g9", O_RDONLY); n = read(f, b, sizeof(b) - 1); b[n > 0 ? n - 1 : 0] = 0; close(f);
    printf("regs: made=%lu calls=%lu found=%lu opened=%lu wrong=%lu %s | %s\n", made, calls, found, opened, wrong, first, b);
    printf("left %d %d\n", access(name[0], F_OK), access(name[1], F_OK));
    printf("end\n"); fflush(stdout); sync();
    reboot(RB_POWER_OFF);
    return 0;
}
