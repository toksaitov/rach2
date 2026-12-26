/**
 * zswapmusl: a manual check of zswap's pool of compressed pages in front of
 * swap (rach2/sys/mm/zswap.h): that pages of every kind pushed out of memory
 * come back with what was written, through the pool, through the disk and
 * through the pool's write-back once it is full, and that swapoff takes back
 * the pages the pool holds.
 *
 * Usage: zswapmusl DEVICE [WORKERS]
 *
 * DEVICE is a block device that mkswap(8) has prepared, of 512 MiB or more.
 * The check reads /sys/module/zswap/parameters, which must show the pool on
 * with lz4 and 20 percent; a compressor other than lz4 must be refused with
 * ENOENT, an accept threshold of -1 and an `enabled` that is no boolean
 * with EINVAL, while a threshold of 101 is taken, as Linux takes any
 * unsigned int. It sets max_pool_percent to POOL_PERCENT, so that the pool
 * fills, swapon adds DEVICE, and WORKERS processes, 2 when it is not given,
 * write LOAD_TIMES the free memory of the start between them, a page of each
 * of four kinds in turn:
 *
 *     same    one 32-bit word repeated, zero on every other one, which the
 *             pool keeps with no object
 *     text    a phrase of 58 bytes repeated, which LZ4 brings to under
 *             100 bytes
 *     mixed   half random bytes and half the phrase, which it brings to a
 *             little over half
 *     random  random bytes, which it cannot bring below 3264 bytes, so that
 *             the pool refuses them and they go to disk
 *
 * Each page's bytes follow from its worker, its number and its version.
 * Each worker reads every page back and checks it, then over ROUNDS rounds
 * writes a new version into every third page, from a different first page
 * each round, and reads and checks every page again: together the workers
 * hold more than the machine's memory, so that each pass pushes the others'
 * pages and its own out again. The pool keeps four pages, one of each kind,
 * in some 2500 bytes, so it reaches POOL_PERCENT of memory once pages of
 * about half of memory are out; a load of a fixed size would do that or not
 * by the size of the RAM root beside it. Meanwhile the parent reads the
 * pool's counts every 50 ms and keeps the most pages, same-filled pages and
 * bytes it held.
 *
 * Then: the pool must have taken pages (zswpout), given them back to faults
 * (zswpin), held same-filled pages, refused the random ones as poor, hit
 * its limit and written its oldest pages back (written_back_pages, zswpwb),
 * and with the workers gone hold nothing. Last, the parent writes OFF_MIB of
 * text pages, pushes them out with a ballast process of random pages, which
 * the pool refuses, until the pool holds OFF_PAGES pages or more, ends the
 * ballast, and swapoff must take the area away with every page back as
 * written, the pool empty, nothing in the swap cache and no stale or lost
 * record in the reverse map. The counts are printed for the record.
 *
 * It prints ZSWAPMUSL OK and exits 0 when every check held, or ZSWAPMUSL
 * FAIL with the reason of each that failed and exits 1. Run it as root on a
 * machine of 128 MiB with no other swap area on, from the debug shell or a
 * console, on one processor and on two, with a disk of 512 MiB that mkswap
 * prepared:
 *
 *     exec /musl/zswapmusl /dev/disk0
 */
#define _GNU_SOURCE /* mincore */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE         4096ul
#define LOAD_TIMES   2ul
#define ROUNDS       3
#define POOL_PERCENT "8"
#define OFF_MIB      24ul
#define OFF_PAGES    1024l
#define BALLAST_MIB  192ul
#define WORKERS_MOST 8

#define PARAMS "/sys/module/zswap/parameters/"
#define DEBUG  "/sys/kernel/debug/zswap/"

/* The kinds of page, by the page's number modulo 4. */
#define KIND_SAME   0
#define KIND_TEXT   1
#define KIND_MIXED  2
#define KIND_RANDOM 3

static const char phrase[] = "the quick swap page went to the pool and came back whole; ";

/* The failed checks. */
static int failures;

