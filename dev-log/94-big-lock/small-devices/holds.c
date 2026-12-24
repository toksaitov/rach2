/*
 * holds.c: how often an open, a read or a write, an ioctl and a close of each
 * small device takes the big lock: each 100 times as the init of a guest, by the
 * thread's row of debugfs's bkl/calls; first as they are, then with an
 * inotify watch on /dev, as udev has. It powers the guest off. Run by root on
 * a system that is up, it leaves the machine as it is.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define TIMES 100
static char text[1 << 18];
static int calls = -1;

static void choose(void)
{
    char line[64];
    snprintf(line, sizeof(line), "thread %d", (int)syscall(SYS_gettid));
    write(calls, line, strlen(line));
}
/* The holds since the last choice in all of the thread's calls but the two that
 * read the counts. */
static unsigned holds(void)
{
    unsigned n, count, wall, held, us, sum = 0;
    char kind[16], *at;
    ssize_t got = pread(calls, text, sizeof(text) - 1, 0);
    text[got > 0 ? got : 0] = 0;
    for (at = strtok(text, "\n"); at; at = strtok(NULL, "\n"))
        if (sscanf(at, "%15s %u %u %u %u %u", kind, &n, &count, &wall, &held, &us) == 6 &&
            (int)n != SYS_pread64 && (int)n != SYS_write) sum += held;
    return sum;
}
static struct dev { const char *path; int flags; unsigned long ask; } devs[] = {
    {"/dev/dsp", O_WRONLY, 0x80045017u}, {"/dev/mixer", O_RDWR, 0x80044D00u},
    {"/dev/rtc0", O_RDONLY, 0x80247009u}, {"/dev/rfkill", O_RDWR, 0x5201u},
    {"/dev/wsim", O_RDWR, 0}, {"/dev/kmsg", O_RDWR, 0}, {"/dev/mem", O_RDONLY, 0},
    {"/dev/watchdog", O_RDWR, 0}, {"/dev/loop-control", O_RDWR, 0x4C82u}, {"/fb", O_RDWR, 0},
    {"/dev/null", O_RDWR, 0},
};
static void one(const struct dev *d, const char *how)
{
    int fds[TIMES], i, n = strstr(d->path, "dsp") || strstr(d->path, "wsim") || d->path[1] == 'f' ? 4 : TIMES;
    unsigned opened, asked, closed;
    char b[256];
    choose();
    for (i = 0; i < n; i++) fds[i] = open(d->path, d->flags | O_NONBLOCK);
    opened = holds();
    if (fds[0] < 0) { printf("holds: %s: %s\n", d->path, strerror(errno)); return; }
    choose();
    for (i = 0; i < TIMES; i++) d->ask ? ioctl(fds[0], d->ask, b) : read(fds[0], b, 64);
    asked = holds();
    choose();
    for (i = 0; i < n; i++) close(fds[i]);
    closed = holds();
    printf("holds: %-9s %-18s %3d opens %3u, 100 %s %3u, %3d closes %3u\n", how, d->path, n, opened,
           d->ask ? "ioctls" : "reads", asked, n, closed);
}
int main(void)
{
    unsigned i;
    mkdir("/dev", 0755); mkdir("/g", 0755);
    if (getpid() == 1) mount("dev", "/dev", "devtmpfs", 0, "");
    mount("g", "/g", "debugfs", 0, "");
    calls = open("/g/bkl/calls", O_RDWR);
    for (i = 0; i < sizeof(devs) / sizeof(devs[0]); i++) one(&devs[i], "plain");
    inotify_add_watch(inotify_init(), "/dev/zero", IN_CLOSE_WRITE);
    for (i = 0; i < sizeof(devs) / sizeof(devs[0]); i++) one(&devs[i], "watched");
    printf("holds: end\n");
    if (getpid() == 1) reboot(RB_POWER_OFF);
    umount("/g");
    rmdir("/g");
    return 0;
}
