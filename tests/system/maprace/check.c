/*
 * Race page faults on a mapped file against what takes or changes its pages,
 * which are reclaim, write(2), stores, truncation, hole punching and unlink,
 * from process 1 of a machine of its own, and power off.
 *
 * Every word of a page names its file, its page and the generation of its
 * bytes. The process that changes a page raises the page's `high` before the
 * change and its `low` after it, so a reader that finds the two equal around
 * its read knows what the page must hold. It holds each mapping to what
 * mmap(2) promises: a shared one shows every finished change, a private one
 * something the file held since it was mapped, and neither another file's
 * page or anything but SIGBUS past the end. A change by write(2) or another
 * process's store may show late, once reclaim's flush is done (`LATE_TRIES`).
 *
 * Two races more use anonymous pages, which forks share and stores copy, while
 * reclaim takes them to swap: each process holds every word of a page to the
 * one it last gave it.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/wait.h>
#include <unistd.h>

#define CG    "/sys/fs/cgroup"
#define GROUP CG "/race"
#define DATA  "/data"
#define MEM   "/mem"
#define FILES "/dev/disk0p1"
#define SWAP  "/dev/disk0p2"
#define PAGE  4096u
#define WORDS (PAGE / 4u)

/* The pages of the raced file, 8 MiB, and memory.high of the processes that
 * use it, less than the file, so that reclaim never rests. It is not
 * memory.max, at which a process is ended when reclaim gets nothing, as when
 * a writer has the file's lock each time. */
#define PAGES      2048u
#define GROUP_HIGH "6291456\n"

/* A reader's step: the pages it drops and faults again, how many such
 * windows it goes on judging, and, of the oldest, the pages it writes itself
 * where write(2) is raced, since a stale page shows once it is written; and
 * the steps between two mappings of the file. */
#define WINDOW  16u
#define RING    8u
#define RENEWED 4u
#define REMAP   64u
#define SAMPLES 17u

/* What the punch race leaves its processes of the memory whose want sends
 * the file's pages to swap: less than the file, and more than they need of
 * their own at once. */
#define SLACK (4u << 20)

/* How often a shared page that does not show a finished change is read again,
 * a millisecond apart, before it is wrong: reclaim gives a page up before it
 * flushes the other processors' translations of it, here as in Linux
 * (mm/vmscan.c:1559 and 1574 of 6.18.67), so that one may read the old bytes
 * for as long as that flush takes, and no longer. */
#define LATE_TRIES 1000u

#define READERS 6
#define ACTORS  2

/* The files of the unlink race that may be held at once, mapped or being
 * written, for the data partition to have room. */
#define FILES_HELD 4u

/* The least each race does before it ends, and the rounds after which it
 * ends without, for its counts to say what was missing. */
#define LEAST_JUDGED  100000u
#define LEAST_STOLEN  20000
#define MOST_ROUNDS_X 40u

/* The number of the file that takes freed pages, in the words' top byte. */
#define TAKER_ID 0xeeu

/* What a page holds at a generation. */
enum holds { DATA_BYTES, ZEROS, NOTHING };

/* The races, in the order they run. */
enum race { BY_WRITE, BY_STORE, BY_TRUNCATE, BY_CUT, BY_PUNCH, BY_COPY, BY_DISK, BY_UNLINK, RACES };

/* How a reader maps the file: shared through a read-only descriptor, shared
 * and writable though it stores nothing, or private with stores of its own. */
enum how { SHARED, SHARED_WRITABLE, PRIVATE };

#define REFAULTS {"workingset_refault_file "}
#define SWAPPED  {"\npswpout ", "zswpout "}, {"\npswpin ", "zswpin "}

static const struct {
    const char *name;
    uint32_t id;                /* the file's number in its words */
    uint32_t rounds;            /* the least rounds of the actor */
    const char *raced, *taker;  /* the file, and the one that takes its pages */
    const char *out[2], *in[2]; /* the counts of /proc/vmstat of its pages that
                                 * reclaim took, and of those that came back */
} races[RACES] = {
    {"write", 0x11u, 5000u, DATA "/raced", DATA "/taker", {"pgsteal_file "}, REFAULTS},
    {"store", 0x22u, 5000u, DATA "/raced", DATA "/taker", {"pgsteal_file "}, REFAULTS},
    {"truncate", 0x33u, 300u, DATA "/raced", DATA "/taker", {"pgsteal_file "}, REFAULTS},
    /* The same with no mapping that may store, so that the faults have the
     * file page cache read the pages, with no lock of the file held. */
    {"cut", 0x55u, 300u, DATA "/raced", DATA "/taker", {"pgsteal_file "}, REFAULTS},
    /* On tmpfs, since ext2 punches no holes, here or in Linux; reclaim takes
     * its pages to swap, by zswap's pool or straight to the partition. */
    {"punch", 0x44u, 1000u, MEM "/raced", MEM "/taker", SWAPPED},
    /* No file: anonymous pages, which each fork shares and each store
     * copies, swapped to zswap's pool, and then to the partition alone. */
    {"copy", 0x66u, 400u, NULL, NULL, SWAPPED},
    {"disk", 0x77u, 40u, NULL, NULL, SWAPPED},
    {"unlink", 0u, 60u, NULL, NULL, {"pgsteal_file "}, REFAULTS}};

