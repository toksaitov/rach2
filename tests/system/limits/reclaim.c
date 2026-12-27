/*
 * Prove memory.high's throttle and reclaim, the reclaim of a mapped file's
 * pages at memory.high and memory.max, the work of a program with a few pages
 * left for files, mappings that bring their pages in at memory.max, the end of
 * a runaway read from the disk, the swap of a group at memory.max, its count
 * and its limits, its compressed pages, and memory.low's protection, as Linux's
 * cgroup v2 gives them, in a disposable RAM boot with swap off or on a
 * partition, and power off.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define CG   "/sys/fs/cgroup"
#define DATA "/data"
#define KIB  1024L
#define MIB  (1024L * 1024L)
#define PAGE 4096L

/* The disk: an ext2 partition for the files whose pages the groups read
 * into the cache, and a swap area, which the swap case turns on. */
#define FILES_DEV "/dev/disk0p1"
#define SWAP_DEV  "/dev/disk0p2"

/* memory.high of the throttled groups, and how far past it each grows: a
 * file read through, anonymous memory that swap can take, and anonymous
 * memory that, with no swap, only the throttle holds back. */
#define HIGH_MIB      8
#define HIGH_FILE_MIB 12
#define HIGH_SWAP_MIB 12
#define HIGH_RAM_KIB  (9 * 1024)

/* The slack a group reclaimed toward memory.high may stay above it: what a
 * charge batch and the pages a reclaim finds under writeback leave. */
#define HIGH_SLACK (1 * MIB)

/* The pages that the program short of them has left for files, fewer than one
 * reclaim at memory.max asks for, and the pages of the file it works on. */
#define FEW_LEFT  8
#define FEW_PAGES 1024

/* What each mapping takes that is to have its pages when the call returns. */
#define FILLED_MIB 4

/* With swap on, what a program in a group of memory.max HIGH_MIB takes, and the
 * memory.swap.max with which it does not fit. */
#define SWAP_NEED_MIB 16
#define SWAP_MAX_MIB  4

/* The memory.swap.high of a group of memory.max HIGH_MIB, what a program in it
 * takes, and the stall, in microseconds, after which it is judged. */
#define SWAP_HIGH_MIB 2
#define SLOW_NEED_MIB 24
#define SLOW_STALL    2000000

/* With swap on, what a program of pages that compress to half takes in a group
 * of memory.max HIGH_MIB, whose compressed pages then take a quarter of that at
 * least; the memory.zswap.max with which they may not; and what fits when none
 * may go to the disk. */
#define PACKED_MIB    24
#define ZSWAP_MAX_MIB 1
#define PACKED_FIT    12

/* The neighbour of the throttled groups: its file and anonymous memory. */
#define NEAR_MIB 4

/* memory.low of the protected group, and what it and its unprotected
 * neighbour each hold: a file read into the cache and anonymous memory. */
#define LOW_MIB      24
#define LOW_FILE_MIB 8
#define LOW_ANON_MIB 8

/* What the unprotected neighbour gives up before the protected group's
 * pages are judged, and the most the locked load may take. */
#define LOW_GIVEN (4 * MIB)
#define LOAD_MOST 160

/* A child of the check: its ID, the pipe process 1 writes it commands on,
 * and the one it answers on. */
struct kid {
    pid_t pid;
    int to, from;
};

/* Whether swap is on a partition, from reclaim=partition on the command
 * line. */
static int swapping;

/* The passes of the neighbour's loop, in memory shared with process 1. */
static volatile long *passes;

/** Print the first error and stop the machine. */
static void fail(const char *what)
{
    int error = errno;

    dprintf(2, "RECLAIM FAIL: %s: %s\n", what, strerror(error));
    if (getpid() == 1) {
        reboot(RB_POWER_OFF);
    }
    _exit(1);
}

/** End the check at its first unmet assertion. */
static void check(int ok, const char *what)
{
    if (!ok) {
        fail(what);
    }
}

/** Write a whole record to a control file. Return 0 or the negative errno. */
static int put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY);
    int rc = 0;

    if (fd < 0) {
        return -errno;
    }
    if (write(fd, text, strlen(text)) != (ssize_t)strlen(text)) {
        rc = -errno;
    }
    close(fd);
    return rc;
}

/** Read the file `name` of the group `grp`, "" for the root, into buf. */
static void get(const char *grp, const char *name, char *buf, size_t cap)
{
    char path[256];
    ssize_t n;
    int fd;

    snprintf(path, sizeof(path), CG "%s/%s", grp, name);
    fd = open(path, O_RDONLY);
    check(fd >= 0, path);
    n = read(fd, buf, cap - 1);
    check(n >= 0, path);
    buf[n] = 0;
    close(fd);
}

/** The number in the file `name` of the group `grp`, or after `key` in it
 * when key is given. */
static long long number(const char *grp, const char *name, const char *key)
{
    char buf[1024], *at = buf;

    get(grp, name, buf, sizeof(buf));
    if (key) {
        at = strstr(buf, key);
        check(at != NULL, key);
        at += strlen(key);
    }
    return strtoll(at, NULL, 10);
}

/** The group's memory.current. */
static long long current(const char *grp)
{
    return number(grp, "memory.current", NULL);
}

/** A count of the group's memory.events. */
static long long events(const char *grp, const char *key)
{
    return number(grp, "memory.events", key);
}

/** The total of the "some" line of the group's memory.pressure, the first
 * line, in microseconds of stall. */
static long long stalled(const char *grp)
{
    return number(grp, "memory.pressure", " total=");
}

/** Set the file `name` of the group `grp` to `value`. */
static void set(const char *grp, const char *name, const char *value)
{
    char path[256];

    snprintf(path, sizeof(path), CG "%s/%s", grp, name);
    check(put(path, value) == 0, path);
}

