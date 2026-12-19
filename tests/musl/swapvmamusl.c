/**
 * swapvmamusl: a manual check that pages written to a swap area
 * (rach2/sys/mm/swap.h) come back whole through mprotect(2) and mremap(2),
 * whose changes move, keep or free the swap entries of the pages that are
 * out of memory.
 *
 * Usage: swapvmamusl DEVICE [ROUNDS]
 *
 * DEVICE is a block device or a file that mkswap(8) has prepared, with room
 * for BALLAST_TIMES times the machine's memory. Each of ROUNDS rounds, 2 when
 * it is not given, lays out a range of RANGE_PAGES pages for each case below,
 * each page holding a pattern of its round, its case, its page and its
 * version, which no other page and no page of zeros matches, and pushes the
 * ranges out of memory. A push is a process of this program's own,
 * `swapvmamusl -b MOST EXTRA`, which writes anonymous ballast until at most
 * an OUT_SHARE-th of each range's pages is in memory (mincore(2)), then EXTRA
 * MiB more, so that a page read back after the push went longer ago than the
 * working set holds and does not join an active list (rach2/sys/mm/lru.h).
 * The ballast is another process's since reclaim passes over the pages of
 * the space whose own fault is reclaiming (`rmap_unmap_as`), and its bound is
 * BALLAST_TIMES memories since a scan passes over the pages it meets while
 * the swap writer is behind, so that each pass over the lists leaves a share
 * of them. Then, on each range while its pages are out:
 *
 *     moved          moved by MREMAP_FIXED to an address whose page tables
 *                    differ from the old one's
 *     moved, shrunk  moved the same way to half its length
 *     shrunk         cut in place; a new mapping over the cut reads zeros
 *     grown          grown in place; the new pages read zeros
 *     grown, moved   grown where it cannot grow in place, so that it moves
 *     split          its middle third moved elsewhere
 *     read-only      its middle half made read-only: a write there faults
 *                    before the page is read back and after
 *     writable       made read-only, half its pages read back, made writable
 *                    and written
 *     none           made PROT_NONE, where a read and a write fault, then
 *                    read-only in part and writable again
 *     again          read back read-only, swapped out again, made writable,
 *                    written, and swapped out a third time
 *     shared         shared with a forked child; the parent reads it back
 *                    read-only, makes it writable, writes it, moves it and
 *                    swaps it out again, and the child's copy keeps the
 *                    first pattern
 *     raced          one thread reads a second range back while another
 *                    changes that range's protection and moves the first
 *                    back and forth, RACE_LAPS times
 *
 * Each case reads back every page it keeps after its change, and every page
 * of every case is read back once more after all of them are pushed out
 * again. A range a change leaves is reserved again once it is found
 * unmapped, so that no other mapping, malloc's or a thread's stack, takes its
 * place before the round unmaps the cases' slots. Then, within SETTLE_TRIES
 * tenths of a second, the slots in use must come down to those the
 * processes' swap entries name (VmSwap). From the second round on, the
 * frames held outside the free list, the caches, the heap and the anonymous
 * lists must be within FRAME_SLACK_KB of the first round's, so that a frame
 * lost by a change shows. Last, swapoff must take the area away, with no
 * page left in the swap cache, and the reverse map must hold no stale or
 * lost record.
 *
 * It prints SWAPVMAMUSL OK and exits 0 when every check held, or
 * SWAPVMAMUSL FAIL with the reason of each that failed and exits 1; a
 * SIGSEGV it did not expect is reported with its address, its instruction,
 * the case and the step before it ends the process. Run it as root on a
 * machine of 128 MiB with no other swap area on, from the debug shell or a
 * console, on one processor and on two, with a disk of 1 GiB that mkswap
 * prepared:
 *
 *     exec /musl/swapvmamusl /dev/disk0
 */
#define _GNU_SOURCE /* mremap, mincore, environ */
#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/swap.h>
#include <sys/ucontext.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE           4096ul
#define RANGE_PAGES    1000ul /* not a multiple of a page table's span */
#define MOST_PAGES     (2ul * RANGE_PAGES)
#define SLOT           (16ul << 20) /* the address space each case keeps */
#define SLOT_ALIGN     (4ul << 20)  /* a page table's span on i686 */
#define RANGE_AT       (512ul * PAGE)
#define SECOND_AT      (8ul << 20)
#define MOVE_TO        ((12ul << 20) + 7ul * PAGE)
#define ZERO           0xFFu /* the version of a page that reads zeros */
#define OUT_SHARE      8ul
#define BALLAST_CHUNK  (1ul << 20)
#define BALLAST_EXTRA  16l /* MiB past the working set */
#define BALLAST_TIMES  8l  /* the ballast's bound, in memories */
#define SETTLE_TRIES   100
#define FRAME_SLACK_KB 256l
#define RACE_LAPS      3

/* A run of a case's pages: `pages` pages from page `first` at `base`. */
struct seg {
    unsigned char *base;
    unsigned long first;
    unsigned long pages;
};

/* A case: its change, its slot of address space, its pages' runs and each
 * page's version. */
struct tcase {
    const char *name;
    void (*change)(struct tcase *c);
    unsigned char *slot;
    uint32_t seed;
    struct seg seg[3];
    int segs;
    unsigned long ro_from, ro_to; /* pages that must stay read-only */
    unsigned char ver[MOST_PAGES];
};

/* The failed checks. */
static int failures;

/* The arena of the round's slots, as mapped. */
static unsigned char *arena;
static size_t arena_len;

