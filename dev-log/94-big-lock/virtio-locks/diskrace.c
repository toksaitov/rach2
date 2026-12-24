/*
 * diskrace.c: races of the virtio disks' bind, removal and work, as the init of
 * a guest of disks.sh, which has a disk of 16 MiB at 00:12.0, on MSI-X, and one
 * of 24 MiB at 00:13.0, on an INTx line. `held`: a disk whose device goes while
 * a descriptor, a mount or a loop device's file holds it gives its number back
 * once the holder has gone, with no bind to ask for it. `rebind`: a bind beside
 * the work that lets go of the disk before it. `load`: reads of both disks
 * beside their unbinds and binds. At the end a bind is under way when the
 * machine is powered off; disks.sh reads in the log whether its disk was reset.
 */
#define _GNU_SOURCE
#include "crew.h"
#include <sys/ioctl.h>

#define DRV "/sys/bus/pci/drivers/virtio-pci/"
#define BLOCK 4096
static const char *const slot[2] = {"0000:00:12.0", "0000:00:13.0"};
static const long sectors[2] = {32768, 49152};

/* The number of the disk of `k`, by its size, or -1. */
static int find(int k)
{
    char path[64], b[32];
    int n;
    for (n = 0; n < 12; n++) {
        snprintf(path, sizeof(path), "/sys/block/disk%d/size", n);
        if (slurp(path, b, sizeof(b)) > 0 && atol(b) == sectors[k]) return n;
    }
    return -1;
}
/* An open of disk `n`, or -1. */
static int disk(int n, int flags)
{
    char path[32];
    snprintf(path, sizeof(path), "/dev/disk%d", n);
    return open(path, flags | O_CLOEXEC);
}
static int give_up(int k) { return put(DRV "unbind", slot[k]) == 12 ? 0 : -1; }
static int take(int k) { return put(DRV "bind", slot[k]) == 12 ? 0 : -1; }

/* The kernel's log from now on, and its next record that holds `what`, waited
 * for up to `ms`: 1 when it came. */
