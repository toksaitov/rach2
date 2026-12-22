/**
 * latemusl: a manual check that a page's old translation, which reclaim
 * leaves to its batch to flush (`struct unmap_batch`, rach2/sys/mm/paging.h),
 * serves no access after a call that changed the page's mapping.
 *
 * Usage: latemusl DEVICE [SECONDS [CASE]]
 *
 * DEVICE is a swap area mkswap(8) has prepared. Three processes of a group
 * whose memory.high is half of what they use each keep a window of pages in
 * use while the others' reclaim takes pages of it. A page mincore(2) finds
 * out of memory a moment after a store to it is one whose flush may still be
 * due, and one such page takes the change of a case drawn at random, or of
 * CASE alone; so does a page still in memory every fourth round:
 *
 *     dontneed  MADV_DONTNEED: a read finds zeros, and a store stays
 *     free      MADV_FREE: a store stays
 *     remap     munmap and a new mmap there: as dontneed
 *     munmap    munmap: a read or a store faults
 *     mprotect  PROT_READ: a store faults; PROT_NONE: a read faults
 *     mremap    moved away: a read or a store at the old address faults,
 *               and the page is whole at the new one
 *     punch     a hole punched in a memfd that is mapped shared: as dontneed
 *     zero      a page only read so far, which one thread stores to: another
 *               thread that is told of the store reads it
 *     fork      a fork: the child does not see the parent's next store. The
 *               process keeps its pages on its stack and calls the kernel by
 *               its own instruction, since a fork that makes pages far apart
 *               read-only flushes the whole space anyway
 *
 * Every page a later round reads must hold the last store to it. On a kernel
 * as built the flush follows the take within some 100 us, so that a fault is
 * met only at times; a wait of 20 ms before `smp_tlb_shootdown_spaces` in
 * `batch_flush` (rach2/sys/mm/lru.c), with LRU_GIVE_WAY at 32 there, makes
 * each case meet it within seconds.
 *
 * It prints for each case the changes made, those of a page found out of
 * memory and those that failed, then
 * LATEMUSL OK and exits 0 when none did, or LATEMUSL FAIL and exits 1. Run it
 * for 10 s, or SECONDS, as root on a machine of four processors:
 *
 *     exec /musl/latemusl /dev/disk0p2
 */
#define _GNU_SOURCE /* mremap, mincore, memfd_create, fallocate */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE    4096ul
#define WORDS   (PAGE / sizeof(uint32_t))
#define PAGES   1024u /* a process's pages of each kind */
#define HOT     96u   /* the window in use */
#define LOADS   3
#define STACKED 12u /* the forking process's pages, on its stack */
#define ZEROED  32u /* the pages of the process whose threads only read them */
#define ROOT    "/sys/fs/cgroup"
#define GROUP   ROOT "/latemusl"

enum { DONTNEED, FREE, REMAP, MUNMAP, MPROTECT, MREMAP, PUNCH, ZERO, FORK, CASES };

static const char *const case_name[CASES] = {"dontneed", "free",  "remap", "munmap", "mprotect",
                                             "mremap",   "punch", "zero",  "fork"};

/* What the processes share: the end of the run, and each case's changes
 * made, those of a page found out of memory, and those that failed. */
struct board {
    volatile uint32_t stop;
    volatile uint32_t made[CASES];
    uint32_t out[CASES], bad[CASES];
};

/* A process's pages of one kind: the words' last stores, in `val`, the
 * change that last touched each, in `by`, and the memfd or -1. */
struct pages {
    volatile uint32_t *at;
    int fd;
    uint32_t val[PAGES];
    unsigned char by[PAGES];
};

static struct board *board;
static struct pages anon, shared;
static volatile uint32_t *aside; /* where mremap moves a page */
static uint32_t seed;
static int only = -1; /* the one case to run, or -1 */

/* The way back from an access that faults. */
static sigjmp_buf back;

/** Leave the access that faulted. */
static void on_fault(int signo)
{
    siglongjmp(back, signo);
}

/** Read `*p` into `*v`, or store `*v` there: 1, or 0 when it faulted. */
static int access_word(volatile uint32_t *p, uint32_t *v, int store)
{
    if (sigsetjmp(back, 1) != 0) {
        return 0;
    }
    if (store) {
        *p = *v;
    } else {
        *v = *p;
    }
    return 1;
}

/** The next number below `n`. */
static uint32_t below(uint32_t n)
{
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed % n;
}

/** Count a failure of the case `c`, and report the first three of each. */
static void bad(int c, const char *what, uint32_t want, uint32_t got)
{
    if (__sync_fetch_and_add(&board->bad[c], 1) < 3) {
        dprintf(1, "latemusl: %s: %s: 0x%08x, not 0x%08x\n", case_name[c], what, got, want);
    }
}

