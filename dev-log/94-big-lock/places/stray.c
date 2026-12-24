/*
 * stray.c: process 1 whose threads walk to files on and beside /k, on which another mounts and
 * unmounts a KRFFS volume without end. Words: secs=N.
 */
#define _GNU_SOURCE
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
#include <sys/statfs.h>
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
static void *walk(void *a)
{
    int k = (int)(uintptr_t)a, f;
    char b[64], n[64];
    snprintf(n, sizeof(n), "../../k/new%d", k);
    while (!stop) {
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
        f = open(n, O_CREAT | O_EXCL | O_WRONLY, 0600);
        if (f >= 0) { INC(made); close(f); if (unlink(n) && errno != ENOENT) bad("unlink", errno); }
        else if (errno != EEXIST) bad("create", errno);
    }
    return 0;
}
int main(void)
{
    pthread_t th[6];
    int f, i;
    double t;
    mount("proc", "/proc", "proc", 0, 0); mount("dev", "/dev", "devtmpfs", 0, 0);
    f = open("/proc/cmdline", O_RDONLY); if (f >= 0) { read(f, line, sizeof(line) - 1); close(f); }
    if (strstr(line, "secs=")) secs = atof(strstr(line, "secs=") + 5);
    f = open("/out", O_WRONLY | O_CREAT | O_TRUNC, 0644); dup2(f, 1); dup2(f, 2);
    mkdir("/t/a", 0755); mkdir("/k", 0755); mkdir("/k/d", 0755);
    f = open("/k/d/f", O_WRONLY | O_CREAT, 0644); write(f, "ab\n", 3); close(f);
    if (mount("/dev/disk1", "/k", "krffs", 0, "")) printf("mount %d\n", errno);
    mkdir("/k/d", 0755); f = open("/k/d/f", O_WRONLY | O_CREAT, 0644); if (write(f, "krffs!\n", 7) != 7) printf("write %d\n", errno); close(f);
    if (umount("/k")) printf("umount %d\n", errno);
    if (chdir("/t/a")) printf("chdir %d\n", errno);
    for (i = 0; i < 6; i++) pthread_create(&th[i], 0, walk, (void *)(uintptr_t)i);
    for (t = now() + secs; now() < t;) {
        if (mount("/dev/disk1", "/k", "krffs", 0, "")) { bad("mount", errno); break; }
        mounts++;
        usleep(300);
        while (umount("/k")) { if (errno != EBUSY) { bad("umount", errno); break; } busy++; if (now() > t + 5) break; usleep(50); }
        usleep(300);
    }
    stop = 1;
    for (i = 0; i < 6; i++) pthread_join(th[i], 0);
    printf("stray: mounts=%lu busy=%lu on=%lu off=%lu made=%lu wrong=%lu %s\nend\n", mounts, busy, on, off, made, wrong, first);
    fflush(stdout); sync();
    reboot(RB_POWER_OFF);
    return 0;
}
