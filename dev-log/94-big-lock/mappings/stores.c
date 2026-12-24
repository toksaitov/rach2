/*
 * stores.c: shared and private mappings of a disk's files that come and go in
 * several processes at once, while others sync, read, write and unlink the
 * same files: stores SECONDS,TYPE[,PRESSURE], with the disk /dev/disk0 mounted
 * on /mnt as TYPE.
 *
 * The kernel keeps one record for each mapped file, with the counts of its
 * mappings, writers and write-backs, a table of its pages and the list of the
 * spaces that may store into them. A count that loses a step frees the record
 * under a user or keeps a dead one; a list that loses an entry leaves a page
 * writable after its write-back. Either shows here as a page without the last
 * value stored in it, as the bytes of a removed file in a new one, as blocks
 * that never come back, or as a fault in the kernel.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/statfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE    4096ul
#define WORKERS 5
#define SLICE   4ul /* a worker's pages of the shared file */
#define FILEP   (WORKERS * SLICE)
#define BIGP    (160ul * 256) /* the pages of the pressure's file */

struct all {
    volatile int stop;
    volatile long bad, rounds[WORKERS], news, syncs, reads, streams;
    unsigned last[FILEP]; /* the last value each page's worker stored */
};
static struct all *all;

/** The next random number of `*s`. */
static unsigned rnd(unsigned *s)
{
    *s = *s * 1103515245u + 12345u;
    return *s >> 12;
}

/** Count a wrong value, and print the first few. */
static void wrong(const char *what, unsigned long page, unsigned got, unsigned want)
{
    if (__sync_fetch_and_add(&all->bad, 1) < 12) {
        printf("stores: %s: page %lu has %u, not %u, errno %d\n", what, page, got, want, errno);
    }
}

/** Worker `me`: maps its slice of the shared file, finds there what it stored
 * last, stores the next value by the mapping or by a write, and lets the
 * mapping go by munmap, by the end of a child or by a mapping over it. */
static void worker(int me)
{
    unsigned s = 100u + (unsigned)me, seq = 1, i;
    off_t at = (off_t)(me * SLICE * PAGE);

    while (!all->stop) {
        int fd = open("/mnt/shared", O_RDWR);
        unsigned *m = mmap(NULL, SLICE * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, at);
        unsigned *p = mmap(NULL, SLICE * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, at);
        unsigned how = rnd(&s) % 6;

        if (fd < 0 || m == MAP_FAILED || p == MAP_FAILED) {
            wrong("map", 0, 0, 0);
            _exit(1);
        }
        for (i = 0; i < SLICE; i++) {
            unsigned *want = &all->last[me * SLICE + i], got;

            if (m[i * 1024] != *want) {
                wrong("mapping", me * SLICE + i, m[i * 1024], *want);
            }
            if (rnd(&s) % 2 && p[i * 1024] != *want) {
                wrong("private mapping", me * SLICE + i, p[i * 1024], *want);
            }
            seq++;
            if (rnd(&s) % 4 == 0) {
                if (pwrite(fd, &seq, 4, at + (off_t)(i * PAGE)) != 4) {
                    wrong("pwrite", me * SLICE + i, 0, seq);
                }
            } else {
                m[i * 1024] = seq;
            }
            *want = seq;
            if (rnd(&s) % 3 == 0) {
                if (pread(fd, &got, 4, at + (off_t)(i * PAGE)) != 4 || got != seq) {
                    wrong("pread", me * SLICE + i, got, seq);
                }
            }
        }
        close(fd);
        if (how == 0) {
            msync(m, SLICE * PAGE, MS_SYNC);
        }
        if (how == 1 || how == 2) { /* the last mapping goes with a child's end */
            pid_t pid = fork();

            if (pid == 0) {
                for (i = 0; i < SLICE; i++) {
                    all->last[me * SLICE + i] = ++seq;
                    m[i * 1024] = seq;
                }
                _exit(0);
            }
            if (how == 1) {
                munmap(m, SLICE * PAGE);
            }
            waitpid(pid, NULL, 0);
            seq += SLICE;
            for (i = 0; i < SLICE && how == 2; i++) {
                if (m[i * 1024] != all->last[me * SLICE + i]) {
                    wrong("after a child", me * SLICE + i, m[i * 1024], all->last[me * SLICE + i]);
                }
            }
        }
        if (how != 1) {
            munmap(m, SLICE * PAGE);
        }
        munmap(p, SLICE * PAGE);
        all->rounds[me]++;
        if (how == 5) {
            usleep(rnd(&s) % 3000);
        }
    }
    _exit(0);
}

