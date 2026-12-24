/*
 * files: files of known contents on an ext2 disk while memory is short. Four
 * processes write their files anew by write and through shared mappings, and
 * read them and eight files that all four share by read and through mappings,
 * and every word is looked at. Beside that each forks children that take,
 * check and give back pages, and gives back a window of its own whose pages a
 * second thread goes on writing with MARK: a frame used again while a
 * translation of it is left somewhere then shows MARK in a file or a child.
 * At the end every file is read again, once more after an unmount and a mount,
 * and the disk is left unmounted for e2fsck. The argument is the seconds.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE   4096
#define WORDS  (PAGE / 4)
#define PROCS  4
#define FILES  8    /* of each process, and as many that all read */
#define PAGES  1024 /* of a file */
#define WINDOW 32
#define MARK   0xDEADBEEFu

struct shared {
    volatile int stop;
    unsigned int version[PROCS + 1][FILES];
    unsigned long wrong[PROCS + 1], marks[PROCS + 1], turns[PROCS + 1], kids[PROCS + 1];
};
static struct shared *all;
static uint32_t *window;

static uint32_t word(int who, int file, int page, unsigned int version, int i)
{
    uint32_t x = (uint32_t)who * 0x9E3779B1u ^ (uint32_t)file * 0x85EBCA77u ^
                 (uint32_t)page * 0xC2B2AE3Du ^ version * 0x27D4EB2Fu;

    return (x ^ x >> 15) + (uint32_t)i * 0x165667B1u;
}

static void fill(uint32_t *p, int who, int file, int page, unsigned int version)
{
    int i;

    for (i = 0; i < WORDS; i++) {
        p[i] = word(who, file, page, version, i);
    }
}

/** Look at a page of a file, and say of the first few wrong ones what is in
 * them. */
static void look(int me, const uint32_t *p, int who, int file, int page, const char *how)
{
    unsigned int version = all->version[who][file];
    int i, bad = 0, mark = 0, first = -1;

    for (i = 0; i < WORDS; i++) {
        if (p[i] != word(who, file, page, version, i)) {
            first = first < 0 ? i : first;
            bad++;
            mark += p[i] == MARK;
        }
    }
    if (bad) {
        if (all->wrong[me]++ < 4) {
            printf("files: %s: process %d, file %d.%d, page %d: %d words wrong from %d, %d of "
                   "them the mark; the first is %08x\n",
                   how, me, who, file, page, bad, first, mark, p[first]);
        }
        all->marks[me] += mark != 0;
    }
}

static int open_file(int who, int file, int flags)
{
    char path[64];
    int fd;

    snprintf(path, sizeof(path), "/mnt/f%d.%d", who, file);
    fd = open(path, flags, 0644);
    if (fd < 0) {
        printf("files: %s: %s\n", path, strerror(errno));
        _exit(1);
    }
    return fd;
}

static void write_file(int who, int file)
{
    static uint32_t buf[16 * WORDS];
    int fd = open_file(who, file, O_RDWR | O_CREAT), p, k;

    all->version[who][file]++;
    for (p = 0; p < PAGES; p += 16) {
        for (k = 0; k < 16; k++) {
            fill(buf + k * WORDS, who, file, p + k, all->version[who][file]);
        }
        if (pwrite(fd, buf, sizeof(buf), (off_t)p * PAGE) != (ssize_t)sizeof(buf)) {
            printf("files: write: %s\n", strerror(errno));
            _exit(1);
        }
    }
    close(fd);
}

