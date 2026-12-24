/*
 * races: each race of FAT, exFAT, an overlay, FUSE and the calls that make a
 * mount in steps, forced once with its protection off and once with it, on a
 * kernel with the holds of hold.py; and what a FUSE server that never answers
 * keeps waiting.
 *
 * Run as init by run.sh. The disks are, in order, a FAT, an exFAT and an ext2
 * volume. Powers off.
 */
#define _GNU_SOURCE
#include "fuse.h"

#include <dirent.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>

enum { CUTS = 1, NAMES = 2, WRITE = 4, LAST = 8, COPY = 16, GOES_ON = 32, FUSE_LAST = 64,
       CONTEXT = 512, KILL = 1024, LIST = 2048, PARENT = 4096 };

#define FSOPEN   430
#define FSCONFIG 431
#define FSMOUNT  432

/* What the processes tell each other. */
struct told {
    volatile long a, b, c;
    volatile int done, ready, over, bad, go, dropped;
};
static struct told *told;
static struct fctl *ctl2;
static const char *what;
static int faults[2], met, unmet;

static long ctl(int cmd, int off, int spot, int nth)
{
    return prctl(0x52414346, cmd, off, spot, nth);
}

static void ms(int n)
{
    struct timespec t;

    t.tv_sec = n / 1000;
    t.tv_nsec = n % 1000 * 1000000L;
    nanosleep(&t, NULL);
}

/* Run `held`, which stops at the `nth` visit of `spot`, and `rival`, a process
 * made before, once it stands there; with `next`, let `held` go on to that spot
 * once `ready` of `told` says 2, and look there. Say whether the rival's calls
 * ended before the held call went on: 1, or 0 when they waited, or -1 when the
 * held call never came to the spot. */
static int meet(int off, int spot, int nth, void (*held)(void), void (*rival)(void), int next)
{
    pid_t a, b;
    int st, early = 0;

    told->a = told->b = told->c = 0;
    told->done = told->ready = told->over = told->go = told->dropped = 0;
    ctl(1, off, 0, 0);
    fflush(stdout);
    b = fork();
    if (b == 0) {
        told->ready = 1;
        while (ctl(2, 0, 0, 0) != 1) {
            if (told->over) {
                _exit(0);
            }
        }
        rival();
        told->done = 1;
        _exit(0);
    }
    while (!told->ready) {
        ms(1);
    }
    a = fork();
    if (a == 0) {
        ctl(1, off, spot, nth);
        held();
        _exit(0);
    }
    while (ctl(2, 0, 0, 0) != 1) {
        if (waitpid(a, &st, WNOHANG) == a) {
            told->over = 2;
            waitpid(b, &st, 0);
            return -1;
        }
        __asm__ volatile("pause");
    }
    if (next) {
        while (told->ready != 2 && ctl(2, 0, 0, 0) == 1) {
        }
        ctl(4, 0, next, 0);
        while (ctl(2, 0, 0, 0) != 1 && waitpid(a, &st, WNOHANG) != a) {
        }
        told->go = 1;
    }
    while (ctl(2, 0, 0, 0) == 1 && !early) {
        early = told->done;
    }
    ctl(3, 0, 0, 0);
    waitpid(a, &st, 0);
    told->over = 1;
    waitpid(b, &st, 0);
    return early;
}

static void verdict(int off, int early, int wrong, const char *text)
{
    printf("races: %-34s protection %-3s the other %-8s %-5s %s\n", what, off ? "off" : "on",
           early < 0 ? "-"
           : early   ? "went on"
                     : "waited",
           early < 0 ? "UNMET"
           : wrong   ? "WRONG"
                     : "right",
           text);
    faults[off != 0] += wrong && early >= 0;
    unmet += early < 0;
    met++;
}

/* A call that must work. */
static long must(const char *name, long rc)
{
    if (rc < 0) {
        printf("races: %s: %s: %s\n", what, name, strerror(errno));
        told->bad++;
    }
    return rc;
}

/* The errno of a call, or 0. */
static long answer(long rc)
{
    return rc < 0 ? errno : 0;
}

/* Write `size` bytes `c` to the new file `path`, or till the volume is full. */
static void fill(const char *path, char c, long size)
{
    static char page[65536];
    int fd = open(path, O_CREAT | O_RDWR, 0644);
    ssize_t n = 1;

    memset(page, c, sizeof(page));
    while (size > 0 && n > 0) {
        n = write(fd, page, size < (long)sizeof(page) ? (size_t)size : sizeof(page));
        size -= n;
    }
    close(fd);
}

