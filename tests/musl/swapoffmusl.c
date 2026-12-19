/**
 * swapoffmusl: a manual check of swapoff(2) (rach2/sys/mm/swap.h): that a
 * swapoff with no room for the area's pages fails with ENOMEM, as Linux's
 * does, and loses no page, and that pages forked, faulted, written and freed
 * by exits while swapoff runs all read back as written, with every slot and
 * frame free at the end.
 *
 * Usage: swapoffmusl DEVICE
 *
 * DEVICE is a block device that mkswap(8) has prepared, larger than half the
 * machine's memory, since the ordinary kernel takes no raw write to a disk.
 * The rows, in order:
 *
 * room: a child fills anonymous memory with a pattern for each page until
 * ROOM_SWAPPED_MIB are in swap. Under vm.overcommit_memory 2 swapoff fails
 * with ENOMEM before it reads a page, as Linux's check of the commit limit
 * refuses it: pswpin stays and the area's use does not drop. Under 0 it
 * runs out of frames part way and fails with ENOMEM; the area stays on and
 * takes pages again, and the child reads every page back. With most of the
 * memory unmapped, swapoff then succeeds and the rest reads the same.
 *
 * fork: the parent fills memory until FORK_SWAPPED_MIB are in swap, unmaps
 * every second megabyte so that the rest fits in memory, and forks a writer,
 * which reads every page and writes every eighth with a pattern of its own,
 * over and over; a forker, which forks children that read and write some
 * pages, check them and exit, over and over; and EXITERS children that each
 * exit once swapoff has read back its share of EXIT_STEP pages. Then it
 * calls swapoff, which must succeed while they run, and each of them and the
 * parent check every page.
 *
 * Last, with everything unmapped and every child reaped: SwapTotal and the
 * row are gone, SwapCached is 0, the anonymous pages on the page lists, the
 * reverse map's records, the kernel heap's objects and the free frames are
 * back where they were, and the reverse map has no stale or lost record.
 *
 * It prints SWAPOFFMUSL OK and exits 0 when every check held, or
 * SWAPOFFMUSL FAIL with the reason of each that failed and exits 1. Run it as
 * root on a machine of 128 MiB with no area on, from the debug shell:
 *
 *     exec /musl/swapoffmusl /dev/disk0
 */
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/swap.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE             4096ul
#define CHUNK            (1024ul * 1024ul)
#define PAGES            (CHUNK / PAGE)
#define CHUNKS_MOST      1024ul /* 1 GiB, past any machine this runs on */
#define ROOM_SWAPPED_MIB 48l
#define ROOM_KEPT_MIB    16ul
#define FORK_SWAPPED_MIB 32l
#define EXITERS          8
#define EXIT_STEP        128l /* pages read back between two exiters' exits */
#define FORK_ROUNDS_MOST 100000l
#define OVERCOMMIT       "/proc/sys/vm/overcommit_memory"

/* The end's slack against the start (`end_rows`): kB of anonymous pages,
 * the reverse map's records, bytes of the heap's objects and kB of frames. */
#define ANON_SLACK   256l
#define RECORD_SLACK 64l
#define HEAP_SLACK   65536l
#define FRAME_SLACK  512l

/* The parent's pattern, the writer's and the forker's children's. */
#define SEED_PARENT 0x13579bdfu
#define SEED_WRITER 0x2468ace0u
#define SEED_CHILD  0x0badf00du

/* The failed checks. */
static int failures;

/* The anonymous chunks written, NULL for one unmapped, and how many. */
static unsigned char *chunks[CHUNKS_MOST];
static unsigned long chunk_count;

/* What the parent and the children of the fork row share: a page of shared
 * anonymous memory, which swap does not take. */
