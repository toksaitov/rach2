/*
 * races: each race of the kernel's threads, timers and interrupts, forced once
 * with its protection off and once with it, on a kernel with the holds of
 * hold.py, which has the numbers of the spots, the helpers and the bits. Run as
 * init by races.sh; powers off. The kernel's word `rows=abc` runs those rows alone.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum {
    LIVE = 1, PRESSURE = 2, MOUNT = 4, PAGES = 8, WATCHDOG = 16, MOUSE = 32, LEAVE = 64, RESET = 128,
    QUEUE = 256, SEMAPHORE = 512, WINDOWS = 1024, LINE = 2048, PROGRESS = 4096, FAILURES = 8192,
    TABLE = 16384
};

#define GROUP "/sys/fs/cgroup/r"

static volatile char *shared; /* what the processes tell each other, a page */
static int wrong[2], rows, unmet;
static int again; /* times the row under way may still be tried, less one */

static long ctl(int cmd, long a, long b, long c)
{
    return prctl(0x52414346, cmd, a, b, c);
}

static void arm(int slot, int spot, int nth, int pid)
{
    ctl(2, spot, slot | nth << 8, pid);
}

static void ms(int n)
{
    struct timespec t = {n / 1000, n % 1000 * 1000000L};

    nanosleep(&t, NULL);
}

/* Wait `n` ms at most until slot `slot` has held: 1, or 0. A hold that stops
 * this processor too is seen once its cycles ran out. */
static int holds(int slot, int n)
{
    for (; n > 0 && ctl(3, slot, 0, 0) == 0; n--) {
        ms(1);
    }
    return ctl(3, slot, 0, 0) != 0;
}

/* Let slot `slot` go: 1 when it held until now, or 0 when it never did or its
 * cycles had run out, and the row shows nothing. */
static int let_go(int slot)
{
    int held = ctl(3, slot, 0, 0) == 1;

    ctl(4, slot, 0, 0);
    return held;
}

/* Wait `n` ms at most for `count` records freed: 1, or 0. */
static int freed(int count, int n)
{
    for (; n > 0 && ctl(7, 0, 0, 0) < count; n--) {
        ms(1);
    }
    return ctl(7, 0, 0, 0) >= count;
}

/* Wait `n` ms at most for the mark `at` of another process: 1, or 0. */
static int marked(int at, int n)
{
    for (; n > 0 && !shared[at]; n--) {
        ms(1);
    }
    return shared[at] != 0;
}

/* Have the process `pid`, 0 for this one, run on the processors `first` to
 * `last`. The parent, which looks on, has the last one, the kernel's thread
 * the third and what races with them the first two, so that a hold stops
 * nothing but what it is meant to stop. */
static void run_on(int pid, int first, int last)
{
    cpu_set_t set;

    CPU_ZERO(&set);
    for (; first <= last; first++) {
        CPU_SET(first, &set);
    }
    if (sched_setaffinity(pid, sizeof(set), &set) != 0) {
        printf("races: affinity of %d: %s\n", pid, strerror(errno));
    }
}

/* The kernel's thread `name`, moved to the processor `cpu`: its number, or -1. */
static int thread(const char *name, int cpu)
{
    char path[64], text[64];
    struct dirent *e;
    DIR *d = opendir("/proc");
    int fd, n, pid = -1;

    while (d && pid < 0 && (e = readdir(d)) != NULL) {
        if (e->d_name[0] < '1' || e->d_name[0] > '9') {
            continue;
        }
        snprintf(path, sizeof(path), "/proc/%.20s/comm", e->d_name);
        fd = open(path, O_RDONLY);
        n = fd < 0 ? 0 : (int)read(fd, text, sizeof(text) - 1);
        close(fd);
        text[n > 0 ? n - 1 : 0] = 0;
        if (strcmp(text, name) == 0) {
            pid = atoi(e->d_name);
        }
    }
    if (d) {
        closedir(d);
    }
    if (pid < 0) {
        printf("races: no thread %s\n", name);
    } else {
        run_on(pid, cpu, cpu);
    }
    return pid;
}

static int put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY), rc;

    rc = fd < 0 ? -errno : write(fd, text, strlen(text)) < 0 ? -errno : 0;
    close(fd);
    return rc;
}

