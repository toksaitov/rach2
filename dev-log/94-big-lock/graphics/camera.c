/* camera.c: the races of the cameras, each for a few seconds, as process 1: the
 * queue's one owner, a frame's wait beside other calls, mappings that outlive
 * the queue, and the camera's pull while it streams. The camera is vtest
 * (rach2.vtest=1), or a UVC camera when the command line has `uvc`. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <linux/videodev2.h>

#define T    6
#define W    640
#define H    480
#define SIZE (W * 2 * H)
#define PLUG "/sys/devices/platform/vtest.0/connected"
static int uvc;
static char node[32];
static volatile int quit, holders, pulling;
static volatile long tries, wrong, frames, gones;
static volatile const char *why = "";

/* The time in seconds. */
static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/* Count an error and keep its name. */
static void bad(const char *w)
{
    __sync_fetch_and_add(&wrong, 1);
    why = w;
}

/* Print the line of one race: whether it went wrong. */
static int row(const char *what)
{
    printf("ROW %-8s tries %ld wrong %ld frames %ld gone %ld %s\n", what, tries, wrong, frames,
           gones, wrong ? (const char *)why : "");
    fflush(stdout);
    return wrong != 0;
}

/* Print the result and end the guest. */
static void end(const char *w)
{
    printf("cam: %s\n", w);
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    exit(1);
}

/* The camera's node, or 0 when none is there now. */
static int find(void)
{
    int i, fd;
    struct v4l2_capability c;
    char p[32];
    for (i = 0; i < 8; i++) {
        snprintf(p, sizeof p, "/dev/video%d", i);
        fd = open(p, O_RDWR | O_CLOEXEC);
        if (fd < 0)
            continue;
        memset(&c, 0, sizeof c);
        if (!ioctl(fd, VIDIOC_QUERYCAP, &c) &&
            !strcmp((char *)c.driver, uvc ? "uvcvideo" : "vtest")) {
            close(fd);
            strcpy(node, p);
            return 1;
        }
        close(fd);
    }
    return 0;
}

/* Ask for `n` buffers: how many came, or -1. */
static int reqbufs(int fd, int n)
{
    struct v4l2_requestbuffers r;
    memset(&r, 0, sizeof r);
    r.count = n;
    r.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    r.memory = V4L2_MEMORY_MMAP;
    return ioctl(fd, VIDIOC_REQBUFS, &r) ? -1 : (int)r.count;
}

/* One of the calls on buffer `i`. */
static int buf(int fd, unsigned long rq, struct v4l2_buffer *b, int i)
{
    memset(b, 0, sizeof *b);
    b->index = i;
    b->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    b->memory = V4L2_MEMORY_MMAP;
    return ioctl(fd, rq, b);
}

/* Start or stop the stream. */
static int on(int fd, int yes)
{
    int t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    return ioctl(fd, yes ? VIDIOC_STREAMON : VIDIOC_STREAMOFF, &t);
}

/* Map buffer `i`. */
static uint8_t *map(int fd, int i)
{
    struct v4l2_buffer b;
    void *p;
    if (buf(fd, VIDIOC_QUERYBUF, &b, i))
        return NULL;
    p = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b.m.offset);
    return p == MAP_FAILED ? NULL : p;
}

/* Set the format whose frames `counter` reads. */
static int yuyv(int fd)
{
    struct v4l2_format f;
    memset(&f, 0, sizeof f);
    f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    f.fmt.pix.width = W;
    f.fmt.pix.height = H;
    f.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
    return ioctl(fd, VIDIOC_S_FMT, &f);
}

/* The brightness of column `k` of the USB camera's picture. */
static int level(unsigned k)
{
    k %= 64;
    return 16 + (235 - 16) * (int)(k < 64 - k ? k : 64 - k) / 32;
}

