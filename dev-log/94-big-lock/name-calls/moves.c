/* moves: the names of open descriptors while their files move between
 * directories, by rename and by exchange: the name a descriptor gives must be
 * one the file has had since, and after the moves the one it has. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define FILES 16
#define DIRS  4

static volatile int stop;
static long opened[4], wrong[4], gone[4], moved, swapped, failed;
static const char *top;

static unsigned next(unsigned *k)
{
    *k ^= *k << 13;
    *k ^= *k >> 17;
    *k ^= *k << 5;
    return *k;
}

static void cpu(int c)
{
    cpu_set_t s;

    CPU_ZERO(&s);
    CPU_SET(c, &s);
    sched_setaffinity(0, sizeof(s), &s);
}

/* 0 when the descriptor's name is one that a file `f` can have. */
static int named(int fd, int f, char *is)
{
    char l[64], want[64];
    ssize_t n;
    int d;

    sprintf(l, "/proc/self/fd/%d", fd);
    n = readlink(l, is, 63);
    is[n < 0 ? 0 : n] = 0;
    for (d = 0; d < DIRS; d++) {
        sprintf(want, "%s/d%d/f%d", top, d, f);
        if (!strcmp(want, is)) {
            return 0;
        }
    }
    return 1;
}

static void *opener(void *arg)
{
    unsigned k = 77u + (unsigned)(long)arg;
    int me = (int)(long)arg, fd, d, f, held = -1, of = 0;
    char n[64], is[64];

    cpu(me);
    while (!stop) {
        next(&k);
        d = (k >> 8) % DIRS;
        f = (k >> 12) % FILES;
        sprintf(n, "%s/d%d/f%d", top, d, f);
        fd = open(n, O_RDONLY);
        if (fd < 0) {
            gone[me]++;
            continue;
        }
        opened[me]++;
        if (named(fd, f, is) && wrong[me]++ < 3) {
            printf("moves: %s is named %s\n", n, is);
        }
        if (held >= 0) {
            wrong[me] += named(held, of, is);
            close(held);
        }
        held = fd;
        of = f;
    }
    if (held >= 0) {
        close(held);
    }
    return NULL;
}

static void run(const char *t)
{
    int at[FILES], fd[FILES], i, d, f, bad = 0, swaps = 1;
    unsigned k = 5;
    char a[64], b[64], is[64], c[2] = {0};
    pthread_t th[4];
    struct timespec s, e;

    top = t;
    for (d = 0; d < DIRS; d++) {
        sprintf(a, "%s/d%d", top, d);
        mkdir(a, 0755);
    }
    for (i = 0; i < FILES; i++) {
        at[i] = i % DIRS;
        sprintf(a, "%s/d%d/f%d", top, at[i], i);
        fd[i] = open(a, O_RDWR | O_CREAT, 0644);
        c[0] = (char)('a' + i);
        failed += write(fd[i], c, 1) != 1;
    }
    stop = 0;
    moved = swapped = failed = 0;
    memset(opened, 0, sizeof(opened));
    memset(wrong, 0, sizeof(wrong));
    memset(gone, 0, sizeof(gone));
    for (i = 1; i < 4; i++) {
        pthread_create(&th[i], NULL, opener, (void *)(long)i);
    }
    cpu(0);
    clock_gettime(CLOCK_MONOTONIC, &s);
    do {
        for (i = 0; i < 64; i++) {
            next(&k);
            f = (k >> 8) % FILES;
            d = (k >> 14) % DIRS;
            sprintf(a, "%s/d%d/f%d", top, at[f], f);
            sprintf(b, "%s/d%d/f%d", top, d, f);
            if (k & 0x40000) {
                failed += rename(a, b) != 0;
                moved++;
                at[f] = d;
            } else {
                /* The directories' own exchange moves no record; two files' does. */
                failed += syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, a, 2) != 0;
                swapped++;
            }
        }
        clock_gettime(CLOCK_MONOTONIC, &e);
    } while (e.tv_sec - s.tv_sec < 2);
    stop = 1;
    for (i = 1; i < 4; i++) {
        pthread_join(th[i], NULL);
    }
    for (i = 0; i < FILES; i++) {
        sprintf(a, "%s/d%d/f%d", top, at[i], i);
        named(fd[i], i, is);
        if (strcmp(a, is)) {
            printf("moves: %s is named %s at the end\n", a, is);
            bad++;
        }
        c[0] = 0;
        bad += pread(fd[i], c, 1, 0) != 1 || c[0] != 'a' + i;
    }
    /* Two files that change places, by turns, across directories. */
    sprintf(a, "%s/d%d/f0", top, at[0]);
    sprintf(b, "%s/d%d/f1", top, at[1]);
    if (syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, b, 2) != 0) {
        printf("moves: %s: an exchange %s\n", top, strerror(errno));
        swaps = 0;
    } else {
        failed += syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, b, 2) != 0;
    }
    for (i = 0; swaps && i < 1000; i++) {
        sprintf(a, "%s/d%d/f0", top, at[0]);
        sprintf(b, "%s/d%d/f1", top, at[1]);
        failed += syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, b, 2) != 0;
        named(fd[0], 0, is);
        bad += strcmp(is, i & 1 ? a : b) != 0;
        named(fd[1], 0, is);
        bad += strcmp(is, i & 1 ? b : a) != 0;
    }
    for (i = 0; i < FILES; i++) {
        sprintf(a, "%s/d%d/f%d", top, at[i], i);
        if (i & 1) {
            failed += unlink(a) != 0;
            named(fd[i], i, is);
            strcat(a, " (deleted)");
            bad += strcmp(a, is) != 0;
        }
        close(fd[i]);
    }
    printf("moves: %s: failed %ld, wrong names beside moves %ld, wrong at the end %d\n", top, failed,
           wrong[1] + wrong[2] + wrong[3], bad);
    printf("moves: turns: %ld moved, %ld onto itself, %ld opened, %ld not there\n", moved, swapped,
           opened[1] + opened[2] + opened[3], gone[1] + gone[2] + gone[3]);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/t", 0755);
    mkdir("/e", 0755);
    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mkdir("/dev", 0755);
    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    printf("moves: tmpfs %d\n", mount("tmpfs", "/t", "tmpfs", 0, NULL));
    run("/t");
    if (mount("/dev/disk0", "/e", "ext2", 0, NULL) == 0 || mount("/dev/disk1", "/e", "ext2", 0, NULL) == 0) {
        run("/e");
    } else {
        printf("moves: no disk\n");
    }
    printf("moves: done\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
