/*
 * filerace.c: the init of a guest whose threads read and write the files of
 * /proc and /sys at once that run without the big lock: a descriptor's fdinfo
 * beside its close, /proc/locks beside the unmount of a locked file's volume,
 * the two settings of the real-time bandwidth, oom_score_adj with and without
 * the right to lower it, uevents written to two devices, and the USB devices
 * while the machine plugs and unplugs them (plug.py).
 */
#define _GNU_SOURCE
#include "crew.h"
#include <linux/netlink.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#ifdef SYS_setresuid32
#define SETRESUID SYS_setresuid32
#else
#define SETRESUID SYS_setresuid
#endif

/* Two threads make a descriptor and close it, two read its fdinfo. */
static void f_fdinfo(int me)
{
    char path[64], b[512];
    int i, n = rounds * 20, want = 100 + (me & 1);
    snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", want);
    for (i = 0; i < n; i++) {
        if (me < 2) {
            int p[2], fd = i % 3 == 0 ? eventfd(0, 0) : i % 3 == 1 ? memfd_create("m", 0) : (pipe(p), close(p[1]), p[0]);
            dup3(fd, want, 0);
            close(fd);
            spin(i * 7 % 900);
            close(want);
        } else {
            int len = slurp(path, b, sizeof(b));
            if (len >= 0 && (strncmp(b, "pos:\t0\nflags:\t", 14) || !strstr(b, "\nino:\t"))) { bad("an fdinfo", len, i); }
        }
    }
}
static void r_fdinfo(void) { crew(f_fdinfo); }

/* Two threads mount a tmpfs, lock a file of it and unmount it; two read
 * /proc/locks, where each lock is on a device of no major number. */
static void f_locks(int me)
{
    char dir[32], file[48], b[4096], *l;
    int i, n = rounds * 2;
    snprintf(dir, sizeof(dir), "/tmp/v%d", me);
    snprintf(file, sizeof(file), "%s/f", dir);
    mkdir(dir, 0755);
    for (i = 0; me < 2 ? i < n : sh->at[2] < 2; i++) {
        if (me < 2) {
            int fd;
            if (mount("v", dir, "tmpfs", 0, NULL) != 0) { bad("mount", i, me); return; }
            fd = open(file, O_RDWR | O_CREAT, 0644);
            if (fd < 0 || flock(fd, LOCK_EX) != 0) bad("flock", i, me);
            usleep(i * 37 % 900);
            umount2(dir, MNT_DETACH);
            close(fd);
            if (i % 8 == 0) usleep(30000); /* the freed record is not taken at once */
        } else if (slurp("/proc/locks", b, sizeof(b)) > 0) {
            for (l = strstr(b, "WRITE"); l; l = strstr(l + 1, "WRITE")) {
                unsigned pid, major, minor;
                if (sscanf(l, "WRITE %u %x:%x:", &pid, &major, &minor) != 3 || major != 0 || minor > 0xff) bad("a lock's file", major, minor);
                else __sync_fetch_and_add(&sh->at[minor != 0], 1);
            }
        }
    }
    if (me < 2) __sync_fetch_and_add(&sh->at[2], 1);
}
static void r_locks(void) { crew(f_locks); printf("filerace: %ld locks on a volume, %ld on one gone\n", sh->at[1], sh->at[0]); }

/* One thread sets the period of the real-time bandwidth, another its runtime:
 * both stay. */
#define PERIOD "/proc/sys/kernel/sched_rt_period_us"
#define RUNTIME "/proc/sys/kernel/sched_rt_runtime_us"
static void f_rt(int me)
{
    char t[32];
    int i;
    if (me > 1) return;
    for (i = 0; i < rounds; i++) {
        int want = (me ? 900000 : 1000000) + i % 100;
        meet(2, 3 * i);
        snprintf(t, sizeof(t), "%d", want);
        if (put(me ? RUNTIME : PERIOD, t) <= 0) bad("a write of the bandwidth", me, i);
        meet(2, 3 * i + 1);
        slurp(me ? RUNTIME : PERIOD, t, sizeof(t));
        if (atoi(t) != want) bad(me ? "the runtime" : "the period", atoi(t), want);
        meet(2, 3 * i + 2);
    }
}
static void r_rt(void) { crew(f_rt); }

/* A privileged thread sets the adjustment and its floor to 500 while another
 * without the right asks for 0: whichever is first, 500 is left. */
