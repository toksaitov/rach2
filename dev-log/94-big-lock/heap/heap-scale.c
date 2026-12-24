/*
 * heap-scale.c: as process 1 of a guest, the time of calls that are mostly a
 * kmalloc and a kfree and take no lock of all processors besides, for one
 * process and for four at once: an open and a close of a file in the cache, a
 * datagram to oneself, and a datagram that another process reads, whose memory
 * one processor allocates and another frees. names-scale.sh starts it.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CALLS 150000

struct shared {
    int met, failed;
    double took[8];
};
static struct shared *sh;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

static void meet(int n)
{
    __sync_fetch_and_add(&sh->met, 1);
    while (__sync_fetch_and_add(&sh->met, 0) < n) {
    }
}

static void pin(int cpu)
{
    cpu_set_t s;

    CPU_ZERO(&s);
    CPU_SET(cpu, &s);
    sched_setaffinity(0, sizeof(s), &s);
}

/* kind 0: open and close; 1: a datagram of 200 bytes to oneself; 2: the
 * even process sends to the odd one, which counts. */
static void run(int kind, int me, int n, int *sv)
{
    char buf[256], path[32];
    int i, bad = 0;
    double t;

    pin(me);
    memset(buf, 'x', sizeof(buf));
    snprintf(path, sizeof(path), "/mnt/f%d", me);
    meet(n);
    t = now();
    for (i = 0; i < CALLS; i++) {
        if (kind == 0) {
            int fd = open(path, O_RDONLY);

            bad += fd < 0 || close(fd) != 0;
        } else if (kind == 1) {
            bad += send(sv[0], buf, 200, 0) != 200 || recv(sv[1], buf, 256, 0) != 200;
        } else if (me % 2 == 0) {
            bad += send(sv[0], buf, 200, 0) != 200;
        } else {
            bad += recv(sv[1], buf, 256, 0) != 200;
        }
    }
    sh->took[me] = (now() - t) / CALLS;
    __sync_fetch_and_add(&sh->failed, bad);
    _exit(0);
}

static double mean(int kind, int n)
{
    int sv[4][2], i;
    double sum = 0;

    sh->met = 0;
    for (i = 0; i < 4; i++) {
        if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv[i]) != 0) {
            sh->failed++;
        }
    }
    for (i = 0; i < n; i++) {
        if (fork() == 0) {
            run(kind, i, n, sv[kind == 2 ? i / 2 : i]);
        }
    }
    while (wait(NULL) > 0) {
    }
    for (i = 0; i < 4; i++) {
        close(sv[i][0]);
        close(sv[i][1]);
    }
    for (i = 0; i < n; i++) {
        sum += sh->took[i];
    }
    return sum / n;
}

int main(void)
{
    int i;
    char path[32];
    double a, b;

    mkdir("/dev", 0755);
    mount("none", "/dev", "devtmpfs", 0, NULL);
    i = open("/dev/console", O_RDWR);
    dup2(i, 0), dup2(i, 1), dup2(i, 2);
    sh = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0) {
        printf("mount failed\n");
    }
    for (i = 0; i < 4; i++) {
        snprintf(path, sizeof(path), "/mnt/f%d", i);
        close(open(path, O_CREAT | O_WRONLY, 0644));
    }
    printf("ext2, microseconds a call: 1 process, 4 processes\n");
    a = mean(0, 1), b = mean(0, 4);
    printf("  open, close             %6.2f %6.2f\n", a, b);
    a = mean(1, 1), b = mean(1, 4);
    printf("  datagram to oneself     %6.2f %6.2f\n", a, b);
    a = mean(2, 2), b = mean(2, 4);
    printf("  datagram, 1 and 2 pairs %6.2f %6.2f\n", a, b);
    printf("  calls that failed %d 0\n", sh->failed);
    printf("names-scale: done\n");
    fflush(stdout);
    umount("/mnt");
    reboot(RB_POWER_OFF);
    return 0;
}
