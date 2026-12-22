/**
 * forkyieldmusl: a manual check that a fork which gives way between page
 * tables (`paging_fork_copy`, rach2/sys/mm/paging.c) still gives its child
 * the parent's memory of one moment, whatever is done to that memory
 * meanwhile.
 *
 * Usage: forkyieldmusl KIND [SWAP [CASE]]
 *
 * The main thread forks ROUNDS times over a mapping of PAGES written pages
 * while a helper makes one change to it, begun at a random moment of the
 * fork. A change that takes the regions' lock must be seen by the child whole
 * or not at all:
 *
 *     munmap     the middle unmapped
 *     remap      the middle mapped anew, zeros
 *     dontneed   the middle dropped by MADV_DONTNEED, zeros
 *     none       the middle made PROT_NONE
 *     mremap     the middle moved away
 *     collapse   MADV_COLLAPSE over the whole
 *     fork       a second fork, whose child is judged as the first
 *     swapoff    swapoff of SWAP, with KIND `out` alone
 *     truncate   of a private mapping of a memfd, the file cut to its first
 *                half: once the cut is made, the child finds SIGBUS past it
 *     punch      the same, a hole punched in the middle of the file, whose
 *                mapped pages are zeroed where they are: it waits for no lock
 *     write      pwrite(2) of the pages to a file another mapping shows
 *     pin        vmsplice(2) of the pages to a pipe, which pins each
 *     scan       two scans of khugepaged, with KIND `huge` alone, over pages
 *                of 4 KiB it would make huge
 *
 * Changes made page by page must be seen by the child up to one store of them
 * and no further, and none may be lost to the parent:
 *
 *     store      the helper stores to pages written before
 *     zero       to every page, only read before, from the last to the first,
 *                so that a store meets the page the fork is at
 *     absent     to pages never touched
 *     read       pread(2) into the pages
 *     pipe       read(2) of a pipe into them
 *     remote     another process stores by process_vm_writev(2)
 *
 * Then `exit`, `exec` and `reap`, in a process of their own: the helper ends
 * the process, has it execute this program anew, or kills it while this one
 * has its memory freed by process_mrelease(2), as the OOM killer's reaper
 * does, while the main thread forks.
 *
 * The child judges the memory, waits until the parent has written every page
 * it may, judges it again, and writes its own. KIND is `small` for pages of
 * 4 KiB, `huge` for transparent huge pages, and `out` for a group whose
 * memory.high a ballast process keeps it at, so that reclaim takes pages, and
 * faults and forks find them in the swap area SWAP, which mkswap(8) prepared.
 *
 * On a kernel as built a change meets a fork at few of its breaks. A sleep of
 * 10 ms before `sched_give_way` in `paging_fork_copy` makes each change wait
 * at one, and a wait of 20 us between the read of the entry and the exchange
 * in `fork_protect` has a store of `zero` fall there. For each case the
 * program prints the changes begun while the fork ran, how long before the
 * fork's return the first of them to end did, which is well under a sleep for
 * a change kept out, and the pages out of memory and those in huge pages at
 * the fork, then FORKYIELDMUSL OK, and exits 0, or FORKYIELDMUSL FAIL and
 * exits 1. Run it as root on a machine of four processors and 256 MiB:
 *
 *     exec /musl/forkyieldmusl out /dev/disk0p2
 */
#define _GNU_SOURCE /* mremap, memfd_create, process_vm_writev */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE     4096ul
#define HUGE     (512ul * PAGE)
#define PAGES    4096ul /* eight page tables on x86-64, four on i686 */
#define FROM     (PAGES / 4)
#define TO       (3 * PAGES / 4)
#define ROUNDS   8u
#define STORES   512u /* the pages a page-by-page change stores to */
#define BALLAST  (3 * PAGES)
#define STACKS   (64ul * 1024)
#define ROOT     "/sys/fs/cgroup"
#define GROUP    ROOT "/forkyield"
#define EXECUTED 7 /* the exit status of the program `exec` executes */

#define THP   "/sys/kernel/mm/transparent_hugepage/"
#define KHUGE THP "khugepaged/"

#ifndef MADV_COLLAPSE
#define MADV_COLLAPSE 25
#endif
#ifndef SYS_process_mrelease
#define SYS_process_mrelease 448
#endif