static void f_oom(int me)
{
    char t[32];
    int i, fd;
    if (me > 1) return;
    fd = open("/proc/self/oom_score_adj", O_RDWR);
    if (me == 1) syscall(SETRESUID, 1000, 1000, 1000);
    for (i = 0; i < rounds; i++) {
        if (me == 0 && pwrite(fd, "0", 1, 0) != 1) bad("the floor", i, 0);
        meet(2, 3 * i);
        if (me == 0 ? pwrite(fd, "500", 3, 0) != 3 : (pwrite(fd, "0", 1, 0) != 1 && errno != EACCES)) bad("an adjustment", me, i);
        meet(2, 3 * i + 1);
        if (me == 0) { t[pread(fd, t, 31, 0)] = 0; if (atoi(t) != 500) bad("the adjustment", atoi(t), i); }
        meet(2, 3 * i + 2);
    }
    close(fd);
}
static void p_oom(void) { crew(f_oom); }
static void r_oom(void) { apart(p_oom, 0); }

/* Three threads send uevents of a device, and the numbers of those that a
 * socket gets follow one another. */
static char udev[128];
static int uefd;
static void f_uevent(int me)
{
    char b[4096];
    int i, n = rounds * 5;
    long last = -1;
    if (me < 3) {
        for (i = 0; i < n; i++) if (put(udev, "change") <= 0) { bad("a uevent's write", me, i); return; }
        __sync_fetch_and_add(&sh->at[0], 1);
        return;
    }
    for (;;) {
        int len = recv(uefd, b, sizeof(b) - 1, MSG_DONTWAIT), at;
        if (len < 0) { if (errno == ENOBUFS) { last = -1; continue; } if (sh->at[0] == 3) break; continue; }
        for (at = 0; at < len; at += strlen(b + at) + 1) {
            if (!strncmp(b + at, "SEQNUM=", 7)) {
                long s = atol(b + at + 7);
                if (last >= 0 && s != last + 1) bad("a uevent's number after", s, last);
                last = s;
            }
        }
    }
}
static void r_uevent(void)
{
    struct sockaddr_nl a = {AF_NETLINK, 0, 0, 1};
    int size = 8 << 20;
    DIR *d = opendir("/sys/bus/pci/devices");
    struct dirent *e;
    while (d && (e = readdir(d))) if (e->d_name[0] != '.') snprintf(udev, sizeof(udev), "/sys/bus/pci/devices/%s/uevent", e->d_name);
    if (d) closedir(d);
    uefd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
    setsockopt(uefd, SOL_SOCKET, SO_RCVBUFFORCE, &size, sizeof(size));
    if (bind(uefd, (void *)&a, sizeof(a)) != 0) bad("the socket of the uevents", 0, 0);
    crew(f_uevent);
    close(uefd);
}

/* Four threads list the USB devices and read each one's uevent while a hub with
 * a mouse on it comes and goes. The row lasts until twelve goings are seen. */
static void f_usb(int me)
{
    char path[320], b[1024];
    int had = 0, turns = 0;
    time_t end = time(NULL) + 25;
    while (sh->at[0] < (rounds < 100 ? 1 : 12) && time(NULL) < end) {
        DIR *d = opendir("/sys/bus/usb/devices");
        struct dirent *e;
        int n = 0, bus, port, hub;
        while (d && (e = readdir(d))) {
            char tail;
            if (e->d_name[0] == '.') continue;
            hub = 0;
            if (sscanf(e->d_name, "%d-%d.%d%c", &bus, &port, &hub, &tail) < 2 || bus != 1 || port < 1 || port > 15 || hub < 0 || hub > 8) { bad("a USB device's name", bus, port); continue; }
            n++;
            snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/uevent", e->d_name);
            if (slurp(path, b, sizeof(b)) > 0 && (!strstr(b, "PRODUCT=409/55aa/") && !strstr(b, "PRODUCT=627/1/"))) bad("a USB device's uevent", n, me);
        }
        if (d) closedir(d); else bad("no list of the USB devices", 0, me);
        if (n) had = 1; else if (had) { had = 0; if (me == 0) sh->at[0]++; }
        if (n > turns) turns = n;
    }
    if (me == 0 && turns < 2) bad("a hub with a mouse was never seen", turns, sh->at[0]);
}
static void r_usb(void) { if (access("/sys/bus/usb/devices", F_OK) == 0) crew(f_usb); }

static const struct row rows[] = {
    {"fdinfo", r_fdinfo}, {"locks", r_locks}, {"rt", r_rt}, {"oom", r_oom}, {"uevent", r_uevent}, {"usb", r_usb},
};
int main(void) { return crew_main("filerace", rows, sizeof(rows) / sizeof(rows[0])); }
