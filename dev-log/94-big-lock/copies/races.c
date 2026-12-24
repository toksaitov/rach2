/*
 * races: each race of the calls that copy, close a range, count cached pages
 * and give advice, forced once with its protection off and once with it, on a
 * kernel with the holds of hold.py. Run as init with an empty ext2 as second
 * disk; powers off.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { ENTRY = 1, COPY = 2, JUDGE = 4, NODE = 8, LEAF = 16, REGION = 32, RING = 64, WORD = 128 };

#ifdef __i386__
#define ADVISE(fd, a) syscall(272, fd, 0, 0, 0, 0, a)
#define SETRESUID     SYS_setresuid32
#else
#define ADVISE(fd, a) syscall(221, fd, 0l, 0l, a)
#define SETRESUID     SYS_setresuid
#endif
#define CACHESTAT 451

static const char *what;
static int faults[2], met;
static volatile int ready, done, over;
static volatile long answer, other, stale;
static int fd, to, pipes[2];
static char *page;
static unsigned long long counts[5];
static char buf[1 << 16], stacks[2][1 << 16] __attribute__((aligned(16)));
static void (*held_call)(void), (*rival_call)(void);
static int arm_off, arm_spot, arm_nth;

static long ctl(int cmd, int off, int spot, int nth)
{
    return prctl(0x52414346, cmd, off, spot, nth);
}

static void ms(int n)
{
    struct timespec t = {n / 1000, n % 1000 * 1000000L};

    nanosleep(&t, NULL);
}

static int held_main(void *arg)
{
    (void)arg;
    ctl(1, arm_off, arm_spot, arm_nth);
    held_call();
    return 0;
}

static int rival_main(void *arg)
{
    (void)arg;
    ready = 1;
    while (ctl(2, 0, 0, 0) == 0) {
        if (over) {
            return 0;
        }
    }
    rival_call();
    done = ctl(2, 0, 0, 0) == 1 ? 1 : 2; /* 2 when the hold had ended */
    return 0;
}

/* Run `held`, which stops at the `nth` visit of `spot`, and `rival`, a process
 * made before, once it stands there; the two share memory and descriptors with
 * this one. Say whether the rival's calls ended before the held call went on: 1,
 * or 0 when they waited, or -1 when the held call never came to the spot.
 * Nothing here enters the kernel but by the switch while the spot is held,
 * since the held call may have the big lock. */
static int meet(int off, int spot, int nth, void (*held)(void), void (*rival)(void))
{
    int flags = CLONE_VM | CLONE_FILES | SIGCHLD, st;
    pid_t a, b;

    ready = done = over = 0;
    answer = other = -1;
    held_call = held;
    rival_call = rival;
    arm_off = off;
    arm_spot = spot;
    arm_nth = nth;
    ctl(1, off, 0, 0);
    b = clone(rival_main, stacks[0] + sizeof(stacks[0]), flags, NULL);
    while (!ready) {
        ms(1);
    }
    a = clone(held_main, stacks[1] + sizeof(stacks[1]), flags, NULL);
    while (ctl(2, 0, 0, 0) == 0 && waitpid(a, &st, WNOHANG) != a) {
        __asm__ volatile("pause");
    }
    if (ctl(2, 0, 0, 0) == 0) {
        over = 1;
        waitpid(b, &st, 0);
        return -1;
    }
    while (ctl(2, 0, 0, 0) == 1 && !done) {
    }
    ctl(3, 0, 0, 0);
    waitpid(a, &st, 0);
    waitpid(b, &st, 0);
    stale = ctl(4, 0, 0, 0);
    ctl(1, 0, 0, 0);
    return done == 1;
}

static void verdict(int off, int early, int wrong, const char *text)
{
    printf("races: %-32s protection %-3s the other call %-8s %-5s %s\n", what, off ? "off" : "on",
           early < 0 ? "-"
           : early   ? "went on"
                     : "waited",
           early < 0 ? "UNMET"
           : wrong   ? "WRONG"
                     : "right",
           text);
    faults[off != 0] += wrong || early < 0;
    met++;
}