/* The program's own path, for the ballast's process. */
static char self[512];

/* mincore's answer for one run. */
static unsigned char residency[MOST_PAGES];

/* The jump out of an expected SIGSEGV, and whether one is expected. */
static sigjmp_buf fault_jb;
static volatile sig_atomic_t fault_armed;

/* The case and the step under way, which an unexpected SIGSEGV reports. */
static const char *volatile step_case = "";
static const char *volatile step_what = "";

/** Record the failed check `what`. */
static void miss(const char *what)
{
    printf("SWAPVMAMUSL FAIL (%s)\n", what);
    fflush(stdout);
    failures++;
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

/** A field of /proc/meminfo, in kB or as it is given. */
static long meminfo(const char *name)
{
    return field("/proc/meminfo", name);
}

/** The row of /proc/swaps whose name is `path`: its size in kB, or -1. */
static long swaps_row(const char *path)
{
    char line[512], name[256], type[32];
    long size, used, prio, found = -1;
    FILE *f = fopen("/proc/swaps", "r");

    if (!f) {
        return -1;
    }
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%255s %31s %ld %ld %ld", name, type, &size, &used, &prio) == 5 &&
            strcmp(name, path) == 0) {
            found = size;
        }
    }
    fclose(f);
    return found;
}

/** The swap entries of every process, VmSwap summed, in kB. */
static long swap_entries_kb(void)
{
    char path[300];
    struct dirent *d;
    long sum = 0, v;
    DIR *dir = opendir("/proc");

    if (!dir) {
        return -1;
    }
    while ((d = readdir(dir)) != NULL) {
        if (d->d_name[0] < '1' || d->d_name[0] > '9') {
            continue;
        }
        snprintf(path, sizeof(path), "/proc/%s/status", d->d_name);
        v = field(path, "VmSwap");
        if (v > 0) {
            sum += v;
        }
    }
    closedir(dir);
    return sum;
}

/** Sleep for a tenth of a second. */
static void nap(void)
{
    struct timespec ts = {0, 100000000l};

    /* interval: the slots in use are read again every 100 ms */
    nanosleep(&ts, NULL);
}

/** The word `w` of page `page` of version `v` under the case's seed. */
static uint32_t word(uint32_t seed, unsigned v, unsigned long page, unsigned long w)
{
    uint32_t x = seed ^ ((uint32_t)v * 0x9E3779B1u) ^ ((uint32_t)page * 0x85EBCA77u) ^
                 ((uint32_t)w * 0xC2B2AE3Du);

    x ^= x >> 15;
    x *= 0x2C1B3C6Du;
    x ^= x >> 12;
    x *= 0x297A2D39u;
    x ^= x >> 15;
    return x | 1u; /* odd, so that no page of zeros matches */
}

/** The word `w` page `page` of `c` must hold. */
static uint32_t expected(const struct tcase *c, unsigned long page, unsigned long w)
{
    return c->ver[page] == ZERO ? 0u : word(c->seed, c->ver[page], page, w);
}

/** Where page `page` of `c` is, or NULL when no run holds it. */
static unsigned char *page_at(const struct tcase *c, unsigned long page)
{
    int i;

    for (i = 0; i < c->segs; i++) {
        const struct seg *s = &c->seg[i];

        if (page >= s->first && page < s->first + s->pages) {
            return s->base + (page - s->first) * PAGE;
        }
    }
    return NULL;
}

/** Whether the page at `p` holds only zeros. */
static int page_zero(const uint32_t *p)
{
    unsigned long w;

    for (w = 0; w < PAGE / 4; w++) {
        if (p[w] != 0) {
            return 0;
        }
    }
    return 1;
}

/** The first word of page `page` of `c`, at `p`, that differs from what it
 * must hold, or PAGE / 4 when none does. */
static unsigned long first_wrong_word(const struct tcase *c, const uint32_t *p, unsigned long page)
{
    unsigned long w;

    for (w = 0; w < PAGE / 4; w++) {
        if (p[w] != expected(c, page, w)) {
            break;
        }
    }
    return w;
}

/** Read back every `step`th page of `c` from `from` to `to` that a run
 * holds, after `what`: the count of pages that differ, each missed. */
static unsigned long check_pages(const struct tcase *c, unsigned long from, unsigned long to,
                                 unsigned long step, const char *what)
{
    unsigned long page, w, wrong = 0;
    char why[256];

    step_case = c->name;
    step_what = what;
    for (page = from; page < to; page += step) {
        const uint32_t *p = (const uint32_t *)page_at(c, page);

        if (!p) {
            continue;
        }
        w = first_wrong_word(c, p, page);
        if (w == PAGE / 4) {
            continue;
        }
        if (wrong++ < 4) {
            snprintf(why, sizeof(why),
                     "%s: %s: page %lu at %p: word %lu is 0x%08x, not 0x%08x, of version %u%s",
                     c->name, what, page, (const void *)p, w, (unsigned)p[w],
                     (unsigned)expected(c, page, w), (unsigned)c->ver[page],
                     page_zero(p) ? "; the page reads zeros" : "");
            miss(why);
        }
    }
    if (wrong > 4) {
        snprintf(why, sizeof(why), "%s: %s: %lu pages differ in all", c->name, what, wrong);
        miss(why);
    }
    return wrong;
}

/** Read back every page of every run of `c`, after `what`. */
static unsigned long check_case(const struct tcase *c, const char *what)
{
    return check_pages(c, 0, MOST_PAGES, 1, what);
}

