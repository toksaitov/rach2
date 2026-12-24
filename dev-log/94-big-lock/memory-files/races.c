/*
 * races: each race of the files in memory, forced once with its protection off
 * and once with it, on a kernel with the holds of hold.py. Run as init; powers
 * off.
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
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { DIRS = 1, FILES = 2, ZAPS = 4, SIZE = 8, SEAL = 16, QUOTA = 32 };

static char *shared; /* what the processes tell each other, a page */
static const char *what;
static int faults[2], met, unmet;

static long ctl(int cmd, int off, int spot, int nth)
{
    return prctl(0x52414346, cmd, off, spot, nth);
}

static void ms(int n)
{
    struct timespec t = {n / 1000, n % 1000 * 1000000L};

    nanosleep(&t, NULL);
}

/* Run `held`, which stops at the `nth` visit of `spot`, and `rival`, a process
 * made before, once it stands there; say whether the rival's calls ended before
 * the held call went on: 1, or 0 when they waited, or -1 when the held call
 * never came to the spot. Nothing here enters the kernel but by the switch
 * while the spot is held, since the held call may have the big lock. */
static int meet(int off, int spot, int nth, void (*held)(void), void (*rival)(void))
{
    volatile char *done = shared + 4000, *ready = shared + 4001, *over = shared + 4002;
    pid_t a, b;
    int st, early = 0;

    *done = *ready = *over = 0;
    ctl(1, off, 0, 0);
    fflush(stdout);
    b = fork();
    if (b == 0) {
        *ready = 1;
        while (ctl(2, 0, 0, 0) != 1) {
            if (*over) {
                if (*over == 1) {
                    printf("races: %s: the rival never saw the hold\n", what);
                }
                fflush(stdout);
                _exit(0);
            }
        }
        rival();
        *done = 1;
        _exit(0);
    }
    while (!*ready) {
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
            *done = 1;
            *over = 2;
            waitpid(b, &st, 0);
            return -1;
        }
        __asm__ volatile("pause");
    }
    while (ctl(2, 0, 0, 0) == 1 && !early) {
        early = *done;
    }
    ctl(3, 0, 0, 0);
    waitpid(a, &st, 0);
    *over = 1;
    waitpid(b, &st, 0);
    ctl(1, 0, 0, 0);
    return early;
}

static void verdict(int off, int early, int wrong, const char *text)
{
    printf("races: %-28s protection %-3s the other call %-8s %-5s %s\n", what, off ? "off" : "on",
           early < 0 ? "-"
           : early   ? "went on"
                     : "waited",
           early < 0 ? "UNMET"
           : wrong   ? "WRONG"
                     : "right",
           text);
    faults[off != 0] += wrong;
    unmet += early < 0;
    met++;
}

static int made(const char *path, const char *text, long size)
{
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0644);
    char page[4096];
    long at;

    memset(page, *text, sizeof(page));
    for (at = 0; at < size; at += (long)sizeof(page)) {
        if (pwrite(fd, page, sizeof(page), at) < 0) {
            printf("races: %s: %s\n", path, strerror(errno));
        }
    }
    return fd;
}

/* The answer of a call: 0 for success, or the error. */
static char answer(long rc)
{
    return rc < 0 ? (char)errno : 0;
}

/* ---- a create beside the removal of its directory, and beside another ---- */

static void create_held(void)
{
    int fd = open("/t/d/f", O_CREAT | O_EXCL | O_RDWR, 0644);

    shared[0] = answer(fd);
}

static void rmdir_rival(void)
{
    shared[1] = answer(rmdir("/t/d"));
}

static void create_rival(void)
{
    shared[1] = answer(open("/t/d/f", O_CREAT | O_EXCL | O_RDWR, 0644));
}

static void create(int off, int twice)
{
    char text[120];
    int early;

    what = twice ? "two creates of a name" : "create and rmdir";
    mkdir("/t/d", 0755);
    early = meet(off, 1, 1, create_held, twice ? create_rival : rmdir_rival);
    snprintf(text, sizeof(text), "the create answered %d, the %s %d", shared[0],
             twice ? "other create" : "rmdir", shared[1]);
    verdict(off, early, shared[0] == 0 && shared[1] == 0, text);
    unlink("/t/d/f");
    unlink("/t/d/f");
    rmdir("/t/d");
}