/* The counter a frame carries, checked in its last rows too, or -1. */
static int64_t counter(const uint8_t *p)
{
    uint32_t c = 0, i, x;
    const uint8_t *q;
    if (!uvc) {
        for (i = 0; i < 32; i++) {
            if (p[2 * i] != 235 && p[2 * i] != 16)
                return -1;
            c |= (uint32_t)(p[2 * i] == 235) << i;
        }
        for (i = 1; i < 30; i++) {
            int d;
            q = p + (i * 16 + 3) * W * 2;
            for (x = 0; x < W; x += 64) {
                d = (int)((x + i * 16 + 3 + 4 * c) & 255);
                d = d < 16 ? 16 : d > 235 ? 235 : d;
                if (q[2 * x] != d)
                    return -1;
            }
        }
        return c;
    }
    if (p[8 * 2] != 235 || p[24 * 2] != 16)
        return -1;
    for (i = 0; i < 32; i++) {
        int v = p[(32 + 16 * i + 8) * 2], n = p[17 * W * 2 + (32 + 16 * i + 8) * 2];
        if (!(v == 235 && n == 16) && !(v == 16 && n == 235))
            return -1;
        c = c << 1 | (v == 235);
    }
    for (i = 2; i < 30; i++) {
        q = p + (i * 16 + 5) * W * 2;
        for (x = 0; x < 40; x++)
            if (q[(x * 16 + 7) * 2] != level(i - c + x))
                return -1;
    }
    return c;
}

/* Which frame each row of a torn picture is of, against the counter at its top. */
static void torn(const uint8_t *p, unsigned seq)
{
    static int said;
    uint32_t c = 0, i, x;
    int d, last = 999;
    char t[400];
    int n = 0;
    const uint8_t *q;
    if (__sync_fetch_and_add(&said, 1) > 6)
        return;
    for (i = 0; i < 32; i++)
        c = c << 1 | (p[(32 + 16 * i + 8) * 2] == 235);
    for (i = 2; i < 30; i++) {
        q = p + (i * 16 + 5) * W * 2;
        for (d = -31; d < 33; d++) {
            for (x = 0; x < 40 && q[(x * 16 + 7) * 2] == level(i - (c + d) + x); x++) {
            }
            if (x == 40)
                break;
        }
        if (d != last) {
            n += snprintf(t + n, sizeof t - n, " row %u: %+d", i * 16 + 5, d);
            last = d;
        }
        if (n > 340)
            break;
    }
    printf("cam: torn: sequence %u, counter %u:%s\n", seq, c, t);
}

/* The queue has one owner, and a mapping keeps its pages past the queue. */
static void *claim(void *a)
{
    unsigned id = (unsigned)(intptr_t)a + 1, k, round = 0;
    while (!quit) {
        struct v4l2_buffer b;
        struct v4l2_exportbuffer x;
        struct pollfd pf;
        uint8_t *m = NULL, *e = NULL;
        int fd = open(node, O_RDWR | O_CLOEXEC | O_NONBLOCK), n, xfd = -1;
        if (fd < 0) {
            bad("open");
            continue;
        }
        __sync_fetch_and_add(&tries, 1);
        round++;
        n = reqbufs(fd, 3);
        if (n < 0) {
            if (errno != EBUSY)
                bad("reqbufs");
            pf.fd = fd;
            pf.events = POLLIN;
            pf.revents = 0;
            if (poll(&pf, 1, 0) != 1 || !(pf.revents & POLLERR))
                bad("poll of a file with no queue");
            close(fd);
            continue;
        }
        if (__sync_add_and_fetch(&holders, 1) != 1)
            bad("two owners");
        m = map(fd, 0);
        if (!m)
            bad("map");
        memset(&x, 0, sizeof x);
        x.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        x.index = 1;
        x.flags = O_CLOEXEC | O_RDWR;
        if (ioctl(fd, VIDIOC_EXPBUF, &x))
            bad("expbuf");
        else
            xfd = x.fd;
        if (!uvc || round % 4 == 1) {
            for (k = 0; k < 3; k++)
                if (buf(fd, VIDIOC_QBUF, &b, k))
                    bad("qbuf");
            if (on(fd, 1))
                bad("streamon");
            else if (round & 1) {
                pf.fd = fd;
                pf.events = POLLIN;
                pf.revents = 0;
                if (poll(&pf, 1, 4000) != 1 || !(pf.revents & POLLIN))
                    bad("no frame");
                else if (buf(fd, VIDIOC_DQBUF, &b, 0))
                    bad("dqbuf");
                else
                    __sync_fetch_and_add(&frames, 1);
            }
            if (round & 2)
                on(fd, 0);
        }
        __sync_sub_and_fetch(&holders, 1);
        if ((round & 4) && reqbufs(fd, 0) < 0 && errno != EBUSY)
            bad("free");
        close(fd);
        if (xfd >= 0) {
            e = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, xfd, 0);
            if (e == MAP_FAILED) {
                e = NULL;
                bad("map of an export");
            }
            close(xfd);
        }
        for (k = 0; k < SIZE; k += 4096) {
            if (m)
                *(uint32_t *)(m + k) = id << 24 | (k >> 12);
            if (e)
                *(uint32_t *)(e + k) = id << 24 | 0x800000 | (k >> 12);
        }
        sched_yield();
        for (k = 0; k < SIZE; k += 4096) {
            if (m && *(uint32_t *)(m + k) != (id << 24 | (k >> 12))) {
                bad("a mapping's page was another's");
                break;
            }
            if (e && *(uint32_t *)(e + k) != (id << 24 | 0x800000 | (k >> 12))) {
                bad("an export's page was another's");
                break;
            }
        }
        if (m)
            munmap(m, SIZE);
        if (e)
            munmap(e, SIZE);
    }
    return NULL;
}