/** Write every `step`th page of `c` from `from` to `to` that a run holds
 * with version `v`. */
static void fill_pages(struct tcase *c, unsigned long from, unsigned long to, unsigned long step,
                       unsigned v)
{
    unsigned long page, w;

    for (page = from; page < to; page += step) {
        uint32_t *p = (uint32_t *)page_at(c, page);

        if (!p) {
            continue;
        }
        c->ver[page] = (unsigned char)v;
        for (w = 0; w < PAGE / 4; w++) {
            p[w] = word(c->seed, v, page, w);
        }
    }
}

/** The pages of the runs of `c` in memory, and in `*total` all of them. */
static unsigned long resident(const struct tcase *c, unsigned long *total)
{
    unsigned long in = 0, i;
    int s;

    *total = 0;
    for (s = 0; s < c->segs; s++) {
        const struct seg *g = &c->seg[s];

        *total += g->pages;
        if (mincore(g->base, g->pages * PAGE, residency) != 0) {
            in += g->pages;
            continue;
        }
        for (i = 0; i < g->pages; i++) {
            in += residency[i] & 1u;
        }
    }
    return in;
}

/** Whether at most an OUT_SHARE-th of the pages of each of the `n` cases
 * from `cs` is in memory. */
static int out_enough(const struct tcase *cs, int n)
{
    unsigned long total;
    int i;

    for (i = 0; i < n; i++) {
        if (resident(&cs[i], &total) > total / OUT_SHARE) {
            return 0;
        }
    }
    return 1;
}

/**
 * Be the ballast of a push, with the arguments of `-b`: write chunks of
 * anonymous memory, each page of them, until `most` MiB, or until standard
 * input is readable, after which `extra` MiB more; then print the MiB
 * written on standard output and return 0. The pages go with the process.
 */
static int ballast_main(unsigned long most, unsigned long extra)
{
    struct pollfd in = {0, POLLIN, 0};
    unsigned long k = 0, stop = most;
    int told = 0;

    while (k < stop) {
        unsigned char *p =
            mmap(NULL, BALLAST_CHUNK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

        if (p == MAP_FAILED) {
            break;
        }
        memset(p, (int)((k * 2u + 1u) & 0xFFu), BALLAST_CHUNK);
        k++;
        if (!told && poll(&in, 1, 0) == 1) {
            told = 1;
            if (k + extra < most) {
                stop = k + extra;
            }
        }
    }
    printf("%lu\n", k);
    return 0;
}

/**
 * Push the pages of the `n` cases from `cs` out of memory (`out_enough`)
 * with the ballast of a process of this program's own (`ballast_main`),
 * spawned with no copy of this space, which this one watches with mincore
 * and tells to stop; `what` names the push. 0, or -1 with the reason
 * missed.
 */
static int push(const struct tcase *cs, int n, const char *what)
{
    long mem = meminfo("MemTotal") / 1024, room = meminfo("SwapFree") / 1024;
    long most = BALLAST_TIMES * mem < mem + room - 64 ? BALLAST_TIMES * mem : mem + room - 64;
    long extra =
        (meminfo("Active(anon)") + meminfo("Active(file)") + meminfo("Inactive(file)")) / 1024 +
        BALLAST_EXTRA;
    char most_arg[24], extra_arg[24], why[200];
    char *args[5];
    posix_spawn_file_actions_t fa;
    unsigned long mib = 0, in = 0, total = 0, all = 0, i;
    int cmd[2], rep[2], rc, status = 0, told = 0;
    struct pollfd answer;
    pid_t pid;
    FILE *f;

    snprintf(most_arg, sizeof(most_arg), "%ld", most > 0 ? most : 0);
    snprintf(extra_arg, sizeof(extra_arg), "%ld", extra);
    args[0] = self;
    args[1] = "-b";
    args[2] = most_arg;
    args[3] = extra_arg;
    args[4] = NULL;
    if (pipe(cmd) != 0 || pipe(rep) != 0) {
        miss("push: pipe");
        return -1;
    }
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, cmd[0], 0);
    posix_spawn_file_actions_adddup2(&fa, rep[1], 1);
    posix_spawn_file_actions_addclose(&fa, cmd[0]);
    posix_spawn_file_actions_addclose(&fa, cmd[1]);
    posix_spawn_file_actions_addclose(&fa, rep[0]);
    posix_spawn_file_actions_addclose(&fa, rep[1]);
    fflush(stdout);
    rc = posix_spawn(&pid, self, &fa, NULL, args, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(cmd[0]);
    close(rep[1]);
    if (rc != 0) {
        snprintf(why, sizeof(why), "push %s: posix_spawn of %.100s: error %d", what, self, rc);
        miss(why);
        close(cmd[1]);
        close(rep[0]);
        return -1;
    }
    answer.fd = rep[0];
    answer.events = POLLIN;
    while (poll(&answer, 1, 100) == 0) {
        if (!told && out_enough(cs, n)) {
            told = write(cmd[1], "s", 1) == 1;
        }
    }
    f = fdopen(rep[0], "r");
    if (!f || fscanf(f, "%lu", &mib) != 1) {
        mib = 0;
    }
    if (f) {
        fclose(f);
    } else {
        close(rep[0]);
    }
    close(cmd[1]);
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        snprintf(why, sizeof(why), "push %s: the ballast's process: status 0x%x", what,
                 (unsigned)status);
        miss(why);
    }
    for (i = 0; i < (unsigned long)n; i++) {
        in += resident(&cs[i], &total);
        all += total;
    }
    printf("swapvmamusl: push %s: %lu MiB of ballast, %lu of %lu pages in memory, "
           "pswpout %ld, SwapFree %ld kB, Active(anon) %ld kB, Inactive(anon) %ld kB, "
           "workingset_activate_anon %ld\n",
           what, mib, in, all, field("/proc/vmstat", "pswpout"), meminfo("SwapFree"),
           meminfo("Active(anon)"), meminfo("Inactive(anon)"),
           field("/proc/vmstat", "workingset_activate_anon"));
    fflush(stdout);
    if (!out_enough(cs, n)) {
        for (i = 0; i < (unsigned long)n; i++) {
            in = resident(&cs[i], &total);
            if (in > total / OUT_SHARE) {
                snprintf(why, sizeof(why),
                         "push %s: %s: %lu of %lu pages still in memory after %lu MiB", what,
                         cs[i].name, in, total, mib);
                miss(why);
            }
        }
        return -1;
    }
    return 0;
}

