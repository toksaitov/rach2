/*
 * copies.c: a truncation takes a program's private copies past the new end: with an empty ext2 on
 * /dev/disk0, on ext2, tmpfs and the RAM root, by ftruncate, truncate and O_TRUNC, with the
 * file's pages in memory and dropped, by the mapping's own process and by a child that shares
 * the copies. A read past the new end must be SIGBUS, one after the file has grown again the
 * file's zero, and a copy below the end must stay.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#define PAGE 4096
#define N    6
static sigjmp_buf back;
static int bad;

/** SIGBUS: the page is past the end. */
static void onbus(int s)
{
    (void)s;
    siglongjmp(back, 1);
}

/** The first byte of page `i` of `m`, or -1 for SIGBUS. */
static int look(volatile unsigned char *m, int i)
{
    return sigsetjmp(back, 1) ? -1 : m[i * PAGE];
}

/** Have reclaim take the clean pages of every file: a child touches memory until it is ended. */
static void hog(void)
{
    pid_t p = fork();
    int st;

    if (p == 0) {
        int fd = open("/proc/self/oom_score_adj", O_WRONLY);
        size_t size = 1ul << 30, i;
        char *m = mmap(NULL, size, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);

        if (write(fd, "1000", 4) != 4 || m == MAP_FAILED) {
            printf("copies: hog: %s\n", strerror(errno));
            fflush(stdout);
        }
        for (i = 0; i < size; i += PAGE) {
            m[i] = 1;
        }
        _exit(0);
    }
    waitpid(p, &st, 0);
    if (!WIFSIGNALED(st)) {
        printf("copies: hog: not ended\n");
        bad++;
    }
}

/** Say what a read gave when it is not `want`. */
static void want(const char *dir, const char *how, const char *who, int page, int got, int w)
{
    if (got != w) {
        printf("copies: %-5s %-9s %s: page %d: %d, not %d\n", dir, how, who, page, got, w);
        bad++;
    }
}

/** One file on `dir`, cut `how`, its pages dropped first with `drop`. */
static void one(const char *dir, const char *type, const char *how, int drop)
{
    static unsigned char page[PAGE];
    char path[64], name[40];
    int fd, i, keep = *how == 'O' ? 0 : 2, st, go[2], did[2], ask[2], before = bad;
    unsigned char *m;
    char c;
    pid_t p, r;
    /* A private mapping on the RAM root gives a page past the end as zeros, not SIGBUS. */
    int past = !strcmp(type, "root") ? 0 : -1;

    snprintf(path, sizeof(path), "%s/copies", dir);
    snprintf(name, sizeof(name), "%s%s", how, drop ? "+drop" : "");
    unlink(path);
    fd = open(path, O_RDWR | O_CREAT, 0600);
    memset(page, 'f', sizeof(page));
    for (i = 0; i < N; i++) {
        if (write(fd, page, PAGE) != PAGE) {
            printf("copies: %s: write: %s\n", type, strerror(errno));
            bad++;
        }
    }
    fsync(fd);
    m = mmap(NULL, N * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    for (i = 0; i < N; i++) {
        m[i * PAGE] = 'c';
    }
    pipe(go);
    pipe(did);
    pipe(ask);
    /* A clean page leaves memory while an entry maps it: a reader's. */
    r = drop ? fork() : 0;
    if (drop && r == 0) {
        volatile unsigned char *own = mmap(NULL, N * PAGE, PROT_READ, MAP_SHARED, fd, 0);

        for (i = 0; i < N; i++) {
            (void)own[i * PAGE];
        }
        write(did[1], "", 1);
        read(ask[0], &c, 1);
        mincore((void *)own, N * PAGE, page);
        for (i = 0, c = 0; i < N; i++) {
            c += page[i] & 1;
        }
        write(did[1], &c, 1);
        pause();
        _exit(0);
    }
    if (drop) {
        read(did[0], &c, 1);
        hog();
        write(ask[1], "", 1);
        read(did[0], &c, 1);
        printf("copies: %-5s %-14s %d of the file's %d pages in memory\n", type, name, c, N);
    }
    fflush(stdout);
    p = fork();
    if (p == 0) {
        read(go[0], &c, 1);
        for (i = 0; i < N; i++) {
            want(type, name, "child", i, look(m, i), i < keep ? 'c' : past);
        }
        fflush(stdout);
        _exit(bad != before);
    }
    st = *how == 'O' ? open(path, O_RDWR | O_TRUNC)
         : *how == 'f' ? ftruncate(fd, keep * PAGE)
                       : truncate(path, keep * PAGE);
    if (st < 0) {
        printf("copies: %s: %s: %s\n", type, name, strerror(errno));
        bad++;
    }
    write(go[1], "", 1);
    waitpid(p, &st, 0);
    bad += st != 0;
    for (i = 0; i < N; i++) {
        want(type, name, "own", i, look(m, i), i < keep ? 'c' : past);
    }
    ftruncate(fd, N * PAGE);
    for (i = 0; i < N; i++) {
        want(type, name, "grown", i, look(m, i), i < keep ? 'c' : 0);
    }
    if (drop) {
        kill(r, SIGKILL);
        waitpid(r, &st, 0);
    }
    munmap(m, N * PAGE);
    close(fd);
    unlink(path);
    printf("copies: %-5s %-14s %s\n", type, name, bad == before ? "right" : "WRONG");
}

int main(void)
{
    static const char *const hows[] = {"ftruncate", "truncate", "O_TRUNC"};
    struct sigaction sa;
    int i, d;

    setvbuf(stdout, NULL, _IOLBF, 0);
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = onbus;
    sigaction(SIGBUS, &sa, NULL);
    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
    if (mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0) {
        perror("copies: mount");
        return 1;
    }
    for (d = 0; d < 2; d++) {
        for (i = 0; i < 3; i++) {
            one("/mnt", "ext2", hows[i], d);
            one("/tmp", "tmpfs", hows[i], d);
            one("/sbin", "root", hows[i], d);
        }
    }
    printf("copies: %s\n", bad ? "FAILED" : "OK");
    return bad != 0;
}