/** Files made, mapped, stored to, removed and unmapped, whose inode numbers
 * the next ones take: each has its own bytes and no older file's. */
static void maker(int me)
{
    char name[32];
    unsigned n = 1000000u * (unsigned)(me + 1), s = 9u + (unsigned)me;

    while (!all->stop) {
        int fd, i, shared = rnd(&s) % 3;
        unsigned *m, buf[1024];

        snprintf(name, sizeof(name), "/mnt/new%d", me);
        fd = open(name, O_RDWR | O_CREAT | O_TRUNC, 0600);
        n++;
        for (i = 0; i < 1024; i++) {
            buf[i] = n;
        }
        if (fd < 0 || write(fd, buf, PAGE) != (ssize_t)PAGE ||
            write(fd, buf, PAGE) != (ssize_t)PAGE) {
            wrong("new file", 0, 0, n);
            _exit(1);
        }
        m = mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE, shared ? MAP_SHARED : MAP_PRIVATE, fd, 0);
        if (m == MAP_FAILED) {
            wrong("map of a new file", 0, 0, n);
            _exit(1);
        }
        if (m[0] != n || m[1024 + 7] != n) {
            wrong("new file's mapping", m[0] != n ? 0 : 1, m[0] != n ? m[0] : m[1024 + 7], n);
        }
        m[1] = n + 1;
        if (rnd(&s) % 2) {
            unlink(name);
        }
        close(fd);
        munmap(m, 2 * PAGE);
        if (rnd(&s) % 2) {
            unlink(name);
        }
        all->news++;
    }
    snprintf(name, sizeof(name), "/mnt/new%d", me);
    unlink(name);
    _exit(0);
}

/** Holds every record for a moment, again and again: fsync and sync(2). */
static void syncer(void)
{
    int fd = open("/mnt/shared", O_RDWR);
    unsigned s = 3;

    while (!all->stop) {
        if (rnd(&s) % 4 == 0) {
            sync();
        } else if (fsync(fd) != 0) {
            wrong("fsync", 0, 0, 0);
        }
        all->syncs++;
    }
    _exit(0);
}

/** Reads the whole file, which finds a page in memory or on the disk. */
static void reader(void)
{
    static char buf[FILEP * PAGE];
    int fd = open("/mnt/shared", O_RDONLY);

    while (!all->stop) {
        if (pread(fd, buf, sizeof(buf), 0) != (ssize_t)sizeof(buf)) {
            wrong("read", 0, 0, 0);
        }
        all->reads++;
    }
    _exit(0);
}

/** Touches a file larger than memory, so that reclaim takes the pages of
 * mapped files. */
static void streamer(void)
{
    int fd = open("/mnt/big", O_RDWR | O_CREAT, 0600);
    unsigned long i;
    volatile char *m;

    ftruncate(fd, (off_t)(BIGP * PAGE));
    while (!all->stop) {
        m = mmap(NULL, BIGP * PAGE, PROT_READ, MAP_SHARED, fd, 0);
        for (i = 0; i < BIGP && !all->stop; i++) {
            if (m[i * PAGE] != 0) {
                wrong("a hole", i, (unsigned)m[i * PAGE], 0);
            }
            all->streams++;
        }
        munmap((void *)m, BIGP * PAGE);
    }
    unlink("/mnt/big");
    _exit(0);
}

/** The rows of bkl/calls of the calls that change a mapping and of a fault,
 * by the numbers of the kernel's architecture. */
static void holds(void)
{
    static const char *want[] = {sizeof(long) == 8 ? "syscall 9 " : "syscall 192 ",
                                 sizeof(long) == 8 ? "syscall 11 " : "syscall 91 ",
                                 sizeof(long) == 8 ? "syscall 10 " : "syscall 125 ",
                                 sizeof(long) == 8 ? "syscall 25 " : "syscall 163 ",
                                 sizeof(long) == 8 ? "syscall 28 " : "syscall 219 ",
                                 "vector 14 ",
                                 "isr 14 ",
                                 "wall"};
    char line[256];
    FILE *f = fopen("/sys/kernel/debug/bkl/calls", "r");
    unsigned i;

    while (f && fgets(line, sizeof(line), f)) {
        for (i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
            if (strstr(line, want[i])) {
                printf("holds: %s", line);
                break;
            }
        }
    }
}