/* ---- two writes that make a file grow ---- */

static void append_held(void)
{
    char buf[100];

    memset(buf, 'A', sizeof(buf));
    shared[0] = (char)write(open("/t/w", O_WRONLY | O_APPEND), buf, sizeof(buf));
}

static void append_rival(void)
{
    char buf[100];

    memset(buf, 'B', sizeof(buf));
    shared[1] = (char)write(open("/t/w", O_WRONLY | O_APPEND), buf, sizeof(buf));
}

static void append(int off)
{
    char text[120], buf[300];
    int early, fd, i, n, a = 0, b = 0;

    what = "two appends";
    fd = made("/t/w", "x", 0);
    early = meet(off, 2, 1, append_held, append_rival);
    n = (int)read(fd, buf, sizeof(buf));
    for (i = 0; i < n; i++) {
        a += buf[i] == 'A';
        b += buf[i] == 'B';
    }
    snprintf(text, sizeof(text), "they wrote %d and %d, the file has %d and %d", shared[0],
             shared[1], a, b);
    verdict(off, early, a != 100 || b != 100, text);
    close(fd);
    unlink("/t/w");
}

static void grow_held(void)
{
    shared[0] = (char)pwrite(open("/t/w", O_WRONLY), "AAAA", 4, 0);
}

static void grow_rival(void)
{
    shared[1] = (char)pwrite(open("/t/w", O_WRONLY), "BBBB", 4, 8000);
}

static void grow(int off)
{
    struct stat st;
    char text[120];
    int early, fd;

    what = "two writes that grow a file";
    fd = made("/t/w", "x", 0);
    early = meet(off, 7, 1, grow_held, grow_rival);
    fstat(fd, &st);
    snprintf(text, sizeof(text), "they wrote %d and %d, the size is %ld", shared[0], shared[1],
             (long)st.st_size);
    verdict(off, early, st.st_size != 8004, text);
    close(fd);
    unlink("/t/w");
}

/* ---- a truncation beside a mapping ---- */

static char *map;

static void past(int sig)
{
    (void)sig;
    shared[0] = 'S';
    _exit(0);
}

/* What the mapping shows once the cut is done must be the file's page. */
static void both_done(void)
{
    while (!((volatile char *)shared)[4000]) {
    }
    shared[0] = map[4097];
    map[4096] = 'M';
}

static void store_held(void)
{
    signal(SIGBUS, past);
    map[4096] = 'm';
    both_done();
}

static void load_held(void)
{
    signal(SIGBUS, past);
    (void)*(volatile char *)(map + 4096);
    both_done();
}

static void cut_rival(void)
{
    int fd = open("/t/m", O_RDWR);

    shared[1] = answer(ftruncate(fd, 0));
    shared[1] |= answer(ftruncate(fd, 8192));
}

static void cut_only_rival(void)
{
    shared[1] = answer(truncate("/t/m", 4096));
}

static void cut(int off, int store)
{
    char text[120], now = '?';
    int early, fd;

    what = store ? "a store's fault and a cut" : "a load's fault and a cut";
    fd = made("/t/m", "A", 8192);
    map = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    early = meet(off, store ? 3 : 4, 1, store ? store_held : load_held, cut_rival);
    pread(fd, &now, 1, 4096);
    snprintf(text, sizeof(text), "the mapping read %d of the grown page, its store is %d in the file",
             shared[0], now);
    verdict(off, early, shared[0] != 0 || now != 'M', text);
    munmap(map, 8192);
    close(fd);
    unlink("/t/m");
}