static int file(const char *path, int size, int byte)
{
    int f = open(path, O_CREAT | O_RDWR | O_TRUNC, 0600), n;

    memset(buf, byte, sizeof(buf));
    for (; f >= 0 && size > 0; size -= n) {
        n = write(f, buf, size < (int)sizeof(buf) ? size : (int)sizeof(buf));
        if (n <= 0) {
            break;
        }
    }
    if (f < 0 || size > 0) {
        printf("races: %s: %s\n", path, strerror(errno));
    }
    return f;
}

/* ---- close_range beside a close of an entry that dup2 made ---- */

static void range_held(void)
{
    answer = syscall(SYS_close_range, 40, 40, 4);
}

static void range_rival(void)
{
    other = close(40);
}

static void range(int off)
{
    char text[100];
    int early, i;

    what = "close_range and a close";
    fd = open("/", O_RDONLY | O_DIRECTORY);
    for (i = 0; i < 3; i++) {
        dup2(fd, 40);
    }
    early = meet(off, 1, 1, range_held, range_rival);
    snprintf(text, sizeof(text), "the entry was freed under the call %ld times", stale);
    verdict(off, early, stale != 0, text);
    close(40);
    close(fd);
}

/* ---- a copy, and a count's judgement, beside a write that moves the file ---- */

static int mover;

/* Files that fill the small holes, the file `mover` of 100 bytes, and one behind
 * it, so that the next growth must move it. */
static void pack(void)
{
    char name[32];
    int i;

    for (i = 0; i < 64; i++) {
        snprintf(name, sizeof(name), "/k/p%d", i);
        close(file(name, 100, 'p'));
        snprintf(name, sizeof(name), "/k/q%d", i);
        unlink(name);
    }
    unlink("/k/a");
    unlink("/k/b");
    mover = file("/k/a", 100, 'a');
    close(file("/k/b", 100, 'b'));
}

/* Move the file, and put files of 10 bytes of user 1000 where it was. */
static void move(void)
{
    static char big[5000];
    char name[32];
    int i, f;

    other = pwrite(mover, big, sizeof(big), 100);
    for (i = 0; i < 4; i++) {
        snprintf(name, sizeof(name), "/k/q%d", i);
        f = open(name, O_CREAT | O_RDWR, 0600);
        write(f, "0123456789", 10);
        fchown(f, 1000, 1000);
        close(f);
    }
}

static void copy_held(void)
{
    long long at = 0, there = 0;

    answer = syscall(SYS_copy_file_range, mover, &at, to, &there, 9000l, 0);
}

static void copy(int off)
{
    char text[100], back[8] = "";
    int early;

    what = "copy and a write that moves";
    pack();
    to = open("/t/copy", O_CREAT | O_RDWR | O_TRUNC, 0600);
    early = meet(off, 2, 2, copy_held, move);
    pread(to, back, 1, 0);
    snprintf(text, sizeof(text), "copied %ld bytes of '%s', the file had 100 and then 5100", answer,
             back);
    verdict(off, early, answer != 100 && answer != 5100, text);
    close(to);
    close(mover);
}

static void judge_held(void)
{
    unsigned long long span[2] = {0, 0};

    if (syscall(SETRESUID, 1000, 1000, 1000) != 0) {
        printf("races: setresuid: %s\n", strerror(errno));
    }
    answer = syscall(CACHESTAT, to, span, counts, 0) == 0 ? 0 : errno;
}

static void judge(int off)
{
    char text[100];
    int early;

    what = "cachestat and a write that moves";
    pack();
    to = open("/k/a", O_RDONLY);
    early = meet(off, 3, 1, judge_held, move);
    snprintf(text, sizeof(text), "user 1000 asked of root's file of mode 600: %s",
             answer == 0 ? "allowed" : strerror((int)answer));
    verdict(off, early, answer != EPERM, text);
    close(to);
    close(mover);
}

/* ---- the counts beside a truncation ---- */

static void count_held(void)
{
    unsigned long long span[2] = {0, 0};

    answer = syscall(CACHESTAT, fd, span, counts, 0) == 0 ? (long)counts[0] : -errno;
}

static void cut_rival(void)
{
    other = ftruncate(fd, 0);
    if (to >= 0) {
        close(file("/e/zeros", 6 << 20, 0)); /* takes the blocks the file had */
    }
}

