/* session.c: process 1 of a small desktop: the ext2 disk as the root, then the script on it. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
int main(void)
{
    int s;
    mount("dev", "/dev", "devtmpfs", 0, 0);
    if (mount("/dev/disk0", "/mnt", "ext2", 0, 0))
        printf("sess: disk: %s\n", strerror(errno));
    mkdir("/proc", 0755);
    mkdir("/sys", 0755);
    mkdir("/run", 0755);
    mkdir("/nix", 0755);
    mkdir("/etc", 0755);
    mkdir("/root", 0700);
    mount("proc", "/proc", "proc", 0, 0);
    mount("sys", "/sys", "sysfs", 0, 0);
    mount("debug", "/sys/kernel/debug", "debugfs", 0, 0);
    mount("tmp", "/tmp", "tmpfs", 0, 0);
    mount("run", "/run", "tmpfs", 0, 0);
    mkdir("/dev/shm", 01777);
    mount("shm", "/dev/shm", "tmpfs", 0, 0);
    mkdir("/dev/pts", 0755);
    mount("pts", "/dev/pts", "devpts", 0, 0);
    if (mount("/mnt/nix", "/nix", 0, MS_BIND, 0) || mount("/mnt/etc", "/etc", 0, MS_BIND, 0))
        printf("sess: bind: %s\n", strerror(errno));

    fflush(stdout);
    if (fork() == 0) {
        execl("/mnt/bin/bash", "bash", "/mnt/session", (char *)0);
        printf("sess: bash: %s\n", strerror(errno));
        _exit(1);
    }
    while (wait(&s) > 0 || errno == EINTR) {
    }
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
