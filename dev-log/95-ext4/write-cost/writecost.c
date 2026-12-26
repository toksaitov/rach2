/*
 * writecost.c: a root's init that times small writes and an fsync beside a
 * large copy on the volume of the first disk, on Rach2 or on Linux.
 *
 * The words of the kernel's line choose the work:
 *
 *   wc.type=T    the type the volume is mounted as, ext2 unless given
 *   wc.rounds=N  the rounds of the small writes, 3 unless given
 *   wc.copy=N    the MiB of the copy, 4096 unless given, 0 for none
 *   wc.only=NAME one group alone: `small`, the small writes, `pieces`, the
 *                files in many pieces, or `copy`
 *   wc.pieces=N  the pieces of such a file, 20,000 unless given
 *
 * Each line of the result is `writecost: result: CASE ROUND ...`: `append`,
 * 100,000 writes of 100 bytes to the end of a file; `files`, 4,000 new files of
 * 3,000 bytes; `over`, 20,000 writes of 4 KiB at random in a synced file of 64
 * MiB: the microseconds of a write and the milliseconds of the sync behind them
 * all; `sync`, 300 writes of 100 bytes with an fsync each: the median, the
 * ninth of ten and the longest in microseconds, and the disk's writes and
 * sectors for one; `pair`, the same with 100 bytes appended to another file
 * before each, which nobody syncs. `beside` is the same with a
 * pause of 20 ms between two, while a process copies: the count comes first, and
 * the copy's seconds last. The machine powers off at the end.
 *
 * The group `pieces` runs on ext4 alone and asks what the leaves of an extent
 * tree cost, with the disk's writes and sectors beside each time. `apart` writes
 * N blocks of 4 KiB with a hole behind each, so an extent for each; `steps`
 * takes them by a call of fallocate each. `brim` is a file whose last leaf is
 * exactly full, and `room` one whose last leaf has room for two extents more:
 * each gets 100,000 writes of 100 bytes at its end, which make its last extent
 * longer, and then 300 times 64 KiB before a synced write to another file, whose
 * times are `brim-beside` and `room-beside`.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* The extents that a leaf holds in blocks of 4 KiB. */
#define LEAF_HOLDS 340

static char line[4096], block[1 << 20];
static double times[100000];

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

static void die(const char *what)
{
    printf("writecost: %s: %s\n", what, strerror(errno));
    fflush(stdout);
    sleep(1);
    reboot(RB_POWER_OFF);
    _exit(1);
}

static void need(int ok, const char *what)
{
    if (!ok)
        die(what);
}

static long word(const char *name, long def)
{
    const char *p = strstr(line, name);

    return p ? atol(p + strlen(name)) : def;
}

/** Whether the group `name` is to run. */
static int asked(const char *name)
{
    const char *p = strstr(line, "wc.only=");

    return !p || strncmp(p + 8, name, strlen(name)) == 0;
}

static int order(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;

    return x < y ? -1 : x > y;
}

static int make(const char *path, int flags)
{
    int fd = open(path, O_CREAT | O_RDWR | flags, 0644);

    need(fd >= 0, path);
    return fd;
}

/** Print the times of a case of `n` writes in `us` and of the sync behind it. */
static void told(const char *name, long round, long n, double us, double sync_us)
{
    printf("writecost: result: %s %ld write_us %.2f sync_ms %.1f all_ms %.1f\n", name, round, us / n,
           sync_us / 1e3, (us + sync_us) / 1e3);
}

static void append(long round)
{
    int fd = make("/mnt/append", O_TRUNC), i;
    double at = now(), then;

    for (i = 0; i < 100000; i++)
        need(write(fd, block, 100) == 100, "append");
    then = now();
    need(fsync(fd) == 0, "fsync");
    told("append", round, i, then - at, now() - then);
    close(fd);
    need(unlink("/mnt/append") == 0, "unlink");
    sync();
}

