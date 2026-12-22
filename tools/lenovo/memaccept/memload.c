/* memload: the loads and checks of the memory list's acceptance (accept.sh):
 * a stall, a load that makes progress, a runaway, a cycler, a filler of
 * files and a checker of pages of every kind that swap takes. */

#define _GNU_SOURCE /* MAP_ANONYMOUS, memfd_create's syscall number */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE        4096u
#define WORDS       (PAGE / 8u)
#define MIB         1048576ul
#define MOST_WORKER 16 /* the workers a load may start */

/* The kinds of memory the page checker writes. */
enum kind { ANON, SHARED, MEMFD, TMPFS, SYSV, KINDS };
static const char *const kind_name[KINDS] = {"anon", "shared", "memfd", "tmpfs", "sysv"};

static volatile sig_atomic_t stop; /* set by SIGTERM, SIGINT and SIGHUP */

/** Say what failed, with errno's text, and exit 1. */
static void die(const char *what)
{
    fprintf(stderr, "memload: %s: %s\n", what, strerror(errno));
    exit(1);
}

/** Print a line to standard output at once, for the script that reads it. */
static void say(const char *format, ...)
{
    va_list ap;

    va_start(ap, format);
    fputs("memload: ", stdout);
    vprintf(format, ap);
    fputc('\n', stdout);
    fflush(stdout);
    va_end(ap);
}

/** Note a signal that asks the program to end. */
static void on_stop(int sig)
{
    (void)sig;
    stop = 1;
}

/** End on SIGTERM, SIGINT and SIGHUP by setting `stop`. */
static void catch_stop(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_stop;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
}

/** Write `adj` to this process's oom_score_adj, which its children inherit. */
static void set_adj(const char *adj)
{
    int fd = open("/proc/self/oom_score_adj", O_WRONLY);

    if (fd < 0 || write(fd, adj, strlen(adj)) < 0) {
        die("oom_score_adj");
    }
    close(fd);
}

/** One step of xorshift64*, a generator whose sequence follows from its
 * seed alone, so that a page can be written and checked apart. */
static uint64_t next(uint64_t *x)
{
    *x ^= *x >> 12;
    *x ^= *x << 25;
    *x ^= *x >> 27;
    return *x * 0x2545f4914f6cdd1dull;
}

/** A seed for page `index` of kind `kind` in version `seed`, never 0. */
static uint64_t page_seed(unsigned long seed, unsigned kind, unsigned long index)
{
    uint64_t x = (seed + 1u) * 0x9e3779b97f4a7c15ull ^ ((uint64_t)kind << 56) ^ index;

    next(&x);
    return x ? x : 1u;
}

/**
 * Fill `page`, or compare it when `check` is set, with the bytes page
 * `index` of kind `kind` holds in version `seed`. One page in four is one
 * word repeated, which zswap keeps with no object; one in four a line of
 * text with the page's number, which LZ4 brings to a few hundred bytes; and
 * the rest random, which zswap refuses as poor and swap writes to disk.
 * Returns 1 when `check` found a word wrong, and 0 otherwise.
 */
static int pattern(uint64_t *page, unsigned long seed, unsigned kind, unsigned long index,
                   int check)
{
    uint64_t x = page_seed(seed, kind, index), want = 0;
    char text[64];
    unsigned i, n = 0;

    if (index % 4u == 1u) {
        n = (unsigned)snprintf(text, sizeof(text), "memaccept page %lu of %s, version %lu. ", index,
                               kind_name[kind % KINDS], seed);
    }
    for (i = 0; i < WORDS; i++) {
        switch (index % 4u) {
        case 0:
            want = x;
            break;
        case 1:
            want = 0;
            memcpy(&want, text + (i * 8u) % n, (i * 8u) % n + 8u <= n ? 8u : n - (i * 8u) % n);
            break;
        default:
            want = next(&x);
            break;
        }
        if (!check) {
            page[i] = want;
        } else if (page[i] != want) {
            return 1;
        }
    }
    return 0;
}

/** A field of /proc/meminfo or /proc/self/status, in KiB, or 0. */
static unsigned long kib(const char *path, const char *name)
{
    char line[256];
    size_t len = strlen(name);
    unsigned long v = 0;
    FILE *fp = fopen(path, "r");

    if (!fp) {
        return 0;
    }
    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, name, len) == 0 && line[len] == ':') {
            v = strtoul(line + len + 1, NULL, 10);
            break;
        }
    }
    fclose(fp);
    return v;
}

