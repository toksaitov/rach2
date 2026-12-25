/*
 * newdata.c: as process 1 of a guest, the time of the `write` calls that put
 * new data into files, on Rach2 or on Linux, and what they did meanwhile.
 *
 * run.sh starts it. Each case writes MIB of new data in calls of one size, by
 * one process or by four with a file each, and is run `nd.rounds=` times. The
 * files go after each round, and the disk has all before the next. A line of
 * the result is one round:
 *
 *   newdata: BLOCK PROCESSES ROUND: WRITE ms, SYSTEM ms, WAITS, MIB on the disk
 *   in COUNT writes, SYNC ms
 *
 * WRITE is the slowest process's time from the first call to the last, SYSTEM
 * the processor time of all of them in the kernel, WAITS how often they slept,
 * then what the disk was given before the last call ended, and the time of the
 * `sync` after it. `nd.only=BLOCK,PROCESSES` takes one case alone, `nd.type=` a
 * volume of another type, and `nd.file=KIB` files of that size, one after the
 * other, whose making and close are then timed too. `nd.profile=1` has our
 * kernel sample itself during the calls and prints the samples after the lines.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MOST 4 /* the most processes of a case */
#define SAMPLER "/sys/kernel/debug/profile"

/* What the processes of a round share. */
struct shared {
    int ready, go;
    double from[MOST], to[MOST];
};
static struct shared *shared;
static char block[1 << 20] __attribute__((aligned(4096)));
static long mib = 256, rounds = 3, only_block, only_all, profiled, file_kib;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static void need(int ok, const char *what)
{
    if (!ok) {
        printf("newdata: %s: %s\n", what, strerror(errno));
        reboot(RB_POWER_OFF);
    }
}

/** The writes the disk has ended and their sectors. */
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
    need(p && sscanf(p, " %*s %*s %*s %*s %*s %ld %*s %ld", &out[0], &out[1]) == 2,
         "the disk's line");
}

/** Start the kernel's samples of itself, or print those since the start. */
static void sample(int start)
{
    char line[256];
    FILE *f = fopen(SAMPLER, start ? "w" : "r");

    need(f != NULL, SAMPLER);
    if (start) {
        fputs("kernel", f);
    }
    while (!start && fgets(line, sizeof(line), f)) {
        printf("P %s", line);
    }
    need(fclose(f) == 0, SAMPLER);
}

/** The bytes of each file of a process that writes `share`, and in `*count` how
 * many it has. */
static long file_bytes(long share, long *count)
{
    long bytes = file_kib ? file_kib << 10 : share;

    *count = share / bytes;
    return bytes;
}

/** Make file `n` of process `me`, or remove it. */
static int file_made(int me, long n, int gone)
{
    char path[64];
    int fd;

    snprintf(path, sizeof(path), "/mnt/new%d.%ld", me, n);
    fd = gone ? unlink(path) : open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
    need(fd >= 0, path);
    return fd;
}

/** Process `me` of `all`: its share of the data, in calls of `size` bytes. */
static void work(int me, int all, long size)
{
    long count, n, left, bytes = file_bytes((mib << 20) / all, &count);
    int fd = file_made(me, 0, 0);

    __sync_fetch_and_add(&shared->ready, 1);
    while (!__sync_fetch_and_add(&shared->go, 0)) {
        sched_yield();
    }
    shared->from[me] = now();
    for (n = 0; n < count; n++) {
        fd = n ? file_made(me, n, 0) : fd;
        for (left = bytes; left > 0; left -= size) {
            long len = left < size ? left : size;

            need(write(fd, block, len) == len, "write");
        }
        need(!file_kib || close(fd) == 0, "close");
    }
    shared->to[me] = now();
    _exit(0);
}