/* A page's state: zeros, who wrote it last, an access that faults, or
 * anything else. */
enum { ZEROS, FIRST, HELPER, FILES, LATER, CHILD, FAULT, BROKEN };

enum { SMALL, LARGE, OUT, KINDS };

static const char *const kind_name[KINDS] = {"small", "huge", "out"};

enum {
    MUNMAP,
    REMAP,
    DONTNEED,
    NONE,
    MREMAP,
    COLLAPSE,
    FORK,
    SWAPOFF,
    TRUNCATE,
    PUNCH,
    WRITE,
    PIN,
    SCAN,
    STORE,
    ZERO,
    ABSENT,
    READ,
    PIPE,
    REMOTE,
    EXIT,
    EXEC,
    REAP,
    CASES
};

static const char *const case_name[CASES] = {
    "munmap",   "remap", "dontneed", "none", "mremap", "collapse", "fork", "swapoff",
    "truncate", "punch", "write",    "pin",  "scan",   "store",    "zero", "absent",
    "read",     "pipe",  "remote",   "exit", "exec",   "reap"};

/* What the processes share. Times are in nanoseconds. */
struct board {
    volatile int ready; /* the helper runs */
    volatile int go;    /* it may begin */
    volatile int ended; /* the change is made */
    volatile int later; /* the parent has written its pages again */
    volatile int rest;  /* the ballast waits */
    volatile int stop;  /* the ballast ends */
    volatile int64_t forking, forked, begun, done;
    volatile uint32_t out;   /* pages out of memory at the forks of a case */
    volatile uint32_t huge;  /* pages of huge ones there */
    uint32_t page[PAGE / 4]; /* what the helper stores by a system call */
};

static struct board *board;
static unsigned char *base, *aside;
/* The helper's stack, at a higher address than the pages, since fork copies
 * the lowest first: a write to a page of the stack that it has copied would
 * have the helper wait for the fork's end before it began the change. */
static unsigned char *stack;
static uint32_t order[PAGES]; /* the pages in the order a change stores */
static int kind, now, failures, file = -1, ends[2];
static const char *swap_area;
static int64_t fork_ns; /* how long a fork takes */
static int64_t lead;    /* the most a change ended before its fork, in ns */
static uint32_t met;
static uint32_t seed = 0x2545F491u;
static char self[512];

static __thread sigjmp_buf back;

/** Leave the access that faulted. */
static void on_fault(int signo)
{
    siglongjmp(back, signo);
}

/** A random number below `n`. */
static uint32_t below(uint32_t n)
{
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed % n;
}

/** The monotonic clock in nanoseconds. */
static int64_t clock_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

/** Report a failed check of the case under way. */
static void fail(const char *what, long n)
{
    dprintf(1, "forkyieldmusl: fail: %s: %s: %s %ld\n", kind_name[kind], case_name[now], what, n);
    failures++;
}

/** End the process for the call `what`, which failed. */
static void refused(const char *what)
{
    dprintf(1, "forkyieldmusl: %s: %s: errno %d\n", case_name[now], what, errno);
    _exit(2);
}

/** Wait until `*flag` is not 0. */
static void await(const volatile int *flag)
{
    while (!*flag) {
        /* interval: a flag of another process is looked at every 100 us */
        usleep(100);
    }
}

/** The word a page `i` in state `v` holds at its start and its end. */
static uint32_t word_of(unsigned long i, int v)
{
    return v == ZEROS ? 0 : 0x5EED0000u ^ ((uint32_t)i * 2654435761u) ^ (uint32_t)v;
}

/** Write page `i` of `at` as `v`. */
static void put(unsigned char *at, unsigned long i, int v)
{
    volatile uint32_t *w = (volatile uint32_t *)(at + i * PAGE);

    w[0] = word_of(i, v);
    w[PAGE / 4 - 1] = word_of(i, v);
}

/** The state of the page `i` of `at`. */
static int state(const unsigned char *at, unsigned long i)
{
    const volatile uint32_t *w = (const volatile uint32_t *)(at + i * PAGE);
    uint32_t first, last;
    int v;

    if (sigsetjmp(back, 0) != 0) {
        return FAULT;
    }
    first = w[0];
    last = w[PAGE / 4 - 1];
    for (v = ZEROS; v < FAULT; v++) {
        if (first == word_of(i, v) && last == first) {
            return v;
        }
    }
    return BROKEN;
}