/** Map `mib` MiB of private anonymous memory, or exit. */
static unsigned char *anon(unsigned long mib)
{
    void *p = mmap(NULL, mib * MIB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (p == MAP_FAILED) {
        die("mmap");
    }
    return p;
}

/** Fill `pages` pages at `p` with version `seed` of kind ANON. */
static void fill_pages(unsigned char *p, unsigned long pages, unsigned long seed)
{
    unsigned long i;

    for (i = 0; i < pages && !stop; i++) {
        pattern((uint64_t *)(p + i * PAGE), seed, ANON, i, 0);
    }
}

/* fill FILE MIB SEED, check FILE MIB SEED: write or check a file's pages. */
static int cmd_file(int check, int argc, char **argv)
{
    unsigned long mib, pages, i, bad = 0;
    uint64_t page[WORDS];
    int fd;

    if (argc != 5) {
        return 2;
    }
    mib = strtoul(argv[3], NULL, 10);
    pages = mib * (MIB / PAGE);
    fd = open(argv[2], check ? O_RDONLY : O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        die(argv[2]);
    }
    for (i = 0; i < pages; i++) {
        if (check) {
            if (read(fd, page, PAGE) != (ssize_t)PAGE) {
                die("read");
            }
            bad += (unsigned long)pattern(page, strtoul(argv[4], NULL, 10), TMPFS, i, 1);
        } else {
            pattern(page, strtoul(argv[4], NULL, 10), TMPFS, i, 0);
            if (write(fd, page, PAGE) != (ssize_t)PAGE) {
                die("write");
            }
        }
    }
    close(fd);
    if (check) {
        say("check: %s: %lu pages, %lu bad", argv[2], pages, bad);
    } else {
        say("fill: %s: %lu pages", argv[2], pages);
    }
    return bad ? 1 : 0;
}

/* The most memory one process of a load maps, in MiB: a 32-bit process has
 * room for about 3 GiB beside its program, so `cycle`, `hold` and `runaway`
 * spread a larger load over processes of this size, its parts; 0 where one
 * process maps any load (`part_size`). */
static unsigned long part_mib;
#define MOST_PART 64 /* the parts a load may be spread over */

/* What the parts of a load and their controller share. */
struct parts {
    volatile unsigned long sweeps[MOST_PART]; /* a cycler's sweeps */
    volatile unsigned char ready[MOST_PART];  /* the part has its memory */
};

static struct parts *part_board; /* mapped at the first part's start */
static pid_t part_pid[MOST_PART];
static unsigned part_count; /* the parts started */

/** The parts a load of `mib` MiB is spread over: 1 when one process maps
 * it. */
static unsigned parts_of(unsigned long mib)
{
    return part_mib && mib > part_mib ? (unsigned)((mib + part_mib - 1u) / part_mib) : 1u;
}

/** Set `part_mib`: 1024 on a 32-bit machine and 0 on a 64-bit one, unless
 * MEMLOAD_PART_MIB gives it, so that a 64-bit host can try the parts. */
static void part_size(void)
{
    const char *s = getenv("MEMLOAD_PART_MIB");

    part_mib = s && *s ? strtoul(s, NULL, 10) : sizeof(void *) < 8u ? 1024ul : 0ul;
}

/** Fork part `i`, which runs `body(i, mib)` and exits 0; exits on a
 * failure. The part inherits the controller's oom_score_adj and handlers. */
static void part_start(unsigned i, unsigned long mib, void (*body)(unsigned, unsigned long))
{
    pid_t p;

    if (!part_board) {
        part_board = mmap(NULL, sizeof(*part_board), PROT_READ | PROT_WRITE,
                          MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        if (part_board == MAP_FAILED) {
            die("mmap");
        }
    }
    p = fork();
    if (p < 0) {
        die("fork");
    }
    if (p == 0) {
        body(i, mib);
        _exit(0);
    }
    part_pid[i] = p;
    part_count = i + 1u;
}

/** Kill every part and reap it. */
static void parts_end(void)
{
    unsigned i;

    for (i = 0; i < part_count; i++) {
        kill(part_pid[i], SIGKILL);
    }
    while (wait(NULL) > 0 || errno == EINTR) {
    }
}

/** When a part has ended, end the others and then the controller, with the
 * status a shell gives a command that ended so, 128 and the signal for a
 * signal: the kernel's kill of a part is the load's, and its parent reads it
 * as one process's death. Returns while every part runs. */
static void parts_check(void)
{
    int status;
    pid_t p = waitpid(-1, &status, WNOHANG);

    if (p <= 0) {
        return;
    }
    say("part: pid %ld ended, %s %d", (long)p, WIFSIGNALED(status) ? "signal" : "status",
        WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status));
    parts_end();
    exit(WIFSIGNALED(status) ? 128 + WTERMSIG(status)
         : WIFEXITED(status) ? WEXITSTATUS(status)
                             : 1);
}

/** The parts that have their memory. */
static unsigned parts_ready(void)
{
    unsigned i, n = 0;

    for (i = 0; i < part_count; i++) {
        n += part_board->ready[i] != 0;
    }
    return n;
}

/** Wait until the `n` parts have their memory or a stop comes. */
static void parts_wait(unsigned n)
{
    while (parts_ready() < n && !stop) {
        usleep(100000);
        parts_check();
    }
}

/** Part `i` of a cycler: fill `mib` MiB and sweep it until a stop, keeping
 * its sweeps on the board. */
static void cycle_part(unsigned i, unsigned long mib)
{
    unsigned long pages = mib * (MIB / PAGE), j, sweeps = 0;
    unsigned char *p = anon(mib);

    fill_pages(p, pages, i);
    part_board->ready[i] = 1;
    while (!stop) {
        for (j = 0; j < pages && !stop; j++) {
            ((volatile uint64_t *)(p + j * PAGE))[sweeps % WORDS] += 1u;
        }
        sweeps += !stop;
        part_board->sweeps[i] = sweeps;
    }
}

/** The sweeps of a cycler in parts: its slowest part's. */
static unsigned long parts_sweeps(void)
{
    unsigned long least = (unsigned long)-1;
    unsigned i;

    for (i = 0; i < part_count; i++) {
        if (part_board->sweeps[i] < least) {
            least = part_board->sweeps[i];
        }
    }
    return part_count ? least : 0ul;
}

/** `cycle` of `mib` MiB in `n` parts, which sweep at once, each its own
 * memory in order: an LRU sees one cycle through them all. */
static int cycle_parts(unsigned long mib, unsigned n)
{
    unsigned i;
    time_t last;

    for (i = 0; i < n; i++) {
        part_start(i, i + 1u < n ? part_mib : mib - (n - 1u) * part_mib, cycle_part);
    }
    parts_wait(n);
    say("cycle: ready: %lu MiB in %u parts", mib, n);
    last = time(NULL);
    while (!stop) {
        usleep(100000);
        parts_check();
        if (time(NULL) - last >= 5) {
            say("cycle: sweeps %lu", parts_sweeps());
            last = time(NULL);
        }
    }
    parts_end();
    say("cycle: result: %lu sweeps of %lu MiB", parts_sweeps(), mib);
    return 0;
}

/* cycle MIB ADJ: hold MIB and write a word of each page in turn, sweep after
 * sweep, until a signal; the order that defeats an LRU. */
static int cmd_cycle(int argc, char **argv)
{
    unsigned long mib, pages, i, sweeps = 0;
    unsigned char *p;
    time_t last;

    if (argc != 4) {
        return 2;
    }
    set_adj(argv[3]);
    catch_stop();
    mib = strtoul(argv[2], NULL, 10);
    if (parts_of(mib) > 1u) {
        return cycle_parts(mib, parts_of(mib));
    }
    pages = mib * (MIB / PAGE);
    p = anon(mib);
    fill_pages(p, pages, 0);
    say("cycle: ready: %lu MiB", mib);
    last = time(NULL);
    while (!stop) {
        for (i = 0; i < pages && !stop; i++) {
            ((volatile uint64_t *)(p + i * PAGE))[sweeps % WORDS] += 1u;
        }
        sweeps += !stop;
        if (time(NULL) - last >= 5) {
            say("cycle: sweeps %lu", sweeps);
            last = time(NULL);
        }
    }
    say("cycle: result: %lu sweeps of %lu MiB", sweeps, mib);
    return 0;
}

/** Part `i` of a holder: fill `mib` MiB and hold it until a stop. */
static void hold_part(unsigned i, unsigned long mib)
{
    unsigned char *p = anon(mib);

    fill_pages(p, mib * (MIB / PAGE), 7);
    part_board->ready[i] = 1;
    while (!stop) {
        sleep(1);
    }
}

/** `hold` of `mib` MiB in `n` parts. */
static int hold_parts(unsigned long mib, unsigned n)
{
    unsigned i;

    for (i = 0; i < n; i++) {
        part_start(i, i + 1u < n ? part_mib : mib - (n - 1u) * part_mib, hold_part);
    }
    parts_wait(n);
    if (!stop) {
        say("hold: ready: %lu MiB in %u parts", mib, n);
    }
    while (!stop) {
        usleep(100000);
        parts_check();
    }
    parts_end();
    return 0;
}

/* hold MIB ADJ: hold MIB of random pages until a signal, to push others'
 * pages out. */
static int cmd_hold(int argc, char **argv)
{
    unsigned long mib;
    unsigned char *p;

    if (argc != 4) {
        return 2;
    }
    set_adj(argv[3]);
    catch_stop();
    mib = strtoul(argv[2], NULL, 10);
    if (parts_of(mib) > 1u) {
        return hold_parts(mib, parts_of(mib));
    }
    p = anon(mib);
    fill_pages(p, mib * (MIB / PAGE), 7);
    say("hold: ready: %lu MiB", mib);
    while (!stop) {
        pause();
    }
    return 0;
}

/** Take 16 MiB more of random pages at a time, from `held` MiB to `limit`
 * MiB, or with `limit` 0 for ever, saying every 256 MiB how much the runaway
 * holds; a refused map is tried again a second later. Returns at `limit` or
 * a stop. */
static void runaway_take(unsigned long held, unsigned long limit)
{
    while ((!limit || held < limit) && !stop) {
        unsigned char *p =
            mmap(NULL, 16u * MIB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

        if (p == MAP_FAILED) {
            /* A refused map is not the end the case waits for. */
            say("runaway: mmap refused at %lu MiB: %s", held, strerror(errno));
            sleep(1);
            continue;
        }
        fill_pages(p, 16u * (MIB / PAGE), held);
        held += 16u;
        if (held % 256u == 0) {
            say("runaway: %lu MiB", held);
        }
    }
}

/** Part `i` of a runaway in parts: take the runaway's MiB from `i` parts to
 * `i` + 1, then hold them until a stop. */
static void runaway_part(unsigned i, unsigned long mib)
{
    runaway_take(i * mib, (i + 1u) * mib);
    part_board->ready[i] = 1;
    while (!stop) {
        sleep(1);
    }
}

/* runaway ADJ: take 16 MiB more of random pages, again and again, until the
 * kernel ends it, saying every 256 MiB how much it holds. Where one process
 * cannot map all memory and swap, the runaway is a controller whose parts
 * grow one after another, each to `part_mib`, and each named in a line
 * `runaway: part N: pid P`; the kernel's kill of one ends them all, and the
 * controller with the part's status (`parts_check`). */
static int cmd_runaway(int argc, char **argv)
{
    unsigned i = 0;

    if (argc != 3) {
        return 2;
    }
    set_adj(argv[2]);
    if (!part_mib) {
        runaway_take(0, 0);
        return 1;
    }
    catch_stop();
    while (!stop) {
        if (i < MOST_PART && (i == 0 || part_board->ready[i - 1u])) {
            part_start(i, part_mib, runaway_part);
            say("runaway: part %u: pid %ld", i, (long)part_pid[i]);
            i++;
        }
        usleep(100000);
        parts_check();
    }
    parts_end();
    return 128 + SIGTERM;
}

/* What the workers of a load and their controller share. */
struct board {
    volatile unsigned long touches[MOST_WORKER];
    volatile unsigned char filled[MOST_WORKER];
    volatile unsigned go;
};

/** Write the file `path` of `pages` pages and map it shared and read-only,
 * as a program maps its libraries and archives: pages reclaim drops and a
 * touch reads again. Exits on a failure. */
static const unsigned char *map_file(const char *path, unsigned long pages)
{
    uint64_t page[WORDS];
    unsigned long i;
    void *p;
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);

    if (fd < 0) {
        die(path);
    }
    for (i = 0; i < pages && !stop; i++) {
        pattern(page, 7u, TMPFS, i, 0);
        if (write(fd, page, PAGE) != (ssize_t)PAGE) {
            die("write");
        }
    }
    if (fsync(fd) != 0) {
        die("fsync");
    }
    p = mmap(NULL, pages * PAGE, PROT_READ, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) {
        die("mmap");
    }
    close(fd);
    return p;
}

/** A worker of a load: write and map the file `path` of `file` MiB, take
 * `mib` MiB of anonymous memory and fill it, say it is ready, wait for the
 * go, then touch random pages until killed: by turns a word of one among
 * the last `hot` percent of the file's pages, read, and of the anonymous
 * pages, read and written, counting each touch. The hot pages are the last
 * written, so reclaim during the fill takes the cold ones first, as it
 * would those of a program that has gone on to other work. */
static void worker(struct board *b, unsigned n, const char *path, unsigned long file,
                   unsigned long mib, unsigned long hot)
{
    unsigned long fpages = file * (MIB / PAGE), apages = mib * (MIB / PAGE);
    unsigned long fhot = fpages * hot / 100u, ahot = apages * hot / 100u;
    unsigned long fcold = fpages - fhot, acold = apages - ahot;
    const unsigned char *f = fpages ? map_file(path, fpages) : NULL;
    unsigned char *p = apages ? anon(mib) : NULL;
    uint64_t x = 0x1234567u + n, sum = 0;

    fill_pages(p, apages, n + 100u);
    b->filled[n] = 1;
    while (!b->go) {
        usleep(10000);
    }
    for (;;) {
        if (fhot && (!ahot || b->touches[n] % 2u)) {
            const volatile uint64_t *r =
                (const volatile uint64_t *)(f + (fcold + next(&x) % fhot) * PAGE);

            sum += r[next(&x) % WORDS];
        } else if (ahot) {
            volatile uint64_t *w = (volatile uint64_t *)(p + (acold + next(&x) % ahot) * PAGE);

            w[next(&x) % WORDS] += w[0] | sum | 1u;
        }
        b->touches[n]++;
    }
}

/** A streaming worker of a load: take `mib` MiB of anonymous memory, say
 * it is ready, and from the go write each of its pages once, evenly over
 * `seconds`, counting each page as a touch, then wait to be killed. It
 * reads nothing back, as a program that goes through its data once does,
 * the progress row of tests/musl/stallkillmusl.c. */
static void streamer(struct board *b, unsigned n, unsigned long mib, int seconds)
{
    unsigned long long pages = (unsigned long long)mib * (MIB / PAGE), done = 0, due, ms;
    unsigned char *p = anon(mib);
    struct timespec t0, now;

    b->filled[n] = 1;
    while (!b->go) {
        usleep(10000);
    }
    clock_gettime(CLOCK_MONOTONIC, &t0);
    while (done < pages) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        ms = (unsigned long long)(now.tv_sec - t0.tv_sec) * 1000u +
             (unsigned long long)(now.tv_nsec / 1000000) -
             (unsigned long long)(t0.tv_nsec / 1000000);
        due = pages * ms / ((unsigned long long)seconds * 1000u);
        for (; done < due && done < pages; done++) {
            pattern((uint64_t *)(p + done * PAGE), n + 200u, ANON, (unsigned long)done, 0);
            b->touches[n]++;
        }
        usleep(100000);
    }
    for (;;) {
        pause();
    }
}