static void end_race(int off)
{
    struct stat st;
    char text[120];
    int early, fd;

    what = "a new page and a cut";
    fd = made("/t/m", "A", 4096);
    ftruncate(fd, 8192);
    map = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    early = meet(off, 5, 1, store_held, cut_only_rival);
    fstat(fd, &st);
    snprintf(text, sizeof(text), "the store %s, the file has %ld bytes and %ld blocks",
             shared[0] == 'S' ? "raised SIGBUS" : "went through", (long)st.st_size,
             (long)st.st_blocks);
    verdict(off, early, st.st_blocks != 8 || shared[0] != 'S', text);
    munmap(map, 8192);
    close(fd);
    unlink("/t/m");
}

/* ---- a seal beside a write, and beside a mapping ---- */

static int sealed;

static void write_held(void)
{
    shared[0] = answer(pwrite(sealed, "W", 1, 0));
}

static void map_held(void)
{
    char *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, sealed, 0);

    shared[0] = answer(m == MAP_FAILED ? -1 : 0);
    if (m != MAP_FAILED) {
        *m = 'W';
    }
}

static void seal_rival(void)
{
    char path[32];
    int fd;

    snprintf(path, sizeof(path), "/proc/self/fd/%d", sealed);
    fd = open(path, O_RDWR); /* its own description, whose lock the write has not */
    shared[1] = answer(fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE));
    pread(fd, shared + 2, 1, 0);
}

static void seal(int off, int maps)
{
    char text[120], now = '?';
    int early;

    what = maps ? "a seal and a mapping" : "a seal and a write";
    sealed = memfd_create("s", MFD_ALLOW_SEALING);
    pwrite(sealed, "A", 1, 0);
    early = meet(off, maps ? 6 : 2, 1, maps ? map_held : write_held, seal_rival);
    pread(sealed, &now, 1, 0);
    snprintf(text, sizeof(text), "the %s answered %d, the seal %d; the file had %c then, %c now",
             maps ? "mapping" : "write", shared[0], shared[1], shared[2], now);
    verdict(off, early, shared[1] == 0 && shared[2] != now, text);
    close(sealed);
}

/* ---- two writes for the last page of a mount ---- */

static void quota_held(void)
{
    shared[0] = answer(pwrite(open("/q/b", O_RDWR), "b", 1, 0));
}

static void quota_rival(void)
{
    shared[1] = answer(pwrite(open("/q/c", O_RDWR), "c", 1, 0));
}

static void quota(int off)
{
    char text[120];
    struct stat a, b, c;
    int early;

    what = "two writes, one page left";
    mkdir("/q", 0755);
    mount("q", "/q", "tmpfs", 0, "size=8k");
    close(made("/q/a", "a", 4096));
    close(made("/q/b", "b", 0));
    close(made("/q/c", "c", 0));
    early = meet(off, 8, 1, quota_held, quota_rival);
    stat("/q/a", &a);
    stat("/q/b", &b);
    stat("/q/c", &c);
    snprintf(text, sizeof(text), "they answered %d and %d, the mount of 2 pages has %ld", shared[0],
             shared[1], (long)(a.st_blocks + b.st_blocks + c.st_blocks) / 8);
    verdict(off, early, a.st_blocks + b.st_blocks + c.st_blocks > 16, text);
    umount("/q");
}

int main(void)
{
    int on;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mkdir("/t", 0755);
    if (mount("t", "/t", "tmpfs", 0, NULL) != 0) {
        printf("races: tmpfs: %s\n", strerror(errno));
    }
    shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    memset(shared, 0, 4096);
    for (on = 0; on < 2; on++) { /* first off, then on */
        create(on ? 0 : DIRS, 0);
        create(on ? 0 : DIRS, 1);
        append(on ? 0 : FILES);
        grow(on ? 0 : FILES);
        cut(on ? 0 : ZAPS, 1);
        cut(on ? 0 : ZAPS, 0);
        end_race(on ? 0 : SIZE);
        seal(on ? 0 : FILES, 0);
        seal(on ? 0 : SEAL, 1);
        quota(on ? 0 : QUOTA);
    }
    printf("races: %d rows, %d not met, %d wrong with the protections, %d without\n", met, unmet,
           faults[0], faults[1]);
    printf("races: end\n");
    reboot(RB_POWER_OFF);
    return 0;
}