/* ---- FAT and exFAT, on /v ---- */

static const char *dev, *type;

/* Mount the volume again, so that nothing of it is in memory. */
static void again(void)
{
    if (umount("/v") != 0 && errno != EINVAL) {
        must("umount", -1);
    }
    must("mount", mount(dev, "/v", type, 0, ""));
}

static void read_held(void)
{
    static char b[4096] __attribute__((aligned(4096)));
    int fd = open("/v/f", O_RDONLY);

    told->a = pread(fd, b, sizeof(b), 0);
    told->b = b[0];
}

static void cut_rival(void)
{
    must("truncate", truncate("/v/f", 0));
    fill("/v/g", 'B', 65536);
}

static void cut(int off)
{
    char text[100];
    int early;

    what = strcmp(type, "vfat") ? "exFAT, a read and a truncation" : "FAT, a read and a truncation";
    unlink("/v/g");
    unlink("/v/f");
    fill("/v/f", 'A', 65536);
    fill("/v/all", 'C', 1L << 30);
    again();
    early = meet(off, 1, 1, read_held, cut_rival, 0);
    snprintf(text, sizeof(text), "the read got %ld bytes of '%c'", told->a,
             told->a > 0 ? (int)told->b : '-');
    verdict(off, early, told->a > 0 && told->b == 'B', text);
}

static void stat_held(void)
{
    struct stat st;

    told->a = answer(stat("/v/n", &st));
}

static void slot_rival(void)
{
    struct stat st;

    must("unlink", unlink("/v/n"));
    fill("/v/h", 'H', 5000);
    told->ready = 2;
    while (!told->go) {
    }
    told->b = stat("/v/h", &st) == 0 ? (long)st.st_size : -errno;
}

static void name(int off)
{
    char text[100];
    int early;

    what = strcmp(type, "vfat") ? "exFAT, a lookup and a new name" : "FAT, a lookup and a new name";
    unlink("/v/h");
    fill("/v/n", 'N', 1000);
    again();
    early = meet(off, 2, 1, stat_held, slot_rival, 10);
    snprintf(text, sizeof(text), "the new file has %ld bytes of 5000", told->b);
    verdict(off, early, told->b != 5000, text);
}

/* The buffer of a held write: two pages, one of which a thread of the writer
 * drops while the write is held. */
static char *pages;

static void *dropper(void *page)
{
    while (ctl(2, 0, 0, 0) != 1) {
    }
    must("madvise", madvise(page, 4096, MADV_DONTNEED));
    told->dropped = 1;
    return NULL;
}

static void drop(int page)
{
    pthread_t thread;

    told->dropped = 0;
    memset(pages, 'a', 8192);
    pthread_create(&thread, NULL, dropper, pages + page * 4096);
}

static void append_held(void)
{
    int fd = open("/v/w", O_WRONLY | O_APPEND);

    drop(1);
    told->a = write(fd, pages, 8192);
}

static void append_rival(void)
{
    int fd = open("/v/w", O_WRONLY | O_APPEND);
    char b[4096];

    memset(b, 'b', sizeof(b));
    while (!told->dropped) {
    }
    told->ready = 2;
    while (!told->go) {
    }
    told->b = write(fd, b, sizeof(b));
}

static void append(int off)
{
    char text[100];
    struct stat st;
    int early;

    what = strcmp(type, "vfat") ? "exFAT, two appends" : "FAT, two appends";
    unlink("/v/w");
    fill("/v/w", 'w', 0);
    early = meet(off, 3, 1, append_held, append_rival, 4);
    stat("/v/w", &st);
    snprintf(text, sizeof(text), "%ld and %ld bytes written, the file has %ld", told->a, told->b,
             (long)st.st_size);
    verdict(off, early, (long)st.st_size != told->a + told->b, text);
}

static void put_held(void)
{
    told->a = answer(close(open("/v/q", O_CREAT | O_RDWR, 0644)));
}

static void look_rival(void)
{
    struct stat st;

    told->b = answer(stat("/v/q", &st));
}