/** Write `text` to the kernel's log, so that the case reads its own events
 * against the kernel's on one clock. */
static void kmsg(const char *text)
{
    int fd = open("/dev/kmsg", O_WRONLY);

    if (fd >= 0) {
        if (write(fd, text, strlen(text)) < 0) {
            perror("memload: /dev/kmsg");
        }
        close(fd);
    }
}

/** The number of the first `workers` workers that have filled their memory. */
static unsigned filled(const struct board *b, unsigned workers)
{
    unsigned i, n = 0;

    for (i = 0; i < workers; i++) {
        n += b->filled[i] != 0;
    }
    return n;
}

/* The workers of a load, whether each has died, and how many have. */
static pid_t load_pid[MOST_WORKER];
static unsigned load_gone[MOST_WORKER], load_workers, load_dead;

/** Reap the workers that have died, with a line for each; `tick` is the
 * second of the touches, 0 while they fill. */
static void reap(int tick)
{
    int status;
    unsigned i;
    pid_t p;

    while ((p = waitpid(-1, &status, WNOHANG)) > 0) {
        for (i = 0; i < load_workers; i++) {
            if (load_pid[i] == p && !load_gone[i]) {
                load_gone[i] = 1;
                load_dead++;
                say("load: died: worker %u pid %ld %s %d %s %d s", i, (long)p,
                    WIFSIGNALED(status) ? "signal" : "status",
                    WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status),
                    tick ? "at" : "while filling, at", tick);
            }
        }
    }
}