/* What the processes of a race share. */
struct board {
    volatile uint32_t go, stop;
    volatile uint32_t current;       /* the newest file of the unlink race */
    volatile uint32_t seen[READERS]; /* the file each reader maps, or 0 */
    uint32_t judged[3];              /* pages judged, by `enum holds` */
    uint32_t unlinked;               /* pages judged of a file with no name */
    uint32_t moving;                 /* pages read during a change, unjudged */
    uint32_t late;                   /* pages that showed a change late */
    uint32_t stamped;                /* private stores read back */
    uint32_t faults;                 /* of the readers, by getrusage */
    uint32_t rounds;
    volatile uint32_t low[PAGES], high[PAGES];
};

static struct board *board;
static enum race race;

/* Whether the race is one of anonymous pages, and one of truncation. */
#define COPIES (race == BY_COPY || race == BY_DISK)
#define CUTS   (race == BY_TRUNCATE || race == BY_CUT)

static uint32_t seed;

/* The anonymous pages of the copy and disk races, and the word each has in this
 * process, which its children inherit with the pages. */
static uint32_t *copied;
static uint32_t copied_word[PAGES];

/* SIGBUS under `read_words` and `stamp`: where to go on, and where it hit. */
static sigjmp_buf bus_env;
static volatile sig_atomic_t bus_expected;
static volatile uintptr_t bus_at;
static volatile int bus_code;

