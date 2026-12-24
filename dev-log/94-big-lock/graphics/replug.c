/*
 * replug.c: process 1. Two virtio GPUs are unbound from virtio-pci and bound
 * again, each by a thread of its own, while others read every file of
 * /sys/class/drm, open the nodes of /dev/dri, and unplug and plug the test
 * camera. It counts the uevents of the virtio devices and says whether each
 * "bind" had its "unbind", what the calls held of the big lock, and powers off.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#define SECS 12
#define NETLINK_KOBJECT_UEVENT 15
struct sockaddr_nl { unsigned short nl_family, nl_pad; unsigned nl_pid, nl_groups; };
static volatile int quit;
static volatile long cycles[2], failed, reads, opens, plugs, ev[2][4];
static volatile long camfail;
static char gpu[2][16];
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void nap(long us) { struct timespec t = {us / 1000000, us % 1000000 * 1000}; nanosleep(&t, 0); }
static int put(const char *p, const char *s) { int fd = open(p, O_WRONLY), rc; if (fd < 0) return -errno; rc = write(fd, s, strlen(s)) < 0 ? -errno : 0; close(fd); return rc; }
static void *cycle(void *a)
{
    int i = (int)(long)a, rc;
    unsigned r = 7u + i;
    while (!quit) {
        rc = put("/sys/bus/pci/drivers/virtio-pci/unbind", gpu[i]);
        if (rc) { if (!failed++) printf("replug: unbind %s: %s\n", gpu[i], strerror(-rc)); }
        r = r * 1103515245u + 12345u;
        nap((r >> 16) % 3000);
        rc = put("/sys/bus/pci/drivers/virtio-pci/bind", gpu[i]);
        if (rc) { if (!failed++) printf("replug: bind %s: %s\n", gpu[i], strerror(-rc)); }
        r = r * 1103515245u + 12345u;
        nap((r >> 16) % 6000);
        cycles[i]++;
    }
    return 0;
}
static void *look(void *a)
{
    static const char *const names[] = {"status", "enabled", "dpms", "modes", "edid", "connector_id", "uevent", "dev"};
    char p[600], b[4096];
    (void)a;
    while (!quit) {
        DIR *d = opendir("/sys/class/drm");
        struct dirent *e;
        while (d && (e = readdir(d))) {
            unsigned i;
            for (i = 0; i < 8 && e->d_name[0] != '.'; i++) {
                int fd;
                snprintf(p, sizeof p, "/sys/class/drm/%s/%s", e->d_name, names[i]);
                fd = open(p, O_RDONLY);
                if (fd >= 0) { if (read(fd, b, sizeof b) >= 0) reads++; close(fd); }
            }
        }
        if (d) closedir(d);
    }
    return 0;
}
static void *nodes(void *a)
{
    static const char *const n[] = {"/dev/dri/card0", "/dev/dri/card1", "/dev/dri/renderD128", "/dev/dri/renderD129"};
    unsigned i = 0;
    (void)a;
    while (!quit) {
        int fd = open(n[i++ % 4], O_RDWR);
        if (fd >= 0) { opens++; if (i % 8 == 0) nap(500); close(fd); }
        nap(100);
    }
    return 0;
}
static void *camera(void *a)
{
    const char *p = "/sys/devices/platform/vtest.0/connected";
    char b[8];
    (void)a;
    while (!quit && access(p, F_OK) == 0) {
        int fd = open(p, O_RDONLY);
        int e0 = put(p, "0"), e1 = put(p, "1");
        if (e0 || e1) { if (!camfail++) printf("replug: camera: %d %d\n", e0, e1); }
        if (fd >= 0) { if (read(fd, b, sizeof b) > 0) plugs++; close(fd); }
        nap(2000);
    }
    return 0;
}
static void *events(void *a)
{
    struct sockaddr_nl sa = {AF_NETLINK, 0, 0, 1};
    int s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT), big = 8 << 20;
    char b[8192];
    (void)a;
    setsockopt(s, SOL_SOCKET, SO_RCVBUFFORCE, &big, sizeof big);
    if (bind(s, (void *)&sa, sizeof sa)) printf("replug: netlink: %s\n", strerror(errno));
    for (;;) {
        struct pollfd f = {s, POLLIN, 0};
        ssize_t n;
        int i, k = -1;
        if (poll(&f, 1, 300) <= 0) { if (quit > 1) return 0; continue; }
        n = recv(s, b, sizeof b - 1, 0);
        if (n <= 0) { printf("replug: uevents lost: %s\n", strerror(errno)); continue; }
        b[n] = 0;
        if (!strstr(b, "/virtio") || strstr(b, "/drm")) continue;
        k = !strncmp(b, "bind@", 5) ? 0 : !strncmp(b, "unbind@", 7) ? 1 : !strncmp(b, "add@", 4) ? 2 : !strncmp(b, "remove@", 7) ? 3 : -1;
        for (i = 0; k >= 0 && i < 2; i++) if (strstr(b, gpu[i])) ev[i][k]++;
    }
}
int main(void)
{
    pthread_t t[8];
    DIR *d;
    struct dirent *e;
    char b[4096];
    int n = 0, i, fd;
    double end;
    ssize_t k;
    setvbuf(stdout, 0, _IOLBF, 0);
    mount("proc", "/proc", "proc", 0, 0);
    mount("sysfs", "/sys", "sysfs", 0, 0);
    mount("debugfs", "/sys/kernel/debug", "debugfs", 0, 0);
    d = opendir("/sys/bus/pci/drivers/virtio-pci");
    while (d && (e = readdir(d)) && n < 2) if (!strncmp(e->d_name, "0000:", 5)) strcpy(gpu[n++], e->d_name);
    printf("replug: %d GPUs: %s %s\n", n, gpu[0], gpu[1]);
    if (n == 2) {
        pthread_create(&t[0], 0, events, 0);
        nap(50000);
        put("/sys/kernel/debug/bkl/calls", "0");
        pthread_create(&t[1], 0, cycle, (void *)0L);
        pthread_create(&t[2], 0, cycle, (void *)1L);
        pthread_create(&t[3], 0, look, 0);
        pthread_create(&t[4], 0, look, 0);
        pthread_create(&t[5], 0, nodes, 0);
        pthread_create(&t[6], 0, camera, 0);
        for (end = now() + SECS; now() < end;) { nap(2000000); printf("replug: %ld and %ld cycles\n", cycles[0], cycles[1]); }
        quit = 1;
        for (i = 1; i < 7; i++) pthread_join(t[i], 0);
        fd = open("/sys/kernel/debug/bkl/calls", O_RDONLY);
        while (fd >= 0 && (k = read(fd, b, sizeof b)) > 0) fwrite(b, 1, k, stdout);
        printf("\n");
        nap(500000);
        quit = 2;
        pthread_join(t[0], 0);
        for (i = 0; i < 2; i++)
            printf("ROW %s: %ld cycles, bind %ld unbind %ld add %ld remove %ld%s\n", gpu[i], cycles[i], ev[i][0], ev[i][1], ev[i][2], ev[i][3],
                   ev[i][0] == cycles[i] && ev[i][1] == cycles[i] && ev[i][2] == cycles[i] && ev[i][3] == cycles[i] ? "" : ": WRONG");
        printf("ROW %ld failed, %ld of the camera, %ld reads, %ld opens, %ld plugs of the camera\n", failed, camfail, reads, opens, plugs);
        system("true");
    }
    printf("replug: end\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