static void files(long round)
{
    char path[64];
    double at, then;
    int i, fd;

    need(mkdir("/mnt/files", 0755) == 0, "mkdir");
    at = now();
    for (i = 0; i < 4000; i++) {
        snprintf(path, sizeof(path), "/mnt/files/f%d", i);
        fd = make(path, O_EXCL);
        need(write(fd, block, 3000) == 3000, path);
        close(fd);
    }
    then = now();
    sync();
    told("files", round, i, then - at, now() - then);
    for (i = 0; i < 4000; i++) {
        snprintf(path, sizeof(path), "/mnt/files/f%d", i);
        need(unlink(path) == 0, path);
    }
    need(rmdir("/mnt/files") == 0, "rmdir");
    sync();
}

static void over(long round)
{
    int fd = make("/mnt/over", 0), i;
    unsigned dice = 1 + (unsigned)round;
    double at, then;

    if (round == 0)
        for (i = 0; i < 64; i++)
            need(write(fd, block, sizeof(block)) == (ssize_t)sizeof(block), "over");
    need(fsync(fd) == 0, "fsync");
    at = now();
    for (i = 0; i < 20000; i++) {
        dice = dice * 1103515245u + 12345u;
        need(pwrite(fd, block, 4096, (off_t)(dice >> 8) % 16384 * 4096) == 4096, "over");
    }
    then = now();
    need(fsync(fd) == 0, "fsync");
    told("over", round, i, then - at, now() - then);
    close(fd);
}

/** Write 100 bytes to `fd` and sync them; the microseconds it took. */
static double synced(int fd)
{
    double at = now();

    need(write(fd, block, 100) == 100 && fsync(fd) == 0, "a synced write");
    return now() - at;
}

static void spread(const char *name, long round, int n, double copy)
{
    qsort(times, (size_t)n, sizeof(times[0]), order);
    printf("writecost: result: %s %ld n %d median_us %.0f ninth_us %.0f most_us %.0f copy_s %.2f\n",
           name, round, n, times[n / 2], times[n * 9 / 10], times[n - 1], copy);
}

/** The writes the disk has ended and the sectors they had. */
static void disk_counts(long out[2])
{
    char text[8192], *p;
    int fd = open("/proc/diskstats", O_RDONLY);
    ssize_t n = fd >= 0 ? read(fd, text, sizeof(text) - 1) : -1;

    need(n > 0, "/proc/diskstats");
    close(fd);
    text[n] = 0;
    p = strstr(text, " vda ");
    p = p ? p : strstr(text, " disk0 ");
    need(p && sscanf(p, " %*s %*s %*s %*s %*s %ld %*s %ld", &out[0], &out[1]) == 2, "the disk's line");
}

/** Print what the disk wrote for each of the `n` calls of a case since it had
 * written `from`. */
static void counted(const char *name, long round, long n, const long from[2])
{
    long to[2];

    disk_counts(to);
    printf("writecost: result: %s %ld writes %.2f sectors %.1f\n", name, round,
           (double)(to[0] - from[0]) / n, (double)(to[1] - from[1]) / n);
}

static void each(long round, int pair)
{
    int fd = make("/mnt/each", O_TRUNC), other = make("/mnt/other", O_TRUNC), i;
    long from[2];

    disk_counts(from);
    for (i = 0; i < 300; i++) {
        need(!pair || write(other, block, 100) == 100, "other");
        times[i] = synced(fd);
    }
    spread(pair ? "pair" : "sync", round, i, 0);
    counted(pair ? "pair" : "sync", round, i, from);
    close(other);
    close(fd);
    sync();
}

/** Make a file of `n` blocks with a hole behind each, by writes or, with
 * `steps`, by calls of fallocate, and sync it; its descriptor. With a `name` the
 * times and the disk's writes are printed. */
static int pieces(const char *name, long round, long n, int steps)
{
    int fd = make("/mnt/pieces", O_TRUNC);
    double at, then;
    long from[2], i;

    disk_counts(from);
    at = now();
    for (i = 0; i < n; i++) {
        off_t to = (off_t)i * 8192;

        need(steps ? fallocate(fd, 0, to, 4096) == 0 : pwrite(fd, block, 4096, to) == 4096,
             "a piece");
    }
    then = now();
    need(fsync(fd) == 0, "fsync");
    if (name) {
        told(name, round, n, then - at, now() - then);
        counted(name, round, n, from);
    }
    return fd;
}

/** Write at the end of a file whose last leaf has room for `room` extents, and
 * then beside the syncs of another file. */
