/* wsinit.c: force the write-back walk of #6666. Many processes map a file
 * of an ext2 disk shared and read-only in many regions, as case 2's fill
 * maps its files, while this one dirties a large shared mapping of another
 * file; the flusher's holds of the big lock are traced while it writes the
 * mapping back, every thread's through an fsync and a sync(2), and the file
 * is read back after a remount.
 *
 * The boot line sets the load: ws.spaces=N processes (200), ws.regions=N
 * mappings in each (256), ws.mib=N MiB of the dirtied file (128) and
 * ws.rounds=N of the flusher's passes (4). The flusher passes over the
 * mapped files every 5 s, the expiry this sets, instead of 30, and writes
 * the buffers older than that after each pass; the mapping is dirtied again
 * 6 s after each round began, so that each pass after the first writes into
 * buffers the last one left dirty, which takes no reserve, and no word of it
 * sleeps. Nothing is printed while a trace of every thread runs, since a
 * console write holds the lock. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE   4096u
#define GPAGES 256u

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/* Print the file `path` after a line naming `tag`, and empty it when
 * `clear` is set. */
static void dump(const char *path, const char *tag, int clear)
{
    static char buf[1 << 16];
    int fd = open(path, O_RDWR);
    ssize_t n, off = 0;

    if (fd < 0) {
        printf("wsinit: open %s failed\n", path);
        return;
    }
    while ((n = read(fd, buf + off, sizeof(buf) - 1 - off)) > 0) {
        off += n;
    }
    buf[off] = 0;
    printf("== %s %.3f\n%s", tag, now(), buf);
    if (clear) {
        lseek(fd, 0, SEEK_SET);
        write(fd, "0\n", 2);
    }
    close(fd);
    fflush(stdout);
}

static void putfile(const char *path, const char *s)
{
    int fd = open(path, O_WRONLY);

    if (fd >= 0) {
        write(fd, s, strlen(s));
        close(fd);
    }
}

/* Write the command `cmd` to bkl/trace, saying so when it fails. Its
 * buffer, 20 MiB in one piece, is taken at the first start, made before the
 * load, and kept by stop and start until the end. */
static void trace(const char *cmd)
{
    int fd = open("/sys/kernel/debug/bkl/trace", O_WRONLY);

    if (fd < 0 || write(fd, cmd, strlen(cmd)) != (ssize_t)strlen(cmd)) {
        printf("wsinit: trace: %s failed\n", cmd);
    }
    if (fd >= 0) {
        close(fd);
    }
}

/* The writeback thread's ID, or 0. */
static int writeback_pid(void)
{
    char path[64], comm[32];
    int pid, fd;
    ssize_t n;

    for (pid = 1; pid < 64; pid++) {
        snprintf(path, sizeof(path), "/proc/%d/comm", pid);
        fd = open(path, O_RDONLY);
        if (fd < 0) {
            continue;
        }
        n = read(fd, comm, sizeof(comm) - 1);
        close(fd);
        comm[n > 0 ? n : 0] = 0;
        if (!strncmp(comm, "writeback", 9)) {
            return pid;
        }
    }
    return 0;
}

/* Read bkl/trace and print its holds: each of 2 ms or more, then the count,
 * their sum and the longest five. */