struct shared {
    volatile int started;        /* swapoff is about to be called */
    volatile int stop;           /* swapoff returned: check and exit */
    volatile long in_start;      /* pswpin when swapoff was called */
    volatile long writer_passes; /* the writer's passes over every page */
    volatile long forks;         /* the forker's children reaped */
    volatile long forks_during;  /* of them, forked while swapoff ran */
    volatile long exits_during;  /* exiters that exited while it ran */
    volatile long reads_during;  /* pages the writer read while it ran */
};

static struct shared *shared;

/** Record the failed check `what`. */
static void miss(const char *what)
{
    printf("SWAPOFFMUSL FAIL (%s)\n", what);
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

/** A field of /proc/meminfo, in kB. */
static long meminfo(const char *name)
{
    return field("/proc/meminfo", name);
}

/** A field of /proc/vmstat. */
static long vmstat(const char *name)
{
    return field("/proc/vmstat", name);
}

/** The kB of swap in use. */
static long swap_used(void)
{
    return meminfo("SwapTotal") - meminfo("SwapFree");
}

/** The anonymous pages on the page lists, in kB. */
static long anon_listed(void)
{
    return meminfo("Active(anon)") + meminfo("Inactive(anon)");
}

/** The row of /proc/swaps whose name is `path`: its use in kB, or -1. */
static long swaps_used(const char *path)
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
            found = used;
        }
    }
    fclose(f);
    return found;
}

/** Write `value` to /proc/sys/vm/overcommit_memory: 0 or -1. */
static int set_overcommit(int value)
{
    char text[4];
    int fd = open(OVERCOMMIT, O_WRONLY), rc;

    if (fd < 0) {
        return -1;
    }
    snprintf(text, sizeof(text), "%d\n", value);
    rc = write(fd, text, strlen(text)) == (ssize_t)strlen(text) ? 0 : -1;
    close(fd);
    return rc;
}

/** The word `w` of page `page` under the pattern `seed`. */
static uint32_t word(unsigned long page, unsigned long w, uint32_t seed)
{
    return (uint32_t)(page * 2654435761ul) ^ (uint32_t)(w * 40503ul) ^ seed;
}

/** Write page `page`, at `p`, with the pattern `seed`. */
static void fill_page(uint32_t *p, unsigned long page, uint32_t seed)
{
    unsigned long w;

    for (w = 0; w < PAGE / 4; w++) {
        p[w] = word(page, w, seed);
    }
}

/** Whether page `page`, at `p`, holds the pattern `seed`. */
static int page_holds(const uint32_t *p, unsigned long page, uint32_t seed)
{
    unsigned long w;

    for (w = 0; w < PAGE / 4; w++) {
        if (p[w] != word(page, w, seed)) {
            return 0;
        }
    }
    return 1;
}

/** The address of page `page` of the chunks. */
static uint32_t *page_at(unsigned long page)
{
    return (uint32_t *)(chunks[page / PAGES] + (page % PAGES) * PAGE);
}

/** The seed page `page` holds for the writer, which wrote every eighth. */
static uint32_t writer_seed(unsigned long page)
{
    return page % 8 == 3 ? SEED_WRITER : SEED_PARENT;
}

/** The first page of the chunks still mapped that does not hold its seed,
 * the parent's or with `writer` the writer's, or -1. */
static long first_wrong(int writer)
{
    unsigned long c, i;

    for (c = 0; c < chunk_count; c++) {
        if (!chunks[c]) {
            continue;
        }
        for (i = 0; i < PAGES; i++) {
            unsigned long page = c * PAGES + i;

            if (!page_holds(page_at(page), page, writer ? writer_seed(page) : SEED_PARENT)) {
                return (long)page;
            }
        }
    }
    return -1;
}

/** Print the counts of swap and memory after `what`. */
static void progress(const char *what)
{
    printf("swapoffmusl: %s: pswpout %ld, pswpin %ld, SwapFree %ld kB of %ld, SwapCached %ld kB, "
           "MemFree %ld kB, anon %ld kB, Committed_AS %ld kB of %ld\n",
           what, vmstat("pswpout"), vmstat("pswpin"), meminfo("SwapFree"), meminfo("SwapTotal"),
           meminfo("SwapCached"), meminfo("MemFree"), anon_listed(), meminfo("Committed_AS"),
           meminfo("CommitLimit"));
    fflush(stdout);
}

