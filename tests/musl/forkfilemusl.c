/**
 * forkfilemusl: a manual check that a fork's child finds in each mapping of
 * a file what its parent has there, whether the fork copies the page or
 * leaves it for the child to fault in (`paging_fork_copy`,
 * rach2/sys/mm/paging.c).
 *
 * Usage: forkfilemusl DIR [SWAP]
 *
 * DIR is a writable directory, and SWAP a block device or a file that
 * mkswap(8) has prepared. Each case below maps a file of PAGES pages it makes
 * in DIR and forks twice. The first child reads every page, writes each page
 * it may and reads them again; the parent's private pages must keep what they
 * had, and its shared ones must show the child's. The second child waits
 * until the parent has written each page it may and must still find a private
 * mapping as it was at the fork.
 *
 *     untouched  private, no page read before the fork
 *     read       private, each page read
 *     some       private, every STEP-th page written, the others read
 *     all        private, each page written
 *     read-only  as `some`, then made read-only
 *     split      private, one page written, then its middle unmapped
 *     locked     as `some`, then locked by mlock(2)
 *     truncated  as `some`, then the file cut to CUT_FROM pages: a page past
 *                them raises SIGBUS in the child
 *     removed    as `some`, the file unlinked
 *     changed    as `some`, then a page that was only read written through
 *                the file
 *     memfd      as `some`, of a memfd
 *     shared     shared, every STEP-th page written
 *     anonymous  shared anonymous memory, each page written
 *     out        as `some`, with SWAP alone: each written page is in the swap
 *                area at the fork and none is in memory
 *
 * The pages of `out` are pushed out by a process of this program's own,
 * `forkfilemusl -b PID ADDRESS KB`, since reclaim passes over the pages of a
 * space whose own fault is reclaiming (`rmap_unmap_as`). It writes anonymous
 * memory until KB of the mapping at ADDRESS of PID are in swap, and
 * BALLAST_TIMES memories at most. It is started before the pages are written
 * and waits for a byte on its standard input, since a fork gives each region
 * its anonymous identity (`mm_note_anon`) from the written pages it finds in
 * memory: the case's own fork must be the first to find these, and finds them
 * in swap alone.
 *
 * Last, the main thread forks LAPS times while one thread writes its own
 * pages of a private mapping and reads them back, and another maps the file,
 * writes a part, changes its protection, drops pages, moves the mapping and
 * unmaps it: no write may be lost, and each child must find a mapping that no
 * thread changes as it was.
 *
 * It prints FORKFILEMUSL OK and exits 0 when every check held, or
 * FORKFILEMUSL FAIL after a line for each that did not, and exits 1. For
 * `out`, run it as root on a machine of 128 MiB with a disk of 1 GiB that
 * mkswap prepared:
 *
 *     exec /musl/forkfilemusl /tmp /dev/disk0
 */
#define _GNU_SOURCE /* memfd_create, environ */
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/swap.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE          4096ul
#define PAGES         1200ul /* more than a page table's span on i686 */
#define STEP          7ul
#define CUT_FROM      400ul /* the pages `split` unmaps */
#define CUT_TO        800ul
#define BALLAST_TIMES 8ul
#define LAPS          300
#define OWN_PAGES     64ul /* the pages the writing thread keeps */

/* A page's version: the file's own bytes, or who wrote it last. */
enum { OF_FILE = 1, BY_PARENT, BY_CHILD, LATER, UNMAPPED };

static int failures;
static char self[512];
static unsigned char ver[PAGES];
static volatile int stopping;

/** Report a failed check of the case `name`. */
static void fail(const char *name, const char *what)
{
    printf("forkfilemusl: fail: %s: %s\n", name, what);
    fflush(stdout);
    failures++;
}

/** The word a page `i` of version `v` holds at its start and its end. */
static uint32_t word_of(unsigned long i, int v)
{
    return 0x5EED0000u ^ ((uint32_t)i * 2654435761u) ^ (uint32_t)v;
}

/** Write page `i` of `base` as version `v`. */
static void put(unsigned char *base, unsigned long i, int v)
{
    volatile uint32_t *w = (volatile uint32_t *)(base + i * PAGE);

    w[0] = word_of(i, v);
    w[PAGE / 4u - 1u] = word_of(i, v);
}

/** Whether page `i` of `base` holds version `v`. */
static int holds(const unsigned char *base, unsigned long i, int v)
{
    const volatile uint32_t *w = (const volatile uint32_t *)(base + i * PAGE);

    return w[0] == word_of(i, v) && w[PAGE / 4u - 1u] == word_of(i, v);
}

/** The pages of `base` that do not hold their version, but for those a case
 * unmapped; `v` stands for every page's when it is not 0. */
