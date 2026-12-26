/**
 * wsetmusl: a manual check of the reclaim of an ext2 file's mapped pages and
 * of the refault history (rach2/sys/mm/lru.h, filemap.c): a shared mapping
 * of a file larger than the machine's memory, read again and again beside a
 * small shared mapping touched all the while, gives its frames back, while
 * the small one stays in memory, and the refaults counted in /proc/vmstat
 * are the large file's.
 *
 * Usage: wsetmusl EXT2DEVICE
 *
 * EXT2DEVICE is an ext2 volume of 4 KiB blocks with room for a file a
 * quarter larger than the machine's memory and a small one, which the check
 * mounts on /tmp/wsetmusl.mnt. In order:
 *
 * * Both files are written with a pattern for each page, the large one
 *   mapped shared to read through a descriptor open for writing, and its
 *   first quarter mapped private too, the small one mapped shared to read
 *   and write.
 * * Three passes read every page of the large file, and between each 256
 *   of its pages every page of the small one; the second pass rewrites a
 *   page of the large file with write(2) every 1024 pages, half the file
 *   ahead of the reader, and stores into a page of the small mapping at
 *   each of its turns. Every page read holds its pattern. The first pass
 *   counts no refault; each later one counts refaults of the large file,
 *   none of them near enough to join an active list; the small file stays
 *   resident (mincore) and touched alone refaults nothing; the large one
 *   is not resident whole.
 * * The small file's stores read back through pread(2).
 * * A forked child reads the large file through the private mapping and
 *   writes some of its pages there, which the file does not see, while the
 *   parent touches the small file.
 * * The large file is cut to half: its mapping raises SIGBUS past the end
 *   and reads the rest; grown again, the second half reads as zeros.
 * * Half the large mapping is unmapped and mapped again, and reads its
 *   pages.
 * * A file as large, open only to read and mapped private to read alone,
 *   whose pages are the file page cache's own frames, is read twice: the
 *   second pass counts refaults of it too.
 * * The reverse map has no stale or lost record.
 *
 * It prints WSETMUSL OK and exits 0 when every check held, or WSETMUSL FAIL
 * with the reason of each that failed and exits 1. Run it as root on a
 * machine of 128 MiB, from the debug shell or a console:
 *
 *     exec /musl/wsetmusl /dev/disk1
 */
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE        4096ul
#define SMALL_PAGES 2048ul /* 8 MiB */
#define TOUCH_EVERY 256ul  /* large pages between two touches of the small file */
#define WRITE_EVERY 1024ul /* large pages between two write(2)s in pass 2 */
#define PASSES      3
#define MOUNT_DIR   "/tmp/wsetmusl.mnt"
#define BIG_FILE    MOUNT_DIR "/big"
#define SMALL_FILE  MOUNT_DIR "/small"
#define READ_FILE   MOUNT_DIR "/read"
#define SEED_BIG    0x0B16F11Eu
#define SEED_SMALL  0x5A11F11Eu
#define SEED_ZERO   0u /* a page past a cut, which reads as zeros */

/* The failed checks. */
static int failures;

/* The large file's pages, the pages of its private mapping, and the seed
 * each holds now. */
static unsigned long big_pages, private_pages;
static uint32_t *big_seed;

/* The small file's seed for each page. */
static uint32_t small_seed[SMALL_PAGES];

/* The mappings. */
static unsigned char *big, *big_private, *small;
static int big_fd, small_fd;

/* Where a SIGBUS returns to. */
static sigjmp_buf bus_jump;