static void trace_report(const char *tag)
{
    static unsigned char buf[524288 * 40 + 64];
    int fd = open("/sys/kernel/debug/bkl/trace", O_RDONLY);
    ssize_t n, off = 0;
    unsigned int count, lost, i;
    unsigned long long b0, a0, n0, b1, a1, n1, top[5] = {0, 0, 0, 0, 0}, sum = 0, holds = 0;
    double rate;

    if (fd < 0) {
        printf("wsinit: trace %s: no file\n", tag);
        return;
    }
    while ((n = read(fd, buf + off, sizeof(buf) - off)) > 0) {
        off += n;
    }
    close(fd);
    if (off < 64) {
        printf("wsinit: trace %s: short read %ld\n", tag, (long)off);
        return;
    }
    memcpy(&count, buf + 4, 4);
    memcpy(&lost, buf + 8, 4);
    memcpy(&b0, buf + 16, 8);
    memcpy(&a0, buf + 24, 8);
    memcpy(&n0, buf + 32, 8);
    memcpy(&b1, buf + 40, 8);
    memcpy(&a1, buf + 48, 8);
    memcpy(&n1, buf + 56, 8);
    rate = (double)(n1 - n0) / (((double)b1 + a1) / 2 - ((double)b0 + a0) / 2);
    for (i = 0; i < count && 64 + 40ull * (i + 1) <= (unsigned long long)off; i++) {
        const unsigned char *r = buf + 64 + 40ull * i;
        unsigned long long at, since, us;
        int k;

        if (r[39] != 4) {
            continue;
        }
        memcpy(&at, r, 8);
        memcpy(&since, r + 8, 8);
        us = (unsigned long long)((at - since) * rate / 1000);
        if (us >= 2000) {
            unsigned int tid;
            int nr;
            unsigned short vec;

            memcpy(&tid, r + 24, 4);
            memcpy(&nr, r + 28, 4);
            memcpy(&vec, r + 36, 2);
            printf("hold %llu us tid %u nr %d vector %u cpu %u\n", us, tid, nr, vec, r[38]);
        }
        holds++;
        sum += us;
        for (k = 0; k < 5; k++) {
            if (us > top[k]) {
                memmove(top + k + 1, top + k, (4 - k) * sizeof(top[0]));
                top[k] = us;
                break;
            }
        }
    }
    printf("wsinit: trace %s: records %u lost %u holds %llu held %llu us, longest %llu %llu %llu %llu "
           "%llu us\n",
           tag, count, lost, holds, sum, top[0], top[1], top[2], top[3], top[4]);
    fflush(stdout);
}

/* The number that `ws.KEY=N` gives on the boot line, or `def`. */
static unsigned long boot_number(const char *key, unsigned long def)
{
    static char line[4096];
    char want[64], *t, *save;
    int fd = open("/proc/cmdline", O_RDONLY);
    ssize_t n;

    if (fd < 0) {
        return def;
    }
    n = read(fd, line, sizeof(line) - 1);
    close(fd);
    line[n > 0 ? n : 0] = 0;
    snprintf(want, sizeof(want), "ws.%s=", key);
    for (t = strtok_r(line, " \n", &save); t; t = strtok_r(NULL, " \n", &save)) {
        if (!strncmp(t, want, strlen(want))) {
            return strtoul(t + strlen(want), NULL, 10);
        }
    }
    return def;
}

/* Write `len` bytes of 0x5a to `fd` and fsync it; 0 on success. */
static int write_file(int fd, size_t len)
{
    static char chunk[1 << 20];
    size_t done, part;

    memset(chunk, 0x5a, sizeof(chunk));
    for (done = 0; done < len; done += part) {
        part = len - done < sizeof(chunk) ? len - done : sizeof(chunk);
        if (write(fd, chunk, part) != (ssize_t)part) {
            return -1;
        }
    }
    return fsync(fd);
}

/* Store `v` in the first byte of each page of the mapping `m`. */
static void dirty(char *m, size_t len, int v)
{
    size_t o;

    for (o = 0; o < len; o += PAGE) {
        m[o] = (char)v;
    }
}

/* A mapping process: map `regions` pages of the file `gfd` shared and
 * read-only, each its own region between pages of an anonymous area that
 * no access may touch, read each once, say so on `ready` and wait for the
 * end of `go`. */
