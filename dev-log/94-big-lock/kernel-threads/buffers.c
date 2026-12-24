/*
 * buffers: closes of graphics buffers beside every other use of them, in
 * six passes, on
 * the Intel driver's fake chip. Two processes make a buffer each, write a mark,
 * read it through a second file by a name and by a shared descriptor, and close
 * all three handles; two more close, look up, name and make buffers in one table
 * of handles that they share, by numbers drawn at random. A mark that is not
 * there is WRONG, and a heap that has grown at the end has lost buffers. Run as init by races.sh with
 * PROG=buffers; powers off.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

struct create { uint64_t size; uint32_t handle, pad; };
struct rw { uint32_t handle, pad; uint64_t offset, size, data; };
struct two { uint32_t a, b; };
struct named { uint32_t name, handle; uint64_t size; };
struct prime { uint32_t handle, flags; int32_t fd; };

static volatile long *count; /* rounds, wrong marks, refused calls, closes, by the processes */

/* The driver's primary node, whose first opener is its master, or -1. */
static int card(void)
{
    char path[64], name[16];
    struct { int a, b, c; size_t nl; char *n; size_t dl; char *d; size_t el; char *e; } v;
    int i, fd;

    for (i = 0; i < 8; i++) {
        snprintf(path, sizeof(path), "/dev/dri/card%d", i);
        fd = open(path, O_RDWR);
        if (fd < 0) {
            continue;
        }
        memset(&v, 0, sizeof(v));
        memset(name, 0, sizeof(name));
        v.n = name;
        v.nl = sizeof(name) - 1;
        if (ioctl(fd, _IOWR('d', 0, v), &v) == 0 && strcmp(name, "i915") == 0) {
            return fd;
        }
        close(fd);
    }
    return -1;
}

static long now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

static void add(int what)
{
    __sync_fetch_and_add(&count[what], 1);
}

static uint32_t make(int fd, unsigned int pages)
{
    struct create c = {pages * 4096ull, 0, 0};

    return ioctl(fd, _IOWR('d', 0x5b, c), &c) == 0 ? c.handle : 0;
}

static int gone(int fd, uint32_t handle)
{
    struct two c = {handle, 0};
    int rc = ioctl(fd, _IOW('d', 9, c), &c);

    add(3);
    return rc;
}

/* Whether the last eight bytes of the buffer `handle` are `mark`. */
static void look(int fd, uint32_t handle, uint64_t at, uint64_t mark)
{
    uint64_t got = 0;
    struct rw r = {handle, 0, at, 8, (uintptr_t)&got};

    if (ioctl(fd, _IOW('d', 0x5c, r), &r) != 0) {
        add(2);
    } else if (got != mark) {
        add(1);
        printf("buffers: WRONG %llx for %llx\n", (unsigned long long)got, (unsigned long long)mark);
    }
}

static void marks(int own, int other, unsigned int seed)
{
    long end = now() + 1500;
    uint64_t mark = (uint64_t)seed << 32, at;
    struct named n;
    struct prime p;
    struct two f;
    unsigned int pages;
    struct rw w;
    uint32_t h;

    for (; now() < end; add(0)) {
        pages = 1u + (unsigned int)rand_r(&seed) % 16u;
        at = pages * 4096ull - 8;
        h = make(own, pages);
        mark++;
        memset(&w, 0, sizeof(w));
        w.handle = h;
        w.offset = at;
        w.size = 8;
        w.data = (uintptr_t)&mark;
        if (!h || ioctl(own, _IOW('d', 0x5d, w), &w) != 0) {
            add(2);
            continue;
        }
        memset(&n, 0, sizeof(n));
        f.a = h;
        f.b = 0;
        if (ioctl(own, _IOWR('d', 0x0a, f), &f) == 0 && (n.name = f.b, ioctl(other, _IOWR('d', 0x0b, n), &n) == 0)) {
            look(other, n.handle, at, mark);
            gone(other, n.handle);
        } else {
            add(2);
        }
        p.handle = h;
        p.flags = O_CLOEXEC | O_RDWR;
        p.fd = -1;
        if (ioctl(own, _IOWR('d', 0x2d, p), &p) == 0) {
            gone(own, h); /* the descriptor alone keeps it now */
            if (ioctl(other, _IOWR('d', 0x2e, p), &p) == 0) {
                look(other, p.handle, at, mark);
                gone(other, p.handle);
            } else {
                add(2);
            }
            close(p.fd);
        } else {
            add(2);
            gone(own, h);
        }
    }
}

