/**
 * namesmusl: a manual check that the name of an open or mapped file, as
 * /proc/PID/fd and /proc/PID/maps give it, follows every rename, exchange,
 * unlink and mount made beside it (rach2/sys/fs/name.c), alone or with
 * programs forking beside it in a machine whose memory is full.
 *
 * Usage: namesmusl TYPE DEVICE SECONDS [SWAP]
 *
 * It mounts DEVICE, a volume of TYPE with nothing on it to keep, or `none`
 * for tmpfs, and runs on it for SECONDS:
 *
 *     MOVERS   processes that make files of a page and rename them within and
 *              between eight directories, over one another and onto their own
 *              hard links, exchange, link and unlink them, rename the
 *              directories and the one above them, bind that one elsewhere
 *              and take the bind away with files open through it, and cover a
 *              directory with a tmpfs and uncover it;
 *     OPENERS  processes that keep files of those names open or mapped, some
 *              through the bind, and fork children that read the names too.
 *
 * With SWAP, which mkswap(8) prepared, there are also FORKERS, processes of
 * four threads that fork, store to the copied pages from all threads at once
 * and execute this program, and a ballast larger than the machine's memory,
 * which keeps reclaim and swap at work and is started again when the kernel
 * ends it for memory.
 *
 * While all run, a name read must be whole, one the movers give, and the file
 * must hold its own bytes. Every QUIET_MS the movers stop, and each file held
 * is judged: the path must lead to that very file, or say that it is deleted,
 * which a file that never had a second name must then be by its link count.
 * No claim is made of a place seen through a bind that is gone or on a tmpfs
 * that is. A child of a fork must find the memory of the fork's moment, and
 * no thread may lose a store. At the end every file and directory is removed:
 * the volume must have as many inodes free as at the start, since a directory
 * keeps its own while a name's record still holds it, and must unmount.
 *
 * It prints its counts every ten seconds, then NAMESMUSL OK, and exits 0, or
 * NAMESMUSL FAIL and exits 1. Run it as root on a machine of four processors,
 * with SWAP one of 192 MiB and an area of 1 GiB, then e2fsck -fn the volume:
 *
 *     exec /musl/namesmusl ext2 /dev/disk0 1200 /dev/disk1
 */
#define _GNU_SOURCE /* MNT_DETACH, renameat2's flags */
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
#include <sys/statvfs.h>
#include <sys/swap.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE     4096ul
#define ROOT     "/names"
#define BIND     "/namesbind"
#define DIRS     8u
#define NAMES    40u
#define MOVERS   3u
#define OPENERS  3u
#define FORKERS  2u
#define THREADS  4u
#define SLOTS    64u   /* the files an opener holds, a quarter of them mapped */
#define REGION   1024u /* the pages a forker's threads store to */
#define QUIET_MS 200
#define EXECUTED 7 /* the exit status of the program a forker's child executes */
#define MAGIC    0x4E414D45u
#define DELETED  " (deleted)"

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE 1
#endif
#ifndef RENAME_EXCHANGE
#define RENAME_EXCHANGE 2
#endif

/* What the processes share. `phase` is odd while the movers must rest;
 * `parked` counts those that do and `judged` the openers that have looked at
 * what they hold since. `binds` counts the binds made, so that a file opened
 * through one that is gone is known. */
static struct board {
    volatile unsigned phase, parked, judged, stop, binds, failures;
    volatile unsigned renames, exchanges, refused, unlinks, links, dirs, mounts;
    volatile unsigned opens, reads, places, gone, forks, ballasts, rounds;
} *board;

/* A file an opener holds: by `fd`, or by `at` when that is not NULL. */
struct held {
    int used, fd;
    uint32_t *at;
    int claim;      /* 0 when its place may not be judged */
    unsigned bound; /* the bind it was opened through, or 0 */
};

static dev_t volume;
static unsigned long inodes; /* free on the volume at the start */
static uint32_t rnd;
static uint32_t *region;
static unsigned round_no;
static pthread_barrier_t gate;

/** The next number of this process's xorshift generator, below `n`. */
static uint32_t draw(uint32_t n)
{
    rnd ^= rnd << 13;
    rnd ^= rnd >> 17;
    rnd ^= rnd << 5;
    return rnd % n;
}

