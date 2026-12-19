/**
 * swapcryptmusl: a manual check of swap's encryption (rach2/sys/mm/swap.h):
 * that no page swap writes reaches the disk as it is in memory, and that
 * every page reads back as written across a full swap and a swapoff.
 *
 * Usage: swapcryptmusl DEVICE [EXT2DEVICE]
 *
 * DEVICE is a disk that mkswap(8) has prepared, all zeros past its header.
 * EXT2DEVICE, when given, is an ext2 volume of 4 KiB blocks, which the
 * check mounts on /tmp/swapcryptmusl.mnt, makes a swap file of
 * SWAP_FILE_MIB on, and runs the same rows on.
 *
 * Each page is written as 256 records of 16 bytes: the 8 bytes of MARK, the
 * page's number and the record's. For each area, in order: swapon adds it;
 * memory is written until the area is all but full; pages in swap are read
 * with known values in %xmm0 to %xmm7, which the faults that decrypt them
 * must leave as they were; every page is read and must hold its records;
 * the later two thirds are unmapped, so that the rest fits in memory, and
 * swapoff reads it back, after which every page must hold its records
 * still; the device is read raw, past the area's header, and
 * no 16 bytes of it, on a boundary of 16, may begin with MARK, while pages
 * of it that are not zero show that swap wrote there. With
 * `rach2.noswapcrypt` on the boot line, pages are written as they are, and
 * the device must hold MARK, which shows that the search finds what it
 * looks for. A swap file's volume is unmounted before it is read, and the
 * search counts the whole volume.
 *
 * It prints the time each fill and read took, and the rate at which pages
 * went to swap and came back, for the record, and SWAPCRYPTMUSL OK and exits
 * 0 when every check held, or SWAPCRYPTMUSL FAIL with the reason of each
 * that failed and exits 1. Run it as root on a machine of 128 MiB with no
 * other area on, from the debug shell:
 *
 *     exec /musl/swapcryptmusl /dev/disk0 /dev/disk1
 */
#define _GNU_SOURCE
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
#include <time.h>
#include <unistd.h>

#define PAGE          4096ul
#define CHUNK         (1024ul * 1024ul)
#define CHUNKS_MOST   4096ul /* 4 GiB, past any machine this runs on */
#define SWAP_FILE_MIB 48ul
#define MOUNT_DIR     "/tmp/swapcryptmusl.mnt"
#define SWAP_FILE     MOUNT_DIR "/swapfile"
#define MARK          0x31746d6b4d434253ull /* "SBCMkmt1" */

/* The failed checks. */
static int failures;

/* The anonymous chunks written, and how many. */
static unsigned char *chunks[CHUNKS_MOST];
static unsigned long chunk_count;