static void put(int off)
{
    char text[100];
    int early;
    long seen;

    what = strcmp(type, "vfat") ? "exFAT, the last put and a lookup" : "FAT, the last put and a lookup";
    unlink("/v/q");
    again();
    early = meet(off, 5, 1, put_held, look_rival, 0);
    seen = ctl(5, 0, 0, 0);
    snprintf(text, sizeof(text), "%ld lookups found a node that was going", seen);
    verdict(off, early, seen != 0, text);
}

static void close_held(void)
{
    int fd = open("/v/p/d", O_RDONLY | O_DIRECTORY);

    told->a = answer(close(fd));
}

static void remove_rival(void)
{
    told->b = answer(rmdir("/v/p/d"));
}

/* The last close of a directory and its removal: the removal gives the node a
 * hold on the parent, which the close must return, or the parent's clusters
 * stay taken when it is removed too. */
static void parent(int off)
{
    char text[100];
    struct statvfs before, after;
    int early, root, dir;

    what = strcmp(type, "vfat") ? "exFAT, a removal and the last close" : "FAT, a removal and the last close";
    mkdir("/v/p", 0755);
    rmdir("/v/p");
    statvfs("/v", &before);
    mkdir("/v/p", 0755);
    mkdir("/v/p/d", 0755);
    again();
    root = open("/v", O_RDONLY | O_DIRECTORY); /* so only the close has a last put */
    dir = open("/v/p", O_RDONLY | O_DIRECTORY);
    early = meet(off, 5, 1, close_held, remove_rival, 0);
    close(dir);
    must("rmdir", rmdir("/v/p"));
    close(root);
    statvfs("/v", &after);
    snprintf(text, sizeof(text), "rmdir %ld, %ld clusters lost", told->b,
             (long)before.f_bfree - (long)after.f_bfree);
    verdict(off, early, told->b != 0 || after.f_bfree != before.f_bfree, text);
}

static void volume(const char *d, const char *t)
{
    dev = d;
    type = t;
    must("mount", mount(dev, "/v", type, 0, ""));
    name(NAMES);
    again();
    name(0);
    append(WRITE);
    append(0);
    put(LAST);
    again();
    put(0);
    parent(PARENT);
    again();
    parent(0);
    cut(CUTS);
    again();
    cut(0);
    must("umount", umount("/v"));
}

/* ---- an overlay, on /o ---- */

static void copy_write(char c)
{
    int fd = open("/o/f", O_RDWR);
    char b[4096];

    memset(b, c, sizeof(b));
    must("a write", pwrite(fd, b, sizeof(b), c == 'a' ? 0 : 4096));
    close(fd);
}

static void copy_held(void)
{
    copy_write('a');
}

static void copy_rival(void)
{
    copy_write('b');
}

static void overlay(int off)
{
    char text[100], b[2] = "";
    int early, fd;

    what = "overlay, two writers of one file";
    must("overlay", mount("o", "/o", "overlay", 0, "lowerdir=/e/low,upperdir=/e/up,workdir=/e/work"));
    early = meet(off, 6, 1, copy_held, copy_rival, 0);
    fd = open("/o/f", O_RDONLY);
    must("read", pread(fd, b, 1, 0));
    must("read", pread(fd, b + 1, 1, 4096));
    close(fd);
    snprintf(text, sizeof(text), "the file has '%c' and '%c' of 'a' and 'b'", b[0], b[1]);
    verdict(off, early, b[0] != 'a' || b[1] != 'b', text);
    must("umount", umount("/o"));
    unlink("/e/up/f");
}

static void short_held(void)
{
    int fd = open("/o/s", O_CREAT | O_RDWR | O_TRUNC, 0644);

    drop(0);
    told->a = write(fd, pages, 4096);
}

static void drop_rival(void)
{
    while (!told->dropped) {
    }
}

/* On a tmpfs, whose write brings no page of the buffer in. */
static void shorter(int off)
{
    char text[100];
    int early;

    what = "overlay, a write and its buffer";
    must("overlay", mount("o", "/o", "overlay", 0, "lowerdir=/t/low,upperdir=/t/up,workdir=/t/work"));
    early = meet(off, 3, 1, short_held, drop_rival, 0);
    snprintf(text, sizeof(text), "the write answered %ld of 4096", told->a);
    verdict(off, early, told->a != 4096, text);
    must("umount", umount("/o"));
}

/* ---- FUSE, on /u ---- */

static void fstat_held(void)
{
    struct stat st;

    told->a = answer(stat("/u/f", &st));
}

static void fstat_rival(void)
{
    struct stat st;

    told->b = answer(stat("/u/f", &st));
}