/** Count one more of `*n`, which the processes share. */
static void count(volatile unsigned *n)
{
    (void)__sync_fetch_and_add(n, 1);
}

/** Report a failed check, the first 40 of them. */
static void fail(const char *fmt, ...)
{
    char line[1200];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n > 0 && __sync_fetch_and_add(&board->failures, 1) < 40) {
        dprintf(1, "namesmusl: fail: %s\n", line);
    }
}

/** End the process for the call `what`, which failed. */
static void refused(const char *what)
{
    dprintf(1, "namesmusl: %s: errno %d\n", what, errno);
    _exit(2);
}

/** The name number `k`: its two digits, one to five times over, so that a
 * name read half changed is none of them. */
static void leaf_of(unsigned k, char *out)
{
    unsigned j;

    *out++ = 'n';
    for (j = 0; j <= k % 5; j++) {
        out += sprintf(out, "%02u.", k);
    }
}

/** Whether `leaf` is one of the names. */
static int leaf_whole(const char *leaf)
{
    char want[32];
    unsigned k = NAMES;

    if (sscanf(leaf, "n%2u.", &k) != 1 || k >= NAMES) {
        return 0;
    }
    leaf_of(k, want);
    return strcmp(leaf, want) == 0;
}

/** A path of a random name in a random directory, under either directory
 * above, or through the bind, into `out` of 96 bytes. */
static void any_path(char *out, int bound)
{
    char leaf[32];

    leaf_of(draw(NAMES), leaf);
    if (bound) {
        snprintf(out, 96, BIND "/d%u/%s", (unsigned)draw(DIRS), leaf);
    } else {
        snprintf(out, 96, ROOT "/%c/d%u/%s", draw(2) ? 'a' : 'b', (unsigned)draw(DIRS), leaf);
    }
}

/** Fail for `what`, unless it succeeded or its errno is one that a change by
 * another process explains. Return whether it succeeded. */
static int settled(int rc, const char *what, const char *path)
{
    if (rc == 0) {
        return 1;
    }
    if (errno != ENOENT && errno != EEXIST && errno != EXDEV && errno != EBUSY &&
        errno != ENOTEMPTY) {
        fail("%s %s: errno %d", what, path, errno);
    }
    return 0;
}

/** Make a file of a page that holds its inode's number, and rename it to a
 * random name. */
static void make(unsigned self)
{
    static uint32_t page[PAGE / 4];
    char temp[64], path[96];
    struct stat st;
    unsigned i;
    int fd;

    snprintf(temp, sizeof(temp), ROOT "/new.%u", self);
    fd = open(temp, O_CREAT | O_EXCL | O_WRONLY, 0600);
    if (fd < 0 || fstat(fd, &st) != 0) {
        fail("make %s: errno %d", temp, errno);
        return;
    }
    for (i = 0; i < PAGE / 4; i++) {
        page[i] = MAGIC ^ (uint32_t)st.st_ino;
    }
    if (write(fd, page, PAGE) != (ssize_t)PAGE) {
        fail("write %s: errno %d", temp, errno);
    }
    close(fd);
    any_path(path, 0);
    if (settled(rename(temp, path), "rename to", path)) {
        count(&board->renames);
    } else if (unlink(temp) != 0) {
        fail("unlink %s: errno %d", temp, errno);
    }
}

/** Give the file `from` a second name, `to`, by a descriptor, so that the file
 * whose mode then says that it has had one is the file linked. */
static void second_name(const char *from, const char *to)
{
    char link[64];
    int fd = open(from, O_RDONLY);

    if (!settled(fd < 0 ? -1 : 0, "open", from)) {
        return;
    }
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    if (settled(fchmod(fd, 0666), "chmod", from) &&
        settled(linkat(AT_FDCWD, link, AT_FDCWD, to, AT_SYMLINK_FOLLOW), "link", from)) {
        count(&board->links);
    }
    close(fd);
}

/** Rename a directory to the other one above, or, one time in four, the one
 * above to a third name and back. */