/** Write `text` to the file `path`: 0 or -1. */
static int put_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY);
    int rc = fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text) ? 0 : -1;

    if (fd >= 0) {
        close(fd);
    }
    return rc;
}

/** Set the group's memory.high to less than the two processes use, or, with
 * `open`, to no limit. */
static void limit(int open)
{
    char high[32];

    snprintf(high, sizeof(high), "%lu", (PAGES + BALLAST) / 2 * PAGE);
    if (put_file(GROUP "/memory.high", open ? "max" : high) != 0) {
        refused("memory.high");
    }
}

/** The pages of the mapping out of memory. */
static uint32_t pages_out(void)
{
    static unsigned char in[PAGES];
    uint32_t i, n = 0;

    if (mincore(base, PAGES * PAGE, in) != 0) {
        refused("mincore");
    }
    for (i = 0; i < PAGES; i++) {
        n += !(in[i] & 1);
    }
    return n;
}

/** The sum of the numbers that follow `name` in the lines of `path`, a
 * smaps or a numa_maps, that tell of the mapping. */
static long tells(const char *path, const char *name)
{
    char line[512];
    const char *at;
    long sum = 0;
    int in = 0;
    FILE *f = fopen(path, "r");

    while (f && fgets(line, sizeof(line), f)) {
        char *end;
        uintptr_t start = strtoul(line, &end, 16);

        if (end - line >= 5 && (*end == '-' || *end == ' ')) {
            in = start >= (uintptr_t)base && start < (uintptr_t)base + PAGES * PAGE;
        }
        if (in && (at = strstr(line, name)) != NULL) {
            sum += atol(at + strlen(name));
        }
    }
    if (f) {
        fclose(f);
    }
    return sum;
}

/** The pages of the mapping that hold data by the kernel's count: those in
 * memory, of which numa_maps leaves out each it takes for one of zeros, and
 * those in swap. */
static long pages_stored(void)
{
    return tells("/proc/self/numa_maps", " N0=") +
           tells("/proc/self/smaps", "Swap:") / (long)(PAGE / 1024);
}

/** Whether the case under way stores page by page. */
static int by_page(void)
{
    return now >= STORE && now <= REMOTE;
}

/** How many pages the case under way stores to. */
static uint32_t stores(void)
{
    return now == ZERO ? PAGES : STORES;
}

/** The state of page `i` before the change. */
static int before(unsigned long i)
{
    if (now == ZERO || now == ABSENT) {
        return ZEROS;
    }
    return (now == TRUNCATE || now == PUNCH) && i % 2 ? FILES : FIRST;
}

/** The state of page `i` after a change that takes the regions' lock. */
static int after(unsigned long i)
{
    int middle = i >= FROM && i < TO;

    switch (now) {
    case MUNMAP:
    case NONE:
    case MREMAP:
        return middle ? FAULT : FIRST;
    case REMAP:
    case DONTNEED:
        return middle ? ZEROS : FIRST;
    case TRUNCATE:
        return i >= PAGES / 2 ? FAULT : before(i);
    case PUNCH:
        return middle && i % 2 ? ZEROS : before(i);
    default:
        return before(i);
    }
}

/** Have reclaim take a part of the pages before a round of KIND `out`. The
 * ballast rests during `zero`, whose pages must all be in memory at the fork,
 * and during `swapoff`, whose group has no limit, since it could not go on
 * without a swap area. */
static void prepare_out(void)
{
    int tries;
    unsigned long i;

    if (now == ZERO) {
        for (tries = 0; pages_out() != 0 && tries < 100; tries++) {
            for (i = 0; i < PAGES; i++) {
                (void)state(base, i);
            }
        }
    } else if (now != ABSENT) {
        for (tries = 0; pages_out() < PAGES / 8 && tries < 5000; tries++) {
            /* interval: the pages out of memory are counted every 1 ms */
            usleep(1000);
        }
    }
    if (now == SWAPOFF) {
        board->rest = 1;
        limit(1);
    }
    board->out += pages_out();
}