/** Print the first error and stop the machine, or the child that met it. */
static void fail(const char *what)
{
    int error = errno;

    dprintf(2, "MAPRACE FAIL: %s: %s: %s\n", races[race].name, what, strerror(error));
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

/** The next number of the process's own xorshift sequence, below `n`. */
static uint32_t below(uint32_t n)
{
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed % n;
}

/** The word every place of page `page` of file `id` has at generation `g`,
 * whose low byte alone is in it, so that a word read half written differs
 * from a whole one in nothing but the generation. */
static uint32_t word_of(uint32_t id, uint32_t page, uint32_t g)
{
    return id << 24 | page << 8 | (g & 0xffu);
}

/** What a page of the race's file holds at generation `g`. The truncation
 * takes each page round three states, past the end, zeros and bytes, and the
 * punch round two. */
static enum holds holds_at(uint32_t g)
{
    if (CUTS) {
        return g % 3 == 1 ? DATA_BYTES : g % 3 == 2 ? NOTHING : ZEROS;
    }
    if (race == BY_PUNCH) {
        return g % 2 == 1 ? DATA_BYTES : ZEROS;
    }
    return DATA_BYTES;
}

/** Note that a change of pages [first, end) begins. */
static void change_begins(uint32_t first, uint32_t end)
{
    uint32_t i;

    for (i = first; i < end; i++) {
        board->high[i] = board->low[i] + 1;
    }
    __sync_synchronize();
}

/** Note that the change of pages [first, end) has ended. */
static void change_ended(uint32_t first, uint32_t end)
{
    uint32_t i;

    __sync_synchronize();
    for (i = first; i < end; i++) {
        board->low[i] = board->high[i];
    }
}

/** Fill a page's words. */
static void fill(uint32_t *page, uint32_t word)
{
    uint32_t i;

    for (i = 0; i < WORDS; i++) {
        page[i] = word;
    }
}

/** Write page `page` of `fd` as file `id` has it at generation `g`. */
static void put_page(int fd, uint32_t id, uint32_t page, uint32_t g)
{
    static uint32_t bytes[WORDS];

    fill(bytes, word_of(id, page, g));
    check(pwrite(fd, bytes, PAGE, (off_t)page * PAGE) == (ssize_t)PAGE, "write a page");
}

/** Give the next generation of bytes to page `page` of the race's file. */
static void renew(int fd, uint32_t page)
{
    change_begins(page, page + 1);
    put_page(fd, races[race].id, page, board->high[page]);
    change_ended(page, page + 1);
}

/** Begin a change of page `page`, which any process of the race may make,
 * unless another's is under way: 1 once begun, else 0. */
static int claim(uint32_t page)
{
    uint32_t g = board->low[page];

    return __sync_bool_compare_and_swap(&board->high[page], g, g + 1);
}

/** Write `count` pages of a file with bytes of its own, from none, so that
 * the frames and the blocks freed this moment are taken at once. */
static void take_freed(int fd, uint32_t count)
{
    uint32_t i;

    check(ftruncate(fd, 0) == 0, "empty the taker");
    for (i = 0; i < count; i++) {
        put_page(fd, TAKER_ID, i, 0);
    }
}

/** Go back to the read that met SIGBUS. */
static void on_bus(int sig, siginfo_t *info, void *context)
{
    (void)sig;
    (void)context;
    if (!bus_expected) {
        fail("SIGBUS outside a judged read");
    }
    bus_at = (uintptr_t)info->si_addr;
    bus_code = info->si_code;
    siglongjmp(bus_env, 1);
}

/** Whether the SIGBUS just met names an address of the page at `at`. */
static int bus_in(const volatile uint32_t *at)
{
    return bus_code == BUS_ADRERR && bus_at - (uintptr_t)at < PAGE;
}

/** Read SAMPLES words of the page at `at` into `out`: word 0, and one of
 * each 64 from `from`, 1 to 63, on. Return 0, or 1 for a SIGBUS. */
static int read_words(const volatile uint32_t *at, uint32_t from, uint32_t *out)
{
    uint32_t i;

    if (sigsetjmp(bus_env, 0) != 0) {
        bus_expected = 0;
        check(bus_in(at), "SIGBUS names no address of the page read");
        return 1;
    }
    bus_expected = 1;
    out[0] = at[0];
    for (i = 1; i < SAMPLES; i++) {
        out[i] = at[(i - 1) * 64 + from];
    }
    bus_expected = 0;
    return 0;
}

/** Store `stamp` in word 0 of the private page at `at` and read it back into
 * `*out`. Return 0, or 1 for a SIGBUS. */
static int stamp_word(volatile uint32_t *at, uint32_t stamp, uint32_t *out)
{
    if (sigsetjmp(bus_env, 0) != 0) {
        bus_expected = 0;
        check(bus_in(at), "SIGBUS names no address of the page stored to");
        return 1;
    }
    bus_expected = 1;
    at[0] = stamp;
    *out = at[0];
    bus_expected = 0;
    return 0;
}

/** Whether a generation in [lo, hi] leaves a page past the end. */
static int gone_within(uint32_t lo, uint32_t hi)
{
    uint32_t g;

    for (g = lo; g <= hi; g++) {
        if (holds_at(g) == NOTHING) {
            return 1;
        }
    }
    return 0;
}

/** Whether `word` is one that page `page` of the race's file held at a
 * generation in [lo, hi], of which the last 256 tell bytes apart. */
static int held_within(uint32_t word, uint32_t page, uint32_t lo, uint32_t hi)
{
    uint32_t g = hi, n;

    for (n = 0; n < 256 && g >= lo && g > 0; n++, g--) {
        enum holds h = holds_at(g);

        if ((h == ZEROS && word == 0) ||
            (h == DATA_BYTES && word == word_of(races[race].id, page, g))) {
            return 1;
        }
    }
    return 0;
}

/* The first and last generation a read may show. */
struct span {
    uint32_t lo, hi;
};

/** Report page `page`, whose mapping `how` showed `word`, or a SIGBUS or its
 * absence, against the generations it was held to, and what read(2) finds. */
static void wrong(const char *what, enum how how, int fd, uint32_t page, uint32_t word,
                  struct span held)
{
    static const char *const names[] = {"shared", "shared writable", "private"};
    char text[256];
    uint32_t now = 0;
    ssize_t n = pread(fd, &now, sizeof(now), (off_t)page * PAGE + 4);

    snprintf(text, sizeof(text),
             "%s: page %u, %s mapping: word %08x, generations %u to %u (last byte %02x), "
             "read(2) gives %d bytes, %08x",
             what, page, names[how], word, held.lo, held.hi, held.hi & 0xffu, (int)n, now);
    errno = 0;
    fail(text);
}

/** Read page `page` of the mapping at `base` and hold it to its generation.
 * `since` has, for a private mapping, the generation each page had when its
 * bytes can first have been taken. 1 once it is judged, or 0 when a shared
 * page does not show a finished change that may show late and `last` is 0. */
static int judge_once(uint32_t *base, enum how how, int fd, uint32_t page, const uint32_t *since,
                      int last)
{
    const volatile uint32_t *at = base + (size_t)page * WORDS;
    uint32_t words[SAMPLES], lo, hi, i, first;
    enum holds want;
    int bus;

    lo = board->low[page];
    __sync_synchronize();
    bus = read_words(at, 1 + below(63), words);
    __sync_synchronize();
    hi = board->high[page];
    if (lo != hi) {
        __sync_fetch_and_add(&board->moving, 1);
        if (how != PRIVATE) {
            return 1;
        }
    }
    want = holds_at(lo);
    if (lo == hi && want == NOTHING && !bus) {
        wrong("a page past the end is mapped", how, fd, page, words[1], (struct span){lo, hi});
    }
    if (bus) {
        if (!gone_within(lo, hi)) {
            wrong("SIGBUS inside the file", how, fd, page, 0, (struct span){lo, hi});
        }
    } else if (how == PRIVATE) {
        first = since[page];
        if (CUTS) {
            for (i = lo; i > first; i--) {
                if (holds_at(i) == NOTHING) {
                    first = i;
                }
            }
        }
        for (i = 1; i < SAMPLES; i++) {
            if (!held_within(words[i], page, first, hi)) {
                wrong("bytes the file did not hold", how, fd, page, words[i],
                      (struct span){first, hi});
            }
        }
    } else {
        for (i = 0; i < SAMPLES; i++) {
            if (words[i] != (want == ZEROS ? 0 : word_of(races[race].id, page, lo))) {
                if (!last && (race == BY_WRITE || race == BY_STORE)) {
                    return 0;
                }
                wrong("a finished change does not show", how, fd, page, words[i],
                      (struct span){lo, hi});
            }
        }
    }
    if (lo == hi) {
        __sync_fetch_and_add(&board->judged[want], 1);
    }
    return 1;
}

/** Judge page `page` as `judge_once` does, again while it shows an old
 * generation, LATE_TRIES times at most. */
static void judge(uint32_t *base, enum how how, int fd, uint32_t page, const uint32_t *since)
{
    uint32_t tries;

    for (tries = 0; !judge_once(base, how, fd, page, since, tries == LATE_TRIES); tries++) {
        if (tries == 0) {
            __sync_fetch_and_add(&board->late, 1);
        }
        /* interval: a late page is read again every millisecond */
        usleep(1000);
    }
}

/** Store to page `page` of the private mapping at `base` and read the store
 * back, which only a truncation may take from it. */
static void stamp(uint32_t *base, int fd, uint32_t page)
{
    static uint32_t count;
    uint32_t lo, hi, got = 0, want = 0x5a000000u | (++count & 0xffffffu);
    int bus;

    lo = board->low[page];
    __sync_synchronize();
    bus = stamp_word(base + (size_t)page * WORDS, want, &got);
    __sync_synchronize();
    hi = board->high[page];
    if (bus) {
        if (!gone_within(lo, hi)) {
            wrong("SIGBUS at a store inside the file", PRIVATE, fd, page, 0, (struct span){lo, hi});
        }
        return;
    }
    if (got != want && !(CUTS && lo != hi)) {
        wrong("a private store is lost", PRIVATE, fd, page, got, (struct span){lo, hi});
    }
    __sync_fetch_and_add(&board->stamped, 1);
}

/** Map the race's file as `how` says, its generations of now in `since`. */
static uint32_t *map_file(int fd, enum how how, uint32_t *since)
{
    uint32_t *base;

    memcpy(since, (const void *)board->low, sizeof(board->low));
    __sync_synchronize();
    base = mmap(NULL, (size_t)PAGES * PAGE, how == SHARED ? PROT_READ : PROT_READ | PROT_WRITE,
                how == PRIVATE ? MAP_PRIVATE : MAP_SHARED, fd, 0);
    check(base != MAP_FAILED, "map the file");
    return base;
}

/** Write page `page` of the file through `fd` and judge it in the shared
 * mapping at `base`, unless another process is writing it. */
static void renew_and_judge(uint32_t *base, enum how how, int fd, uint32_t page)
{
    if (claim(page)) {
        __sync_synchronize();
        put_page(fd, races[race].id, page, board->high[page]);
        change_ended(page, page + 1);
        judge(base, how, fd, page, NULL);
    }
}

/** Drop windows of the file from a mapping and fault them again, and judge
 * them and the windows before them, until the race stops. */
static void read_mapped(enum how how)
{
    static uint32_t since[PAGES];
    uint32_t ring[RING] = {0}, step, i, w, p;
    uint32_t *base;
    int fd = open(races[race].raced, how == SHARED_WRITABLE ? O_RDWR : O_RDONLY);
    int writer = open(races[race].raced, O_RDWR);

    check(fd >= 0 && writer >= 0, "open the raced file");
    base = map_file(fd, how, since);
    for (step = 0; !board->stop; step++) {
        if (step % REMAP == REMAP - 1) {
            check(munmap(base, (size_t)PAGES * PAGE) == 0, "unmap the file");
            base = map_file(fd, how, since);
        }
        w = below(PAGES / WINDOW) * WINDOW;
        ring[step % RING] = w;
        for (p = w; p < w + WINDOW; p++) {
            since[p] = board->low[p];
        }
        __sync_synchronize();
        check(madvise(base + (size_t)w * WORDS, WINDOW * PAGE, MADV_DONTNEED) == 0,
              "drop a window");
        for (i = 0; i < RING; i++) {
            w = ring[(step + i) % RING];
            for (p = w; p < w + WINDOW; p++) {
                judge(base, how, fd, p, since);
            }
        }
        if (how == PRIVATE) {
            stamp(base, fd, w + below(WINDOW));
        } else if (race == BY_WRITE && step >= RING) {
            w = ring[(step + 1) % RING];
            for (i = 0; i < RENEWED; i++) {
                renew_and_judge(base, how, writer, w + below(WINDOW));
            }
        }
    }
    check(munmap(base, (size_t)PAGES * PAGE) == 0, "unmap the file");
    close(writer);
    close(fd);
}

/** The path of file `n` of the unlink race, in `path`. */
static void unlink_path(char *path, size_t cap, uint32_t n)
{
    snprintf(path, cap, DATA "/named%u", n);
}

/** The number of file `n` of the unlink race in its words. */
static uint32_t unlink_id(uint32_t n)
{
    return 1 + n % 200;
}

/** Judge page `page` of file `n` of the unlink race, whose bytes never
 * change, named or not. */
static void judge_named(const uint32_t *base, enum how how, int fd, uint32_t n, uint32_t page)
{
    uint32_t words[SAMPLES], i;
    int bus = read_words(base + (size_t)page * WORDS, 1 + below(63), words);

    if (bus) {
        wrong("SIGBUS inside a file", how, fd, page, 0, (struct span){1, 1});
    }
    for (i = 0; i < SAMPLES; i++) {
        if (words[i] != word_of(unlink_id(n), page, 1)) {
            wrong("bytes of another file", how, fd, page, words[i], (struct span){1, 1});
        }
    }
}

/** Map each new file of the unlink race, and judge its pages while its name
 * goes and the next file is written, and a little longer. */
static void read_unlinked(int slot, enum how how)
{
    const size_t size = (size_t)PAGES * PAGE;
    char path[64];
    uint32_t n, p, w, pass;
    uint32_t *base;
    int fd;

    while (!board->stop) {
        n = board->current;
        unlink_path(path, sizeof(path), n);
        fd = open(path, how == SHARED_WRITABLE ? O_RDWR : O_RDONLY);
        if (fd < 0) {
            check(errno == ENOENT, "open a file of the unlink race");
            sched_yield();
            continue;
        }
        base = mmap(NULL, size, how == SHARED ? PROT_READ : PROT_READ | PROT_WRITE,
                    how == PRIVATE ? MAP_PRIVATE : MAP_SHARED, fd, 0);
        check(base != MAP_FAILED, "map a file of the unlink race");
        board->seen[slot] = n;
        for (pass = 0; pass < 32 && !board->stop;) {
            int nameless = board->current != n;

            w = below(PAGES / WINDOW) * WINDOW;
            check(madvise(base + (size_t)w * WORDS, WINDOW * PAGE, MADV_DONTNEED) == 0,
                  "drop a window");
            for (p = w; p < w + WINDOW; p++) {
                judge_named(base, how, fd, n, p);
            }
            __sync_fetch_and_add(nameless ? &board->unlinked : &board->judged[DATA_BYTES], WINDOW);
            pass += nameless;
        }
        close(fd);
        check(munmap(base, size) == 0, "unmap a file of the unlink race");
        board->seen[slot] = 0;
    }
}

/** Hold every word of page `p` of the copy race to the one this process last
 * gave it. */
static void judge_copied(uint32_t p)
{
    const volatile uint32_t *at = copied + (size_t)p * WORDS;
    uint32_t i, word;
    char text[96];

    for (i = 0; i < WORDS; i++) {
        word = at[i];
        if (word != copied_word[p]) {
            snprintf(text, sizeof(text), "anonymous page %u has %08x at word %u, not %08x", p, word,
                     i, copied_word[p]);
            errno = 0;
            fail(text);
        }
    }
}

/** Judge `n` pages of the copy race and give about half of them another
 * word. */
static void copy_steps(uint32_t n)
{
    uint32_t i, p;

    for (i = 0; i < n; i++) {
        p = below(PAGES);
        judge_copied(p);
        if (below(2)) {
            copied_word[p] = word_of(races[race].id, p, below(256));
            fill(copied + (size_t)p * WORDS, copied_word[p]);
        }
    }
    __sync_fetch_and_add(&board->judged[DATA_BYTES], n);
}

/** Fork a child and use the anonymous pages beside it, once. */
static void copy_round(void)
{
    int status;
    pid_t pid = fork();

    check(pid >= 0, "fork in the copy race");
    if (pid == 0) {
        seed ^= 0x5bd1e995u;
        copy_steps(256);
        _exit(0);
    }
    copy_steps(256);
    check(waitpid(pid, &status, 0) == pid && status == 0, "a child of the copy race failed");
}

/** The sum of the counts `keys` of /proc/vmstat, the second of which may be
 * NULL. */
static long long vmstat(const char *const keys[2])
{
    char buf[16384], *at;
    long long sum = 0;
    ssize_t n;
    int fd = open("/proc/vmstat", O_RDONLY), i;

    check(fd >= 0, "/proc/vmstat");
    n = read(fd, buf, sizeof(buf) - 1);
    check(n > 0, "/proc/vmstat");
    buf[n] = 0;
    close(fd);
    for (i = 0; i < 2 && keys[i]; i++) {
        at = strstr(buf, keys[i]);
        check(at != NULL, keys[i]);
        sum += strtoll(at + strlen(keys[i]), NULL, 10);
    }
    return sum;
}

/** Whether the race may end after its actor's round `round`: its rounds are
 * done, and enough pages were judged and reclaimed, or never will be. */
static int enough(uint32_t round, long long stolen)
{
    uint32_t judged = board->judged[0] + board->judged[1] + board->judged[2] + board->unlinked;

    board->rounds = round;
    if (round % (races[race].rounds / 5) == 0) {
        dprintf(1, "maprace: %s: round %u, %u judged, %lld reclaimed\n", races[race].name, round,
                judged, vmstat(races[race].out) - stolen);
    }
    if (round < races[race].rounds) {
        return 0;
    }
    if (round % (races[race].rounds / 50 + 1) != 0) {
        return 0;
    }
    return round >= races[race].rounds * MOST_ROUNDS_X ||
           (judged >= LEAST_JUDGED && vmstat(races[race].out) - stolen >= LEAST_STOLEN);
}

/** Give pages new bytes, by write(2) or by stores through a shared mapping,
 * until the race stops. Actor 0 ends it. */
static void act_write(uint32_t actor, long long stolen)
{
    uint32_t round, page;
    uint32_t *base = NULL;
    int fd = open(races[race].raced, O_RDWR);

    check(fd >= 0, "open the raced file to write");
    if (race == BY_STORE) {
        base = mmap(NULL, (size_t)PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        check(base != MAP_FAILED, "map the file to store");
    }
    for (round = 1; !board->stop; round++) {
        page = below(PAGES);
        if (!claim(page)) {
            continue;
        }
        __sync_synchronize();
        if (base) {
            fill(base + (size_t)page * WORDS, word_of(races[race].id, page, board->high[page]));
        } else {
            put_page(fd, races[race].id, page, board->high[page]);
        }
        change_ended(page, page + 1);
        if (round % 512 == 0) {
            check(fdatasync(fd) == 0, "sync the raced file");
        }
        if (actor == 0 && enough(round, stolen)) {
            break;
        }
    }
    close(fd);
}

/**
 * Cut the file's tail, let another file take what was freed, grow the file
 * back and write the tail again.
 *
 * An ordinary run seldom meets one fault this race judges, so a pass says
 * little about it: a fault that the file lent a page before the cut and that
 * maps it after, which the look at the space's count of zaps refuses
 * (`region_same`, rach2/sys/mm/paging.c). It must stand still for longer than
 * the cut takes from the file's lock to its unmap, as when the host takes the
 * processor away. With a wait of 2 ms after `f->around` in `share_around`, a
 * kernel without that look failed within 75 rounds in each of six boots, and
 * one with it passed 12,005 rounds on each architecture.
 */
static void act_truncate(long long stolen)
{
    int fd = open(races[race].raced, O_RDWR);
    int taker = open(races[race].taker, O_RDWR | O_CREAT, 0644);
    uint32_t round, cut, p;

    check(fd >= 0 && taker >= 0, "open the files of the truncation");
    for (round = 1;; round++) {
        cut = PAGES - 1 - below(PAGES / 4);
        change_begins(cut, PAGES);
        check(ftruncate(fd, (off_t)cut * PAGE) == 0, "truncate");
        change_ended(cut, PAGES);
        take_freed(taker, PAGES - cut);
        change_begins(cut, PAGES);
        check(ftruncate(fd, (off_t)PAGES * PAGE) == 0, "grow back");
        change_ended(cut, PAGES);
        for (p = PAGES; p-- > cut;) {
            renew(fd, p);
        }
        if (enough(round, stolen)) {
            break;
        }
    }
    close(fd);
    close(taker);
}

/** Punch holes in the file, let another file take what was freed, and write
 * the holes again. */
static void act_punch(long long stolen)
{
    int fd = open(races[race].raced, O_RDWR);
    int taker = open(races[race].taker, O_RDWR | O_CREAT, 0644);
    uint32_t round, first, count, p;

    check(fd >= 0 && taker >= 0, "open the files of the punch");
    for (round = 1;; round++) {
        count = 1 + below(4 * WINDOW);
        first = below(PAGES - count + 1);
        change_begins(first, first + count);
        check(fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)first * PAGE,
                        (off_t)count * PAGE) == 0,
              "punch a hole");
        change_ended(first, first + count);
        take_freed(taker, count);
        for (p = first; p < first + count; p++) {
            renew(fd, p);
        }
        if (enough(round, stolen)) {
            break;
        }
    }
    close(fd);
    close(taker);
}