static void move_dir(void)
{
    char from[64], to[64];
    unsigned d = draw(DIRS), up = draw(2);

    if (draw(4) == 0) {
        if (rename(ROOT "/a", ROOT "/c") != 0 || rename(ROOT "/c", ROOT "/a") != 0) {
            fail("rename of a: errno %d", errno);
        }
    } else {
        snprintf(from, sizeof(from), ROOT "/%c/d%u", up ? 'a' : 'b', d);
        snprintf(to, sizeof(to), ROOT "/%c/d%u", up ? 'b' : 'a', d);
        (void)settled(rename(from, to), "rename of", from);
    }
    count(&board->dirs);
}

/** Bind the directory a elsewhere anew, its last bind taken away with what
 * is open through it, or cover a directory with a tmpfs for a moment. */
static void move_mount(void)
{
    char dir[64], file[80];
    int fd, rc;

    if (draw(2)) {
        rc = umount2(BIND, MNT_DETACH);
        while (rc == 0 && mount(ROOT "/a", BIND, NULL, MS_BIND, NULL) != 0) {
            rc = errno == ENOENT ? 0 : -1; /* `move_dir` has it under another name */
        }
        if (rc != 0) {
            fail("bind: errno %d", errno);
        }
        count(&board->binds);
    } else {
        snprintf(dir, sizeof(dir), ROOT "/%c/d%u", draw(2) ? 'a' : 'b', (unsigned)draw(DIRS));
        if (settled(mount("none", dir, "tmpfs", 0, NULL), "cover", dir)) {
            snprintf(file, sizeof(file), "%s/n00.", dir);
            fd = open(file, O_CREAT | O_RDWR, 0600);
            do {
                rc = umount2(dir, MNT_DETACH);
            } while (rc != 0 && errno == ENOENT);
            if (rc != 0) {
                fail("uncover %s: errno %d", dir, errno);
            }
            if (fd >= 0) {
                close(fd);
            }
        }
    }
    count(&board->mounts);
}

/** Rest while the openers judge: until `phase`, which was read as odd, is
 * over. */
static void rest(unsigned phase)
{
    while (board->phase == phase) {
        /* interval: a flag of another process is looked at every 100 us */
        usleep(100);
    }
}

/** The process that changes names. The first also renames directories, and
 * the second mounts. */
static void mover(unsigned self)
{
    char from[96], to[96];

    while (!board->stop) {
        unsigned phase = board->phase;
        uint32_t what = draw(32);

        if (phase & 1) {
            count(&board->parked);
            rest(phase);
            continue;
        }
        any_path(from, 0);
        any_path(to, 0);
        if (what < 6) {
            make(self);
        } else if (what < 16) {
            if (settled(rename(from, to), "rename", from)) {
                count(&board->renames);
            }
        } else if (what < 20) {
            if (syscall(SYS_renameat2, AT_FDCWD, from, AT_FDCWD, to, RENAME_EXCHANGE) == 0) {
                count(&board->exchanges);
            } else if (errno == EINVAL) {
                count(&board->refused); /* a type with no exchange, as ext2 here */
            } else {
                (void)settled(-1, "exchange", from);
            }
        } else if (what < 24) {
            if (settled(unlink(from), "unlink", from)) {
                count(&board->unlinks);
            }
        } else if (what < 27) {
            second_name(from, to);
        } else if (self == 0) {
            move_dir();
        } else if (self == 1 && what < 29) {
            move_mount();
        }
    }
    _exit(0);
}

/** The path /proc gives for the file `h` holds into `out`, by the
 * descriptor's link or by the mapping's line. 0, or -1 when there is none. */
static int name_of(const struct held *h, char *out, size_t cap)
{
    char link[64];
    ssize_t n;
    FILE *f;
    int rc = -1;

    count(&board->reads);
    if (!h->at) {
        snprintf(link, sizeof(link), "/proc/self/fd/%d", h->fd);
        n = readlink(link, out, cap - 1);
        out[n > 0 ? n : 0] = '\0';
        return n > 0 ? 0 : -1;
    }
    f = fopen("/proc/self/maps", "r");
    while (f && rc != 0 && fgets(out, (int)cap, f)) {
        char *path = strchr(out, '/');

        if (path && strtoul(out, NULL, 16) == (unsigned long)(uintptr_t)h->at) {
            path[strcspn(path, "\n")] = '\0';
            memmove(out, path, strlen(path) + 1);
            rc = 0;
        }
    }
    if (f) {
        fclose(f);
    }
    return rc;
}