static void space(int gfd, unsigned long regions, int ready, int go)
{
    char *base = mmap(NULL, 2 * regions * PAGE + PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    volatile char sum = 0, c;
    unsigned long i;

    if (base == MAP_FAILED) {
        _exit(2);
    }
    for (i = 0; i < regions; i++) {
        char *p = mmap(base + (2 * i + 1) * PAGE, PAGE, PROT_READ, MAP_SHARED | MAP_FIXED, gfd,
                       (off_t)(i % GPAGES) * PAGE);

        if (p == MAP_FAILED) {
            _exit(3);
        }
        sum += *(volatile char *)p;
    }
    c = 1;
    write(ready, (const char *)&c, 1);
    while (read(go, (char *)&c, 1) > 0) {
    }
    _exit(sum == 0 ? 0 : 0);
}

/* Read the file `path` of `len` bytes and count the pages whose first byte
 * is not `v` or whose others are not 0x5a. -1 when it cannot be read. */
static long check(const char *path, size_t len, int v)
{
    static unsigned char page[PAGE];
    size_t o, k;
    long bad = 0;
    int fd = open(path, O_RDONLY);

    if (fd < 0) {
        return -1;
    }
    for (o = 0; o < len; o += PAGE) {
        if (pread(fd, page, PAGE, (off_t)o) != (ssize_t)PAGE) {
            close(fd);
            return -1;
        }
        for (k = 1; k < PAGE && page[k] == 0x5a; k++) {
        }
        if (page[0] != (unsigned char)v || k < PAGE) {
            bad++;
        }
    }
    close(fd);
    return bad;
}

int main(void)
{
    unsigned long spaces = boot_number("spaces", 200), regions = boot_number("regions", 256);
    unsigned long rounds = boot_number("rounds", 4), k;
    size_t len = (size_t)boot_number("mib", 128) << 20;
    int ready[2], go[2], fd, gfd, wb, status;
    unsigned long i, up;
    char cmd[32], c, *m;
    pid_t *kids;
    long bad;
    double t0;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/sys/kernel/debug", 0755);
    mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
    trace("start");
    trace("stop");
    putfile("/proc/sys/vm/dirty_expire_centisecs", "500\n");
    mkdir("/mnt", 0755);
    if (mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0) {
        perror("wsinit: mount");
        goto out;
    }
    gfd = open("/mnt/g", O_RDWR | O_CREAT | O_TRUNC, 0644);
    fd = open("/mnt/f", O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (gfd < 0 || fd < 0 || write_file(gfd, (size_t)GPAGES * PAGE) != 0 || write_file(fd, len) != 0) {
        perror("wsinit: files");
        goto out;
    }

    t0 = now();
    kids = calloc(spaces, sizeof(*kids));
    if (!kids || pipe(ready) != 0 || pipe(go) != 0) {
        perror("wsinit: pipes");
        goto out;
    }
    for (i = 0; i < spaces; i++) {
        kids[i] = fork();
        if (kids[i] == 0) {
            close(ready[0]);
            close(go[1]);
            space(gfd, regions, ready[1], go[0]);
        }
        if (kids[i] < 0) {
            perror("wsinit: fork");
            break;
        }
    }
    spaces = i;
    close(ready[1]);
    close(go[0]);
    for (up = 0; up < spaces && read(ready[0], &c, 1) == 1; up++) {
    }
    printf("wsinit: %lu of %lu spaces map %lu regions each of a file of %u pages, in %.3f s\n", up,
           spaces, regions, GPAGES, now() - t0);

    m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
        perror("wsinit: mmap");
        goto out;
    }
    t0 = now();
    dirty(m, len, 1);
    printf("wsinit: dirtied %zu MiB in %.3f s\n", len >> 20, now() - t0);
    dump("/sys/kernel/debug/bkl/long", "long before fsync", 1);
    trace("start");
    t0 = now();
    fsync(fd);
    t0 = now() - t0;
    trace("stop");
    printf("wsinit: fsync in %.3f s\n", t0);
    trace_report("fsync");
    dump("/sys/kernel/debug/bkl/long", "long fsync", 1);

    wb = writeback_pid();
    snprintf(cmd, sizeof(cmd), "start %d", wb);
    trace(cmd);
    t0 = now();
    for (k = 0; k < rounds; k++) {
        dirty(m, len, 2);
        sleep(6);
    }
    trace("stop");
    printf("wsinit: dirtied %zu MiB %lu times in %.3f s; the flusher %d wrote them\n", len >> 20,
           rounds, now() - t0, wb);
    trace_report("flusher");
    dump("/sys/kernel/debug/bkl/long", "long flusher", 1);

    trace("start");
    dirty(m, len, 3);
    t0 = now();
    sync();
    t0 = now() - t0;
    trace("stop");
    printf("wsinit: sync in %.3f s\n", t0);
    trace_report("sync");
    trace("clear");
    dump("/sys/kernel/debug/bkl/long", "long sync", 1);

    munmap(m, len);
    close(fd);
    close(gfd);
    close(go[1]);
    for (i = 0; i < spaces; i++) {
        waitpid(kids[i], &status, 0);
    }
    if (umount("/mnt") != 0 || mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0) {
        perror("wsinit: remount");
        goto out;
    }
    bad = check("/mnt/f", len, 3);
    printf("wsinit: check: %zu pages read after the remount, %ld bad\n", len / PAGE, bad);
    umount("/mnt");
    printf("wsinit: done\n");
out:
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
