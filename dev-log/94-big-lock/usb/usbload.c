/* usbload.c: process 1 of the USB guests. The boot line's `load=` names what
 * runs until the host powers the guest down through the serial port: `disks`
 * writes, reads, mounts and unmounts the sticks, `input` counts keys and motion,
 * `camera` streams from a camera while another process sets its brightness,
 * `setup` sets one stick up, and `idle` does nothing between two readings;
 * `+hogs` adds two programs that hold the big lock again and again. The line
 * `lamp n` or `lamp f` lights the USB keyboard's Caps Lock lamp or puts it out. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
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

enum { READ_BACK, RAW_LOST, WRONG, FILES, FILE_LOST, MOUNTS, MOUNT_LOST, UNMOUNTS, BUSY, TURNS, COUNTS };
static const char *const names[COUNTS] = {"raw-reads", "raw-lost", "WRONG", "files", "file-lost",
                                          "mounts", "mount-lost", "unmounts", "umount-refused", "turns"};
struct shared {
    long count[4][COUNTS];
    long turn[16];
};
static struct shared *all;
static volatile sig_atomic_t stop;

static void on_term(int s) { (void)s; stop = 1; }

static void show(const char *path)
{
    char b[4096];
    int fd = open(path, O_RDONLY);
    long n;

    if (fd < 0) { printf("load: %s: %s\n", path, strerror(errno)); return; }
    while ((n = read(fd, b, sizeof(b))) > 0) (void)!write(1, b, n);
    close(fd);
}

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/* Read 64 KiB at a time of partition 2 of disk `d`, whose every sector is
 * filled with its number on the disk. */
static void raw(int d, int slot)
{
    static unsigned long long in[8192] __attribute__((aligned(4096)));
    char path[32];
    unsigned seed = 1;

    snprintf(path, sizeof(path), "/dev/disk%dp2", d);
    while (!stop) {
        int fd = open(path, O_RDONLY);

        all->turn[slot]++;
        if (fd < 0) { usleep(2000); continue; }
        while (!stop) {
            unsigned long long at = (unsigned)rand_r(&seed) % 256 * 128;
            int k;

            all->turn[slot]++;
            if (pread(fd, in, sizeof(in), (off_t)at * 512) != sizeof(in)) { all->count[d][RAW_LOST]++; break; }
            all->count[d][READ_BACK]++;
            for (k = 0; k < 8192 && in[k] == 51200 + at + (unsigned)k / 64; k++) ;
            if (k < 8192) all->count[d][WRONG]++;
        }
        close(fd);
    }
}

/* Mount partition `part` of disk `d`, use a file there when `files`, and
 * unmount it, until told to stop. */
static void mounts(int d, int part, int files, int slot)
{
    static char buf[49152], in[49152];
    char path[32], dir[32], file[48];
    int turn = 0;

    snprintf(path, sizeof(path), "/dev/disk%dp%d", d, part);
    snprintf(dir, sizeof(dir), "/tmp/m%d%d", d, part);
    snprintf(file, sizeof(file), "%s/f", dir);
    mkdir(dir, 0755);
    while (!stop) {
        int k;

        all->turn[slot]++;
        if (mount(path, dir, "ext2", 0, NULL)) {
            if (errno != ENOENT && errno != ENXIO) all->count[d][MOUNT_LOST]++;
            usleep(2000);
            continue;
        }
        all->count[d][MOUNTS]++;
        for (k = 0; k < files && !stop; k++) {
            int fd = open(file, O_RDWR | O_CREAT | O_TRUNC, 0644), bad;

            all->turn[slot]++;
            memset(buf, ++turn, sizeof(buf));
            bad = fd < 0 || write(fd, buf, sizeof(buf)) != sizeof(buf) || fsync(fd) ||
                  pread(fd, in, sizeof(in), 0) != sizeof(in);
            if (!bad && memcmp(buf, in, sizeof(buf))) all->count[d][WRONG]++;
            if (fd >= 0) close(fd);
            if (bad) { all->count[d][FILE_LOST]++; break; }
            all->count[d][FILES]++;
            if (k % 4 == 3) unlink(file);
        }
        while (umount(dir)) {
            if (errno != EBUSY) all->count[d][BUSY]++;
            if (umount2(dir, MNT_DETACH) == 0) break;
            usleep(1000);
        }
        all->count[d][UNMOUNTS]++;
    }
}