/** Write file after file, unlinking each once a reader has mapped it and
 * before the next is written, which waits for the readers of the oldest. */
static void act_unlink(long long stolen)
{
    char path[64];
    uint32_t round, p;
    int fd, i;

    for (round = 1;; round++) {
        for (i = 0; i < READERS; i++) {
            while (board->seen[i] && board->seen[i] + FILES_HELD <= round) {
                sched_yield();
            }
        }
        unlink_path(path, sizeof(path), round);
        fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0644);
        check(fd >= 0, "create a file of the unlink race");
        for (p = 0; p < PAGES; p++) {
            put_page(fd, unlink_id(round), p, 1);
        }
        close(fd);
        board->current = round;
        for (i = 0; board->seen[i] != round; i = (i + 1) % READERS) {
            sched_yield();
        }
        check(unlink(path) == 0, "unlink");
        if (enough(round, stolen)) {
            break;
        }
    }
}

/** Use the anonymous pages of the copy race until it has done enough. */
static void act_copy(long long stolen)
{
    uint32_t round;

    for (round = 1;; round++) {
        copy_round();
        if (enough(round, stolen)) {
            break;
        }
    }
}

/** Write `text` to the control file `path`. */
static void put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY);

    check(fd >= 0, path);
    check(write(fd, text, strlen(text)) == (ssize_t)strlen(text), path);
    close(fd);
}

