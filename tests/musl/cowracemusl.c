/**
 * cowracemusl: a manual check that threads which store to the pages a fork
 * left shared, whose copies the kernel may install together (`cow_copy_batch`,
 * rach2/sys/mm/paging.c), lose no store and read no page that was replaced,
 * whatever is done to the memory meanwhile.
 *
 * Usage: cowracemusl [-s SWAP] [-n ROUNDS] [CASE...]
 *
 * A round fills PAGES pages and forks a holder, which keeps every page shared
 * and at the end must find in each what it held at the fork. Then WORKERS
 * threads store to a word of their own in each page, in one order in every
 * other round, so that they meet at a page, and far apart in the rest, while
 * the main thread makes the change of the case again and again:
 *
 *     tell      none: one thread stores to a page, a second stores to it a
 *               moment later and tells a third, which reads the page all the
 *               time and must then find the second's store. The main thread
 *               stores to another page meanwhile
 *     same      none
 *     dontneed  MADV_DONTNEED of the middle
 *     munmap    the middle unmapped and mapped anew
 *     none      the middle made PROT_NONE, read-only and writable
 *     mremap    the middle moved away and back
 *     fork      a second fork, whose child must find the first stores of each
 *               thread and none after one it lacks, then and later
 *     collapse  MADV_COLLAPSE of the whole, on x86-64 alone
 *     pin       vmsplice(2) of the pages to a pipe, which pins each
 *     out       reclaim, which a ballast process and a memory.high make take
 *               pages to the swap area SWAP, which mkswap(8) prepared
 *     exec      in a process of its own, this program executed anew
 *     exit      in a process of its own, its end
 *
 * A thread whose store faults, since the page is away, stores again. For
 * each case the program prints the changes made, the page faults of the
 * rounds and the pages of memory that are gone after them, which a reference
 * kept too long would make; `tell` prints how many of the second stores met
 * the first one's fault and took none of their own, without which it proves
 * nothing, and how many of all of them the third thread did not read; `out`
 * prints how many pages were out of memory when it looked. It ends with
 * COWRACEMUSL OK and exits 0, or COWRACEMUSL FAIL and exits 1. Run it as root
 * on a machine of four processors and 512 MiB that does nothing else, since
 * other work changes the count of free pages:
 *
 *     exec /musl/cowracemusl -s /dev/disk0p2
 */
#define _GNU_SOURCE /* mremap, vmsplice, sched_setaffinity */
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
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE     4096ul
#define WORDS    (PAGE / sizeof(uint32_t))
#define SPAN     (512ul * PAGE)
#define PAGES    1024u
#define FROM     (PAGES / 4)
#define TO       (3 * PAGES / 4)
#define WORKERS  3
#define KEPT     8u /* the word of a page no thread stores to */
#define BALLAST  (4 * PAGES)
#define LOST_MAX 1024l /* pages other work of the system may take meanwhile */
#define ROOT     "/sys/fs/cgroup"
#define GROUP    ROOT "/cowrace"
#define EXECUTED 7 /* the exit status of the program `exec` executes */

#ifndef MADV_COLLAPSE
#define MADV_COLLAPSE 25
#endif

enum { TELL, SAME, DONTNEED, MUNMAP, NONE, MREMAP, FORK, COLLAPSE, PIN, OUT, EXEC, EXIT, CASES };

static const char *const case_name[CASES] = {"tell", "same",   "dontneed", "munmap",
                                             "none", "mremap", "fork",     "collapse",
                                             "pin",  "out",    "exec",     "exit"};

/* What the processes share. */
struct board {
    volatile int release; /* the holder may judge its pages and end */
    volatile int judged;  /* a second child has judged its pages once */
    volatile int later;   /* the parent's threads have stored to every page */
    volatile int stop;    /* the ballast ends */
};

static struct board *board;
static volatile uint32_t *base;
static unsigned char *aside;
static uint32_t order[PAGES]; /* the pages in the order of a round */
static int now, failures, ends[2];
static uint32_t rounds = 24, round_now, changes, met, stale, swapped;
static char self[512];