/** Record the failed check `what`. */
static void miss(const char *what)
{
    printf("ZSWAPMUSL FAIL (%s)\n", what);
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

/** The number the file `path` holds, or -1. */
static long number(const char *path)
{
    char text[64];
    ssize_t n;
    int fd = open(path, O_RDONLY);

    if (fd < 0) {
        return -1;
    }
    n = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (n <= 0) {
        return -1;
    }
    text[n] = '\0';
    return strtol(text, NULL, 10);
}

/** The pool's count `name` in /sys/kernel/debug/zswap. */
static long count(const char *name)
{
    char path[128];

    snprintf(path, sizeof(path), DEBUG "%s", name);
    return number(path);
}

/** The text of the file `path` into `out`, of `cap` bytes: 0, or -1. */
static int text_of(const char *path, char *out, size_t cap)
{
    ssize_t n;
    int fd = open(path, O_RDONLY);

    if (fd < 0) {
        return -1;
    }
    n = read(fd, out, cap - 1);
    close(fd);
    if (n < 0) {
        return -1;
    }
    out[n] = '\0';
    return 0;
}

/** Write `text` to the file `path`: 0, or the errno of the write. */
static int write_text(const char *path, const char *text)
{
    ssize_t n;
    int fd = open(path, O_WRONLY), e;

    if (fd < 0) {
        return errno;
    }
    n = write(fd, text, strlen(text));
    e = n < 0 ? errno : 0;
    close(fd);
    return e;
}

/** The next number of the generator `*s`, xorshift64*. */
static uint64_t next(uint64_t *s)
{
    *s ^= *s >> 12;
    *s ^= *s << 25;
    *s ^= *s >> 27;
    return *s * 2685821657736338717ull;
}

/** Write into `p` the bytes of page `page` of worker `worker` at version
 * `version`. */
static void make_page(unsigned char *p, unsigned worker, unsigned long page, unsigned version)
{
    uint64_t s = ((uint64_t)worker << 48 | (uint64_t)page << 8 | version) * 0x9E3779B97F4A7C15ull;
    unsigned long i, from = 0, plen = sizeof(phrase) - 1;
    uint32_t w;

    next(&s);
    switch (page % 4) {
    case KIND_SAME:
        w = page % 8 == 0 ? 0 : (uint32_t)next(&s) | 1u;
        for (i = 0; i < PAGE; i += 4) {
            memcpy(p + i, &w, 4);
        }
        return;
    case KIND_TEXT:
        from = 0;
        break;
    case KIND_MIXED:
        from = PAGE / 2;
        break;
    default:
        from = PAGE;
        break;
    }
    for (i = 0; i < from; i += 8) {
        uint64_t r = next(&s);

        memcpy(p + i, &r, 8);
    }
    for (i = from; i < PAGE; i++) {
        p[i] = (unsigned char)(phrase[(i + page + version) % plen] ^ (worker & 7u));
    }
}

/** Whether the page at `p` holds page `page` of `worker` at `version`. */
static int page_holds(const unsigned char *p, unsigned worker, unsigned long page, unsigned version)
{
    unsigned char want[PAGE];

    make_page(want, worker, page, version);
    return memcmp(p, want, PAGE) == 0;
}

/**
 * Worker `worker`: write its `pages` pages, check them, and over ROUNDS
 * rounds give every third page a new version and check every page again.
 * Exits 0, or 1 after printing the first page that was wrong.
 */
static void worker_main(unsigned worker, unsigned long pages)
{
    unsigned long page;
    unsigned char *base =
        mmap(NULL, pages * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    unsigned char *version;
    int round;

    if (base == MAP_FAILED) {
        printf("ZSWAPMUSL FAIL (worker %u: mmap: %s)\n", worker, strerror(errno));
        exit(1);
    }
    version = calloc(pages, 1);
    if (!version) {
        printf("ZSWAPMUSL FAIL (worker %u: no memory for its versions)\n", worker);
        exit(1);
    }
    for (page = 0; page < pages; page++) {
        make_page(base + page * PAGE, worker, page, 0);
    }
    for (round = 0; round <= ROUNDS; round++) {
        for (page = 0; page < pages; page++) {
            if (!page_holds(base + page * PAGE, worker, page, version[page])) {
                printf("ZSWAPMUSL FAIL (worker %u, round %d: page %lu, a %s page of version %u, "
                       "reads back wrong)\n",
                       worker, round, page,
                       page % 4 == KIND_SAME    ? "same"
                       : page % 4 == KIND_TEXT  ? "text"
                       : page % 4 == KIND_MIXED ? "mixed"
                                                : "random",
                       (unsigned)version[page]);
                fflush(stdout);
                exit(1);
            }
        }
        if (round == ROUNDS) {
            break;
        }
        for (page = (unsigned long)round; page < pages; page += 3) {
            version[page]++;
            make_page(base + page * PAGE, worker, page, version[page]);
        }
        printf("zswapmusl: worker %u: round %d checked\n", worker, round);
        fflush(stdout);
    }
    exit(0);
}

/** Print the pool's counts and swap's after `what`. */
static void progress(const char *what)
{
    printf("zswapmusl: %s: stored_pages %ld, same_filled_pages %ld, pool_total_size %ld, "
           "pool_limit_hit %ld, written_back_pages %ld, reject_compress_poor %ld, "
           "reject_alloc_fail %ld, reject_kmemcache_fail %ld, reject_reclaim_fail %ld; "
           "zswpout %ld, zswpin %ld, zswpwb %ld, pswpout %ld, pswpin %ld; "
           "Zswap %ld kB, Zswapped %ld kB, SwapFree %ld kB, MemFree %ld kB\n",
           what, count("stored_pages"), count("same_filled_pages"), count("pool_total_size"),
           count("pool_limit_hit"), count("written_back_pages"), count("reject_compress_poor"),
           count("reject_alloc_fail"), count("reject_kmemcache_fail"), count("reject_reclaim_fail"),
           field("/proc/vmstat", "zswpout"), field("/proc/vmstat", "zswpin"),
           field("/proc/vmstat", "zswpwb"), field("/proc/vmstat", "pswpout"),
           field("/proc/vmstat", "pswpin"), field("/proc/meminfo", "Zswap"),
           field("/proc/meminfo", "Zswapped"), field("/proc/meminfo", "SwapFree"),
           field("/proc/meminfo", "MemFree"));
    fflush(stdout);
}

/** Check the parameters' files and their refusals, then set the pool's
 * limit to POOL_PERCENT. */
static void check_params(void)
{
    char text[64];

    if (text_of(PARAMS "enabled", text, sizeof(text)) != 0 || strcmp(text, "Y\n") != 0) {
        miss("enabled does not read Y");
    }
    if (text_of(PARAMS "compressor", text, sizeof(text)) != 0 || strcmp(text, "lz4\n") != 0) {
        miss("compressor does not read lz4");
    }
    if (text_of(PARAMS "max_pool_percent", text, sizeof(text)) != 0 || strcmp(text, "20\n") != 0) {
        miss("max_pool_percent does not read 20");
    }
    if (text_of(PARAMS "accept_threshold_percent", text, sizeof(text)) != 0 ||
        strcmp(text, "90\n") != 0) {
        miss("accept_threshold_percent does not read 90");
    }
    if (write_text(PARAMS "compressor", "zstd\n") != ENOENT) {
        miss("compressor zstd is not refused with ENOENT");
    }
    if (write_text(PARAMS "compressor", "lz4\n") != 0) {
        miss("compressor lz4 is refused");
    }
    if (write_text(PARAMS "accept_threshold_percent", "-1") != EINVAL) {
        miss("an accept threshold of -1 is not refused with EINVAL");
    }
    if (write_text(PARAMS "accept_threshold_percent", "101\n") != 0 ||
        write_text(PARAMS "accept_threshold_percent", "90\n") != 0) {
        miss("an accept threshold of 101 or 90 is refused");
    }
    if (write_text(PARAMS "enabled", "x") != EINVAL) {
        miss("enabled x is not refused with EINVAL");
    }
    if (write_text(PARAMS "max_pool_percent", POOL_PERCENT "\n") != 0 ||
        text_of(PARAMS "max_pool_percent", text, sizeof(text)) != 0 ||
        strcmp(text, POOL_PERCENT "\n") != 0) {
        miss("max_pool_percent does not take " POOL_PERCENT);
    }
    if (field("/proc/meminfo", "Zswap") < 0 || field("/proc/meminfo", "Zswapped") < 0) {
        miss("/proc/meminfo has no Zswap or Zswapped");
    }
    if (field("/proc/vmstat", "zswpin") < 0 || field("/proc/vmstat", "zswpout") < 0 ||
        field("/proc/vmstat", "zswpwb") < 0) {
        miss("/proc/vmstat has no zswpin, zswpout or zswpwb");
    }
}

/** The pages each of `workers` workers writes: its share of LOAD_TIMES the
 * memory free now, or none, a failed check, when that cannot be read. */
static unsigned long pages_each(unsigned workers)
{
    long free_kb = field("/proc/meminfo", "MemFree");

    if (free_kb <= 0) {
        miss("/proc/meminfo has no MemFree");
        return 0;
    }
    return (unsigned long)free_kb / (PAGE / 1024ul) * LOAD_TIMES / workers;
}

/** Run `workers` workers, reading the pool's counts until they end, and
 * check what they did. */
static void run_workers(unsigned workers)
{
    pid_t pid[WORKERS_MOST];
    long most_stored = 0, most_same = 0, most_size = 0, wb0 = count("written_back_pages");
    long hit0 = count("pool_limit_hit"), poor0 = count("reject_compress_poor");
    long out0 = field("/proc/vmstat", "zswpout"), in0 = field("/proc/vmstat", "zswpin");
    long pout0 = field("/proc/vmstat", "pswpout");
    unsigned long pages = pages_each(workers);
    unsigned i, left = workers;
    int settle;

    printf("zswapmusl: %u workers of %lu pages each\n", workers, pages);
    for (i = 0; i < workers; i++) {
        pid[i] = fork();
        if (pid[i] == 0) {
            worker_main(i, pages);
        }
        if (pid[i] < 0) {
            miss("fork of a worker failed");
            left--;
        }
    }
    while (left > 0) {
        struct timespec ts = {0, 50000000l};
        int status;
        pid_t done = waitpid(-1, &status, WNOHANG);
        long v;

        if (done > 0) {
            left--;
            if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
                char why[96];

                snprintf(why, sizeof(why), "worker %d ended with status 0x%x", (int)done, status);
                miss(why);
            }
            continue;
        }
        v = count("stored_pages");
        most_stored = v > most_stored ? v : most_stored;
        v = count("same_filled_pages");
        most_same = v > most_same ? v : most_same;
        v = count("pool_total_size");
        most_size = v > most_size ? v : most_size;
        /* interval: the pool's counts are read every 50 ms */
        nanosleep(&ts, NULL);
    }
    progress("workers done");
    printf("zswapmusl: the pool held at most %ld pages, %ld of them same-filled, and %ld kB, "
           "with a limit of " POOL_PERCENT "%% of %ld kB\n",
           most_stored, most_same, most_size / 1024, field("/proc/meminfo", "MemTotal"));
    if (field("/proc/vmstat", "zswpout") <= out0) {
        miss("the pool took no page (zswpout)");
    }
    if (field("/proc/vmstat", "zswpin") <= in0) {
        miss("the pool gave no page back to a fault (zswpin)");
    }
    if (most_same <= 0) {
        miss("the pool held no same-filled page");
    }
    if (count("reject_compress_poor") <= poor0) {
        miss("the pool refused no random page as poor");
    }
    if (field("/proc/vmstat", "pswpout") <= pout0) {
        miss("no page went to disk (pswpout)");
    }
    if (count("pool_limit_hit") <= hit0) {
        miss("the pool never hit its limit");
    }
    if (count("written_back_pages") <= wb0 || field("/proc/vmstat", "zswpwb") <= 0) {
        miss("the pool wrote no page back");
    }
    for (settle = 0; settle < 20 && (count("stored_pages") != 0 || count("pool_total_size") != 0);
         settle++) {
        struct timespec ts = {0, 100000000l};

        /* interval: the emptied pool is looked at again every 100 ms */
        nanosleep(&ts, NULL);
    }
    if (count("stored_pages") != 0 || count("pool_total_size") != 0 ||
        field("/proc/meminfo", "Zswapped") != 0) {
        miss("the pool holds pages after their processes ended");
    }
}

/** The ballast: anonymous random pages, a MiB at a time, until BALLAST_MIB,
 * which the pool refuses, so that it holds the swapoff check's pages alone;
 * it then sleeps until it is ended. */
static void ballast_main(void)
{
    unsigned long mib;

    for (mib = 0; mib < BALLAST_MIB; mib++) {
        unsigned char *p =
            mmap(NULL, 1024ul * 1024ul, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        unsigned long i;

        if (p == MAP_FAILED) {
            break;
        }
        for (i = 0; i < 1024ul * 1024ul / PAGE; i++) {
            make_page(p + i * PAGE, 7, (mib * 256ul + i) * 4ul + KIND_RANDOM, 9);
        }
    }
    for (;;) {
        pause();
    }
}

/** Push OFF_MIB of text pages into the pool with a ballast process, end the
 * ballast, and check that swapoff of `dev` brings them all back. */
static void check_swapoff(const char *dev)
{
    unsigned long pages = OFF_MIB * 1024ul * 1024ul / PAGE, page;
    unsigned char *base =
        mmap(NULL, pages * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    unsigned char *in = malloc(pages);
    long stored = 0;
    pid_t ballast;
    int tries, status;

    if (base == MAP_FAILED || !in) {
        miss("no memory for the swapoff check");
        return;
    }
    for (page = 0; page < pages; page++) {
        /* Text pages only: 4n + 1 is KIND_TEXT. */
        make_page(base + page * PAGE, 6, page * 4ul + 1ul, 0);
    }
    ballast = fork();
    if (ballast == 0) {
        ballast_main();
    }
    if (ballast < 0) {
        miss("fork of the ballast failed");
        return;
    }
    for (tries = 0; tries < 600 && stored < OFF_PAGES; tries++) {
        struct timespec ts = {0, 100000000l};

        /* interval: the pool's pages are counted again every 100 ms */
        nanosleep(&ts, NULL);
        stored = count("stored_pages");
    }
    if (mincore(base, pages * PAGE, in) == 0) {
        unsigned long out = 0;

        for (page = 0; page < pages; page++) {
            out += !(in[page] & 1);
        }
        printf("zswapmusl: %lu of the %lu pages out of memory before swapoff\n", out, pages);
    }
    kill(ballast, SIGKILL);
    waitpid(ballast, &status, 0);
    progress("before swapoff");
    if (stored < OFF_PAGES) {
        miss("the pool did not take the swapoff check's pages");
    }
    if (swapoff(dev) != 0) {
        char why[96];

        snprintf(why, sizeof(why), "swapoff: %s", strerror(errno));
        miss(why);
        return;
    }
    progress("after swapoff");
    for (page = 0; page < pages; page++) {
        if (!page_holds(base + page * PAGE, 6, page * 4ul + 1ul, 0)) {
            char why[96];

            snprintf(why, sizeof(why), "page %lu reads back wrong after swapoff", page);
            miss(why);
            break;
        }
    }
    if (count("stored_pages") != 0 || count("pool_total_size") != 0 ||
        field("/proc/meminfo", "Zswapped") != 0 || field("/proc/meminfo", "Zswap") != 0) {
        miss("the pool holds pages after swapoff");
    }
    if (field("/proc/meminfo", "SwapCached") != 0 || field("/proc/meminfo", "SwapTotal") != 0) {
        miss("SwapCached or SwapTotal is not 0 after swapoff");
    }
    munmap(base, pages * PAGE);
    free(in);
}

int main(int argc, char **argv)
{
    const char *dev;
    unsigned workers = 2;
    struct stat st;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 2 || argc > 3) {
        fprintf(stderr, "usage: zswapmusl DEVICE [WORKERS]\n");
        return 2;
    }
    dev = argv[1];
    if (argc == 3) {
        workers = (unsigned)strtoul(argv[2], NULL, 10);
        if (workers < 1 || workers > WORKERS_MOST) {
            fprintf(stderr, "zswapmusl: WORKERS is 1 to %d\n", WORKERS_MOST);
            return 2;
        }
    }
    (void)mount("proc", "/proc", "proc", 0, NULL);
    (void)mount("sysfs", "/sys", "sysfs", 0, NULL);
    if (stat(DEBUG, &st) != 0) {
        (void)mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
    }
    if (field("/proc/meminfo", "SwapTotal") != 0) {
        miss("another swap area is on");
    }
    check_params();
    if (swapon(dev, 0) != 0) {
        char why[96];

        snprintf(why, sizeof(why), "swapon %s: %s", dev, strerror(errno));
        miss(why);
        goto out;
    }
    progress("start");
    run_workers(workers);
    check_swapoff(dev);
    if (field("/proc/meminfo", "RmapStale") != 0 || field("/proc/meminfo", "RmapLost") != 0) {
        miss("the reverse map has stale or lost records");
    }
out:
    (void)write_text(PARAMS "max_pool_percent", "20\n");
    if (failures == 0) {
        printf("ZSWAPMUSL OK\n");
        return 0;
    }
    return 1;
}