/* Begin a phase of a row, with the bits `off` undone. */
static void begin(int off)
{
    fflush(stdout);
    memset((void *)shared, 0, 64);
    ctl(1, off, 0, 0);
}

/* End it: the hold met or not, the other side gone on during it or not, and
 * whether the end was wrong. A hold with interrupts off may stop the processor
 * that would let it go, so a row whose hold was not met is tried again, up to
 * six times. */
static void verdict(const char *what, int off, int met, int early, int bad, const char *text)
{
    long s0 = ctl(3, 0, 0, 0), s1 = ctl(3, 1, 0, 0), s2 = ctl(3, 2, 0, 0);

    ctl(1, 0, 0, 0);
    if (!met && --again > 0) {
        printf("again: %s, the slots %ld %ld %ld\n", what, s0, s1, s2);
        return;
    }
    again = 0;
    printf("races: %-38s protection %-3s the other %-7s %-5s %s\n", what, off ? "off" : "on",
           !met ? "-" : early ? "went on" : "waited", !met ? "UNMET" : bad ? "WRONG" : "right", !met ? "" : text);
    wrong[off != 0] += met && bad;
    unmet += !met;
    rows++;
}

/* A process that does `run`, on a processor of the first two where nothing
 * holds, and then sets its mark. */
static pid_t child(void (*run)(void))
{
    pid_t p = fork();

    if (p == 0) {
        run_on(0, ctl(9, 0, 0, 0) == 1, ctl(9, 1, 0, 0) != 1);
        run();
        shared[1] = 1;
        _exit(0);
    }
    return p;
}

/* ---- a group's memory events told while the group goes ---- */

static void fill(void)
{
    put(GROUP "/cgroup.procs", "0");
    memset(mmap(NULL, 16 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), 1, 16 << 20);
}

static void events(int off)
{
    int teller = thread("memcg_notify", 2), ender = thread("cgroup_destroy", 1), met, took;

    put("/sys/fs/cgroup/cgroup.subtree_control", "+memory");
    mkdir(GROUP, 0755);
    put(GROUP "/memory.max", "2M");
    waitpid(child(fill), NULL, 0);
    ms(50);
    begin(off);
    arm(0, 1, 1, teller);
    ctl(6, 20, 0, 0);
    met = holds(0, 500);
    arm(1, 3, 1, ender);
    arm(2, 2, 1, teller);
    if (rmdir(GROUP) != 0) {
        printf("races: rmdir: %s\n", strerror(errno));
    }
    met = met && holds(1, 700);
    met = met && let_go(0);
    took = holds(2, 200);
    met = met && let_go(1);
    freed(1, 500);
    ctl(4, 2, 0, 0);
    ms(50);
    verdict("a group's events told as it goes", off, met, took, ctl(5, 0, 0, 0) != 0,
            took ? "the teller took the group" : "the teller passed it over");
}

/* ---- a group's pressure freed in a sample ----
 *
 * Under the lock the sample stops every processor's next switch, so the hold
 * ends by its own count of cycles. */

static void spin(void)
{
    for (;;) {
    }
}

static void pressure(int off)
{
    int ender = thread("cgroup_destroy", 1), met, early, i;
    pid_t busy[8];

    run_on(0, 2 + again % 2, 2 + again % 2); /* the sampler's processor is not known */
    for (i = 0; i < 8; i++) {
        busy[i] = child(spin);
    }
    mkdir(GROUP, 0755);
    ms(300);
    begin(off);
    arm(1, 3, 1, ender);
    rmdir(GROUP);
    met = holds(1, 700);
    arm(0, 4, 1, 0);
    met = met && holds(0, 700);
    ctl(4, 1, 0, 0);
    if (off) {
        freed(1, 300);
        met = met && let_go(0);
    } else {
        ms(20);
    }
    while (met && ctl(3, 0, 0, 0) == 1) {
        ms(1);
    }
    early = ctl(8, 0, 0, 0) > 0;
    ms(50);
    verdict("a group's pressure freed in a sample", off, met, early, ctl(5, 0, 0, 0) != 0,
            early ? "freed under the sampler" : "freed after the sample");
    for (i = 0; i < 8; i++) {
        kill(busy[i], SIGKILL);
        waitpid(busy[i], NULL, 0);
    }
    run_on(0, 3, 3);
}