/* The threads begin a round when `go` moves and count themselves in `ended`
 * at its end. */
static volatile uint32_t go, ended;

/* The case `tell`: the page the threads are at, the store the first thread
 * has made, the one the second tells of and the one the third has read, each
 * a page's number and one more; and how long a fault takes, in ns. */
static volatile uint32_t at_page, first_made, told, answered;
static volatile uint32_t fault_ns = 2000;

static __thread sigjmp_buf back;

/** Leave the access that faulted. */
static void on_fault(int signo)
{
    siglongjmp(back, signo);
}

/** A random number below `n` from the state `*seed`. */
static uint32_t below(uint32_t *seed, uint32_t n)
{
    *seed ^= *seed << 13;
    *seed ^= *seed >> 17;
    *seed ^= *seed << 5;
    return *seed % n;
}

/** The monotonic clock in nanoseconds. */
static uint64_t clock_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/** Report a failed check of the case under way. */
static void fail(const char *what, uint32_t page, uint32_t got)
{
    if (__sync_fetch_and_add(&failures, 1) < 20) {
        dprintf(1, "cowracemusl: fail: %s: round %u: page %u: %s: 0x%08x\n", case_name[now],
                (unsigned)round_now, (unsigned)page, what, (unsigned)got);
    }
}

/** End the process for the call `what`, which failed. */
static void refused(const char *what)
{
    dprintf(1, "cowracemusl: %s: %s: errno %d\n", case_name[now], what, errno);
    _exit(2);
}

/** Run on processor `cpu` alone from now on. */
static void run_on(int cpu)
{
    cpu_set_t set;

    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (sched_setaffinity(0, sizeof(set), &set) != 0) {
        refused("sched_setaffinity");
    }
}

/** What page `i` holds at the fork in every word that is looked at. */
static uint32_t old_word(uint32_t i)
{
    return 0x01D00000u | i;
}

/** What the thread `t` stores to page `i` in this round. */
static uint32_t new_word(uint32_t i, int t)
{
    return 0x80000000u | (round_now & 0x7FFu) << 20 | (uint32_t)t << 16 | i;
}

/** The `n`th page of thread `t`'s order in this round. */
static uint32_t page_of(uint32_t n, int t)
{
    return order[round_now % 2 ? (n + (uint32_t)t * (PAGES / WORKERS)) % PAGES : n];
}

/** The minor faults of the calling thread, or with RUSAGE_SELF as `who` of
 * the process. */
static long faults(int who)
{
    struct rusage u;

    if (getrusage(who, &u) != 0) {
        refused("getrusage");
    }
    return u.ru_minflt;
}

/** The free pages of the machine. */
static long pages_free(void)
{
    char line[128];
    long kib = -1;
    FILE *f = fopen("/proc/meminfo", "r");

    while (f && kib < 0 && fgets(line, sizeof(line), f)) {
        if (sscanf(line, "MemFree: %ld", &kib) != 1) {
            kib = -1;
        }
    }
    if (f) {
        fclose(f);
    }
    return kib / (long)(PAGE / 1024);
}

/** Store `v` to `*p`, again and again while the page is away. */
static void store(volatile uint32_t *p, uint32_t v)
{
    (void)sigsetjmp(back, 0);
    *p = v;
}

/** `tell`: store to the page the three are at, and note how long it took. */
static void tell_first(uint32_t i)
{
    uint64_t t = clock_ns();

    base[i * WORDS] = new_word(i, 0);
    first_made = i + 1;
    t = clock_ns() - t;
    fault_ns = (uint32_t)((fault_ns * 7ull + (t < 1000000u ? t : 1000000u)) / 8);
}

/** `tell`: store to the page at a random moment of the first thread's fault,
 * tell of it, and count a store that met the fault and took none. */
static void tell_second(uint32_t i, uint32_t *seed)
{
    long before = faults(RUSAGE_THREAD);
    uint64_t end = clock_ns() + below(seed, 2 * fault_ns + 200);
    int early;

    while (clock_ns() < end) {
    }
    base[i * WORDS + 1] = new_word(i, 1);
    early = first_made != i + 1;
    told = i + 1;
    if (early && faults(RUSAGE_THREAD) == before) {
        __sync_fetch_and_add(&met, 1);
    }
}