static unsigned long wrong(const unsigned char *base, int v)
{
    unsigned long i, n = 0;

    for (i = 0; i < PAGES; i++) {
        n += ver[i] != UNMAPPED && !holds(base, i, v ? v : ver[i]);
    }
    return n;
}

/** Write each page that is mapped with version `v`. */
static void put_all(unsigned char *base, int v)
{
    unsigned long i;

    for (i = 0; i < PAGES; i++) {
        if (ver[i] != UNMAPPED) {
            put(base, i, v);
        }
    }
}

/** The exit status of the child `pid`, or -1 when a signal ended it. */
static int status_of(pid_t pid)
{
    int st = 0;

    return pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/** Fork twice over the mapping `base` of the case `name`, as the top of this
 * file says, `writable` when its pages may be written. */
static void judge(const char *name, unsigned char *base, int shared, int writable)
{
    int go[2];
    char c = 0;
    pid_t pid = fork();
    int st;

    if (pid == 0) {
        if (wrong(base, 0) != 0) {
            _exit(1);
        }
        if (writable) {
            put_all(base, BY_CHILD);
            _exit(wrong(base, BY_CHILD) != 0 ? 2 : 0);
        }
        _exit(0);
    }
    st = status_of(pid);
    if (st != 0) {
        fail(name, st == 1   ? "the child read other bytes than its parent has"
                   : st == 2 ? "the child read other bytes than it wrote"
                             : "the first child did not end by itself");
    }
    if (wrong(base, shared && writable ? BY_CHILD : 0) != 0) {
        fail(name, shared ? "the child's writes did not reach the parent"
                          : "the child's writes changed the parent's pages");
    }
    if (shared || !writable) {
        return;
    }
    if (pipe(go) != 0) {
        fail(name, "no pipe");
        return;
    }
    pid = fork();
    if (pid == 0) {
        close(go[1]);
        (void)!read(go[0], &c, 1);
        _exit(wrong(base, 0) != 0);
    }
    put_all(base, LATER);
    close(go[1]);
    if (status_of(pid) != 0) {
        fail(name, "the parent's later writes reached the child");
    }
    close(go[0]);
    if (wrong(base, LATER) != 0) {
        fail(name, "the parent lost what it wrote after the fork");
    }
}

/** Fill the file `fd` with PAGES pages of its own version, or -1. */
static int fill(int fd)
{
    static unsigned char page[PAGE];
    unsigned long i;

    for (i = 0; i < PAGES; i++) {
        memset(page, (int)(i & 0x7Fu), sizeof(page));
        *(uint32_t *)page = word_of(i, OF_FILE);
        *(uint32_t *)(page + PAGE - 4) = word_of(i, OF_FILE);
        if (pwrite(fd, page, PAGE, (off_t)(i * PAGE)) != (ssize_t)PAGE) {
            return -1;
        }
    }
    return 0;
}

/** Map the file `fd` between two pages of no access, so that no change of a
 * neighbouring region touches this one, or NULL. */
static unsigned char *map(int fd, int flags)
{
    unsigned char *hole =
        mmap(NULL, (PAGES + 2) * PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    void *p;

    if (hole == MAP_FAILED) {
        return NULL;
    }
    p = mmap(hole + PAGE, PAGES * PAGE, PROT_READ | PROT_WRITE, flags | MAP_FIXED, fd, 0);
    return p == MAP_FAILED ? NULL : p;
}

/** Unmap what `map` mapped. */
static void unmap(unsigned char *base)
{
    munmap(base - PAGE, (PAGES + 2) * PAGE);
}

/** Read each page and write every `step`-th, 0 for none. */
static void touch(unsigned char *base, unsigned long step)
{
    unsigned long i;

    memset(ver, OF_FILE, sizeof(ver));
    for (i = 0; i < PAGES; i++) {
        (void)holds(base, i, OF_FILE);
        if (step && i % step == 0) {
            put(base, i, BY_PARENT);
            ver[i] = BY_PARENT;
        }
    }
}

/** The kilobytes in swap of the mapping of `pid` that starts at `at`, or -1
 * with no such mapping. */
static long swapped_kb(const char *pid, unsigned long at)
{
    char path[64], line[512];
    unsigned long from, to;
    long kb = -1;
    int in = 0;
    FILE *f;

    snprintf(path, sizeof(path), "/proc/%s/smaps", pid);
    f = fopen(path, "r");
    while (f && kb < 0 && fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%lx-%lx ", &from, &to) == 2) {
            in = from == at;
        } else if (in) {
            (void)sscanf(line, "Swap: %ld", &kb);
        }
    }
    if (f) {
        fclose(f);
    }
    return kb;
}

/** The ballast's process: 0 once `kb` kilobytes of the mapping are out. */
static int ballast(const char *pid, unsigned long at, long kb)
{
    unsigned long most = BALLAST_TIMES * (unsigned long)sysconf(_SC_PHYS_PAGES), n, i;
    unsigned char *p = NULL;
    char c;

    if (read(0, &c, 1) != 1) {
        return 1;
    }
    for (n = 0; n < most; n++) {
        i = n % 256u;
        if (i == 0) {
            if (swapped_kb(pid, at) >= kb) {
                return 0;
            }
            p = mmap(NULL, 256u * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (p == MAP_FAILED) {
                return 1;
            }
        }
        put(p, i, (int)n);
    }
    return 1;
}

/** Write every STEP-th page of `base` and push those pages out to the swap
 * area `swap`: 0 once all are out. */
static int push_out(unsigned char *base, const char *swap)
{
    char pid[16], at[24], kb[16];
    char *args[6];
    posix_spawn_file_actions_t actions;
    pid_t child;
    int go[2], rc;

    if (swapon(swap, 0) != 0 || pipe(go) != 0) {
        return -1;
    }
    snprintf(pid, sizeof(pid), "%d", (int)getpid());
    snprintf(at, sizeof(at), "%lx", (unsigned long)base);
    snprintf(kb, sizeof(kb), "%lu", (PAGES + STEP - 1) / STEP * (PAGE / 1024u));
    args[0] = self;
    args[1] = "-b";
    args[2] = pid;
    args[3] = at;
    args[4] = kb;
    args[5] = NULL;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, go[0], 0);
    rc = posix_spawn(&child, self, &actions, NULL, args, environ);
    posix_spawn_file_actions_destroy(&actions);
    touch(base, STEP);
    if (rc == 0 && (write(go[1], "", 1) != 1 || status_of(child) != 0)) {
        rc = -1;
    }
    close(go[0]);
    close(go[1]);
    return rc;
}

/** Whether a child that reads a page of `base` past its file's end, which
 * the parent wrote before the cut, ends by SIGBUS. */
static int past_end(const unsigned char *base)
{
    pid_t pid = fork();
    int st = 0;

    if (pid == 0) {
        _exit(holds(base, (CUT_FROM / STEP + 1) * STEP, BY_PARENT));
    }
    return pid > 0 && waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGBUS;
}

/** Change the mapping `base` of the file `fd`, at `path`, as the case `name`
 * does between its writes and its forks. */
static void alter(const char *name, unsigned char *base, int fd, const char *path)
{
    if (!strcmp(name, "read-only")) {
        mprotect(base, PAGES * PAGE, PROT_READ);
    } else if (!strcmp(name, "locked")) {
        if (mlock(base, PAGES * PAGE) != 0) {
            fail(name, "mlock failed");
        }
    } else if (!strcmp(name, "truncated")) {
        if (ftruncate(fd, (off_t)(CUT_FROM * PAGE)) != 0 || !past_end(base)) {
            fail(name, "a page past the file's end did not raise SIGBUS in the child");
        }
        memset(ver + CUT_FROM, UNMAPPED, PAGES - CUT_FROM);
    } else if (!strcmp(name, "removed")) {
        unlink(path);
    } else if (!strcmp(name, "changed")) {
        uint32_t w = word_of(1, BY_PARENT);

        if (pwrite(fd, &w, 4, PAGE) != 4 || pwrite(fd, &w, 4, 2 * PAGE - 4) != 4) {
            fail(name, "the file could not be written");
        }
        ver[1] = BY_PARENT;
    }
}

/** Run the case `name` on a new file of `dir`. */
static void run(const char *name, const char *dir, const char *swap)
{
    int shared = !strcmp(name, "shared") || !strcmp(name, "anonymous");
    int writable = strcmp(name, "read-only") != 0;
    unsigned long step = STEP;
    char path[256];
    unsigned char *base;
    int fd;

    snprintf(path, sizeof(path), "%s/forkfile", dir);
    fd = !strcmp(name, "memfd") ? memfd_create("forkfile", 0)
                                : open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || fill(fd) != 0) {
        fail(name, "the file could not be made");
        return;
    }
    if (!strcmp(name, "anonymous")) {
        base = map(-1, MAP_SHARED | MAP_ANONYMOUS);
        step = 1;
    } else {
        base = map(fd, shared ? MAP_SHARED : MAP_PRIVATE);
    }
    if (!base) {
        fail(name, "the file could not be mapped");
        return;
    }
    if (!strcmp(name, "untouched")) {
        memset(ver, OF_FILE, sizeof(ver));
    } else if (!strcmp(name, "split")) {
        touch(base, PAGES);
        munmap(base + CUT_FROM * PAGE, (CUT_TO - CUT_FROM) * PAGE);
        memset(ver + CUT_FROM, UNMAPPED, CUT_TO - CUT_FROM);
    } else if (!strcmp(name, "out")) {
        if (push_out(base, swap) != 0) {
            fail(name, "the written pages did not all leave memory");
        }
    } else {
        touch(base, !strcmp(name, "read") ? 0 : !strcmp(name, "all") ? 1 : step);
    }
    alter(name, base, fd, path);
    judge(name, base, shared, writable);
    unmap(base);
    close(fd);
    unlink(path);
    if (!strcmp(name, "out") && swapoff(swap) != 0) {
        fail(name, "swapoff failed");
    }
    printf("forkfilemusl: %s: %s: done\n", dir, name);
    fflush(stdout);
}