static int log_open(void)
{
    int fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    lseek(fd, 0, SEEK_END);
    return fd;
}
static int log_wait(int fd, const char *what, int ms)
{
    struct timespec a, b;
    char line[1024];
    int n;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (;;) {
        while ((n = read(fd, line, sizeof(line) - 1)) > 0 || (n < 0 && errno == EPIPE)) {
            line[n > 0 ? n : 0] = 0;
            if (strstr(line, what)) return 1;
        }
        clock_gettime(CLOCK_MONOTONIC, &b);
        if ((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000 >= ms) return 0;
        usleep(200);
    }
}

/* ---- the pattern that patterns.py wrote to a block, by its disk and number,
 * in blocks 3000 to 3063, past what the disk's ext2 uses ---- */

static void fill(int k, int block, uint32_t *b)
{
    int i;
    for (i = 0; i < BLOCK / 4; i++) b[i] = (uint32_t)(k + 1) << 28 | (uint32_t)block << 12 | i;
}
static int right(int k, int block, const uint32_t *b)
{
    static __thread uint32_t want[BLOCK / 4];
    fill(k, block, want);
    return !memcmp(b, want, BLOCK);
}
/* ---- held ---- */

static void held(void)
{
    static const char *const kinds[] = {"a descriptor", "a mount", "a loop device"};
    char b[BLOCK], line[64], dev[32];
    int r, n = rounds / 20 + 3;
    for (r = 0; r < n; r++) {
        int kind = r % 3, k = r / 3 % 2, d = find(k), fd = -1, img = -1, loop = -1, log;
        if (d < 0) { bad("no disk", k, r); take(k); continue; }
        snprintf(dev, sizeof(dev), "/dev/disk%d", d);
        if (kind == 0) {
            fd = disk(d, O_RDONLY);
        } else {
            if (mount(dev, "/mnt", "ext2", 0, NULL) != 0) { bad("a mount", k, r); continue; }
            if (kind == 2) {
                img = open("/mnt/img", O_RDWR | O_CREAT | O_CLOEXEC, 0600);
                ftruncate(img, 1 << 20);
                loop = open("/dev/loop0", O_RDWR | O_CLOEXEC);
                if (ioctl(loop, 0x4c00, img) != 0) bad("a loop device", k, r);
                close(img);
            }
        }
        log = log_open();
        if (give_up(k) != 0) bad("an unbind", k, r);
        if (find(k) >= 0) bad("a disk shown after its unbind", d, r);
        snprintf(line, sizeof(line), "disk%d: released", d);
        if (log_wait(log, line, 150)) bad(kinds[kind], d, r);
        if (fd >= 0 && (pread(fd, b, BLOCK, 1 << 20) != -1 || errno != EIO)) bad("a read of a disk gone", d, r);
        if (fd >= 0) close(fd);
        if (loop >= 0) { ioctl(loop, 0x4c01, 0); close(loop); }
        if (kind && umount("/mnt") != 0) bad("an unmount", d, r);
        if (!log_wait(log, line, 1000)) bad("a number that does not come back, after", kind, d);
        close(log);
        if (take(k) != 0) bad("a bind", k, r);
        if (find(k) != d) bad("another number", find(k), d);
    }
}

/* ---- rebind ---- */

static void rebind(void)
{
    static uint32_t b[BLOCK / 4] __attribute__((aligned(BLOCK)));
    char line[64];
    int r, n = rounds / 10 + 3;
    for (r = 0; r < n; r++) {
        int k = r & 1, d = find(k), fd = disk(d, O_RDONLY), log = log_open(), block = 3000 + r % 64;
        if (fd < 0) { bad("no disk", k, r); close(log); give_up(k); take(k); continue; }
        if (give_up(k) != 0) bad("an unbind", k, r);
        close(fd);
        snprintf(line, sizeof(line), "disk%d: released", d);
        /* Every other round meets the work as it lets go of the disk. */
        if (r & 2) usleep(r * 7919 % 100000);
        else if (!log_wait(log, line, 1000)) bad("a number that does not come back", d, r);
        close(log);
        if (take(k) != 0) bad("a bind", k, r);
        usleep(20000);
        fd = disk(find(k), O_RDONLY | O_DIRECT);
        if (fd < 0) { bad("a disk lost after its bind", k, r); continue; }
        memset(b, 0, BLOCK);
        if (pread(fd, b, BLOCK, (off_t)block * BLOCK) != BLOCK || !right(k, block, b)) bad("a disk's first read", k, r);
        close(fd);
    }
}

/* ---- load ---- */

static void load_crew(int t)
{
    static uint32_t page[THREADS][BLOCK / 4] __attribute__((aligned(BLOCK)));
    int r, k, fd, n, block;
    if (t == 0) {
        for (r = 0; r < rounds / 2 + 2; r++) {
            usleep(1000 + r * 131 % 3000);
            if (give_up(r & 1) != 0) bad("an unbind", r & 1, r);
            if (r % 3 == 0) usleep(r * 37 % 2000);
            if (take(r & 1) != 0) bad("a bind", r & 1, r);
        }
        sh->at[0] = 1;
        return;
    }
    for (r = t; !sh->at[0]; r++) {
        k = (r + t) & 1;
        n = find(k);
        fd = n < 0 ? -1 : disk(n, O_RDONLY | O_DIRECT);
        if (fd < 0) { sh->at[1 + k]++; continue; }
        for (n = 0; n < 200 && !sh->at[0]; n++) {
            block = 3000 + (n * 7 + t) % 64;
            errno = 0;
            if (pread(fd, page[t], BLOCK, (off_t)block * BLOCK) == BLOCK) {
                __sync_fetch_and_add(&sh->at[3 + k], 1);
                /* The number may have gone to the other disk since `find`. */
                if (!right(k, block, page[t]) && !right(!k, block, page[t])) bad("the text of a block", k, block);
            } else {
                if (errno != EIO && errno != ENXIO && errno != ENODEV) bad("a read's error", k, r);
                break;
            }
        }
        close(fd);
    }
}
static void load(void)
{
    crew(load_crew);
    if (sh->at[3] < rounds || sh->at[4] < rounds) bad("few reads", sh->at[3], sh->at[4]);
    printf("row load: reads %ld and %ld, turns without a disk %ld and %ld\n", sh->at[3], sh->at[4], sh->at[1], sh->at[2]);
}

/* A bind of the first disk is under way at the power off. */
static void stop(void)
{
    give_up(0);
    printf("diskrace: the machine stops beside a bind\n");
    fflush(stdout);
    if (fork() == 0) { take(0); pause(); }
    usleep(20000);
}

static const struct row rows[] = {{"held", held}, {"rebind", rebind}, {"load", load}};

int main(void)
{
    mkdir("/sys", 0755); mkdir("/dev", 0755); mkdir("/mnt", 0755);
    mount("sys", "/sys", "sysfs", 0, NULL);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    crew_end = stop;
    return crew_main("diskrace", rows, sizeof(rows) / sizeof(rows[0]));
}