/** Write the string `s` on standard output, from a signal handler. */
static void say(const char *s)
{
    if (write(1, s, strlen(s)) < 0) {
        return;
    }
}

/** Write `a` in hexadecimal on standard output, from a signal handler. */
static void say_hex(uintptr_t a)
{
    char hex[2 + 2 * sizeof(uintptr_t) + 1];
    size_t i;

    hex[0] = '0';
    hex[1] = 'x';
    for (i = 0; i < 2 * sizeof(uintptr_t); i++) {
        hex[2 + i] = "0123456789abcdef"[(a >> (4 * (2 * sizeof(uintptr_t) - 1 - i))) & 0xFu];
    }
    hex[sizeof(hex) - 1] = 0;
    say(hex);
}

/** Answer a SIGSEGV: jump back to `faults` when it expects one; otherwise
 * report the address, the instruction, the case and the step, and let the
 * next one end the process. */
static void on_segv(int sig, siginfo_t *si, void *ctx)
{
    const ucontext_t *uc = ctx;

    if (fault_armed) {
        fault_armed = 0;
        siglongjmp(fault_jb, 1);
    }
    say("SWAPVMAMUSL FAIL (an unexpected SIGSEGV at ");
    say_hex((uintptr_t)si->si_addr);
    say(", instruction ");
#if defined(__x86_64__)
    say_hex((uintptr_t)uc->uc_mcontext.gregs[REG_RIP]);
#else
    say_hex((uintptr_t)uc->uc_mcontext.gregs[REG_EIP]);
#endif
    say(" in ");
    say(step_case);
    say(": ");
    say(step_what);
    say(")\n");
    signal(sig, SIG_DFL);
}

/** Whether a read of the word at `p`, or with `write` a locked or of 0 into
 * it, which writes and changes nothing, raises SIGSEGV. */
static int faults(unsigned char *p, int write)
{
    volatile uint32_t *q = (volatile uint32_t *)p;
    uint32_t sink;

    if (sigsetjmp(fault_jb, 1)) {
        return 1;
    }
    fault_armed = 1;
    if (write) {
        __asm__ volatile("lock; orl $0, %0" : "+m"(*q) : : "memory");
    } else {
        sink = *q;
        (void)sink;
    }
    fault_armed = 0;
    return 0;
}

/** Miss unless an access to page `page` of `c`, a write with `write`,
 * faults; `what` says why it must. */
static void must_fault(const struct tcase *c, unsigned long page, int write, const char *what)
{
    unsigned char *p = page_at(c, page);
    char why[200];

    if (p && !faults(p, write)) {
        snprintf(why, sizeof(why), "%s: a %s of page %lu %s did not fault", c->name,
                 write ? "write" : "read", page, what);
        miss(why);
    }
}

/** Miss unless the `pages` pages at `p` of `c` are unmapped, then reserve
 * them again with PROT_NONE. */
static void must_be_gone(const struct tcase *c, unsigned char *p, unsigned long pages)
{
    char why[200];

    if (mincore(p, pages * PAGE, residency) == 0 || errno != ENOMEM) {
        snprintf(why, sizeof(why), "%s: the range left at %p is still mapped", c->name, (void *)p);
        miss(why);
    }
    if (mmap(p, pages * PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE,
             -1, 0) != p) {
        snprintf(why, sizeof(why), "%s: the range left at %p could not be reserved again", c->name,
                 (void *)p);
        miss(why);
    }
}

/** mremap(2) for `c`, the lengths in pages: the new address, or NULL with
 * the reason missed. */
static unsigned char *remap(const struct tcase *c, unsigned char *p, unsigned long old_pages,
                            unsigned long new_pages, int flags, unsigned char *to)
{
    void *q = mremap(p, old_pages * PAGE, new_pages * PAGE, flags, to);
    char why[200];

    if (q == MAP_FAILED || (to && q != to)) {
        snprintf(why, sizeof(why), "%s: mremap of %p from %lu to %lu pages: %p, errno %d", c->name,
                 (void *)p, old_pages, new_pages, q, errno);
        miss(why);
        return NULL;
    }
    return q;
}

/** mprotect(2) for `c`, the length in pages: 0, or -1 with the reason
 * missed. */
