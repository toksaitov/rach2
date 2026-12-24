/*
 * races: each race of the lists for each processor, forced with its protection
 * off or on, on a kernel with the holds of hold.py and four processors. The
 * argument is a race's number and 1 for the protection off, as "3,1", or "0"
 * for every race with it on. /dev/disk0 is an empty ext2 disk.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { LOCK = 1, CLAIM = 2, STATE = 4, DRAIN = 8, AGAIN = 16, MAPPED = 32 };
enum { ARM = 1, SEE, GO, EMPTY_FRAMES, EMPTY_PAGES, LAST, LAST_BESIDE, WRONG, LISTED };

#define PAGE 4096

static char *shared; /* what the processes tell each other, a page */
static long *found;  /* what the held call or the rival found, in it */
static int faults, unmet;
static void (*after)(void); /* the rival's last look, once the held call ended */

static long ctl(int cmd, long off, int spot, int nth)
{
    return prctl(0x52414346, (long)cmd, off, (long)spot, (long)nth);
}

/* Run on processor `cpu` alone from here on. */
static void on(int cpu)
{
    cpu_set_t s;

    CPU_ZERO(&s);
    CPU_SET(cpu, &s);
    if (sched_setaffinity(0, sizeof(s), &s) != 0) {
        printf("races: processor %d: %s\n", cpu, strerror(errno));
    }
}

