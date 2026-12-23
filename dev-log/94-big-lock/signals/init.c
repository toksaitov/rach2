/*
 * init.c: process 1 of a guest: run each program /etc/run names, a line each,
 * and say how each ended and in what time; then copy the files /etc/show
 * names to the console and power off.
 */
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

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static void run(char *line)
{
    char *arg[16], *w;
    int n = 0, st = 0;
    double t = now();
    pid_t pid, got;

    for (w = strtok(line, " \n"); w && n < 15; w = strtok(NULL, " \n")) {
        arg[n++] = w;
    }
    arg[n] = NULL;
    if (n == 0 || arg[0][0] == '#') {
        return;
    }
    printf("run: %s\n", arg[0]);
    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        setsid();
        execv(arg[0], arg);
        printf("run: exec %s: %s\n", arg[0], strerror(errno));
        _exit(127);
    }
    while ((got = wait(&st)) != pid && (got > 0 || errno == EINTR)) {
    }
    printf("run: %s: %s %d in %.0f ms\n", arg[0], WIFSIGNALED(st) ? "signal" : "status",
           WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st), now() - t);
    fflush(stdout);
}

static void show(const char *path)
{
    char buf[4096];
    ssize_t n;
    int fd = open(path, O_RDONLY);

    printf("show: %s\n", path);
    fflush(stdout);
    while (fd >= 0 && (n = read(fd, buf, sizeof(buf))) > 0) {
        (void)write(1, buf, (size_t)n);
    }
    if (fd >= 0) {
        close(fd);
    }
    printf("show: end\n");
    fflush(stdout);
}

int main(void)
{
    char line[512];
    FILE *f;

    if (getpid() != 1) {
        return 1;
    }
    mkdir("/proc", 0755);
    mkdir("/dev", 0755);
    mkdir("/mnt", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("debugfs", "/mnt", "debugfs", 0, NULL);
    setenv("PATH", "/sbin:/musl", 1);
    f = fopen("/etc/run", "r");
    while (f && fgets(line, sizeof(line), f)) {
        run(line);
    }
    if (f) {
        fclose(f);
    }
    f = fopen("/etc/show", "r");
    while (f && fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\n")] = '\0';
        show(line);
    }
    printf("run: end\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 0;
}