/** Judge the name and the bytes of the file `h` holds, and, while the movers
 * rest, `quiet`, its place. */
static void judge(const struct held *h, int quiet)
{
    char path[1024];
    struct stat st = {0}, there;
    uint32_t word = 0;
    size_t len;
    const char *leaf;
    int deleted;

    if (name_of(h, path, sizeof(path)) != 0) {
        fail("no name for %s %d: errno %d", h->at ? "a mapping, slot" : "descriptor", h->fd, errno);
        return;
    }
    len = strlen(path);
    deleted = len > strlen(DELETED) && strcmp(path + len - strlen(DELETED), DELETED) == 0;
    if (deleted) {
        path[len - strlen(DELETED)] = '\0';
    }
    leaf = strrchr(path, '/');
    if (!leaf || !leaf_whole(leaf + 1)) {
        fail("%s is no name given", path);
    }
    if (h->at) {
        word = h->at[0];
        if (h->at[PAGE / 4 - 1] != word) {
            fail("%s: a mapping holds the bytes of two files", path);
        }
    } else if (fstat(h->fd, &st) != 0 || pread(h->fd, &word, 4, 0) != 4 ||
               word != (MAGIC ^ (uint32_t)st.st_ino)) {
        fail("%s: inode %lu holds %08x, errno %d", path, (unsigned long)st.st_ino, word, errno);
        return;
    }
    if (!quiet || !h->claim || (h->bound && h->bound != board->binds)) {
        return;
    }
    if (!deleted) {
        if (stat(path, &there) != 0 || (MAGIC ^ (uint32_t)there.st_ino) != word) {
            fail("%s does not lead to the file held, inode %u", path, MAGIC ^ word);
        }
        count(&board->places);
    } else {
        if (!h->at && !(st.st_mode & 0002) && st.st_nlink != 0) {
            fail("%s is said deleted with %lu links", path, (unsigned long)st.st_nlink);
        }
        count(&board->gone);
    }
}

/** Let the file `h` holds go. */
static void let_go(struct held *h)
{
    if (h->used) {
        if (h->at) {
            munmap(h->at, PAGE);
        } else {
            close(h->fd);
        }
    }
    memset(h, 0, sizeof(*h));
}

/** Open a random name into the slot `i` of `held`, mapped with its
 * descriptor closed for every fourth slot. */
static void take(struct held *held, unsigned i)
{
    struct held *h = &held[i];
    unsigned bound = draw(4) == 0 ? board->binds : 0;
    struct stat st;
    char path[96];
    void *at;

    any_path(path, bound != 0);
    h->fd = open(path, O_RDONLY);
    if (h->fd < 0) {
        (void)settled(-1, "open", path);
        return;
    }
    if (fstat(h->fd, &st) != 0) {
        fail("fstat %s: errno %d", path, errno);
    }
    if (st.st_size == 0) { /* of a tmpfs that covers the directory */
        close(h->fd);
        return;
    }
    count(&board->opens);
    h->used = 1;
    h->bound = bound;
    h->claim = st.st_dev == volume;
    if (i % 4 == 0) {
        at = mmap(NULL, PAGE, PROT_READ, i % 8 ? MAP_PRIVATE : MAP_SHARED, h->fd, 0);
        if (at == MAP_FAILED) {
            fail("mmap %s: errno %d", path, errno);
            return;
        }
        h->at = at;
        close(h->fd);
        h->fd = (int)i;
        if (h->at[0] != (MAGIC ^ (uint32_t)st.st_ino)) {
            fail("%s: inode %lu maps %08x", path, (unsigned long)st.st_ino, h->at[0]);
        }
    }
}

/** Wait for the child `pid` and fail unless it exits with `want`. */
static void reap(pid_t pid, int want)
{
    int status = -1;

    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
        WEXITSTATUS(status) != want) {
        fail("a child ended with %x, errno %d", status, errno);
    }
    count(&board->forks);
}

/** Judge every file of `held` once all the movers and openers rest, and rest
 * until `phase` is over. */
static void judge_all(const struct held *held, unsigned phase)
{
    unsigned i;

    count(&board->parked);
    while (board->parked < MOVERS + OPENERS) {
        /* interval: a flag of another process is looked at every 100 us */
        usleep(100);
    }
    for (i = 0; i < SLOTS; i++) {
        if (held[i].used) {
            judge(&held[i], 1);
        }
    }
    count(&board->judged);
    rest(phase);
}