/** Fork reader `slot`, or actor `slot` less READERS, into the group. It waits
 * for the rest and adds its faults to the board when it ends. */
static pid_t start(int slot, long long stolen)
{
    static const enum how hows[READERS] = {SHARED, SHARED,  SHARED_WRITABLE,
                                           SHARED, PRIVATE, PRIVATE};
    enum how how = hows[slot % READERS];
    struct sigaction act;
    struct rusage used;
    uint32_t p;
    pid_t pid = fork();

    check(pid >= 0, "fork");
    if (pid > 0) {
        return pid;
    }
    put(GROUP "/cgroup.procs", "0\n");
    seed = 0x9e3779b9u * (uint32_t)(slot + 1 + (int)race * 16) | 1u;
    memset(&act, 0, sizeof(act));
    act.sa_sigaction = on_bus;
    act.sa_flags = SA_SIGINFO | SA_NODEFER;
    check(sigaction(SIGBUS, &act, NULL) == 0, "sigaction");
    while (!board->go) {
        sched_yield();
    }
    if (slot < READERS) {
        /* A writable mapping would change what reclaim may take of the file
         * that the first race writes by write(2) alone, and who reads the
         * pages of the file that the fourth cuts. */
        if ((race == BY_WRITE || race == BY_CUT) && how == SHARED_WRITABLE) {
            how = SHARED;
        }
        if (race == BY_UNLINK) {
            read_unlinked(slot, how);
        } else if (COPIES) {
            while (!board->stop) {
                copy_round();
            }
            for (p = 0; p < PAGES; p++) {
                judge_copied(p);
            }
        } else {
            read_mapped(how);
        }
        check(getrusage(RUSAGE_SELF, &used) == 0, "getrusage");
        __sync_fetch_and_add(&board->faults, (uint32_t)(used.ru_minflt + used.ru_majflt));
    } else if (CUTS) {
        act_truncate(stolen);
    } else if (race == BY_PUNCH) {
        act_punch(stolen);
    } else if (race == BY_UNLINK) {
        act_unlink(stolen);
    } else if (COPIES) {
        act_copy(stolen);
    } else {
        act_write((uint32_t)(slot - READERS), stolen);
    }
    _exit(0);
}

