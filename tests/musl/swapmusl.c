/**
 * swapmusl: a manual check of swap (rach2/sys/mm/swap.h, swapon(2)): that
 * pages written past the machine's memory go to a swap area and come back
 * with what was written, through a fork and its copies, that a page one side
 * of a fork writes after the other read it back stays the writer's, and that
 * swapoff reads every page back and gives every slot back.
 *
 * Usage: swapmusl DEVICE [EXT2DEVICE]
 *
 * DEVICE is a block device that mkswap(8) has prepared, since the ordinary
 * kernel takes no raw write to a disk. Use an area of at least 128 MiB on
 * a machine of 128 MiB. EXT2DEVICE, when given, is a 192 MiB ext2
 * volume that the check mounts on /tmp/swapmusl.mnt, makes a swap file of
 * SWAP_FILE_MIB on, with the header written by the check, and runs the same
 * checks on before it removes the file and unmounts the volume.
 *
 * For each area, in order: swapon adds it, /proc/swaps lists it and SwapTotal
 * grows by its size; a second swapon is refused with EBUSY, a swapoff of a path
 * that is no area with EINVAL, an unprivileged swapoff with EPERM, and an open
 * of a swap file for writing with ETXTBSY; anonymous memory written with a
 * pattern for each page until pswpout has grown by FILL_SWAPPED pages; a forked
 * child reads INCORE_PAGES pages that mincore finds out of memory, and while it
 * lives mincore finds some of them in memory here, where no entry maps them,
 * since it asks the swap cache as Linux's does; a second child reads every
 * page; while it lives the parent writes every eighth page with a pattern of
 * its own, last page first, so that it writes pages whose frames the child's
 * reads left in the swap cache, and the child must still read the old pattern
 * on each; the child writes another eighth with a third pattern and reads every
 * page again; the parent reads every page; pswpin has grown; half the memory is
 * unmapped and swapoff reads the rest back, which reads the same after;
 * /proc/swaps loses the row and SwapTotal and SwapCached fall back.
 * Last, the reverse map has no stale or lost record.
 *
 * It prints SWAPMUSL OK and exits 0 when every check held, or SWAPMUSL FAIL
 * with the reason of each that failed and exits 1. Run it as root on a
 * machine with no other area on, from the debug shell or a console:
 *
 *     exec /musl/swapmusl /dev/disk0 /dev/disk1
 */
#define _GNU_SOURCE /* mincore */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE          4096ul
#define CHUNK         (1024ul * 1024ul)
#define CHUNKS_MOST   4096ul /* 4 GiB, past any machine this runs on */
#define FILL_SWAPPED  4096l  /* pages, 16 MiB */
#define INCORE_PAGES  64u    /* pages one child reads back for mincore */
#define SWAP_FILE_MIB 160ul
#define MOUNT_DIR     "/tmp/swapmusl.mnt"
#define SWAP_FILE     MOUNT_DIR "/swapfile"
#define FILL_SEED     0x13579bdfu /* every page, written by the fill */
#define CHILD_SEED    0x5a5a1234u /* pages 1 mod 8, written by the child */
#define PARENT_SEED   0x2468ace0u /* pages 2 mod 8, written by the parent */

/* The failed checks. */
static int failures;

/* The anonymous chunks written, and how many. */
static unsigned char *chunks[CHUNKS_MOST];
static unsigned long chunk_count;

/* Whether the parent has written its pages since the fill (`fork_rows`). */
static int parent_wrote;

/** Record the failed check `what`. */
static void miss(const char *what)
{
    printf("SWAPMUSL FAIL (%s)\n", what);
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

/** The row of /proc/swaps whose name is `path`: its size in kB, or -1. */
static long swaps_row(const char *path)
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
            found = size;
        }
    }
    fclose(f);
    return found;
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

/** The seed page `page` holds in the child once it has written every eighth
 * page, as many copies as the memory left over holds. */
static uint32_t child_seed(unsigned long page)
{
    return page % 8 == 1 ? CHILD_SEED : FILL_SEED;
}

/** The seed page `page` holds in the parent: PARENT_SEED on every eighth page
 * once it has written them after the fork (`parent_wrote`). */
static uint32_t parent_seed(unsigned long page)
{
    return parent_wrote && page % 8 == 2 ? PARENT_SEED : FILL_SEED;
}

/** The first page of chunks [from, to) that does not hold its pattern, the
 * parent's or with `child` the child's, or -1. */
