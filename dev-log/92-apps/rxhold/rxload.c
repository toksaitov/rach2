/*
 * rxload.c: process 1 of the receive-hold load (run.sh): groups of workers,
 * each a process making connections one after another to SERVER:PORT, each
 * asking for BYTES and reading them to the end of the stream; then the
 * kernel's counters, and the machine powered off.
 *
 * Its arguments are the words of /rxload.args:
 *
 *   SERVER PORT [canary] GROUP...
 *
 * where a GROUP is WORKERS:CONNECTIONS:BYTES. `canary` adds a process bound
 * to each processor that spins on the time-stamp counter and prints, at the
 * end, each gap of 3 ms or more with the monotonic time it began; the load's
 * own workers can preempt it, so a gap alone does not prove a host stop.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_ARGS   64
#define MAX_GROUPS 16

static char buf[65536];

static volatile sig_atomic_t canary_stop;

static uint64_t rdtsc(void)
{
    uint32_t lo, hi;

    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static void canary_end(int sig)
{
    (void)sig;
    canary_stop = 1;
}

/** A clock on processor `cpu`: spin on the time-stamp counter until
 * SIGTERM and print each gap of 3 ms or more, with the monotonic time in
 * microseconds at which it began. */
static void canary(int cpu)
{
    static uint64_t from[4096], len[4096];
    int n = 0, i;
    cpu_set_t set;
    struct timespec a, b;
    uint64_t t0, t1, last, now_tsc, per_us, min_gap;
    double mono0;

    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    sched_setaffinity(0, sizeof(set), &set);
    signal(SIGTERM, canary_end);
    clock_gettime(CLOCK_MONOTONIC, &a);
    t0 = rdtsc();
    usleep(200000);
    clock_gettime(CLOCK_MONOTONIC, &b);
    t1 = rdtsc();
    per_us = (t1 - t0) / (uint64_t)(((b.tv_sec - a.tv_sec) * 1e9 + (b.tv_nsec - a.tv_nsec)) / 1000.0);
    mono0 = a.tv_sec * 1e6 + a.tv_nsec / 1e3;
    min_gap = 3000 * per_us;
    last = rdtsc();
    while (!canary_stop) {
        now_tsc = rdtsc();
        if (now_tsc - last >= min_gap && n < 4096) {
            from[n] = last;
            len[n] = now_tsc - last;
            n++;
        }
        last = now_tsc;
    }
    for (i = 0; i < n; i++) {
        dprintf(1, "canary: cpu=%d from=%llu us=%llu\n", cpu,
                (unsigned long long)(mono0 + (double)(from[i] - t0) / per_us),
                (unsigned long long)(len[i] / per_us));
    }
    dprintf(1, "canary: cpu=%d gaps=%d rate=%llu\n", cpu, n, (unsigned long long)per_us);
}

static double now(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void finish(int status)
{
    if (getpid() == 1) {
        sync();
        reboot(RB_POWER_OFF);
    }
    exit(status);
}

static void cat(const char *path)
{
    int fd = open(path, O_RDONLY);
    ssize_t n;

    if (fd < 0) {
        dprintf(1, "rxload: %s: %s\n", path, strerror(errno));
        return;
    }
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        (void)!write(1, buf, (size_t)n);
    }
    close(fd);
}