/* ---- a mount taken away under the flusher ---- */

static void take_away(void)
{
    if (umount("/m") != 0) {
        printf("races: umount: %s\n", strerror(errno));
    }
}

static void flusher(int off, int pages)
{
    int writer = thread("writeback", 2), met, early, fd;
    char *map = NULL;
    pid_t p;

    mkdir("/m", 0755);
    if (mount("/dev/disk0", "/m", "ext2", 0, NULL) != 0) {
        printf("races: mount: %s\n", strerror(errno));
    }
    fd = open("/m/f", O_CREAT | O_RDWR, 0644);
    ftruncate(fd, 65536);
    if (pages) { /* the record of the file's pages is there while it is mapped */
        map = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        memset(map, 'x', 65536);
    } else {
        write(fd, "x", 1);
        close(fd);
    }
    begin(off);
    arm(0, pages ? 6 : 5, 1, writer);
    met = holds(0, 6000);
    if (pages) {
        munmap(map, 65536);
        close(fd);
    }
    p = child(take_away);
    early = freed(1, 400);
    met = met && let_go(0);
    waitpid(p, NULL, 0);
    ms(50);
    verdict(pages ? "a file's pages and their mount's end" : "a mount written as it goes", off, met, early,
            ctl(5, 0, 0, 0) != 0, early ? "its record freed under the flusher" : "its record freed after");
}

/* ---- the watchdog opened as its thread feeds it ----
 *
 * The thread feeds a timer that runs from the start of the machine, until the
 * first program opens the device; a helper starts it so again. */

static void open_dog(void)
{
    if (open("/dev/watchdog", O_WRONLY) < 0) {
        printf("races: watchdog: %s\n", strerror(errno));
    }
    shared[1] = 1;
    marked(2, 2000);
}

static void watchdog(int off)
{
    int met, early, fd;
    pid_t p;

    begin(off);
    arm(0, 7, 1, thread("watchdogd", 2));
    ctl(6, 21, 0, 0);
    met = holds(0, 1000);
    p = child(open_dog);
    early = marked(1, 200);
    met = met && let_go(0);
    ms(20);
    shared[2] = 1;
    waitpid(p, NULL, 0);
    verdict("the watchdog opened as it is fed", off, met, early, ctl(5, 0, 0, 0) != 0,
            early ? "fed for the kernel, though a program has it" : "fed before the open");
    fd = open("/dev/watchdog", O_WRONLY);
    write(fd, "V", 1);
    close(fd);
}

/* ---- a byte of the mouse as a run of commands begins ---- */

static void mouse_byte(void)
{
    ctl(6, 10, 0x08, 0);
}

static void mouse_command(void)
{
    ctl(6, 11, 0, 0);
}

static void mouse(int off)
{
    pid_t a, b;
    int met, early;

    begin(off);
    arm(0, 8, 1, 0);
    a = fork();
    if (a == 0) {
        run_on(0, 0, 1);
        mouse_byte();
        _exit(0);
    }
    met = holds(0, 500);
    b = child(mouse_command);
    early = marked(1, 200);
    met = met && let_go(0);
    waitpid(a, NULL, 0);
    waitpid(b, NULL, 0);
    ms(20);
    ctl(6, 12, 0, 0);
    verdict("a mouse's byte as a command begins", off, met, early, ctl(5, 0, 0, 0) != 0,
            early ? "the byte went into the command's run" : "the byte was done first");
}

/* ---- the Intel driver's thread and an unbind, and a reset ---- */

struct create { uint64_t size; uint32_t handle, pad; };
struct pwrite_args { uint32_t handle, pad; uint64_t offset, size, data; };
struct object { uint32_t handle, relocs; uint64_t reloc, align, offset, flags, r1, r2; };
struct execbuf { uint64_t buffers; uint32_t count, start, len, dr1, dr4, clips; uint64_t cliprects, flags, r1, r2; };
struct sync_make { uint32_t value; char name[32]; int32_t fence; };

#define CARD "0000:00:05.0"

