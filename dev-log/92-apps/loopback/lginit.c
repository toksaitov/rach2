/*
 * lginit.c: init of the Linux guest that runs tcplatemusl beside Rach2's:
 * mount /dev and /proc, bring lo up, run /tcplate, power off.
 */
#include <fcntl.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

/**
 * Run /tcplate with init's arguments, which the kernel takes from its
 * command line after "--", its output on the first serial line, and power
 * the machine off when it ends, printing its exit status first.
 */
int main(int argc, char **argv)
{
    struct ifreq ifr;
    int fd, status = -1;
    pid_t pid;

    (void)argc;
    mount("devtmpfs", "/dev", "devtmpfs", 0, 0);
    mount("proc", "/proc", "proc", 0, 0);
    fd = open("/dev/ttyS0", O_RDWR);
    if (fd >= 0) {
        dup2(fd, 0);
        dup2(fd, 1);
        dup2(fd, 2);
    }
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&ifr, 0, sizeof(ifr));
    strcpy(ifr.ifr_name, "lo");
    ioctl(fd, SIOCGIFFLAGS, &ifr);
    ifr.ifr_flags |= IFF_UP;
    if (ioctl(fd, SIOCSIFFLAGS, &ifr) != 0)
        perror("lginit: lo");
    close(fd);
    printf("lginit: cpus %ld\n", sysconf(_SC_NPROCESSORS_ONLN));
    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        argv[0] = "/tcplate";
        execv("/tcplate", argv);
        perror("lginit: exec");
        _exit(127);
    }
    waitpid(pid, &status, 0);
    printf("lginit: exit %d\n", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