/** Lock memory until reclaim has sent half the punch race's file to swap,
 * and return the memory: the frames of tmpfs are no group's, so only a
 * machine short of memory has them reclaimed. Process 1 locks it, which the
 * kernel ends for no shortage, and its children do not have it. As many
 * pages more must be out as there are pages of files left in memory, from the
 * races before: reclaim would take those in place of the raced file's, and with
 * them gone all of that would fit. */
static char *squeeze(size_t *size)
{
    static const char *const files[2] = {"\nnr_file_pages "};
    long long before = vmstat(races[race].out);
    size_t most = 1024u * 1024 * 1024, step = 256u * 1024;
    char *hog = mmap(NULL, most, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);

    check(hog != MAP_FAILED, "map the memory to lock");
    check(madvise(hog, most, MADV_DONTFORK) == 0, "keep the memory from the children");
    for (*size = 0; vmstat(races[race].out) - before < PAGES / 2 + vmstat(files); *size += step) {
        check(*size < most && mlock(hog + *size, step) == 0, "lock memory");
    }
    *size -= SLACK;
    check(munmap(hog + *size, most - *size) == 0, "unmap the memory not locked");
    return hog;
}

/** Make what the race uses: its anonymous pages, or its file, synced. The
 * unlink race makes its own. */
static void prepare(void)
{
    uint32_t p;
    int fd;

    if (COPIES) {
        copied = mmap(NULL, (size_t)PAGES * PAGE, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        check(copied != MAP_FAILED, "map the anonymous pages");
        for (p = 0; p < PAGES; p++) {
            copied_word[p] = word_of(races[race].id, p, 0);
            fill(copied + (size_t)p * WORDS, copied_word[p]);
        }
    } else if (race != BY_UNLINK) {
        fd = open(races[race].raced, O_RDWR | O_CREAT | O_TRUNC, 0644);
        check(fd >= 0, "create the raced file");
        for (p = 0; p < PAGES; p++) {
            renew(fd, p);
        }
        check(fsync(fd) == 0, "sync the raced file");
        close(fd);
    }
}

/** Remove what `prepare` made and the race's other file. */
static void clear(void)
{
    if (COPIES) {
        check(munmap(copied, (size_t)PAGES * PAGE) == 0, "unmap the pages");
    } else if (race != BY_UNLINK) {
        check(unlink(races[race].raced) == 0, "remove the raced file");
        check(unlink(races[race].taker) == 0 || errno == ENOENT, "remove the taker");
    }
}

/** Print the race's counts, with the pages reclaim took and those that came
 * back, and hold each it must have to be of something. */
static void judge_counts(long long stolen, long long refaulted)
{
    dprintf(1,
            "maprace: %s: %u rounds; judged %u bytes, %u zeros, %u past the end, %u nameless, "
            "%u moving, %u late; %u private stores, %u faults, %lld reclaimed, %lld refaulted\n",
            races[race].name, board->rounds, board->judged[DATA_BYTES], board->judged[ZEROS],
            board->judged[NOTHING], board->unlinked, board->moving, board->late, board->stamped,
            board->faults, stolen, refaulted);
    errno = 0;
    check(board->rounds >= races[race].rounds, "too few rounds");
    check(board->judged[DATA_BYTES] > 0, "no page of bytes was judged");
    check(board->faults > 0, "no fault");
    check(stolen > 0, "no page was reclaimed");
    check(refaulted > 0, "no reclaimed page was faulted again");
    check(COPIES || race == BY_UNLINK || board->stamped > 0, "no private store was read back");
    check(race != BY_UNLINK || board->unlinked > 0, "no page of an unlinked file was judged");
    check((!CUTS && race != BY_PUNCH) || board->judged[ZEROS] > 0, "no page of zeros was judged");
    check(!CUTS || board->judged[NOTHING] > 0, "no page past the end was judged");
}

/** Wait for the race's `count` processes, `pids`, each of which must end
 * well, the readers after the actor that ends the race. */
static void reap(const pid_t *pids, int count)
{
    int i, status, left;
    pid_t pid;

    for (left = count; left > 0; left--) {
        pid = wait(&status);
        check(pid > 0, "wait");
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            char text[64];

            errno = 0;
            snprintf(text, sizeof(text), "a process ended with status %x", (unsigned)status);
            fail(text);
        }
        for (i = 0; i < count && pids[i] != pid; i++) {
        }
        if (i == READERS) {
            board->stop = 1;
        }
        check(board->stop, "a process left the race early");
    }
}