static int card(void)
{
    char path[64], name[16];
    struct { int a, b, c; size_t nl; char *n; size_t dl; char *d; size_t el; char *e; } v;
    int i, fd;

    for (i = 128; i < 136; i++) {
        snprintf(path, sizeof(path), "/dev/dri/renderD%d", i);
        fd = open(path, O_RDWR);
        if (fd < 0) {
            continue;
        }
        memset(&v, 0, sizeof(v));
        memset(name, 0, sizeof(name));
        v.n = name;
        v.nl = sizeof(name) - 1;
        if (ioctl(fd, _IOWR('d', 0, v), &v) == 0 && strcmp(name, "i915") == 0) {
            return fd;
        }
        close(fd);
    }
    return -1;
}

/* Run an empty batch once the sync file `in` signals, or at once for -1: the
 * sync file of its end, or -1. */
static int batch(int fd, int in)
{
    struct create c = {4096, 0, 0};
    uint32_t end = 0x05000000;
    struct pwrite_args w;
    struct object o;
    struct execbuf eb;

    if (ioctl(fd, _IOWR('d', 0x5b, c), &c) != 0) {
        return -1;
    }
    memset(&w, 0, sizeof(w));
    w.handle = c.handle;
    w.size = 4;
    w.data = (uintptr_t)&end;
    ioctl(fd, _IOW('d', 0x5d, w), &w);
    memset(&o, 0, sizeof(o));
    o.handle = c.handle;
    memset(&eb, 0, sizeof(eb));
    eb.buffers = (uintptr_t)&o;
    eb.count = 1;
    eb.len = 8;
    eb.flags = 1u | 1u << 17 | (in >= 0 ? 1u << 16 : 0);
    eb.r2 = in >= 0 ? (uint32_t)in : 0;
    if (ioctl(fd, _IOWR('d', 0x69, eb), &eb) != 0) {
        printf("races: batch: %s\n", strerror(errno));
        return -1;
    }
    return (int)(eb.r2 >> 32);
}

static int ended(int fence, int n)
{
    struct pollfd p = {fence, POLLIN, 0};

    return poll(&p, 1, n) == 1;
}

static void unbind(void)
{
    int rc = put("/sys/bus/pci/drivers/i915/unbind", CARD);

    if (rc != 0) {
        printf("races: unbind: %s\n", strerror(-rc));
    }
}

static void leave(int off)
{
    int fd = card(), met, early, f;
    pid_t p;

    f = batch(fd, -1);
    ended(f, 1000);
    begin(off);
    arm(0, 9, 1, thread("ki915", 2));
    close(f);
    f = batch(fd, -1);
    met = holds(0, 4000);
    close(f);
    close(fd);
    p = child(unbind);
    early = freed(1, 700);
    met = met && let_go(0);
    waitpid(p, NULL, 0);
    ms(100);
    verdict("a card unbound at its thread's visit", off, met, early, ctl(5, 0, 0, 0) != 0,
            early ? "the card gone under the thread" : "the card gone after the visit");
    if (put("/sys/bus/pci/drivers/i915/bind", CARD) != 0) {
        printf("races: bind: %s\n", strerror(errno));
    }
}

/* ---- a buffer's handle beside its close ---- */

static int gem_fd;
static uint32_t gem_handle;

static void gem_close(void)
{
    struct { uint32_t handle, pad; } c = {gem_handle, 0};

    if (ioctl(gem_fd, _IOW('d', 9, c), &c) == 0) {
        shared[2]++;
    }
}

static void gem_busy(void)
{
    struct { uint32_t handle, busy; } b = {gem_handle, 0};

    shared[3] = ioctl(gem_fd, _IOWR('d', 0x57, b), &b) == 0 ? 1 : 2;
}

/* One process closes a handle, or for `look` asks whether its buffer is busy, and
 * a second closes it meanwhile: one close must succeed, and the first must not
 * go on with what the second freed. */