static void store_file(int who, int file)
{
    int fd = open_file(who, file, O_RDWR), p;
    uint32_t *m =
        mmap(NULL, (size_t)PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

    if (m == MAP_FAILED) {
        printf("files: mmap: %s\n", strerror(errno));
        _exit(1);
    }
    all->version[who][file]++;
    for (p = 0; p < PAGES; p++) {
        fill(m + (size_t)p * WORDS, who, file, p, all->version[who][file]);
    }
    munmap(m, (size_t)PAGES * PAGE);
    close(fd);
}

static void read_file(int me, int who, int file, int mapped, const char *how)
{
    static uint32_t buf[16 * WORDS];
    int fd = open_file(who, file, O_RDONLY), p, k;
    uint32_t *m = NULL;

    if (mapped) {
        m = mmap(NULL, (size_t)PAGES * PAGE, PROT_READ, MAP_PRIVATE, fd, 0);
        if (m == MAP_FAILED) {
            printf("files: mmap: %s\n", strerror(errno));
            _exit(1);
        }
    }
    for (p = 0; p < PAGES; p += 16) {
        if (!m && pread(fd, buf, sizeof(buf), (off_t)p * PAGE) != (ssize_t)sizeof(buf)) {
            printf("files: %s: read: %s\n", how, strerror(errno));
            all->wrong[me]++;
            break;
        }
        for (k = 0; k < 16; k++) {
            look(me, m ? m + (size_t)(p + k) * WORDS : buf + k * WORDS, who, file, p + k, how);
        }
        if (me < PROCS && p % 128 == 0) {
            madvise(window, WINDOW * PAGE, MADV_DONTNEED);
        }
    }
    if (m) {
        munmap(m, (size_t)PAGES * PAGE);
    }
    close(fd);
}

/** The second thread: MARK in the pages the first gives back. */
static void *marker(void *arg)
{
    int i;

    while (!all->stop) {
        for (i = 0; i < WINDOW * WORDS; i += 64) {
            ((volatile uint32_t *)window)[i] = MARK;
        }
    }
    return arg;
}

/** A child that takes 200 pages, writes them, looks at them and ends. */
static void child(int me, unsigned int n)
{
    int st, p;
    pid_t pid = fork();

    if (pid == 0) {
        uint32_t *m = mmap(NULL, 200 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
                           -1, 0);

        if (m == MAP_FAILED) {
            _exit(2);
        }
        for (p = 0; p < 200; p++) {
            fill(m + p * WORDS, me, 99, p, n);
        }
        for (p = 0; p < 200; p++) {
            int i;

            for (i = 0; i < WORDS; i++) {
                if (m[p * WORDS + i] != word(me, 99, p, n, i)) {
                    printf("files: a child of %d: page %d holds %08x\n", me, p, m[p * WORDS + i]);
                    _exit(1);
                }
            }
        }
        munmap(m, 200 * PAGE);
        _exit(0);
    }
    if (pid > 0 && waitpid(pid, &st, 0) == pid) {
        all->kids[me]++;
        all->wrong[me] += st != 0;
    }
}

static void work(int me)
{
    unsigned int r = 1u + (unsigned int)me * 7919u;
    pthread_t t;

    window = mmap(NULL, WINDOW * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    pthread_create(&t, NULL, marker, NULL);
    while (!all->stop) {
        int file, how;

        r = r * 1103515245u + 12345u;
        file = (int)(r >> 16) % FILES;
        how = (int)(r >> 24) % 8;
        if (how == 0) {
            write_file(me, file);
        } else if (how == 1) {
            store_file(me, file);
        } else if (how < 5) {
            read_file(me, me, file, how & 1, how & 1 ? "own, mapped" : "own, read");
        } else {
            read_file(me, PROCS, file, how & 1, how & 1 ? "shared, mapped" : "shared, read");
        }
        madvise(window, WINDOW * PAGE, MADV_DONTNEED);
        child(me, r);
        all->turns[me]++;
    }
    pthread_join(t, NULL);
    _exit(0);
}

static void figures(const char *when)
{
    char line[128], name[64];
    unsigned long v;
    FILE *f = fopen("/proc/vmstat", "r");

    printf("files: %s:", when);
    while (f && fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%63s %lu", name, &v) == 2 &&
            (strncmp(name, "pgsteal_", 8) == 0 || strncmp(name, "pswp", 4) == 0 ||
             strcmp(name, "nr_free_pages") == 0) &&
            v != 0) {
            printf(" %s %lu", name, v);
        }
    }
    printf("\n");
    if (f) {
        fclose(f);
    }
}

static void read_all(const char *how)
{
    int w, f;

    for (w = 0; w <= PROCS; w++) {
        for (f = 0; f < FILES; f++) {
            read_file(PROCS, w, f, 0, how);
        }
    }
}

int main(int argc, char **argv)
{
    int seconds = argc > 1 && atoi(argv[1]) > 0 ? atoi(argv[1]) : 20, w, f, st, ended = 0;
    unsigned long wrong = 0, marks = 0, turns = 0, kids = 0;

    all = mmap(NULL, sizeof(*all), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0) {
        perror("files: mount");
        return 1;
    }
    if (swapon("/dev/disk1", 0) != 0) {
        printf("files: no swap: %s\n", strerror(errno));
    }
    for (w = 0; w <= PROCS; w++) {
        for (f = 0; f < FILES; f++) {
            write_file(w, f);
        }
    }
    figures("before");
    fflush(stdout);
    for (w = 0; w < PROCS; w++) {
        if (fork() == 0) {
            setvbuf(stdout, NULL, _IOLBF, 0);
            work(w);
        }
    }
    sleep((unsigned int)seconds);
    all->stop = 1;
    while (wait(&st) > 0) {
        ended += st != 0;
    }
    figures("after");
    read_all("at the end");
    sync();
    if (umount("/mnt") != 0 || mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0) {
        perror("files: umount and mount");
        all->wrong[PROCS]++;
    }
    read_all("after a mount");
    if (umount("/mnt") != 0) {
        perror("files: umount");
        all->wrong[PROCS]++;
    }
    for (w = 0; w <= PROCS; w++) {
        wrong += all->wrong[w];
        marks += all->marks[w];
        turns += all->turns[w];
        kids += all->kids[w];
    }
    printf("files: %lu turns, %lu children; %lu pages wrong, %lu with the mark; %d processes ended "
           "early\n",
           turns, kids, wrong, marks, ended);
    return wrong != 0 || ended != 0;
}