/** Record the failed check `what`. */
static void miss(const char *what)
{
    printf("SWAPCRYPTMUSL FAIL (%s)\n", what);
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

/** Whether the boot line has the word `word`. */
static int cmdline_has(const char *word)
{
    char line[2048], *w;
    size_t n;
    FILE *f = fopen("/proc/cmdline", "r");

    if (!f) {
        return 0;
    }
    n = fread(line, 1, sizeof(line) - 1, f);
    fclose(f);
    line[n] = '\0';
    for (w = strtok(line, " \n"); w; w = strtok(NULL, " \n")) {
        if (strcmp(w, word) == 0) {
            return 1;
        }
    }
    return 0;
}

/** Seconds on the monotonic clock. */
static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/** Write page `page`, at `p`, with its records. */
static void fill_page(uint64_t *p, unsigned long page)
{
    unsigned long r;

    for (r = 0; r < PAGE / 16; r++) {
        p[2 * r] = MARK;
        p[2 * r + 1] = ((uint64_t)page << 32) | r;
    }
}

/** Whether page `page`, at `p`, holds its records. */
static int page_holds(const uint64_t *p, unsigned long page)
{
    unsigned long r;

    for (r = 0; r < PAGE / 16; r++) {
        if (p[2 * r] != MARK || p[2 * r + 1] != (((uint64_t)page << 32) | r)) {
            return 0;
        }
    }
    return 1;
}

/** The first page of the chunks that does not hold its records, or -1. */
static long first_wrong(void)
{
    unsigned long c, i;

    for (c = 0; c < chunk_count; c++) {
        for (i = 0; i < CHUNK / PAGE; i++) {
            unsigned long page = c * (CHUNK / PAGE) + i;

            if (!page_holds((const uint64_t *)(chunks[c] + i * PAGE), page)) {
                return (long)page;
            }
        }
    }
    return -1;
}

/** Unmap the chunks from `from` on and forget them. */
static void unmap_from(unsigned long from)
{
    while (chunk_count > from) {
        munmap(chunks[--chunk_count], CHUNK);
    }
}

/** Print the counts of swap after `what`. */
static void progress(const char *what)
{
    printf("swapcryptmusl: %s: pswpout %ld, pswpin %ld, SwapFree %ld kB of %ld, SwapCached %ld "
           "kB, MemFree %ld kB\n",
           what, field("/proc/vmstat", "pswpout"), field("/proc/vmstat", "pswpin"),
           field("/proc/meminfo", "SwapFree"), field("/proc/meminfo", "SwapTotal"),
           field("/proc/meminfo", "SwapCached"), field("/proc/meminfo", "MemFree"));
    fflush(stdout);
}

/** Write chunks until SwapFree is under an eighth of the area of `swap_kb`,
 * or memory and seven eighths of the area are spent. */
static void fill(long swap_kb)
{
    long out0 = field("/proc/vmstat", "pswpout"), out;
    unsigned long most =
        (unsigned long)(field("/proc/meminfo", "MemTotal") + swap_kb / 8 * 7) / (CHUNK / 1024ul);
    double t0 = now(), t;

    while (chunk_count < most && chunk_count < CHUNKS_MOST &&
           field("/proc/meminfo", "SwapFree") > swap_kb / 8) {
        unsigned char *p =
            mmap(NULL, CHUNK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        unsigned long i;

        if (p == MAP_FAILED) {
            break;
        }
        chunks[chunk_count] = p;
        for (i = 0; i < CHUNK / PAGE; i++) {
            fill_page((uint64_t *)(p + i * PAGE), chunk_count * (CHUNK / PAGE) + i);
        }
        chunk_count++;
    }
    t = now() - t0;
    out = field("/proc/vmstat", "pswpout") - out0;
    printf("swapcryptmusl: fill: %lu MiB written in %.2f s, %ld pages out, %.1f MiB/s out\n",
           chunk_count, t, out, (double)out * PAGE / CHUNK / (t > 0 ? t : 1));
    fflush(stdout);
    if (out < (long)(swap_kb / 2 / (PAGE / 1024))) {
        miss("the fill moved less than half the area to swap");
    }
}

/* The registers `xmm_across` loads, which a compiler that keeps values in
 * them must be told of; one that uses no SSE keeps none there. */
#ifdef __SSE__
#define XMM_CLOBBERS , "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7"
#else
#define XMM_CLOBBERS
#endif

/** Load the 128 bytes at `in` into %xmm0 to %xmm7, read the word at `p`,
 * whose page may be in swap, and store the registers at `out`. The word
 * read. */
static uint32_t xmm_across(const unsigned char *in, const volatile uint32_t *p, unsigned char *out)
{
    uint32_t v;

    __asm__ __volatile__("movdqu (%1), %%xmm0\n\t"
                         "movdqu 16(%1), %%xmm1\n\t"
                         "movdqu 32(%1), %%xmm2\n\t"
                         "movdqu 48(%1), %%xmm3\n\t"
                         "movdqu 64(%1), %%xmm4\n\t"
                         "movdqu 80(%1), %%xmm5\n\t"
                         "movdqu 96(%1), %%xmm6\n\t"
                         "movdqu 112(%1), %%xmm7\n\t"
                         "movl (%2), %0\n\t"
                         "movdqu %%xmm0, (%3)\n\t"
                         "movdqu %%xmm1, 16(%3)\n\t"
                         "movdqu %%xmm2, 32(%3)\n\t"
                         "movdqu %%xmm3, 48(%3)\n\t"
                         "movdqu %%xmm4, 64(%3)\n\t"
                         "movdqu %%xmm5, 80(%3)\n\t"
                         "movdqu %%xmm6, 96(%3)\n\t"
                         "movdqu %%xmm7, 112(%3)"
                         : "=&r"(v)
                         : "r"(in), "r"(p), "r"(out)
                         : "memory" XMM_CLOBBERS);
    return v;
}

/**
 * Fault every sixteenth page of the first quarter, in swap after the fill,
 * with known values in %xmm0 to %xmm7, which must come back as they were:
 * the AES-NI code that decrypts each page runs in its fault, with the
 * faulting thread's registers live, and puts back those it uses.
 */
static void registers_row(void)
{
    unsigned char in[128], out[128];
    unsigned long page, i, faults = 0, changed = 0, pages = chunk_count * (CHUNK / PAGE) / 4;
    long in0 = field("/proc/vmstat", "pswpin");
    char why[160];

    for (page = 0; page < pages; page += 16) {
        const unsigned char *p = chunks[page / (CHUNK / PAGE)] + (page % (CHUNK / PAGE)) * PAGE;

        for (i = 0; i < sizeof(in); i++) {
            in[i] = (unsigned char)(page * 31 + i * 7 + 1);
        }
        memset(out, 0, sizeof(out));
        (void)xmm_across(in, (const volatile uint32_t *)p, out);
        changed += memcmp(in, out, sizeof(in)) != 0;
        faults++;
    }
    printf("swapcryptmusl: registers: %lu reads, %ld pages in, %lu changed the registers\n", faults,
           field("/proc/vmstat", "pswpin") - in0, changed);
    fflush(stdout);
    if (changed != 0) {
        snprintf(why, sizeof(why), "%lu faults on swapped pages changed %%xmm0 to %%xmm7", changed);
        miss(why);
    }
    if (field("/proc/vmstat", "pswpin") - in0 <= 0) {
        miss("the reads of the registers row read nothing from swap");
    }
}

/** Read every page back and time it. */
static void read_back(void)
{
    long in0 = field("/proc/vmstat", "pswpin"), in, wrong;
    double t0 = now(), t;
    char why[160];

    wrong = first_wrong();
    t = now() - t0;
    in = field("/proc/vmstat", "pswpin") - in0;
    printf("swapcryptmusl: read: %lu MiB checked in %.2f s, %ld pages in, %.1f MiB/s in\n",
           chunk_count, t, in, (double)in * PAGE / CHUNK / (t > 0 ? t : 1));
    fflush(stdout);
    if (wrong >= 0) {
        snprintf(why, sizeof(why), "page %ld lost its records", wrong);
        miss(why);
    }
    if (in <= 0) {
        miss("reading the pages back read nothing from swap");
    }
}

/**
 * Read the device `path` raw from byte `from`, and count the records that
 * begin with MARK into `*marks` and the pages that are not zero into
 * `*written`: 0, or -1 when it cannot be read.
 */
static int scan(const char *path, unsigned long from, unsigned long *marks, unsigned long *written)
{
    unsigned char *buf;
    ssize_t n;
    int fd = open(path, O_RDONLY | O_DIRECT);

    *marks = *written = 0;
    if (fd < 0) {
        return -1;
    }
    buf = mmap(NULL, CHUNK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (buf == MAP_FAILED) {
        close(fd);
        return -1;
    }
    if (lseek(fd, (off_t)from, SEEK_SET) != (off_t)from) {
        munmap(buf, CHUNK);
        close(fd);
        return -1;
    }
    while ((n = read(fd, buf, CHUNK)) > 0) {
        ssize_t i, k;

        for (i = 0; i + (ssize_t)PAGE <= n; i += (ssize_t)PAGE) {
            int nonzero = 0;

            for (k = 0; k < (ssize_t)PAGE; k += 16) {
                uint64_t w;

                memcpy(&w, buf + i + k, sizeof(w));
                *marks += w == MARK;
                nonzero |= w != 0 || memcmp(buf + i + k + 8, "\0\0\0\0\0\0\0\0", 8) != 0;
            }
            *written += nonzero != 0;
        }
    }
    munmap(buf, CHUNK);
    close(fd);
    return n < 0 ? -1 : 0;
}

/** Judge the scan of `path`: none of MARK when swap encrypts, some when it
 * does not, and in either case pages written. */
static void judge_scan(const char *path, unsigned long from)
{
    unsigned long marks, written;
    int plain = cmdline_has("rach2.noswapcrypt");
    char why[200];

    if (scan(path, from, &marks, &written) != 0) {
        snprintf(why, sizeof(why), "reading %s raw: errno %d", path, errno);
        miss(why);
        return;
    }
    printf("swapcryptmusl: %s: %lu pages not zero, %lu records of the mark, swap %s\n", path,
           written, marks, plain ? "not encrypted" : "encrypted");
    fflush(stdout);
    if (written == 0) {
        miss("swap wrote nothing to the device");
    } else if (!plain && marks != 0) {
        snprintf(why, sizeof(why), "%s holds %lu records as they were in memory", path, marks);
        miss(why);
    } else if (plain && marks == 0) {
        snprintf(why, sizeof(why), "%s holds no record of the plain pages", path);
        miss(why);
    }
}

/** The rows on the area at `path`, a prepared partition or swap file. 0
 * when it went on and off. */
static int area_rows(const char *path)
{
    long total0 = field("/proc/meminfo", "SwapTotal"), size, wrong;
    char why[200];

    printf("swapcryptmusl: %s\n", path);
    fflush(stdout);
    if (swapon(path, 0) != 0) {
        snprintf(why, sizeof(why), "swapon %s: errno %d", path, errno);
        miss(why);
        return -1;
    }
    size = field("/proc/meminfo", "SwapTotal") - total0;
    progress("before the fill");
    fill(size);
    progress("after the fill");
    registers_row();
    read_back();
    unmap_from(chunk_count / 3);
    progress("before swapoff");
    if (swapoff(path) != 0) {
        snprintf(why, sizeof(why), "swapoff %s: errno %d", path, errno);
        miss(why);
        unmap_from(0);
        return -1;
    }
    wrong = first_wrong();
    if (wrong >= 0) {
        snprintf(why, sizeof(why), "page %ld lost its records across swapoff", wrong);
        miss(why);
    }
    progress("after swapoff");
    unmap_from(0);
    return 0;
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

/** The rows on a swap file on the ext2 volume `dev`, and the scan of the
 * whole volume once it is unmounted. */
static void file_rows(const char *dev)
{
    char why[160];
    int on;

    mkdir(MOUNT_DIR, 0700);
    if (mount(dev, MOUNT_DIR, "ext2", 0, NULL) != 0) {
        snprintf(why, sizeof(why), "mount %s: errno %d", dev, errno);
        miss(why);
        rmdir(MOUNT_DIR);
        return;
    }
    if (make_swap_file() != 0) {
        snprintf(why, sizeof(why), "making the swap file: errno %d", errno);
        miss(why);
        on = -1;
    } else {
        on = area_rows(SWAP_FILE);
    }
    if (umount(MOUNT_DIR) != 0) {
        miss("the volume of the swap file did not unmount");
        on = -1;
    }
    rmdir(MOUNT_DIR);
    if (on == 0) {
        judge_scan(dev, 0);
    }
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: swapcryptmusl DEVICE [EXT2DEVICE]\n");
        return 2;
    }
    if (area_rows(argv[1]) == 0) {
        judge_scan(argv[1], PAGE);
    }
    if (argc > 2) {
        file_rows(argv[2]);
    }
    if (failures != 0) {
        return 1;
    }
    printf("SWAPCRYPTMUSL OK\n");
    return 0;
}