static pid_t children[16];
static int nchildren;
#define CHILD(call) do { if ((children[nchildren] = fork()) == 0) { signal(SIGTERM, on_term); call; _exit(0); } nchildren++; } while (0)

static void disks(int n)
{
    int d;

    for (d = 1; d <= n; d++) {
        CHILD(raw(d, nchildren));
        CHILD(mounts(d, 1, 6, nchildren));
        CHILD(mounts(d, 3, d & 1, nchildren));
    }
}

static void report(void)
{
    int d, k;

    for (d = 1; d < 4; d++) {
        if (!all->count[d][READ_BACK] && !all->count[d][MOUNTS]) continue;
        printf("load: disk%d:", d);
        for (k = 0; k < TURNS; k++) printf(" %s %ld", names[k], all->count[d][k]);
        printf("\n");
    }
}

/* Every event device, with what came of it; with `again`, opened again as
 * devices come, which takes the big lock five times a second. */
static void input(int again)
{
    struct pollfd p[16];
    char open_[32] = {0};
    int at[16];
    long down = 0, up = 0, moved = 0, expect = -1, wrong = 0, lefts = 0, gone = 0;
    int n = 0, i;
    double last = now(), said = now(), began = now(), late = 0;

    while (!stop) {
        if (n == 0 || (now() - last > 0.2 && (again || now() - began < 1))) {
            for (i = 0; i < 32 && n < 16; i++) {
                char path[32], name[64] = "";
                int fd;

                if (open_[i]) continue;
                snprintf(path, sizeof(path), "/dev/input/event%d", i);
                fd = open(path, O_RDONLY | O_NONBLOCK);
                if (fd < 0) continue;
                ioctl(fd, EVIOCGNAME(sizeof(name)), name);
                (void)ioctl(fd, EVIOCSCLOCKID, &(int){CLOCK_MONOTONIC});
                printf("load: input: %s is %s\n", path, name);
                open_[i] = 1;
                p[n].fd = fd;
                at[n] = i;
                p[n++].events = POLLIN;
            }
            last = now();
        }
        poll(p, (nfds_t)n, 100);
        for (i = 0; i < n; i++) {
            struct input_event e[32];
            long got;

            while ((got = read(p[i].fd, e, sizeof(e))) > 0) {
                long k;

                for (k = 0; k < got / (long)sizeof(e[0]); k++) {
                    double was = now() - (double)e[k].time.tv_sec - (double)e[k].time.tv_usec / 1e6;

                    if (was > late && now() - began > 1.3) late = was;
                    if (e[k].type == EV_KEY && e[k].code >= KEY_1 && e[k].code <= KEY_9) {
                        if (e[k].value == 1) {
                            down++;
                            if (expect >= 0 && e[k].code != expect) wrong++;
                            expect = e[k].code == KEY_9 ? KEY_1 : e[k].code + 1;
                        } else if (e[k].value == 0) up++;
                    } else if (e[k].type == EV_KEY && e[k].code == BTN_LEFT) lefts++;
                    else if (e[k].type == EV_REL && e[k].code == REL_X) moved += e[k].value;
                }
            }
            if (got < 0 && errno == ENODEV) { /* gone: its number may be another's next */
                close(p[i].fd);
                open_[at[i]] = 0;
                gone++;
                n--;
                p[i] = p[n];
                at[i] = at[n];
                i--;
            }
        }
        if (now() - said > 5) {
            printf("load: input: down %ld up %ld order-broken %ld moved %ld left %ld\n", down, up, wrong, moved, lefts);
            said = now();
        }
    }
    printf("load: input: end: down %ld up %ld order-broken %ld moved %ld left %ld gone %ld, read at most %.0f us after its stamp\n", down, up, wrong, moved, lefts, gone, late * 1e6);
}

