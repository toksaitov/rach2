/*
 * races: each race of reclaim, of the choice of a victim and of the calls on
 * memory without the big lock, forced with its protection off or on, on a
 * kernel with the holds of hold.py and four processors. The argument is a
 * race's number and 1 for the protection off, as "3,1", or "0" for every race
 * with it on. /dev/disk0 is an empty ext2 disk and /dev/disk1 one to swap to.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/swap.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { ARM = 1, SEE, GO };
enum { OOM = 10, OOM_ENDED, OOM_KILLS, ENROL, WALK, LEAVE, COUNT, COUNTED };
enum { LATE = 20, LATE_END, LATE_COUNT, LATE_UNMAP };
enum { TAKE = 30, PUT, ANON_ON, ROWS = 40 };

#define PAGE  4096
#define PAGES 8

static volatile char *done, *ready, *over, *leave; /* of a page all processes share */
static volatile long *found;                       /* what each side found, there too */
static int faults, unmet;
static void (*after)(void); /* the rival's last look, once the held call ended */

/** The holds' command `cmd`. */
static long ctl(int cmd, long a, long b)
{
    return prctl(0x52414346, (long)cmd, a, b);
}

/** Sleep for a millisecond. */
static void nap(void)
{
    struct timespec ms = {0, 1000000};

    nanosleep(&ms, NULL);
}

/** Run on processor `cpu` alone from here on. */
static void on(int cpu)
{
    cpu_set_t s;

    CPU_ZERO(&s);
    CPU_SET(cpu, &s);
    if (sched_setaffinity(0, sizeof(s), &s) != 0) {
        printf("races: processor %d: %s\n", cpu, strerror(errno));
    }
}

/** Run `held`, whose call stops at the first visit of `spot` with the
 * protections `off` left out, on processor 0, and `rival` on processor 1 once
 * the call stands there. 1 when the rival's calls ended before the held call
 * went on, 0 when they waited, -1 when the call never came to the spot. */
static int meet(int off, int spot, void (*held)(void), void (*rival)(void))
{
    pid_t a, b;
    int st, early;

    *done = *ready = *over = 0;
    ctl(ARM, off, 0);
    fflush(stdout);
    b = fork();
    if (b == 0) {
        on(1);
        *ready = 1;
        while (ctl(SEE, 0, 0) != 1) {
            if (*over) {
                _exit(0);
            }
        }
        rival();
        *done = ctl(SEE, 0, 0) == 1 ? 1 : 2;
        while (!*over) {
            nap();
        }
        if (after) {
            after();
        }
        _exit(0);
    }
    while (!*ready) {
        nap();
    }
    a = fork();
    if (a == 0) {
        on(0);
        ctl(ARM, off, spot);
        held();
        _exit(0);
    }
    while (ctl(SEE, 0, 0) != 1) {
        if (waitpid(a, &st, WNOHANG) == a) {
            *over = 1;
            waitpid(b, &st, 0);
            return -1;
        }
    }
    while (ctl(SEE, 0, 0) == 1 && !*done) {
    }
    ctl(GO, 0, 0);
    waitpid(a, &st, 0);
    while (!*done) {
        nap();
    }
    early = *done == 1;
    *over = 1;
    waitpid(b, &st, 0);
    return early;
}

/** Print the outcome of the race `what`. */
static void verdict(const char *what, int off, int early, long wrong, const char *text)
{
    printf("races: %-42s protection %-3s the other %-7s %-5s %ld %s\n", what, off ? "off" : "on",
           early < 0 ? "-" : early ? "went on" : "waited",
           early < 0 ? "UNMET" : wrong ? "WRONG" : "right", wrong, text);
    fflush(stdout);
    faults += wrong != 0;
    unmet += early < 0;
}

/** A process that a choice of a victim takes before one with a lower `adj`,
 * and that ends by itself once `*leave` is set. */