static void round_of(long size, int all, int number)
{
    struct rusage before, after;
    long from[2], to[2], count, n;
    double first, last, at;
    int me;

    memset(shared, 0, sizeof(*shared));
    getrusage(RUSAGE_CHILDREN, &before);
    for (me = 0; me < all; me++) {
        pid_t pid = fork();

        need(pid >= 0, "fork");
        if (pid == 0) {
            work(me, all, size);
        }
    }
    while (__sync_fetch_and_add(&shared->ready, 0) < all) {
        usleep(1000);
    }
    disk_counts(from);
    __sync_fetch_and_add(&shared->go, 1);
    while (wait(NULL) > 0) {
    }
    disk_counts(to);
    getrusage(RUSAGE_CHILDREN, &after);
    first = shared->from[0];
    last = shared->to[0];
    for (me = 1; me < all; me++) {
        first = shared->from[me] < first ? shared->from[me] : first;
        last = shared->to[me] > last ? shared->to[me] : last;
    }
    at = now();
    sync();
    printf("newdata: %ld %d %d: %.1f ms, %.1f ms, %ld, %.1f MiB in %ld writes, %.1f ms\n", size,
           all, number, last - first,
           (after.ru_stime.tv_sec - before.ru_stime.tv_sec) * 1e3 +
               (after.ru_stime.tv_usec - before.ru_stime.tv_usec) / 1e3,
           after.ru_nvcsw - before.ru_nvcsw, (to[1] - from[1]) / 2048.0, to[0] - from[0],
           now() - at);
    (void)file_bytes((mib << 20) / all, &count);
    for (n = 0; n < count * all; n++) {
        (void)file_made(n % all, n / all, 1);
    }
    sync();
}

int main(void)
{
    static const long sizes[] = {4096, 65536, 1 << 20};
    char line[1024] = "", type[16] = "ext4", *word;
    int fd, i, all, k, linux_guest;

    mkdir("/dev", 0755);
    mkdir("/mnt", 0755);
    mkdir("/proc", 0755);
    mkdir("/sys", 0755);
    mount("none", "/dev", "devtmpfs", 0, NULL);
    mount("none", "/proc", "proc", 0, NULL);
    mount("none", "/sys", "sysfs", 0, NULL);
    fd = open("/dev/console", O_RDWR);
    dup2(fd, 1);
    dup2(fd, 2);
    setvbuf(stdout, NULL, _IONBF, 0);
    fd = open("/proc/cmdline", O_RDONLY);
    need(fd >= 0 && read(fd, line, sizeof(line) - 1) > 0, "the words");
    for (word = strtok(line, " \n"); word; word = strtok(NULL, " \n")) {
        sscanf(word, "nd.type=%15s", type);
        sscanf(word, "nd.mib=%ld", &mib);
        sscanf(word, "nd.rounds=%ld", &rounds);
        sscanf(word, "nd.profile=%ld", &profiled);
        sscanf(word, "nd.file=%ld", &file_kib);
        sscanf(word, "nd.only=%ld,%ld", &only_block, &only_all);
    }
    fd = open("/m/0.ko", O_RDONLY);
    linux_guest = fd >= 0;
    need(!linux_guest || syscall(SYS_finit_module, fd, "", 0) == 0, "the disk's module");
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    need(shared != MAP_FAILED, "mmap");
    memset(block, 'w', sizeof(block));
    need(mount(linux_guest ? "/dev/vda" : "/dev/disk0", "/mnt", type, MS_NOATIME, "") == 0,
         "mount");
    if (profiled) {
        need(mount("none", "/sys/kernel/debug", "debugfs", 0, NULL) == 0, "debugfs");
        sample(1);
    }
    for (k = 0; k < 3; k++) {
        for (all = 1; all <= MOST; all += MOST - 1) {
            if (only_block && (sizes[k] != only_block || all != only_all)) {
                continue;
            }
            for (i = 1; i <= rounds; i++) {
                round_of(sizes[k], all, i);
            }
        }
    }
    if (profiled) {
        sample(0);
    }
    need(umount("/mnt") == 0, "umount");
    printf("newdata: done\n");
    reboot(RB_POWER_OFF);
    return 0;
}