/* Each worker's touches at the last second and at the last fifth second,
 * the fewest touches a living worker made in any 5 s, and the workers'
 * files. */
static unsigned long load_prev[MOST_WORKER], load_mark[MOST_WORKER];
static unsigned long load_least = (unsigned long)-1;
static char load_path[MOST_WORKER][512];

/* The seconds of a load's touches, which a streaming worker spreads its
 * writes over. */
static int load_seconds;

/** Start the workers, each of `mib` MiB, `file` of it its file, touching
 * the last `hot` percent, or each a streamer when `hot` is 0, at
 * oom_score_adj `adj`. */
static void load_start(struct board *b, unsigned long mib, unsigned long file, unsigned long hot,
                       const char *adj)
{
    unsigned i;

    for (i = 0; i < load_workers; i++) {
        load_pid[i] = fork();
        if (load_pid[i] < 0) {
            die("fork");
        }
        if (load_pid[i] == 0) {
            set_adj(adj);
            if (!hot) {
                streamer(b, i, mib, load_seconds);
            }
            worker(b, i, load_path[i], file, mib - file, hot);
        }
        say("load: worker %u pid %ld", i, (long)load_pid[i]);
    }
}

/** Print second `tick`'s line: each worker's touches in that second, 0 for
 * one that has died, with MemAvailable and SwapFree; every fifth second,
 * keep the fewest touches a living worker made in the last 5 s. */
