/**
 * psimusl: a manual check of memory's pressure stall information
 * (rach2/sys/mm/psi.h) against Linux's definition: loads whose stall each
 * thread times for itself must move the "some" and "full" totals of
 * /proc/pressure/memory, and of their group's memory.pressure, by what
 * those counts give.
 *
 * Usage: psimusl EXT2DEVICE
 *
 * Linux's definition (Documentation/accounting/psi.rst, kernel/sched/psi.c):
 * on each processor, "some" holds while a thread there with work is stalled
 * on memory, asleep in the stall or not, and "full" while one is and no
 * thread runs there that is not stalled; the machine's total adds each
 * processor's time in the state weighted by its share of the time with
 * work. With the load's threads spread over the processors, as the kernel
 * takes them (psi.h), a phase in which `s` of the threads stall and `r` run
 * on `c` processors counts toward "some" on min(s, n) of the n = min(s + r,
 * c) processors with work, and toward "full" on min(s, n - min(r, n))
 * (`expect`).
 *
 * The stalls of the first four rows are memory.high's: a child of the
 * check, in the group GROUP, writes REGION_MIB of memory, and memory.high
 * is set a fifth under what the group then uses, so that a round of the
 * stalling thread, which gives back the last CHARGE_PAGES pages with
 * madvise(MADV_DONTNEED) and writes them again, charges one batch past the
 * limit and pays its penalty when the fault returns: the group's reclaim,
 * which finds nothing to free with no swap, and the throttle's sleep, two
 * seconds at this overage, both stalls in Linux's
 * mem_cgroup_handle_over_high. The thread times each round's writes, which
 * are its stall but for the faults' own work, microseconds a page.
 *
 * * none: a thread on each processor spins for SPIN_SECONDS and touches no
 *   new memory. Both totals must stay at 0.
 * * half: thread A pays a penalty, then spins as long as it took, for
 *   ROUNDS rounds, while thread B spins throughout: one thread of two
 *   stalled half of the time. On one processor "some" must grow by A's
 *   stall and "full" not at all; on more, each by half of it, since A's
 *   processor is full while A stalls and B's never.
 * * all: A alone, as in half: every thread with work stalled at once, so
 *   that "full" must grow as "some" does, by A's stall.
 * * limit: A alone pays LIMIT_ROUNDS penalties back to back, longer than
 *   the 20 seconds of the rule of a sustained stall, while the machine has
 *   memory to spare. Both totals must grow by A's stall, nearly the whole
 *   row, and no process may be ended (oom_kill in /proc/vmstat), since the
 *   group's own limit stalls it and the machine is short of nothing.
 * * asleep: EXT2DEVICE is mounted on MOUNT_DIR and a file a quarter larger
 *   than MemTotal written there, each page holding its number. A child at
 *   oom_score_adj 1000 reads random pages of it, mapped shared, from
 *   THRASH_THREADS threads for PRESSURE_SECONDS and times each read, in
 *   which reclaim and the reads back stall it, and in which it waits for
 *   the big lock, a page or the disk; a second child, its memory locked,
 *   spins on every processor. Each processor always has a thread that does
 *   not stall, so "full" must stay at 0 on the machine and in the group,
 *   however the stalled threads wait, while the machine's "some" grows;
 *   the group's "some" may grow by no more than the readers' time in their
 *   reads over the processors; every page must read its number, and
 *   neither child may be ended.
 *
 * Linux has no test of PSI's figures. Its cgroup selftests judge a time the
 * kernel decides against the time expected with values_close, |a - b| <=
 * (a + b) * err / 100, with err 10 for the CPU time cpu.max allows
 * (test_cpucg_max); the check judges every total so, and lets a total
 * expected to be 0, which values_close cannot judge, reach FLOOR_PERCENT of
 * its row. It sets no time limit of its own.
 *
 * It prints each row's totals, the load's counts and the files' last
 * averages, then PSIMUSL OK and exits 0 when every check held, or PSIMUSL
 * FAIL with the reason of each that failed and exits 1. Run it as root on
 * a machine of 128 MiB with no swap area on, on one processor and on two,
 * with a disk of 512 MiB that holds an ext2 volume of 4 KiB blocks:
 *
 *     exec /musl/psimusl /dev/disk0
 */