/** Keep in memory what the process has mapped by now, so that a helper which
 * reads its program, its stack or `order` waits for no page of theirs, which
 * a fork under way would not let it have. */
static void keep(void)
{
    if (mlockall(MCL_CURRENT) != 0) {
        refused("mlockall");
    }
}

/** Map and fill the pages for a round. */
static void prepare(void)
{
    int flags = MAP_PRIVATE | MAP_FIXED | (now == TRUNCATE || now == PUNCH ? 0 : MAP_ANONYMOUS);
    unsigned long i;

    board->rest = now == ZERO;
    if (now == TRUNCATE || now == PUNCH) {
        file = memfd_create("forkyield", 0);
        if (file < 0 || ftruncate(file, (off_t)(PAGES * PAGE)) != 0) {
            refused("memfd_create");
        }
        for (i = 1; i < PAGES; i += 2) {
            uint32_t w = word_of(i, FILES);

            if (pwrite(file, &w, 4, (off_t)(i * PAGE)) != 4 ||
                pwrite(file, &w, 4, (off_t)((i + 1) * PAGE - 4)) != 4) {
                refused("pwrite");
            }
        }
    }
    if (mmap(base, PAGES * PAGE, PROT_READ | PROT_WRITE, flags, file, 0) == MAP_FAILED ||
        mmap(aside, PAGES * PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) ==
            MAP_FAILED) {
        refused("mmap");
    }
    (void)madvise(base, PAGES * PAGE,
                  kind == LARGE && now != SCAN ? MADV_HUGEPAGE : MADV_NOHUGEPAGE);
    for (i = 0; i < PAGES; i++) {
        if (before(i) == FIRST) {
            put(base, i, FIRST);
        } else if (now != ABSENT) {
            (void)state(base, i);
        }
        order[i] = (uint32_t)(PAGES - 1 - i);
    }
    for (i = PAGES - 1; now != ZERO && i > 0; i--) {
        uint32_t j = below((uint32_t)i + 1), t = order[i];

        order[i] = order[j];
        order[j] = t;
    }
    if (kind == OUT) {
        prepare_out();
    } else if (now == SCAN) {
        (void)madvise(base, PAGES * PAGE, MADV_HUGEPAGE);
    }
    if (kind == LARGE) {
        board->huge += (uint32_t)tells("/proc/self/smaps", "AnonHugePages:") / (PAGE / 1024);
    }
}

/** Whether page `i` has the helper's first store to it and not its last: the
 * fork came between the two. */
static int half_stored(unsigned long i)
{
    const volatile uint32_t *w = (const volatile uint32_t *)(base + i * PAGE);

    return w[0] == word_of(i, HELPER) && w[PAGE / 4 - 1] == word_of(i, before(i));
}

/** Judge the memory a child has: 0 when it is of one moment. A change with a
 * lock is seen whole or not at all, the truncation once it is made; of the
 * stores one by one a child sees the first ones only, and the last of these
 * may be the first store to a page and not the second. */
static int judge(void)
{
    unsigned long i, old = 0, new = 0;
    int stopped = 0;

    if (by_page()) {
        for (i = 0; i < PAGES; i++) {
            int v = state(base, order[i]);

            if (v == HELPER && (stopped || i >= stores())) {
                return 1; /* a store without one made before it */
            }
            if (v != HELPER && v != before(order[i]) &&
                (v != BROKEN || stopped || i >= stores() || !half_stored(order[i]))) {
                return 1;
            }
            stopped |= v != HELPER;
        }
        return 0;
    }
    for (i = 0; i < PAGES; i++) {
        int v = state(base, i);

        old += v == before(i);
        new += v == after(i);
    }
    if (now == TRUNCATE || now == PUNCH) {
        return new != PAGES;
    }
    if (now == MREMAP) {
        for (i = FROM; i < TO; i++) {
            int v = state(aside, i);

            old += v == FAULT;
            new += v == FIRST;
        }
        return old != PAGES + TO - FROM && new != PAGES + TO - FROM;
    }
    return old != PAGES && new != PAGES;
}

/** A child of a fork: judge its memory now and after the parent's later
 * writes, and write its own. */
