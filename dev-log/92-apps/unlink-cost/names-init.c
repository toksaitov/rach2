/*
 * names-init.c: a root's init that runs namesmusl on the first disk, an empty
 * ext2, for the seconds that `names.seconds=N` on the kernel's line gives,
 * with the second disk as swap, prints how it ended and powers off.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void)
{
    char line[1024] = "", seconds[16] = "60";
    const char *at;
    int fd = open("/proc/cmdline", O_RDONLY), status = -1;
    pid_t child, got;

    if (fd >= 0 && read(fd, line, sizeof(line) - 1) > 0 && (at = strstr(line, "names.seconds="))) {
        sscanf(at, "names.seconds=%15[0-9]", seconds);
    }
    child = fork();
    if (child == 0) {
        execl("/sbin/namesmusl", "namesmusl", "ext2", "/dev/disk0", seconds, "/dev/disk1",
              (char *)0);
        _exit(127);
    }
    while ((got = wait(&status)) != child && (got > 0 || errno == EINTR)) {
    }
    printf("names-init: namesmusl ended with status %d\n", status);
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