static pid_t victim(const char *adj)
{
    pid_t p;

    *leave = 0;
    fflush(stdout);
    p = fork();
    if (p == 0) {
        int fd = open("/proc/self/oom_score_adj", O_WRONLY);

        if (fd < 0 || write(fd, adj, strlen(adj)) < 0) {
            printf("races: oom_score_adj: %s\n", strerror(errno));
        }
        close(fd);
        found[7]++;
        while (!*leave) {
            nap();
        }
        _exit(0);
    }
    while (found[7] == 0) {
        nap();
    }
    found[7] = 0;
    return p;
}

/** Choose and end a victim, as a fault that finds no memory does. */
static void choose(void)
{
    found[0] = ctl(OOM, 0, 0);
}

static void choose_too(void)
{
    found[1] = ctl(OOM, 0, 0);
}

static pid_t first;

/** Have the victim end by itself, and wait until its space has gone. */
static void end_victim(void)
{
    char path[32];
    FILE *f;
    int state = 'R';

    *leave = 1;
    sprintf(path, "/proc/%d/stat", (int)first);
    while (state != 'Z' && ctl(SEE, 0, 0) == 1 && (f = fopen(path, "r")) != NULL) {
        if (fscanf(f, "%*d %*s %c", (char *)&state) != 1) {
            state = 'Z';
        }
        fclose(f);
    }
}

static void word_race(int off)
{
    int early, st;

    first = victim("1000");
    early = meet(off, 1, choose, end_victim);
    waitpid(first, &st, 0);
    verdict("a victim that ends as it is chosen", off, early, ctl(OOM_ENDED, 0, 0),
            "spaces that every later choice waits for");
}

static void second_race(int off)
{
    pid_t next;
    int early, st;

    first = victim("1000");
    next = victim("900");
    early = meet(off, 2, choose, choose_too);
    waitpid(first, &st, 0);
    nap();
    nap();
    verdict("a choice right after another", off, early, waitpid(next, &st, WNOHANG) == next,
            "victims beside the first");
    *leave = 1;
}

static void twice_race(int off)
{
    long before = ctl(OOM_KILLS, 0, 0);
    int early, st;

    first = victim("1000");
    early = meet(off, 3, choose, choose_too);
    waitpid(first, &st, 0);
    verdict("two choices at once", off, early, ctl(OOM_KILLS, 0, 0) - before - 1,
            "choices of a victim already chosen");
}

/* ---- 4: a shrinker unregistered during a call of it ---- */

static void walk(void)
{
    ctl(WALK, 0, 0);
}

static void unregister(void)
{
    found[0] = ctl(LEAVE, 0, 0);
}

static void shrinker_race(int off)
{
    int early;

    ctl(ENROL, 0, 0);
    early = meet(off, 4, walk, unregister);
    verdict("a shrinker unregistered in its call", off, early, found[0],
            "calls that went on after the unregister");
}

/* ---- 5 and 6: flushes that reclaim owes ---- */

static void late_first(void)
{
    ctl(LATE, 0, 0);
}

static void late_second(void)
{
    ctl(LATE, 1, 0);
}

static void late_look(void)
{
    ctl(LATE_END, 1, 0);
    found[0] = ctl(LATE_COUNT, 0, 0) == 0;
    ctl(LATE_END, 0, 0);
}

static void late_race(int off)
{
    int early;

    after = late_look;
    early = meet(off, 5, late_first, late_second);
    after = NULL;
    verdict("two batches that owe a flush", off, early, found[0],
            "batches with a flush to make and none counted");
}