static void child(void)
{
    static unsigned char was[PAGES];
    unsigned long i;

    if (now == TRUNCATE || now == PUNCH) {
        await(&board->ended);
    }
    if (judge() != 0) {
        _exit(1);
    }
    for (i = 0; i < PAGES; i++) {
        was[i] = (unsigned char)state(base, i);
    }
    await(&board->later);
    for (i = 0; i < PAGES; i++) {
        if (state(base, i) != was[i]) {
            _exit(3);
        }
        if (was[i] != FAULT) {
            put(base, i, CHILD);
        }
    }
    for (i = 0; i < PAGES; i++) {
        if (was[i] != FAULT && state(base, i) != CHILD) {
            _exit(4);
        }
    }
    _exit(0);
}

/** fork(2) by the system call alone, since two threads in musl's wait for
 * each other. */
static pid_t raw_fork(void)
{
    return (pid_t)syscall(SYS_fork);
}

/** The exit status of the child `pid`, or -1 when a signal ended it. */
static int status_of(pid_t pid)
{
    int st = 0;

    return pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/** Store to the first pages of `order`, one by one. */
static void store_pages(void)
{
    uint32_t *page = board->page;
    uint32_t k;

    for (k = 0; k < stores(); k++) {
        struct iovec from = {page, PAGE}, to = {base + order[k] * PAGE, PAGE};

        page[0] = page[PAGE / 4 - 1] = word_of(order[k], HELPER);
        if (now == READ) {
            if (pwrite(file, page, PAGE, 0) != (ssize_t)PAGE ||
                pread(file, to.iov_base, PAGE, 0) != (ssize_t)PAGE) {
                refused("pread");
            }
        } else if (now == PIPE) {
            if (write(ends[1], page, PAGE) != (ssize_t)PAGE ||
                read(ends[0], to.iov_base, PAGE) != (ssize_t)PAGE) {
                refused("read");
            }
        } else if (now == REMOTE) {
            if (process_vm_writev(getppid(), &from, 1, &to, 1, 0) != (ssize_t)PAGE) {
                refused("process_vm_writev");
            }
        } else {
            put(base, order[k], HELPER);
        }
    }
}

/** Hand the first pages of `order` to the kernel one by one, by the call of
 * `write` or `pin`, and take each back: how many came back changed. */
static long give_pages(void)
{
    uint32_t k, *page = board->page;
    long bad = 0;

    for (k = 0; k < STORES; k++) {
        struct iovec from = {base + order[k] * PAGE, PAGE};
        ssize_t in, out;

        if (now == WRITE) {
            out = pwrite(file, from.iov_base, PAGE, 0);
            in = pread(file, page, PAGE, 0);
        } else {
            out = vmsplice(ends[1], &from, 1, 0);
            in = read(ends[0], page, PAGE);
        }
        if (out != (ssize_t)PAGE || in != (ssize_t)PAGE) {
            refused("pwrite or vmsplice");
        }
        bad += page[0] != word_of(order[k], FIRST) || page[PAGE / 4 - 1] != page[0];
    }
    return bad;
}

/** The scans of all memory khugepaged has made. */
static long scans(void)
{
    char *text = (char *)board->page;
    int fd = open(KHUGE "full_scans", O_RDONLY);
    ssize_t n = fd >= 0 ? read(fd, text, 31) : -1;

    if (n <= 0) {
        refused("full_scans");
    }
    close(fd);
    text[n] = 0;
    return atol(text);
}

/** Make the change of the case under way. */
static void change(void)
{
    size_t part = (TO - FROM) * PAGE;
    unsigned char *at = base + FROM * PAGE;
    long rc = 0;
    pid_t pid;

    switch (now) {
    case MUNMAP:
        rc = munmap(at, part);
        break;
    case REMAP:
        rc = mmap(at, part, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1,
                  0) == MAP_FAILED;
        break;
    case DONTNEED:
        rc = madvise(at, part, MADV_DONTNEED);
        break;
    case NONE:
        rc = mprotect(at, part, PROT_NONE);
        break;
    case MREMAP:
        rc = mremap(at, part, part, MREMAP_MAYMOVE | MREMAP_FIXED, aside + FROM * PAGE) ==
             MAP_FAILED;
        break;
    case COLLAPSE:
        (void)madvise(base, PAGES * PAGE, MADV_COLLAPSE); /* a page in swap refuses it */
        break;
    case FORK:
        pid = raw_fork();
        if (pid == 0) {
            child();
        }
        board->done = clock_ns();
        board->ended = 1;
        rc = status_of(pid);
        break;
    case SWAPOFF:
        rc = swapoff(swap_area);
        break;
    case TRUNCATE:
        rc = ftruncate(file, (off_t)(PAGES / 2 * PAGE));
        break;
    case PUNCH:
        rc = fallocate(file, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)(FROM * PAGE),
                       (off_t)part);
        break;
    case WRITE:
    case PIN:
        rc = give_pages();
        break;
    case SCAN:
        for (rc = scans() + 2; scans() < rc;) {
        }
        rc = 0;
        break;
    case EXIT:
        syscall(SYS_exit_group, 0);
        break;
    case REAP:
        kill(getpid(), SIGKILL);
        break;
    case EXEC:
        execl(self, self, "-x", (char *)NULL);
        rc = -1;
        break;
    default:
        store_pages();
        break;
    }
    if (rc != 0) {
        fail("the change failed, or the second child", rc);
    }
}