/** Record the failed check `what`. */
static void miss(const char *what)
{
    printf("WSETMUSL FAIL (%s)\n", what);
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

/** The counter `name` of /proc/vmstat. */
static long vmstat(const char *name)
{
    return field("/proc/vmstat", name);
}

/** The word `w` of page `page` under the pattern `seed`; 0 for SEED_ZERO. */
static uint32_t word(unsigned long page, unsigned long w, uint32_t seed)
{
    if (seed == SEED_ZERO) {
        return 0;
    }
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
static int page_holds(const volatile uint32_t *p, unsigned long page, uint32_t seed)
{
    unsigned long w;

    for (w = 0; w < PAGE / 4; w += 61) {
        if (p[w] != word(page, w, seed)) {
            return 0;
        }
    }
    return p[PAGE / 4 - 1] == word(page, PAGE / 4 - 1, seed);
}

/** Write `pages` pages of pattern `seed` to the new file `path`: its
 * descriptor, open to read and write, or -1. */
static int make_file(const char *path, unsigned long pages, uint32_t seed)
{
    static uint32_t buf[64 * PAGE / 4];
    unsigned long page, i, n;
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);

    if (fd < 0) {
        return -1;
    }
    for (page = 0; page < pages; page += n) {
        n = pages - page < 64 ? pages - page : 64;
        for (i = 0; i < n; i++) {
            fill_page(buf + i * (PAGE / 4), page + i, seed);
        }
        if (write(fd, buf, n * PAGE) != (ssize_t)(n * PAGE)) {
            close(fd);
            return -1;
        }
    }
    if (fsync(fd) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/** Read every page of the small mapping, storing into page `store` the
 * pattern `seed` first when `store` is a page: 0, or the pages that held
 * the wrong pattern. */
static unsigned long touch_small(unsigned long store, uint32_t seed)
{
    unsigned long page, bad = 0;

    if (store < SMALL_PAGES) {
        fill_page((uint32_t *)(small + store * PAGE), store, seed);
        small_seed[store] = seed;
    }
    for (page = 0; page < SMALL_PAGES; page++) {
        bad += !page_holds((const uint32_t *)(small + page * PAGE), page, small_seed[page]);
    }
    return bad;
}

/** The resident pages of the `pages` pages at `p` (mincore), or -1. */
static long resident(void *p, unsigned long pages)
{
    static unsigned char vec[1u << 16];
    unsigned long at, i, part;
    long n = 0;

    for (at = 0; at < pages; at += part) {
        part = pages - at < sizeof(vec) ? pages - at : sizeof(vec);
        if (mincore((char *)p + at * PAGE, part * PAGE, vec) != 0) {
            return -1;
        }
        for (i = 0; i < part; i++) {
            n += vec[i] & 1;
        }
    }
    return n;
}

/** One pass over the large mapping, with the small file touched between
 * each TOUCH_EVERY pages; with `writes`, a write(2) of a new pattern half
 * the file ahead every WRITE_EVERY pages and a store into the small file
 * at each touch. The pages that held the wrong pattern. */
static unsigned long pass(int writes, unsigned int round)
{
    unsigned long page, bad = 0, small_bad = 0, stores = 0;
    static uint32_t buf[PAGE / 4];

    for (page = 0; page < big_pages; page++) {
        if (!page_holds((const uint32_t *)(big + page * PAGE), page, big_seed[page])) {
            if (bad++ < 4) {
                printf("wsetmusl: pass %u: large page %lu: wrong pattern\n", round, page);
            }
        }
        if (writes && page % WRITE_EVERY == 0) {
            unsigned long ahead = (page + big_pages / 2) % big_pages;
            uint32_t seed = SEED_BIG ^ (0x100u * round) ^ (uint32_t)page;

            fill_page(buf, ahead, seed);
            if (pwrite(big_fd, buf, PAGE, (off_t)(ahead * PAGE)) != (ssize_t)PAGE) {
                miss("a write(2) into the large file failed");
            } else {
                big_seed[ahead] = seed;
            }
        }
        if (page % TOUCH_EVERY == 0) {
            unsigned long store = writes ? (stores++ * 37ul) % SMALL_PAGES : SMALL_PAGES;

            small_bad += touch_small(store, SEED_SMALL ^ (uint32_t)(page + 1));
        }
    }
    if (small_bad) {
        printf("wsetmusl: pass %u: %lu small pages wrong\n", round, small_bad);
    }
    return bad + small_bad;
}

/** The SIGBUS handler: back to `bus_jump`. */
static void on_bus(int sig)
{
    (void)sig;
    siglongjmp(bus_jump, 1);
}

/** Whether a read of `p` raises SIGBUS. */
static int bus_at(const volatile unsigned char *p)
{
    struct sigaction sa, old;
    int hit = 0;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_bus;
    sigaction(SIGBUS, &sa, &old);
    if (sigsetjmp(bus_jump, 1) == 0) {
        (void)*p;
    } else {
        hit = 1;
    }
    sigaction(SIGBUS, &old, NULL);
    return hit;
}

/** The streaming passes and their checks. */
static void check_passes(void)
{
    long refaults[PASSES + 1], activates[PASSES + 1], small_res, big_res, before, after;
    unsigned int round;

    if (touch_small(SMALL_PAGES, 0) != 0) {
        miss("the small file did not read its pattern");
    }
    refaults[0] = vmstat("workingset_refault_file");
    activates[0] = vmstat("workingset_activate_file");
    if (refaults[0] < 0 || activates[0] < 0) {
        miss("/proc/vmstat has no workingset_refault_file or workingset_activate_file");
        return;
    }
    for (round = 1; round <= PASSES; round++) {
        if (pass(round == 2, round) != 0) {
            miss("a page read through a mapping held the wrong pattern");
        }
        refaults[round] = vmstat("workingset_refault_file");
        activates[round] = vmstat("workingset_activate_file");
        printf("wsetmusl: pass %u: refaults +%ld, activated +%ld, pgsteal_file %ld\n", round,
               refaults[round] - refaults[round - 1], activates[round] - activates[round - 1],
               vmstat("pgsteal_file"));
    }
    if (refaults[1] - refaults[0] > (long)(big_pages / 64)) {
        miss("the first pass counted refaults");
    }
    if (refaults[PASSES] - refaults[1] < (long)(big_pages / 4)) {
        miss("the later passes counted too few refaults of the large file");
    }
    if (activates[PASSES] - activates[1] > (refaults[PASSES] - refaults[1]) / 4) {
        miss("refaults of a file larger than memory joined the active list");
    }
    small_res = resident(small, SMALL_PAGES);
    big_res = resident(big, big_pages);
    printf("wsetmusl: resident: small %ld of %lu, large %ld of %lu\n", small_res, SMALL_PAGES,
           big_res, big_pages);
    if (small_res < (long)(SMALL_PAGES * 9 / 10)) {
        miss("the small file did not stay resident");
    }
    if (big_res < 0 || big_res >= (long)big_pages) {
        miss("the large file gave no frame back");
    }
    before = vmstat("workingset_refault_file");
    for (round = 0; round < 4; round++) {
        (void)touch_small(SMALL_PAGES, 0);
    }
    after = vmstat("workingset_refault_file");
    if (after - before > (long)(SMALL_PAGES / 50)) {
        miss("the small file touched alone refaulted");
    }
}

/** Whether the small file's stores read back through pread(2). */
static void check_small_stores(void)
{
    static uint32_t buf[PAGE / 4];
    unsigned long page;

    for (page = 0; page < SMALL_PAGES; page++) {
        if (pread(small_fd, buf, PAGE, (off_t)(page * PAGE)) != (ssize_t)PAGE ||
            !page_holds(buf, page, small_seed[page])) {
            miss("a store into the small mapping did not read back through pread");
            return;
        }
    }
}

/** A child reads the large file through the private mapping and writes
 * every 64th page there, while the parent touches the small file. */
static void check_fork(void)
{
    unsigned long page;
    int status, i;
    pid_t pid = fork();

    if (pid < 0) {
        miss("fork failed");
        return;
    }
    if (pid == 0) {
        unsigned long bad = 0;
        static uint32_t buf[PAGE / 4];

        for (page = 0; page < private_pages; page++) {
            uint32_t *p = (uint32_t *)(big_private + page * PAGE);

            bad += !page_holds(p, page, big_seed[page]);
            if (page % 64 == 0) {
                fill_page(p, page, 0xC0FFEEu);
            }
        }
        for (page = 0; page < private_pages; page += 64) {
            bad += !page_holds((uint32_t *)(big_private + page * PAGE), page, 0xC0FFEEu);
            bad += pread(big_fd, buf, PAGE, (off_t)(page * PAGE)) != (ssize_t)PAGE ||
                   !page_holds(buf, page, big_seed[page]);
        }
        _exit(bad ? 3 : 0);
    }
    for (i = 0; i < 16; i++) {
        if (touch_small(SMALL_PAGES, 0) != 0) {
            miss("the small file read wrong beside the child");
            break;
        }
    }
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        miss("the child read the large file wrong through its private mapping");
    }
}

/** The large file cut to half and grown again; then half its mapping
 * unmapped and mapped again. */
static void check_cut_and_remap(void)
{
    unsigned long half = big_pages / 2, page;
    unsigned char *again;

    if (ftruncate(big_fd, (off_t)(half * PAGE)) != 0) {
        miss("ftruncate to half failed");
        return;
    }
    if (!bus_at(big + (half + 1) * PAGE)) {
        miss("a read past the cut raised no SIGBUS");
    }
    if (!page_holds((const uint32_t *)(big + (half - 1) * PAGE), half - 1, big_seed[half - 1])) {
        miss("the page before the cut read wrong");
    }
    if (ftruncate(big_fd, (off_t)(big_pages * PAGE)) != 0) {
        miss("ftruncate back to the whole size failed");
        return;
    }
    for (page = half; page < big_pages; page++) {
        big_seed[page] = SEED_ZERO;
    }
    if (pass(0, PASSES + 1) != 0) {
        miss("a page read wrong after the cut and the growth");
    }
    if (munmap(big + half * PAGE, (big_pages - half) * PAGE) != 0) {
        miss("munmap of half the large mapping failed");
        return;
    }
    again = mmap(big + half * PAGE, (big_pages - half) * PAGE, PROT_READ, MAP_SHARED | MAP_FIXED,
                 big_fd, (off_t)(half * PAGE));
    if (again != big + half * PAGE) {
        miss("the large file's second half did not map again");
        return;
    }
    for (page = 0; page < big_pages; page += 7) {
        if (!page_holds((const uint32_t *)(big + page * PAGE), page, big_seed[page])) {
            miss("a page read wrong after the unmap and the map again");
            return;
        }
    }
}

/** A file as large as the large one, mapped private to read through a
 * descriptor open only to read, read twice: the second pass counts
 * refaults. */
static void check_read_only(void)
{
    unsigned long page, bad = 0;
    unsigned char *p;
    long before, after;
    unsigned int round;
    int fd = make_file(READ_FILE, big_pages, SEED_BIG);

    if (fd < 0) {
        miss("the read-only file could not be written");
        return;
    }
    close(fd);
    fd = open(READ_FILE, O_RDONLY);
    p = fd < 0 ? MAP_FAILED : mmap(NULL, big_pages * PAGE, PROT_READ, MAP_PRIVATE, fd, 0);
    if (p == MAP_FAILED) {
        miss("the read-only file did not map");
    } else {
        before = vmstat("workingset_refault_file");
        for (round = 0; round < 2; round++) {
            for (page = 0; page < big_pages; page++) {
                bad += !page_holds((const uint32_t *)(p + page * PAGE), page, SEED_BIG);
            }
            if (round == 0) {
                before = vmstat("workingset_refault_file");
            }
        }
        after = vmstat("workingset_refault_file");
        printf("wsetmusl: read-only file: refaults +%ld\n", after - before);
        if (bad) {
            miss("a page of the read-only file read wrong");
        }
        if (after - before < (long)(big_pages / 8)) {
            miss("the read-only file counted too few refaults");
        }
        munmap(p, big_pages * PAGE);
    }
    if (fd >= 0) {
        close(fd);
    }
    unlink(READ_FILE);
}

int main(int argc, char **argv)
{
    long mem_kb = field("/proc/meminfo", "MemTotal");
    unsigned long page;

    if (argc != 2) {
        fprintf(stderr, "usage: wsetmusl EXT2DEVICE\n");
        return 2;
    }
    if (mem_kb <= 0) {
        miss("no MemTotal in /proc/meminfo");
        return 1;
    }
    big_pages = (unsigned long)mem_kb / 4ul * 5ul / 4ul;
    private_pages = big_pages / 4;
    big_seed = malloc(big_pages * sizeof(*big_seed));
    if (!big_seed) {
        miss("no memory for the seeds");
        return 1;
    }
    for (page = 0; page < big_pages; page++) {
        big_seed[page] = SEED_BIG;
    }
    for (page = 0; page < SMALL_PAGES; page++) {
        small_seed[page] = SEED_SMALL;
    }
    (void)mkdir(MOUNT_DIR, 0700);
    if (mount(argv[1], MOUNT_DIR, "ext2", 0, NULL) != 0) {
        printf("wsetmusl: mount %s: %s\n", argv[1], strerror(errno));
        miss("the ext2 volume did not mount");
        return 1;
    }
    big_fd = make_file(BIG_FILE, big_pages, SEED_BIG);
    small_fd = make_file(SMALL_FILE, SMALL_PAGES, SEED_SMALL);
    if (big_fd < 0 || small_fd < 0) {
        printf("wsetmusl: making the files: %s\n", strerror(errno));
        miss("the files could not be written");
    } else {
        big = mmap(NULL, big_pages * PAGE, PROT_READ, MAP_SHARED, big_fd, 0);
        big_private =
            mmap(NULL, private_pages * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE, big_fd, 0);
        small = mmap(NULL, SMALL_PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, small_fd, 0);
        if (big == MAP_FAILED || big_private == MAP_FAILED || small == MAP_FAILED) {
            miss("the files did not map");
        } else {
            printf("wsetmusl: large %lu pages, small %lu, memory %ld kB\n", big_pages, SMALL_PAGES,
                   mem_kb);
            fflush(stdout);
            check_passes();
            check_small_stores();
            check_fork();
            check_cut_and_remap();
        }
        if (big != MAP_FAILED) {
            munmap(big, big_pages * PAGE);
        }
        if (big_private != MAP_FAILED) {
            munmap(big_private, private_pages * PAGE);
        }
        if (small != MAP_FAILED) {
            munmap(small, SMALL_PAGES * PAGE);
        }
        close(big_fd);
        close(small_fd);
    }
    unlink(BIG_FILE);
    unlink(SMALL_FILE);
    if (big_fd >= 0 && small_fd >= 0) {
        check_read_only();
    }
    if (umount(MOUNT_DIR) != 0) {
        miss("the volume did not unmount");
    }
    if (field("/proc/meminfo", "RmapStale") > 0 || field("/proc/meminfo", "RmapLost") > 0) {
        miss("the reverse map has stale or lost records");
    }
    if (failures == 0) {
        printf("WSETMUSL OK\n");
    }
    return failures ? 1 : 0;
}
