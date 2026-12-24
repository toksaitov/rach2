/* errstate.c: process 1. Hangs of the fake i915 are asked for by i915_wedged
 * while others read the kept error state in /sys and debugfs and drop it. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <time.h>
#include <unistd.h>
static volatile int quit;
static volatile long asked, drops, texts, none, bad, errs;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static const char *const W = "/sys/kernel/debug/dri/0/i915_wedged", *const D = "/sys/kernel/debug/dri/0/i915_error_state", *const S = "/sys/class/drm/card0/error";
static int put(const char *p) { int fd = open(p, O_WRONLY), rc; if (fd < 0) return -errno; rc = write(fd, "1", 1) < 0 ? -errno : 0; close(fd); return rc; }
static void *ask(void *a) { while (!quit) { if (put(W)) errs++; else asked++; } return 0; }
static void *drop(void *a) { while (!quit) { put((drops & 1) ? D : S); drops++; } return 0; }
static void *look(void *a)
{
    const char *p = a ? D : S;
    static __thread char b[262144], first[128];
    while (!quit) {
        int fd = open(p, O_RDONLY), n = 0, k;
        if (fd < 0) { errs++; continue; }
        while (n < (int)sizeof b - 1 && (k = read(fd, b + n, sizeof b - 1 - n)) > 0) n += k;
        close(fd);
        b[n] = 0;
        if (n == 0 || !strncmp(b, "No error state", 14)) { none++; continue; }
        if (strncmp(b, "GPU HANG: ecode ", 16) || !strstr(b, "Kernel: ") || (int)strlen(b) != n || !strstr(b, "Reset count: ")) { if (!bad++) printf("errst: %s: %d bytes: %.60s\n", p, n, b); }
        else texts++;
    }
    return 0;
}
int main(void)
{
    pthread_t t[8]; double end; int i;
    setvbuf(stdout, 0, _IOLBF, 0);
    mount("proc", "/proc", "proc", 0, 0); mount("sysfs", "/sys", "sysfs", 0, 0); mount("debugfs", "/sys/kernel/debug", "debugfs", 0, 0);
    printf("errst: %d %d %d\n", access(W, F_OK), access(D, F_OK), access(S, F_OK));
    pthread_create(&t[0], 0, ask, 0); pthread_create(&t[1], 0, drop, 0);
    for (i = 2; i < 6; i++) pthread_create(&t[i], 0, look, (void *)(long)(i & 1));
    for (end = now() + 10; now() < end;) sleep(1);
    quit = 1;
    for (i = 0; i < 6; i++) pthread_join(t[i], 0);
    printf("ROW error state: %ld hangs asked, %ld drops, %ld texts, %ld without one, %ld wrong, %ld errors\n", asked, drops, texts, none, bad, errs);
    sync(); reboot(RB_POWER_OFF); return 0;
}