/* `n` pages of a mapping of no file, not yet touched, each a frame of its own. */
static char *pages(int n)
{
    char *p = mmap(NULL, (size_t)n * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (p == MAP_FAILED) {
        printf("races: mmap: %s\n", strerror(errno));
        _exit(1);
    }
    madvise(p, (size_t)n * PAGE, MADV_NOHUGEPAGE);
    return p;
}

static void fill(char *p, int n, int byte)
{
    int i;

    for (i = 0; i < n; i++) {
        memset(p + (size_t)i * PAGE, byte, PAGE);
    }
}

/* Run `held`, whose call stops at the first visit of `spot`, on processor
 * `first`, and `rival`, a process that has run `prepare` before, once the call
 * stands there. Returns whether the rival's calls ended before the held call
 * went on: 1, or 0 when they waited, or -1 when the call never came to the
 * spot. */
static int meet(int off, int spot, int first, void (*held)(int off, int spot),
                void (*prepare)(void), void (*rival)(void))
{
    volatile char *done = shared + 4000, *ready = shared + 4001, *over = shared + 4002;
    struct timespec ms = {0, 1000000};
    pid_t a, b;
    int st, early;

    *done = *ready = *over = 0;
    ctl(ARM, off, 0, 0);
    fflush(stdout);
    b = fork();
    if (b == 0) {
        prepare();
        *ready = 1;
        while (ctl(SEE, 0, 0, 0) != 1) {
            if (*over) {
                _exit(0);
            }
        }
        rival();
        *done = ctl(SEE, 0, 0, 0) == 1 ? 1 : 2;
        while (!*over) {
            nanosleep(&ms, NULL);
        }
        if (after) {
            after();
        }
        _exit(0);
    }
    while (!*ready) {
        nanosleep(&ms, NULL);
    }
    a = fork();
    if (a == 0) {
        on(first);
        held(off, spot);
        _exit(0);
    }
    while (ctl(SEE, 0, 0, 0) != 1) {
        if (waitpid(a, &st, WNOHANG) == a) {
            *over = 1;
            waitpid(b, &st, 0);
            return -1;
        }
    }
    while (ctl(SEE, 0, 0, 0) == 1 && !*done) {
    }
    ctl(GO, 0, 0, 0);
    waitpid(a, &st, 0);
    while (!*done) {
        nanosleep(&ms, NULL);
    }
    early = *done == 1;
    *over = 1;
    waitpid(b, &st, 0);
    return early;
}

static void verdict(const char *what, int off, int early, long wrong, const char *text)
{
    printf("races: %-40s protection %-3s the other %-7s %-5s %ld %s\n", what, off ? "off" : "on",
           early < 0 ? "-" : early ? "went on" : "waited",
           early < 0 ? "UNMET" : wrong ? "WRONG" : "right", wrong, text);
    fflush(stdout);
    faults += wrong != 0;
    unmet += early < 0;
}

/* ---- 1: a list of free frames emptied beside an allocation from it ---- */

static char *taken;

static void take_held(int off, int spot)
{
    char *p = pages(64), *q = pages(1);

    q[0] = 1;
    ctl(ARM, off, spot, 1);
    fill(p, 64, 0x11);
}

static void take_ready(void)
{
    on(1);
    taken = pages(600);
}

/* Empty the lists and take what they held from the pool. */
static void empty_and_take(void)
{
    ctl(EMPTY_FRAMES, 0, 0, 0);
    fill(taken, 600, 0x55);
}

static void count_foreign(void)
{
    int i;

    for (i = 0; i < 600; i++) {
        found[0] += taken[(size_t)i * PAGE] != 0x55;
    }
}

static void drain_race(int off)
{
    int early;

    after = count_foreign;
    early = meet(off, 1, 0, take_held, take_ready, empty_and_take);
    after = NULL;
    verdict("a drain beside an allocation", off, early, found[0],
            "pages of one process that another wrote");
}

static void empty_frames(void)
{
    ctl(EMPTY_FRAMES, 0, 0, 0);
}

/* ---- 2: a batch settled as the last mapping of a page in it goes ---- */

static char *one;

/* A page touched on processor 0, whose batch has it alone, and the process on
 * processor 2. */
static void touched(void)
{
    on(0);
    one = pages(1);
    one[0] = 1;
    ctl(EMPTY_PAGES, 0, 0, 0);
    munmap(one, PAGE);
    one = pages(1);
    one[0] = 1;
    on(2);
}

static void unmap_one(void)
{
    munmap(one, PAGE);
}

static void settle_held(int off, int spot)
{
    ctl(ARM, off, spot, 1);
    ctl(EMPTY_PAGES, 0, 0, 0);
    found[0] = ctl(WRONG, 0, 0, 0); /* before anyone uses the frame again */
}

static void batch_race(int off)
{
    int early = meet(off, 2, 1, settle_held, touched, unmap_one);

    verdict("reclaim beside a page still in a batch", off, early, found[0],
            "frames the page lists have wrong");
}

/* ---- 3: a page freed on another processor than took it ---- */

static void far_race(int off)
{
    char *p, *q;
    int st;

    ctl(ARM, off, 0, 0);
    fflush(stdout);
    if (fork() == 0) {
        on(0);
        p = pages(32);
        q = pages(32);
        p[31 * PAGE] = q[31 * PAGE] = 1;
        ctl(EMPTY_PAGES, 0, 0, 0);
        fill(p, 8, 1);
        on(2);
        munmap(p, 8 * PAGE);
        fill(q, 8, 2);
        ctl(EMPTY_PAGES, 0, 0, 0);
        found[0] = ctl(WRONG, 0, 0, 0);
        _exit(0);
    }
    wait(&st);
    verdict("a page freed on another processor", off, 1, found[0], "frames the page lists have wrong");
}

/* ---- 4 and 5: the last free page while others lie in lists ---- */

/* Let the processes that made this one touch what the fork left them to copy,
 * since the calls below take all of memory for a moment. */
static void settled(void)
{
    struct timespec ms = {0, 20000000};

    nanosleep(&ms, NULL);
}

/* Leave frames on the list of processor 1. */
static void leave_frames(void)
{
    char *p = pages(400);

    on(1);
    fill(p, 400, 1);
    munmap(p, 400 * PAGE);
}

static void last_race(int off)
{
    int st;

    ctl(ARM, off, 0, 0);
    fflush(stdout);
    if (fork() == 0) {
        leave_frames();
        on(0);
        settled();
        found[0] = ctl(LAST, 0, 0, 0);
        _exit(0);
    }
    wait(&st);
    verdict("the last free page", off, 1, found[0], "frames on the lists as one was refused");
}

static void beside_held(int off, int spot)
{
    settled();
    ctl(ARM, off, spot, 1);
    found[0] = ctl(LAST_BESIDE, 0, 0, 0);
}

static void beside_race(int off)
{
    int early = meet(off, 5, 0, beside_held, leave_frames, empty_frames);

    verdict("the last free page beside another's drain", off, early, found[0],
            "frames in the pool as one was refused");
}

/* ---- 6: a page mapped again as its last mapping goes ---- */

static char *mine, *theirs;

static void see_theirs(void)
{
    on(2);
}

static void map_again(void)
{
    found[1] = theirs[0];
    ctl(EMPTY_PAGES, 0, 0, 0);
}

static void look_again(void)
{
    found[2] = ctl(LISTED, (long)theirs, 0, 0) == 0;
}

/* The page is mapped here alone, and on its list, until the held call. */
static void unmap_held(int off, int spot)
{
    found[1] = mine[0];
    ctl(EMPTY_PAGES, 0, 0, 0);
    ctl(ARM, off, spot, 1);
    munmap(mine, PAGE);
}

static void again_race(int off)
{
    int early, fd = open("/mnt/file", O_CREAT | O_RDWR | O_TRUNC, 0600);

    if (fd < 0 || ftruncate(fd, PAGE) != 0 || pwrite(fd, "7", 1, 0) != 1) {
        printf("races: /mnt/file: %s\n", strerror(errno));
        return;
    }
    fsync(fd);
    mine = mmap(NULL, PAGE, PROT_READ, MAP_SHARED, fd, 0);
    theirs = mmap(NULL, PAGE, PROT_READ, MAP_SHARED, fd, 0);
    after = look_again;
    early = meet(off, 6, 0, unmap_held, see_theirs, map_again);
    after = NULL;
    verdict("a page mapped again as it leaves", off, early, found[2], "mapped pages on no list");
    close(fd);
}

int main(int argc, char **argv)
{
    static void (*const race[])(int) = {drain_race, batch_race, far_race,
                                        last_race,  beside_race, again_race};
    static const int bits[] = {LOCK, CLAIM, STATE, DRAIN, AGAIN, MAPPED};
    int which = argc > 1 ? atoi(argv[1]) : 0, off, i;

    setvbuf(stdout, NULL, _IOLBF, 0);
    off = argc > 1 && strchr(argv[1], ',') && atoi(strchr(argv[1], ',') + 1);
    shared = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    found = (long *)(void *)shared;
    if (mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0) {
        printf("races: /mnt: %s\n", strerror(errno));
    }
    /* This process touches no new page while a race has taken all of memory. */
    if (mlockall(MCL_CURRENT) != 0) {
        printf("races: mlockall: %s\n", strerror(errno));
    }
    on(3);
    for (i = 0; i < 6; i++) {
        if (which == 0 || which == i + 1) {
            found[0] = found[1] = found[2] = 0;
            race[i](off ? bits[i] : 0);
        }
    }
    printf("races: end: %d wrong, %d not met\n", faults, unmet);
    return 0;
}
