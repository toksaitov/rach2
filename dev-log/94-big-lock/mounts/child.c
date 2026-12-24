/* child.c: process 1 of a guest: the unmount of a disk on which a tmpfs was
 * mounted that has left the view by a lazy unmount and is still held, by an open
 * file (held=file), by a working directory (held=cwd) or by nothing (held=none).
 * It says CUT on the console the moment the unmount answers. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
static char line[512], buf[65536];
static void die(const char *w) { printf("FAIL %s: %s\n", w, strerror(errno)); sleep(1); reboot(RB_POWER_OFF); _exit(1); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
int main(void)
{
    int fd, rc, i, lazy;
    double t;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/m", 0755), mkdir("/m/at", 0755), mkdir("/proc", 0755), mkdir("/dev", 0755);
    if (mount("proc", "/proc", "proc", 0, NULL) && errno != EBUSY) die("proc");
    if (access("/dev/disk1", 0) && access("/dev/vdb", 0)) mount("dev", "/dev", "devtmpfs", 0, NULL);
    fd = open("/proc/cmdline", O_RDONLY);
    if (fd < 0 || read(fd, line, sizeof(line) - 1) <= 0) die("cmdline");
    close(fd);
    lazy = strstr(line, "lazy=1") ? MNT_DETACH : 0;
    { const char *d = access("/dev/disk1", 0) ? "/dev/vdb" : "/dev/disk1"; if (mount(d, "/m/at", "ext2", 0, NULL) && mount(d, "/m/at", "ext4", 0, NULL)) die("mount"); }
    if (mkdir("/m/at/d", 0755) || mount("t", "/m/at/d", "tmpfs", 0, NULL)) die("child");
    if (strstr(line, "held=file") && open("/m/at/d/x", O_CREAT | O_RDWR, 0644) < 0) die("open");
    if (strstr(line, "held=cwd") && chdir("/m/at/d")) die("chdir");
    if (umount2("/m/at/d", MNT_DETACH)) die("detach");
    if ((fd = open("/m/at/file", O_CREAT | O_WRONLY, 0644)) < 0) die("create");
    for (i = 0; i < 64; i++) {
        memset(buf, 'a' + i % 26, sizeof(buf));
        if (write(fd, buf, sizeof(buf)) != sizeof(buf)) die("write file");
    }
    close(fd);
    t = now();
    rc = umount2("/m/at", lazy);
    printf("CUT %d %s after %.2f s\n", rc, rc ? strerror(errno) : "ok", now() - t);
    sleep(8);
    printf("LATE\n");
    reboot(RB_POWER_OFF);
    return 1;
}