static long first_wrong(unsigned long from, unsigned long to, int child)
{
    unsigned long c, i;

    for (c = from; c < to; c++) {
        for (i = 0; i < CHUNK / PAGE; i++) {
            unsigned long page = c * (CHUNK / PAGE) + i;
            uint32_t seed = child ? child_seed(page) : parent_seed(page);

            if (!page_holds((const uint32_t *)(chunks[c] + i * PAGE), page, seed)) {
                return (long)page;
            }
        }
    }
    return -1;
}

/** Print the counts of swap, of the anonymous scans and of their refaults
 * after `what`. */
static void progress(const char *what)
{
    printf("swapmusl: %s: pswpout %ld, pswpin %ld, pgscan_anon %ld, pgsteal_anon %ld, "
           "workingset_refault_anon %ld, SwapFree %ld kB, SwapCached %ld kB, MemFree %ld kB\n",
           what, field("/proc/vmstat", "pswpout"), field("/proc/vmstat", "pswpin"),
           field("/proc/vmstat", "pgscan_anon"), field("/proc/vmstat", "pgsteal_anon"),
           field("/proc/vmstat", "workingset_refault_anon"), field("/proc/meminfo", "SwapFree"),
           field("/proc/meminfo", "SwapCached"), field("/proc/meminfo", "MemFree"));
    fflush(stdout);
}

/** Unmap the chunks [from, chunk_count) and forget them. */
static void unmap_from(unsigned long from)
{
    while (chunk_count > from) {
        munmap(chunks[--chunk_count], CHUNK);
    }
}

/** Write chunks until pswpout has grown by FILL_SWAPPED pages, or memory and
 * the area's half are spent: 0, or -1 with the reason missed. */