/** End the process for the call `what`, which failed. */
static void refused(const char *what)
{
    dprintf(1, "latemusl: %s: errno %d\n", what, errno);
    _exit(2);
}

/** Write `text` to the file `path`: 0 or -1. */
static int put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY);
    int rc = fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text) ? 0 : -1;

    if (fd >= 0) {
        close(fd);
    }
    return rc;
}

/** Map a page of `p` anew at `at`: its file's page `n`, or anonymous. */
static void map_page(const struct pages *p, volatile uint32_t *at, uint32_t n)
{
    int flags = MAP_FIXED | (p->fd < 0 ? MAP_PRIVATE | MAP_ANONYMOUS : MAP_SHARED);

    if (mmap((void *)at, PAGE, PROT_READ | PROT_WRITE, flags, p->fd,
             p->fd < 0 ? 0 : (off_t)(n * PAGE)) == MAP_FAILED) {
        refused("mmap");
    }
}

/** Store the page `n` of `p` anew after the change `c`, which dropped what
 * it held, having read it first, half the time, when `zero` says that it
 * must read zeros. */
static void store_after(struct pages *p, uint32_t n, int c, int zero)
{
    volatile uint32_t *at = p->at + n * WORDS;

    if (zero && below(2)) {
        uint32_t got = *at;

        if (got != 0) {
            bad(c, "a dropped page reads", 0, got);
        }
    }
    p->val[n] += 2;
    p->by[n] = (unsigned char)c;
    *at = p->val[n];
}

/** Expect the access to `at`, a store of `v` or a read, to fault after the
 * change `c`. */
static void must_fault(volatile uint32_t *at, uint32_t v, int store, int c)
{
    if (access_word(at, &v, store)) {
        bad(c, store ? "a store went through" : "a read went through", 0, v);
    }
}

/** Make the change `c` to the page `n` of `p` and check what follows. */
static void change(struct pages *p, uint32_t n, int c)
{
    volatile uint32_t *at = p->at + n * WORDS;
    int store = (int)below(2);

    __sync_fetch_and_add(&board->made[c], 1);
    switch (c) {
    case DONTNEED:
    case FREE:
        if (madvise((void *)at, PAGE, c == FREE ? MADV_FREE : MADV_DONTNEED) != 0) {
            refused("madvise");
        }
        store_after(p, n, c, c == DONTNEED);
        break;
    case REMAP:
    case MUNMAP:
        munmap((void *)at, PAGE);
        if (c == MUNMAP) {
            must_fault(at, p->val[n], store, c);
        }
        map_page(p, at, n);
        store_after(p, n, c, 1);
        break;
    case MPROTECT:
        if (mprotect((void *)at, PAGE, store ? PROT_READ : PROT_NONE) != 0) {
            refused("mprotect");
        }
        must_fault(at, p->val[n], store, c);
        if (mprotect((void *)at, PAGE, PROT_READ | PROT_WRITE) != 0) {
            refused("mprotect");
        }
        break;
    case MREMAP:
        if (mremap((void *)at, PAGE, PAGE, MREMAP_MAYMOVE | MREMAP_FIXED, aside) == MAP_FAILED) {
            refused("mremap");
        }
        must_fault(at, p->val[n], store, c);
        if (*aside != p->val[n]) {
            bad(c, "the moved page reads", p->val[n], *aside);
        }
        if (mremap((void *)aside, PAGE, PAGE, MREMAP_MAYMOVE | MREMAP_FIXED, at) == MAP_FAILED) {
            refused("mremap");
        }
        break;
    default:
        if (fallocate(p->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)(n * PAGE), PAGE) !=
            0) {
            refused("fallocate");
        }
        store_after(p, n, PUNCH, 1);
        break;
    }
}

/** Check that the page `n` of `p` holds its last store, and store it again,
 * so that the processor holds a translation it may write through. */
static void touch(struct pages *p, uint32_t n)
{
    uint32_t got = p->at[n * WORDS];

    if (got != p->val[n]) {
        bad(p->by[n], "a store after it was lost: the page reads", p->val[n], got);
        p->val[n] = got;
    }
    p->at[n * WORDS] = p->val[n];
}

/** Map and fill the pages of `p`. */
static void fill(struct pages *p, int slot, int fd)
{
    void *at = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE,
                    fd < 0 ? MAP_PRIVATE | MAP_ANONYMOUS : MAP_SHARED, fd, 0);
    uint32_t n;

    if (at == MAP_FAILED) {
        refused("mmap");
    }
    p->at = at;
    p->fd = fd;
    for (n = 0; n < PAGES; n++) {
        p->val[n] = (uint32_t)(slot + 1) << 28 | n << 16 | 1u;
        p->at[n * WORDS] = p->val[n];
    }
}