static int protect(const struct tcase *c, unsigned char *p, unsigned long pages, int prot)
{
    char why[200];

    if (mprotect(p, pages * PAGE, prot) != 0) {
        snprintf(why, sizeof(why), "%s: mprotect of %p, %lu pages, to %d: errno %d", c->name,
                 (void *)p, pages, prot, errno);
        miss(why);
        return -1;
    }
    return 0;
}

/** moved: the range moved whole by MREMAP_FIXED, read back and written. */
static void case_moved(struct tcase *c)
{
    unsigned char *r = c->seg[0].base, *to = c->slot + MOVE_TO;

    if (!remap(c, r, RANGE_PAGES, RANGE_PAGES, MREMAP_MAYMOVE | MREMAP_FIXED, to)) {
        return;
    }
    c->seg[0].base = to;
    must_be_gone(c, r, RANGE_PAGES);
    check_case(c, "after the move");
    fill_pages(c, 0, RANGE_PAGES, 4, 1);
    check_case(c, "written after the move");
}

/** moved, shrunk: the range moved by MREMAP_FIXED to half its length, the
 * rest freed. */
static void case_moved_shrunk(struct tcase *c)
{
    unsigned char *r = c->seg[0].base, *to = c->slot + MOVE_TO;

    if (!remap(c, r, RANGE_PAGES, RANGE_PAGES / 2, MREMAP_MAYMOVE | MREMAP_FIXED, to)) {
        return;
    }
    c->seg[0].base = to;
    c->seg[0].pages = RANGE_PAGES / 2;
    must_be_gone(c, r, RANGE_PAGES);
    check_case(c, "after the move to half the length");
}

/** shrunk: the range cut in place; a new mapping over the cut reads zeros,
 * so that no swap entry of the cut outlives it. */
