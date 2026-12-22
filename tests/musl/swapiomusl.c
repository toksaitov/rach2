/**
 * swapiomusl: a manual check of swap's error paths (rach2/sys/mm/swap.h)
 * through the control file of the lag device, /sys/kernel/debug/block/lag
 * (rach2/sys/block/Readme.md): that a full swap, writes that fail, reads
 * that fail and reads that are held lose no page and hold no lock across
 * the wait.
 *
 * Usage: swapiomusl DEVICE
 *
 * DEVICE is a partition of disk 0 that mkswap(8) has prepared, on a boot
 * with `rach2.blocklag` on the line, so that every transfer of the area goes
 * through the lag device, and with `rach2.lagdeadline` long enough that a
 * held read is not given up at the request's deadline.
 *
 * Each region below is written with a pattern of its own in every word of
 * every page and checked whole, so that a page lost, zeroed, stale or read
 * from the wrong slot shows as a wrong word. The checker locks its own
 * memory and leaves the regions unlocked, so that only they and its
 * children's memory go to swap; the children that fill memory ask to be
 * the OOM killer's choice.
 *
 * * full: a region is written, then a child writes memory past RAM and
 *   swap together; the child is refused or killed, the swap was nearly
 *   full on the way, and the region reads back whole.
 * * write errors: with every write of the area failing, a child fills
 *   memory until it is killed; the writes failed and the region reads back
 *   whole, its pages kept in memory. Then with every 300th write failing,
 *   and then with none, children push the region to swap, and it reads back
 *   whole each time.
 * * read errors: a region is pushed to swap, and a child whose reads fail
 *   touches its pages: a read and a write of a page not in memory each end
 *   in SIGBUS with BUS_ADRERR at the page, and a write(2) from one in
 *   EFAULT. Once its reads pass again, the child and then the checker read
 *   every page whole.
 * * held read: a region is pushed to swap and the answers are held; a
 *   thread faults a page not in memory, whose read is held, then a second
 *   thread and a forked child fault the same page and wait for that read.
 *   While it is held the checker maps, protects and unmaps memory in the
 *   same space, reads its maps, forks, and moves data over a pipe and a
 *   loopback TCP connection. Once let go, one read has answered all three
 *   faults, and each reads the page whole.
 * * end: with every region unmapped, every slot is free and the swap cache
 *   empty, free memory with the kernel's caches is back where it was,
 *   swapoff succeeds and the reverse map has no stale or lost record.
 *
 * It prints SWAPIOMUSL OK and exits 0 when every check held, or SWAPIOMUSL
 * FAIL with the reason of each that failed and exits 1. Run it as root on a
 * machine of 128 MiB with no other area on, from the debug shell, with an
 * area of 16 MiB. The bounded fillers have room for the writer's queued
 * pages without reaching the rule of swap nearly full. Each row begins with
 * the pressure of its predecessor below the stall rule's limit.
 * Boot with
 *
 *     rach2.blocklag=1 rach2.lagdeadline=100000 rach2.rescue
 *
 * and at the shell's prompt type
 *
 *     exec /musl/swapiomusl /dev/disk0p1
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/swap.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE       4096ul
#define CHUNK      (1024ul * 1024ul)
#define REGION_MIB 1ul /* the rows' regions, pushed out in a few seconds */
#define HOLDER_MIB 2ul /* the full row's, a half of the area */
#define LAG_FILE   "/sys/kernel/debug/block/lag"

/* The failed checks. */
static int failures;

/* `free_or_cached`, in kB, once the area is on and before any region. */
static long free_at_start;

/** Record the failed check `what`. */
static void miss(const char *what)
{
    printf("SWAPIOMUSL FAIL (%s)\n", what);
    fflush(stdout);
    failures++;
}

/** Print the line `what` and push it out at once, so that a hang shows
 * where it is. */
static void say(const char *what)
{
    printf("swapiomusl: %s\n", what);
    fflush(stdout);
}

/** The number after `name` at the start of a line of the file `path`, or -1
 * when no line has it. */
static long field(const char *path, const char *name)
{
    char line[256];
    size_t n = strlen(name);
    long v = -1;
    FILE *f = fopen(path, "r");

    if (!f) {
        return -1;
    }
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, name, n) == 0 && (line[n] == ' ' || line[n] == ':')) {
            v = strtol(line + n + 1, NULL, 10);
            break;
        }
    }
    fclose(f);
    return v;
}

/** Wait a hundredth of a second before the next look at a count or a
 * state. */
static void nap(void)
{
    /* interval: counts and thread states are looked at every 10 ms */
    usleep(10000);
}

/** Read the whole percent of full pressure over the last ten seconds. */
static long full_pressure(void)
{
    char line[160];
    FILE *f = fopen("/proc/pressure/memory", "r");
    long full = -1;

    if (!f) {
        return -1;
    }
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "full avg10=", 11) == 0) {
            full = strtol(line + 11, NULL, 10);
            break;
        }
    }
    fclose(f);
    return full;
}

