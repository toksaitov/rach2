/*
 * init.c: process 1 of the guests of this folder: mounts what the programs
 * need, runs /sbin/prog with the argument in /sbin/arg and powers the machine
 * off.
 */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void)
{
    char arg[64] = "";
    char *argv[] = {"prog", arg, NULL}, *envp[] = {"PATH=/sbin", NULL};
    int fd = open("/sbin/arg", O_RDONLY), status = 0;
    pid_t pid;

    if (fd >= 0) {
        status = read(fd, arg, sizeof(arg) - 1);
        arg[strcspn(arg, "\n")] = 0;
        close(fd);
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    (void)mount("proc", "/proc", "proc", 0, NULL);
    (void)mount("sysfs", "/sys", "sysfs", 0, NULL);
    (void)mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
    pid = fork();
    if (pid == 0) {
        execve("/sbin/prog", argv, envp);
        _exit(127);
    }
    while (waitpid(pid, &status, 0) != pid) {
    }
    printf("init: status %#x\n", status);
    reboot(RB_POWER_OFF);
    return 0;
}
