/* wlinit.c: ../sockets/wlstress.c as process 1 of a guest, for the seconds that
 * wl.s=N on the kernel's line gives. */
#define main wl_main
#include "../sockets/wlstress.c"
#undef main
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <unistd.h>

int main(void)
{
    char line[1024] = "", *p, *args[] = {"wlstress", "3", 0};
    int fd, rc;

    mount("proc", "/proc", "proc", 0, 0);
    mount("sys", "/sys", "sysfs", 0, 0);
    mount("dev", "/dev", "devtmpfs", 0, 0);
    fd = open("/proc/cmdline", O_RDONLY);
    if (read(fd, line, sizeof(line) - 1) > 0 && (p = strstr(line, "wl.s=")))
        args[1] = strtok(p + 5, " \n");
    rc = wl_main(2, args);
    printf("netdevs: wlstress returned %d\n", rc);
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 0;
}
