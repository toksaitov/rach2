/* synput.c: as process 1, three processes that ask for names of /sys and /dev beside one whose sync() gives the cached names back, 4 s, then the power off */
#include <stdio.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
int main(void)
{
    static const char *const names[] = {"/sys/devices/system/cpu/cpu0", "/sys/class/net/lo", "/sys/devices/virtual", "/sys/block", "/dev/null", "/sys/devices/system"};
    struct stat st; int k, i, bad = 0; time_t end = time(0) + 4;
    mkdir("/sys", 0755); mkdir("/dev", 0755);
    mount("sys", "/sys", "sysfs", 0, 0); mount("dev", "/dev", "devtmpfs", 0, 0);
    for (i = 0; i < 6; i++) if (stat(names[i], &st)) printf("synput: %s is not there\n", names[i]);
    fflush(stdout);
    for (k = 0; k < 4; k++) if (fork() == 0) {
        long n = 0;
        while (time(0) < end) { if (k == 3) sync(); else for (i = 0; i < 6; i++, n++) if (stat(names[i], &st)) bad = 1; }
        printf("synput: process %d: %ld names, %s\n", k, n, bad ? "one was not found" : "all found"); fflush(stdout); _exit(0);
    }
    while (wait(0) > 0) {}
    printf("synput: done\n"); fflush(stdout);
    reboot(RB_POWER_OFF);
    return 0;
}