static void handle(int off, int look)
{
    struct create c = {4096, 0, 0};
    int met, early;
    pid_t p, q;

    gem_fd = card();
    if (ioctl(gem_fd, _IOWR('d', 0x5b, c), &c) != 0) {
        printf("races: create: %s\n", strerror(errno));
    }
    gem_handle = c.handle;
    begin(off);
    arm(0, look ? 18 : 17, 1, 0);
    p = child(look ? gem_busy : gem_close);
    met = holds(0, 1000);
    q = child(gem_close);
    early = freed(1, 200);
    met = met && let_go(0);
    waitpid(p, NULL, 0);
    waitpid(q, NULL, 0);
    if (look) {
        verdict("a buffer looked up as its handle closes", off, met, early, ctl(5, 0, 0, 0) != 0 || shared[2] != 1 || shared[3] != 1,
                ctl(5, 0, 0, 0) != 0 ? "freed before it was counted" : "counted first, and freed after its use");
    } else {
        verdict("one handle closed twice at once", off, met, early, ctl(5, 0, 0, 0) != 0 || shared[2] != 1,
                ctl(5, 0, 0, 0) != 0 ? "both closes took it" : "one close took it, the other found none");
    }
    close(gem_fd);
}

static void wedge(void)
{
    char path[64];
    int i;

    arm(0, 10, 1, getpid());
    for (i = 0; i < 16; i++) {
        snprintf(path, sizeof(path), "/sys/kernel/debug/dri/%d/i915_wedged", i);
        if (access(path, F_OK) == 0) {
            i = put(path, "0x1");
            if (i != 0) {
                printf("races: wedged: %s\n", strerror(-i));
            }
            return;
        }
    }
    printf("races: no i915_wedged\n");
}

/* The thread is stopped with the batch in hand, then the reset, and then the
 * thread goes on. */
static void reset(int off)
{
    int fd = card(), line = open("/sys/kernel/debug/sync/sw_sync", O_RDWR), met, early, f, n;
    struct sync_make m;
    uint32_t one = 1;
    pid_t p;

    f = batch(fd, -1);
    ended(f, 1000);
    close(f);
    memset(&m, 0, sizeof(m));
    m.value = 1;
    if (ioctl(line, _IOWR('W', 0, m), &m) != 0) {
        printf("races: sw_sync: %s\n", strerror(errno));
    }
    f = batch(fd, m.fence);
    if (ended(f, 20)) {
        printf("races: the batch did not wait for its fence\n");
    }
    begin(off);
    arm(1, 9, 1, thread("ki915", 2));
    if (ioctl(line, _IOW('W', 1, one), &one) != 0 || !ended(m.fence, 100)) {
        printf("races: the software fence did not signal: %s\n", strerror(errno));
    }
    met = holds(1, 1000);
    p = child(wedge);
    met = met && holds(0, 1000) && let_go(1);
    for (n = 0; n < 200 && ctl(5, 0, 0, 0) == 0; n++) {
        ms(1);
    }
    early = ctl(5, 0, 0, 0) != 0;
    met = met && let_go(0);
    waitpid(p, NULL, 0);
    n = ended(f, 1000);
    verdict("a batch let go in a reset", off, met, early, early || !n,
            early ? "given to the stopped ring" : n ? "given after the reset, and it ran" : "it NEVER RAN");
    close(f);
    close(m.fence);
    close(line);
    close(fd);
}

/* ---- ACPI's queue, semaphores and windows ---- */

static void queue_wait(void)
{
    ctl(6, 2, 0, 0);
}

static void queue(int off)
{
    int met, early;
    pid_t p;

    begin(off);
    arm(0, 11, 1, thread("kacpid", 2));
    ctl(6, 1, 0, 0);
    met = holds(0, 500);
    p = child(queue_wait);
    early = marked(1, 200);
    met = met && let_go(0);
    waitpid(p, NULL, 0);
    verdict("ACPI's queue looked at as a work begins", off, met, early, ctl(5, 0, 0, 0) != 0,
            early ? "idle, with a work in hand" : "idle once the work ended");
}

static void signal_held(void)
{
    arm(0, 12, 1, getpid());
    ctl(6, 4, 0, 0);
}

static void last_user(void)
{
    ctl(6, 5, 0, 0);
}

static void semaphore(int off)
{
    int met, early;
    pid_t a, b;

    begin(off);
    ctl(6, 3, 0, 0);
    a = fork();
    if (a == 0) {
        run_on(0, 0, 1);
        signal_held();
        _exit(0);
    }
    met = holds(0, 500);
    b = child(last_user);
    early = marked(1, 200);
    met = met && let_go(0);
    waitpid(a, NULL, 0);
    waitpid(b, NULL, 0);
    verdict("a semaphore deleted beside its signal", off, met, early, ctl(5, 0, 0, 0) != 0,
            early ? "deleted before the wake" : "deleted after the wake");
}

