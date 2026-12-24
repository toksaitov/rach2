/* opens.c: process 1. Each node of the cards and the camera is opened a
 * thousand times; bkl/calls says how many of the opens took the big lock. */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <unistd.h>
static void put(const char *p, const char *s) { int fd = open(p, O_WRONLY); if (fd < 0 || write(fd, s, strlen(s)) < 0) printf("opens: %s: no write\n", p); if (fd >= 0) close(fd); }
static void show(void) { static char b[65536]; int fd = open("/sys/kernel/debug/bkl/calls", O_RDONLY), n = 0, k; char *l; while (fd >= 0 && (k = read(fd, b + n, sizeof b - 1 - n)) > 0) n += k; b[n] = 0; close(fd); for (l = strtok(b, "\n"); l; l = strtok(0, "\n")) printf("  %s\n", l); }
static void many(const char *p) { int i, fd, bad = 0; put("/sys/kernel/debug/bkl/calls", "0"); for (i = 0; i < 1000; i++) { fd = open(p, O_RDWR); if (fd < 0) bad++; else close(fd); } printf("ROW %s: %d of 1000 failed\n", p, bad); show(); }
int main(void)
{
    char p[300]; DIR *d; struct dirent *e;
    mkdir("/proc", 0755); mkdir("/sys", 0755); mount("proc", "/proc", "proc", 0, 0); mount("sysfs", "/sys", "sysfs", 0, 0); mount("debugfs", "/sys/kernel/debug", "debugfs", 0, 0);
    sleep(1);
    if ((d = opendir("/dev/dri"))) while ((e = readdir(d))) if (e->d_name[0] != '.') { snprintf(p, sizeof p, "/dev/dri/%s", e->d_name); many(p); }
    many("/dev/video0"); many("/dev/kvm");
    fflush(stdout); sync(); reboot(RB_POWER_OFF); return 0;
}