/** Fork a child that reads the names of some files of `held` it shares. */
static void judge_by_child(const struct held *held)
{
    unsigned i;
    pid_t pid = fork();

    if (pid == 0) {
        for (i = 0; i < SLOTS; i += 5) {
            if (held[i].used) {
                judge(&held[i], 0);
            }
        }
        _exit(0);
    }
    reap(pid, 0);
}

/** The process that holds files by name, and judges them. */
static void opener(void)
{
    static struct held held[SLOTS];
    unsigned i, n;

    for (n = 1; !board->stop; n++) {
        unsigned phase = board->phase;

        if (phase & 1) {
            judge_all(held, phase);
            continue;
        }
        i = draw(SLOTS);
        if (held[i].used) {
            judge(&held[i], 0);
            let_go(&held[i]);
        }
        take(held, i);
        if (n % 64 == 0) {
            judge_by_child(held);
        }
    }
    for (i = 0; i < SLOTS; i++) {
        let_go(&held[i]);
    }
    _exit(0);
}

/** The word page `i` of a forker's region holds after round `r`. */
static uint32_t word_of(unsigned i, unsigned r)
{
    return MAGIC ^ (i * 2654435761u) ^ (r * 40503u);
}

/** Store this round's words to the pages of thread `t` and read them back. */
static void store(unsigned t)
{
    unsigned i;

    for (i = t; i < REGION; i += THREADS) {
        volatile uint32_t *w = region + i * (PAGE / 4);

        w[0] = word_of(i, round_no);
        w[PAGE / 4 - 1] = word_of(i, round_no);
    }
    for (i = t; i < REGION; i += THREADS) {
        volatile uint32_t *w = region + i * (PAGE / 4);

        if (w[0] != word_of(i, round_no) || w[PAGE / 4 - 1] != word_of(i, round_no)) {
            fail("a store to page %u was lost in round %u", i, round_no);
        }
    }
}

/** A thread of a forker: one part of `store` in each round. */
static void *storer(void *arg)
{
    for (;;) {
        pthread_barrier_wait(&gate);
        store((unsigned)(uintptr_t)arg);
        pthread_barrier_wait(&gate);
    }
    return NULL;
}

/** The child of a forker: its memory must stay that of the round before,
 * `r`, whatever the parent stores. It ends by an exec one time in four. */
static void forked(unsigned r)
{
    unsigned i, pass;

    for (pass = 0; pass < 2; pass++) {
        for (i = 0; i < REGION; i++) {
            volatile uint32_t *w = region + i * (PAGE / 4);

            if (w[0] != word_of(i, r) || w[PAGE / 4 - 1] != word_of(i, r)) {
                fail("a child finds %08x and %08x in page %u, not round %u's", w[0],
                     w[PAGE / 4 - 1], i, r);
                _exit(1);
            }
        }
    }
    for (i = r % 8; i < REGION; i += 8) {
        region[i * (PAGE / 4)] = 0;
    }
    if (r % 4 == 0) {
        execl("/proc/self/exe", "namesmusl", "-x", (char *)NULL);
        fail("exec: errno %d", errno);
    }
    _exit(0);
}

/** The process that forks while its threads store to the pages it shares
 * with the child. */