static void case_shrunk(struct tcase *c)
{
    unsigned char *r = c->seg[0].base, *cut;
    unsigned long keep = RANGE_PAGES * 3 / 8, page;

    if (!remap(c, r, RANGE_PAGES, keep, 0, NULL)) {
        return;
    }
    c->seg[0].pages = keep;
    cut = mmap(r + keep * PAGE, (RANGE_PAGES - keep) * PAGE, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (cut == MAP_FAILED) {
        miss("shrunk: a new mapping over the cut failed");
    } else {
        c->seg[1].base = cut;
        c->seg[1].first = keep;
        c->seg[1].pages = RANGE_PAGES - keep;
        c->segs = 2;
        for (page = keep; page < RANGE_PAGES; page++) {
            c->ver[page] = ZERO;
        }
    }
    check_case(c, "after the cut, with a new mapping over it");
    fill_pages(c, keep, RANGE_PAGES, 2, 1);
}

/** grown: the range grown in place over a hole made after it; the old
 * pages keep their patterns and the new read zeros. */
static void case_grown(struct tcase *c)
{
    unsigned char *r = c->seg[0].base;
    unsigned long more = 256, page;

    munmap(r + RANGE_PAGES * PAGE, more * PAGE); /* the reservation after it */
    if (!remap(c, r, RANGE_PAGES, RANGE_PAGES + more, 0, NULL)) {
        return;
    }
    c->seg[0].pages = RANGE_PAGES + more;
    for (page = RANGE_PAGES; page < RANGE_PAGES + more; page++) {
        c->ver[page] = ZERO;
    }
    check_case(c, "after it grew in place");
    fill_pages(c, RANGE_PAGES, RANGE_PAGES + more, 1, 1);
    fill_pages(c, 0, RANGE_PAGES, 5, 1);
    check_case(c, "written after it grew in place");
}

/** grown, moved: the range grown where a reservation follows it, so that
 * it moves. */
static void case_grown_moved(struct tcase *c)
{
    unsigned char *r = c->seg[0].base, *q;
    unsigned long page;

    q = remap(c, r, RANGE_PAGES, 2 * RANGE_PAGES, MREMAP_MAYMOVE, NULL);
    if (!q) {
        return;
    }
    if (q == r) {
        miss("grown, moved: it grew in place over a reservation");
    }
    c->seg[0].base = q;
    c->seg[0].pages = 2 * RANGE_PAGES;
    for (page = RANGE_PAGES; page < 2 * RANGE_PAGES; page++) {
        c->ver[page] = ZERO;
    }
    must_be_gone(c, r, RANGE_PAGES);
    check_case(c, "after it grew and moved");
    fill_pages(c, RANGE_PAGES, 2 * RANGE_PAGES, 1, 1);
    check_case(c, "written after it grew and moved");
}

/** split: the range's middle third moved elsewhere, leaving two runs in
 * place. */
static void case_split(struct tcase *c)
{
    unsigned char *r = c->seg[0].base, *to = c->slot + MOVE_TO;
    unsigned long third = RANGE_PAGES / 3;

    if (!remap(c, r + third * PAGE, third, third, MREMAP_MAYMOVE | MREMAP_FIXED, to)) {
        return;
    }
    c->seg[0].pages = third;
    c->seg[1].base = to;
    c->seg[1].first = third;
    c->seg[1].pages = third;
    c->seg[2].base = r + 2 * third * PAGE;
    c->seg[2].first = 2 * third;
    c->seg[2].pages = RANGE_PAGES - 2 * third;
    c->segs = 3;
    must_be_gone(c, r + third * PAGE, third);
    check_case(c, "after its middle third moved");
}

/** read-only: the range's middle half made read-only, where a write faults
 * before the page is read back and after. */
static void case_read_only(struct tcase *c)
{
    unsigned char *r = c->seg[0].base;
    unsigned long lo = RANGE_PAGES / 4, hi = RANGE_PAGES * 3 / 4, mid = RANGE_PAGES / 2;

    if (protect(c, r + lo * PAGE, hi - lo, PROT_READ) != 0) {
        return;
    }
    c->ro_from = lo;
    c->ro_to = hi;
    must_fault(c, mid, 1, "made read-only while out of memory");
    check_case(c, "after its middle half was made read-only");
    must_fault(c, mid + 1, 1, "read back read-only");
    must_fault(c, mid, 1, "read back read-only");
    fill_pages(c, 0, lo, 3, 1);
    fill_pages(c, hi, RANGE_PAGES, 3, 1);
    check_case(c, "written around its read-only half");
}

/** writable: the range made read-only, half its pages read back, then made
 * writable and written. */
static void case_writable(struct tcase *c)
{
    unsigned char *r = c->seg[0].base;

    if (protect(c, r, RANGE_PAGES, PROT_READ) != 0) {
        return;
    }
    check_pages(c, 0, RANGE_PAGES, 2, "half read back read-only");
    if (protect(c, r, RANGE_PAGES, PROT_READ | PROT_WRITE) != 0) {
        return;
    }
    fill_pages(c, 0, RANGE_PAGES, 3, 1);
    check_case(c, "made writable again and written");
}

/** none: the range made PROT_NONE, where a read and a write fault, then
 * read-only in half and writable again. */
static void case_none(struct tcase *c)
{
    unsigned char *r = c->seg[0].base;
    unsigned long half = RANGE_PAGES / 2;

    if (protect(c, r, RANGE_PAGES, PROT_NONE) != 0) {
        return;
    }
    must_fault(c, 10, 0, "made PROT_NONE while out of memory");
    must_fault(c, 11, 1, "made PROT_NONE while out of memory");
    if (protect(c, r + half * PAGE, RANGE_PAGES - half, PROT_READ) != 0) {
        return;
    }
    check_pages(c, half, RANGE_PAGES, 1, "made read-only after PROT_NONE");
    must_fault(c, 12, 0, "left PROT_NONE beside a read-only half");
    if (protect(c, r, RANGE_PAGES, PROT_READ | PROT_WRITE) != 0) {
        return;
    }
    check_case(c, "made writable after PROT_NONE");
    fill_pages(c, 0, RANGE_PAGES, 7, 1);
    check_case(c, "written after PROT_NONE");
}

/** again: the range read back read-only, swapped out again, made writable,
 * written, and swapped out a third time. */
static void case_again(struct tcase *c)
{
    unsigned char *r = c->seg[0].base;

    if (protect(c, r, RANGE_PAGES, PROT_READ) != 0) {
        return;
    }
    check_case(c, "read back read-only");
    (void)push(c, 1, "again, read-only");
    if (protect(c, r, RANGE_PAGES, PROT_READ | PROT_WRITE) != 0) {
        return;
    }
    check_case(c, "swapped out read-only and made writable");
    fill_pages(c, 0, RANGE_PAGES, 1, 1);
    (void)push(c, 1, "again, written");
    check_case(c, "written and swapped out a third time");
}

/** shared: the range shared with a forked child while the parent reads it
 * back read-only, makes it writable, writes, moves and swaps it out again;
 * the child then reads the first pattern from its copy. */
static void case_shared(struct tcase *c)
{
    unsigned char *r = c->seg[0].base, *to = c->slot + MOVE_TO;
    int fd[2], status = 0;
    char go = 0, why[160];
    pid_t pid;

    if (pipe(fd) != 0) {
        miss("shared: pipe");
        return;
    }
    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        close(fd[1]);
        if (read(fd[0], &go, 1) != 1) {
            _exit(2);
        }
        _exit(check_case(c, "the child's copy after the parent's changes") ? 3 : 0);
    }
    close(fd[0]);
    if (pid < 0) {
        miss("shared: fork");
        close(fd[1]);
        return;
    }
    if (protect(c, r, RANGE_PAGES, PROT_READ) == 0) {
        check_case(c, "read back read-only while a child shares it");
    }
    if (protect(c, r, RANGE_PAGES, PROT_READ | PROT_WRITE) == 0) {
        fill_pages(c, 0, RANGE_PAGES, 1, 1);
        check_case(c, "written while a child shares it");
    }
    if (remap(c, r, RANGE_PAGES, RANGE_PAGES, MREMAP_MAYMOVE | MREMAP_FIXED, to)) {
        c->seg[0].base = to;
        must_be_gone(c, r, RANGE_PAGES);
        check_case(c, "moved while a child shares it");
    }
    (void)push(c, 1, "shared, after the parent's changes");
    check_case(c, "swapped out again while a child shares it");
    if (write(fd[1], "x", 1) != 1) {
        miss("shared: the pipe to the child");
    }
    close(fd[1]);
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        snprintf(why, sizeof(why), "shared: the child's copy: status 0x%x", (unsigned)status);
        miss(why);
    }
}

/* The reader of the raced case and what it found. */
struct race {
    const struct tcase *c;
    const unsigned char *second;
    int done;
    unsigned long wrong, first_wrong, pages;
};

/** Read back the second range of the raced case twice, counting the pages
 * that differ. */