/** What the lock-order checker says, on its kernel. */
static void checker(void)
{
    static const char *files[] = {"/proc/lockdep_stats", "/proc/lockdep"};
    char line[256];
    int i;

    for (i = 0; i < 2; i++) {
        FILE *f = fopen(files[i], "r");

        while (f && fgets(line, sizeof(line), f)) {
            if (i == 0 || strstr(line, "dshare") || strstr(line, "spaces") ||
                strstr(line, "aged") || strstr(line, "maps")) {
                printf("stores: checker: %s", line);
            }
        }
        if (f) {
            fclose(f);
        }
    }
}

/** Run the workers and their rivals, then judge the pages, the blocks and the
 * inodes. */
int main(int argc, char **argv)
{
    char text[64] = "", *type, *press;
    static char zero[FILEP * PAGE];
    struct statfs before, after;
    long done = 0;
    pid_t pid[WORKERS + 8];
    int n = 0, i, seconds, fd, st;

    strncpy(text, argc > 1 ? argv[1] : "3,ext2", sizeof(text) - 1);
    seconds = atoi(strtok(text, ","));
    type = strtok(NULL, ",");
    press = strtok(NULL, ",");
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (mount("/dev/disk0", "/mnt", type ? type : "ext2", 0, NULL) != 0) {
        perror("stores: mount");
        return 1;
    }
    all = mmap(NULL, sizeof(*all), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    fd = open("/mnt/shared", O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (write(fd, zero, sizeof(zero)) != (ssize_t)sizeof(zero)) {
        perror("stores: file");
        return 1;
    }
    close(fd);
    sync();
    statfs("/mnt", &before);
    for (i = 0; i < WORKERS + 5 + (press != NULL); i++) {
        pid[n++] = fork();
        if (pid[n - 1] == 0) {
            if (i < WORKERS) {
                worker(i);
            }
            i -= WORKERS;
            i < 2    ? maker(i)
            : i == 2 ? syncer()
            : i == 3 ? reader()
            : i == 4 ? syncer()
                     : streamer();
        }
    }
    sleep((unsigned)seconds);
    all->stop = 1;
    for (i = 0; i < n; i++) {
        waitpid(pid[i], &st, 0);
        if (st != 0) {
            printf("stores: process %d ended with 0x%x\n", i, st);
            all->bad++;
        }
    }
    fd = open("/mnt/shared", O_RDONLY);
    for (i = 0; i < (int)FILEP; i++) {
        unsigned got = 0;

        pread(fd, &got, 4, (off_t)(i * PAGE));
        if (got != all->last[i]) {
            wrong("the file at the end", (unsigned long)i, got, all->last[i]);
        }
    }
    close(fd);
    sync();
    statfs("/mnt", &after);
    if (after.f_bfree != before.f_bfree || after.f_ffree != before.f_ffree) {
        printf("stores: blocks free %lu, were %lu; inodes %lu, were %lu\n",
               (unsigned long)after.f_bfree, (unsigned long)before.f_bfree,
               (unsigned long)after.f_ffree, (unsigned long)before.f_ffree);
        all->bad++;
    }
    if (umount("/mnt") != 0) {
        perror("stores: umount");
        all->bad++;
    } else if (mount("/dev/disk0", "/mnt", type ? type : "ext2", 0, NULL) == 0) {
        fd = open("/mnt/shared", O_RDONLY); /* what reached the disk */
        for (i = 0; i < (int)FILEP; i++) {
            unsigned got = 0;

            pread(fd, &got, 4, (off_t)(i * PAGE));
            if (got != all->last[i]) {
                wrong("the disk", (unsigned long)i, got, all->last[i]);
            }
        }
        close(fd);
        umount("/mnt");
    }
    for (i = 0; i < WORKERS; i++) {
        done += all->rounds[i];
    }
    holds();
    checker();
    printf("stores: rounds %ld, new files %ld, syncs %ld, reads %ld, streamed %ld, bad %ld: %s\n",
           done, all->news, all->syncs, all->reads, all->streams, all->bad,
           all->bad ? "FAIL" : "OK");
    return all->bad != 0;
}
