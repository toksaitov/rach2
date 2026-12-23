/* Process 1: each program in turn, the checker's state after it, and power off. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
extern char **environ;
static void show(const char *path)
{
    char b[4096];
    int fd = open(path, O_RDONLY);
    long n;
    if (fd < 0) { printf("init: %s: %s\n", path, strerror(errno)); return; }
    while ((n = read(fd, b, sizeof(b))) > 0) (void)!write(1, b, n);
    close(fd);
}
static void run(int limit, const char *const *av)
{
    int st = 0, i;
    pid_t pid;
    printf("init: begin: %s\n", av[0]);
    pid = fork();
    if (pid == 0) { setpgid(0, 0); execve(av[0], (char *const *)av, environ); _exit(127); }
    for (i = 0; i < limit * 10 && waitpid(pid, &st, WNOHANG) == 0; i++) usleep(100000);
    if (i == limit * 10) { printf("init: hung: %s\n", av[0]); kill(-pid, SIGKILL); waitpid(pid, &st, 0); }
    printf("init: end: %s: status %x after %d.%d s\n", av[0], st, i / 10, i % 10);
    show("/proc/lockdep_stats");
}
#define RUN(limit, ...) do { static const char *const a[] = {__VA_ARGS__, NULL}; run(limit, a); } while (0)
int main(void)
{
    char line[1024] = "";
    int fd;
    setvbuf(stdout, NULL, _IONBF, 0);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sys", "/sys", "sysfs", 0, NULL);
    mount("debug", "/sys/kernel/debug", "debugfs", 0, NULL);
    mkdir("/dev/shm", 01777);
    fd = open("/proc/cmdline", O_RDONLY);
    (void)!read(fd, line, sizeof(line) - 1);
    close(fd);
    show("/proc/partitions");
    show("/proc/lockdep_stats");
    if (strstr(line, "inject")) {
        fd = open("/sys/kernel/debug/lockdep/inject", O_WRONLY);
        printf("init: inject: %ld\n", (long)write(fd, "abba", 4));
    }
#define ON(n) strstr(line, "+" n)
    if (ON("missing")) RUN(120, "/sbin/missing-pages");
    if (ON("heap")) RUN(120, "/sbin/heap-cross");
    if (ON("race")) RUN(300, "/sbin/race");
    if (ON("protect")) RUN(200, "/sbin/protect");
    if (ON("net")) RUN(90, "/sbin/netusb", "/dev/disk3", "28");
    if (ON("short")) RUN(150, "/sbin/short");
    if (ON("swap")) RUN(400, "/sbin/swapvmamusl", "/dev/disk2");
    puts("init: graph:");
    show("/proc/lockdep");
    puts("init: classes and orders:");
    show("/proc/lockdep_stats");
    puts("init: all done");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