/* One stream that two threads empty, beside other files' calls. */
static int sfd;
static uint8_t *sm[4];
static uint8_t seen[4096];
static volatile int64_t base, drift;
static volatile int steps;
static void *drain(void *a)
{
    (void)a;
    for (;;) {
        struct v4l2_buffer b;
        int64_t c;
        if (buf(sfd, VIDIOC_DQBUF, &b, 0)) {
            if (!quit || errno != EINVAL)
                bad("dqbuf");
            return NULL;
        }
        __sync_fetch_and_add(&tries, 1);
        if (b.sequence < 4096 && __sync_fetch_and_add(&seen[b.sequence], 1))
            bad("a frame came twice");
        if (!(b.flags & V4L2_BUF_FLAG_ERROR)) {
            c = counter(sm[b.index]);
            if (c < 0) {
                bad("a torn frame");
                if (uvc)
                    torn(sm[b.index], b.sequence);
            } else {
                __sync_fetch_and_add(&frames, 1);
                __sync_bool_compare_and_swap(&base, -1, c - b.sequence);
                if (uvc && c - (int64_t)b.sequence - base > drift) {
                    drift = c - (int64_t)b.sequence - base;
                    steps++;
                }
                if (!uvc && c != b.sequence)
                    bad("another frame's pixels");
            }
        }
        if (buf(sfd, VIDIOC_QBUF, &b, b.index) && !quit)
            bad("qbuf");
    }
}

/* The calls of files that do not own the queue. */
static void *others(void *a)
{
    unsigned k = (unsigned)(intptr_t)a;
    while (!quit) {
        int fd = open(node, O_RDWR | O_CLOEXEC | O_NONBLOCK);
        struct v4l2_control c;
        struct v4l2_format f;
        struct v4l2_capability cap;
        struct v4l2_queryctrl q;
        struct v4l2_buffer b;
        struct pollfd pf;
        if (fd < 0) {
            bad("open");
            continue;
        }
        memset(&cap, 0, sizeof cap);
        if (ioctl(fd, VIDIOC_QUERYCAP, &cap))
            bad("querycap");
        memset(&f, 0, sizeof f);
        f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (ioctl(fd, VIDIOC_G_FMT, &f) || f.fmt.pix.width != W)
            bad("g_fmt");
        if (ioctl(fd, VIDIOC_S_FMT, &f) == 0 || errno != EBUSY)
            bad("s_fmt of a stream");
        memset(&q, 0, sizeof q);
        q.id = V4L2_CID_BRIGHTNESS;
        if (ioctl(fd, VIDIOC_QUERYCTRL, &q))
            bad("queryctrl");
        c.id = V4L2_CID_BRIGHTNESS;
        c.value = uvc ? (int)(k++ % 100) - 50 : 128;
        if (ioctl(fd, VIDIOC_S_CTRL, &c) || ioctl(fd, VIDIOC_G_CTRL, &c))
            bad("control");
        if (buf(fd, VIDIOC_DQBUF, &b, 0) == 0 || errno != EBUSY)
            bad("another file's dqbuf");
        pf.fd = fd;
        pf.events = POLLIN;
        pf.revents = 0;
        if (poll(&pf, 1, 0) != 1 || !(pf.revents & POLLERR))
            bad("another file's poll");
        close(fd);
        usleep(200);
    }
    return NULL;
}