static void load_tick(const struct board *b, int tick)
{
    char line[512];
    unsigned i;
    int n = snprintf(line, sizeof(line), "load: at %d s:", tick);

    for (i = 0; i < load_workers && n < (int)sizeof(line) - 24; i++) {
        unsigned long t = b->touches[i];

        n += snprintf(line + n, sizeof(line) - (size_t)n, " %lu",
                      load_gone[i] ? 0ul : t - load_prev[i]);
        load_prev[i] = t;
        if (tick % 5 == 0) {
            if (!load_gone[i] && t - load_mark[i] < load_least) {
                load_least = t - load_mark[i];
            }
            load_mark[i] = t;
        }
    }
    say("%s; MemAvailable %lu kB, SwapFree %lu kB", line, kib("/proc/meminfo", "MemAvailable"),
        kib("/proc/meminfo", "SwapFree"));
}

/* The counts used to observe a stall independently of its killer. */
struct stall_counts {
    unsigned long long full, read, sent, back, reclaimed, written, free;
    double avg;
};

/** Read memory's full pressure and the kernel's reclaim and swap counts.
 * Return zero if either file could not be read. */
static int stall_counts(struct stall_counts *c)
{
    char line[256], name[64];
    unsigned long long n, out = 0, zout = 0, wb = 0;
    FILE *fp = fopen("/proc/pressure/memory", "r");
    int found = 0, got_swap = 0;

    memset(c, 0, sizeof(*c));
    c->free = (unsigned long long)-1;
    if (!fp) {
        return 0;
    }
    while (fgets(line, sizeof(line), fp)) {
        if (sscanf(line, "full avg10=%lf %*s %*s total=%llu", &c->avg, &c->full) == 2) {
            found = 1;
        }
    }
    fclose(fp);
    fp = fopen("/proc/vmstat", "r");
    if (!fp) {
        return 0;
    }
    while (fgets(line, sizeof(line), fp)) {
        if (sscanf(line, "%63s %llu", name, &n) != 2) {
            continue;
        }
        if (!strcmp(name, "workingset_activate_anon") ||
            !strcmp(name, "workingset_activate_file")) {
            c->read += n;
        } else if (!strcmp(name, "pswpin") || !strcmp(name, "zswpin")) {
            c->back += n;
        } else if (!strcmp(name, "pswpout")) {
            out = n;
            got_swap = 1;
        } else if (!strcmp(name, "zswpout")) {
            zout = n;
        } else if (!strcmp(name, "zswpwb")) {
            wb = n;
        } else if (!strcmp(name, "nr_free_pages")) {
            c->free = n;
        } else if (!strcmp(name, "pgsteal_kswapd") || !strcmp(name, "pgsteal_direct")) {
            c->reclaimed += n;
        }
    }
    found = found && got_swap && !ferror(fp);
    fclose(fp);
    c->written = out + zout;
    c->sent = c->written >= wb ? c->written - wb : 0;
    return found;
}

