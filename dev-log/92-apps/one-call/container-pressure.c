/* Fill the name cache with absent names on two disposable mounts. */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/** Stop the guest when a check fails. */
static void fail(const char *what)
{
    perror(what);
    sync(); reboot(RB_POWER_OFF); _exit(1);
}

/** Read monotonic time in nanoseconds. */
static long long ns(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) fail("clock");
    return (long long)t.tv_sec * 1000000000LL + t.tv_nsec;
}

/** Look up an absent name on a mounted volume. */
static void absent(const char *path)
{
    struct stat st;
    if (stat(path, &st) != -1 || errno != ENOENT) fail(path);
}

/** Exercise cache eviction and mount teardown inside a tmpfs root. */
int main(void)
{
    char name[64];
    int i, j;
    long long begin;
    setvbuf(stdout, NULL, _IONBF, 0);
    mkdir("/ext", 0755); mkdir("/box", 0755);
    if (unshare(CLONE_NEWNS)) fail("unshare mount namespace");
    if (mount("tmpfs", "/box", "tmpfs", 0, NULL)) fail("tmpfs root");
    mkdir("/box/ext", 0755);
    if (mount("/ext", "/box/ext", NULL, MS_BIND, NULL)) fail("ext2 bind");
    mkdir("/box/mem", 0755); mkdir("/box/mounts", 0755);
    if (chroot("/box") || chdir("/")) fail("chroot");
    puts("TMPFS ROOT");
    for (i = 0; i < 32; i++) {
        snprintf(name, sizeof(name), "/mounts/m%d", i);
        if (mkdir(name, 0755) || mount("tmpfs", name, "tmpfs", 0, NULL)) fail(name);
    }
    for (i = 0; i < 12288; i++) {
        snprintf(name, sizeof(name), "/ext/negative%d", i);
        absent(name);
    }
    for (i = 0; i < 12288; i++) {
        snprintf(name, sizeof(name), "/mem/negative%d", i);
        absent(name);
    }
    for (j = 0; j < 5; j++) {
        begin = ns();
        for (i = 0; i < 11968; i++) absent("/mem/negative63");
        printf("PENDING %d %.3f us\n", j, (double)(ns() - begin) / 11968000.0);
    }
    for (i = 31; i >= 0; i--) {
        snprintf(name, sizeof(name), "/mounts/m%d", i);
        if (umount(name)) fail(name);
    }
    puts("PENDING DONE");
    sync(); reboot(RB_POWER_OFF); return 1;
}