static int fill(long swap_kb)
{
    long out0 = field("/proc/vmstat", "pswpout");
    unsigned long most =
        (unsigned long)(field("/proc/meminfo", "MemTotal") + swap_kb / 2) / (CHUNK / 1024ul);
    char why[160];

    parent_wrote = 0;
    while (chunk_count < most && chunk_count < CHUNKS_MOST &&
           field("/proc/vmstat", "pswpout") - out0 < FILL_SWAPPED) {
        unsigned char *p =
            mmap(NULL, CHUNK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        unsigned long i;

        if (p == MAP_FAILED) {
            break;
        }
        chunks[chunk_count] = p;
        for (i = 0; i < CHUNK / PAGE; i++) {
            fill_page((uint32_t *)(p + i * PAGE), chunk_count * (CHUNK / PAGE) + i, FILL_SEED);
        }
        chunk_count++;
    }
    printf("swapmusl: wrote %lu MiB, pswpout +%ld, SwapFree %ld kB of %ld\n", chunk_count,
           field("/proc/vmstat", "pswpout") - out0, field("/proc/meminfo", "SwapFree"),
           field("/proc/meminfo", "SwapTotal"));
    fflush(stdout);
    if (field("/proc/vmstat", "pswpout") - out0 < FILL_SWAPPED) {
        snprintf(why, sizeof(why), "%lu MiB written moved %ld pages to swap", chunk_count,
                 field("/proc/vmstat", "pswpout") - out0);
        miss(why);
        return -1;
    }
    return 0;
}

/** Write every eighth page, 2 mod 8, with PARENT_SEED, the last chunk first,
 * so that the pages the child read last, whose frames are likeliest still in
 * the swap cache, come first. */
static void parent_rows(void)
{
    unsigned long c, i;

    for (c = chunk_count; c-- > 0;) {
        for (i = 2; i < CHUNK / PAGE; i += 8) {
            fill_page((uint32_t *)(chunks[c] + i * PAGE), c * (CHUNK / PAGE) + i, PARENT_SEED);
        }
    }
    parent_wrote = 1;
}

/** The pages among the `n` of `page` that mincore finds in memory, or -1. */
static int incore(unsigned char *const *page, unsigned n)
{
    unsigned char in;
    int have = 0;

    while (n-- > 0) {
        if (mincore(page[n], PAGE, &in) != 0) {
            return -1;
        }
        have += in & 1;
    }
    return have;
}

/** Have a child read back pages that are in swap alone, by mincore, and ask
 * again while it lives: this process's entries still name the slots, so the
 * swap cache keeps the pages and mincore must find them in memory. Reclaim may
 * take some again, so one is enough. */
static void incore_row(void)
{
    unsigned char *page[INCORE_PAGES], b = 0;
    unsigned long c, i;
    unsigned n = 0, k;
    int status = 0, have = -1, up[2], down[2];
    char why[160];
    pid_t pid;

    for (c = 0; c < chunk_count && n < INCORE_PAGES; c++) {
        for (i = 0; i < CHUNK / PAGE && n < INCORE_PAGES; i++) {
            page[n] = chunks[c] + i * PAGE;
            n += incore(&page[n], 1) == 0;
        }
    }
    if (n < INCORE_PAGES || pipe(up) != 0 || pipe(down) != 0) {
        miss("mincore finds too few pages out of memory after the fill");
        return;
    }
    pid = fork();
    if (pid == 0) {
        close(down[1]);
        for (k = 0; k < n; k++) {
            (void)*(volatile unsigned char *)page[k];
        }
        _exit(write(up[1], &b, 1) == 1 && read(down[0], &b, 1) == 0 ? 0 : 1);
    }
    close(up[1]);
    close(down[0]);
    if (pid > 0 && read(up[0], &b, 1) == 1) {
        have = incore(page, n);
    }
    close(up[0]);
    close(down[1]);
    if (pid < 0 || waitpid(pid, &status, 0) != pid || status != 0) {
        miss("the child that reads pages back for mincore");
    }
    printf("swapmusl: mincore: %d of %u pages a child read back are in memory\n", have, n);
    if (have <= 0) {
        snprintf(why, sizeof(why), "mincore finds %d of %u pages of the swap cache", have, n);
        miss(why);
    }
}

/** The child of `fork_rows`: read every page, tell the parent on `up` and
 * wait on `down` while it writes its pages, read every page again, then
 * write every eighth one and read them again. Exits 0; 2, 4 or 3 for a page
 * wrong after each step; 5 when a pipe fails. */
static void child_rows(int up, int down)
{
    unsigned long c, i;
    long wrong;
    char b = 0;

    for (c = 0; c < chunk_count; c += 8) {
        if (first_wrong(c, c + 8 < chunk_count ? c + 8 : chunk_count, 0) >= 0) {
            _exit(2);
        }
        progress("child read");
    }
    if (write(up, &b, 1) != 1 || read(down, &b, 1) != 1) {
        _exit(5);
    }
    wrong = first_wrong(0, chunk_count, 0);
    if (wrong >= 0) {
        printf("swapmusl: child: page %ld holds the parent's later write\n", wrong);
        fflush(stdout);
        _exit(4);
    }
    for (c = 0; c < chunk_count; c++) {
        for (i = 1; i < CHUNK / PAGE; i += 8) {
            fill_page((uint32_t *)(chunks[c] + i * PAGE), c * (CHUNK / PAGE) + i, CHILD_SEED);
        }
    }
    _exit(first_wrong(0, chunk_count, 1) >= 0 ? 3 : 0);
}

/** Fork a child that reads every page (`child_rows`); write every eighth
 * page here while it lives (`parent_rows`), which must not change its pages;
 * then let it write its own and read them, and read every page here. */
static void fork_rows(void)
{
    long in0 = field("/proc/vmstat", "pswpin"), wrong;
    int status = 0, up[2], down[2];
    char why[160], b = 0;
    pid_t pid;

    if (pipe(up) != 0 || pipe(down) != 0) {
        miss("pipe");
        return;
    }
    pid = fork();
    if (pid == 0) {
        close(up[0]);
        close(down[1]);
        child_rows(up[1], down[0]);
    }
    close(up[1]);
    close(down[0]);
    if (pid > 0 && read(up[0], &b, 1) == 1) {
        parent_rows();
        progress("parent wrote");
        if (write(down[1], &b, 1) != 1) {
            miss("the child's pipe");
        }
    }
    close(up[0]);
    close(down[1]);
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        snprintf(why, sizeof(why), "the child's pages: status 0x%x", status);
        miss(why);
    }
    wrong = first_wrong(0, chunk_count, 0);
    if (wrong >= 0) {
        snprintf(why, sizeof(why), "the parent's page %ld lost its pattern", wrong);
        miss(why);
    }
    if (field("/proc/vmstat", "pswpin") <= in0) {
        miss("reading the pages back read nothing from swap");
    }
}

/** The refusals of swapon(2) and open(2) while `path` is on. */
static void refusals(const char *path, int file)
{
    pid_t pid;
    int status = 0, fd;

    if (swapon(path, 0) == 0 || errno != EBUSY) {
        miss("a second swapon of the area was not refused with EBUSY");
    }
    if (swapoff("/") == 0 || errno != EINVAL) {
        miss("swapoff of a path that is no area was not refused with EINVAL");
    }
    pid = fork();
    if (pid == 0) {
        if (setuid(65534) != 0) {
            _exit(2);
        }
        _exit(swapoff(path) == -1 && errno == EPERM ? 0 : 3);
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        miss("an unprivileged swapoff was not refused with EPERM");
    }
    if (file) {
        fd = open(path, O_WRONLY);
        if (fd >= 0 || errno != ETXTBSY) {
            miss("an open of the swap file for writing was not refused with ETXTBSY");
        }
        if (fd >= 0) {
            close(fd);
        }
    }
}

