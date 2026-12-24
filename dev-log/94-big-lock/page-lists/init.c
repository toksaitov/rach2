/*
 * init.c: process 1 of a guest that has one program: mounts what /sbin/prog
 * needs, runs it with the argument in /sbin/arg and powers off.
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <unistd.h>

/** Run the program and power off, whatever it answers. */
int main(void)
{
    char arg[64] = "", *argv[] = {"prog", arg, NULL}, *envp[] = {"PATH=/sbin", NULL};
    int fd = open("/sbin/arg", O_RDONLY), status = 0;

    if (fd >= 0) {
        if (read(fd, arg, sizeof(arg) - 1) < 0) {
            perror("init: /sbin/arg");
        }
        close(fd);
    }
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
    mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
    if (fork() == 0) {
        execve("/sbin/prog", argv, envp);
        perror("init: /sbin/prog");
        _exit(127);
    }
    wait(&status);
    printf("init: status 0x%x\n", status);
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 1;
}