static void fuse_put_(int off)
{
    char text[100];
    int early;
    long seen;

    what = "FUSE, the last put and a lookup";
    early = meet(off, 7, 1, fstat_held, fstat_rival, 0);
    seen = ctl(5, 0, 0, 0);
    snprintf(text, sizeof(text), "%ld answers found a node that was going", seen);
    verdict(off, early, seen != 0, text);
}

/* Whether `pid` ends within `limit` ms: the ms it took, or -1. */
static int ends(pid_t pid, int limit)
{
    int i, st;

    for (i = 0; i <= limit; i++) {
        if (waitpid(pid, &st, WNOHANG) == pid) {
            return i;
        }
        ms(1);
    }
    return -1;
}

static pid_t caller(int kind)
{
    pid_t pid = fork();
    struct stat st;
    char b[16];
    int fd;

    if (pid != 0) {
        return pid;
    }
    switch (kind) {
    case 0:
        fd = open("/u/new", O_CREAT | O_RDWR, 0644);
        break;
    case 1:
        fd = open("/u/other", O_CREAT | O_RDWR, 0644);
        break;
    case 2:
        fd = open("/u/f", O_RDONLY);
        (void)!read(fd, b, sizeof(b));
        break;
    case 3:
        stat("/u2/f", &st);
        break;
    default:
        fd = open("/t/x", O_CREAT | O_RDWR, 0644);
        (void)!write(fd, b, sizeof(b));
        stat("/v/h", &st);
        break;
    }
    _exit(0);
}

/* A server that does not answer a CREATE: who waits, and what ends the wait. */
static void silent(int off)
{
    static const char *const beside[] = {"a read of the mount's file", "another FUSE", "other files"};
    pid_t first, second, p;
    int i, t, late = 0, killed;
    char text[100];

    what = "FUSE, a server that is silent";
    ctl(1, off, 0, 0);
    ctl2->hold = 35;
    ctl2->holding = 0;
    first = caller(0);
    while (!ctl2->holding) {
        ms(1);
    }
    second = caller(1);
    ms(50);
    for (i = 0; i < 3; i++) {
        p = caller(2 + i);
        t = ends(p, 1000);
        if (t < 0) {
            printf("races: %s: %s waited\n", what, beside[i]);
            late++;
        }
    }
    kill(second, SIGKILL);
    killed = ends(second, 300);
    snprintf(text, sizeof(text), "%d of 3 beside it waited, a SIGKILL ended the wait for the lock %s",
             late, killed < 0 ? "never" : "at once");
    verdict(off, 1, late || killed < 0, text);
    ctl2->hold = 0;
    kill(first, SIGKILL);
    t = ends(first, 1000);
    if (t < 0) {
        printf("races: %s: a SIGKILL did not end the call that asked\n", what);
        told->bad++;
    }
    if (killed < 0) {
        ends(second, 1000);
    }
    ctl(1, 0, 0, 0);
}

/* ---- the calls that make a mount in steps ---- */

static int context;

static int next_fd; /* the number fsmount(2) is to give */

/* A thread that closes the held call's descriptor and opens a file there. */
static void *closer(void *arg)
{
    while (ctl(2, 0, 0, 0) != 1) {
    }
    told->b = close(next_fd) == 0;
    told->c = open("/t/x", O_CREAT | O_RDWR, 0644);
    ctl(3, 0, 0, 0);
    return arg;
}

/* fsmount(2) beside the close of its descriptor by a thread. The descriptor's
 * number is an unrelated file's when the call goes on, which stays open. */
static void tree(void)
{
    char text[100];
    int st, rc = -1, i;
    pthread_t thread;
    pid_t pid;

    what = "fsmount and a close";
    told->a = told->b = told->c = 0;
    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        context = (int)syscall(FSOPEN, "vfat", 0);
        syscall(FSCONFIG, context, 1, "source", "/dev/disk0", 0);
        syscall(FSCONFIG, context, 6, 0, 0, 0);
        ctl(1, 0, 0, 0);
        next_fd = dup(0);
        close(next_fd);
        pthread_create(&thread, NULL, closer, NULL);
        ctl(1, 0, 8, 1);
        told->a = syscall(FSMOUNT, context, 0, 0);
        close(context);
        told->ready = 9;
        pause();
    }
    told->ready = 0;
    for (i = 0; i < 2000 && told->ready != 9; i++) {
        ms(1);
    }
    for (i = 0; i < 100 && rc != 0; i++) {
        ms(5);
        rc = mount("/dev/disk0", "/v", "vfat", 0, "");
    }
    snprintf(text, sizeof(text), "descriptor %ld closed and used again as %ld, the disk is %s",
             told->a, told->c, rc == 0 ? "free" : "still mounted");
    verdict(0, told->b ? 1 : -1, rc != 0, text);
    if (rc == 0) {
        umount("/v");
    }
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
    ctl(1, 0, 0, 0);
    ms(50);
}