/** Begin a new fill after the previous one has given back its slots and
 * the full pressure is under 25%, half the stall rule's limit, so that the
 * rule's one-second sample has seen the end of the shortage. The rows
 * read their regions whole before this, so their pages need no slot. */
static void between_fills(void)
{
    long total = field("/proc/meminfo", "SwapTotal"), full;
    unsigned int looks = 0;

    for (;;) {
        full = full_pressure();
        if (full < 0 || total <= 0) {
            miss("cannot read swap or memory pressure");
            return;
        }
        if (field("/proc/meminfo", "SwapFree") == total &&
            field("/proc/meminfo", "SwapCached") == 0 && full < 25) {
            return;
        }
        if (++looks % 200 == 0) {
            printf("swapiomusl: waiting before the next fill: full %ld%%, SwapFree %ld kB\n", full,
                   field("/proc/meminfo", "SwapFree"));
            fflush(stdout);
        }
        nap();
    }
}

/** The value `name` of the lag device's control file, or -1. */
static long lag(const char *name)
{
    return field(LAG_FILE, name);
}

/** Write the command `cmd` to the lag device's control file: 0 or -1. */
static int lag_set(const char *cmd)
{
    int fd = open(LAG_FILE, O_WRONLY);
    ssize_t n;

    if (fd < 0) {
        return -1;
    }
    n = write(fd, cmd, strlen(cmd));
    close(fd);
    return n == (ssize_t)strlen(cmd) ? 0 : -1;
}

/** Write `cmd` to the control file, and miss when it is refused. */
static void lag_must(const char *cmd)
{
    char why[96];

    if (lag_set(cmd) != 0) {
        snprintf(why, sizeof(why), "the lag device refused \"%s\": errno %d", cmd, errno);
        miss(why);
    }
}

/** Write `value` to /proc/self/oom_score_adj. */
static void oom_adj(const char *value)
{
    int fd = open("/proc/self/oom_score_adj", O_WRONLY);

    if (fd >= 0) {
        (void)write(fd, value, strlen(value));
        close(fd);
    }
}

/** Print the counts of swap and of the lag device after `what`. */
static void progress(const char *what)
{
    printf("swapiomusl: %s: pswpout %ld, pswpin %ld, SwapFree %ld kB of %ld, SwapCached %ld kB, "
           "MemFree %ld kB; lag reads %ld, writes %ld, failed %ld and %ld\n",
           what, field("/proc/vmstat", "pswpout"), field("/proc/vmstat", "pswpin"),
           field("/proc/meminfo", "SwapFree"), field("/proc/meminfo", "SwapTotal"),
           field("/proc/meminfo", "SwapCached"), field("/proc/meminfo", "MemFree"), lag("reads"),
           lag("writes"), lag("writes_failed"), lag("reads_failed"));
    fflush(stdout);
}

/** Print where memory is after `what`: the free frames and the kernel's
 * caches, which grow as the rows open files, sockets and pipes. */
static void memory(const char *what)
{
    printf("swapiomusl: %s: MemFree %ld kB, Buffers %ld, Cached %ld, Slab %ld, anon %ld, "
           "Unevictable %ld\n",
           what, field("/proc/meminfo", "MemFree"), field("/proc/meminfo", "Buffers"),
           field("/proc/meminfo", "Cached"), field("/proc/meminfo", "Slab"),
           field("/proc/meminfo", "Active(anon)") + field("/proc/meminfo", "Inactive(anon)"),
           field("/proc/meminfo", "Unevictable"));
    fflush(stdout);
}

/** Free memory with the kernel's caches, in kB: what every frame the rows
 * took comes back to, though the heap keeps the pages it grew by. */
static long free_or_cached(void)
{
    return field("/proc/meminfo", "MemFree") + field("/proc/meminfo", "Buffers") +
           field("/proc/meminfo", "Cached") + field("/proc/meminfo", "Slab");
}

/* ---- regions and their patterns ---- */

struct region {
    unsigned char *base;
    unsigned long pages;
    uint32_t seed;
};

/** The word `w` of the page at `p` under the pattern `seed`. */
static uint32_t word(const void *p, unsigned long w, uint32_t seed)
{
    unsigned long page = (unsigned long)(uintptr_t)p / PAGE;

    return (uint32_t)(page * 2654435761ul) ^ (uint32_t)(w * 40503ul) ^ seed;
}

/** Write the page at `p` with the pattern `seed`. */
static void fill_page(unsigned char *p, uint32_t seed)
{
    volatile uint32_t *w = (volatile uint32_t *)p;
    unsigned long i;

    for (i = 0; i < PAGE / 4; i++) {
        w[i] = word(p, i, seed);
    }
}