/** The thread that writes its own pages and reads each back. */
static void *writer(void *arg)
{
    unsigned long n, i;

    for (n = 0; !stopping; n++) {
        i = n % OWN_PAGES;
        if (n >= OWN_PAGES && !holds(arg, i, (int)((n - OWN_PAGES) & 0xFFFFu))) {
            fail("threads", "a write was lost across a fork");
            break;
        }
        put(arg, i, (int)(n & 0xFFFFu));
    }
    return NULL;
}

/** The thread that maps the file `*arg`, writes every STEP-th page, makes the
 * middle read-only, drops the first part's pages, moves the middle where it
 * has room to grow, and unmaps all of it. */
static void *changer(void *arg)
{
    size_t part = (CUT_TO - CUT_FROM) * PAGE;
    unsigned char *p, *moved;
    unsigned long i, bad = 0;

    while (!stopping && !bad) {
        p = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE, *(int *)arg, 0);
        if (p == MAP_FAILED) {
            fail("threads", "the file could not be mapped");
            return NULL;
        }
        for (i = 0; i < PAGES; i += STEP) {
            put(p, i, BY_PARENT);
        }
        mprotect(p + CUT_FROM * PAGE, part, PROT_READ);
        madvise(p, CUT_FROM * PAGE, MADV_DONTNEED);
        moved = mremap(p + CUT_FROM * PAGE, part, 2 * part, MREMAP_MAYMOVE);
        if (moved == MAP_FAILED) {
            fail("threads", "the mapping could not be moved");
            return NULL;
        }
        moved -= CUT_FROM * PAGE; /* where page 0 would be */
        for (i = 0; i < CUT_TO; i++) {
            bad += !holds(i < CUT_FROM ? p : moved, i,
                          i >= CUT_FROM && i % STEP == 0 ? BY_PARENT : OF_FILE);
        }
        munmap(p, CUT_FROM * PAGE);
        munmap(p + CUT_TO * PAGE, (PAGES - CUT_TO) * PAGE);
        munmap(moved + CUT_FROM * PAGE, 2 * part);
    }
    if (bad) {
        fail("threads", "a page moved, dropped or made read-only holds other bytes");
    }
    return NULL;
}