#define _GNU_SOURCE /* MADV_DONTNEED, mlockall */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE             4096ul
#define MIB              (1024ul * 1024ul)
#define REGION_MIB       16ul /* the stalling thread's memory */
#define CHARGE_PAGES     64ul /* a charge batch, Linux's MEMCG_CHARGE_BATCH */
#define ROUNDS           5    /* penalties in half and all */
#define LIMIT_ROUNDS     15   /* penalties in limit, two seconds each */
#define RULE_SECONDS     20   /* the rule of a sustained stall's hold */
#define SPIN_SECONDS     10   /* none's length */
#define PRESSURE_SECONDS 30   /* asleep's length */
#define THRASH_THREADS   2    /* asleep's readers */
#define THREADS_MOST     64
#define CLOSE_ERR        10 /* values_close's err, test_cpucg_max's */
#define FLOOR_PERCENT    1  /* of its row, for a total expected to be 0 */

#define MACHINE     "/proc/pressure/memory"
#define CGROUP_ROOT "/sys/fs/cgroup"
#define GROUP       CGROUP_ROOT "/psimusl"
#define PRESSURE    GROUP "/memory.pressure"
#define MOUNT_DIR   "/tmp/psimusl.mnt"
#define LARGE       MOUNT_DIR "/large"

/* The rows, in the order they run. */
enum row { ROW_NONE, ROW_HALF, ROW_ALL, ROW_LIMIT, ROW_ASLEEP };

static const char *const row_names[] = {"none", "half", "all", "limit", "asleep"};

/* What a row's child counted of its own load, which it writes to the
 * check at its end. */
struct counts {
    long long stall_us;  /* the stalling threads' time in their stalls */
    long long rounds;    /* penalties paid, or pages read */
    long long spins;     /* the spinners' turns */
    long long window_us; /* the child's time from go to its end */
    long long bad;       /* pages that read wrong */
    long long current;   /* the group's memory.current before the go */
    long long high;      /* the memory.high set then */
    int error;           /* errno of a call that failed, or 0 */
};

/* A child of a row: its process and the two ends of its pipes. */
struct child {
    pid_t pid;
    int to;   /* the check writes 'g' to start and 's' to stop */
    int from; /* the child writes 'r' when ready, then its counts */
};

/* The failed checks, and the processors there are. */
static int failures;
static long ncpu;

/* Whether the check mounted CGROUP_ROOT and MOUNT_DIR itself. */
static int mounted_cgroup, mounted_disk;

/* Set when the spinners and readers of a child are to end. */
static volatile int stop;

/* The mapped file and its pages, for the readers of asleep. */
static const unsigned char *large_map;
static unsigned long large_pages;

/** Record and print a failed check. */
static void fail(const char *fmt, ...)
{
    va_list ap;

    printf("psimusl: fail: ");
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
    failures++;
}

/** The monotonic clock in microseconds. */
static long long now_us(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000ll + ts.tv_nsec / 1000;
}

/** The smaller of `a` and `b`. */
static long lesser(long a, long b)
{
    return a < b ? a : b;
}

/** Write `text` to the file `path`; 0, or -1 with errno set. */
static int put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY), rc = 0, saved;
    size_t n = strlen(text);

    if (fd < 0) {
        return -1;
    }
    if (write(fd, text, n) != (ssize_t)n) {
        rc = -1;
    }
    saved = errno;
    close(fd);
    errno = saved;
    return rc;
}

/** The number at the start of the file `path`, or -1. */
static long long number(const char *path)
{
    char text[64];
    int fd = open(path, O_RDONLY);
    ssize_t n;

    if (fd < 0) {
        return -1;
    }
    n = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (n <= 0) {
        return -1;
    }
    text[n] = '\0';
    return strtoll(text, NULL, 10);
}

/** The value of `name` in the file `path` of lines "NAME VALUE" or
 * "NAME: VALUE kB", or -1 when it is not there. */