/** The helper: begin the change at a random moment of the fork. */
static void *helper(void *arg)
{
    int64_t until;

    (void)arg;
    until = (int64_t)((double)fork_ns * below(1000) / 1000.0);
    board->ready = 1;
    while (!board->go) {
    }
    until += clock_ns();
    while (clock_ns() < until) {
    }
    board->begun = clock_ns();
    change();
    if (now != FORK) {
        board->done = clock_ns();
        board->ended = 1;
    }
    return NULL;
}

/** Fork beside the helper, and return the child. */
static pid_t fork_beside(pthread_t *t)
{
    pthread_attr_t attr;
    pid_t pid;

    board->ready = board->go = board->ended = board->later = 0;
    board->begun = board->done = board->forked = 0;
    if (now == REMOTE) {
        pid = raw_fork();
        if (pid == 0) {
            helper(NULL);
            _exit(0);
        }
    } else if (pthread_attr_init(&attr) != 0 || pthread_attr_setstack(&attr, stack, STACKS) != 0 ||
               pthread_create(t, &attr, helper, NULL) != 0) {
        refused("pthread_create");
    }
    await(&board->ready);
    board->forking = clock_ns();
    board->go = 1;
    pid = raw_fork();
    if (pid == 0) {
        child();
    }
    board->forked = clock_ns();
    return pid;
}

/** After the stores of `zero`, no page may count as one of zeros; then have
 * reclaim take most of them, which would drop such a page. */
static void judge_zeros(void)
{
    long lost = (long)PAGES - pages_stored();
    int tries;

    if (lost != 0) {
        fail("pages stored to that the kernel takes for zeros:", lost);
    }
    board->rest = 0;
    for (tries = 0; kind == OUT && pages_out() < 3 * PAGES / 4 && tries < 3000; tries++) {
        /* interval: the pages out of memory are counted every 1 ms */
        usleep(1000);
    }
}

/** One round of a case but `exit` and `exec`. */
static void round_of(void)
{
    unsigned long i, bad = 0;
    pthread_t t;
    pid_t pid;
    int st;

    prepare();
    pid = fork_beside(&t);
    if (pid < 0) {
        refused("fork");
    }
    await(&board->ended);
    if (board->begun < board->forked) {
        met++;
        lead = board->forked - board->done > lead ? board->forked - board->done : lead;
    }
    if (now == ZERO) {
        judge_zeros();
    }
    for (i = 0; i < PAGES; i++) {
        int want = by_page() ? (i < stores() ? HELPER : before(order[i])) : after(i);

        bad += state(base, by_page() ? order[i] : i) != want;
    }
    if (bad) {
        fail("the parent's pages in another state than the change left:", (long)bad);
    }
    for (i = 0; i < PAGES; i++) {
        if (by_page() || after(i) != FAULT) {
            put(base, i, LATER);
        }
    }
    board->later = 1;
    st = status_of(pid);
    if (st != 0) {
        fail(st == 1   ? "the child's memory is not of one moment, status"
             : st == 3 ? "the parent's later writes reached the child, status"
             : st == 4 ? "the child lost its own writes, status"
                       : "the child ended with status",
             st);
    }
    if (now == REMOTE) {
        if (wait(NULL) < 0) {
            refused("wait");
        }
    } else {
        pthread_join(t, NULL);
    }
    for (i = bad = 0; i < PAGES; i++) {
        bad += (by_page() || after(i) != FAULT) && state(base, i) != LATER;
    }
    if (bad) {
        fail("writes the parent lost after the fork:", (long)bad);
    }
    if (now == SWAPOFF) {
        if (swapon(swap_area, 0) != 0) {
            refused("swapon");
        }
        limit(0);
        board->rest = 0;
    }
}