/** One worker: `conns` connections of `bytes` each; prints one line. */
static int worker(int group, int id, struct sockaddr_in *sa, int conns, long bytes)
{
    int i, failed = 0, slow = 0;
    double worst = 0, start = now();
    long long total = 0;

    for (i = 0; i < conns; i++) {
        double t0 = now(), t;
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        long got = 0;
        ssize_t n;
        char req[32];

        if (fd < 0 || connect(fd, (struct sockaddr *)sa, sizeof(*sa)) != 0) {
            failed++;
            if (fd >= 0) {
                close(fd);
            }
            continue;
        }
        snprintf(req, sizeof(req), "%ld\n", bytes);
        if (write(fd, req, strlen(req)) < 0) {
            failed++;
            close(fd);
            continue;
        }
        while ((n = read(fd, buf, sizeof(buf))) > 0) {
            got += n;
        }
        close(fd);
        total += got;
        if (got != bytes) {
            failed++;
        }
        t = now() - t0;
        if (t > worst) {
            worst = t;
        }
        if (t > 1.0) {
            slow++;
        }
    }
    dprintf(1, "rxload: worker: group=%d id=%d conns=%d failed=%d slow=%d worst_s=%.3f bytes=%lld s=%.1f\n",
            group, id, conns, failed, slow, worst, total, now() - start);
    return failed != 0;
}

int main(void)
{
    char text[1024], *argv[MAX_ARGS], *p;
    int argc = 0, fd, g, w, failed = 0, workers = 0;
    ssize_t n;
    struct sockaddr_in sa;
    int gw[MAX_GROUPS], gc[MAX_GROUPS];
    long gb[MAX_GROUPS];
    int ngroups = 0, canaries = 0, ncpu = 0, c;
    pid_t cpids[64];
    double start;

    fd = open("/rxload.args", O_RDONLY);
    if (fd < 0 || (n = read(fd, text, sizeof(text) - 1)) <= 0) {
        dprintf(2, "rxload: no /rxload.args\n");
        finish(2);
    }
    close(fd);
    text[n] = 0;
    for (p = strtok(text, " \t\n"); p && argc < MAX_ARGS; p = strtok(NULL, " \t\n")) {
        argv[argc++] = p;
    }
    if (argc < 3) {
        dprintf(2, "rxload: usage: SERVER PORT GROUP...\n");
        finish(2);
    }
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)atoi(argv[1]));
    inet_pton(AF_INET, argv[0], &sa.sin_addr);
    for (g = 2; g < argc && ngroups < MAX_GROUPS; g++) {
        if (strcmp(argv[g], "canary") == 0) {
            canaries = 1;
        } else if (sscanf(argv[g], "%d:%d:%ld", &gw[ngroups], &gc[ngroups], &gb[ngroups]) == 3) {
            ngroups++;
        }
    }
    mkdir("/proc", 0555);
    mount("proc", "/proc", "proc", 0, NULL);
    dprintf(1, "rxload: start: server=%s port=%s groups=%d\n", argv[0], argv[1], ngroups);
    cat("/proc/net/snmp");
    if (canaries) {
        cpu_set_t all;

        sched_getaffinity(0, sizeof(all), &all);
        for (c = 0; c < 64 && ncpu < 64; c++) {
            if (CPU_ISSET(c, &all)) {
                pid_t pid = fork();

                if (pid == 0) {
                    canary(c);
                    _exit(0);
                }
                cpids[ncpu++] = pid;
            }
        }
        sleep(1);
    }
    start = now();
    for (g = 0; g < ngroups; g++) {
        for (w = 0; w < gw[g]; w++) {
            pid_t pid = fork();

            if (pid == 0) {
                _exit(worker(g, w, &sa, gc[g], gb[g]));
            }
            if (pid > 0) {
                workers++;
            }
        }
    }
    while (workers > 0) {
        int status;
        pid_t pid = wait(&status);

        if (pid < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        for (c = 0; c < ncpu && cpids[c] != pid; c++) {
        }
        if (c < ncpu) {
            continue;
        }
        workers--;
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            failed++;
        }
    }
    for (c = 0; c < ncpu; c++) {
        kill(cpids[c], SIGTERM);
    }
    for (c = 0; c < ncpu; c++) {
        waitpid(cpids[c], NULL, 0);
    }
    dprintf(1, "rxload: end: failed_workers=%d s=%.1f\n", failed, now() - start);
    cat("/proc/net/snmp");
    cat("/proc/net/netstat");
    cat("/proc/net/dev");
    dprintf(1, "RXLOAD DONE\n");
    finish(failed != 0);
    return 0;
}
