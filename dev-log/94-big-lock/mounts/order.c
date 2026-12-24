/* order.c: process 1 of a guest: two mounts of one disk, unmounted by two
 * programs. The first umount begins first and waits for an operation on its
 * mount (the kernel's word vt=order), the second takes its mount meanwhile, and
 * the flusher is on the disk when the first goes on. Says CUT on the console the
 * moment the last one answers. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
static char buf[65536], line[512];
static void die(const char *w) { printf("FAIL %s: %s\n", w, strerror(errno)); sleep(1); reboot(RB_POWER_OFF); _exit(1); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
int main(void)
{
    int fd, i, rc, lazy; double t;
    const char *f[] = {"/proc/sys/vm/dirty_expire_centisecs", "/proc/sys/vm/dirty_writeback_centisecs"};
    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/m", 0755), mkdir("/m/at", 0755), mkdir("/m/b", 0755), mkdir("/proc", 0755);
    if (mount("proc", "/proc", "proc", 0, NULL) && errno != EBUSY) die("proc");
    fd = open("/proc/cmdline", O_RDONLY); read(fd, line, sizeof line - 1); close(fd); lazy = strstr(line, "lazy=1") ? MNT_DETACH : 0;
    for (i = 0; i < 2; i++) if ((fd = open(f[i], O_WRONLY)) < 0 || write(fd, "20\n", 3) != 3 || close(fd)) die(f[i]);
    if (mount("/dev/disk1", "/m/at", "ext2", 0, NULL) || mount("/m/at", "/m/b", NULL, MS_BIND, NULL)) die("mount");
    if ((fd = open("/m/at/file", O_CREAT | O_WRONLY, 0644)) < 0) die("create");
    for (i = 0; i < 64; i++) { memset(buf, 'a' + i % 26, sizeof buf); if (write(fd, buf, sizeof buf) != sizeof buf) die("write file"); }
    close(fd);
    t = now();
    if (fork() == 0) { usleep(300000); rc = umount2("/m/at", lazy); printf("SECOND %d %s from 0.30 s to %.2f s\n", rc, rc ? strerror(errno) : "ok", now() - t); _exit(0); }
    rc = umount2("/m/b", 0);
    printf("CUT %d %s after %.2f s\n", rc, rc ? strerror(errno) : "ok", now() - t);
    sleep(8); printf("LATE\n"); reboot(RB_POWER_OFF); return 1;
}