/** Pages of a mapping of no file, each written. */
static char *pages(int n)
{
    char *p =
        mmap(NULL, (size_t)n * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int i;

    if (p == MAP_FAILED) {
        printf("races: mmap: %s\n", strerror(errno));
        _exit(1);
    }
    madvise(p, (size_t)n * PAGE, MADV_NOHUGEPAGE);
    for (i = 0; i < n; i++) {
        p[(size_t)i * PAGE] = 1;
    }
    return p;
}

static void unmap_read(void)
{
    char *p = pages(1);

    found[0] = ctl(LATE_UNMAP, (long)p, 0);
}

static void owe_end(void)
{
    ctl(LATE_END, 1, 0);
}

static void owed_race(int off)
{
    int early;

    after = owe_end;
    early = meet(off, 6, unmap_read, late_second);
    after = NULL;
    verdict("a take by reclaim during an unmap", off, early, found[0],
            "unmaps that answered with the flush not made");
}

/* ---- 7 and 8: a count, and the end of a page list ---- */

static void count(void)
{
    ctl(COUNT, 0, 0);
}

static void count_race(int off)
{
    int early = meet(off, 7, count, count);

    verdict("a 64-bit count by two", off, early, 2 - ctl(COUNTED, 0, 0), "counts lost");
}

static void take_a(void)
{
    found[0] = ctl(TAKE, 0, 0);
}

static void take_b(void)
{
    found[1] = ctl(TAKE, 0, 0);
}

static void scan_race(int off)
{
    int early;

    (void)pages(64);
    early = meet(off, 8, take_a, take_b);
    verdict("two scans at the end of one list", off, early, found[0] == found[1],
            "pages that both scans took");
    if (!off) {
        ctl(PUT, found[0], 0);
        ctl(PUT, found[1], 0);
    }
}

/* ---- 9 and 10: a file cut beside a fork, and two files cut at once ---- */

static int file[2];
static char *map[2];
static sigjmp_buf bus;

static void on_bus(int sig)
{
    (void)sig;
    siglongjmp(bus, 1);
}

/** Whether the page at `p` can still be read. */
static int readable(const volatile char *p)
{
    signal(SIGBUS, on_bus);
    if (sigsetjmp(bus, 1) != 0) {
        return 0;
    }
    return p[0] != 0;
}

/** Two files of a page, each mapped private with a page of the process's own. */
static void open_files(void)
{
    static const char *const name[2] = {"/mnt/a", "/mnt/b"};
    int i;

    for (i = 0; i < 2; i++) {
        file[i] = open(name[i], O_CREAT | O_RDWR | O_TRUNC, 0600);
        if (file[i] < 0 || ftruncate(file[i], PAGE) != 0) {
            printf("races: %s: %s\n", name[i], strerror(errno));
            _exit(1);
        }
        map[i] = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE, file[i], 0);
        if (map[i] == MAP_FAILED) {
            printf("races: %s: %s\n", name[i], strerror(errno));
            _exit(1);
        }
        map[i][0] = 7;
    }
}

static void cut_first(void)
{
    if (ftruncate(file[0], 0) != 0) {
        printf("races: ftruncate: %s\n", strerror(errno));
    }
}

static void cut_second(void)
{
    if (ftruncate(file[1], 0) != 0) {
        printf("races: ftruncate: %s\n", strerror(errno));
    }
}

/** Fork, and have the child look once the file is cut. */
static void fork_held(void)
{
    pid_t p = fork();
    int st;

    if (p == 0) {
        while (!*done) {
            nap();
        }
        found[0] = readable(map[0]);
        _exit(0);
    }
    waitpid(p, &st, 0);
}

static void fork_race(int off)
{
    int early;

    open_files();
    early = meet(off, 9, fork_held, cut_first);
    verdict("a file cut beside a fork", off, early, found[0], "pages past its end the child has");
}

static void walks_race(int off)
{
    int early;

    open_files();
    early = meet(off, 10, cut_first, cut_second);
    verdict("two files cut at once", off, early, readable(map[0]) + readable(map[1]),
            "pages past an end still mapped");
}

/* ---- 11: a row of /proc/swaps beside swapoff ---- */

static void read_rows(void)
{
    found[0] = ctl(ROWS, 0, 0);
}

static void swap_off(void)
{
    if (swapoff("/dev/disk1") != 0) {
        printf("races: swapoff: %s\n", strerror(errno));
    }
}