/** Print where the memory is after `what`: free, the caches, the heap and
 * the reverse map's records. */
static void where(const char *what)
{
    printf("swapoffmusl: %s: MemFree %ld kB, MemAvailable %ld kB, Buffers %ld kB, Cached %ld kB, "
           "KReclaimable %ld kB, Slab %ld kB, HeapPages %ld, HeapUsed %ld, RmapRecords %ld, "
           "anon %ld kB, Unevictable %ld kB\n",
           what, meminfo("MemFree"), meminfo("MemAvailable"), meminfo("Buffers"), meminfo("Cached"),
           meminfo("KReclaimable"), meminfo("Slab"), meminfo("HeapPages"), meminfo("HeapUsed"),
           meminfo("RmapRecords"), anon_listed(), meminfo("Unevictable"));
    fflush(stdout);
}

/** Unmap every chunk and forget them. */
static void unmap_all(void)
{
    while (chunk_count > 0) {
        chunk_count--;
        if (chunks[chunk_count]) {
            munmap(chunks[chunk_count], CHUNK);
            chunks[chunk_count] = NULL;
        }
    }
}

/** Write chunks with the parent's pattern until `mib` MiB are in swap, or
 * memory and the area's three quarters are spent: 0, or -1 with the reason
 * missed. */
static int fill(long mib)
{
    long most_kb = meminfo("MemTotal") + meminfo("SwapTotal") * 3 / 4;
    char why[160];

    while (chunk_count < CHUNKS_MOST && (long)chunk_count * 1024l < most_kb &&
           swap_used() < mib * 1024l) {
        unsigned char *p =
            mmap(NULL, CHUNK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        unsigned long i;

        if (p == MAP_FAILED) {
            break;
        }
        chunks[chunk_count] = p;
        for (i = 0; i < PAGES; i++) {
            fill_page((uint32_t *)(p + i * PAGE), chunk_count * PAGES + i, SEED_PARENT);
        }
        chunk_count++;
    }
    printf("swapoffmusl: wrote %lu MiB, %ld kB in swap\n", chunk_count, swap_used());
    fflush(stdout);
    if (swap_used() < mib * 1024l) {
        snprintf(why, sizeof(why), "%lu MiB written put %ld kB in swap, not %ld MiB", chunk_count,
                 swap_used(), mib);
        miss(why);
        return -1;
    }
    return 0;
}

/** Read one byte from `fd`: the byte, or -1 at its end or on an error. */
static int read_byte(int fd)
{
    unsigned char b;

    return read(fd, &b, 1) == 1 ? b : -1;
}

/** Write the byte `b` to `fd`. */
static void write_byte(int fd, int b)
{
    unsigned char c = (unsigned char)b;

    (void)!write(fd, &c, 1);
}

/** Reap `pid` and give its exit status, or -1 when it did not exit. */
static int reap(pid_t pid)
{
    int status = 0;

    if (waitpid(pid, &status, 0) != pid) {
        return -1;
    }
    if (WIFSIGNALED(status)) {
        printf("swapoffmusl: child %d: signal %d\n", (int)pid, WTERMSIG(status));
        fflush(stdout);
        return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/**
 * The holder of the room row: fill, say 'F' or 'f' on `out`, then answer
 * each 'C' read on `in` with 'C' when every page holds its pattern or 'c',
 * each 'U' by unmapping all but ROOM_KEPT_MIB and 'U', and exit at the end of
 * `in`.
 */
static void holder(int in, int out)
{
    int cmd;

    write_byte(out, fill(ROOM_SWAPPED_MIB) == 0 ? 'F' : 'f');
    while ((cmd = read_byte(in)) >= 0) {
        if (cmd == 'C') {
            long wrong = first_wrong(0);

            if (wrong >= 0) {
                printf("swapoffmusl: holder: page %ld lost its pattern\n", wrong);
                fflush(stdout);
            }
            write_byte(out, wrong < 0 ? 'C' : 'c');
        } else if (cmd == 'U') {
            unsigned long c;

            for (c = ROOM_KEPT_MIB; c < chunk_count; c++) {
                munmap(chunks[c], CHUNK);
                chunks[c] = NULL;
            }
            write_byte(out, 'U');
        }
    }
    _exit(0);
}

/** Ask the holder, by `to` and `from`, for `cmd`: whether it answered `cmd`.
 */
static int ask(int to, int from, int cmd)
{
    write_byte(to, cmd);
    return read_byte(from) == cmd;
}

/** Under vm.overcommit_memory 2, swapoff of `path` must fail with ENOMEM
 * before it reads a page back, as Linux's check of the commit limit refuses
 * it; overcommit is 0 again on return. */
static void refused_by_commit(const char *path)
{
    long in0 = vmstat("pswpin"), used0 = swaps_used(path);
    char why[200];

    if (set_overcommit(2) != 0) {
        miss("vm.overcommit_memory could not be set to 2");
        return;
    }
    errno = 0;
    if (swapoff(path) == 0 || errno != ENOMEM) {
        snprintf(why, sizeof(why), "swapoff under overcommit 2 gave errno %d, not ENOMEM", errno);
        miss(why);
    }
    set_overcommit(0);
    /* kswapd may still be writing the fill's tail out, so the use may grow;
     * a page read back would lower it. */
    if (vmstat("pswpin") != in0 || swaps_used(path) < used0) {
        snprintf(why, sizeof(why),
                 "the refused swapoff read pages back: pswpin %ld to %ld, the row's use %ld kB "
                 "to %ld",
                 in0, vmstat("pswpin"), used0, swaps_used(path));
        miss(why);
    }
    progress("after the refusal");
}

/** With overcommit 0 and the holder's pages past memory, swapoff of `path`
 * must run out of frames part way and fail with ENOMEM, leaving the area on,
 * SwapTotal at `total0` and the area taking pages again, while the holder,
 * asked through `to` and `from`, reads every page back as written. Returns
 * 0 when swapoff succeeded, which leaves nothing more to try. */
static int failed_for_room(const char *path, long total0, int to, int from)
{
    long in0 = vmstat("pswpin"), out0, used1;
    char why[200];

    errno = 0;
    if (swapoff(path) == 0 || errno != ENOMEM) {
        snprintf(why, sizeof(why), "swapoff with no room gave errno %d, not ENOMEM", errno);
        miss(why);
        if (errno == 0) {
            return 0;
        }
    }
    progress("after the failed swapoff");
    used1 = swaps_used(path);
    if (used1 < 0 || meminfo("SwapTotal") != total0) {
        snprintf(why, sizeof(why), "after the failed swapoff: row %ld, SwapTotal %ld, not %ld",
                 used1, meminfo("SwapTotal"), total0);
        miss(why);
    }
    if (vmstat("pswpin") <= in0) {
        miss("the failed swapoff read nothing back");
    }
    if (swapon(path, 0) == 0 || errno != EBUSY) {
        miss("a swapon of the area after the failed swapoff was not refused with EBUSY");
    }
    out0 = vmstat("pswpout");
    if (!ask(to, from, 'C')) {
        miss("the holder's pages after the failed swapoff");
    }
    progress("after the holder's check");
    if (vmstat("pswpout") <= out0) {
        miss("the area took no page after the failed swapoff");
    }
    return 1;
}

/** The room row on the area at `path`: a holder fills memory until
 * ROOM_SWAPPED_MIB are in swap, swapoff is refused under overcommit 2 and
 * fails for room under 0, and succeeds once the holder keeps ROOM_KEPT_MIB. */
static void room_row(const char *path)
{
    int down[2], up[2];
    long total0;
    pid_t pid;
    char why[200];

    printf("swapoffmusl: room\n");
    fflush(stdout);
    if (swapon(path, 0) != 0) {
        snprintf(why, sizeof(why), "swapon %s: errno %d", path, errno);
        miss(why);
        return;
    }
    total0 = meminfo("SwapTotal");
    if (pipe(down) != 0 || pipe(up) != 0) {
        miss("pipe");
        return;
    }
    pid = fork();
    if (pid == 0) {
        close(down[1]);
        close(up[0]);
        holder(down[0], up[1]);
    }
    close(down[0]);
    close(up[1]);
    if (pid < 0 || read_byte(up[0]) != 'F') {
        miss("the holder did not fill memory");
        goto out;
    }
    progress("filled");
    refused_by_commit(path);
    if (!failed_for_room(path, total0, down[1], up[0])) {
        goto out;
    }
    if (!ask(down[1], up[0], 'U')) {
        miss("the holder did not unmap");
    }
    progress("before swapoff");
    if (swapoff(path) != 0) {
        snprintf(why, sizeof(why), "swapoff with room: errno %d", errno);
        miss(why);
    }
    progress("after swapoff");
    if (!ask(down[1], up[0], 'C')) {
        miss("the holder's pages after swapoff");
    }
out:
    close(down[1]);
    if (pid > 0 && reap(pid) != 0) {
        miss("the holder did not exit cleanly");
    }
    close(up[0]);
    if (swaps_used(path) >= 0) {
        swapoff(path);
    }
}

/** The writer of the fork row: read every page and write every eighth with
 * its seed, over and over until the stop, then check every page. */
static void writer(void)
{
    unsigned long c, i;
    long wrong;

    for (;;) {
        int during = shared->started && !shared->stop;

        for (c = 0; c < chunk_count; c++) {
            if (!chunks[c]) {
                continue;
            }
            for (i = 0; i < PAGES; i++) {
                unsigned long page = c * PAGES + i;
                uint32_t *p = page_at(page);
                uint32_t seed = shared->writer_passes > 0 ? writer_seed(page) : SEED_PARENT;

                if (!page_holds(p, page, seed)) {
                    printf("swapoffmusl: writer: page %lu lost its pattern on pass %ld\n", page,
                           shared->writer_passes);
                    fflush(stdout);
                    _exit(2);
                }
                if (page % 8 == 3) {
                    fill_page(p, page, SEED_WRITER);
                }
                if (during) {
                    shared->reads_during++;
                }
            }
        }
        shared->writer_passes++;
        if (shared->stop) {
            break;
        }
    }
    wrong = first_wrong(1);
    if (wrong >= 0) {
        printf("swapoffmusl: writer: page %ld lost its pattern at the end\n", wrong);
        fflush(stdout);
        _exit(3);
    }
    _exit(0);
}

/** A child of the forker, the `round`th: check the pages of one chunk in
 * every five from its own place, write a page in each, check them again and
 * exit. */
static void forked_child(long round)
{
    unsigned long c, i, page;

    for (c = (unsigned long)round % 5; c < chunk_count; c += 5) {
        if (!chunks[c]) {
            continue;
        }
        for (i = 0; i < PAGES; i++) {
            page = c * PAGES + i;
            if (!page_holds(page_at(page), page, SEED_PARENT)) {
                printf("swapoffmusl: forked child %ld: page %lu lost its pattern\n", round, page);
                fflush(stdout);
                _exit(2);
            }
        }
        page = c * PAGES + (unsigned long)round % PAGES;
        fill_page(page_at(page), page, SEED_CHILD);
        if (!page_holds(page_at(page), page, SEED_CHILD)) {
            _exit(3);
        }
    }
    _exit(0);
}

/** The forker of the fork row: fork children that check pages and exit,
 * until the stop, then check every page. */
static void forker(void)
{
    long round;

    for (round = 0; round < FORK_ROUNDS_MOST && !shared->stop; round++) {
        int during = shared->started && !shared->stop;
        pid_t pid = fork();

        if (pid == 0) {
            forked_child(round);
        }
        if (pid < 0) {
            printf("swapoffmusl: forker: fork: errno %d\n", errno);
            fflush(stdout);
            _exit(4);
        }
        if (reap(pid) != 0) {
            printf("swapoffmusl: forker: child %ld failed\n", round);
            fflush(stdout);
            _exit(2);
        }
        shared->forks++;
        if (during && !shared->stop) {
            shared->forks_during++;
        }
    }
    _exit(first_wrong(0) >= 0 ? 3 : 0);
}

/** The `n`th exiter of the fork row: wait until swapoff has read back
 * `n` times EXIT_STEP pages, or returned, check the pages of every
 * EXITERS-th chunk from its own, and exit. */
static void exiter(int n)
{
    unsigned long c, i;

    while (!shared->started) {
        sched_yield();
    }
    while (!shared->stop && vmstat("pswpin") < shared->in_start + EXIT_STEP * n) {
        sched_yield();
    }
    for (c = (unsigned long)n; c < chunk_count; c += EXITERS) {
        if (!chunks[c]) {
            continue;
        }
        for (i = 0; i < PAGES; i++) {
            unsigned long page = c * PAGES + i;

            if (!page_holds(page_at(page), page, SEED_PARENT)) {
                printf("swapoffmusl: exiter %d: page %lu lost its pattern\n", n, page);
                fflush(stdout);
                _exit(2);
            }
        }
    }
    if (!shared->stop) {
        __sync_fetch_and_add(&shared->exits_during, 1);
    }
    _exit(0);
}

/** The fork row on the area at `path`. */
static void fork_row(const char *path)
{
    pid_t pids[2 + EXITERS];
    long in0, wrong, reads0, used;
    int n = 0, k, rc;
    unsigned long c;
    char why[200];

    printf("swapoffmusl: fork\n");
    fflush(stdout);
    if (swapon(path, 0) != 0) {
        snprintf(why, sizeof(why), "swapon %s: errno %d", path, errno);
        miss(why);
        return;
    }
    if (fill(FORK_SWAPPED_MIB) != 0) {
        unmap_all();
        swapoff(path);
        return;
    }
    for (c = 1; c < chunk_count; c += 2) {
        munmap(chunks[c], CHUNK);
        chunks[c] = NULL;
    }
    progress("filled, every second MiB unmapped");
    used = swap_used();
    shared->started = 0;
    shared->stop = 0;
    pids[n] = fork();
    if (pids[n] == 0) {
        writer();
    }
    n++;
    pids[n] = fork();
    if (pids[n] == 0) {
        forker();
    }
    n++;
    for (k = 0; k < EXITERS; k++) {
        pids[n] = fork();
        if (pids[n] == 0) {
            exiter(k);
        }
        n++;
    }
    while (shared->writer_passes == 0 && shared->forks == 0) {
        sched_yield();
    }
    in0 = vmstat("pswpin");
    reads0 = shared->reads_during;
    shared->in_start = in0;
    shared->started = 1;
    rc = swapoff(path);
    shared->stop = 1;
    if (rc != 0) {
        snprintf(why, sizeof(why), "swapoff while children forked and faulted: errno %d", errno);
        miss(why);
    }
    progress("after swapoff");
    printf("swapoffmusl: while swapoff ran: %ld kB in swap at its start, %ld pages read back, "
           "%ld pages the writer read, %ld forks, %ld exits\n",
           used, vmstat("pswpin") - in0, shared->reads_during - reads0, shared->forks_during,
           shared->exits_during);
    fflush(stdout);
    for (k = 0; k < n; k++) {
        if (pids[k] < 0 || reap(pids[k]) != 0) {
            snprintf(why, sizeof(why), "the %s %d failed its checks",
                     k == 0 ? "writer" : (k == 1 ? "forker" : "exiter"), k < 2 ? 0 : k - 2);
            miss(why);
        }
    }
    if (shared->forks_during == 0 && shared->exits_during == 0 && shared->reads_during == reads0) {
        miss("no child forked, exited or read a page while swapoff ran");
    }
    wrong = first_wrong(0);
    if (wrong >= 0) {
        snprintf(why, sizeof(why), "the parent's page %ld lost its pattern", wrong);
        miss(why);
    }
    unmap_all();
    if (rc != 0) {
        swapoff(path);
    }
}

/* What the end is held to, from the start: the anonymous pages on the
 * page lists, in kB; the reverse map's records; the free frames and the
 * kernel heap's pages together, in kB, since the heap keeps the pages it
 * grew to for its next objects; and the heap's bytes in use. */
struct held {
    long anon;
    long records;
    long frames;
    long heap_used;
};

/** Read what `struct held` names into `h`. */
static void held_now(struct held *h)
{
    h->anon = anon_listed();
    h->records = meminfo("RmapRecords");
    h->frames = meminfo("MemFree") + meminfo("Slab");
    h->heap_used = meminfo("HeapUsed");
}

/** The machine's memory after a swapon and a swapoff of `path` with nothing
 * on it, which leave the swap cache's tables made, into `h`. */
static void baseline(const char *path, struct held *h)
{
    if (swapon(path, 0) != 0 || swapoff(path) != 0) {
        miss("a swapon and a swapoff of the empty area");
    }
    held_now(h);
}

/**
 * Check that every slot and frame is free again at the end, against `h0`
 * from the start: no area, no frame in the swap cache, the anonymous pages
 * and the reverse map's records back, the heap's objects back to within
 * HEAP_SLACK bytes, and the frames back to within FRAME_SLACK kB, which the
 * page tables this process still holds for its unmapped chunks take until
 * it exits.
 */
static void end_rows(const char *path, const struct held *h0)
{
    struct held h1;
    char why[240];

    held_now(&h1);
    if (swaps_used(path) >= 0 || meminfo("SwapTotal") != 0 || meminfo("SwapCached") != 0) {
        snprintf(why, sizeof(why), "at the end: row %ld, SwapTotal %ld, SwapCached %ld",
                 swaps_used(path), meminfo("SwapTotal"), meminfo("SwapCached"));
        miss(why);
    }
    if (h1.anon > h0->anon + ANON_SLACK || h1.records > h0->records + RECORD_SLACK ||
        h1.heap_used > h0->heap_used + HEAP_SLACK || h1.frames < h0->frames - FRAME_SLACK) {
        snprintf(why, sizeof(why),
                 "frames not back: anon %ld kB, records %ld, heap %ld bytes, free and heap %ld "
                 "kB; at the start %ld, %ld, %ld, %ld",
                 h1.anon, h1.records, h1.heap_used, h1.frames, h0->anon, h0->records, h0->heap_used,
                 h0->frames);
        miss(why);
    }
    if (meminfo("RmapStale") != 0 || meminfo("RmapLost") != 0) {
        miss("the reverse map has stale or lost records");
    }
}

int main(int argc, char **argv)
{
    struct held h0;

    if (argc < 2) {
        fprintf(stderr, "usage: swapoffmusl DEVICE\n");
        return 2;
    }
    if (meminfo("SwapTotal") != 0) {
        fprintf(stderr, "swapoffmusl: an area is on already\n");
        return 2;
    }
    shared = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED) {
        fprintf(stderr, "swapoffmusl: mmap: errno %d\n", errno);
        return 2;
    }
    memset(shared, 0, sizeof(*shared));
    baseline(argv[1], &h0);
    progress("start");
    where("start");
    room_row(argv[1]);
    fork_row(argv[1]);
    progress("end");
    where("end");
    end_rows(argv[1], &h0);
    if (failures != 0) {
        return 1;
    }
    printf("SWAPOFFMUSL OK\n");
    return 0;
}