static long window;

static void map_it(void)
{
    ctl(6, 6, window, 0);
}

static void windows(int off)
{
    int met, early;
    char text[64];
    pid_t a, b;

    window = window ? window + 0x10000 : (long)0xFD800000ul; /* a page of its own each time */
    begin(off);
    a = fork();
    if (a == 0) {
        run_on(0, 0, 1);
        arm(0, 13, 1, getpid());
        map_it();
        _exit(0);
    }
    met = holds(0, 500);
    b = child(map_it);
    early = marked(1, 200);
    met = met && let_go(0);
    waitpid(a, NULL, 0);
    waitpid(b, NULL, 0);
    snprintf(text, sizeof(text), "%ld windows for one page", ctl(6, 7, window, 0));
    verdict("two maps of one page for ACPI", off, met, early, ctl(6, 7, window, 0) != 1, text);
}

/* ---- a device that leaves the virtio line under its handler ---- */

#define IDLE_DISK "0000:00:0a.0"

/* Read of the busy disk of the line, each time further on. */
static void read_disk(void)
{
    static char b[4096];
    int fd = open("/dev/disk2", O_RDONLY);

    if (fd < 0 || pread(fd, b, sizeof(b), (off_t)getpid() * 65536) < 0) {
        printf("races: disk2: %s\n", strerror(errno));
    }
}

static void unbind_disk(void)
{
    int rc = put("/sys/bus/pci/drivers/virtio-pci/unbind", IDLE_DISK);

    if (rc != 0) {
        printf("races: unbind: %s\n", strerror(-rc));
    }
}

static void line(int off)
{
    int met, early;
    pid_t a, b;

    run_on(0, 3 - again % 2, 3 - again % 2); /* the line's processor is not known */
    begin(off);
    arm(0, 14, 1, 0);
    a = fork();
    if (a == 0) {
        run_on(0, 0, 1);
        read_disk();
        _exit(0);
    }
    met = holds(0, 1000);
    b = child(unbind_disk);
    early = freed(1, 300);
    met = met && let_go(0);
    waitpid(b, NULL, 0);
    ms(50);
    kill(a, SIGKILL);
    waitpid(a, NULL, 0);
    verdict("a device that leaves the virtio line", off, met, early, ctl(5, 0, 0, 0) != 0,
            early ? "gone under the handler" : "gone after the handler");
    if (put("/sys/bus/pci/drivers/virtio-pci/bind", IDLE_DISK) != 0) {
        printf("races: bind: %s\n", strerror(errno));
    }
    run_on(0, 3, 3);
}

/* ---- the counts of the swap's writer and of kswapd ---- */

static void press(void)
{
    size_t n = 620u << 20, i;
    char *m = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    unsigned seed = (unsigned)getpid();
    int k;

    for (i = 0; i < n; i += 4096) { /* pages that compress to a half */
        for (k = 0; k < 2048; k += 4) {
            seed = seed * 1103515245u + 12345u;
            *(unsigned *)(m + i + k) = seed;
        }
    }
    for (;;) {
        for (i = 0; i < n; i += 4096) {
            m[i]++;
        }
    }
}

static void progress(int off)
{
    int met;
    pid_t p;

    if (swapon("/dev/disk1", 0) != 0) {
        printf("races: swapon: %s\n", strerror(errno));
    }
    begin(off);
    p = child(press);
    arm(0, 15, 2, thread("swapwrite", 2));
    met = holds(0, 12000);
    ms(off ? 900 : 100);
    met = met && let_go(0);
    ms(20);
    verdict("the writer's progress beside reclaim's", off, met, ctl(5, 0, 0, 0) != 0, ctl(5, 0, 0, 0) != 0,
            ctl(5, 0, 0, 0) != 0 ? "a count lost" : "no count lost");
    kill(p, SIGKILL);
    waitpid(p, NULL, 0);
    swapoff("/dev/disk1");
}

static void creep(void)
{
    size_t n = 620u << 20, i;
    char *m = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    for (i = 0; i < n && ctl(3, 0, 0, 0) != 1; i += 4096) {
        m[i] = 1;
    }
    for (;;) {
        ms(100);
    }
}