static void make_held(void)
{
    told->a = answer(syscall(FSCONFIG, context, 6, 0, 0, 0));
}

static void make_rival(void)
{
    told->b = answer(syscall(FSCONFIG, context, 6, 0, 0, 0));
}

static void contexts(int off)
{
    char text[100];
    int early;

    what = "fsconfig, two makes of one context";
    context = (int)must("fsopen", syscall(FSOPEN, "tmpfs", 0));
    early = meet(off, 9, 1, make_held, make_rival, 0);
    snprintf(text, sizeof(text), "the makes answered %ld and %ld", told->a, told->b);
    verdict(off, early, told->a == 0 && told->b == 0, text);
    close(context);
}

/* ---- The list of FUSE's connections, on /c ---- */

static char conn_path[40];

static void conn_held(void)
{
    struct stat st;

    told->a = answer(stat(conn_path, &st));
}

static void conn_rival(void)
{
    told->b = answer(umount("/w"));
}

/* Needs a root of ext2, since a KRFFS has every mount call take the big lock,
 * which a lookup here has. */
static void connections(int off)
{
    struct dirent *e;
    char text[100];
    int early, fd = open("/dev/fuse", O_RDWR);
    long seen;
    DIR *d;

    what = "FUSE's list, a lookup and an unmount";
    snprintf(text, sizeof(text), "fd=%d,rootmode=40000,user_id=0,group_id=0", fd);
    must("fuse", mount("w", "/w", "fuse", 0, text));
    d = opendir("/c");
    conn_path[0] = 0;
    while (d && (e = readdir(d)) != NULL) { /* the newest is the first */
        if (e->d_name[0] != '.' && !conn_path[0]) {
            snprintf(conn_path, sizeof(conn_path), "/c/%.20s", e->d_name);
        }
    }
    closedir(d);
    early = meet(off, 11, 1, conn_held, conn_rival, 0);
    seen = ctl(5, 0, 0, 0);
    snprintf(text, sizeof(text), "%ld lookups found a record that was gone, umount %ld", seen, told->b);
    verdict(off, early, seen != 0 || told->b != 0, text);
    close(fd);
}

int main(void)
{
    static const char *const dirs[] = {"/t", "/v", "/e", "/o", "/u", "/u2", "/w", "/c"};
    struct fctl *other;
    unsigned i;

    setvbuf(stdout, NULL, _IOLBF, 0);
    for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        mkdir(dirs[i], 0755);
    }
    what = "start";
    told = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    mount("proc", "/proc", "proc", 0, "");
    must("tmpfs", mount("t", "/t", "tmpfs", 0, ""));
    ctl2 = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    other = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    pages = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    must("ext2", mount("/dev/disk2", "/e", "ext2", 0, ""));
    mkdir("/t/low", 0755);
    mkdir("/t/up", 0755);
    mkdir("/t/work", 0755);
    mkdir("/e/low", 0755);
    mkdir("/e/up", 0755);
    mkdir("/e/work", 0755);
    fill("/e/low/f", 'l', 8192);
    overlay(COPY);
    overlay(0);
    shorter(GOES_ON);
    shorter(0);
    contexts(CONTEXT);
    contexts(0);
    tree();
    volume("/dev/disk0", "vfat");
    volume("/dev/disk1", "exfat");
    must("fuse", fstart("/u", ctl2));
    must("fuse", fstart("/u2", other));
    fuse_put_(FUSE_LAST);
    fuse_put_(0);
    must("fusectl", mount("c", "/c", "fusectl", 0, ""));
    connections(LIST);
    connections(0);
    silent(KILL);
    silent(0);
    printf("races: end: %d met, %d not, %d wrong with the protection off, %d with it, %d failed\n",
           met - unmet, unmet, faults[1], faults[0], told->bad);
    reboot(RB_POWER_OFF);
    return 0;
}