/** The minimum free count without the reserve, a lower bound on the
 * kernel's min watermark. Zero if the setting cannot be read. */
static unsigned long stall_min(void)
{
    unsigned long kb = 0;
    FILE *fp = fopen("/proc/sys/vm/min_free_kbytes", "r");

    if (fp) {
        if (fscanf(fp, "%lu", &kb) != 1) {
            kb = 0;
        }
        fclose(fp);
    }
    return kb / (PAGE / 1024u);
}

/** End an unbounded stall load on evidence of a sustained stall or a
 * completed touch budget. The weighted PSI full total is a conservative
 * measure of the rule's unweighted pressure. Count only intervals with
 * pressure at least 50%, reclaimed and reactivated pages, and no streaming
 * progress by the swap ratio in stall_progress, or intervals below the
 * minimum free count where no page goes out to swap. Require twice the rule's
 * 20 s in counted full pressure, to allow it to act. A touch budget of four
 * times the working set lets even the slower disk bring in the files and
 * revisit the pages repeatedly; it is no evidence of a stall by itself. */
static int stall_done(const struct board *b, unsigned long long budget)
{
    static struct stall_counts prev;
    static unsigned long long full, read, peak, peak_read, bare, peak_bare;
    static double peak_avg;
    static int valid;
    struct stall_counts now;
    unsigned long long touches = 0, sent, back;
    unsigned long pages = kib("/proc/meminfo", "MemTotal") / (PAGE / 1024u);
    unsigned long min = stall_min();
    unsigned i;

    for (i = 0; i < load_workers; i++) {
        touches += b->touches[i];
    }
    if (stall_counts(&now)) {
        sent = now.sent > prev.sent ? now.sent - prev.sent : 0;
        back = now.back - prev.back;
        if (valid && now.avg >= 50.0 && now.read > prev.read && now.reclaimed > prev.reclaimed &&
            !(sent >= pages / 2560u && sent >= 16u * back)) {
            full += now.full - prev.full;
            read += now.read - prev.read;
        } else {
            full = 0;
            read = 0;
        }
        if (valid && now.avg >= 50.0 && now.free < min && prev.free < min &&
            now.written == prev.written) {
            bare += now.full - prev.full;
        } else {
            bare = 0;
        }
        prev = now;
        valid = 1;
        if (full > peak) {
            peak = full;
            peak_read = read;
        }
        if (bare > peak_bare) {
            peak_bare = bare;
        }
        if (now.avg > peak_avg) {
            peak_avg = now.avg;
        }
        say("load: stall counts: touches %llu/%llu, full %.2f%%, sustained %llu us, "
            "reactivated %llu pages, starved %llu us",
            touches, budget, now.avg, full, read, bare);
        if (full >= 40000000u && read >= pages / 128u) {
            say("load: stall stop: sustained pressure, %llu us full, %llu pages reactivated", full,
                read);
            return 1;
        }
        if (bare >= 40000000u) {
            say("load: stall stop: sustained pressure, %llu us full below min with no swap out",
                bare);
            return 1;
        }
    } else {
        valid = 0;
        full = 0;
        read = 0;
        bare = 0;
    }
    if (touches >= budget) {
        say("load: stall stop: touch budget, %llu/%llu touches, peak full %.2f%%, "
            "longest qualifying pressure %llu/40000000 us with %llu/%lu pages reactivated, "
            "starved %llu/40000000 us",
            touches, budget, peak_avg, peak, peak_read, pages / 128u, peak_bare);
        return 1;
    }
    return 0;
}

/** Kill the workers still alive, reap every one and remove their files. */
static void load_end(void)
{
    unsigned i;

    for (i = 0; i < load_workers; i++) {
        if (!load_gone[i]) {
            kill(load_pid[i], SIGKILL);
        }
    }
    while (wait(NULL) > 0) {
    }
    for (i = 0; i < load_workers; i++) {
        unlink(load_path[i]);
    }
}

/** Observe touches until the load's stopping condition is reached. */
static void load_run(struct board *b, unsigned long mib, unsigned long hot, int seconds, int first)
{
    int until, tick;
    unsigned i;

    until = load_dead ? 0 : hot && seconds ? seconds : -1;
    for (tick = 1; (until < 0 || tick <= until) && !stop; tick++) {
        sleep(1);
        reap(tick);
        if (first && load_dead && (until < 0 || tick + 2 < until)) {
            until = tick + 2;
        }
        load_tick(b, tick);
        if (!hot) {
            unsigned done = 0;

            for (i = 0; i < load_workers; i++) {
                done += b->touches[i] >= mib * (MIB / PAGE);
            }
            if (done == load_workers || load_dead) {
                say("load: stream: %u of %u workers finished writing", done, load_workers);
                break;
            }
        }
        if (!seconds && !load_dead && stall_done(b, 4ull * mib * load_workers * (MIB / PAGE))) {
            reap(tick);
            if (!load_dead) {
                break;
            }
            until = tick + 2;
        }
    }
}