/** The checks on the area at `path`, prepared, and a file when `file`. */
static void area_rows(const char *path, int file)
{
    long total0 = field("/proc/meminfo", "SwapTotal"), size, wrong;
    char why[200];

    printf("swapmusl: %s\n", path);
    fflush(stdout);
    if (swapon(path, 0) != 0) {
        snprintf(why, sizeof(why), "swapon %s: errno %d", path, errno);
        miss(why);
        return;
    }
    size = swaps_row(path);
    if (size <= 0 || field("/proc/meminfo", "SwapTotal") - total0 != size) {
        snprintf(why, sizeof(why), "/proc/swaps gives %ld kB, SwapTotal grew by %ld", size,
                 field("/proc/meminfo", "SwapTotal") - total0);
        miss(why);
    }
    refusals(path, file);
    progress("before the fill");
    if (fill(size) == 0) {
        incore_row();
        fork_rows();
    }
    progress("after the fork");
    unmap_from(chunk_count / 2);
    progress("before swapoff");
    if (swapoff(path) != 0) {
        snprintf(why, sizeof(why), "swapoff %s: errno %d", path, errno);
        miss(why);
        unmap_from(0);
        return;
    }
    wrong = first_wrong(0, chunk_count, 0);
    if (wrong >= 0) {
        snprintf(why, sizeof(why), "page %ld lost its pattern across swapoff", wrong);
        miss(why);
    }
    progress("after swapoff");
    unmap_from(0);
    if (swaps_row(path) >= 0 || field("/proc/meminfo", "SwapTotal") != total0 ||
        field("/proc/meminfo", "SwapCached") != 0) {
        snprintf(why, sizeof(why), "after swapoff: row %ld, SwapTotal %ld, SwapCached %ld",
                 swaps_row(path), field("/proc/meminfo", "SwapTotal"),
                 field("/proc/meminfo", "SwapCached"));
        miss(why);
    }
}

/** Make the swap file of SWAP_FILE_MIB on the volume mounted at MOUNT_DIR:
 * zeros written whole, so that it has no holes, then Linux's header. 0 or
 * -1. */
static int make_swap_file(void)
{
    static uint32_t page[PAGE / 4];
    unsigned long i, pages = SWAP_FILE_MIB * (CHUNK / PAGE);
    int fd = open(SWAP_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0600);

    if (fd < 0) {
        return -1;
    }
    memset(page, 0, sizeof(page));
    for (i = 0; i < pages; i++) {
        if (write(fd, page, PAGE) != (ssize_t)PAGE) {
            close(fd);
            return -1;
        }
    }
    page[1024 / 4] = 1;                       /* version */
    page[1024 / 4 + 1] = (uint32_t)pages - 1; /* the last page */
    memcpy((char *)page + PAGE - 10, "SWAPSPACE2", 10);
    if (pwrite(fd, page, PAGE, 0) != (ssize_t)PAGE || fsync(fd) != 0) {
        close(fd);
        return -1;
    }
    return close(fd);
}

int main(int argc, char **argv)
{
    char why[160];

    if (argc < 2) {
        fprintf(stderr, "usage: swapmusl DEVICE [EXT2DEVICE]\n");
        return 2;
    }
    area_rows(argv[1], 0);
    if (argc > 2) {
        mkdir(MOUNT_DIR, 0700);
        if (mount(argv[2], MOUNT_DIR, "ext2", 0, NULL) != 0) {
            snprintf(why, sizeof(why), "mount %s: errno %d", argv[2], errno);
            miss(why);
        } else {
            if (make_swap_file() != 0) {
                snprintf(why, sizeof(why), "making the swap file: errno %d", errno);
                miss(why);
            } else {
                area_rows(SWAP_FILE, 1);
            }
            unlink(SWAP_FILE);
            if (umount(MOUNT_DIR) != 0) {
                miss("the volume of the swap file did not unmount");
            }
        }
        rmdir(MOUNT_DIR);
    }
    if (field("/proc/meminfo", "RmapStale") != 0 || field("/proc/meminfo", "RmapLost") != 0) {
        miss("the reverse map has stale or lost records");
    }
    if (failures != 0) {
        return 1;
    }
    printf("SWAPMUSL OK\n");
    return 0;
}