static long long field(const char *path, const char *name)
{
    char line[256];
    size_t n = strlen(name);
    long long v = -1;
    FILE *fp = fopen(path, "r");

    if (!fp) {
        return -1;
    }
    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, name, n) == 0 && (line[n] == ' ' || line[n] == ':')) {
            v = strtoll(line + n + 1, NULL, 10);
            break;
        }
    }
    fclose(fp);
    return v;
}

/** The totals of the "some" and "full" lines of the pressure file `path`
 * in `some` and `full`; 0, or -1 when a line is missing. */
static int totals(const char *path, long long *some, long long *full)
{
    char line[256];
    const char *t;
    int found = 0;
    FILE *fp = fopen(path, "r");

    if (!fp) {
        return -1;
    }
    while (fgets(line, sizeof(line), fp)) {
        t = strstr(line, "total=");
        if (!t) {
            continue;
        }
        if (strncmp(line, "some ", 5) == 0) {
            *some = strtoll(t + 6, NULL, 10);
            found |= 1;
        } else if (strncmp(line, "full ", 5) == 0) {
            *full = strtoll(t + 6, NULL, 10);
            found |= 2;
        }
    }
    fclose(fp);
    return found == 3 ? 0 : -1;
}

/** Print the pressure file `path` for the record, each line after `label`. */
static void show(const char *label, const char *path)
{
    char line[256];
    FILE *fp = fopen(path, "r");

    if (!fp) {
        return;
    }
    while (fgets(line, sizeof(line), fp)) {
        printf("psimusl: %s: %s", label, line);
    }
    fclose(fp);
}

/**
 * The microseconds of "some" and "full" that `stall_us` of a phase gives
 * by Linux's definition, in which `stalled` of the load's threads stall on
 * memory and `working` run, spread over the processors: each state holds
 * on its share of the n processors that have work.
 */
static void expect(long stalled, long working, long long stall_us, long long *some, long long *full)
{
    long n = lesser(stalled + working, ncpu);

    *some = stall_us * lesser(stalled, n) / n;
    *full = stall_us * lesser(stalled, n - lesser(working, n)) / n;
}

/** Whether `got` passes for `want` in a row of `window_us`: by values_close
 * at CLOSE_ERR, or, for `want` 0, within FLOOR_PERCENT of the row. */
static int close_to(long long got, long long want, long long window_us)
{
    long long diff = got > want ? got - want : want - got;

    if (want == 0) {
        return got <= window_us * FLOOR_PERCENT / 100;
    }
    return diff <= (got + want) * CLOSE_ERR / 100;
}

/** Judge `got` microseconds of `what` in `row` against `want`. */
static void judge(const char *row, const char *what, long long got, long long want,
                  long long window_us)
{
    int ok = close_to(got, want, window_us);

    printf("psimusl: %s: %s +%lld us, expected %lld us: %s\n", row, what, got, want,
           ok ? "ok" : "differs");
    if (!ok) {
        fail("%s: %s grew by %lld us where the load's counts give %lld us", row, what, got, want);
    }
}

/** Judge `got` microseconds of `what` in `row` against the most it may be,
 * `most`, with values_close's allowance above it. */
static void judge_most(const char *row, const char *what, long long got, long long most,
                       long long window_us)
{
    int ok = got <= most || close_to(got, most, window_us);

    printf("psimusl: %s: %s +%lld us, at most %lld us: %s\n", row, what, got, most,
           ok ? "ok" : "differs");
    if (!ok) {
        fail("%s: %s grew by %lld us, more than the %lld us the load's counts allow", row, what,
             got, most);
    }
}

/** Write the byte `c` to `fd`; 0, or -1. */
static int say(int fd, char c)
{
    return write(fd, &c, 1) == 1 ? 0 : -1;
}

/** Read a byte from `fd`: the byte, or -1 at the end or on an error. */
static int hear(int fd)
{
    unsigned char c;
    ssize_t n;

    do {
        n = read(fd, &c, 1);
    } while (n < 0 && errno == EINTR);
    return n == 1 ? c : -1;
}