/** One of the processes: use a window of the pages, and make a change to
 * one page of it found out of memory, until the run ends. */
static void load(int slot)
{
    unsigned char in[HOT];
    uint32_t hot = 0, round, i, n;

    seed = 0x9e3779b9u * (uint32_t)(slot + 1) | 1u;
    fill(&anon, slot, -1);
    n = (uint32_t)memfd_create("latemusl", 0);
    if ((int)n < 0 || ftruncate((int)n, (off_t)(PAGES * PAGE)) != 0) {
        refused("memfd_create");
    }
    fill(&shared, slot, (int)n);
    aside = mmap(NULL, PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (round = 0; !board->stop; round++) {
        int c = only >= 0 && only < ZERO ? only : (int)below(ZERO);
        struct pages *p = c == PUNCH ? &shared : &anon;

        if (round % 64 == 0) {
            hot = below(PAGES - HOT);
        }
        for (i = 0; i < 8; i++) {
            touch(p, below(PAGES));
        }
        for (i = 0; i < HOT; i++) {
            touch(p, hot + i);
        }
        if (mincore((void *)(p->at + hot * WORDS), HOT * PAGE, in) != 0) {
            refused("mincore");
        }
        n = below(HOT);
        for (i = 0; i < HOT && (in[(n + i) % HOT] & 1); i++) {
        }
        if (i < HOT) {
            __sync_fetch_and_add(&board->out[c], 1);
        }
        if (only < ZERO && (i < HOT || round % 4 == 0)) {
            change(p, hot + (n + i) % HOT, c);
        }
    }
    _exit(0);
}

/* The pages of the zero case, the store its writer tells of, a page's number
 * and one more, or 0, and the store the reader has read. */
static volatile uint32_t *zeroed;
static volatile uint32_t told, answered;

/** Read every page of the zero case until the run ends, and the page of each
 * store the writer tells of once it has told. */
static void *zero_reader(void *arg)
{
    uint32_t i, sum = 0, n;

    while (!board->stop) {
        for (i = 0; i < ZEROED && told == answered; i++) {
            sum += zeroed[i * WORDS];
        }
        n = told;
        if (n != answered) {
            uint32_t got = zeroed[(n - 1) % ZEROED * WORDS];

            if (got != n) {
                bad(ZERO, "a page another thread stored to reads", n, got);
            }
            answered = n;
        }
    }
    (void)arg;
    return (void *)(uintptr_t)(sum & 1);
}

/** The process whose threads only read: find a page out of memory, store to
 * it, tell the reader, and drop the page again. */
static void zeroer(void)
{
    unsigned char in[ZEROED];
    uint32_t n = 0, i, k;
    pthread_t reader;

    zeroed = mmap(NULL, ZEROED * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (zeroed == MAP_FAILED || pthread_create(&reader, NULL, zero_reader, NULL) != 0) {
        refused("the zero case's thread");
    }
    while (!board->stop) {
        if (mincore((void *)zeroed, ZEROED * PAGE, in) != 0) {
            refused("mincore");
        }
        for (i = 0; i < ZEROED && (in[(n + i) % ZEROED] & 1); i++) {
        }
        if (i == ZEROED) {
            continue;
        }
        n += i + 1;
        k = (n - 1) % ZEROED;
        zeroed[k * WORDS] = n;
        told = n;
        while (answered != n && !board->stop) {
        }
        if (answered != n) {
            break; /* the run has ended, and the reader may still look */
        }
        __sync_fetch_and_add(&board->made[ZERO], 1);
        __sync_fetch_and_add(&board->out[ZERO], 1);
        if (madvise((void *)(zeroed + k * WORDS), PAGE, MADV_DONTNEED) != 0) {
            refused("madvise");
        }
    }
    pthread_join(reader, NULL);
    _exit(0);
}

/** The system call `nr` by the instruction that leaves every page but the
 * stack's alone, where musl's reads the thread's page on i686. */
static inline long call(long nr, long a, long b, long c)
{
    long rc;

#ifdef __x86_64__
    register long d __asm__("r10") = 0;

    __asm__ volatile("syscall"
                     : "=a"(rc)
                     : "a"(nr), "D"(a), "S"(b), "d"(c), "r"(d)
                     : "rcx", "r11", "memory");
#else
    __asm__ volatile("int $0x80" : "=a"(rc) : "a"(nr), "b"(a), "c"(b), "d"(c), "S"(0) : "memory");
#endif
    return rc;
}

/** The process that forks: store to its pages on the stack, and when the
 * highest is found out of memory, fork, store to it in the parent, and have
 * the child read it then. It stores to no page above that one and to none of
 * the program's data, so that the span the fork makes read-only is short and
 * ends below the page. An odd count of changes made tells the child that the
 * parent has stored. */
static void forker(struct board *b)
{
    unsigned char raw[(STACKED + 1u) * PAGE], in;
    volatile uint32_t *at = (volatile uint32_t *)(((uintptr_t)raw + PAGE - 1) & ~(PAGE - 1));
    volatile uint32_t *top = at + (STACKED - 1u) * WORDS;
    uint32_t v = 1, i;
    long pid;
    int st;

    while (!b->stop) {
        for (i = 0; i < STACKED; i++) {
            at[i * WORDS] = v;
        }
        in = 1;
        for (i = 0; i < 64 && (in & 1); i++) {
            if (call(SYS_mincore, (long)top, (long)PAGE, (long)&in) != 0) {
                call(SYS_exit_group, 2, 0, 0);
            }
        }
        if (in & 1) {
            continue;
        }
        pid = call(SYS_fork, 0, 0, 0);
        if (pid == 0) {
            while (b->made[FORK] % 2 == 0) {
            }
            call(SYS_exit_group, *top != v, 0, 0);
        }
        if (pid < 0) {
            continue;
        }
        *top = v + 1;
        __sync_fetch_and_add(&b->made[FORK], 1);
        __sync_fetch_and_add(&b->out[FORK], 1);
        st = 0;
        while (call(SYS_wait4, pid, (long)&st, 0) == -EINTR) {
        }
        __sync_fetch_and_add(&b->made[FORK], 1);
        if (st != 0) {
            __sync_fetch_and_add(&b->bad[FORK], 1);
        }
        v++;
    }
    call(SYS_exit_group, 0, 0, 0);
}

/** Start the processes, each in GROUP: the loads, and those of the zero and
 * fork cases, whose place in `pids` is 0 when the case is not run. */
static void start(pid_t *pids)
{
    int i;

    for (i = 0; i < LOADS + 2; i++) {
        pids[i] = 0;
        if (i >= LOADS && only >= 0 && only != ZERO + i - LOADS) {
            continue;
        }
        pids[i] = fork();
        if (pids[i] < 0) {
            refused("fork");
        }
        if (pids[i] == 0) {
            if (put(GROUP "/cgroup.procs", "0") != 0) {
                refused("cgroup.procs");
            }
            if (i == LOADS) {
                zeroer();
            } else if (i > LOADS) {
                forker(board);
            }
            signal(SIGSEGV, on_fault);
            signal(SIGBUS, on_fault);
            load(i);
        }
    }
}

int main(int argc, char **argv)
{
    int seconds = argc > 2 ? atoi(argv[2]) : 10, i, st, wrong = 0, swap;
    pid_t pids[LOADS + 2];

    if (argc < 2) {
        fprintf(stderr, "usage: latemusl DEVICE [SECONDS [CASE]]\n");
        return 2;
    }
    for (i = 0; argc > 3 && i < CASES; i++) {
        only = strcmp(argv[3], case_name[i]) == 0 ? i : only;
    }
    board = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (board == MAP_FAILED) {
        refused("mmap");
    }
    if (access(ROOT "/cgroup.procs", F_OK) != 0 &&
        mount("cgroup2", ROOT, "cgroup2", 0, NULL) != 0) {
        refused("mount cgroup2");
    }
    (void)put(ROOT "/cgroup.subtree_control", "+memory");
    if ((mkdir(GROUP, 0755) != 0 && errno != EEXIST) || put(GROUP "/memory.high", "12M") != 0) {
        refused("memory.high");
    }
    swap = swapon(argv[1], 0) == 0;
    if (!swap && errno != EBUSY) {
        refused("swapon");
    }
    start(pids);
    /* interval: the processes run for the seconds given */
    sleep((unsigned)seconds);
    board->stop = 1;
    for (i = 0; i < LOADS + 2; i++) {
        if (pids[i] != 0 && (waitpid(pids[i], &st, 0) != pids[i] || st != 0)) {
            printf("latemusl: process %d ended with status 0x%x\n", i, (unsigned)st);
            wrong = 1;
        }
    }
    board->made[FORK] /= 2;
    for (i = 0; i < CASES; i++) {
        printf("latemusl: %s: %u made, %u on a page out of memory, %u failed\n", case_name[i],
               (unsigned)board->made[i], (unsigned)board->out[i], (unsigned)board->bad[i]);
        wrong |= board->bad[i] != 0;
    }
    rmdir(GROUP);
    if (swap && swapoff(argv[1]) != 0) {
        printf("latemusl: swapoff: errno %d\n", errno);
        wrong = 1;
    }
    puts(wrong ? "LATEMUSL FAIL" : "LATEMUSL OK");
    return wrong;
}