static void failures(int off)
{
    int met, n;
    char *m;
    pid_t p;

    begin(off);
    arm(0, 16, 1, thread("kswapd0", 2));
    p = child(creep);
    met = holds(0, 9000);
    kill(p, SIGKILL);
    waitpid(p, NULL, 0);
    for (n = 0; n < 300 && ctl(6, 22, 0, 0) != 0; n++) { /* until an allocation clears it */
        m = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        memset(m, 1, 65536);
        munmap(m, 65536);
        ms(1);
    }
    met = met && ctl(6, 22, 0, 0) == 0 && let_go(0);
    ms(20);
    verdict("kswapd's failures and their clear", off, met, 1, ctl(5, 0, 0, 0) != 0,
            ctl(5, 0, 0, 0) != 0 ? "the clear lost" : "the clear stands");
}

int main(void)
{
    static char line_text[512];
    const char *only;
    int on, fd;

    setvbuf(stdout, NULL, _IOLBF, 0);
    run_on(0, 3, 3);
    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
    put("/proc/sys/vm/dirty_writeback_centisecs", "20");
    put("/proc/sys/vm/dirty_expire_centisecs", "20");
    put("/proc/sys/vm/overcommit_memory", "1");
    only = "";
    fd = open("/proc/cmdline", O_RDONLY);
    if (fd >= 0 && read(fd, line_text, sizeof(line_text) - 1) > 0 && strstr(line_text, "rows=")) {
        only = strstr(line_text, "rows=") + 5;
    }
    close(fd);
    shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    for (on = 0; on < 2; on++) { /* first off, then on */
        for (again = !*only || strchr(only, 'a') ? 6 : 0; again > 0;) {
            events(on ? 0 : LIVE);
        }
        for (again = !*only || strchr(only, 'b') ? 6 : 0; again > 0;) {
            pressure(on ? 0 : PRESSURE);
        }
        for (again = !*only || strchr(only, 'c') ? 6 : 0; again > 0;) {
            flusher(on ? 0 : MOUNT, 0);
        }
        for (again = !*only || strchr(only, 'd') ? 6 : 0; again > 0;) {
            flusher(on ? 0 : PAGES, 1);
        }
        for (again = !*only || strchr(only, 'e') ? 6 : 0; again > 0;) {
            watchdog(on ? 0 : WATCHDOG);
        }
        for (again = !*only || strchr(only, 'f') ? 6 : 0; again > 0;) {
            mouse(on ? 0 : MOUSE);
        }
        for (again = !*only || strchr(only, 'g') ? 6 : 0; again > 0;) {
            reset(on ? 0 : RESET);
        }
        for (again = !*only || strchr(only, 'h') ? 6 : 0; again > 0;) {
            leave(on ? 0 : LEAVE);
        }
        for (again = !*only || strchr(only, 'i') ? 6 : 0; again > 0;) {
            queue(on ? 0 : QUEUE);
        }
        for (again = !*only || strchr(only, 'j') ? 6 : 0; again > 0;) {
            semaphore(on ? 0 : SEMAPHORE);
        }
        for (again = !*only || strchr(only, 'k') ? 6 : 0; again > 0;) {
            windows(on ? 0 : WINDOWS);
        }
        for (again = !*only || strchr(only, 'l') ? 6 : 0; again > 0;) {
            line(on ? 0 : LINE);
        }
        for (again = !*only || strchr(only, 'm') ? 6 : 0; again > 0;) {
            progress(on ? 0 : PROGRESS);
        }
        for (again = !*only || strchr(only, 'n') ? 6 : 0; again > 0;) {
            failures(on ? 0 : FAILURES);
        }
        for (again = !*only || strchr(only, 'o') ? 6 : 0; again > 0;) {
            handle(on ? 0 : TABLE, 0);
        }
        for (again = !*only || strchr(only, 'p') ? 6 : 0; again > 0;) {
            handle(on ? 0 : TABLE, 1);
        }
    }
    printf("races: %d rows, %d not met, %d wrong with the protections, %d without\n", rows, unmet, wrong[0],
           wrong[1]);
    printf("races: end\n");
    reboot(RB_POWER_OFF);
    return 0;
}