static void brim(const char *name, long round, long room)
{
    int other = make("/mnt/other", O_TRUNC), fd, i;
    char beside[32];
    double at, then;
    long from[2];

    synced(other); /* its block is not the one behind the file's end */
    fd = pieces(NULL, round, 5 * LEAF_HOLDS - room, 0);
    need(lseek(fd, 0, SEEK_END) > 0, "lseek");
    disk_counts(from);
    at = now();
    for (i = 0; i < 100000; i++)
        need(write(fd, block, 100) == 100, name);
    then = now();
    need(fsync(fd) == 0, "fsync");
    told(name, round, i, then - at, now() - then);
    counted(name, round, i, from);
    snprintf(beside, sizeof(beside), "%s-beside", name);
    disk_counts(from);
    for (i = 0; i < 300; i++) {
        need(write(fd, block, 65536) == 65536, beside);
        times[i] = synced(other);
    }
    spread(beside, round, i, 0);
    counted(beside, round, i, from);
    close(other);
    close(fd);
}

static void leaves(long round, long n)
{
    close(pieces("apart", round, n, 0));
    close(pieces("steps", round, n, 1));
    brim("brim", round, 0);
    brim("room", round, 2);
    need(unlink("/mnt/pieces") == 0, "unlink");
    sync();
}

static void copying(long mib)
{
    int fd = make("/mnt/copy", O_TRUNC);

    while (mib-- > 0)
        need(write(fd, block, sizeof(block)) == (ssize_t)sizeof(block), "copy");
    _exit(0);
}

static void beside(long mib)
{
    int fd = make("/mnt/beside", O_TRUNC), n = 0, status = 0;
    double at = now(), end;
    pid_t pid = fork();

    need(pid >= 0, "fork");
    if (pid == 0)
        copying(mib);
    do {
        times[n++] = synced(fd);
        usleep(20000);
    } while (waitpid(pid, &status, WNOHANG) == 0);
    end = now();
    need(status == 0, "the copy");
    spread("beside", 0, n, (end - at) / 1e6);
    at = now();
    sync();
    printf("writecost: result: after 0 sync_ms %.1f\n", (now() - at) / 1e3);
    close(fd);
}

int main(void)
{
    char type[8] = "ext2";
    const char *p;
    long i;
    int fd;

    (void)mkdir("/dev", 0755);
    (void)mount("devtmpfs", "/dev", "devtmpfs", 0, "");
    (void)mkdir("/proc", 0755);
    (void)mount("proc", "/proc", "proc", 0, "");
    fd = open("/dev/console", O_RDWR);
    if (fd >= 0) {
        dup2(fd, 0);
        dup2(fd, 1);
        dup2(fd, 2);
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    fd = open("/proc/cmdline", O_RDONLY);
    need(fd >= 0 && read(fd, line, sizeof(line) - 1) > 0, "the words");
    close(fd);
    fd = open("/virtio_blk.ko", O_RDONLY);
    if (fd >= 0) {
        need(syscall(SYS_finit_module, fd, "", 0) == 0, "the disk's module");
        close(fd);
    }
    if ((p = strstr(line, "wc.type=")) != NULL)
        snprintf(type, sizeof(type), "%.4s", p + 8);
    (void)mkdir("/mnt", 0755);
    for (i = 0; i < 50 && mount("/dev/vda", "/mnt", type, MS_NOATIME, "") != 0; i++)
        usleep(100000);
    if (i == 50)
        need(mount("/dev/disk0", "/mnt", type, MS_NOATIME, "") == 0, "mount");
    memset(block, 'w', sizeof(block));
    for (i = 0; asked("small") && i < word("wc.rounds=", 3); i++) {
        append(i);
        files(i);
        over(i);
        each(i, 0);
        each(i, 1);
    }
    for (i = 0; asked("pieces") && strcmp(type, "ext4") == 0 && i < word("wc.rounds=", 3); i++)
        leaves(i, word("wc.pieces=", 20000));
    if (asked("copy") && word("wc.copy=", 4096) > 0)
        beside(word("wc.copy=", 4096));
    need(umount("/mnt") == 0, "umount");
    printf("writecost: end\n");
    fflush(stdout);
    sleep(1);
    reboot(RB_POWER_OFF);
    return 0;
}
