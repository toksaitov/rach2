/* swaplist.c: four processes, each in a mount namespace of its own, that mount
 * a tmpfs, write files in it and unmount it, beside each other for some
 * seconds: the ends of the files meet on the list of swappable tables. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
int main(void)
{
    volatile unsigned long *n = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0); int i, c, st, bad = 0; time_t end;
    mount("dev", "/dev", "devtmpfs", 0, NULL); c = open("/dev/console", O_RDWR); dup2(c, 1); dup2(c, 2);
    end = time(NULL) + 8;
    for (i = 0; i < 4; i++) if (!fork()) {
        int k, f; char p[40]; if (unshare(CLONE_NEWNS)) _exit(1);
        while (time(NULL) < end) { if (mount("t", "/mnt", "tmpfs", 0, NULL)) _exit(2); for (k = 0; k < 8; k++) { sprintf(p, "/mnt/f%d", k); f = open(p, O_CREAT | O_RDWR, 0600); if (write(f, "x", 1) != 1) _exit(3); close(f); } if (umount("/mnt")) _exit(4); __sync_fetch_and_add(n, 1); }
        _exit(0); }
    while (wait(&st) > 0) bad |= st;
    printf("SWAPLIST %lu rounds, status %x\n", *n, bad); fflush(stdout); sync(); reboot(RB_POWER_OFF); return 0;
}
