/* uevents.c: the uevents of interfaces that come and go, as process 1: a pair of
 * veths and a TAP, made and removed three times, and what a listener of
 * NETLINK_KOBJECT_UEVENT hears of each within a second. */
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <errno.h>
#include <net/if.h>

struct nl { uint32_t len; uint16_t type, flags; uint32_t seq, pid; };
struct snl { uint16_t family, pad; uint32_t pid, groups; };
static char buf[512];
static uint32_t at;
static void put(const void *p, uint32_t n) { memcpy(buf + at, p, n); at = (at + n + 3) & ~3u; }
static uint32_t open_attr(uint16_t t) { uint32_t s = at; uint16_t h[2]; h[0] = 4; h[1] = t; put(h, 4); return s; }
static void close_attr(uint32_t s) { uint16_t l = (uint16_t)(at - s); memcpy(buf + s, &l, 2); }
static void str_attr(uint16_t t, const char *v) { uint32_t s = open_attr(t); uint32_t n = strlen(v) + 1; memcpy(buf + at, v, n); at += n; close_attr(s); at = (at + 3) & ~3u; }
static int link_req(int fd, int make, const char *name, const char *peer)
{
    struct nl h; uint8_t info[16]; uint32_t a, b, c; char ans[512]; int r, e;
    memset(info, 0, 16); memset(buf, 0, sizeof buf); at = 16; put(info, 16);
    str_attr(3, name);
    if (make) { a = open_attr(18); str_attr(1, "veth"); b = open_attr(2); c = open_attr(1); put(info, 16); str_attr(3, peer); close_attr(c); close_attr(b); close_attr(a); }
    h.len = at; h.type = make ? 16 : 17; h.flags = 5 | (make ? 0x600 : 0); h.seq = 1; h.pid = 0; memcpy(buf, &h, 16);
    if (send(fd, buf, at, 0) < 0) return -errno;
    r = recv(fd, ans, sizeof ans, 0); if (r < 20) return -1000; memcpy(&e, ans + 16, 4); return e;
}
static int hear(int fd, const char *when)
{
    char m[2048]; struct pollfd p; int n, seen = 0; struct timespec a, b;
    p.fd = fd; p.events = POLLIN;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (;;) {
        int left;
        clock_gettime(CLOCK_MONOTONIC, &b);
        left = 1000 - (int)((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000);
        if (left <= 0 || poll(&p, 1, left) <= 0) break;
        n = recv(fd, m, sizeof m - 1, 0); if (n <= 0) break; m[n] = 0;
        if (strstr(m, "/net/")) { seen++; clock_gettime(CLOCK_MONOTONIC, &b); printf("UEV %s: %s after %ld ms\n", when, m, (long)((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000)); }
    }
    return seen;
}
int main(void)
{
    struct snl s; int u, r, i, a, b, c, d, t; struct ifreq q;
    mkdir("/dev", 0755); mkdir("/proc", 0755); mkdir("/sys", 0755);
    mount("dev", "/dev", "devtmpfs", 0, 0); mount("proc", "/proc", "proc", 0, 0); mount("sys", "/sys", "sysfs", 0, 0);
    if (open("/dev/console", O_RDWR) == 0) { dup(0); dup(0); }
    setvbuf(stdout, 0, _IOLBF, 0);
    u = socket(16, SOCK_RAW, 15); memset(&s, 0, sizeof s); s.family = 16; s.groups = 1; bind(u, (void *)&s, sizeof s);
    r = socket(16, SOCK_RAW, 0); s.groups = 0; bind(r, (void *)&s, sizeof s);
    sleep(2); hear(u, "start");
    for (i = 0; i < 3; i++) {
        a = link_req(r, 1, "va", "vb"); b = hear(u, "pair made");
        c = link_req(r, 0, "va", 0); d = hear(u, "pair removed");
        printf("ROW pair %d: make %d heard %d of 2, remove %d heard %d of 2\n", i, a, b, c, d);
        t = open("/dev/net/tun", O_RDWR); memset(&q, 0, sizeof q); strcpy(q.ifr_name, "tp"); q.ifr_flags = 0x1002;
        a = ioctl(t, 0x400454ca, &q); b = hear(u, "tap made"); close(t); d = hear(u, "tap closed");
        printf("ROW tap %d: make %d heard %d of 1, close heard %d of 1\n", i, a, b, d);
    }
    printf("DONE\n"); sync(); reboot(RB_POWER_OFF); for (;;) pause();
}