static void forker(void)
{
    pthread_t thread;
    unsigned t;
    pid_t pid;

    region = mmap(NULL, REGION * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (region == MAP_FAILED || pthread_barrier_init(&gate, NULL, THREADS) != 0) {
        refused("a forker's memory");
    }
    for (t = 0; t < THREADS; t++) {
        store(t);
    }
    for (t = 1; t < THREADS; t++) {
        if (pthread_create(&thread, NULL, storer, (void *)(uintptr_t)t) != 0) {
            refused("pthread_create");
        }
    }
    while (!board->stop) {
        pid = fork();
        if (pid == 0) {
            forked(round_no);
        }
        round_no++;
        pthread_barrier_wait(&gate);
        store(0);
        pthread_barrier_wait(&gate);
        reap(pid, (round_no - 1) % 4 == 0 ? EXECUTED : 0);
    }
    _exit(0);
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

/** Hold a quarter more memory than the machine has, each page judged and
 * written again in turn. */
static void ballast(void)
{
    struct sysinfo si;
    size_t pages, i;
    uint32_t *at, pass;

    if (sysinfo(&si) != 0 || put_file("/proc/self/oom_score_adj", "1000") != 0) {
        refused("the ballast");
    }
    pages = (size_t)((uint64_t)si.totalram * si.mem_unit / PAGE / 4 * 5);
    at = mmap(NULL, pages * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (at == MAP_FAILED) {
        refused("the ballast's memory");
    }
    for (pass = 1; !board->stop; pass++) {
        for (i = 0; i < pages && !board->stop; i++) {
            uint32_t *w = at + i * (PAGE / 4);

            if (pass > 1 && w[1] != word_of((unsigned)i, pass - 1)) {
                fail("the ballast's page %lu holds %08x", (unsigned long)i, w[1]);
            }
            w[1] = word_of((unsigned)i, pass);
            if (i % 1024 == 0) {
                /* interval: the ballast rests 1 ms after each 4 MiB */
                usleep(1000);
            }
        }
    }
    _exit(0);
}

/** Start the process number `n` of the load and return its PID. */
static pid_t start(unsigned n)
{
    pid_t pid = fork();

    if (pid < 0) {
        refused("fork");
    }
    if (pid == 0) {
        rnd = 2463534242u + n * 7919u;
        if (n < MOVERS) {
            mover(n);
        } else if (n < MOVERS + OPENERS) {
            opener();
        } else if (n < MOVERS + OPENERS + FORKERS) {
            forker();
        }
        ballast();
    }
    return pid;
}

/** Look for a process of the load that ended. The ballast, the last of the
 * `n` in `pids`, starts again when the kernel killed it; any other must not
 * end before `stop`. Return how many ended. */
static unsigned look(pid_t *pids, unsigned n)
{
    int status;
    pid_t pid = waitpid(-1, &status, WNOHANG);

    if (pid <= 0) {
        return 0;
    }
    if (n > MOVERS + OPENERS && pid == pids[n - 1] && WIFSIGNALED(status) &&
        WTERMSIG(status) == SIGKILL) {
        count(&board->ballasts);
        if (board->stop) {
            return 1;
        }
        pids[n - 1] = start(n - 1);
        return 0;
    }
    if (!board->stop || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fail("a process of the load ended with %x", status);
        board->stop = 1;
    }
    return 1;
}

/** Print the counts at `at` seconds. */
static void tell(long at)
{
    const struct board *b = board;
    struct sysinfo si;

    (void)sysinfo(&si);
    dprintf(1,
            "namesmusl: %ld s: %u renames, %u exchanges (%u refused), %u unlinks, %u links, "
            "%u of directories, %u mounts, %u opens, %u names read, %u rests with %u places and "
            "%u deleted judged, %u forks, ballast killed %u times, %lu MiB free, %lu MiB swapped, "
            "%u failures\n",
            at, b->renames, b->exchanges, b->refused, b->unlinks, b->links, b->dirs, b->mounts,
            b->opens, b->reads, b->rounds, b->places, b->gone, b->forks, b->ballasts,
            (unsigned long)((uint64_t)si.freeram * si.mem_unit >> 20),
            (unsigned long)((uint64_t)(si.totalswap - si.freeswap) * si.mem_unit >> 20),
            b->failures);
}

/** The seconds since the machine started. */
static long now(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec;
}

/** The inodes free on the volume. */
static unsigned long inodes_free(void)
{
    struct statvfs sv;

    sync();
    if (statvfs(ROOT, &sv) != 0) {
        refused("statvfs");
    }
    return (unsigned long)sv.f_ffree;
}

/** Remove every file and directory the load can have left. Each name of a
 * file may be missing, and each directory is in one of its two places. */
static void clear(void)
{
    char dir[64], path[128], leaf[32];
    unsigned d, k, gone = 0;

    for (d = 0; d < 2 * DIRS; d++) {
        snprintf(dir, sizeof(dir), ROOT "/%c/d%u", d % 2 ? 'a' : 'b', d / 2);
        for (k = 0; k < NAMES; k++) {
            leaf_of(k, leaf);
            snprintf(path, sizeof(path), "%s/%s", dir, leaf);
            (void)unlink(path);
        }
        gone += rmdir(dir) == 0;
    }
    if (gone != DIRS || rmdir(ROOT "/a") != 0 || rmdir(ROOT "/b") != 0) {
        fail("%u directories removed of %u: errno %d", gone, DIRS, errno);
    }
}

/** Mount the volume and make its directories. */
static void prepare(const char *type, const char *device)
{
    char dir[64];
    struct stat st;
    unsigned d;

    if ((mkdir(ROOT, 0755) != 0 && errno != EEXIST) ||
        (mkdir(BIND, 0755) != 0 && errno != EEXIST) || mount(device, ROOT, type, 0, NULL) != 0) {
        refused("the volume");
    }
    inodes = inodes_free();
    if (mkdir(ROOT "/a", 0755) != 0 || mkdir(ROOT "/b", 0755) != 0) {
        refused("the directories");
    }
    for (d = 0; d < DIRS; d++) {
        snprintf(dir, sizeof(dir), ROOT "/%c/d%u", d % 2 ? 'a' : 'b', d);
        if (mkdir(dir, 0755) != 0) {
            refused(dir);
        }
    }
    if (mount(ROOT "/a", BIND, NULL, MS_BIND, NULL) != 0 || stat(ROOT, &st) != 0) {
        refused("the bind");
    }
    volume = st.st_dev;
    board->binds = 1;
}

/** Run the load for `seconds`, its rests among them, and end it. */
static void run(long seconds, unsigned n)
{
    pid_t pids[MOVERS + OPENERS + FORKERS + 1];
    long began = now(), told = 0;
    unsigned i, left = n;

    for (i = 0; i < n; i++) {
        pids[i] = start(i);
    }
    while (!board->stop) {
        long at = now() - began;

        /* interval: the movers rest every QUIET_MS */
        usleep(QUIET_MS * 1000);
        board->phase++;
        while (board->judged < OPENERS && !board->stop) {
            (void)look(pids, n);
            /* interval: a flag of another process is looked at every 100 us */
            usleep(100);
        }
        board->rounds++;
        board->stop |= at >= seconds || board->failures;
        board->parked = board->judged = 0;
        board->phase++;
        if (at >= told + 10) {
            told = at;
            tell(at);
        }
    }
    if (board->failures) {
        for (i = 0; i < n; i++) {
            kill(pids[i], SIGKILL);
        }
        while (waitpid(-1, NULL, 0) > 0) {
        }
        left = 0;
    }
    while (left > 0) {
        left -= look(pids, n);
        /* interval: a flag of another process is looked at every 100 us */
        usleep(100);
    }
}

int main(int argc, char **argv)
{
    unsigned n = MOVERS + OPENERS;
    unsigned long left;

    if (argc == 2 && !strcmp(argv[1], "-x")) {
        return EXECUTED;
    }
    if (argc < 4 || atol(argv[3]) <= 0) {
        fprintf(stderr, "usage: namesmusl TYPE DEVICE SECONDS [SWAP]\n");
        return 2;
    }
    board = mmap(NULL, sizeof(*board), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (board == MAP_FAILED) {
        refused("mmap");
    }
    if (argc > 4) {
        if (swapon(argv[4], 0) != 0 || put_file("/proc/self/oom_score_adj", "-1000") != 0) {
            refused("swapon");
        }
        n += FORKERS + 1;
    }
    prepare(argv[1], argv[2]);
    run(atol(argv[3]), n);
    tell(atol(argv[3]));
    if (!board->failures) {
        if (umount(BIND) != 0) {
            fail("umount of the bind: errno %d", errno);
        }
        clear();
        left = inodes_free();
        dprintf(1, "namesmusl: %lu inodes free at the start, %lu at the end\n", inodes, left);
        if (left != inodes) {
            fail("%ld inodes are not free again", (long)(inodes - left));
        }
        if (umount(ROOT) != 0) {
            fail("umount: errno %d", errno);
        }
    }
    if (!board->failures && argc > 4 && swapoff(argv[4]) != 0) {
        fail("swapoff: errno %d", errno);
    }
    dprintf(1, "NAMESMUSL %s\n", board->failures ? "FAIL" : "OK");
    return board->failures != 0;
}