/** `tell`: read the page until the second thread tells of its store, and
 * then once more. */
static void tell_third(uint32_t i)
{
    uint32_t got;

    while (told != i + 1) {
        (void)base[i * WORDS + 1];
    }
    got = base[i * WORDS + 1];
    if (got != new_word(i, 1)) {
        stale++;
    }
    answered = i + 1;
}

/** `tell`'s round for thread `t`. The main thread moves `at_page`. */
static void tell(int t, uint32_t *seed)
{
    uint32_t n, i;

    for (n = 0; n < PAGES / 2; n++) {
        i = order[n];
        (void)base[i * WORDS + 1]; /* a read-only translation of the page */
        __sync_fetch_and_add(&ended, 1);
        while (at_page != n + 1) {
        }
        if (t == 0) {
            tell_first(i);
        } else if (t == 1) {
            tell_second(i, seed);
        } else {
            tell_third(i);
        }
    }
}

/** A thread: in each round store to its word of every page. */
static void *worker(void *arg)
{
    int t = (int)(uintptr_t)arg, pass;
    uint32_t seen = 0, n, seed = 0x9E3779B9u * (uint32_t)(t + 1);

    run_on(t);
    for (;;) {
        while (go == seen) {
        }
        seen++;
        if (now == TELL) {
            tell(t, &seed);
        }
        for (pass = 0; now != TELL && pass < (now == OUT ? 8 : 1); pass++) {
            for (n = 0; n < PAGES; n++) {
                uint32_t i = page_of(n, t);

                store(&base[i * WORDS + (uint32_t)t], new_word(i, t));
            }
        }
        __sync_fetch_and_add(&ended, 1);
    }
    return NULL;
}

/** The main thread's part of `tell`: let the three begin at each page once
 * they have all read it, and store to a page of its own meanwhile. */
static void tell_lead(void)
{
    uint32_t n;

    for (n = 0; n < PAGES / 2; n++) {
        while (ended != WORKERS) {
        }
        ended = 0;
        at_page = n + 1;
        base[order[PAGES / 2 + n] * WORDS] = new_word(order[PAGES / 2 + n], 0);
        while (answered != order[n] + 1) {
        }
    }
    while (ended != WORKERS) {
    }
}

/** Whether the change drops pages, which then hold zeros. */
static int drops(void)
{
    return now == DONTNEED || now == MUNMAP;
}

/** Judge the parent's pages at a round's end: each store is there, but in a
 * page that was dropped, whose word no thread stores to is zero now. */
static void judge(void)
{
    uint32_t i, kept, got;
    int t;

    for (i = 0; i < PAGES; i++) {
        kept = base[i * WORDS + KEPT];
        if (kept != old_word(i) && !(drops() && kept == 0 && i >= FROM && i < TO)) {
            fail("the word no thread stores to", i, kept);
        }
        for (t = 0; t < WORKERS && now != TELL; t++) {
            got = base[i * WORDS + (uint32_t)t];
            if (got != new_word(i, t) && !(kept == 0 && got == 0)) {
                fail("a store was lost", i, got);
            }
        }
    }
}

/** Wait until `*flag` is not 0. */
static void await(const volatile int *flag)
{
    while (!*flag) {
        /* interval: a flag of another process is looked at every 100 us */
        usleep(100);
    }
}

/** The holder: keep the pages shared, and end with whether each still holds
 * what it held at the fork. */
static void holder(void)
{
    uint32_t i, t;

    await(&board->release);
    for (i = 0; i < PAGES; i++) {
        for (t = 0; t <= KEPT; t++) {
            if (base[i * WORDS + t] != old_word(i)) {
                _exit(1);
            }
        }
    }
    _exit(0);
}

/** The pages of thread `t`'s order whose store the process has, when they are
 * its first ones; or -1. */