static void *race_reader(void *arg)
{
    struct race *r = arg;
    unsigned long lap, page;

    for (lap = 0; lap < 2; lap++) {
        for (page = 0; page < RANGE_PAGES; page++) {
            const uint32_t *p = (const uint32_t *)(r->second + page * PAGE);

            if (first_wrong_word(r->c, p, RANGE_PAGES + page) != PAGE / 4 && r->wrong++ == 0) {
                r->first_wrong = RANGE_PAGES + page;
            }
            r->pages++;
        }
    }
    __atomic_store_n(&r->done, 1, __ATOMIC_RELEASE);
    return NULL;
}

/** raced: a thread reads the second range back while this one changes its
 * protection and moves the first range back and forth, RACE_LAPS times,
 * with both swapped out again between laps. */
static void case_raced(struct tcase *c)
{
    unsigned char *x = c->seg[0].base, *y = c->seg[1].base;
    unsigned char *at = c->slot + RANGE_AT, *away = c->slot + MOVE_TO;
    unsigned long ops = 0, half = RANGE_PAGES / 2;
    struct race r;
    pthread_t t;
    char why[200];
    int lap, err = 0;

    for (lap = 0; lap < RACE_LAPS && err == 0; lap++) {
        if (lap > 0 && push(c, 1, "raced, between laps") != 0) {
            break;
        }
        memset(&r, 0, sizeof(r));
        r.c = c;
        r.second = y;
        if (pthread_create(&t, NULL, race_reader, &r) != 0) {
            miss("raced: pthread_create");
            return;
        }
        while (!__atomic_load_n(&r.done, __ATOMIC_ACQUIRE)) {
            unsigned char *to = x == at ? away : at;

            if (mremap(x, RANGE_PAGES * PAGE, RANGE_PAGES * PAGE, MREMAP_MAYMOVE | MREMAP_FIXED,
                       to) != to) {
                err = errno;
                break;
            }
            /* Reserved again, so that no mapping, the reader's stack among
             * them, takes the place the next move goes to. */
            if (mmap(x, RANGE_PAGES * PAGE, PROT_NONE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) != x) {
                err = errno;
                x = to;
                break;
            }
            x = to;
            c->seg[0].base = x;
            if (mprotect(y, half * PAGE, PROT_READ) != 0 ||
                mprotect(y, RANGE_PAGES * PAGE, PROT_READ) != 0 ||
                mprotect(y, RANGE_PAGES * PAGE, PROT_READ | PROT_WRITE) != 0) {
                err = errno;
                break;
            }
            ops++;
        }
        pthread_join(t, NULL);
        printf("swapvmamusl: raced: lap %d: %lu moves and protections beside %lu pages read\n", lap,
               ops, r.pages);
        fflush(stdout);
        if (err != 0) {
            snprintf(why, sizeof(why), "raced: a move or protection failed: errno %d", err);
            miss(why);
        }
        if (r.wrong != 0) {
            snprintf(why, sizeof(why), "raced: %lu pages read wrong beside the changes, first %lu",
                     r.wrong, r.first_wrong);
            miss(why);
        }
    }
    check_case(c, "after the race");
}

static struct tcase cases[] = {
    {"moved", case_moved},
    {"moved, shrunk", case_moved_shrunk},
    {"shrunk", case_shrunk},
    {"grown", case_grown},
    {"grown, moved", case_grown_moved},
    {"split", case_split},
    {"read-only", case_read_only},
    {"writable", case_writable},
    {"none", case_none},
    {"again", case_again},
    {"shared", case_shared},
    {"raced", case_raced},
};

#define CASES ((int)(sizeof(cases) / sizeof(cases[0])))

/** Lay out the arena and each case's range for round `round`: 0, or -1
 * with the reason missed. */
