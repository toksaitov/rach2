/*
 * crowd.c: process 1 that times walks which ask the one sequence, and binds, beside
 * threads that rename without end. Words: secs=N, ren=N renaming threads.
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
#include <time.h>
#include <unistd.h>
static char line[4096];
static volatile int stop;
static double secs = 2;
static unsigned long renames[8], rmax[8];
static struct { unsigned long n, bad, max, sum, late; } w[4];
static unsigned long us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000ul + t.tv_nsec / 1000; }
static void *ren(void *a)
{
    int i = (int)(uintptr_t)a, k = 0;
    char p[2][32];
    snprintf(p[0], 32, "/t/r%dx", i); snprintf(p[1], 32, "/t/r%dy", i);
    close(open(p[0], O_WRONLY | O_CREAT, 0644));
    while (!stop) {
        unsigned long t = us();
        if (rename(p[k], p[!k])) { printf("rename %d\n", errno); break; }
        t = us() - t; if (t > rmax[i]) rmax[i] = t;
        k = !k; renames[i]++;
    }
    return 0;
}
static int act(int k)
{
    struct stat st;
    int f;
    if (k == 0) return stat("../../../t/a/b/f", &st) || st.st_size != 3;
    if (k == 1) return mount("/t/a", "/t/m", 0, MS_BIND, 0) || umount2("/t/m", MNT_DETACH);
    if (k == 2) { f = open("../../../t/a/b/new", O_CREAT | O_WRONLY | O_EXCL, 0600); if (f < 0) return 1; close(f); return unlink("../../../t/a/b/new"); }
    return stat("/t/a/b/f", &st) || st.st_size != 3;
}
static void *walk(void *a)
{
    int k = (int)(uintptr_t)a;
    while (!stop) {
        unsigned long t = us();
        int r = act(k);
        t = us() - t;
        w[k].n++; w[k].sum += t; w[k].bad += r != 0; w[k].late += t > 20000;
        if (t > w[k].max) w[k].max = t;
        usleep(200);
    }
    return 0;
}
int main(void)
{
    static const char *const name[4] = {"stat above", "bind+umount", "create above", "stat"};
    unsigned long all = 0, m = 0;
    pthread_t th[16];
    int f, i, n = 4;
    mount("proc", "/proc", "proc", 0, 0);
    f = open("/proc/cmdline", O_RDONLY); if (f >= 0) { read(f, line, sizeof(line) - 1); close(f); }
    if (strstr(line, "secs=")) secs = atof(strstr(line, "secs=") + 5);
    if (strstr(line, "ren=")) n = atoi(strstr(line, "ren=") + 4);
    f = open("/out", O_WRONLY | O_CREAT | O_TRUNC, 0644); dup2(f, 1); dup2(f, 2);
    if (mount("t", "/t", "tmpfs", 0, "")) printf("tmpfs %d\n", errno);
    mkdir("/t/a", 0755); mkdir("/t/a/b", 0755); mkdir("/t/m", 0755);
    f = open("/t/a/b/f", O_WRONLY | O_CREAT, 0644); write(f, "abc", 3); close(f);
    if (chdir("/t/a/b")) printf("chdir %d\n", errno);
    for (i = 0; i < n; i++) pthread_create(&th[i], 0, ren, (void *)(uintptr_t)i);
    for (i = 0; i < 4; i++) pthread_create(&th[8 + i], 0, walk, (void *)(uintptr_t)i);
    usleep((useconds_t)(secs * 1e6)); stop = 1;
    for (i = 0; i < 4; i++) pthread_join(th[8 + i], 0);
    for (i = 0; i < n; i++) { pthread_join(th[i], 0); all += renames[i]; if (rmax[i] > m) m = rmax[i]; }
    for (i = 0; i < 4; i++) printf("%-12s n=%lu bad=%lu mean=%lu max=%lu us over 20 ms=%lu\n", name[i], w[i].n, w[i].bad, w[i].n ? w[i].sum / w[i].n : 0, w[i].max, w[i].late);
    printf("renames=%lu max=%lu us\nend\n", all, m); fflush(stdout); sync();
    reboot(RB_POWER_OFF);
    return 0;
}