/** Fork beside a thread that writes and one that changes the map. */
static void threads(const char *dir)
{
    unsigned char *own, *still;
    pthread_t a, b;
    char path[256];
    int fd, i, bad = 0;

    snprintf(path, sizeof(path), "%s/forkfile", dir);
    fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || fill(fd) != 0 || !(own = map(fd, MAP_PRIVATE)) ||
        !(still = map(fd, MAP_PRIVATE))) {
        fail("threads", "the file could not be made or mapped");
        return;
    }
    touch(still, STEP);
    stopping = 0;
    if (pthread_create(&a, NULL, writer, own) != 0 || pthread_create(&b, NULL, changer, &fd) != 0) {
        fail("threads", "no thread");
        return;
    }
    for (i = 0; i < LAPS; i++) {
        pid_t pid = fork();

        if (pid == 0) {
            _exit(wrong(still, 0) != 0);
        }
        bad += status_of(pid) != 0;
    }
    stopping = 1;
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    if (bad) {
        fail("threads", "a child read other bytes than its parent has");
    }
    unmap(own);
    unmap(still);
    close(fd);
    unlink(path);
    printf("forkfilemusl: %s: threads: done\n", dir);
}

int main(int argc, char **argv)
{
    static const char *const names[] = {"untouched", "read",   "some",      "all",     "read-only",
                                        "split",     "locked", "truncated", "removed", "changed",
                                        "memfd",     "shared", "anonymous"};
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    size_t i;

    if (argc == 5 && !strcmp(argv[1], "-b")) {
        return ballast(argv[2], strtoul(argv[3], NULL, 16), atol(argv[4]));
    }
    if (argc < 2 || n <= 0) {
        fprintf(stderr, "usage: forkfilemusl DIR [SWAP]\n");
        return 2;
    }
    if (argc > 2) {
        run("out", argv[1], argv[2]);
    }
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        run(names[i], argv[1], NULL);
    }
    threads(argv[1]);
    printf("FORKFILEMUSL %s\n", failures ? "FAIL" : "OK");
    return failures != 0;
}
