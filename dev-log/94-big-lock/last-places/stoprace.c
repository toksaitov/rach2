/*
 * stoprace.c: forced races of reboot(2), as a guest's init that stops the
 * machine: `only=unmounts`, a volume unmounted beside the
 * shutdown that writes it, and `only=twice`, four calls at once. The verdict is
 * the shutdown's own lines and the state of the volume after (stoprace.sh).
 */
#define _GNU_SOURCE
#include "crew.h"

#define AT "/mnt/a"

/* A file of 1 MiB, whose pages the shutdown is to write. */
static void fill(void)
{
    static char b[4096];
    int fd = open(AT "/f", O_RDWR | O_CREAT, 0644), i;
    memset(b, 'a', sizeof(b));
    for (i = 0; fd >= 0 && i < 256; i++) if (write(fd, b, sizeof(b)) != (ssize_t)sizeof(b)) bad("write", errno, i);
    if (fd < 0) bad("open", errno, 0); else close(fd);
}
/* The unmount begins 200 ms after the shutdown, which waits half a second
 * between its choice of the volume and its write. */
static void unmounts(void)
{
    if (fork() == 0) {
        pin(1);
        while (!sh->go) sched_yield();
        usleep(200000);
        if (umount(AT) != 0) bad("umount", errno, 0);
        printf("stoprace: the unmount returned\n");
        fflush(stdout);
        for (;;) pause();
    }
    pin(0);
    sh->go = 1;
    reboot(RB_POWER_OFF);
    bad("the return of reboot", errno, 0);
}
static void twice_thread(int me)
{
    pin(me);
    meet(THREADS, 0);
    reboot(RB_POWER_OFF);
    bad("the return of reboot", errno, me);
}
static void twice(void) { crew(twice_thread); }

int main(void)
{
    char cmd[512] = "";
    crew_name = "stoprace";
    mkdir("/proc", 0755); mkdir("/dev", 0755); mkdir(AT, 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    slurp("/proc/cmdline", cmd, sizeof(cmd));
    if (mount("/dev/disk0", AT, "ext2", 0, NULL) != 0) bad("the first mount", errno, 0);
    fill();
    if (strstr(cmd, "only=unmounts")) unmounts(); else twice();
    for (;;) pause();
}
