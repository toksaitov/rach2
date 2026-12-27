/* plug.c: the init of a guest whose memory is used up while plug.py adds
 * virtio devices to it. It fills pipes until a write finds no frame, holds them
 * for plug.hold=N seconds, 7 unless given, gives them back, and says which
 * devices are there then. A thread echoes what comes on /dev/hvc0, which was
 * there before. Its own pages are locked and it may not be ended, so that
 * nothing frees a frame meanwhile. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define PIPES 100000

static char block[1 << 16], cmd[4096];
static int held[2 * PIPES];

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void *echo(void *arg)
{
    int fd = *(int *)arg;
    char some[64];
    ssize_t n;

    while ((n = read(fd, some, sizeof(some))) > 0) {
        if (write(fd, some, (size_t)n) != n) {
            printf("PLUG echo: %s\n", strerror(errno));
        }
    }
    return NULL;
}

/* The console that was there at the start, in raw mode, and its echo. */
static void first_console(void)
{
    static int fd;
    struct termios raw;
    pthread_t thread;
    int i;

    for (i = 0; i < 30 && access("/dev/hvc0", F_OK) != 0; i++) {
        usleep(100000); /* the driver's thread makes it, once init runs */
    }
    fd = open("/dev/hvc0", O_RDWR | O_NOCTTY);
    if (fd < 0 || tcgetattr(fd, &raw) != 0) {
        printf("PLUG hvc0: %s\n", strerror(errno));
        return;
    }
    cfmakeraw(&raw);
    tcsetattr(fd, TCSANOW, &raw);
    pthread_create(&thread, NULL, echo, &fd);
}

/* Take every frame with pipes; how many it took. */
static int use_up(void)
{
    double since = now();
    int at = 0, fd[2];

    while (at < 2 * PIPES && pipe2(fd, O_NONBLOCK) == 0) {
        held[at++] = fd[0];
        held[at++] = fd[1];
        since = now();
        if (write(fd[1], block, sizeof(block)) < 0) {
            break;
        }
    }
    printf("PLUG used up: %s after %.2f s, %d MiB in pipes\n", strerror(errno), now() - since,
           at / 32);
    return at;
}

static void list(const char *dir, const char *want)
{
    DIR *d = opendir(dir);
    struct dirent *e;

    printf("PLUG %s:", dir);
    while (d && (e = readdir(d)) != NULL) {
        if (e->d_name[0] != '.' && strstr(e->d_name, want)) {
            printf(" %s", e->d_name);
        }
    }
    printf("\n");
    if (d) {
        closedir(d);
    }
}

int main(void)
{
    struct rlimit files = { 2 * PIPES + 64, 2 * PIPES + 64 };
    int fd, at, i, hold = 7;
    char name[16], *p;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/proc", 0755);
    mount("none", "/proc", "proc", 0, 0);
    mount("none", "/dev", "devtmpfs", 0, 0);
    mount("none", "/sys", "sysfs", 0, 0);
    fd = open("/proc/cmdline", O_RDONLY);
    if (read(fd, cmd, sizeof(cmd) - 1) > 0 && (p = strstr(cmd, "plug.hold=")) != NULL) {
        hold = atoi(p + 10);
    }
    close(fd);
    first_console();
    fd = open("/proc/self/oom_score_adj", O_WRONLY);
    if (write(fd, "-1000", 5) < 0 || setrlimit(RLIMIT_NOFILE, &files) != 0) {
        printf("PLUG start: %s\n", strerror(errno));
    }
    memset(held, 0, sizeof(held));
    memset(block, 1, sizeof(block));
    mlockall(MCL_CURRENT);
    printf("PLUG ready\n");
    sleep(1);
    at = use_up();
    sleep((unsigned int)hold);
    printf("PLUG frees\n");
    while (at > 0) {
        close(held[--at]);
    }
    for (i = 0; i < 30 && (access("/dev/hvc1", F_OK) != 0 || access("/dev/hvc2", F_OK) != 0); i++) {
        usleep(100000);
    }
    usleep(300000);
    list("/dev", "hvc");
    list("/dev", "vport");
    list("/dev/virtio-ports", "");
    list("/sys/bus/virtio/devices", "");
    for (i = 1; i < 3; i++) {
        snprintf(name, sizeof(name), "/dev/hvc%d", i);
        fd = open(name, O_RDWR | O_NOCTTY);
        if (fd >= 0) {
            dprintf(fd, "from hvc%d", i);
            usleep(100000);
            close(fd);
        }
    }
    printf("PLUG end\n");
    sleep(1);
    reboot(RB_POWER_OFF);
    return 1;
}