/** Free the memory of the process `pid` as soon as it is killed. */
static void release(pid_t pid)
{
    int fd = (int)syscall(SYS_pidfd_open, pid, 0);

    if (fd < 0) {
        refused("pidfd_open");
    }
    while (syscall(SYS_process_mrelease, fd, 0) != 0 && errno == EINVAL) {
    }
    close(fd);
}

/** One round of `exit`, `exec` or `reap`, in a process of its own, whose
 * child, when the fork made one, this process reaps. */
static void round_of_end(void)
{
    int want = now == EXEC ? EXECUTED : now == REAP ? -1 : 0, st;
    pid_t pid = raw_fork();
    pthread_t t;

    if (pid == 0) {
        munmap(base, PAGES * PAGE);
        keep(); /* a child inherits no lock */
        prepare();
        (void)fork_beside(&t);
        for (;;) {
            pause();
        }
    }
    if (now == REAP) {
        release(pid);
    }
    st = status_of(pid);
    if (st != want) {
        fail("the process ended with status", st);
    }
    met += board->begun != 0 && board->forked == 0; /* the fork never returned */
    board->later = 1;
    while (waitpid(0, &st, 0) > 0) { /* the ballast has a group of its own */
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
            fail("the child of the process that ended has status", st);
        }
    }
}