static int first_stores(int t)
{
    uint32_t n, i, got;
    int have = 0, lacks = 0;

    for (n = 0; n < PAGES; n++) {
        i = page_of(n, t);
        got = base[i * WORDS + (uint32_t)t];
        if (got == new_word(i, t) && !lacks) {
            have++;
        } else if (got == old_word(i)) {
            lacks = 1;
        } else {
            return -1;
        }
    }
    return have;
}

/** The child of a second fork: find the first stores of each thread and none
 * after one it lacks, and the same ones once the threads have ended. */
static void second_child(void)
{
    int have[WORKERS], t;

    for (t = 0; t < WORKERS; t++) {
        have[t] = first_stores(t);
        if (have[t] < 0) {
            _exit(1);
        }
    }
    board->judged = 1;
    await(&board->later);
    for (t = 0; t < WORKERS; t++) {
        if (first_stores(t) != have[t]) {
            _exit(3);
        }
    }
    _exit(0);
}

/** fork(2) by the system call alone, since musl's waits for its other
 * threads' locks. */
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

/** Fork beside the threads' stores and judge the child, once a round. */
static void change_fork(void)
{
    pid_t pid;
    int st;

    board->judged = 0;
    board->later = 0;
    pid = raw_fork();
    if (pid == 0) {
        second_child();
    }
    while (ended != WORKERS) {
    }
    board->later = 1;
    st = status_of(pid);
    if (st != 0) {
        fail("the second child's status", 0, (uint32_t)st);
    }
}

/** Pin the pages by a pipe, 16 at a time, and let them go. */
static void change_pin(void)
{
    static unsigned char sink[16 * PAGE];
    struct iovec v;
    uint32_t i;

    for (i = 0; i < PAGES && ended != WORKERS; i += 16) {
        v.iov_base = (void *)(base + i * WORDS);
        v.iov_len = sizeof(sink);
        if (vmsplice(ends[1], &v, 1, 0) != (ssize_t)sizeof(sink)) {
            refused("vmsplice");
        }
        for (v.iov_len = 0; v.iov_len < sizeof(sink);) {
            ssize_t n = read(ends[0], sink, sizeof(sink) - v.iov_len);

            if (n <= 0) {
                refused("read");
            }
            v.iov_len += (size_t)n;
        }
    }
}

/** Make the middle PROT_NONE, read-only and writable again. */
static void change_none(void *middle, size_t len)
{
    if (mprotect(middle, len, PROT_NONE) != 0 || mprotect(middle, len, PROT_READ) != 0 ||
        mprotect(middle, len, PROT_READ | PROT_WRITE) != 0) {
        refused("mprotect");
    }
}

/** The pages of the mapping out of memory. */
static uint32_t pages_out(void)
{
    static unsigned char in[PAGES];
    uint32_t i, n = 0;

    if (mincore((void *)base, PAGES * PAGE, in) != 0) {
        refused("mincore");
    }
    for (i = 0; i < PAGES; i++) {
        n += !(in[i] & 1);
    }
    return n;
}

/** Make the change of the case once. */
static void change(void)
{
    void *middle = (void *)(base + FROM * WORDS);
    size_t len = (TO - FROM) * PAGE;

    changes++;
    switch (now) {
    case DONTNEED:
        if (madvise(middle, len, MADV_DONTNEED) != 0) {
            refused("madvise");
        }
        break;
    case MUNMAP:
        if (munmap(middle, len) != 0 ||
            mmap(middle, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1,
                 0) == MAP_FAILED) {
            refused("munmap");
        }
        break;
    case NONE:
        change_none(middle, len);
        break;
    case MREMAP:
        if (mremap(middle, len, len, MREMAP_MAYMOVE | MREMAP_FIXED, aside) == MAP_FAILED ||
            mremap(aside, len, len, MREMAP_MAYMOVE | MREMAP_FIXED, middle) == MAP_FAILED) {
            refused("mremap");
        }
        break;
    case COLLAPSE:
        (void)madvise((void *)base, PAGES * PAGE, MADV_COLLAPSE);
        break;
    case PIN:
        change_pin();
        break;
    case OUT:
        swapped += pages_out();
        break;
    default:
        changes--;
        break;
    }
}