/** The count `key` of /proc/vmstat. */
static long long vmstat(const char *key)
{
    char buf[8192], *at;
    ssize_t n;
    int fd = open("/proc/vmstat", O_RDONLY);

    check(fd >= 0, "/proc/vmstat");
    n = read(fd, buf, sizeof(buf) - 1);
    check(n > 0, "/proc/vmstat");
    buf[n] = 0;
    close(fd);
    at = strstr(buf, key);
    check(at != NULL, key);
    return strtoll(at + strlen(key), NULL, 10);
}

/** MemAvailable in bytes, less a 64th for page tables and reverse maps,
 * or 0 on failure.
 * With swap on, the open group's anonymous pages can be taken too. */
static long load_budget(void)
{
    FILE *f = fopen("/proc/meminfo", "r");
    char line[128];
    long available = 0;

    if (!f) {
        return 0;
    }
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "MemAvailable: %ld kB", &available) == 1) {
            break;
        }
    }
    fclose(f);
    if (available <= 0) {
        return 0;
    }
    available = (available - available / 64) * KIB;
    if (swapping) {
        available += LOW_ANON_MIB * MIB;
    }
    return available < LOAD_MOST * MIB ? available : LOAD_MOST * MIB;
}

/** Send `c` down `fd`. */
static void say(int fd, char c)
{
    if (write(fd, &c, 1) != 1) {
        _exit(92);
    }
}

/** The next byte from `fd`, or 0 at its end. */
static char hear(int fd)
{
    char c;

    return read(fd, &c, 1) == 1 ? c : 0;
}

/** Fork a child into the group `grp` that runs fn with its two pipe ends
 * once it is there. */
static struct kid spawn(const char *grp, void (*fn)(int in, int out, long arg), long arg)
{
    int down[2], up[2];
    struct kid k;
    char procs[256], text[32];

    check(pipe(down) == 0 && pipe(up) == 0, "pipe");
    k.pid = fork();
    check(k.pid >= 0, "fork");
    if (k.pid == 0) {
        close(down[1]);
        close(up[0]);
        if (hear(down[0]) != 'g') {
            _exit(90);
        }
        fn(down[0], up[1], arg);
        _exit(0);
    }
    close(down[0]);
    close(up[1]);
    k.to = down[1];
    k.from = up[0];
    snprintf(procs, sizeof(procs), CG "%s/cgroup.procs", grp);
    snprintf(text, sizeof(text), "%d\n", (int)k.pid);
    check(put(procs, text) == 0, procs);
    say(k.to, 'g');
    return k;
}

/** Whether the child `k` lives. */
static int alive(const struct kid *k)
{
    int status;

    return waitpid(k->pid, &status, WNOHANG) == 0;
}

/** End the child `k` and reap it. */
static void retire(struct kid *k)
{
    int status;

    kill(k->pid, SIGKILL);
    check(waitpid(k->pid, &status, 0) == k->pid, "reap");
    close(k->to);
    close(k->from);
}

/** Wait until the group holds no process, then remove it. */
static void remove_group(const char *grp)
{
    char path[256], buf[256];

    for (;;) {
        get(grp, "cgroup.events", buf, sizeof(buf));
        if (strstr(buf, "populated 0")) {
            break;
        }
        usleep(10000);
    }
    snprintf(path, sizeof(path), CG "%s", grp);
    check(rmdir(path) == 0, path);
}

/** Make the group `grp` below the root. */
static void group(const char *grp)
{
    char path[256];

    snprintf(path, sizeof(path), CG "%s", grp);
    check(mkdir(path, 0755) == 0, path);
}

/** Write the file `name` of `mib` MiB on the data partition, its pages
 * numbered, and sync it, so that the reads below find clean pages to
 * cache. */
static void make_file(const char *name, long mib)
{
    static uint32_t block[16384];
    char path[128];
    long i, j;
    int fd;

    snprintf(path, sizeof(path), DATA "/%s", name);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    check(fd >= 0, path);
    for (i = 0; i < mib * MIB / (long)sizeof(block); i++) {
        for (j = 0; j < (long)(sizeof(block) / sizeof(block[0])); j++) {
            block[j] = (uint32_t)(i * 16 + j / 1024);
        }
        check(write(fd, block, sizeof(block)) == (ssize_t)sizeof(block), path);
    }
    check(fsync(fd) == 0, path);
    close(fd);
}

/** Read the file `name` through, a little at a time, so that its pages are
 * cached and charged to the reader's group and the reader keeps no copy. */
static void read_file(const char *name)
{
    static char buf[65536];
    char path[128];
    ssize_t n;
    int fd;

    snprintf(path, sizeof(path), DATA "/%s", name);
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        _exit(93);
    }
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
    }
    if (n < 0) {
        _exit(94);
    }
    close(fd);
}

/** Map `bytes` of new anonymous memory and write each page's number into
 * it. */