/** Use memory past the group's limit until the run ends. */
static void ballast(void)
{
    unsigned char *at =
        mmap(NULL, BALLAST * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    unsigned long i;

    prctl(PR_SET_NAME, "ballast");
    setpgid(0, 0);
    if (at == MAP_FAILED) {
        refused("mmap");
    }
    for (i = 0; !board->stop; i = (i + 1) % BALLAST) {
        put(at, i, LATER);
        while (board->rest) {
            sched_yield();
        }
        if (i % 1024 == 0) {
            /* interval: the ballast rests 1 ms after each 4 MiB */
            usleep(1000);
        }
    }
    _exit(0);
}

/** Put this process and the ballast it starts in a group whose memory.high
 * is less than what the two use, with SWAP on. */
static pid_t press(void)
{
    pid_t pid;

    mkdir(ROOT, 0755);
    (void)mount("none", ROOT, "cgroup2", 0, NULL);
    (void)put_file(ROOT "/cgroup.subtree_control", "+memory");
    if ((mkdir(GROUP, 0755) != 0 && errno != EEXIST) || put_file(GROUP "/cgroup.procs", "0") != 0 ||
        swapon(swap_area, 0) != 0) {
        refused("the group or swapon");
    }
    limit(0);
    pid = raw_fork();
    if (pid == 0) {
        ballast();
    }
    return pid;
}

/** Time one fork of the whole mapping, for the helper's moments. */
static void time_fork(void)
{
    int64_t at;
    pid_t pid;

    now = STORE;
    prepare();
    at = clock_ns();
    pid = raw_fork();
    if (pid == 0) {
        _exit(0);
    }
    fork_ns = clock_ns() - at;
    (void)status_of(pid);
    dprintf(1, "forkyieldmusl: %s: a fork takes %ld us\n", kind_name[kind], (long)(fork_ns / 1000));
}

/** The place in `names` of the `n` names of `name`, or `n`. */
static int find(const char *const *names, int n, const char *name)
{
    int i;

    for (i = 0; i < n && strcmp(names[i], name) != 0; i++) {
    }
    return i;
}

/** Reserve the addresses of the pages from a huge page's boundary, with a
 * page of no access after each part, and map the helper's stack past them. */
static void reserve(void)
{
    unsigned char *at = mmap(NULL, 2 * (PAGES * PAGE + 2 * HUGE) + STACKS, PROT_NONE,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);

    if (at == MAP_FAILED) {
        refused("mmap");
    }
    base = (unsigned char *)(((uintptr_t)at + HUGE - 1) & ~(HUGE - 1));
    aside = base + PAGES * PAGE + HUGE;
    stack = aside + PAGES * PAGE + HUGE;
    if (mprotect(stack, STACKS, PROT_READ | PROT_WRITE) != 0) {
        refused("mprotect");
    }
}

/** Set up what every case uses: the handler, the board, the addresses. */
static void set_up(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_fault;
    sa.sa_flags = SA_NODEFER;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    prctl(PR_SET_CHILD_SUBREAPER, 1);
    board = mmap(NULL, sizeof(*board), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (board == MAP_FAILED) {
        refused("mmap");
    }
    if (pipe(ends) != 0) {
        refused("pipe");
    }
    reserve();
    keep();
}

/** Have khugepaged scan without a rest, or, with `on` 0, as Linux does. */
static void scan(int on)
{
    if (put_file(KHUGE "scan_sleep_millisecs", on ? "0" : "10000") != 0 ||
        put_file(KHUGE "pages_to_scan", on ? "1000000" : "4096") != 0) {
        refused("khugepaged");
    }
}

/** Whether the case `now` is one of the kind under way. */
static int belongs(void)
{
    return now == SWAPOFF ? kind == OUT : now == SCAN ? kind == LARGE : 1;
}

/** Make the file of `read` and `write`, of one page, mapped for the second. */
static void make_file(void)
{
    volatile char *at;

    file = memfd_create("forkyield", 0);
    if (file < 0 || ftruncate(file, PAGE) != 0) {
        refused("memfd_create");
    }
    if (now == WRITE) {
        at = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
        if (at == MAP_FAILED) {
            refused("mmap");
        }
        at[0] = 1;
    }
}

/** Run the case `now` and print its line. */
static void run(void)
{
    uint32_t r;

    met = board->out = board->huge = 0;
    lead = 0;
    if (now == READ || now == WRITE) {
        make_file();
    } else if (now == SCAN) {
        scan(1);
    }
    for (r = 0; r < ROUNDS; r++) {
        if (now >= EXIT) {
            round_of_end();
        } else {
            round_of();
        }
        if (now == TRUNCATE || now == PUNCH) {
            close(file);
            file = -1;
        }
    }
    if (now == READ || now == WRITE) {
        close(file);
        file = -1;
    } else if (now == SCAN) {
        scan(0);
    }
    dprintf(1,
            "forkyieldmusl: %s: %s: %u rounds, %u begun in the fork, the first to end %ld us "
            "before it, %u pages out, %u huge\n",
            kind_name[kind], case_name[now], ROUNDS, met, (long)(lead / 1000), board->out / ROUNDS,
            board->huge / ROUNDS);
}

int main(int argc, char **argv)
{
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    int only = argc > 3 ? find(case_name, CASES, argv[3]) : CASES;
    pid_t pressed = 0;

    if (argc == 2 && !strcmp(argv[1], "-x")) {
        return EXECUTED;
    }
    kind = argc > 1 ? find(kind_name, KINDS, argv[1]) : KINDS;
    if (kind == KINDS || n <= 0 || (kind == OUT && argc < 3) || (argc > 3 && only == CASES)) {
        fprintf(stderr, "usage: forkyieldmusl small|huge|out [SWAP [CASE]]\n");
        return 2;
    }
    swap_area = argc > 2 ? argv[2] : NULL;
    set_up();
    if (kind == LARGE && put_file(THP "enabled", "madvise") != 0) {
        refused("transparent huge pages");
    }
    if (kind == OUT) {
        pressed = press();
    }
    time_fork();
    for (now = 0; now < CASES; now++) {
        if ((only == CASES || now == only) && belongs()) {
            run();
        }
    }
    if (pressed) {
        board->stop = 1;
        (void)status_of(pressed);
        (void)swapoff(swap_area);
    }
    dprintf(1, "FORKYIELDMUSL %s\n", failures ? "FAIL" : "OK");
    return failures != 0;
}
