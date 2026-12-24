/*
 * asks.c: the answer of ioctl(2) to each of a list of requests on each kind of
 * descriptor, and of an attach of a loop device to each kind, as the init of a
 * guest of guest.sh. Prints `asks KIND REQUEST return errno`, for a comparison
 * of two kernels, then powers off.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <unistd.h>

static const struct { const char *name; unsigned long nr; } asks[] = {
    {"TCGETS", 0x5401}, {"TCGETS2", 0x802c542a}, {"TIOCGWINSZ", 0x5413}, {"TIOCGPGRP", 0x540f}, {"TIOCGSID", 0x5429},
    {"FIONREAD", 0x541b}, {"TIOCOUTQ", 0x5411}, {"TIOCGPTN", 0x80045430}, {"TIOCGPTPEER", 0x5441}, {"TIOCSPGRP", 0x5410},
    {"FIONCLEX", 0x5450}, {"FIOCLEX", 0x5451}, {"FIONBIO", 0x5421}, {"FIOASYNC", 0x5452}, {"FICLONE", 0x40049409},
    {"FICLONERANGE", 0x4020940d}, {"GETFLAGS", _IOR('f', 1, long)}, {"SETFLAGS", _IOW('f', 2, long)},
    {"GETVERSION", _IOR('v', 1, long)}, {"FSGETXATTR", 0x801c581f}, {"FIBMAP", 1}, {"FIGETBSZ", 2}, {"FITRIM", 0xc0185879},
    {"SIOCGIFCONF", 0x8912}, {"SIOCGIFFLAGS", 0x8913}, {"SIOCGIFINDEX", 0x8933}, {"SIOCGSTAMP", 0x8906}, {"SIOCATMARK", 0x8905},
    {"SIOCOUTQNSD", 0x894b}, {"SIOCGIFNAME", 0x8910}, {"BLKGETSIZE64", _IOR(0x12, 114, size_t)}, {"BLKSSZGET", 0x1268},
    {"BLKROGET", 0x125e}, {"BLKRRPART", 0x125f}, {"LOOP_GET_STATUS64", 0x4c05}, {"RTC_RD_TIME", 0x80247009},
    {"KDGKBTYPE", 0x4b33}, {"KDGKBMODE", 0x4b44}, {"VT_GETSTATE", 0x5603}, {"FBIOGET_VSCREENINFO", 0x4600},
    {"EVIOCGVERSION", 0x80044501}, {"NS_GET_NSTYPE", 0xb703}, {"RNDGETENTCNT", 0x80045200}, {"none", 0xdeadbeef}};

static struct { const char *name; int fd; } kinds[80];
static int n_kinds;
static void kind(const char *name, int fd)
{
    if (fd < 0) { printf("asks %s not open %d\n", name, errno); return; }
    kinds[n_kinds].name = name; kinds[n_kinds++].fd = fd;
}
int main(void)
{
    static const char *const paths[] = {
        "/file", "/", "/tmp/file", "/tmp", "/mnt/file", "/mnt", "/proc/version", "/proc", "/proc/self/mounts", "/proc/sys/kernel/hostname",
        "/proc/self/mem", "/sys/kernel/uevent_seqnum", "/sys/kernel", "/sys/module/msr/parameters/allow_writes", "/dev", "/dev/null",
        "/dev/zero", "/dev/full", "/dev/random", "/dev/mem", "/dev/kmsg", "/dev/disk0", "/dev/loop0", "/dev/loop-control", "/dev/rtc0",
        "/dev/fb0", "/dev/tty", "/dev/console", "/dev/tty1", "/dev/cpu/0/msr", "/dev/input/event0", "/dev/input/mice", "/dev/fuse",
        "/dev/net/tun", "/dev/mixer", "/dev/hpet", "/dev/watchdog", "/dev/uinput", "/dev/kvm", "/dev/vfio/vfio", "/dev/udmabuf",
        "/dev/shm", "/dev/snd/controlC0", "/proc/self/ns/net", "/tmp/fifo", "/sys/kernel/debug/calls", "/sys/kernel/debug"};
    int i, k, p[2], s[2];
    char *line;
    sigset_t none;
    struct mq_attr at = {0, 2, 8, 0};
    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/proc", 0755); mkdir("/dev", 0755); mkdir("/sys", 0755);
    mount("proc", "/proc", "proc", 0, NULL); mount("dev", "/dev", "devtmpfs", 0, NULL);
    mount("tmp", "/tmp", "tmpfs", 0, NULL); mount("sys", "/sys", "sysfs", 0, NULL);
    mount("debug", "/sys/kernel/debug", "debugfs", 0, NULL);
    printf("asks mount %d\n", mount("/dev/disk0", "/mnt", "ext2", 0, NULL));
    for (i = 0; i < 3; i++) {
        static const char *const files[] = {"/file", "/tmp/file", "/mnt/file"};
        k = open(files[i], O_CREAT | O_RDWR, 0644);
        ftruncate(k, 8192); close(k);
    }
    mkfifo("/tmp/fifo", 0644);
    for (i = 0; i < (int)(sizeof(paths) / sizeof(paths[0])); i++) {
        int fd = open(paths[i], O_RDWR | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
        if (fd < 0) fd = open(paths[i], O_RDONLY | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
        kind(paths[i], fd);
    }
    kind("path", open("/tmp/file", O_PATH));
    kind("stdin", 0);
    i = open("/dev/ptmx", O_RDWR | O_NOCTTY);
    kind("ptmx", i); k = 0; ioctl(i, 0x40045431, &k); kind("pts", ioctl(i, 0x5441, O_RDWR | O_NOCTTY));
    pipe(p); kind("pipe-r", p[0]); kind("pipe-w", p[1]);
    socketpair(AF_UNIX, SOCK_STREAM, 0, s); kind("unix", s[0]);
    kind("tcp", socket(AF_INET, SOCK_STREAM, 0)); kind("udp", socket(AF_INET, SOCK_DGRAM, 0));
    kind("udp6", socket(AF_INET6, SOCK_DGRAM, 0)); kind("raw", socket(AF_INET, SOCK_RAW, 1));
    kind("netlink", socket(AF_NETLINK, SOCK_RAW, 0)); kind("packet", socket(AF_PACKET, SOCK_RAW, 0));
    kind("vsock", socket(40, SOCK_STREAM, 0));
    kind("epoll", epoll_create1(0)); kind("eventfd", eventfd(0, 0)); kind("timerfd", timerfd_create(1, 0));
    sigemptyset(&none); kind("signalfd", signalfd(-1, &none, 0)); kind("inotify", inotify_init1(0));
    kind("memfd", syscall(SYS_memfd_create, "m", 0)); kind("pidfd", syscall(434, getpid(), 0));
    { static char params[256]; kind("uring", syscall(425, 4, params)); }
    kind("fscontext", syscall(430, "tmpfs", 0)); kind("bpf", -1);
    kind("mqueue", mq_open("/q", O_CREAT | O_RDWR, 0600, &at));
    line = malloc(4096);
    for (k = 0; k < n_kinds; k++)
        for (i = 0; i < (int)(sizeof(asks) / sizeof(asks[0])); i++) {
            static char arg[4096] __attribute__((aligned(16)));
            int r;
            memset(arg, 0, sizeof(arg));
            if (!strncmp(asks[i].name, "SIOCGIF", 7)) strcpy(arg, "lo");
            errno = 0;
            if (!strcmp(asks[i].name, "FICLONE")) r = ioctl(kinds[k].fd, asks[i].nr, kinds[k].fd);
            else r = ioctl(kinds[k].fd, asks[i].nr, arg);
            if (r > 2 && !strcmp(asks[i].name, "TIOCGPTPEER")) { close(r); r = 1; }
            printf("asks %s %s %d %d\n", kinds[k].name, asks[i].name, r, errno);
        }
    for (k = 0; k < n_kinds; k++) {
        int loop = open("/dev/loop1", O_RDWR | O_CLOEXEC), r;
        char b[512];
        errno = 0;
        r = ioctl(loop, 0x4c00, kinds[k].fd);
        printf("asks loop on %s %d %d", kinds[k].name, r, errno);
        if (r == 0) { errno = 0; r = pread(loop, b, 512, 0); printf(" read %d %d", r, errno); errno = 0; r = pwrite(loop, b, 512, 0); printf(" write %d %d clear %d", r, errno, ioctl(loop, 0x4c01, 0)); }
        printf("\n");
        close(loop);
    }
    printf("asks: %d kinds\n", n_kinds);
    fflush(stdout); sync();
    reboot(RB_POWER_OFF);
    return 0;
}