/* What /sys says of the cameras, read beside all. */
static void *texts(void *a)
{
    (void)a;
    while (!quit) {
        const char *dirs[] = {"/sys/class/video4linux", "/sys/bus/usb/devices"};
        int i;
        for (i = 0; i < 2; i++) {
            DIR *d = opendir(dirs[i]);
            struct dirent *e;
            while (d && (e = readdir(d))) {
                char p[400], t[64];
                const char *n[] = {"name", "uvc_discarded", "dev"};
                int j, fd;
                for (j = 0; j < 3; j++) {
                    snprintf(p, sizeof p, "%s/%s/%s", dirs[i], e->d_name, n[j]);
                    fd = open(p, O_RDONLY);
                    if (fd >= 0) {
                        if (read(fd, t, sizeof t) < 0 && errno != ENODEV)
                            bad("a file of /sys");
                        close(fd);
                    }
                }
            }
            if (d)
                closedir(d);
        }
        usleep(500);
    }
    return NULL;
}

/* The pull: each thread opens, streams and waits; a camera that has gone answers ENODEV and hangs
 * up. */
static void *pulled(void *a)
{
    (void)a;
    while (!quit) {
        struct v4l2_buffer b;
        struct pollfd pf;
        uint8_t *m = NULL;
        int fd = open(node, O_RDWR | O_CLOEXEC), i, n = 0, e;
        if (fd < 0) {
            if (errno != ENOENT && errno != ENODEV && errno != ENXIO)
                bad("open in a pull");
            usleep(1000);
            if (uvc)
                find();
            continue;
        }
        __sync_fetch_and_add(&tries, 1);
        errno = 0;
        if (reqbufs(fd, 3) == 3) {
            m = map(fd, 0);
            for (i = 0; i < 3; i++)
                if (buf(fd, VIDIOC_QBUF, &b, i))
                    break;
            if (i == 3 && !on(fd, 1))
                while (!quit && !buf(fd, VIDIOC_DQBUF, &b, 0)) {
                    n++;
                    if (!(b.flags & V4L2_BUF_FLAG_ERROR))
                        __sync_fetch_and_add(&frames, 1);
                    if (buf(fd, VIDIOC_QBUF, &b, b.index))
                        break;
                    if (!(n & 7)) {
                        on(fd, 0);
                        for (i = 0; i < 3; i++)
                            if (buf(fd, VIDIOC_QBUF, &b, i))
                                break;
                        if (i < 3 || on(fd, 1))
                            break;
                    }
                }
        }
        e = errno;
        if (e == ENODEV) {
            __sync_fetch_and_add(&gones, 1);
            pf.fd = fd;
            pf.events = POLLIN;
            pf.revents = 0;
            if (poll(&pf, 1, 0) != 1 || !(pf.revents & POLLHUP))
                bad("no hangup after a pull");
            if (buf(fd, VIDIOC_QUERYBUF, &b, 0) == 0 || errno != ENODEV)
                bad("a call after a pull");
        } else if (!quit && e && e != EBUSY &&
                   !(uvc && (e == EIO || e == EPIPE || e == ETIMEDOUT))) {
            static char t[64];
            snprintf(t, sizeof t, "errno %d in a pull", e);
            bad(t);
        }
        if (m) {
            memset(m, 7, SIZE);
            if (m[SIZE - 1] != 7)
                bad("the pages after a pull");
        }
        close(fd);
        if (m)
            munmap(m, SIZE);
    }
    return NULL;
}

/* Unplug the test camera and plug it in again. */
static void *puller(void *a)
{
    unsigned r = 1;
    int fd = open(PLUG, O_WRONLY | O_CLOEXEC);
    r += (unsigned)(intptr_t)a;
    if (fd < 0) {
        bad("connected");
        return NULL;
    }
    while (!quit) {
        usleep(1000 + (r = r * 1103515245u + 12345u) % 60000);
        if (pwrite(fd, "0", 1, 0) != 1)
            bad("unplug");
        if (r & 64)
            usleep(r % 5000);
        if (pwrite(fd, "1", 1, 0) != 1)
            bad("plug");
        pulling++;
    }
    close(fd);
    return NULL;
}