static void row_race(int off)
{
    int early;

    if (swapon("/dev/disk1", 0) != 0) {
        printf("races: swapon: %s\n", strerror(errno));
    }
    early = meet(off, 11, read_rows, swap_off);
    verdict("a row of /proc/swaps beside swapoff", off, early, found[0], "rows with no name");
}

/* ---- 12: two processes give a file's pages a policy ---- */

static char *common;

static void bind_page(int page)
{
    unsigned long nodes = 1;

    if (syscall(SYS_mbind, common + page * PAGE, PAGE, 2, &nodes, 2, 0) != 0) {
        printf("races: mbind: %s\n", strerror(errno));
    }
}

static void bind_a(void)
{
    bind_page(2);
}

static void bind_b(void)
{
    bind_page(5);
}

static int policy_of(int page)
{
    int mode = -1;

    syscall(SYS_get_mempolicy, &mode, NULL, 0, common + page * PAGE, 2);
    return mode;
}

static void policy_race(int off)
{
    int early;

    common = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    early = meet(off, 12, bind_a, bind_b);
    verdict("two policies of one file", off, early, (policy_of(2) != 2) + (policy_of(5) != 2),
            "policies lost");
}

/* ---- 13: an area goes on while the last other one goes off ---- */

static void swap_on_file(void)
{
    if (swapon("/mnt/area", 0) != 0) {
        printf("races: swapon of a file: %s\n", strerror(errno));
    }
}

/** Write a file of 256 pages with the header of a swap area. */
static void area_file(void)
{
    static char page[PAGE];
    int fd = open("/mnt/area", O_RDWR | O_CREAT | O_TRUNC, 0600), i;
    unsigned int *head = (unsigned int *)(void *)(page + 1024);

    head[0] = 1;
    head[1] = 255;
    memcpy(page + PAGE - 10, "SWAPSPACE2", 10);
    for (i = 0; i < 256; i++) {
        if (write(fd, page, PAGE) != PAGE) {
            printf("races: /mnt/area: %s\n", strerror(errno));
        }
        memset(page, 0, PAGE);
    }
    fsync(fd);
    close(fd);
}

static void areas_race(int off)
{
    int early;

    area_file();
    if (swapon("/dev/disk1", 0) != 0) {
        printf("races: swapon: %s\n", strerror(errno));
    }
    early = meet(off, 13, swap_off, swap_on_file);
    verdict("a swapon beside the last area's swapoff", off, early, ctl(ANON_ON, 0, 0) != 1,
            "area on and never written");
    if (swapoff("/mnt/area") != 0) {
        printf("races: swapoff of a file: %s\n", strerror(errno));
    }
}

int main(int argc, char **argv)
{
    static void (*const race[])(int) = {word_race,   second_race, twice_race, shrinker_race,
                                        late_race,   owed_race,   count_race, scan_race,
                                        fork_race,   walks_race,  row_race,   policy_race,
                                        areas_race};
    int which = argc > 1 ? atoi(argv[1]) : 0, off, i, k, fd;
    char *shared;

    setvbuf(stdout, NULL, _IOLBF, 0);
    off = argc > 1 && strchr(argv[1], ',') && atoi(strchr(argv[1], ',') + 1);
    shared = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    found = (long *)(void *)shared;
    done = shared + 4000;
    ready = shared + 4001;
    over = shared + 4002;
    leave = shared + 4003;
    fd = open("/proc/self/oom_score_adj", O_WRONLY);
    if (fd < 0 || write(fd, "-1000", 5) != 5) {
        printf("races: oom_score_adj: %s\n", strerror(errno));
    }
    close(fd);
    if (mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0) {
        printf("races: /mnt: %s\n", strerror(errno));
    }
    on(3);
    for (i = 0; i < 13; i++) {
        if (which == 0 || which == i + 1) {
            for (k = 0; k < 8; k++) {
                found[k] = 0;
            }
            race[i](off ? 1 << i : 0);
        }
    }
    printf("races: end: %d wrong, %d not met\n", faults, unmet);
    return 0;
}