/** Run one race to its end and hold its counts to be of something. */
static void run(void)
{
    char *hog = NULL;
    size_t locked = 0;
    pid_t pids[READERS + ACTORS] = {0};
    int count = READERS + (race == BY_WRITE || race == BY_STORE ? ACTORS : 1), i;
    long long stolen, refaulted;

    memset(board, 0, sizeof(*board));
    prepare();
    if (race == BY_PUNCH) {
        hog = squeeze(&locked);
    }
    stolen = vmstat(races[race].out);
    refaulted = vmstat(races[race].in);
    for (i = 0; i < count; i++) {
        pids[i] = start(i, stolen);
    }
    board->go = 1;
    reap(pids, count);
    stolen = vmstat(races[race].out) - stolen;
    refaulted = vmstat(races[race].in) - refaulted;
    check(!hog || munmap(hog, locked) == 0, "unlock the memory");
    clear();
    judge_counts(stolen, refaulted);
    dprintf(1, "maprace: %s passed\n", races[race].name);
}

/** The race that `race=NAME` on the command line asks for alone, else
 * RACES. */
static enum race asked(void)
{
    char line[1024], word[64];
    ssize_t n;
    int fd = open("/proc/cmdline", O_RDONLY), i;

    check(fd >= 0, "/proc/cmdline");
    n = read(fd, line, sizeof(line) - 1);
    check(n >= 0, "/proc/cmdline");
    line[n] = 0;
    close(fd);
    for (i = 0; i < RACES; i++) {
        snprintf(word, sizeof(word), "race=%s", races[i].name);
        if (strstr(line, word)) {
            break;
        }
    }
    return (enum race)i;
}