static void count(int off, int disk)
{
    char text[100];
    int early;

    what = disk ? "cachestat, ext2 and a cut" : "cachestat, tmpfs and a cut";
    unlink("/e/zeros");
    fd = file(disk ? "/e/c" : "/t/c", 40 * 4096, 'c');
    to = disk ? 0 : -1;
    early = meet(off, disk ? 4 : 5, 1, count_held, cut_rival);
    snprintf(text, sizeof(text), "counted %ld pages of 40 and then 0, a leaf gone %ld times", answer,
             stale);
    verdict(off, early, (answer != 40 && answer != 0) || stale, text);
    close(fd);
}

/* ---- vmsplice beside a munmap and beside another ---- */

static void take_held(void)
{
    struct iovec v = {page, 100};

    answer = syscall(SYS_vmsplice, pipes[1], &v, 1l, 0) < 0 ? -errno : 100;
}

static void unmap_rival(void)
{
    other = munmap(page, 4096);
}

static void region(int off)
{
    char text[100];
    int early;

    what = "vmsplice and a munmap";
    page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    page[0] = 1;
    pipe(pipes);
    early = meet(off, 6, 1, take_held, unmap_rival);
    snprintf(text, sizeof(text), "vmsplice gave %ld, the region was gone under it %ld times", answer,
             stale);
    verdict(off, early, stale != 0, text);
    close(pipes[0]);
    close(pipes[1]);
}

static void ring_rival(void)
{
    static char mine[100];
    struct iovec v = {mine, 100};

    memset(mine, 'B', sizeof(mine));
    other = syscall(SYS_vmsplice, pipes[1], &v, 1l, 0);
}

static void ring(int off)
{
    char text[100], got[300];
    int early, i, a = 0, b = 0;

    what = "vmsplice and a vmsplice";
    page = buf;
    memset(buf, 'A', 100);
    pipe2(pipes, O_NONBLOCK);
    early = meet(off, 7, 1, take_held, ring_rival);
    memset(got, 0, sizeof(got));
    for (i = 0; i < 2; i++) {
        read(pipes[0], got + 100 * i, 100);
    }
    for (i = 0; i < 200; i++) {
        a += got[i] == 'A';
        b += got[i] == 'B';
    }
    snprintf(text, sizeof(text), "100 of A and 100 of B gave %d and %d", a, b);
    verdict(off, early, a != 100 || b != 100, text);
    close(pipes[0]);
    close(pipes[1]);
}

/* ---- a read beside advice and a count through the same descriptor ---- */

static void read_held(void)
{
    answer = read(fd, buf, 8192);
}

static void advice_rival(void)
{
    unsigned long long span[2] = {0, 0};

    other = ADVISE(fd, POSIX_FADV_NORMAL);
    other |= syscall(CACHESTAT, fd, span, counts, 0);
}

static void word(int off)
{
    char text[100];
    int early;

    what = "read, advice and cachestat";
    fd = file("/e/r", 1 << 20, 'r');
    fsync(fd);
    ADVISE(fd, POSIX_FADV_DONTNEED);
    ADVISE(fd, POSIX_FADV_SEQUENTIAL);
    lseek(fd, 0, SEEK_SET);
    early = meet(off, 8, 1, read_held, advice_rival);
    snprintf(text, sizeof(text), "read %ld, the calls %ld, a window of 0 pages %ld times", answer,
             other, stale);
    verdict(off, early, stale != 0 || answer != 8192 || other != 0, text);
    close(fd);
}

int main(void)
{
    int i;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/e", 0755);
    mkdir("/k", 0755);
    mkdir("/t", 0755);
    if (mount("/dev/disk0", "/e", "ext2", 0, "") != 0 || mount("t", "/t", "tmpfs", 0, "") != 0) {
        printf("races: mount: %s\n", strerror(errno));
    }
    for (i = 0; i < 2; i++) {
        int on = i; /* first off, then on */

        range(on ? 0 : ENTRY);
        copy(on ? 0 : COPY);
        judge(on ? 0 : JUDGE);
        count(on ? 0 : NODE, 1);
        count(on ? 0 : LEAF, 0);
        region(on ? 0 : REGION);
        ring(on ? 0 : RING);
        word(on ? 0 : WORD);
    }
    printf("races: %d rows, %d wrong with the protections, %d without\n", met, faults[0],
           faults[1]);
    printf("races: end\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