/* The camera's frames, from one stream after another of 40 frames, each read to its
 * end or to the camera's going: a frame's length and the rise of the sequence are judged. */
static void camera(int slot)
{
    long frames = 0, streams = 0, wrong = 0, gone = 0, refused = 0, skipped = 0, flagged = 0;

    while (!stop) {
        struct v4l2_format f = {0};
        struct v4l2_requestbuffers r = {0};
        void *map[4] = {0};
        enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        unsigned long len[4] = {0};
        long seq = -1;
        unsigned i, k;
        int fd = open("/dev/video0", O_RDWR), bad = 0;

        all->turn[slot]++;
        if (fd < 0) { usleep(3000); continue; }
        f.type = r.type = type;
        f.fmt.pix.width = 640;
        f.fmt.pix.height = 480;
        f.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
        r.count = 4;
        r.memory = V4L2_MEMORY_MMAP;
        bad = ioctl(fd, VIDIOC_S_FMT, &f) || ioctl(fd, VIDIOC_REQBUFS, &r);
        for (i = 0; i < r.count && i < 4 && !bad; i++) {
            struct v4l2_buffer b = {0};

            b.type = type; b.memory = V4L2_MEMORY_MMAP; b.index = i;
            bad = ioctl(fd, VIDIOC_QUERYBUF, &b) != 0;
            len[i] = b.length;
            if (!bad) map[i] = mmap(NULL, b.length, PROT_READ, MAP_SHARED, fd, b.m.offset);
            bad = bad || map[i] == MAP_FAILED || ioctl(fd, VIDIOC_QBUF, &b);
        }
        bad = bad || ioctl(fd, VIDIOC_STREAMON, &type);
        if (!bad) streams++;
        else if (errno == ENODEV) gone++;
        else { refused++; printf("load: camera: not started: %s\n", strerror(errno)); }
        for (k = 0; k < 40 && !bad && !stop; k++) {
            struct v4l2_buffer b = {0};

            b.type = type; b.memory = V4L2_MEMORY_MMAP;
            all->turn[slot]++;
            if (ioctl(fd, VIDIOC_DQBUF, &b)) { gone += errno == ENODEV; bad = 1; break; }
            frames++;
            flagged += (b.flags & V4L2_BUF_FLAG_ERROR) != 0;
            wrong += !(b.flags & V4L2_BUF_FLAG_ERROR) && b.bytesused != 614400;
            wrong += (long)b.sequence <= seq;
            skipped += (long)b.sequence - seq - 1;
            seq = b.sequence;
            if (ioctl(fd, VIDIOC_QBUF, &b)) { gone += errno == ENODEV; bad = 1; }
        }
        if (!bad) (void)ioctl(fd, VIDIOC_STREAMOFF, &type);
        for (i = 0; i < 4; i++) if (map[i] && map[i] != MAP_FAILED) munmap(map[i], len[i]);
        close(fd);
    }
    printf("load: input: end: camera: frames %ld streams %ld WRONG %ld gone %ld refused %ld skipped %ld flagged %ld\n",
           frames, streams, wrong, gone, refused, skipped, flagged);
}

/* The camera's brightness set and read back, each a request on endpoint zero that sleeps. */
static void brightness(int slot)
{
    long sets = 0, wrong = 0, gone = 0, other = 0;
    int v = 0;

    while (!stop) {
        int fd = open("/dev/video0", O_RDWR);

        all->turn[slot]++;
        if (fd < 0) { usleep(3000); continue; }
        while (!stop) {
            struct v4l2_control c = {V4L2_CID_BRIGHTNESS, 0};

            v = (v + 1) % 60;
            c.value = v;
            all->turn[slot]++;
            if (ioctl(fd, VIDIOC_S_CTRL, &c) || (c.value = -99, ioctl(fd, VIDIOC_G_CTRL, &c))) {
                if (errno == ENODEV) gone++; else other++;
                break;
            }
            wrong += c.value != v;
            sets++;
            usleep(1000);
        }
        close(fd);
    }
    printf("load: input: end: brightness: sets %ld WRONG %ld gone %ld other %ld\n", sets, wrong, gone, other);
}

