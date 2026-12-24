/* fdwatch.c: process 1 that watches a file of a tmpfs, then one of a KRFFS volume, through its descriptor's link
 * in /proc, with the volume mounted. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <unistd.h>
static void one(const char *file, int in)
{
    char link[64]; int f = open(file, O_RDWR | O_CREAT, 0644), wd;
    write(f, "x", 1); snprintf(link, 64, "/proc/self/fd/%d", f);
    printf("%s: about to watch\n", file); fflush(stdout); fsync(1);
    wd = inotify_add_watch(in, link, IN_MODIFY); printf("%s: %d %s\n", file, wd, wd < 0 ? strerror(errno) : ""); fflush(stdout); fsync(1);
}
int main(void)
{
    int in;
    freopen("/out", "w", stdout); mkdir("/e", 0755);
    mount("proc", "/proc", "proc", 0, 0); mount("dev", "/dev", "devtmpfs", 0, 0); mount("t", "/t", "tmpfs", 0, 0);
    printf("krffs %d\n", mount("/dev/disk1", "/e", "krffs", 0, "") ? errno : 0);
    in = inotify_init(); one("/t/file", in); one("/e/file", in);
    printf("end\n"); fflush(stdout); sync(); reboot(RB_POWER_OFF); return 0;
}