static int lay_out(int round)
{
    uintptr_t base;
    int i;

    arena_len = (size_t)(CASES + 1) * SLOT;
    arena = mmap(NULL, arena_len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (arena == MAP_FAILED) {
        miss("the arena could not be mapped");
        return -1;
    }
    base = ((uintptr_t)arena + SLOT_ALIGN - 1) & ~(uintptr_t)(SLOT_ALIGN - 1);
    for (i = 0; i < CASES; i++) {
        struct tcase *c = &cases[i];
        int s, nseg = c->change == case_raced ? 2 : 1;

        c->slot = (unsigned char *)base + (size_t)i * SLOT;
        c->seed = (uint32_t)round * 0x01000193u ^ (uint32_t)(i + 1) * 0x7FEB352Du;
        c->segs = nseg;
        c->ro_from = c->ro_to = 0;
        memset(c->ver, ZERO, sizeof(c->ver));
        for (s = 0; s < nseg; s++) {
            unsigned char *at = c->slot + (s == 0 ? RANGE_AT : SECOND_AT);

            if (mmap(at, RANGE_PAGES * PAGE, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != at) {
                miss("a range could not be mapped");
                return -1;
            }
            c->seg[s].base = at;
            c->seg[s].first = (unsigned long)s * RANGE_PAGES;
            c->seg[s].pages = RANGE_PAGES;
            fill_pages(c, c->seg[s].first, c->seg[s].first + RANGE_PAGES, 1, 0);
        }
    }
    return 0;
}

/** Unmap every case's runs and the arena. */
static void tear_down(void)
{
    int i, s;

    for (i = 0; i < CASES; i++) {
        for (s = 0; s < cases[i].segs; s++) {
            munmap(cases[i].seg[s].base, cases[i].seg[s].pages * PAGE);
        }
        cases[i].segs = 0;
    }
    munmap(arena, arena_len);
}

/** Wait until the slots in use come down to those the processes' swap
 * entries name, after `what`. */
static void settle_slots(const char *what)
{
    long used = 0, entries = 0;
    char why[200];
    int i;

    for (i = 0; i < SETTLE_TRIES; i++) {
        used = meminfo("SwapTotal") - meminfo("SwapFree");
        entries = swap_entries_kb();
        if (used <= entries) {
            return;
        }
        nap();
    }
    snprintf(why, sizeof(why), "%s: %ld kB of slots in use, but the processes' entries name %ld kB",
             what, used, entries);
    miss(why);
}

/** The frames, in kB, that are neither free nor in a cache, the heap or an
 * anonymous list: page tables, kernel stacks, and any frame lost. */
static long held_kb(void)
{
    return meminfo("MemTotal") - meminfo("MemFree") - meminfo("Cached") - meminfo("Buffers") -
           meminfo("Slab") - meminfo("Active(anon)") - meminfo("Inactive(anon)");
}

/** Run every case once, in round `round`, and return the frames held after
 * it (`held_kb`). */
static long run_round(int round)
{
    unsigned long in, total;
    char what[96], why[200];
    long in0, held;
    int i;

    if (lay_out(round) != 0) {
        return -1;
    }
    printf("swapvmamusl: round %d: the cases' slots from %p, %lu MiB each\n", round,
           (void *)cases[0].slot, SLOT >> 20);
    snprintf(what, sizeof(what), "round %d, before the changes", round);
    (void)push(cases, CASES, what);
    for (i = 0; i < CASES; i++) {
        struct tcase *c = &cases[i];

        step_case = c->name;
        step_what = "the change";
        in = resident(c, &total);
        if (in > total / OUT_SHARE) {
            snprintf(why, sizeof(why), "%s: %lu of %lu pages were in memory before the change",
                     c->name, in, total);
            miss(why);
        }
        in0 = field("/proc/vmstat", "pswpin");
        c->change(c);
        printf("swapvmamusl: round %d: %s: %lu of %lu pages were in memory, pswpin +%ld\n", round,
               c->name, in, total, field("/proc/vmstat", "pswpin") - in0);
        fflush(stdout);
    }
    snprintf(what, sizeof(what), "round %d, after the changes", round);
    (void)push(cases, CASES, what);
    for (i = 0; i < CASES; i++) {
        struct tcase *c = &cases[i];

        check_case(c, "swapped out again after the change");
        if (c->ro_to > c->ro_from) {
            must_fault(c, c->ro_from + 3, 1, "read-only, swapped out again");
        }
    }
    tear_down();
    snprintf(what, sizeof(what), "round %d, unmapped", round);
    settle_slots(what);
    held = held_kb();
    printf("swapvmamusl: round %d: %ld kB of frames held, SwapFree %ld of %ld kB, "
           "SwapCached %ld kB, MemFree %ld kB\n",
           round, held, meminfo("SwapFree"), meminfo("SwapTotal"), meminfo("SwapCached"),
           meminfo("MemFree"));
    fflush(stdout);
    return held;
}

int main(int argc, char **argv)
{
    struct sigaction sa;
    long rounds = 2, total0, held, held1 = -1, round;
    char why[200];
    ssize_t n;

    if (argc == 4 && strcmp(argv[1], "-b") == 0) {
        return ballast_main(strtoul(argv[2], NULL, 10), strtoul(argv[3], NULL, 10));
    }
    if (argc < 2 || argc > 3 || (argc == 3 && (rounds = strtol(argv[2], NULL, 10)) < 1)) {
        fprintf(stderr, "usage: swapvmamusl DEVICE [ROUNDS]\n");
        return 2;
    }
    n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n <= 0) {
        snprintf(self, sizeof(self), "%s", argv[0]);
    }
    signal(SIGPIPE, SIG_IGN);
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    total0 = meminfo("SwapTotal");
    if (swapon(argv[1], 0) != 0) {
        snprintf(why, sizeof(why), "swapon %s: errno %d", argv[1], errno);
        miss(why);
        return 1;
    }
    printf("swapvmamusl: %s on: SwapTotal %ld kB, MemTotal %ld kB\n", argv[1], meminfo("SwapTotal"),
           meminfo("MemTotal"));
    fflush(stdout);
    for (round = 1; round <= rounds; round++) {
        held = run_round((int)round);
        if (round == 1) {
            held1 = held;
        } else if (held1 >= 0 && held - held1 > FRAME_SLACK_KB) {
            snprintf(why, sizeof(why), "round %ld holds %ld kB of frames, round 1 %ld", round, held,
                     held1);
            miss(why);
        }
    }
    if (swapoff(argv[1]) != 0) {
        snprintf(why, sizeof(why), "swapoff %s: errno %d", argv[1], errno);
        miss(why);
    }
    if (swaps_row(argv[1]) >= 0 || meminfo("SwapTotal") != total0 || meminfo("SwapCached") != 0) {
        snprintf(why, sizeof(why), "after swapoff: row %ld, SwapTotal %ld, SwapCached %ld",
                 swaps_row(argv[1]), meminfo("SwapTotal"), meminfo("SwapCached"));
        miss(why);
    }
    if (meminfo("RmapStale") != 0 || meminfo("RmapLost") != 0) {
        snprintf(why, sizeof(why), "the reverse map has %ld stale and %ld lost records",
                 meminfo("RmapStale"), meminfo("RmapLost"));
        miss(why);
    }
    if (failures != 0) {
        return 1;
    }
    printf("SWAPVMAMUSL OK\n");
    return 0;
}