/* load DIR TOTAL FILE HOT WORKERS ADJ SECONDS FIRST: WORKERS workers at ADJ
 * take TOTAL MiB in all, FILE percent of it as a file of each one's own in
 * DIR, DIR/load-N, and the rest anonymous, and touch random pages of the
 * last HOT percent of each, or with HOT 0 and FILE 0 write each page once
 * over SECONDS (`streamer`); the touches start once all are filled, and run
 * SECONDS for random touches or until all streaming workers finish writing,
 * or, with FIRST 1, until 2 s after the first death. SECONDS 0
 * with FIRST 1 and HOT 100 uses the stall counts and touch budget instead.
 * A line each second gives each worker's touches in that second, with
 * MemAvailable and SwapFree; a death gives a line of its own; the result
 * gives the fewest touches a living worker made in any 5 s. The files are
 * removed at the end. */
static int cmd_load(int argc, char **argv)
{
    unsigned long total, hot, mib, file;
    int seconds, first;
    struct board *b;
    unsigned i;

    if (argc != 10) {
        return 2;
    }
    total = strtoul(argv[3], NULL, 10);
    file = strtoul(argv[4], NULL, 10);
    hot = strtoul(argv[5], NULL, 10);
    load_workers = (unsigned)strtoul(argv[6], NULL, 10);
    seconds = atoi(argv[8]);
    first = atoi(argv[9]);
    load_seconds = seconds;
    if (load_workers < 1 || load_workers > MOST_WORKER || hot > 100 || file > 100 ||
        (!hot && file) || seconds < 0 || (!seconds && (hot != 100 || !first)) ||
        total < load_workers) {
        return 2;
    }
    mib = total / load_workers;
    file = mib * file / 100u;
    for (i = 0; i < load_workers; i++) {
        snprintf(load_path[i], sizeof(load_path[i]), "%s/load-%u", argv[2], i);
    }
    b = mmap(NULL, sizeof(*b), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (b == MAP_FAILED) {
        die("mmap");
    }
    memset((void *)b, 0, sizeof(*b));
    if (hot) {
        say("load: %u workers of %lu MiB, %lu MiB of it a mapped file, at oom_score_adj %s, "
            "touching the last %lu%%",
            load_workers, mib, file, argv[7], hot);
    } else {
        say("load: %u workers of %lu MiB at oom_score_adj %s, writing each page once over %d s",
            load_workers, mib, argv[7], seconds);
    }
    load_start(b, mib, file, hot, argv[7]);
    catch_stop();
    while (filled(b, load_workers) + load_dead < load_workers && !stop) {
        usleep(100000);
        reap(0);
    }
    say("load: filled: MemAvailable %lu kB, SwapFree %lu kB", kib("/proc/meminfo", "MemAvailable"),
        kib("/proc/meminfo", "SwapFree"));
    kmsg("memaccept: load: touching");
    b->go = 1;
    load_run(b, mib, hot, seconds, first);
    load_end();
    say("load: result: deaths %u, least touches of a living worker in 5 s %lu", load_dead,
        load_least == (unsigned long)-1 ? 0ul : load_least);
    return stop ? 1 : 0;
}

/* The page checker's memory: each kind's pages and their place. */
static unsigned char *area[KINDS];
static unsigned long area_pages;

/** Map `mib` MiB of each kind; tmpfs's file is made under `dir`, which must
 * be a tmpfs mount, and SysV's segment is marked for removal at once. */
static void map_kinds(const char *dir, unsigned long mib)
{
    char path[512];
    int fd, id;

    area_pages = mib * (MIB / PAGE);
    area[ANON] = anon(mib);
    area[SHARED] = mmap(NULL, mib * MIB, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    fd = (int)syscall(SYS_memfd_create, "memaccept", 0);
    if (fd < 0 || ftruncate(fd, (off_t)(mib * MIB)) != 0) {
        die("memfd");
    }
    area[MEMFD] = mmap(NULL, mib * MIB, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    snprintf(path, sizeof(path), "%s/pages", dir);
    fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || ftruncate(fd, (off_t)(mib * MIB)) != 0) {
        die(path);
    }
    area[TMPFS] = mmap(NULL, mib * MIB, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    id = shmget(IPC_PRIVATE, mib * MIB, IPC_CREAT | 0600);
    if (id < 0) {
        die("shmget");
    }
    area[SYSV] = shmat(id, NULL, 0);
    shmctl(id, IPC_RMID, NULL);
    if (area[SHARED] == MAP_FAILED || area[MEMFD] == MAP_FAILED || area[TMPFS] == MAP_FAILED ||
        area[SYSV] == (void *)-1) {
        die("map");
    }
}

/** Write version `seed` into every page of every kind, or check it; prints
 * one line, which the script reads as the answer. */
static void each_page(unsigned long seed, int check)
{
    unsigned long i, bad = 0, first = 0;
    unsigned k, first_kind = 0;

    for (k = 0; k < KINDS; k++) {
        for (i = 0; i < area_pages; i++) {
            if (pattern((uint64_t *)(area[k] + i * PAGE), seed, k, i, check) && bad++ == 0) {
                first_kind = k;
                first = i;
            }
        }
    }
    if (!check) {
        say("pages: wrote version %lu: %lu pages", seed, KINDS * area_pages);
    } else if (bad) {
        say("pages: checked version %lu: %lu pages, %lu bad, the first %s page %lu", seed,
            KINDS * area_pages, bad, kind_name[first_kind], first);
    } else {
        say("pages: checked version %lu: %lu pages, 0 bad", seed, KINDS * area_pages);
    }
}

/* pages DIR MIB ADJ: hold MIB MiB of each kind, written with version 1, and
 * answer the commands on standard input, a line each: `check`, `write`,
 * which writes the next version, `swap`, which gives VmSwap, and `quit`. */
static int cmd_pages(int argc, char **argv)
{
    unsigned long seed = 1;
    char line[64];

    if (argc != 5) {
        return 2;
    }
    set_adj(argv[4]);
    map_kinds(argv[2], strtoul(argv[3], NULL, 10));
    each_page(seed, 0);
    while (fgets(line, sizeof(line), stdin)) {
        if (strncmp(line, "check", 5) == 0) {
            each_page(seed, 1);
        } else if (strncmp(line, "write", 5) == 0) {
            each_page(++seed, 0);
        } else if (strncmp(line, "swap", 4) == 0) {
            say("pages: VmSwap %lu kB, VmRSS %lu kB", kib("/proc/self/status", "VmSwap"),
                kib("/proc/self/status", "VmRSS"));
        } else if (strncmp(line, "quit", 4) == 0) {
            say("pages: quit");
            return 0;
        } else {
            say("pages: unknown command");
        }
    }
    return 0;
}

/** Append the `n` bytes at `text` to `out`, again after 100 ms while the
 * kernel has no memory for them. */
static void log_append(int out, const char *text, size_t n)
{
    static const struct timespec again = {0, 100000000};

    while (write(out, text, n) < 0) {
        if (errno != ENOMEM) {
            die("write");
        }
        nanosleep(&again, NULL);
    }
}

/* kmsg FILE: copy the kernel's log, from its oldest record, to FILE until a
 * signal; a read that lost records says so in FILE and goes on, where cat
 * would end, and one the kernel had no memory for is made again. The copier
 * locks its pages, if it may, since a read whose buffer the kernel cannot
 * bring back under the cases' loads fails with EFAULT and drops its record;
 * such a read is counted as lost too. */
static int cmd_kmsg(int argc, char **argv)
{
    char record[8192];
    int in, out;

    if (argc != 3) {
        return 2;
    }
    catch_stop();
    (void)mlockall(MCL_CURRENT | MCL_FUTURE);
    in = open("/dev/kmsg", O_RDONLY);
    out = open(argv[2], O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (in < 0 || out < 0) {
        die("kmsg");
    }
    while (!stop) {
        ssize_t n = read(in, record, sizeof(record));

        if (n > 0) {
            log_append(out, record, (size_t)n);
        } else if (n < 0 && (errno == EPIPE || errno == EFAULT)) {
            static const char lost[] = "0,0,0,-;memload: kmsg: records lost\n";

            log_append(out, lost, sizeof(lost) - 1u);
        } else if (n < 0 && errno == ENOMEM) {
            static const struct timespec again = {0, 100000000};

            nanosleep(&again, NULL);
        } else if (n < 0 && errno != EINTR) {
            die("read /dev/kmsg");
        }
    }
    return 0;
}

/** Print the usage and return 2. */
static int usage(void)
{
    fputs("usage: memload fill|check FILE MIB SEED\n"
          "       memload cycle|hold MIB ADJ\n"
          "       memload runaway ADJ\n"
          "       memload load DIR TOTAL FILE HOT WORKERS ADJ SECONDS FIRST\n"
          "       memload pages DIR MIB ADJ\n"
          "       memload kmsg FILE\n",
          stderr);
    return 2;
}

int main(int argc, char **argv)
{
    int rc = 2;

    setvbuf(stdout, NULL, _IOLBF, 0);
    part_size();
    if (argc < 2) {
        return usage();
    }
    if (strcmp(argv[1], "fill") == 0 || strcmp(argv[1], "check") == 0) {
        rc = cmd_file(strcmp(argv[1], "check") == 0, argc, argv);
    } else if (strcmp(argv[1], "cycle") == 0) {
        rc = cmd_cycle(argc, argv);
    } else if (strcmp(argv[1], "hold") == 0) {
        rc = cmd_hold(argc, argv);
    } else if (strcmp(argv[1], "runaway") == 0) {
        rc = cmd_runaway(argc, argv);
    } else if (strcmp(argv[1], "load") == 0) {
        rc = cmd_load(argc, argv);
    } else if (strcmp(argv[1], "pages") == 0) {
        rc = cmd_pages(argc, argv);
    } else if (strcmp(argv[1], "kmsg") == 0) {
        rc = cmd_kmsg(argc, argv);
    }
    return rc == 2 ? usage() : rc;
}
