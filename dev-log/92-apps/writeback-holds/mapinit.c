/* mapinit.c: dirty a large shared mapping of an ext2 file, let the flusher
 * write it, then dirty it again and sync, tracing the big lock's holds.
 * With `map.written` on the boot line the file is written before it is
 * mapped, so that each fault keeps a copy of its page in the file cache, and
 * every thread's holds are traced through the fsync that writes the first
 * fill back. */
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

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void dump(const char *path, const char *tag, int clear)
{
    static char buf[1 << 16];
    int fd = open(path, O_RDWR);
    ssize_t n, off = 0;

    if (fd < 0) {
        printf("%s: open %s failed\n", tag, path);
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

static void meminfo(void)
{
    static char buf[1 << 14];
    int fd = open("/proc/meminfo", O_RDONLY);
    ssize_t n;
    char *p;

    if (fd < 0) {
        return;
    }
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    buf[n > 0 ? n : 0] = 0;
    p = strstr(buf, "Dirty:");
    if (p) {
        char *e = strchr(p, '\n');
        if (e) {
            *e = 0;
        }
        printf("%s\n", p);
    }
    fd = open("/proc/disk", O_RDONLY);
    if (fd < 0) {
        return;
    }
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    buf[n > 0 ? n : 0] = 0;
    for (p = strtok(buf, "\n"); p; p = strtok(NULL, "\n")) {
        if (!strncmp(p, "cache-", 6)) {
            printf("%s; ", p);
        }
    }
    printf("\n");
}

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

static void putfile(const char *path, const char *s)
{
    int fd = open(path, O_WRONLY);

    if (fd >= 0) {
        write(fd, s, strlen(s));
        close(fd);
    }
}

/* Read bkl/trace and print the holds of the traced thread: count, total,
 * the longest five. */
static void trace_report(const char *tag)
{
    static unsigned char buf[524288 * 40 + 64];
    int fd = open("/sys/kernel/debug/bkl/trace", O_RDONLY);
    ssize_t n, off = 0;
    unsigned int count, lost, i;
    unsigned long long b0, a0, n0, b1, a1, n1, top[5] = {0, 0, 0, 0, 0}, sum = 0, holds = 0;
    double rate;

    if (fd < 0) {
        printf("trace %s: no file\n", tag);
        return;
    }
    while ((n = read(fd, buf + off, sizeof(buf) - off)) > 0) {
        off += n;
    }
    close(fd);
    if (off < 64) {
        printf("trace %s: short read %ld\n", tag, (long)off);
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
    printf("trace %s: records %u lost %u holds %llu held %llu us, longest %llu %llu %llu %llu %llu us\n",
           tag, count, lost, holds, sum, top[0], top[1], top[2], top[3], top[4]);
    fflush(stdout);
}

static void grepcalls(const char *tag)
{
    static char buf[1 << 16];
    int fd = open("/sys/kernel/debug/bkl/calls", O_RDONLY);
    ssize_t n, off = 0;
    char *line, *save;

    if (fd < 0) {
        return;
    }
    while ((n = read(fd, buf + off, sizeof(buf) - 1 - off)) > 0) {
        off += n;
    }
    buf[off] = 0;
    close(fd);
    printf("== calls %s\n", tag);
    for (line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (strstr(line, "kthread") || strstr(line, "syscall 162 ") || strstr(line, "syscall 1 ") ||
            strstr(line, "syscall 74 ") ||
            strstr(line, "take ") || strstr(line, "kind")) {
            printf("%s\n", line);
        }
    }
    fflush(stdout);
}


/* Whether the boot line holds `word`. */
static int boot_word(const char *word)
{
    static char line[4096];
    int fd = open("/proc/cmdline", O_RDONLY);
    ssize_t n;
    char *t, *save;

    if (fd < 0) {
        return 0;
    }
    n = read(fd, line, sizeof(line) - 1);
    close(fd);
    line[n > 0 ? n : 0] = 0;
    for (t = strtok_r(line, " \n", &save); t; t = strtok_r(NULL, " \n", &save)) {
        if (!strcmp(t, word)) {
            return 1;
        }
    }
    return 0;
}

/* Print the Cached line of /proc/meminfo after `tag`. */
static void cached(const char *tag)
{
    static char buf[1 << 14];
    int fd = open("/proc/meminfo", O_RDONLY);
    ssize_t n;
    char *p, *e;

    if (fd < 0) {
        return;
    }
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    buf[n > 0 ? n : 0] = 0;
    p = strstr(buf, "\nCached:");
    if (p && (e = strchr(p + 1, '\n')) != NULL) {
        *e = 0;
        printf("mapinit: %s:%s\n", tag, p + 1 + 7);
    }
}

/* Write `len` bytes of a pattern to `fd` and fsync it; 0 on success. */
static int write_file(int fd, size_t len)
{
    static char chunk[1 << 20];
    size_t done;

    memset(chunk, 0x5a, sizeof(chunk));
    for (done = 0; done < len; done += sizeof(chunk)) {
        if (write(fd, chunk, sizeof(chunk)) != (ssize_t)sizeof(chunk)) {
            return -1;
        }
    }
    return fsync(fd);
}

static void dirty(char *m, size_t len, int v)
{
    size_t o;

    for (o = 0; o < len; o += 4096) {
        m[o] = (char)v;
    }
}

int main(void)
{
    size_t len = (size_t)512 << 20;
    char cmd[32], *m;
    int fd, wb, written;
    double t0;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/sys/kernel/debug", 0755);
    mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
    mkdir("/mnt", 0755);
    if (mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0) {
        perror("mapinit: mount");
        goto out;
    }
    written = boot_word("map.written");
    fd = open("/mnt/m", O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || (written ? write_file(fd, len) : ftruncate(fd, (off_t)len)) != 0) {
        perror("mapinit: file");
        goto out;
    }
    m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
        perror("mapinit: mmap");
        goto out;
    }
    t0 = now();
    dirty(m, len, 1);
    if (written) {
        double t1 = now();

        printf("mapinit: first fill in %.3f s\n", t1 - t0);
        cached("cached after the fill");
        putfile("/sys/kernel/debug/bkl/calls", "0\n");
        putfile("/sys/kernel/debug/bkl/trace", "clear\n");
        putfile("/sys/kernel/debug/bkl/trace", "start\n");
        fsync(fd);
        putfile("/sys/kernel/debug/bkl/trace", "stop\n");
        printf("mapinit: fsync of the first fill in %.3f s\n", now() - t1);
        cached("cached after the fsync");
        trace_report("fsync");
        grepcalls("fsync");
    } else {
        fsync(fd);
    }
    printf("mapinit: first fill and fsync in %.3f s\n", now() - t0);

    wb = writeback_pid();
    putfile("/sys/kernel/debug/bkl/trace", "clear\n");
    snprintf(cmd, sizeof(cmd), "start %d\n", wb);
    putfile("/sys/kernel/debug/bkl/trace", cmd);
    t0 = now();
    dirty(m, len, 2);
    printf("mapinit: dirtied %zu MiB in %.3f s; the flusher %d writes them\n", len >> 20, now() - t0, wb);
    sleep(45);
    meminfo();
    putfile("/sys/kernel/debug/bkl/trace", "stop\n");
    trace_report("flusher");
    putfile("/sys/kernel/debug/bkl/trace", "clear\n");

    putfile("/sys/kernel/debug/bkl/trace", "start\n");
    dirty(m, len, 3);
    t0 = now();
    sync();
    printf("mapinit: sync in %.3f s\n", now() - t0);
    putfile("/sys/kernel/debug/bkl/trace", "stop\n");
    trace_report("sync");
    munmap(m, len);
    close(fd);
out:
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