/* Run the `n` functions of `fn`, each in a thread, for `secs` seconds. */
static void with(int n, void *(*fn[])(void *), double secs)
{
    pthread_t t[16];
    int i;
    double e = now() + secs;
    quit = 0;
    tries = wrong = frames = gones = 0;
    for (i = 0; i < n; i++)
        pthread_create(&t[i], NULL, fn[i], (void *)(intptr_t)i);
    while (now() < e)
        usleep(20000);
    quit = 1;
    if (sfd > 0)
        on(sfd, 0);
    for (i = 0; i < n; i++)
        pthread_join(t[i], NULL);
}

/* Clear the count of the holds of the big lock, or print it. */
static void calls(const char *set)
{
    char t[2048];
    int fd = open("/sys/kernel/debug/bkl/calls", set ? O_WRONLY : O_RDONLY), n;
    if (fd < 0) {
        printf("cam: no bkl/calls\n");
        return;
    }
    if (set) {
        write(fd, set, 1);
        close(fd);
        return;
    }
    n = read(fd, t, sizeof t - 1);
    if (n > 0) {
        t[n] = 0;
        printf("cam: bkl/calls over the frames:\n%s\n", t);
    }
    close(fd);
}

/* Run the races one after the other, then print what the lock checker reported. */
int main(void)
{
    static void *(*c[])(void *) = {claim, claim, claim, claim, texts},
                             *(*f[])(void *) = {drain, drain, others, others, others, texts},
                             *(*p[])(void *) = {pulled, pulled, pulled, texts, puller, puller};
    char line[600];
    int fd, i, rc = 0;
    double e;
    struct v4l2_buffer b;
    FILE *w;
    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/proc", 0755);
    mkdir("/sys", 0755);
    mount("proc", "/proc", "proc", 0, "");
    mount("sysfs", "/sys", "sysfs", 0, "");
    mount("debugfs", "/sys/kernel/debug", "debugfs", 0, "");
    fd = open("/proc/cmdline", O_RDONLY);
    i = read(fd, line, sizeof line - 1);
    line[i > 0 ? i : 0] = 0;
    close(fd);
    uvc = strstr(line, " uvc") != NULL;
    e = now() + 10;
    while (!find() && now() < e)
        usleep(20000);
    if (!node[0])
        end("no camera");
    printf("cam: %s is %s\n", node, uvc ? "the USB camera" : "vtest");
    fd = open(node, O_RDWR);
    if (yuyv(fd))
        end("no YUYV");
    close(fd);
    if (!strstr(line, "only=")) {
        with(5, c, uvc ? 8 : 4);
        rc |= row("claim");
    }
    if (holders)
        rc |= printf("cam: holders left\n");
    if (!strstr(line, "only=pull")) {
        sfd = open(node, O_RDWR | O_CLOEXEC);
        base = -1;
        if (reqbufs(sfd, 4) != 4)
            end("reqbufs");
        for (i = 0; i < 4; i++) {
            sm[i] = map(sfd, i);
            if (!sm[i] || buf(sfd, VIDIOC_QBUF, &b, i))
                end("buffers");
        }
        calls("0");
        if (on(sfd, 1))
            end("streamon");
        with(6, f, uvc ? strstr(line, "only=frames") ? 25 : 8 : 4);
        rc |= row("frames");
        calls(NULL);
        for (i = 0; i < 4; i++)
            munmap(sm[i], SIZE);
        close(sfd);
        sfd = 0;
    }
    if (uvc)
        printf("cam: frames lost unseen %d in %d steps\n", (int)drift, steps);
    if (strstr(line, "only=frames"))
        end(rc ? "WRONG" : "OK");
    printf("cam: pulls begin\n");
    with(uvc ? 4 : 6, p, uvc ? 14 : 5);
    rc |= row("pull");
    printf("cam: pulls %d\n", pulling);
    w = fopen("/sys/kernel/debug/lockdep/reports", "r");
    if (!w)
        w = fopen("/proc/lockdep_stats", "r");
    while (w && fgets(line, sizeof line, w))
        if (strstr(line, "report") || strstr(line, "debug_locks"))
            printf("cam: %s", line);
    end(rc ? "WRONG" : "OK");
    return 0;
}