/** Whether the page at `p` holds the pattern `seed`; the first wrong word's
 * index and value in `*at` and `*got` when it does not. */
static int page_holds(const unsigned char *p, uint32_t seed, unsigned long *at, uint32_t *got)
{
    const volatile uint32_t *w = (const volatile uint32_t *)p;
    unsigned long i;

    for (i = 0; i < PAGE / 4; i++) {
        uint32_t v = w[i];

        if (v != word(p, i, seed)) {
            *at = i;
            *got = v;
            return 0;
        }
    }
    return 1;
}

/** Map `mib` MiB of anonymous memory, unlocked, and write it with `seed`: 0
 * or -1. */
static int region_make(struct region *r, unsigned long mib, uint32_t seed)
{
    unsigned long i;

    r->pages = mib * (CHUNK / PAGE);
    r->seed = seed;
    r->base =
        mmap(NULL, r->pages * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (r->base == MAP_FAILED) {
        r->base = NULL;
        return -1;
    }
    (void)munlock(r->base, r->pages * PAGE);
    for (i = 0; i < r->pages; i++) {
        fill_page(r->base + i * PAGE, seed);
    }
    return 0;
}

/** Unmap the region `r`. */
static void region_drop(struct region *r)
{
    if (r->base) {
        munmap(r->base, r->pages * PAGE);
        r->base = NULL;
    }
}

/** Check every page of `r` against its pattern, and miss with `what` and the
 * first wrong word when one is wrong. Returns the pages that were wrong. */
static unsigned long region_check(const struct region *r, const char *what)
{
    unsigned long i, at = 0, wrong = 0, first = 0;
    uint32_t got = 0, first_got = 0;
    char why[200];

    for (i = 0; i < r->pages; i++) {
        if (!page_holds(r->base + i * PAGE, r->seed, &at, &got)) {
            if (wrong++ == 0) {
                first = i * (PAGE / 4) + at;
                first_got = got;
            }
        }
    }
    if (wrong) {
        snprintf(why, sizeof(why), "%s: %lu of %lu pages wrong, the first at word %lu: 0x%08x",
                 what, wrong, r->pages, first, (unsigned)first_got);
        miss(why);
    }
    return wrong;
}

/** The pages of `r` not in memory by mincore(2), up to `most`, into
 * `pages`: their count. */
static unsigned long region_out(const struct region *r, unsigned long *pages, unsigned long most)
{
    static unsigned char in[REGION_MIB * (CHUNK / PAGE)];
    unsigned long i, n = 0;

    if (r->pages > sizeof(in) || mincore(r->base, r->pages * PAGE, in) != 0) {
        return 0;
    }
    for (i = 0; i < r->pages && n < most; i++) {
        if (!(in[i] & 1)) {
            pages[n++] = i;
        }
    }
    return n;
}

/* ---- children that fill memory ---- */

/* The least SwapFree a filler saw, in kB, in memory it shares with the
 * checker. */
static volatile long *least_swap_free;

/**
 * Fork a child that writes 1 MiB chunks of anonymous memory, unlocked,
 * until pswpout has grown by `pages` since the call or `most_mib` MiB are
 * written, recording the least SwapFree it sees. The child asks to be the
 * OOM killer's choice. Returns its wait status, or -1.
 */
static int fill(long pages, unsigned long most_mib)
{
    long out0 = field("/proc/vmstat", "pswpout");
    int status = 0;
    pid_t pid = fork();

    if (pid == 0) {
        unsigned long c, i;

        munlockall();
        oom_adj("1000");
        for (c = 0; c < most_mib; c++) {
            unsigned char *p =
                mmap(NULL, CHUNK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            long swap_free;

            if (p == MAP_FAILED) {
                _exit(3);
            }
            for (i = 0; i < CHUNK / PAGE; i++) {
                fill_page(p + i * PAGE, 0x2468ace0u);
            }
            swap_free = field("/proc/meminfo", "SwapFree");
            if (swap_free >= 0 && swap_free < *least_swap_free) {
                *least_swap_free = swap_free;
            }
            if (field("/proc/vmstat", "pswpout") - out0 >= pages) {
                _exit(0);
            }
        }
        _exit(2);
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid) {
        return -1;
    }
    return status;
}

/** Push about `pages` pages to swap by a filler that ends by itself, and
 * miss with `what` when it does not. */
static void push(long pages, const char *what)
{
    long mem = field("/proc/meminfo", "MemTotal") / 1024;
    int status;
    char why[160];

    between_fills();
    status = fill(pages, (unsigned long)mem * 2u);
    if (status < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        snprintf(why, sizeof(why), "%s: the filler that pushes %ld pages to swap ended with 0x%x",
                 what, pages, status);
        miss(why);
    }
}

/* ---- the rows ---- */

/** A full swap: a filler writes past RAM and swap and is refused or killed,
 * and the region written before reads back whole. */
static void row_full(void)
{
    long mem = field("/proc/meminfo", "MemTotal") / 1024,
         swap = field("/proc/meminfo", "SwapTotal"), kills = field("/proc/vmstat", "oom_kill_swap");
    struct region r;
    int status;
    char why[160];

    say("full: a region of 2 MiB, then a filler past RAM and swap");
    if (region_make(&r, HOLDER_MIB, 0x13579bdfu) != 0) {
        miss("full: the region could not be mapped");
        return;
    }
    *least_swap_free = swap;
    status = fill(1L << 30, (unsigned long)(mem + swap / 1024) + 64u);
    snprintf(why, sizeof(why), "full: the filler ended with 0x%x, the least SwapFree it saw %ld kB",
             status, *least_swap_free);
    say(why);
    if (status < 0 || !((WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL) ||
                        (WIFEXITED(status) && WEXITSTATUS(status) == 3))) {
        miss("full: the filler was neither killed nor refused memory");
    }
    if (*least_swap_free > swap / 4 && field("/proc/vmstat", "oom_kill_swap") <= kills) {
        miss("full: the swap was not nearly full when the filler ended");
    }
    progress("full: after the filler");
    region_check(&r, "full: the region after the filler");
    progress("full: after the check");
    region_drop(&r);
}

/** Writes that fail: every one, then every 300th, then none; the region
 * reads back whole after each. The lag device moves a page a request,
 * and the writer may retry a whole run of up to 256 pages when one fails.
 * The period is longer than a run, and the fill asks for 512 pages, so
 * at least one write fails and some runs can finish. */
static void row_write_errors(void)
{
    long mem = field("/proc/meminfo", "MemTotal") / 1024,
         swap = field("/proc/meminfo", "SwapTotal");
    long failed0 = lag("writes_failed"), out0;
    struct region r;
    int status;
    char why[160];

    say("write errors: a region of 1 MiB, then a filler while every write fails");
    if (region_make(&r, REGION_MIB, 0x5a5a1234u) != 0) {
        miss("write errors: the region could not be mapped");
        return;
    }
    between_fills();
    lag_must("fail_writes 1");
    out0 = field("/proc/vmstat", "pswpout");
    status = fill(1L << 30, (unsigned long)(mem + swap / 1024) + 64u);
    snprintf(why, sizeof(why), "write errors: the filler ended with 0x%x", status);
    say(why);
    if (status < 0 || !((WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL) ||
                        (WIFEXITED(status) && WEXITSTATUS(status) == 3))) {
        miss("write errors: the filler was neither killed nor refused memory");
    }
    progress("write errors: every write failing");
    if (lag("writes_failed") <= failed0) {
        miss("write errors: no write failed");
    }
    if (field("/proc/vmstat", "pswpout") != out0) {
        miss("write errors: pswpout grew while every write failed");
    }
    region_check(&r, "write errors: the region while every write fails");

    say("write errors: every 300th write fails while a filler pushes the region out");
    failed0 = lag("writes_failed");
    lag_must("fail_writes 300");
    push(2 * (long)r.pages, "write errors: every 300th");
    progress("write errors: every 300th write failing");
    if (lag("writes_failed") <= failed0) {
        miss("write errors: no 300th write failed");
    }
    region_check(&r, "write errors: the region while every 300th write fails");

    say("write errors: no write fails while a filler pushes the region out");
    lag_must("fail_writes 0");
    push((long)r.pages, "write errors: none");
    progress("write errors: none failing");
    region_check(&r, "write errors: the region once the writes pass");
    region_drop(&r);
}

static sigjmp_buf bus_jump;
static void *volatile bus_addr;
static volatile int bus_code;

/** The SIGBUS handler: record the address and the code, and go back. */
static void on_bus(int sig, siginfo_t *info, void *context)
{
    (void)sig;
    (void)context;
    bus_addr = info->si_addr;
    bus_code = info->si_code;
    siglongjmp(bus_jump, 1);
}

/* What the child of the read errors' row found, written to the checker. */
struct read_report {
    int read_bus;              /* reads that ended in SIGBUS at the page, BUS_ADRERR */
    int read_cached;           /* reads of a page the swap cache still had, which read whole */
    int read_wrong;            /* reads that ended otherwise, or read a wrong page */
    int write_bus;             /* the write that ended in SIGBUS at the page */
    int call_efault;           /* the write(2) from a page that ended in EFAULT */
    int call_other;            /* errno of a write(2) that ended otherwise, or -1 for success */
    unsigned long wrong_after; /* pages wrong once the reads passed again */
};

/**
 * Touch the page at `p` by a read, or a write of a word when `write`: 1
 * when it ended in SIGBUS with BUS_ADRERR at an address in the page, 0 when
 * it passed, -1 when it ended in another SIGBUS.
 */
static int touch(unsigned char *p, int write)
{
    if (sigsetjmp(bus_jump, 1) != 0) {
        return bus_code == BUS_ADRERR && (unsigned char *)bus_addr >= p &&
                       (unsigned char *)bus_addr < p + PAGE
                   ? 1
                   : -1;
    }
    if (write) {
        *(volatile uint32_t *)(p + 8) = 0xdeadbeefu;
    } else {
        (void)*(volatile uint32_t *)(p + 8);
    }
    return 0;
}

/** The child of the read errors' row: as `row_read_errors` says. */
static void read_child(const struct region *r, const unsigned long *out, unsigned long n, int go,
                       int report)
{
    struct read_report rep;
    struct sigaction sa;
    unsigned long i, at, failed[2] = {0, 0};
    uint32_t got;
    int pipefd[2];
    char c;

    memset(&rep, 0, sizeof(rep));
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_bus;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGBUS, &sa, NULL);
    if (read(go, &c, 1) != 1 || pipe(pipefd) != 0) {
        _exit(2);
    }
    for (i = 0; i < n; i++) {
        int t = touch(r->base + out[i] * PAGE, 0);

        if (t > 0) {
            if (rep.read_bus < 2) {
                failed[rep.read_bus] = out[i];
            }
            rep.read_bus++;
        } else if (t == 0 && page_holds(r->base + out[i] * PAGE, r->seed, &at, &got)) {
            rep.read_cached++;
        } else {
            rep.read_wrong++;
        }
    }
    /* Two pages whose read failed, and so are in no cache: a write to one,
     * and a write(2) from the other, need their reads too. */
    rep.call_other = -1;
    if (rep.read_bus >= 2) {
        rep.write_bus = touch(r->base + failed[0] * PAGE, 1);
        errno = 0;
        if (write(pipefd[1], r->base + failed[1] * PAGE, PAGE) < 0) {
            rep.call_efault = errno == EFAULT;
            rep.call_other = errno == EFAULT ? 0 : errno;
        }
    }
    if (write(report, &rep, sizeof(rep)) != (ssize_t)sizeof(rep) || read(go, &c, 1) != 1) {
        _exit(2);
    }
    for (i = 0; i < r->pages; i++) {
        if (!page_holds(r->base + i * PAGE, r->seed, &at, &got)) {
            rep.wrong_after++;
        }
    }
    _exit(write(report, &rep, sizeof(rep)) == (ssize_t)sizeof(rep) ? 0 : 2);
}

/**
 * Reads that fail: a region pushed to swap, and a child whose reads fail
 * touches its pages that are not in memory, which end in SIGBUS, and makes
 * a write(2) from one, which ends in EFAULT; once its reads pass, the child
 * reads every page whole, and so does the checker.
 */
static void row_read_errors(void)
{
    static unsigned long out[64];
    struct read_report rep;
    struct region r;
    unsigned long n;
    long failed0 = lag("reads_failed");
    int go[2], report[2], status = 0;
    char why[200], cmd[32];
    pid_t pid;

    say("read errors: a region of 1 MiB pushed to swap");
    if (region_make(&r, REGION_MIB, 0x0badf00du) != 0) {
        miss("read errors: the region could not be mapped");
        return;
    }
    push((long)r.pages, "read errors");
    n = region_out(&r, out, sizeof(out) / sizeof(out[0]));
    snprintf(why, sizeof(why), "read errors: %lu pages of the region are not in memory", n);
    say(why);
    if (n < 16) {
        miss("read errors: too few pages of the region went to swap");
        region_drop(&r);
        return;
    }
    if (pipe(go) != 0 || pipe(report) != 0) {
        miss("read errors: no pipe");
        region_drop(&r);
        return;
    }
    pid = fork();
    if (pid == 0) {
        close(go[1]);
        close(report[0]);
        read_child(&r, out, n, go[0], report[1]);
    }
    close(go[0]);
    close(report[1]);
    snprintf(cmd, sizeof(cmd), "fail_reads %d", (int)pid);
    lag_must(cmd);
    if (pid < 0 || write(go[1], "g", 1) != 1 ||
        read(report[0], &rep, sizeof(rep)) != (ssize_t)sizeof(rep)) {
        miss("read errors: the child did not report");
        lag_must("fail_reads 0");
        region_drop(&r);
        return;
    }
    lag_must("fail_reads 0");
    snprintf(why, sizeof(why),
             "read errors: %d reads ended in SIGBUS, %d read whole from the swap cache, %d "
             "otherwise; the write %d, the write(2) %s (errno %d)",
             rep.read_bus, rep.read_cached, rep.read_wrong, rep.write_bus,
             rep.call_efault ? "EFAULT" : "not EFAULT", rep.call_other);
    say(why);
    if (rep.read_bus == 0 || rep.read_wrong != 0) {
        miss("read errors: a read that failed did not end in SIGBUS at its page");
    }
    if (rep.write_bus != 1) {
        miss("read errors: a write whose read failed did not end in SIGBUS at its page");
    }
    if (!rep.call_efault) {
        miss("read errors: a write(2) from a page whose read failed did not end in EFAULT");
    }
    if (lag("reads_failed") - failed0 < rep.read_bus + 2) {
        miss("read errors: the lag device failed fewer reads than ended in SIGBUS");
    }
    if (write(go[1], "g", 1) != 1 || read(report[0], &rep, sizeof(rep)) != (ssize_t)sizeof(rep) ||
        waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        miss("read errors: the child did not read the region back");
    } else if (rep.wrong_after != 0) {
        snprintf(why, sizeof(why), "read errors: %lu pages wrong in the child once reads passed",
                 rep.wrong_after);
        miss(why);
    }
    close(go[1]);
    close(report[0]);
    progress("read errors: after the child");
    region_check(&r, "read errors: the region in the checker");
    region_drop(&r);
}

/** Wait until the swap writer has written nothing for ten looks and no
 * answer of the lag device is outstanding, so that a held read does not
 * wait behind writes for room in the request pool. */
static void quiet(void)
{
    long writes = lag("writes");
    int same = 0;

    while (same < 10) {
        nap();
        if (lag("writes") == writes && lag("waiting") == 0) {
            same++;
        } else {
            writes = lag("writes");
            same = 0;
        }
    }
}

/* The page the held read's faults touch, and what each found. */
static unsigned char *held_page;
static uint32_t held_seed;
static volatile pid_t held_tid[2];
static volatile int held_ok[2] = {-1, -1};

/* The index each thread of the held read is given. */
static int held_index[2] = {0, 1};

/** A thread of the held read, `arg` pointing to its index: fault the page,
 * then check it whole. */
static void *held_thread(void *arg)
{
    int k = *(int *)arg;
    unsigned long at;
    uint32_t got;

    held_tid[k] = (pid_t)syscall(SYS_gettid);
    held_ok[k] = page_holds(held_page, held_seed, &at, &got);
    return NULL;
}

/** The state letter of thread `tid` of process `pid` from its stat, or 0. */
static char thread_state(pid_t pid, pid_t tid)
{
    char path[64], line[512], *close_paren;
    FILE *f;

    snprintf(path, sizeof(path), "/proc/%d/task/%d/stat", (int)pid, (int)tid);
    f = fopen(path, "r");
    if (!f) {
        return 0;
    }
    if (!fgets(line, sizeof(line), f)) {
        fclose(f);
        return 0;
    }
    fclose(f);
    close_paren = strrchr(line, ')');
    return close_paren && close_paren[1] == ' ' ? close_paren[2] : 0;
}

/** Wait until the held read's thread `k` has started and sleeps
 * uninterruptibly. */
static void wait_asleep(int k)
{
    while (held_tid[k] == 0 || thread_state(getpid(), held_tid[k]) != 'D') {
        nap();
    }
}

/** While the read is held: map, write, protect and unmap memory in the
 * space whose threads wait, and read its maps, which take its regions'
 * lock to write and to read. */
static void held_space(void)
{
    unsigned char *m;
    char line[256];
    FILE *f;

    say("held read: mmap, write, mprotect and munmap in the same space");
    m = mmap(NULL, CHUNK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) {
        miss("held read: mmap failed");
    } else {
        memset(m, 0x5a, CHUNK);
        if (mprotect(m, CHUNK, PROT_READ) != 0 || munmap(m, CHUNK) != 0) {
            miss("held read: mprotect or munmap failed");
        }
    }
    say("held read: the space's maps");
    f = fopen("/proc/self/maps", "r");
    if (!f || !fgets(line, sizeof(line), f)) {
        miss("held read: /proc/self/maps read nothing");
    }
    if (f) {
        fclose(f);
    }
}

/** While the read is held: fork a child that ends, and carry a page over
 * a pipe. */
static void held_process(void)
{
    unsigned char buf[4096], back[4096];
    int k, pipefd[2], status = 0;
    pid_t pid;

    say("held read: fork and wait");
    pid = fork();
    if (pid == 0) {
        _exit(7);
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 7) {
        miss("held read: a forked child did not end");
    }
    say("held read: a pipe");
    for (k = 0; k < (int)sizeof(buf); k++) {
        buf[k] = (unsigned char)(k * 7);
    }
    if (pipe(pipefd) != 0) {
        miss("held read: no pipe");
        return;
    }
    if (write(pipefd[1], buf, sizeof(buf)) != (ssize_t)sizeof(buf) ||
        read(pipefd[0], back, sizeof(back)) != (ssize_t)sizeof(back) ||
        memcmp(buf, back, sizeof(buf)) != 0) {
        miss("held read: the pipe did not carry its data");
    }
    close(pipefd[0]);
    close(pipefd[1]);
}

/** Carry a page from the connected socket `c` to `d`: 0 or -1. */
static int tcp_carry(int c, int d)
{
    unsigned char buf[4096], back[4096];
    ssize_t got = 0, r = 0;
    int k;

    for (k = 0; k < (int)sizeof(buf); k++) {
        buf[k] = (unsigned char)(k * 13);
    }
    if (send(c, buf, sizeof(buf), 0) != (ssize_t)sizeof(buf)) {
        return -1;
    }
    while (got < (ssize_t)sizeof(back) &&
           (r = recv(d, back + got, sizeof(back) - (size_t)got, 0)) > 0) {
        got += r;
    }
    return got == (ssize_t)sizeof(back) && memcmp(buf, back, sizeof(buf)) == 0 ? 0 : -1;
}

/** While the read is held: a loopback TCP connection that carries a
 * page. */
static void held_tcp(void)
{
    struct sockaddr_in a;
    socklen_t alen = sizeof(a);
    int s, c, d = -1;
    char why[96];

    say("held read: a loopback TCP connection");
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    s = socket(AF_INET, SOCK_STREAM, 0);
    c = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0 || c < 0 || bind(s, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(s, 1) != 0 ||
        getsockname(s, (struct sockaddr *)&a, &alen) != 0 ||
        connect(c, (struct sockaddr *)&a, sizeof(a)) != 0 || (d = accept(s, NULL, NULL)) < 0) {
        snprintf(why, sizeof(why), "held read: no loopback TCP connection: errno %d", errno);
        miss(why);
    } else if (tcp_carry(c, d) != 0) {
        miss("held read: the loopback TCP connection did not carry its page");
    }
    if (d >= 0) {
        close(d);
    }
    if (s >= 0) {
        close(s);
    }
    if (c >= 0) {
        close(c);
    }
}

/**
 * With the answers held, start the first thread on each page of `out` in
 * turn until its fault waits for a read: 1 then, with the lag's reads
 * before it in `*reads0`; 0 when every page's frame was still in the swap
 * cache, whose fault reads nothing and whose thread ends.
 */
static int held_first(const struct region *r, const unsigned long *out, unsigned long n,
                      pthread_t *t, long *reads0)
{
    unsigned long i;

    for (i = 0; i < n; i++) {
        held_page = r->base + out[i] * PAGE;
        held_ok[0] = -1;
        held_tid[0] = 0;
        *reads0 = lag("reads");
        if (pthread_create(t, NULL, held_thread, &held_index[0]) != 0) {
            miss("held read: no thread");
            return 0;
        }
        while (held_ok[0] < 0 && lag("reads") == *reads0) {
            nap();
        }
        if (held_ok[0] < 0) {
            return 1;
        }
        pthread_join(*t, NULL);
        if (!held_ok[0]) {
            miss("held read: a page from the swap cache read wrong");
        }
    }
    return 0;
}

/** Fork the child of the held read, which faults the page once told to on
 * `go` and exits 0 when it reads whole. */
static pid_t held_child(int go)
{
    unsigned long at;
    uint32_t got;
    char c;
    pid_t pid = fork();

    if (pid == 0) {
        if (read(go, &c, 1) != 1) {
            _exit(2);
        }
        _exit(page_holds(held_page, held_seed, &at, &got) ? 0 : 1);
    }
    return pid;
}

/**
 * While the first thread's read is held: the second thread and the child
 * fault the same page and wait for that read, the checker works, and the
 * read is let go: 0, or -1 when the second fault could not be started.
 */
static int held_share(pthread_t *t, pid_t *child, long reads0)
{
    int go[2];
    char why[160];

    wait_asleep(0);
    snprintf(why, sizeof(why), "held read: the first fault waits for its read, lag waiting %ld",
             lag("waiting"));
    say(why);
    if (pipe(go) != 0) {
        return -1;
    }
    *child = held_child(go[0]);
    if (pthread_create(t, NULL, held_thread, &held_index[1]) != 0 || *child < 0 ||
        write(go[1], "g", 1) != 1) {
        miss("held read: no second thread or child");
        return -1;
    }
    close(go[0]);
    close(go[1]);
    wait_asleep(1);
    while (thread_state(*child, *child) != 'D') {
        nap();
    }
    say("held read: the second thread and the child wait too");
    if (lag("reads") != reads0 + 1) {
        snprintf(why, sizeof(why), "held read: three faults made %ld reads while held",
                 lag("reads") - reads0);
        miss(why);
    }
    held_space();
    held_process();
    held_tcp();
    if (lag("reads") != reads0 + 1) {
        miss("held read: the work while held read from swap");
    }
    return 0;
}

/**
 * A held read: a region pushed to swap; with the answers held, a thread
 * faults a page not in memory, and a second thread and a forked child
 * fault the same page and wait for its one read while the checker works;
 * let go, the one read answers all three, and each reads the page whole.
 */
static void row_held(void)
{
    static unsigned long out[64];
    struct region r;
    pthread_t t[2];
    long reads0 = 0;
    int status = 0, shared;
    char why[160];
    pid_t child = -1;

    say("held read: a region of 1 MiB pushed to swap");
    if (region_make(&r, REGION_MIB, 0x600dcafeu) != 0) {
        miss("held read: the region could not be mapped");
        return;
    }
    push((long)r.pages, "held read");
    held_seed = r.seed;
    quiet();
    lag_must("hold 1");
    if (!held_first(&r, out, region_out(&r, out, sizeof(out) / sizeof(out[0])), &t[0], &reads0)) {
        miss("held read: no page of the region waited for a read");
        lag_must("hold 0");
        region_drop(&r);
        return;
    }
    shared = held_share(&t[1], &child, reads0);
    lag_must("hold 0");
    pthread_join(t[0], NULL);
    if (shared == 0) {
        pthread_join(t[1], NULL);
    }
    if (child > 0 &&
        (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0)) {
        snprintf(why, sizeof(why), "held read: the child read the page wrong: 0x%x", status);
        miss(why);
    }
    if (held_ok[0] != 1 || (shared == 0 && held_ok[1] != 1)) {
        miss("held read: a thread read the page wrong");
    }
    snprintf(why, sizeof(why), "held read: lag reads +%ld for the three faults",
             lag("reads") - reads0);
    say(why);
    if (lag("reads") != reads0 + 1) {
        miss("held read: the three faults did not share one read");
    }
    progress("held read: after");
    region_check(&r, "held read: the region");
    region_drop(&r);
}

/** The end: every slot free, the swap cache empty, free memory with the
 * kernel's caches back, and swapoff gives the area back. */
static void row_end(const char *device)
{
    long total = field("/proc/meminfo", "SwapTotal"), looks = 0, mem_free;
    char why[200];

    say("end: every slot and frame free again");
    while (field("/proc/meminfo", "SwapFree") != total ||
           field("/proc/meminfo", "SwapCached") != 0) {
        if (++looks % 200 == 0) {
            progress("end: waiting for the slots");
        }
        nap();
    }
    mem_free = free_or_cached();
    progress("end: before swapoff");
    memory("end: before swapoff");
    if (mem_free < free_at_start - 256) {
        snprintf(why, sizeof(why),
                 "end: free memory and the caches %ld kB, %ld kB below the start's", mem_free,
                 free_at_start - mem_free);
        miss(why);
    }
    if (swapoff(device) != 0) {
        snprintf(why, sizeof(why), "end: swapoff %s: errno %d", device, errno);
        miss(why);
    }
    if (field("/proc/meminfo", "RmapStale") != 0 || field("/proc/meminfo", "RmapLost") != 0) {
        miss("end: the reverse map has stale or lost records");
    }
}

/** The checker: every row, with its own memory locked. */
static int checker(const char *device)
{
    char why[160];

    oom_adj("-1000");
    if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
        snprintf(why, sizeof(why), "mlockall: errno %d", errno);
        miss(why);
    }
    least_swap_free = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (least_swap_free == MAP_FAILED) {
        miss("no shared page");
        return 1;
    }
    if (swapon(device, 0) != 0) {
        snprintf(why, sizeof(why), "swapon %s: errno %d", device, errno);
        miss(why);
        return 1;
    }
    if (field("/proc/meminfo", "SwapTotal") < 16 * 1024 - 4) {
        miss("the swap area must be at least 16 MiB");
        swapoff(device);
        return 1;
    }
    if (lag_set("lag 1") != 0 || lag_set("hold 0") != 0) {
        miss("the lag device's control file is not there: boot with rach2.blocklag");
        swapoff(device);
        return 1;
    }
    free_at_start = free_or_cached();
    progress("start");
    memory("start");
    row_full();
    row_write_errors();
    row_read_errors();
    row_held();
    row_end(device);
    return failures != 0;
}

int main(int argc, char **argv)
{
    int status = 0;
    pid_t pid;

    if (argc != 2) {
        fprintf(stderr, "usage: swapiomusl DEVICE\n");
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    /* Its own pages stay out of swap, so that the end finds every slot
     * free. */
    if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
        miss("mlockall of the first process");
    }
    pid = fork();
    if (pid == 0) {
        _exit(checker(argv[1]));
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid) {
        miss("the checker did not start");
    }
    /* Whatever ended the checker, the device fails and holds nothing now. */
    lag_set("fail_writes 0");
    lag_set("fail_reads 0");
    lag_set("hold 0");
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        printf("SWAPIOMUSL FAIL (the checker ended with 0x%x)\n", status);
        return 1;
    }
    printf("SWAPIOMUSL OK\n");
    return 0;
}