static void random_calls(int fd, unsigned int seed)
{
    long end = now() + 1500;
    struct two t;

    for (; now() < end; add(0)) {
        t.a = 1u + (unsigned int)rand_r(&seed) % 24u;
        t.b = 0;
        switch (rand_r(&seed) % 5) {
        case 0:
        case 1:
            gone(fd, t.a);
            break;
        case 2:
            (void)ioctl(fd, _IOWR('d', 0x57, t), &t);
            break;
        case 3:
            (void)ioctl(fd, _IOWR('d', 0x0a, t), &t);
            break;
        default:
            (void)make(fd, 1u + (unsigned int)rand_r(&seed) % 16u);
        }
    }
}

/* The bytes of the kernel's heap in use, where a lost buffer's record stays, once
 * what waits for a grace period of RCU has been freed. */
static int heap(void)
{
    static char text[8192];
    struct timespec t = {0, 300000000L};
    char *at;
    int fd, n;

    nanosleep(&t, NULL);
    fd = open("/proc/meminfo", O_RDONLY);
    n = (int)read(fd, text, sizeof(text) - 1);

    close(fd);
    text[n > 0 ? n : 0] = 0;
    at = strstr(text, "\nHeapUsed:");
    return at ? atoi(at + 10) : -1;
}

/* One pass, each file opened for it and closed at its end: the heap in use then. */
static int pass(int round)
{
    int fd[3], i;
    uint32_t magic;

    for (i = 0; i < 3; i++) { /* the first is the master, and lets the others in */
        fd[i] = card();
        if (i > 0 && (ioctl(fd[i], _IOR('d', 2, magic), &magic) != 0 || ioctl(fd[0], _IOW('d', 0x11, magic), &magic) != 0)) {
            printf("races: buffers: no magic: %s\n", strerror(errno));
        }
    }
    for (i = 0; i < 4; i++) {
        if (fork() == 0) {
            if (i < 2) {
                marks(fd[i], fd[1 - i], 100u * (unsigned int)round + (unsigned int)i + 1u);
            } else {
                random_calls(fd[2], 200u * (unsigned int)round + (unsigned int)i);
            }
            _exit(0);
        }
    }
    while (wait(NULL) > 0) {
    }
    for (i = 2; i >= 0; i--) {
        close(fd[i]);
    }
    return heap();
}

int main(void)
{
    static char text[65536];
    int used[7], fd, i;
    char *at;
    ssize_t n;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
    count = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    fd = open("/sys/kernel/debug/bkl/calls", O_WRONLY);
    (void)!write(fd, "0", 1);
    close(fd);
    used[0] = heap();
    for (i = 1; i < 7; i++) {
        used[i] = pass(i);
    }
    fd = open("/sys/kernel/debug/bkl/calls", O_RDONLY);
    while ((n = read(fd, text, sizeof(text) - 1)) > 0) {
        text[n] = 0;
        at = strstr(text, "ioctl 0x40086409");
        if (at) {
            printf("bkl: %.*s\n", (int)strcspn(at, "\n"), at);
        }
    }
    close(fd);
    printf("count: %ld rounds, %ld closes; bytes of the heap in use, at the start and after each pass:", count[0],
           count[3]);
    for (i = 0; i < 7; i++) {
        printf(" %d", used[i]);
    }
    printf("\nraces: buffers: %ld wrong marks, %ld refused, the heap %s\n", count[1], count[2],
           used[1] > 0 && used[6] < used[1] + 131072 ? "as after the first pass" : "GREW");
    printf("races: end\n");
    reboot(RB_POWER_OFF);
    return 0;
}