/** Fill the pages for a round, in a mapping made anew. */
static void prepare(uint32_t *seed)
{
    uint32_t i, t;

    if (mmap((void *)base, PAGES * PAGE, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) {
        refused("mmap");
    }
    (void)madvise((void *)base, PAGES * PAGE, MADV_NOHUGEPAGE);
    for (i = 0; i < PAGES; i++) {
        for (t = 0; t <= KEPT; t++) {
            base[i * WORDS + t] = old_word(i);
        }
        order[i] = i;
    }
    for (i = PAGES - 1; i > 0; i--) {
        uint32_t j = below(seed, i + 1), k = order[i];

        order[i] = order[j];
        order[j] = k;
    }
    if (now == COLLAPSE) {
        (void)madvise((void *)base, PAGES * PAGE, MADV_HUGEPAGE);
    }
}

/** Have the threads store while the main thread makes the changes. */
static void race(void)
{
    ended = 0;
    at_page = first_made = told = answered = 0;
    __sync_fetch_and_add(&go, 1);
    if (now == TELL) {
        tell_lead();
    } else if (now == FORK || now == COLLAPSE) {
        /* interval: the change comes at a random moment of the stores */
        usleep(round_now * 37 % 400);
    }
    if (now == FORK) {
        changes++;
        change_fork();
    }
    while (ended != WORKERS) {
        change();
    }
}

/** Start the threads, which wait for the first round. */
static void start_workers(void)
{
    pthread_t thread;
    int t;

    go = 0;
    for (t = 0; t < WORKERS; t++) {
        if (pthread_create(&thread, NULL, worker, (void *)(uintptr_t)t) != 0) {
            refused("pthread_create");
        }
    }
}

/** The process of `exec` and `exit`: the threads store, and the main thread
 * ends the process or executes this program anew. */
static void ended_beside(void)
{
    static char *const args[] = {self, (char *)"-x", NULL};
    static char *const none[] = {NULL};

    start_workers();
    __sync_fetch_and_add(&go, 1);
    /* interval: the end comes at a random moment of the stores */
    usleep(round_now * 53 % 600);
    if (now == EXIT) {
        _exit(EXECUTED);
    }
    execve(self, args, none);
    _exit(3);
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

/** Enter a group whose memory.high is less than this process and the ballast
 * it starts there use, and return the ballast's process. */
static pid_t squeeze(void)
{
    volatile unsigned char *b;
    char high[32];
    pid_t pid;
    uint32_t i;

    snprintf(high, sizeof(high), "%lu", (PAGES + BALLAST) / 4 * PAGE);
    if (access(ROOT "/cgroup.procs", F_OK) != 0 &&
        mount("cgroup2", ROOT, "cgroup2", 0, NULL) != 0) {
        refused("mount cgroup2");
    }
    (void)put_file(ROOT "/cgroup.subtree_control", "+memory");
    if ((mkdir(GROUP, 0755) != 0 && errno != EEXIST) || put_file(GROUP "/memory.high", high) != 0 ||
        put_file(GROUP "/cgroup.procs", "0") != 0) {
        refused("memory.high");
    }
    board->stop = 0;
    pid = raw_fork();
    if (pid != 0) {
        return pid;
    }
    b = mmap(NULL, BALLAST * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (i = 0; b != MAP_FAILED && !board->stop; i = (i + 1) % BALLAST) {
        b[i * PAGE]++;
    }
    _exit(b == MAP_FAILED);
}

/** One round of the case under way. */
static void play(uint32_t *seed)
{
    pid_t pid;
    int st;

    prepare(seed);
    if (now == EXEC || now == EXIT) {
        changes++;
        board->release = 1;
        pid = raw_fork();
        if (pid == 0) {
            ended_beside();
        }
        st = status_of(pid);
        if (st != EXECUTED) {
            fail("the process's status", 0, (uint32_t)st);
        }
        pid = raw_fork(); /* the pages are as they were at the fork */
    } else {
        board->release = 0;
        pid = raw_fork();
    }
    if (pid == 0) {
        holder();
    }
    if (now != EXEC && now != EXIT) {
        race();
        judge();
        board->release = 1;
    }
    st = status_of(pid);
    if (st != 0) {
        fail("the holder's status", 0, (uint32_t)st);
    }
}

/** Run the case `now` and print what it did. */
static void run_case(void)
{
    uint32_t seed = 0x2545F491u;
    pid_t ballast = now == OUT ? squeeze() : 0;
    long before, free_before;

    changes = met = stale = swapped = 0;
    round_now = 0;
    play(&seed); /* so that what the case maps once is not taken for lost */
    before = faults(RUSAGE_SELF);
    free_before = pages_free();
    for (round_now = 1; round_now <= rounds; round_now++) {
        play(&seed);
    }
    round_now--;
    before = faults(RUSAGE_SELF) - before;
    free_before -= pages_free();
    printf("cowracemusl: %s: %u rounds, %u changes, %ld faults, %ld pages gone", case_name[now],
           (unsigned)rounds, (unsigned)changes, before, free_before);
    if (now == TELL) {
        printf(", %u stores met the fault, %u were not read", (unsigned)met, (unsigned)stale);
    } else if (now == OUT) {
        printf(", %u pages out of memory at each", (unsigned)(swapped / (changes ? changes : 1)));
    }
    printf("\n");
    fflush(stdout);
    if (stale != 0) {
        fail("stores another thread told of were not read", 0, stale);
    }
    if (now != OUT && free_before > LOST_MAX) {
        fail("pages of memory are gone", 0, (uint32_t)free_before);
    }
    if (ballast != 0) {
        board->stop = 1;
        if (status_of(ballast) != 0) {
            fail("the ballast's status", 0, 0);
        }
        (void)put_file(ROOT "/cgroup.procs", "0");
        rmdir(GROUP);
    }
}

/** Map what the cases use, and take the faults of an access to a page that is
 * away. */
static void set_up(void)
{
    struct sigaction sa;
    uintptr_t room;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_fault;
    sa.sa_flags = SA_NODEFER;
    sigaction(SIGSEGV, &sa, NULL);
    board = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    room =
        (uintptr_t)mmap(NULL, PAGES * PAGE + SPAN, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    aside = mmap(NULL, PAGES * PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (board == MAP_FAILED || room == (uintptr_t)MAP_FAILED || aside == MAP_FAILED ||
        pipe(ends) != 0) {
        refused("mmap");
    }
    base = (volatile uint32_t *)((room + SPAN - 1) & ~(SPAN - 1));
    (void)put_file("/sys/kernel/mm/transparent_hugepage/enabled", "madvise");
}

/** Whether the case `c` is named in `names`, or none is; `out` needs a swap
 * area and `collapse` huge pages. */
static int chosen(int c, char **names, const char *swap)
{
    int any = *names != NULL;

    if ((c == OUT && !swap) || (c == COLLAPSE && sizeof(void *) == 4)) {
        return 0;
    }
    for (; *names; names++) {
        if (strcmp(*names, case_name[c]) == 0) {
            return 1;
        }
    }
    return !any;
}

int main(int argc, char **argv)
{
    const char *swap = NULL;
    int opt;

    while ((opt = getopt(argc, argv, "s:n:x")) != -1) {
        if (opt == 'x') {
            return EXECUTED;
        }
        if (opt == 's') {
            swap = optarg;
        } else if (opt == 'n') {
            rounds = (uint32_t)atoi(optarg);
        } else {
            fprintf(stderr, "usage: cowracemusl [-s SWAP] [-n ROUNDS] [CASE...]\n");
            return 2;
        }
    }
    if (readlink("/proc/self/exe", self, sizeof(self) - 1) <= 0) {
        refused("readlink");
    }
    set_up();
    if (swap && swapon(swap, 0) != 0 && errno != EBUSY) {
        refused("swapon");
    }
    run_on(WORKERS);
    start_workers();
    for (now = 0; now < CASES; now++) {
        if (chosen(now, argv + optind, swap)) {
            run_case();
        }
    }
    puts(failures ? "COWRACEMUSL FAIL" : "COWRACEMUSL OK");
    fflush(stdout);
    _exit(failures != 0);
}