static uint32_t *touch(long bytes)
{
    uint32_t *p =
        mmap(NULL, (size_t)bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    long i;

    if (p == MAP_FAILED) {
        _exit(95);
    }
    for (i = 0; i < bytes / PAGE; i++) {
        p[i * (PAGE / 4)] = (uint32_t)i;
        p[i * (PAGE / 4) + 1] = ~(uint32_t)i;
    }
    return p;
}

/** Whether each page of `p` holds what `touch` wrote. */
static int intact(const uint32_t *p, long bytes)
{
    long i;

    for (i = 0; i < bytes / PAGE; i++) {
        if (p[i * (PAGE / 4)] != (uint32_t)i || p[i * (PAGE / 4) + 1] != ~(uint32_t)i) {
            return 0;
        }
    }
    return 1;
}

/** A throttled group's reader: read its file through, say so, and wait. */
static void file_reader(int in, int out, long unused)
{
    (void)unused;
    read_file("high");
    say(out, 'r');
    (void)hear(in);
}

/** A group's reader through a mapping: map the file "high" a MiB at a time and
 * read each page, twice over, while one page of it stays mapped, so that the
 * pages the window has left are the file's still and no entry maps them; say
 * so, and wait. */
static void window_reader(int in, int out, long unused)
{
    int fd = open(DATA "/high", O_RDONLY), pass;
    volatile uint32_t *p;
    long at, i;

    (void)unused;
    if (fd < 0 || mmap(NULL, PAGE, PROT_READ, MAP_SHARED, fd, 0) == MAP_FAILED) {
        _exit(93);
    }
    for (pass = 0; pass < 2; pass++) {
        for (at = 0; at < HIGH_FILE_MIB * MIB; at += MIB) {
            p = mmap(NULL, MIB, PROT_READ, MAP_SHARED, fd, at);
            if (p == MAP_FAILED) {
                _exit(95);
            }
            for (i = 0; i < MIB / PAGE; i++) {
                if (p[i * (PAGE / 4)] != (uint32_t)(at / PAGE + i)) {
                    _exit(94);
                }
            }
            munmap((void *)p, MIB);
        }
    }
    say(out, 'r');
    (void)hear(in);
}

/** Whether the numbers of the `n` pages of the file "high" from page `first` on
 * are at `p`. */
static int numbered(const volatile uint32_t *p, long first, long n)
{
    long i;

    for (i = 0; i < n; i++) {
        if (p[i * (PAGE / 4)] != (uint32_t)(first + i)) {
            return 0;
        }
    }
    return 1;
}

/** The program with few pages: take anonymous memory until its group has
 * FEW_LEFT pages below its limit, and then work on more pages of files than
 * that in each way that takes some: read a mapping twice, store to a private
 * one, whose pages each need a second for the copy, read(2) the file, write(2)
 * it from the mapping, more than fits at once, and write to a file in memory,
 * which keeps the half of them. Say so, and wait. */
static void few_worker(int in, int out, long limit)
{
    static char buf[4 * PAGE];
    int fd = open(DATA "/high", O_RDONLY), copy = open(DATA "/copy", O_RDWR | O_CREAT, 0644);
    int memory = memfd_create("few", 0);
    volatile uint32_t *file, *own_copy;
    volatile char *fill;
    long i, left = FEW_PAGES * PAGE;
    ssize_t n;

    file = mmap(NULL, FEW_PAGES * PAGE, PROT_READ, MAP_SHARED, fd, 0);
    own_copy = mmap(NULL, FEW_PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    fill = mmap(NULL, limit, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (fd < 0 || copy < 0 || memory < 0 || file == MAP_FAILED || own_copy == MAP_FAILED ||
        fill == MAP_FAILED) {
        _exit(93);
    }
    memset(buf, 1, sizeof(buf)); /* its pages are the program's own, not of the few */
    for (i = 0; i < limit && current("/few") < limit - FEW_LEFT * PAGE; i += PAGE) {
        fill[i] = 1;
    }
    if (!numbered(file, 0, FEW_PAGES) || !numbered(file, 0, FEW_PAGES)) {
        _exit(94);
    }
    for (i = 0; i < FEW_PAGES; i++) {
        own_copy[i * (PAGE / 4) + 1] = 1;
        if (own_copy[i * (PAGE / 4)] != (uint32_t)i ||
            madvise((void *)(own_copy + i * (PAGE / 4)), PAGE, MADV_DONTNEED) != 0) {
            _exit(95);
        }
    }
    for (i = 0; i < FEW_PAGES; i += (long)sizeof(buf) / PAGE) {
        if (read(fd, buf, sizeof(buf)) != (ssize_t)sizeof(buf) ||
            !numbered((const uint32_t *)buf, i, (long)sizeof(buf) / PAGE)) {
            _exit(96);
        }
    }
    while (left > 0 && (n = write(copy, (const char *)file + FEW_PAGES * PAGE - left, left)) > 0) {
        left -= n;
    }
    if (left != 0) {
        _exit(97);
    }
    if (write(memory, buf, sizeof(buf)) != (ssize_t)sizeof(buf)) {
        _exit(98);
    }
    say(out, 'r');
    (void)hear(in);
}

/** Whether every page of the `bytes` at `p` is in memory. */
static int resident(void *p, long bytes)
{
    static unsigned char there[FILLED_MIB * MIB / PAGE];
    long i;

    if (p == MAP_FAILED || mincore(p, (size_t)bytes, there) != 0) {
        return 0;
    }
    for (i = 0; i < bytes / PAGE; i++) {
        if (!(there[i] & 1)) {
            return 0;
        }
    }
    return 1;
}

/** Map private anonymous memory of `bytes` with `flags` too, once the pages of
 * the file "high" fill the group. */
static void *map_full(long bytes, int flags)
{
    read_file("high");
    return mmap(NULL, (size_t)bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | flags,
                -1, 0);
}

/** The program that asks for its pages at once: at each call the group is full
 * of a file's pages, and each finds all of its own there when it returns, by
 * MAP_POPULATE and MAP_LOCKED, and after mlockall(MCL_FUTURE) by mmap, mremap
 * and brk. Say so, and wait. */
static void filler(int in, int out, long unused)
{
    const long size = FILLED_MIB * MIB;
    void *p = map_full(size, MAP_POPULATE);
    uintptr_t top;

    (void)unused;
    if (!resident(p, size) || munmap(p, (size_t)size) != 0) {
        _exit(93);
    }
    p = map_full(size, MAP_LOCKED);
    if (!resident(p, size) || munmap(p, (size_t)size) != 0) {
        _exit(94);
    }
    if (mlockall(MCL_FUTURE) != 0) {
        _exit(95);
    }
    p = map_full(size, 0);
    if (!resident(p, size) || munmap(p, (size_t)size) != 0) {
        _exit(96);
    }
    p = map_full(PAGE, 0);
    read_file("high");
    p = mremap(p, PAGE, (size_t)size, MREMAP_MAYMOVE);
    if (!resident(p, size) || munmap(p, (size_t)size) != 0) {
        _exit(97);
    }
    top = ((uintptr_t)syscall(SYS_brk, 0) + PAGE - 1) & ~(uintptr_t)(PAGE - 1);
    read_file("high");
    if ((uintptr_t)syscall(SYS_brk, top + (uintptr_t)size) != top + (uintptr_t)size ||
        !resident((void *)top, size)) {
        _exit(98);
    }
    say(out, 'r');
    (void)hear(in);
}

/** A throttled group's grower: touch `kib` KiB of anonymous memory, say
 * so, and on 'v' say whether it still holds what was written. */
static void grower(int in, int out, long kib)
{
    uint32_t *p = touch(kib * KIB);

    say(out, 'r');
    while (hear(in) == 'v') {
        say(out, intact(p, kib * KIB) ? 'y' : 'n');
    }
}

/** The throttled groups' neighbour: read its file and touch its memory,
 * say so, and then read and write both again without end, counting each
 * pass. */
static void neighbour(int in, int out, long unused)
{
    long bytes = NEAR_MIB * MIB, i;
    uint32_t *p;

    (void)in;
    (void)unused;
    read_file("near");
    p = touch(bytes);
    say(out, 'r');
    for (;;) {
        read_file("near");
        for (i = 0; i < bytes / PAGE; i++) {
            p[i * (PAGE / 4) + 2]++;
        }
        (*passes)++;
    }
}

/** A holder of memory.low's check: read its file into the cache, touch its
 * anonymous memory, say so, and wait. */
static void holder(int in, int out, long which)
{
    read_file(which ? "protected" : "open");
    (void)touch(LOW_ANON_MIB * MIB);
    say(out, 'r');
    (void)hear(in);
}

/** The load: write and lock a MiB or a page of new memory for each
 * command, so that global reclaim must find its frames elsewhere. Fault
 * the pages from user mode before locking them. */
static void load(int in, int out, long budget)
{
    volatile char *p =
        mmap(NULL, budget, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    long taken = 0;
    char cmd;

    if (p == MAP_FAILED) {
        _exit(96);
    }
    while ((cmd = hear(in)) == 'm' || cmd == 'p') {
        long n = cmd == 'm' ? MIB : PAGE, off;

        if (n > budget - taken) {
            _exit(96);
        }
        for (off = 0; off < n; off += PAGE) {
            p[taken + off] = 0x5a;
        }
        if (mlock((const void *)(p + taken), n) != 0) {
            _exit(97);
        }
        taken += n;
        say(out, cmd);
    }
}

/** Wait for the child `k` to say it is ready. */
static void ready(const struct kid *k, const char *what)
{
    check(hear(k->from) == 'r', what);
}

/** Whether the group's memory.events count no OOM and no kill. */
static int no_oom(const char *grp)
{
    return events(grp, "\noom ") == 0 && events(grp, "oom_kill ") == 0;
}

/**
 * memory.high throttles and reclaims a group that grows past it, with no
 * OOM kill, counts high in memory.events and the stall in memory.pressure,
 * and leaves a neighbour under its own memory.high alone: its cached pages
 * stay, it counts no high and no stall.
 */
static void check_high(void)
{
    char high[32];
    struct kid near, reader, grow;
    long long near0, kills = vmstat("oom_kill ");
    long grown = swapping ? HIGH_SWAP_MIB * 1024L : HIGH_RAM_KIB;

    snprintf(high, sizeof(high), "%dM\n", HIGH_MIB);
    group("/near");
    group("/file");
    group("/anon");
    set("/near", "memory.high", "64M\n");
    set("/file", "memory.high", high);
    set("/anon", "memory.high", high);

    near = spawn("/near", neighbour, 0);
    ready(&near, "the neighbour reads its file and touches its memory");
    near0 = current("/near");
    check(near0 >= 2 * NEAR_MIB * MIB, "the neighbour's file and memory are charged to it");

    /* A file read past memory.high: the cache charged to the group is
     * reclaimed back toward it. */
    reader = spawn("/file", file_reader, 0);
    ready(&reader, "the reader reads its file through");
    check(alive(&reader), "the reader lives past memory.high");
    check(events("/file", "high ") >= 1, "memory.events counts high for the file's group");
    check(current("/file") <= HIGH_MIB * MIB + HIGH_SLACK,
          "the file's cache is reclaimed back toward memory.high");
    check(no_oom("/file"), "the file's group counts no OOM");
    retire(&reader);

    /* Anonymous memory past memory.high: with swap the group is reclaimed
     * back toward it, and without swap it is throttled. */
    grow = spawn("/anon", grower, grown);
    ready(&grow, "the grower touches its memory");
    check(alive(&grow), "the grower lives past memory.high");
    check(events("/anon", "high ") >= 1, "memory.events counts high for the grower's group");
    check(no_oom("/anon"), "the grower's group counts no OOM");
    dprintf(1,
            "reclaim: the grower touched %ld KiB under memory.high of %d MiB and holds %lld KiB, "
            "with high %lld and a stall of %lld us\n",
            grown, HIGH_MIB, current("/anon") / KIB, events("/anon", "high "), stalled("/anon"));
    check(stalled("/anon") > 0, "memory.pressure shows the grower's stall");
    if (swapping) {
        check(current("/anon") <= HIGH_MIB * MIB + HIGH_SLACK,
              "the grower's memory is reclaimed back toward memory.high");
    } else {
        check(current("/anon") >= grown * KIB, "with no swap the grower's memory stays charged");
    }
    set("/anon", "memory.high", "max\n");
    say(grow.to, 'v');
    check(hear(grow.from) == 'y', "the grower's memory holds what it wrote");
    retire(&grow);

    check(alive(&near), "the neighbour lives");
    check(*passes > 0, "the neighbour's loop goes on");
    check(current("/near") >= near0, "the neighbour keeps its cached pages and memory");
    check(events("/near", "high ") == 0, "the neighbour counts no high");
    check(stalled("/near") == 0, "the neighbour shows no stall");
    retire(&near);
    check(vmstat("oom_kill ") == kills, "no process is ended for memory");
    remove_group("/near");
    remove_group("/file");
    remove_group("/anon");
}

/**
 * A group that reads a mapped file larger than its limit `name`, memory.high or
 * memory.max, through a window gives back the pages the window has left, and
 * reads the file to its end: at memory.max no process is ended. The file is
 * written anew first, so that none of its pages is cached and charged to a
 * group that read it before.
 */
static void check_window(const char *name, const char *key, long slack)
{
    char limit[32];
    struct kid reader;

    make_file("high", HIGH_FILE_MIB);
    snprintf(limit, sizeof(limit), "%dM\n", HIGH_MIB);
    group("/window");
    set("/window", name, limit);
    reader = spawn("/window", window_reader, 0);
    ready(&reader, "the reader reads its mapped file through a window twice");
    check(alive(&reader), "the reader through a window lives past its group's limit");
    check(events("/window", key) >= 1, "memory.events counts the limit for the window's group");
    check(current("/window") <= HIGH_MIB * MIB + slack,
          "the mapped file's pages that nothing maps are reclaimed at the limit");
    check(no_oom("/window"), "the window's group counts no OOM");
    retire(&reader);
    remove_group("/window");
}

/**
 * A program whose group is at its memory.max goes on while the group has any
 * page of a file to give, though there are fewer than a reclaim asks for: each
 * gives the place of the next. No process is ended and no call fails. The file
 * is written anew first, as `check_window`'s is.
 */
static void check_few(void)
{
    char limit[32];
    struct kid worker;

    make_file("high", HIGH_FILE_MIB);
    snprintf(limit, sizeof(limit), "%dM\n", HIGH_MIB);
    group("/few");
    set("/few", "memory.max", limit);
    if (swapping) {
        set("/few", "memory.swap.max", "0\n"); /* the pages of files are all it can give */
    }
    worker = spawn("/few", few_worker, HIGH_MIB * MIB);
    ready(&worker, "a program with a few pages left for files does its work");
    check(alive(&worker), "a program with a few pages left lives");
    check(events("/few", "\nmax ") >= FEW_PAGES / FEW_LEFT,
          "memory.events counts the refusals of the group with a few pages left");
    check(no_oom("/few"), "the group with a few pages left counts no OOM");
    dprintf(1, "reclaim: with %d pages left the limit refused %lld times\n", FEW_LEFT,
            events("/few", "\nmax "));
    retire(&worker);
    remove_group("/few");
    check(unlink(DATA "/copy") == 0, "remove the copy");
}

/** A mapping that is to have its pages when the call returns has them in a
 * group at its memory.max, whose pages of files give their place. */
static void check_filled(void)
{
    char limit[32];
    struct kid worker;

    make_file("high", HIGH_FILE_MIB);
    snprintf(limit, sizeof(limit), "%dM\n", HIGH_MIB);
    group("/filled");
    set("/filled", "memory.max", limit);
    if (swapping) {
        set("/filled", "memory.swap.max", "0\n"); /* or it may swap out those it has */
    }
    worker = spawn("/filled", filler, 0);
    ready(&worker, "a mapping brings all of its pages in at its group's memory.max");
    check(no_oom("/filled"), "the group of the mappings brought in counts no OOM");
    retire(&worker);
    remove_group("/filled");
}

/** Run this program again from the data partition as the runaway. */
static void run_runaway(int in, int out, long unused)
{
    (void)in;
    (void)out;
    (void)unused;
    execl(DATA "/runaway", "runaway", "runaway", (char *)NULL);
    _exit(91);
}

/* Pages of the program that the runaway reads between two pages it takes, as a
 * larger one runs all over its text, and the count of those it took, in a page
 * that it so has a private copy of. */
static const volatile unsigned char own[32][PAGE] = {{1}};
static volatile long runaway_took = 1;

/** Take memory without end. */
static void runaway(void)
{
    size_t i;

    for (;;) {
        (void)touch(PAGE);
        for (i = 0; i < sizeof(own) / sizeof(own[0]); i++) {
            runaway_took += own[i][0] + 1;
        }
    }
}

/** Copy this program to the data partition, and mount that anew, so that who
 * runs the copy reads its pages from the disk and is charged for them. */
static void copy_program(void)
{
    static char block[65536];
    int from = open("/proc/self/exe", O_RDONLY);
    int to = open(DATA "/runaway", O_WRONLY | O_CREAT | O_TRUNC, 0755);
    ssize_t n;

    check(from >= 0 && to >= 0, "open the program and its copy");
    while ((n = read(from, block, sizeof(block))) > 0) {
        check(write(to, block, (size_t)n) == n, "copy the program");
    }
    check(n == 0 && fsync(to) == 0, "copy all of the program");
    close(from);
    close(to);
    check(umount(DATA) == 0 && mount(FILES_DEV, DATA, "ext2", 0, NULL) == 0,
          "mount the data partition again");
}

/**
 * A program that takes memory without end is ended at its group's memory.max,
 * also when the last pages of files in the group are its own: those come back
 * from the disk each time that reclaim takes them, so that reclaim never fails.
 * What reclaim gives back must go to the page that was refused, so the limit
 * refuses no more often than it has pages.
 */
static void check_runaway(void)
{
    char limit[32];
    struct kid k;
    long long refused;
    int status;

    copy_program();
    snprintf(limit, sizeof(limit), "%dM\n", HIGH_MIB);
    group("/runaway");
    set("/runaway", "memory.max", limit);
    if (swapping) {
        set("/runaway", "memory.swap.max", "0\n");
    }
    k = spawn("/runaway", run_runaway, 0);
    check(waitpid(k.pid, &status, 0) == k.pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
          "a runaway read from the disk is ended at its group's limit");
    close(k.to);
    close(k.from);
    check(events("/runaway", "\noom_kill ") == 1, "memory.events counts its end");
    refused = events("/runaway", "\nmax ");
    dprintf(1, "reclaim: the limit refused the runaway %lld times\n", refused);
    check(refused <= HIGH_MIB * MIB / PAGE, "each refusal but the last led to a page");
    remove_group("/runaway");
}

/* SWAP_NEED_MIB of memory shared with `sharer`. */
static uint32_t *shared_pages;

/** Write a word of each page of `shared_pages`, say so and end. */
static void sharer(int in, int out, long unused)
{
    long i;

    (void)in;
    (void)unused;
    for (i = 0; i < SWAP_NEED_MIB * MIB / PAGE; i++) {
        shared_pages[i * (PAGE / 4)] = (uint32_t)i + 1u;
    }
    say(out, 'r');
    _exit(0);
}

/** Wait until no slot of swap is charged to `grp`: the writer lets go of the
 * pages it has in hand after their program's end. */
static void swap_gone(const char *grp)
{
    while (number(grp, "memory.swap.current", NULL) != 0) {
        usleep(10000);
    }
}

/**
 * With swap on, a program that needs more than its group's memory.max has the
 * rest in swap, where memory.swap.current of its group and of the one above
 * count it; and a file in memory stays counted above once its group is gone,
 * until its pages are freed.
 */
static void check_swapped(void)
{
    char limit[32];
    struct kid k;
    long long rest = (SWAP_NEED_MIB - HIGH_MIB) * MIB, held, sent;

    snprintf(limit, sizeof(limit), "%dM\n", HIGH_MIB);
    group("/over");
    set("/over", "cgroup.subtree_control", "+memory\n");
    group("/over/swap");
    set("/over/swap", "memory.max", limit);
    k = spawn("/over/swap", grower, SWAP_NEED_MIB * MIB / KIB);
    ready(&k, "a program larger than its group's memory.max goes on in swap");
    held = number("/over/swap", "memory.swap.current", NULL);
    check(current("/over/swap") <= HIGH_MIB * MIB, "its group stays within memory.max");
    check(held >= rest, "memory.swap.current counts the rest");
    check(number("/over", "memory.swap.current", NULL) == held, "and so it does above");
    check(number("/over/swap", "memory.swap.peak", NULL) >= held, "memory.swap.peak has it");
    sent = number("/over/swap", "memory.stat", "\npswpout ") +
           number("/over/swap", "memory.stat", "\nzswpout ");
    check(sent >= rest / PAGE, "memory.stat counts the pages sent to swap");
    say(k.to, 'v');
    check(hear(k.from) == 'y', "the pages read back hold what was written");
    check(events("/over/swap", "\nmax ") >= 1, "memory.events counts its limit");
    check(no_oom("/over/swap"), "a group with room in swap counts no OOM");
    dprintf(1, "reclaim: at memory.max %lld KiB went to swap in %lld refusals\n", held / KIB,
            events("/over/swap", "\nmax "));
    retire(&k);
    swap_gone("/over/swap");

    shared_pages =
        mmap(NULL, SWAP_NEED_MIB * MIB, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    check(shared_pages != MAP_FAILED, "map memory to share");
    k = spawn("/over/swap", sharer, 0);
    ready(&k, "a program writes shared memory past its group's memory.max");
    check(waitpid(k.pid, NULL, 0) == k.pid, "it ends");
    close(k.to);
    close(k.from);
    remove_group("/over/swap");
    check(number("/over", "memory.swap.current", NULL) >= rest,
          "the swap of a removed group is still counted above it");
    check(shared_pages[0] == 1u && munmap(shared_pages, SWAP_NEED_MIB * MIB) == 0,
          "read a page of it and unmap it");
    swap_gone("/over");
    remove_group("/over");
}

/** With swap on, a program that fits neither memory.max nor memory.swap.max is
 * ended, and memory.swap.events counts why. */
static void check_swap_max(void)
{
    char limit[32];
    struct kid k;
    int status;

    group("/capped");
    snprintf(limit, sizeof(limit), "%dM\n", HIGH_MIB);
    set("/capped", "memory.max", limit);
    snprintf(limit, sizeof(limit), "%dM\n", SWAP_MAX_MIB);
    set("/capped", "memory.swap.max", limit);
    k = spawn("/capped", grower, SWAP_NEED_MIB * MIB / KIB);
    check(waitpid(k.pid, &status, 0) == k.pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
          "a program that fits in neither limit is ended");
    close(k.to);
    close(k.from);
    check(events("/capped", "\noom_kill ") == 1, "memory.events counts its end");
    check(number("/capped", "memory.swap.peak", NULL) == SWAP_MAX_MIB * MIB,
          "the group's swap came to memory.swap.max and no further");
    check(number("/capped", "memory.swap.events", "\nmax ") >= 1 &&
              number("/capped", "memory.swap.events", "\nfail ") >= 1,
          "memory.swap.events counts the limit");
    swap_gone("/capped");
    remove_group("/capped");
}

/**
 * With swap on, a program that takes its group past memory.swap.high is slowed
 * down, however much room there is in swap: once it has slept SLOW_STALL it has
 * grown by no more than Linux's penalty lets it and is not ended, `high` alone
 * is counted in memory.swap.events, and a higher limit lets it go on at its own
 * pace, with its pages as it wrote them.
 */
static void check_swap_high(void)
{
    char limit[32], text[64];
    struct kid k;
    long long held;

    group("/slow");
    get("/slow", "memory.swap.high", text, sizeof(text));
    check(strcmp(text, "max\n") == 0, "memory.swap.high is max in a new group");
    check(put(CG "/slow/memory.swap.high", "2 M\n") == -EINVAL, "no size is EINVAL");
    snprintf(limit, sizeof(limit), "%dM\n", HIGH_MIB);
    set("/slow", "memory.max", limit);
    snprintf(limit, sizeof(limit), "%dM\n", SWAP_HIGH_MIB);
    set("/slow", "memory.swap.high", limit);
    k = spawn("/slow", grower, SLOW_NEED_MIB * MIB / KIB);
    while (stalled("/slow") < SLOW_STALL && alive(&k)) {
        usleep(10000);
    }
    held = number("/slow", "memory.swap.current", NULL);
    check(alive(&k), "a program past its group's memory.swap.high lives");
    check(held > SWAP_HIGH_MIB * MIB && held < 2 * SWAP_HIGH_MIB * MIB,
          "it goes on past memory.swap.high, slowly");
    check(number("/slow", "memory.swap.events", "high ") >= 1 &&
              number("/slow", "memory.swap.events", "\nmax ") == 0 &&
              number("/slow", "memory.swap.events", "\nfail ") == 0,
          "memory.swap.events counts high and refuses no page");
    dprintf(1, "reclaim: past memory.swap.high of %d MiB %lld KiB are in swap, with high %lld\n",
            SWAP_HIGH_MIB, held / KIB, number("/slow", "memory.swap.events", "high "));
    set("/slow", "memory.swap.high", "max\n");
    ready(&k, "it goes on once memory.swap.high is max");
    check(number("/slow", "memory.swap.current", NULL) >= (SLOW_NEED_MIB - HIGH_MIB) * MIB,
          "the rest of it is in swap");
    say(k.to, 'v');
    check(hear(k.from) == 'y', "its pages hold what it wrote");
    check(no_oom("/slow"), "its group counts no OOM");
    retire(&k);
    swap_gone("/slow");
    remove_group("/slow");
}

/** Fill the page `p`, the `i`th, with `words` words that do not repeat and with
 * its number after them, or with `test` say whether it holds that. */
static int packed(uint32_t *p, long i, long words, int test)
{
    uint32_t x = (uint32_t)i * 2654435761u + 77u, w;
    long k;

    for (k = 0; k < PAGE / 4; k++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        w = k < words ? x : (uint32_t)i;
        if (test && p[k] != w) {
            return 0;
        }
        p[k] = w;
    }
    return 1;
}

/** `grower` with `mib` MiB of pages whose first half does not compress, or with
 * a negative `mib` of pages that do not at all. */
static void packer(int in, int out, long mib)
{
    long words = mib < 0 ? PAGE / 4 : PAGE / 8, n = labs(mib) * MIB / PAGE, i;
    uint32_t *p =
        mmap(NULL, (size_t)(n * PAGE), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int whole = 1;

    if (p == MAP_FAILED) {
        _exit(95);
    }
    for (i = 0; i < n; i++) {
        (void)packed(p + i * (PAGE / 4), i, words, 0);
    }
    say(out, 'r');
    if (hear(in) == 'v') {
        for (i = 0; i < n; i++) {
            whole = whole && packed(p + i * (PAGE / 4), i, words, 1);
        }
        say(out, whole ? 'y' : 'n');
        (void)hear(in);
    }
}

/** A program of `mib` MiB, as `packer` takes them, lives in the group `grp` of
 * memory.max HIGH_MIB, whose compressed pages take from `least` to `most` bytes
 * once it has written its pages, which hold what it wrote. */
static void check_packed(const char *grp, long mib, long long least, long long most)
{
    char limit[32];
    struct kid k;
    long long held;

    snprintf(limit, sizeof(limit), "%dM\n", HIGH_MIB);
    set(grp, "memory.max", limit);
    k = spawn(grp, packer, mib);
    ready(&k, "a program whose pages compress to half goes on at memory.max");
    held = number(grp, "memory.zswap.current", NULL);
    dprintf(1, "reclaim: %s: %lld KiB of compressed pages, %lld written back, %lld to the disk\n",
            grp, held / KIB, number(grp, "memory.stat", "\nzswpwb "),
            number(grp, "memory.stat", "\npswpout "));
    check(held >= least && held <= most, "its compressed pages take what the limits leave them");
    check(current(grp) <= HIGH_MIB * MIB, "its group stays within memory.max");
    say(k.to, 'v');
    check(hear(k.from) == 'y', "its pages hold what it wrote");
    check(no_oom(grp), "its group counts no OOM");
    retire(&k);
    swap_gone(grp);
}

/**
 * With swap on, the compressed pages of a group take as much of its memory.max
 * as they are worth, and the oldest go to the disk, one for another at its
 * memory.zswap.max; and with memory.zswap.writeback 0 in the group above, no
 * page goes there: a program whose pages do not compress is ended at memory.max
 * with room in swap, and one whose pages do and fit so lives.
 */
static void check_pool(void)
{
    char limit[32], text[64];
    struct kid k;
    int status;

    group("/packed");
    check_packed("/packed", PACKED_MIB, HIGH_MIB * MIB / 4, HIGH_MIB * MIB);
    check(number("/packed", "memory.stat", "\nzswpwb ") > 0, "its oldest went to the disk");
    remove_group("/packed");

    group("/packed");
    snprintf(limit, sizeof(limit), "%dM\n", ZSWAP_MAX_MIB);
    set("/packed", "memory.zswap.max", limit);
    check_packed("/packed", PACKED_MIB, ZSWAP_MAX_MIB * MIB / 2, ZSWAP_MAX_MIB * MIB + PAGE);
    check(number("/packed", "memory.stat", "\nzswpwb ") > 0, "and so at memory.zswap.max");
    remove_group("/packed");

    group("/above");
    set("/above", "cgroup.subtree_control", "+memory\n");
    group("/above/kept");
    check(put(CG "/above/memory.zswap.writeback", "2\n") == -EINVAL &&
              put(CG "/above/memory.zswap.writeback", "max\n") == -EINVAL &&
              put(CG "/above/memory.zswap.writeback", "4294967296\n") == -ERANGE,
          "memory.zswap.writeback takes 0 and 1 alone");
    get("/above", "memory.zswap.writeback", text, sizeof(text));
    check(strcmp(text, "1\n") == 0, "and is 1 in a new group");
    set("/above", "memory.zswap.writeback", " 0\n");
    get("/above", "memory.zswap.writeback", text, sizeof(text));
    check(strcmp(text, "0\n") == 0, "it is 0 once that is written");
    get("/above/kept", "memory.zswap.writeback", text, sizeof(text));
    check(strcmp(text, "1\n") == 0, "and still reads 1 below");
    snprintf(limit, sizeof(limit), "%dM\n", HIGH_MIB);
    set("/above/kept", "memory.max", limit);
    k = spawn("/above/kept", packer, -PACKED_FIT);
    check(waitpid(k.pid, &status, 0) == k.pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
          "a program whose pages may not go to the disk and do not compress is ended");
    close(k.to);
    close(k.from);
    check(events("/above/kept", "\noom_kill ") == 1, "memory.events counts its end");
    swap_gone("/above/kept");
    remove_group("/above/kept");
    group("/above/kept");
    check_packed("/above/kept", PACKED_FIT, 1, HIGH_MIB * MIB);
    check(number("/above", "memory.stat", "\nzswpout ") > 0 &&
              number("/above", "memory.stat", "\npswpout ") == 0,
          "no page of either went to the disk");
    remove_group("/above/kept");
    remove_group("/above");
}

/** Take and lock another MiB or page in the load `k`. */
static void step(const struct kid *k, char cmd)
{
    say(k->to, cmd);
    check(hear(k->from) == cmd, "the load takes and locks memory");
}

/**
 * Under the global pressure of a locked load, a group within its
 * memory.low keeps its pages while an unprotected neighbour gives its up,
 * and memory.events counts low once only protected pages are left.
 */
static void check_low(void)
{
    char low[32];
    struct kid kept, open, heavy;
    long long kept0, open0, kills = vmstat("oom_kill ");
    long taken = 0, budget;

    snprintf(low, sizeof(low), "%dM\n", LOW_MIB);
    group("/kept");
    group("/open");
    group("/load");
    set("/kept", "memory.low", low);
    check(number("/kept", "memory.low", NULL) == LOW_MIB * MIB, "read memory.low");
    kept = spawn("/kept", holder, 1);
    ready(&kept, "the protected group reads its file and touches its memory");
    open = spawn("/open", holder, 0);
    ready(&open, "the open group reads its file and touches its memory");
    kept0 = current("/kept");
    open0 = current("/open");
    check(kept0 >= (LOW_FILE_MIB + LOW_ANON_MIB) * MIB && kept0 <= LOW_MIB * MIB,
          "the protected group's charge lies within memory.low");
    check(open0 >= (LOW_FILE_MIB + LOW_ANON_MIB) * MIB, "the open group's pages are charged");

    budget = load_budget();
    check(budget > 0, "read MemAvailable");
    heavy = spawn("/load", load, budget);
    while (current("/open") > open0 - LOW_GIVEN) {
        check(budget - taken >= MIB, "the open group gives up its pages under pressure");
        step(&heavy, 'm');
        taken += MIB;
    }
    dprintf(1,
            "reclaim: the load took %ld MiB for the open group to give %ld MiB; the protected "
            "group holds %lld KiB of %lld\n",
            taken / MIB, LOW_GIVEN / MIB, current("/kept") / KIB, kept0 / KIB);
    check(current("/kept") >= kept0, "the protected group keeps its pages");
    check(events("/kept", "low ") == 0, "memory.events counts no low while others give");
    dprintf(1, "reclaim: low passed\n");

    while (events("/kept", "low ") == 0) {
        check(budget - taken >= PAGE, "the protection is overrun once only it is left");
        step(&heavy, 'p');
        taken += PAGE;
        if (taken % MIB == 0) {
            dprintf(
                1, "reclaim: the load holds %ld MiB; the open group %lld KiB, the protected %lld\n",
                taken / MIB, current("/open") / KIB, current("/kept") / KIB);
        }
    }
    check(alive(&heavy), "no process is ended for memory");
    retire(&heavy);
    dprintf(1, "reclaim: the load took %ld KiB to overrun the protection\n", taken / KIB);
    check(current("/kept") < kept0, "the overrun protection gives pages");
    check(alive(&kept) && alive(&open), "no process is ended for memory");
    check(no_oom("/kept") && no_oom("/open") && no_oom("/load"), "the groups count no OOM");
    retire(&kept);
    retire(&open);
    check(vmstat("oom_kill ") == kills, "no process is ended for memory");
    remove_group("/kept");
    remove_group("/open");
    remove_group("/load");
}

/** Whether the command line asks for swap on its partition. */
static int swap_asked(void)
{
    char line[1024];
    ssize_t n;
    int fd = open("/proc/cmdline", O_RDONLY);

    check(fd >= 0, "/proc/cmdline");
    n = read(fd, line, sizeof(line) - 1);
    check(n >= 0, "/proc/cmdline");
    line[n] = 0;
    close(fd);
    return strstr(line, "reclaim=partition") != NULL;
}

/** Turn on the swap partition, whose header the disk's rule wrote. */
static void swap_on(void)
{
    check(swapon(SWAP_DEV, 0) == 0, "swapon");
}

/** Prove memory.high and memory.low, report to the console and power off.
 * Exits with failure when a check or the power-off fails. */
int main(int argc, char **argv)
{
    int fd;

    if (argc == 2 && strcmp(argv[1], "runaway") == 0) {
        runaway();
    }
    fd = open("/dev/console", O_RDWR);

    if (fd >= 0) {
        dup2(fd, 1);
        dup2(fd, 2);
        if (fd > 2) {
            close(fd);
        }
    }
    passes = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    check(passes != MAP_FAILED, "shared counts");
    swapping = swap_asked();
    if (swapping) {
        swap_on();
    }
    check(mount(FILES_DEV, DATA, "ext2", 0, NULL) == 0, "mount the data partition");
    make_file("high", HIGH_FILE_MIB);
    make_file("near", NEAR_MIB);
    make_file("protected", LOW_FILE_MIB);
    make_file("open", LOW_FILE_MIB);
    check(put(CG "/cgroup.subtree_control", "+memory\n") == 0, "enable the memory controller");
    dprintf(1, "reclaim: ready with swap %s\n", swapping ? "on a partition" : "off");

    check_high();
    check_window("memory.high", "\nhigh ", HIGH_SLACK);
    check_window("memory.max", "\nmax ", 0);
    check_few();
    check_filled();
    check_runaway();
    if (swapping) {
        check_swapped();
        check_swap_max();
        check_swap_high();
        check_pool();
    }
    dprintf(1, "reclaim: high passed\n");
    check_low();

    check(umount(DATA) == 0, "unmount the data partition");
    dprintf(1, "RECLAIM OK\n");
    reboot(RB_POWER_OFF);
    fail("power off");
    return 1;
}
