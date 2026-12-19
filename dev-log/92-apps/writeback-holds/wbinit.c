/* wbinit.c: write a large file on an ext2 virtio disk, sync it, and print
 * the big lock's long holds as they come, then power off. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
            strstr(line, "take ") || strstr(line, "kind")) {
            printf("%s\n", line);
        }
    }
    fflush(stdout);
}

int main(void)
{
    long mib = 1024;
    char *blk;
    int fd, i;
    pid_t mon;
    double t0;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/sys/kernel/debug", 0755);
    mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
    mkdir("/mnt", 0755);
    if (mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0) {
        perror("wbinit: mount");
        goto out;
    }
    fd = open("/sys/kernel/debug/bkl/long", O_WRONLY);
    write(fd, "0\n", 2);
    close(fd);
    fd = open("/sys/kernel/debug/bkl/calls", O_WRONLY);
    write(fd, "0\n", 2);
    close(fd);
    {
        char cmd[32];
        int wb = writeback_pid();

        char cl[1024];
        int cfd = open("/proc/cmdline", O_RDONLY);
        ssize_t cn = cfd >= 0 ? read(cfd, cl, sizeof(cl) - 1) : 0;

        if (cfd >= 0) {
            close(cfd);
        }
        cl[cn > 0 ? cn : 0] = 0;
        if (strstr(cl, "wb.all")) {
            wb = 0;
        }
        snprintf(cmd, sizeof(cmd), wb ? "start %d\n" : "start\n", wb);
        putfile("/sys/kernel/debug/bkl/trace", cmd);
        printf("wbinit: tracing writeback pid %d\n", wb);
    }
    mon = fork();
    if (mon == 0) {
        for (;;) {
            sleep(1);
            dump("/sys/kernel/debug/bkl/long", "long", 1);
            meminfo();
        }
    }
    {
        char cl[1024], *p;
        int cfd = open("/proc/cmdline", O_RDONLY);
        ssize_t cn = cfd >= 0 ? read(cfd, cl, sizeof(cl) - 1) : 0;

        if (cfd >= 0) {
            close(cfd);
        }
        cl[cn > 0 ? cn : 0] = 0;
        p = strstr(cl, "wb.ratio=");
        if (p) {
            char v[16];
            int j;

            for (j = 0; j < 15 && p[9 + j] >= '0' && p[9 + j] <= '9'; j++) {
                v[j] = p[9 + j];
            }
            v[j++] = '\n';
            v[j] = 0;
            putfile("/proc/sys/vm/dirty_ratio", v);
            printf("wbinit: dirty_ratio %s", v);
        }
    }
    blk = malloc(1 << 20);
    memset(blk, 0x5a, 1 << 20);
    t0 = now();
    fd = open("/mnt/w", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    for (i = 0; i < mib; i++) {
        if (write(fd, blk, 1 << 20) != 1 << 20) {
            perror("wbinit: write");
            break;
        }
    }
    close(fd);
    printf("wbinit: wrote %ld MiB in %.3f s\n", mib, now() - t0);
    t0 = now();
    sync();
    printf("wbinit: synced in %.3f s\n", now() - t0);
    sleep(2);
    kill(mon, SIGKILL);
    waitpid(mon, NULL, 0);
    putfile("/sys/kernel/debug/bkl/trace", "stop\n");
    trace_report("writeback");
    dump("/sys/kernel/debug/bkl/long", "long-end", 1);
    grepcalls("end");
out:
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