/* Times of 8 MiB written to a file of a stick and synced, and of 16 MiB read
 * from its second partition, which nobody has read since it was plugged. */
static void speed(void)
{
    static char buf[65536];
    double t0, t1, t2, t3;
    long n, got = 0;
    int fd, i, bad;

    mkdir("/tmp/v", 0755);
    bad = mount("/dev/disk1p1", "/tmp/v", "ext2", 0, NULL) != 0;
    fd = open("/tmp/v/speed", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    memset(buf, 7, sizeof(buf));
    t0 = now();
    for (i = 0; i < 128; i++) bad |= write(fd, buf, sizeof(buf)) != sizeof(buf);
    bad |= fsync(fd) != 0;
    t1 = now();
    close(fd);
    bad |= umount("/tmp/v") != 0;
    fd = open("/dev/disk1p2", O_RDONLY);
    t2 = now();
    while ((n = read(fd, buf, sizeof(buf))) > 0) got += n;
    t3 = now();
    close(fd);
    printf("load: did: speed: write %.0f ms, read %.0f ms of %ld KiB%s\n", (t1 - t0) * 1e3, (t3 - t2) * 1e3, got >> 10, bad ? ", FAILED" : "");
}

/* Hold the big lock again and again: the text of /proc/cpuinfo is made under it. */
static void hog(int slot)
{
    static char buf[65536];

    while (!stop) {
        int fd = open("/proc/cpuinfo", O_RDONLY);

        all->turn[slot]++;
        while (read(fd, buf, sizeof(buf)) > 0) ;
        close(fd);
    }
}

/* Light the Caps Lock lamp of the USB keyboard, or put it out, by a write to its
 * event device, as a program does. */
static void lamp(int on)
{
    char path[32], name[64];
    struct input_event e = {.type = EV_LED, .code = LED_CAPSL, .value = on};
    int i, fd;

    for (i = 0; i < 32; i++) {
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        fd = open(path, O_RDWR | O_NONBLOCK);
        if (fd < 0) continue;
        name[0] = 0;
        ioctl(fd, EVIOCGNAME(sizeof(name)), name);
        if (strstr(name, "USB Keyboard")) (void)!write(fd, &e, sizeof(e));
        close(fd);
    }
    printf("load: did: lamp %d\n", on);
}

/* Wake the boot processor fifty times a second and do nothing there. */
static void beat(int slot)
{
    cpu_set_t one;

    CPU_ZERO(&one);
    CPU_SET(0, &one);
    sched_setaffinity(0, sizeof(one), &one);
    while (!stop) { usleep(20000); all->turn[slot]++; }
}

static int sh(const char *cmd)
{
    int st;
    pid_t p = fork();

    if (p == 0) { execl("/sbin/busybox", "sh", "-c", cmd, (char *)NULL); _exit(127); }
    waitpid(p, &st, 0);
    return st;
}

/* One set-up of a stick: files of 1 to 200 KiB in directories, some of them
 * synced alone, names changed and removed, a sync between, and the unmount. */
static void setup(void)
{
    static char buf[204800];
    char path[64], to[64];
    int i, bad = 0;

    mkdir("/tmp/s", 0755);
    bad |= mount("/dev/disk1p1", "/tmp/s", "ext2", 0, NULL) != 0;
    for (i = 0; i < 60; i++) {
        int fd;

        if (i % 10 == 0) {
            snprintf(path, sizeof(path), "/tmp/s/d%d", i / 10);
            bad |= mkdir(path, 0755) != 0;
        }
        snprintf(path, sizeof(path), "/tmp/s/d%d/f%d", i / 10, i);
        fd = open(path, O_RDWR | O_CREAT, 0644);
        memset(buf, i + 1, sizeof(buf));
        bad |= fd < 0 || write(fd, buf, (size_t)(1 + i * 37 % 200) * 1024) < 0;
        if (i % 7 == 0) bad |= fsync(fd) != 0;
        close(fd);
        if (i % 5 == 4) {
            snprintf(to, sizeof(to), "/tmp/s/d%d/g%d", i / 10, i);
            bad |= rename(path, to) != 0;
        }
        if (i % 11 == 10) {
            snprintf(path, sizeof(path), "/tmp/s/d%d/f%d", (i - 1) / 10, i - 1);
            unlink(path);
        }
        if (i % 20 == 19) sync();
    }
    bad |= umount("/tmp/s") != 0;
    printf("load: did: setup %s\n", bad ? "FAILED" : "whole");
}

int main(void)
{
    static char line[1024], cmd[256];
    long before[16] = {0};
    int fd, i, len = 0, quiet = 0;
    double looked;
    struct pollfd in = {0, POLLIN, 0};

    setvbuf(stdout, NULL, _IONBF, 0);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sys", "/sys", "sysfs", 0, NULL);
    mount("debug", "/sys/kernel/debug", "debugfs", 0, NULL);
    mount("tmp", "/tmp", "tmpfs", 0, NULL);
    all = mmap(NULL, sizeof(*all), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    fd = open("/proc/cmdline", O_RDONLY);
    (void)!read(fd, line, sizeof(line) - 1);
    close(fd);
    show("/proc/usb");
    (void)!write(open("/sys/kernel/debug/usb/pump", O_WRONLY), "0", 1);
    printf("load: started at %.3f\n", now());
    if (strstr(line, "load=one")) disks(1);
    if (strstr(line, "load=two")) disks(2);
    if (strstr(line, "+input")) CHILD(input(!strstr(line, "+hogs")));
    for (i = 0; strstr(line, "+hogs") && i < 2; i++) CHILD(hog(nchildren));
    if (strstr(line, "+beat")) CHILD(beat(nchildren));
    if (strstr(line, "load=camera")) { CHILD(camera(nchildren)); CHILD(brightness(nchildren)); }
    /* A command a line from the host: a shell's, or `counts` or `off`. */
    looked = now();
    for (;;) {
        char c;

        if (now() - looked > 10) { /* a child that has made no turn is stuck */
            for (i = 0; i < nchildren; i++) {
                if (all->turn[i] == before[i] && all->turn[i]) { printf("load: STUCK: child %d after %ld turns\n", i, all->turn[i]); quiet++; }
                before[i] = all->turn[i];
            }
            looked = now();
            if (quiet == 1) show("/proc/usb");
        }
        if (poll(&in, 1, nchildren ? 1000 : -1) <= 0) continue;
        if (read(0, &c, 1) != 1) continue;
        if (c != '\n' && c != '\r') { if (len < 255) cmd[len++] = c; continue; }
        cmd[len] = 0;
        i = len;
        len = 0;
        if (!i || (cmd[0] >= '0' && cmd[0] <= '9')) continue;
        if (!strcmp(cmd, "off")) break;
        if (!strcmp(cmd, "counts")) report();
        else if (!strcmp(cmd, "setup")) setup();
        else if (!strcmp(cmd, "speed")) speed();
        else if (!strncmp(cmd, "lamp ", 5)) lamp(cmd[5] == 'n');
        else printf("load: did: status %x\n", sh(cmd));
    }
    for (i = 0; i < nchildren; i++) kill(children[i], SIGTERM);
    for (i = 0; i < nchildren; i++) {
        int st, k;

        for (k = 0; k < 150 && waitpid(children[i], &st, WNOHANG) == 0; k++) usleep(100000);
        if (k == 150) printf("load: HUNG: child %d\n", i);
    }
    report();
    show("/sys/kernel/debug/usb/pump");
    show("/proc/usb");
    if (access("/proc/lockdep_stats", R_OK) == 0) {
        show("/proc/lockdep");
        /* last, a fault of the checker's own, which it must report */
        (void)!write(open("/sys/kernel/debug/lockdep/inject", O_WRONLY), "abba", 4);
        show("/proc/lockdep_stats");
    }
    printf("load: all done\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
