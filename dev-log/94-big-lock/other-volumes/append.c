/*
 * append: a program that SIGKILL ends while it waits to append to a file of
 * FUSE, and the append of another meanwhile, whose bytes must stay. On a
 * mount with the writeback cache and on a passthrough file, by write and by
 * writev, once without the kernel's look for the lock and once with it, on a
 * kernel with the hold of append-hold.py.
 *
 * Run as init by run.sh with ROOT=ext2. Powers off.
 */
#define _GNU_SOURCE
#include "fuse.h"

#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/uio.h>
#include <sys/wait.h>

#define END   65536 /* the file's size, as the server gives it */
#define MINE  4096  /* what the living program appends */
#define THEIRS 8192 /* what the killed one would */

struct backing { int32_t fd; uint32_t flags; uint64_t padding; };
#define BACKING_OPEN _IOW(229, 1, struct backing)

static struct fctl *c;
static int wrong[2], unmet;

static long ctl(int cmd, int off, int pid) { return prctl(0x52414346, cmd, off, pid, 0); }

static void ms(int n)
{
    struct timespec t;

    t.tv_sec = n / 1000;
    t.tv_nsec = n % 1000 * 1000000L;
    nanosleep(&t, NULL);
}

/* Append `n` bytes of `with` to `path`: does not return. */
static void appends(const char *path, int with, size_t n, int vector, volatile int *ready)
{
    static char buf[THEIRS];
    int fd = open(path, O_WRONLY | O_APPEND);
    struct iovec v[2];

    memset(buf, with, sizeof(buf));
    v[0].iov_base = v[1].iov_base = buf;
    v[0].iov_len = v[1].iov_len = n / 2;
    *ready = fd >= 0 ? 1 : -1;
    while (*ready == 1) {
        ms(1);
    }
    n = (size_t)(vector ? writev(fd, v, 2) : write(fd, buf, n));
    _exit(n == MINE || n == THEIRS ? 0 : 1);
}

/* Whether the process `pid` sleeps. */
static int sleeps(pid_t pid)
{
    char path[64], text[256] = "", *at;
    int fd;

    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    fd = open(path, O_RDONLY);
    (void)!read(fd, text, sizeof(text) - 1);
    close(fd);
    at = strrchr(text, ')');
    return at && (at[2] == 'S' || at[2] == 'D');
}

static void round_(const char *what, int off, int pass, int vector)
{
    volatile int *ready = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    static char got[THEIRS + MINE];
    char opt[128];
    struct stat st;
    pid_t server, a, b, d;
    int fd, i, rc, status, seen, lost = 0, extra = 0;
    ssize_t n;

    memset(c, 0, sizeof(*c));
    c->valid = 3600;
    c->flags = pass ? 1u << 30 : 1u << 16; /* INIT_EXT, WRITEBACK_CACHE */
    c->flags2 = pass ? 1u << 5 : 0;        /* PASSTHROUGH */
    c->depth = pass;
    c->oflags = 1u << 1; /* FOPEN_KEEP_CACHE */
    fd = open("/dev/fuse", O_RDWR | O_CLOEXEC);
    snprintf(opt, sizeof(opt), "fd=%d,rootmode=40000,user_id=0,group_id=0,allow_other", fd);
    server = fork();
    if (server == 0) {
        fserve(fd, c);
        _exit(0);
    }
    if (mount("fuse", "/u", "fuse", 0, opt) != 0) {
        printf("append: mount: %s\n", strerror(errno));
    }
    (void)stat("/u/f", &st);
    if (pass) {
        struct backing m = {0, 0, 0};

        strcpy(c->back, "/t/back");
        m.fd = open("/t/back", O_RDWR | O_CREAT | O_TRUNC, 0644);
        (void)!ftruncate(m.fd, END);
        rc = ioctl(fd, BACKING_OPEN, &m);
        if (rc <= 0) {
            printf("append: BACKING_OPEN: %s\n", strerror(errno));
        }
        c->backing = (uint32_t)rc;
        c->oflags = 1u << 7; /* FOPEN_PASSTHROUGH */
    }
    close(fd);
    ctl(1, off, 0);
    fflush(stdout);
    b = fork();
    if (b == 0) {
        appends("/u/f", 'b', THEIRS, vector, &ready[0]);
    }
    d = fork();
    if (d == 0) {
        appends("/u/f", 'c', MINE, vector, &ready[1]);
    }
    while (!ready[0] || !ready[1]) {
        ms(1);
    }
    (void)stat("/u/f", &st); /* the attributes, which stand from here on */
    /* The mount's lock is held by a program whose request waits. */
    c->pause = 9; /* MKDIR */
    a = fork();
    if (a == 0) {
        _exit(mkdir("/u/d", 0755) != 0);
    }
    while (!c->paused) {
        ms(1);
    }
    ctl(1, off, b);
    ready[0] = 2;
    for (i = 0; i < 2000 && !sleeps(b); i++) {
        ms(1);
    }
    ms(50);
    kill(b, SIGKILL);
    /* It stands between the size and its bytes, or has ended. */
    for (i = 0, seen = 0; i < 2000 && !(seen = ctl(2, 0, 0) == 1); i++) {
        if (waitpid(b, &status, WNOHANG) == b) {
            b = 0;
            break;
        }
        ms(1);
    }
    ready[1] = 2;
    ms(20);
    c->pause = 0;
    waitpid(a, &status, 0);
    waitpid(d, &status, 0);
    rc = status;
    ctl(3, 0, 0);
    if (b) {
        waitpid(b, &status, 0);
    }
    fd = open(pass ? "/t/back" : "/u/f", O_RDONLY);
    n = pread(fd, got, sizeof(got), END);
    for (i = 0; i < n; i++) {
        lost += i < MINE && got[i] != 'c';
        extra += got[i] == 'b';
    }
    lost += n < MINE ? MINE - (int)(n > 0 ? n : 0) : 0;
    close(fd);
    printf("append: %-15s %-6s look %-3s the killed one %-19s the other's append %s, %4d of its bytes lost, %4d of the killed one's there %s\n",
           pass ? "passthrough" : "writeback cache", what, off ? "off" : "on",
           seen ? "read the size" : "ended at the lock", rc == 0 ? "ok" : "FAILED", lost, extra,
           lost ? "WRONG" : "right");
    wrong[off] += lost != 0;
    unmet += seen != off || rc != 0;
    umount2("/u", MNT_DETACH);
    kill(server, SIGKILL);
    waitpid(server, &status, 0);
    munmap((void *)ready, 4096);
}

int main(void)
{
    int off, pass, vector;

    mkdir("/t", 0755);
    mkdir("/u", 0755);
    mount("proc", "/proc", "proc", 0, "");
    mount("t", "/t", "tmpfs", 0, "");
    mount("d", "/dev", "devtmpfs", 0, "");
    setvbuf(stdout, NULL, _IOLBF, 0);
    c = mmap(NULL, sizeof(*c), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    for (off = 1; off >= 0; off--) {
        for (pass = 0; pass < 2; pass++) {
            for (vector = 0; vector < 2; vector++) {
                round_(vector ? "writev" : "write", off, pass, vector);
            }
        }
    }
    printf("append: end, wrong %d without the look, %d with it, %d not met\n", wrong[1], wrong[0], unmet);
    reboot(RB_POWER_OFF);
    return 0;
}