/** Read `len` bytes into `buf` from `fd`; 0, or -1 short of them. */
static int hear_all(int fd, void *buf, size_t len)
{
    size_t done = 0;
    ssize_t n;

    while (done < len) {
        n = read(fd, (char *)buf + done, len - done);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

/** Move the calling process into GROUP; 0, or -1 with errno set. */
static int join_group(void)
{
    char text[32];

    snprintf(text, sizeof(text), "%ld", (long)getpid());
    return put(GROUP "/cgroup.procs", text);
}

/** Write `v` to /proc/self/oom_score_adj; 0, or -1. */
static int set_adj(int v)
{
    char text[16];

    snprintf(text, sizeof(text), "%d", v);
    return put("/proc/self/oom_score_adj", text);
}

/** Spin until `stop`, then leave the turns taken in `*arg`. */
static void *spin(void *arg)
{
    unsigned long long n = 0;

    while (!stop) {
        n++;
    }
    *(unsigned long long *)arg = n;
    return NULL;
}

/** Spin for `us` microseconds, a thread with work all the while. */
static void spin_for(long long us)
{
    long long until = now_us() + us;

    while (now_us() < until) {
    }
}

/**
 * Give back the last CHARGE_PAGES pages of `region`, of `bytes`, and write
 * them again, which charges a batch past memory.high and pays its penalty
 * when the fault returns. The microseconds the writes took, its stall, or
 * -1 when madvise failed.
 */
static long long penalty(unsigned char *region, size_t bytes)
{
    unsigned char *at = region + bytes - CHARGE_PAGES * PAGE;
    long long start;
    size_t i;

    if (madvise(at, CHARGE_PAGES * PAGE, MADV_DONTNEED) != 0) {
        return -1;
    }
    start = now_us();
    for (i = 0; i < CHARGE_PAGES; i++) {
        at[i * PAGE] = (unsigned char)(i + 1u);
    }
    return now_us() - start;
}

/**
 * The child of half, all and limit: join GROUP, write REGION_MIB, set the
 * group's memory.high a fifth under what it uses, and once told to go pay
 * the row's penalties, with thread B spinning beside them in half, from
 * before the limit is set. Writes its counts to `out`.
 */
static void throttle_child(enum row row, int in, int out)
{
    struct counts c;
    size_t bytes = REGION_MIB * MIB, i;
    unsigned char *region;
    unsigned long long b_spins = 0;
    long long s, start;
    pthread_t b;
    char text[32];
    int rounds = row == ROW_LIMIT ? LIMIT_ROUNDS : ROUNDS, r;

    memset(&c, 0, sizeof(c));
    region = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (join_group() != 0 || region == MAP_FAILED) {
        c.error = errno;
    } else if (row == ROW_HALF && pthread_create(&b, NULL, spin, &b_spins) != 0) {
        c.error = EAGAIN; /* B's stack is charged before memory.high is set */
    }
    if (c.error == 0) {
        for (i = 0; i < bytes; i += PAGE) {
            region[i] = 1;
        }
        c.current = number(GROUP "/memory.current");
        c.high = c.current / 5 * 4 / (long long)PAGE * (long long)PAGE;
        snprintf(text, sizeof(text), "%lld", c.high);
        if (c.current <= 0 || put(GROUP "/memory.high", text) != 0) {
            c.error = c.current <= 0 ? ENOENT : errno;
        }
    }
    (void)say(out, 'r');
    if (c.error != 0 || hear(in) != 'g') {
        (void)write(out, &c, sizeof(c));
        _exit(1);
    }
    start = now_us();
    for (r = 0; r < rounds; r++) {
        s = penalty(region, bytes);
        if (s < 0) {
            c.error = errno;
            break;
        }
        c.stall_us += s;
        c.rounds++;
        if (row != ROW_LIMIT) {
            spin_for(s);
        }
    }
    c.window_us = now_us() - start;
    if (row == ROW_HALF) {
        stop = 1;
        pthread_join(b, NULL);
        c.spins = (long long)b_spins;
    }
    (void)write(out, &c, sizeof(c));
    _exit(0);
}

/**
 * The spinners' child of none and asleep: join GROUP, lock its memory when
 * `lock`, and once told to go spin a thread on each processor until told to
 * stop. Writes its counts to `out`.
 */
static void spin_child(int lock, int in, int out)
{
    static unsigned long long turns[THREADS_MOST];
    pthread_t t[THREADS_MOST];
    struct counts c;
    long long start;
    long n = lesser(ncpu, THREADS_MOST), i, made = 0;

    memset(&c, 0, sizeof(c));
    if (join_group() != 0 || (lock && mlockall(MCL_CURRENT | MCL_FUTURE) != 0) ||
        (lock && set_adj(-1000) != 0)) {
        c.error = errno;
    }
    (void)say(out, 'r');
    if (hear(in) != 'g') {
        _exit(1);
    }
    start = now_us();
    for (i = 0; i < n && c.error == 0; i++) {
        if (pthread_create(&t[i], NULL, spin, &turns[i]) != 0) {
            c.error = EAGAIN;
            break;
        }
        made++;
    }
    (void)hear(in);
    stop = 1;
    for (i = 0; i < made; i++) {
        pthread_join(t[i], NULL);
        c.spins += (long long)turns[i];
    }
    c.rounds = made;
    c.window_us = now_us() - start;
    (void)write(out, &c, sizeof(c));
    _exit(0);
}

/* A reader's counts, kept apart from the others'. */
struct reader {
    uint32_t seed;
    long long read_us, reads, bad;
};

/** Read random pages of the large file until `stop`, timing each read and
 * checking that the page holds its number. */
static void *read_pages(void *arg)
{
    struct reader *r = arg;
    uint32_t x = r->seed, v;
    unsigned long page;
    long long start;

    while (!stop) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        page = x % large_pages;
        start = now_us();
        v = *(const volatile uint32_t *)(large_map + page * PAGE);
        r->read_us += now_us() - start;
        r->reads++;
        if (v != (uint32_t)page) {
            r->bad++;
        }
    }
    return NULL;
}

/**
 * The readers' child of asleep: join GROUP, offer itself first to the
 * out-of-memory path, map the large file, and once told to go read it from
 * THRASH_THREADS threads until told to stop. Writes its counts to `out`.
 */
static void read_child(int in, int out)
{
    static struct reader readers[THRASH_THREADS];
    pthread_t t[THRASH_THREADS];
    struct counts c;
    long long start;
    int fd, i, made = 0;

    memset(&c, 0, sizeof(c));
    fd = open(LARGE, O_RDONLY);
    if (join_group() != 0 || set_adj(1000) != 0 || fd < 0) {
        c.error = errno;
    } else {
        large_map = mmap(NULL, large_pages * PAGE, PROT_READ, MAP_SHARED, fd, 0);
        if (large_map == MAP_FAILED) {
            c.error = errno;
        }
    }
    (void)say(out, 'r');
    if (hear(in) != 'g') {
        _exit(1);
    }
    start = now_us();
    for (i = 0; i < THRASH_THREADS && c.error == 0; i++) {
        readers[i].seed = 2463534242u + (uint32_t)i * 7919u;
        if (pthread_create(&t[i], NULL, read_pages, &readers[i]) != 0) {
            c.error = EAGAIN;
            break;
        }
        made++;
    }
    (void)hear(in);
    stop = 1;
    for (i = 0; i < made; i++) {
        pthread_join(t[i], NULL);
        c.stall_us += readers[i].read_us;
        c.rounds += readers[i].reads;
        c.bad += readers[i].bad;
    }
    c.window_us = now_us() - start;
    (void)write(out, &c, sizeof(c));
    _exit(0);
}

/** Fork a child of `row` and wait until it says it is ready; 0, or -1 with
 * the failure recorded. `kind` picks the child: 't' throttle, 's' spin,
 * 'l' locked spin, 'r' read. */
static int start_child(enum row row, char kind, struct child *ch)
{
    int down[2], up[2];

    if (pipe(down) != 0 || pipe(up) != 0) {
        fail("%s: pipe: errno %d", row_names[row], errno);
        return -1;
    }
    ch->pid = fork();
    if (ch->pid < 0) {
        fail("%s: fork: errno %d", row_names[row], errno);
        return -1;
    }
    if (ch->pid == 0) {
        close(down[1]);
        close(up[0]);
        if (kind == 't') {
            throttle_child(row, down[0], up[1]);
        } else if (kind == 'r') {
            read_child(down[0], up[1]);
        } else {
            spin_child(kind == 'l', down[0], up[1]);
        }
        _exit(1);
    }
    close(down[0]);
    close(up[1]);
    ch->to = down[1];
    ch->from = up[0];
    if (hear(ch->from) != 'r') {
        fail("%s: the child did not start", row_names[row]);
        return -1;
    }
    return 0;
}

/** Read the counts of `ch`, reap it and say how it ended; 0 when it wrote
 * its counts with no error and exited 0, or -1 with the failure recorded. */
static int finish_child(enum row row, const char *who, struct child *ch, struct counts *c)
{
    int got = hear_all(ch->from, c, sizeof(*c)), status = 0;

    close(ch->to);
    close(ch->from);
    while (waitpid(ch->pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (WIFSIGNALED(status)) {
        fail("%s: the %s were ended by signal %d (oom_kill %lld, oom_kill_stall %lld)",
             row_names[row], who, WTERMSIG(status), field("/proc/vmstat", "oom_kill"),
             field("/proc/vmstat", "oom_kill_stall"));
        return -1;
    }
    if (got != 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0 || c->error != 0) {
        fail("%s: the %s failed: exit %d, errno %d", row_names[row], who,
             WIFEXITED(status) ? WEXITSTATUS(status) : -1, got == 0 ? c->error : -1);
        return -1;
    }
    return 0;
}

/* The totals of both files at a moment. */
struct reading {
    long long some, full, gsome, gfull, at_us, oom_kills;
};

/** Read both files' totals now; 0, or -1 with the failure recorded. */
static int read_now(enum row row, struct reading *r)
{
    if (totals(MACHINE, &r->some, &r->full) != 0 || totals(PRESSURE, &r->gsome, &r->gfull) != 0) {
        fail("%s: %s or %s has no totals", row_names[row], MACHINE, PRESSURE);
        return -1;
    }
    r->at_us = now_us();
    r->oom_kills = field("/proc/vmstat", "oom_kill");
    return 0;
}

/** Print the files' last averages for the record. */
static void show_both(enum row row)
{
    char label[64];

    snprintf(label, sizeof(label), "%s: machine", row_names[row]);
    show(label, MACHINE);
    snprintf(label, sizeof(label), "%s: group", row_names[row]);
    show(label, PRESSURE);
}

/** Wait `seconds` while a row's children run. */
static void hold(long seconds)
{
    struct timespec ts;

    ts.tv_sec = seconds;
    ts.tv_nsec = 0;
    /* interval: the spinners and readers run for their row's seconds */
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

/** none: spinners alone, which stall on nothing. */
static void row_none(void)
{
    struct child ch;
    struct counts c;
    struct reading a, b;
    long long w;

    if (put(GROUP "/memory.high", "max") != 0 || start_child(ROW_NONE, 's', &ch) != 0 ||
        read_now(ROW_NONE, &a) != 0 || say(ch.to, 'g') != 0) {
        return;
    }
    hold(SPIN_SECONDS);
    (void)say(ch.to, 's');
    if (finish_child(ROW_NONE, "spinners", &ch, &c) != 0 || read_now(ROW_NONE, &b) != 0) {
        return;
    }
    w = b.at_us - a.at_us;
    printf("psimusl: none: %lld spinners, %lld turns in %lld us\n", c.rounds, c.spins, w);
    judge("none", "machine some", b.some - a.some, 0, w);
    judge("none", "machine full", b.full - a.full, 0, w);
    judge("none", "group some", b.gsome - a.gsome, 0, w);
    judge("none", "group full", b.gfull - a.gfull, 0, w);
    show_both(ROW_NONE);
}

/** half, all and limit: memory.high's penalties, beside a spinner in half. */
static void row_throttle(enum row row)
{
    const char *name = row_names[row];
    struct child ch;
    struct counts c;
    struct reading a, b;
    long long some, full, w;

    if (put(GROUP "/memory.high", "max") != 0) {
        fail("%s: memory.high: errno %d", name, errno);
        return;
    }
    if (start_child(row, 't', &ch) != 0 || read_now(row, &a) != 0 || say(ch.to, 'g') != 0) {
        return;
    }
    if (finish_child(row, "stalling threads", &ch, &c) != 0 || read_now(row, &b) != 0) {
        return;
    }
    w = b.at_us - a.at_us;
    printf("psimusl: %s: %lld penalties, %lld us stalled in %lld us, memory.current %lld "
           "and memory.high %lld at the start, MemAvailable %lld kB\n",
           name, c.rounds, c.stall_us, w, c.current, c.high,
           field("/proc/meminfo", "MemAvailable"));
    expect(1, row == ROW_HALF ? 1 : 0, c.stall_us, &some, &full);
    judge(name, "machine some", b.some - a.some, some, w);
    judge(name, "machine full", b.full - a.full, full, w);
    judge(name, "group some", b.gsome - a.gsome, some, w);
    judge(name, "group full", b.gfull - a.gfull, full, w);
    if (row == ROW_LIMIT) {
        if (c.stall_us < RULE_SECONDS * 1000000ll) {
            fail("limit: the penalties stalled %lld us, short of the rule's %d s", c.stall_us,
                 RULE_SECONDS);
        }
        if (b.oom_kills != a.oom_kills) {
            fail("limit: %lld processes were ended", b.oom_kills - a.oom_kills);
        }
    }
    show_both(row);
}

/** Write the large file, a quarter larger than MemTotal, each page holding
 * its number; 0, or -1 with the failure recorded. */
static int write_large(void)
{
    static uint32_t chunk[MIB / sizeof(uint32_t)];
    unsigned long page = 0, i, n;
    long long total_kb = field("/proc/meminfo", "MemTotal");
    int fd;

    large_pages = (unsigned long)(total_kb / 4 * 5 / (long long)(PAGE / 1024));
    fd = open(LARGE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (total_kb <= 0 || fd < 0) {
        fail("asleep: creating %s: errno %d", LARGE, errno);
        return -1;
    }
    while (page < large_pages) {
        n = lesser((long)(large_pages - page), (long)(MIB / PAGE));
        for (i = 0; i < n; i++) {
            memset(chunk + i * (PAGE / 4), (int)(page + i) & 0xff, PAGE);
            chunk[i * (PAGE / 4)] = (uint32_t)(page + i);
        }
        if (write(fd, chunk, n * PAGE) != (ssize_t)(n * PAGE)) {
            fail("asleep: writing %s: errno %d", LARGE, errno);
            close(fd);
            return -1;
        }
        page += n;
    }
    if (fsync(fd) != 0) {
        fail("asleep: fsync %s: errno %d", LARGE, errno);
    }
    close(fd);
    printf("psimusl: asleep: %s holds %lu pages, MemTotal %lld kB\n", LARGE, large_pages, total_kb);
    return 0;
}

/** asleep: readers stalled on a file past memory, beside spinners on every
 * processor. */
static void row_asleep(const char *device)
{
    struct child spinners, readers;
    struct counts cs, cr;
    struct reading a, b;
    long long w;
    int spun, got;

    if (mkdir(MOUNT_DIR, 0755) != 0 && errno != EEXIST) {
        fail("asleep: mkdir %s: errno %d", MOUNT_DIR, errno);
        return;
    }
    if (mount(device, MOUNT_DIR, "ext2", 0, NULL) != 0) {
        fail("asleep: mount %s: errno %d", device, errno);
        return;
    }
    mounted_disk = 1;
    if (write_large() != 0 || put(GROUP "/memory.high", "max") != 0) {
        return;
    }
    if (start_child(ROW_ASLEEP, 'l', &spinners) != 0) {
        return;
    }
    if (start_child(ROW_ASLEEP, 'r', &readers) != 0) {
        (void)say(spinners.to, 's');
        (void)finish_child(ROW_ASLEEP, "spinners", &spinners, &cs);
        return;
    }
    if (read_now(ROW_ASLEEP, &a) != 0) {
        return;
    }
    (void)say(spinners.to, 'g');
    (void)say(readers.to, 'g');
    hold(PRESSURE_SECONDS);
    (void)say(readers.to, 's');
    (void)say(spinners.to, 's');
    got = finish_child(ROW_ASLEEP, "readers", &readers, &cr);
    spun = finish_child(ROW_ASLEEP, "spinners", &spinners, &cs);
    if (read_now(ROW_ASLEEP, &b) != 0 || got != 0 || spun != 0) {
        return;
    }
    w = b.at_us - a.at_us;
    printf("psimusl: asleep: %lld reads, %lld us in them, %lld wrong; %lld spinners, %lld "
           "turns in %lld us\n",
           cr.rounds, cr.stall_us, cr.bad, cs.rounds, cs.spins, w);
    printf("psimusl: asleep: workingset_refault_file %lld, pgscan_direct %lld, "
           "pgscan_kswapd %lld, oom_kill %lld\n",
           field("/proc/vmstat", "workingset_refault_file"), field("/proc/vmstat", "pgscan_direct"),
           field("/proc/vmstat", "pgscan_kswapd"), b.oom_kills);
    if (cr.bad != 0) {
        fail("asleep: %lld pages read wrong", cr.bad);
    }
    if (b.some - a.some <= w * FLOOR_PERCENT / 100) {
        fail("asleep: the machine's some grew by %lld us of %lld: the load did not stall",
             b.some - a.some, w);
    }
    printf("psimusl: asleep: machine some +%lld us\n", b.some - a.some);
    judge("asleep", "machine full", b.full - a.full, 0, w);
    judge_most("asleep", "group some", b.gsome - a.gsome, cr.stall_us / ncpu, w);
    judge("asleep", "group full", b.gfull - a.gfull, 0, w);
    show_both(ROW_ASLEEP);
}

/** Make GROUP with the memory controller, mounting the cgroup2 hierarchy
 * first if nothing is mounted at CGROUP_ROOT; 0, or -1 with the failure
 * recorded. */
static int make_group(void)
{
    if (access(CGROUP_ROOT "/cgroup.procs", F_OK) != 0) {
        if (mount("cgroup2", CGROUP_ROOT, "cgroup2", 0, NULL) != 0) {
            fail("mount cgroup2: errno %d", errno);
            return -1;
        }
        mounted_cgroup = 1;
    }
    (void)put(CGROUP_ROOT "/cgroup.subtree_control", "+memory");
    if (mkdir(GROUP, 0755) != 0 && errno != EEXIST) {
        fail("mkdir %s: errno %d", GROUP, errno);
        return -1;
    }
    if (access(PRESSURE, R_OK) != 0) {
        fail("%s: errno %d", PRESSURE, errno);
        return -1;
    }
    return 0;
}

/** Remove what the check made: the large file, its mount, GROUP and the
 * cgroup2 mount. */
static void clean_up(void)
{
    if (mounted_disk) {
        (void)unlink(LARGE);
        if (umount(MOUNT_DIR) != 0) {
            fail("umount %s: errno %d", MOUNT_DIR, errno);
        }
        (void)rmdir(MOUNT_DIR);
    }
    if (rmdir(GROUP) != 0 && errno != ENOENT) {
        fail("rmdir %s: errno %d", GROUP, errno);
    }
    if (mounted_cgroup) {
        (void)umount(CGROUP_ROOT);
    }
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: psimusl EXT2DEVICE\n");
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN); /* a child that failed has closed its pipe */
    ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 1) {
        ncpu = 1;
    }
    printf("psimusl: %ld processors, MemTotal %lld kB\n", ncpu, field("/proc/meminfo", "MemTotal"));
    if (make_group() == 0) {
        row_none();
        row_throttle(ROW_HALF);
        row_throttle(ROW_ALL);
        row_throttle(ROW_LIMIT);
        row_asleep(argv[1]);
    }
    clean_up();
    if (failures) {
        printf("PSIMUSL FAIL\n");
        return 1;
    }
    printf("PSIMUSL OK\n");
    return 0;
}