int main(void)
{
    int fd = open("/dev/console", O_RDWR);
    enum race only;

    if (fd >= 0) {
        dup2(fd, 1);
        dup2(fd, 2);
        if (fd > 2) {
            close(fd);
        }
    }
    board = mmap(NULL, sizeof(*board), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    check(board != MAP_FAILED, "shared counts");
    check(mount(FILES, DATA, "ext2", 0, NULL) == 0, "mount the data partition");
    check(mount("tmpfs", MEM, "tmpfs", 0, "size=32m") == 0, "mount the tmpfs");
    put(CG "/cgroup.subtree_control", "+memory\n");
    check(mkdir(GROUP, 0755) == 0, GROUP);
    put(GROUP "/memory.high", GROUP_HIGH);
    only = asked();
    for (race = BY_WRITE; race < RACES; race++) {
        if (race == BY_PUNCH) {
            check(swapon(SWAP, 0) == 0, "swap on");
        }
        put("/sys/module/zswap/parameters/enabled", race == BY_DISK ? "N\n" : "Y\n");
        if (only == RACES || only == race) {
            run();
        }
    }
    race = BY_WRITE;
    check(umount(DATA) == 0, "unmount the data partition");
    dprintf(1, "MAPRACE OK\n");
    reboot(RB_POWER_OFF);
    fail("power off");
    return 1;
}
