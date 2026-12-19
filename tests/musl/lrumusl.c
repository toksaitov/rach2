/**
 * lrumusl: check the page lists and the reverse map (rach2/sys/mm/lru.h and
 * rmap.h): that /proc reports the lists, that reclaim takes a clean page of
 * a file from every entry that maps it once memory runs short, and that the
 * page reads back from its file the same after, while written and locked
 * pages stay.
 *
 * Each part is one assertion of etude's report (probe_report.h), for the
 * case ETUDE_CASE names, in this order:
 *
 * `report`: /proc/meminfo has Active, Inactive, their anon and file parts
 * and Unevictable, with Active and Inactive the sums of their parts, and
 * /proc/vmstat has nr_inactive_anon to nr_unevictable, pgactivate,
 * pgdeactivate, pgrefill, pgscan_file and pgsteal_file.
 *
 * `anon-listed`: 4 MiB of anonymous memory written puts at least 3 MiB more
 * on the anonymous lists.
 *
 * `file-listed`: a file of LRU_FILE_PAGES pages on a disk file system,
 * mapped private and read whole, puts at least three quarters of its pages
 * on the file lists and in the process's RssFile.
 *
 * `reclaimed`: anonymous memory written a quarter of a megabyte at a time
 * until reclaim has taken a quarter of the file's pages from the mapping:
 * pgsteal_file grows by as much and RssFile falls by as much, before the
 * free memory falls to the reserve.
 *
 * `refault`: every page of the file mapping reads the bytes written to the
 * file, and reading them takes faults again.
 *
 * `kept`: a page of a second private mapping of the file, written before the
 * pressure, reads what was written, and the pages of a third, locked with
 * mlock, read the file's bytes with no fault.
 *
 * `consistent`: the reverse map met no record naming another frame than its
 * entry maps (RmapStale in /proc/meminfo) and lost no mapping (RmapLost).
 *
 * The file is made in the working directory, or in /tmp or / when that is a
 * file system in memory, whose pages reclaim cannot read again, and is
 * removed on every exit path; the anonymous memory is unmapped.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

#include "../probe_report.h"

#define PAGE           4096ul
#define LRU_FILE_PAGES 1024ul /* 4 MiB */
#define LRU_LOCKED     16ul   /* the locked mapping's pages, 64 KiB */
#define LRU_CHUNK      (256ul * 1024ul)
#define LRU_CHUNKS     2048ul /* 512 MiB, past any case's machine */
#define TMPFS_MAGIC    0x01021994l
#define RAMFS_MAGIC    0x858458f6l

extern char **environ;

/* The failed checks, which decide the exit status. */
static int failures;

/* The data file's path, empty until it is made, for `cleanup`. */
static char data_path[256];

/* The anonymous chunks written under pressure, for `cleanup`. */
static void *chunks[LRU_CHUNKS];
static unsigned long chunk_count;

/** Record that the check `what` of the open part failed. */
static void miss(const char *what)
{
    printf("LRUMUSL FAIL (%s)\n", what);
    fflush(stdout);
    report_miss(what);
    failures++;
}

/** Unmap the chunks and remove the data file. */
static void cleanup(void)
{
    while (chunk_count > 0) {
        munmap(chunks[--chunk_count], LRU_CHUNK);
    }
    if (data_path[0] != '\0') {
        unlink(data_path);
        data_path[0] = '\0';
    }
}

/** On a signal that ends the program, remove what it made first. */
static void on_signal(int sig)
{
    cleanup();
    signal(sig, SIG_DFL);
    raise(sig);
}

/** The number after `name` at the start of a line of the file `path`, or -1
 * when no line has it. /proc/meminfo's is in kB. */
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
            v = strtol(line + n + 1 + (line[n] == ':'), NULL, 10);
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

/** The process's RssFile, in pages. */
static long rss_file(void)
{
    long kb = field("/proc/self/status", "RssFile");

    return kb < 0 ? -1 : kb / 4;
}

/** The pages of the anonymous lists, from /proc/meminfo. */
static long anon_listed(void)
{
    return (meminfo("Active(anon)") + meminfo("Inactive(anon)")) / 4;
}

/** The pages of the file lists, from /proc/meminfo. */
static long file_listed(void)
{
    return (meminfo("Active(file)") + meminfo("Inactive(file)")) / 4;
}

/** The faults the process has taken. */
static long faults(void)
{
    struct rusage ru;

    getrusage(RUSAGE_SELF, &ru);
    return ru.ru_minflt + ru.ru_majflt;
}

/** The byte at `off` of page `page` of the data file. */
static unsigned char pattern(unsigned long page, unsigned long off)
{
    return (unsigned char)(page * 7u + off / 64u + 1u);
}

/** Sum the first byte of each page of `m`, of `pages` pages, so that every
 * page is read. */
static unsigned long touch(const volatile unsigned char *m, unsigned long pages)
{
    unsigned long i, sum = 0;

    for (i = 0; i < pages; i++) {
        sum += m[i * PAGE];
    }
    return sum;
}

/** Whether the `pages` pages of `m` hold the data file's bytes. */
static int intact(const unsigned char *m, unsigned long pages)
{
    unsigned long p, off;

    for (p = 0; p < pages; p++) {
        for (off = 0; off < PAGE; off += 64) {
            if (m[p * PAGE + off] != pattern(p, off)) {
                return 0;
            }
        }
    }
    return 1;
}

/** Make the data file in the first of the working directory, /tmp and /
 * that is no file system in memory: its descriptor, or -1. */
static int make_file(void)
{
    static const char *dirs[] = {".", "/tmp", "/"};
    static unsigned char page[PAGE];
    unsigned long i, p;
    int fd = -1;

    for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]) && fd < 0; i++) {
        struct statfs sf;

        if (statfs(dirs[i], &sf) != 0 || (long)sf.f_type == TMPFS_MAGIC ||
            (long)sf.f_type == RAMFS_MAGIC) {
            continue;
        }
        snprintf(data_path, sizeof(data_path), "%s/lrumusl.%d", dirs[i], (int)getpid());
        fd = open(data_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
        if (fd < 0) {
            data_path[0] = '\0';
        }
    }
    if (fd < 0) {
        return -1;
    }
    for (p = 0; p < LRU_FILE_PAGES; p++) {
        for (i = 0; i < PAGE; i++) {
            page[i] = pattern(p, i);
        }
        if (write(fd, page, PAGE) != (ssize_t)PAGE) {
            close(fd);
            return -1;
        }
    }
    return fd;
}

/** The `report` part. */
static void report_rows(void)
{
    static const char *mem[] = {"Active",       "Inactive",       "Active(anon)", "Inactive(anon)",
                                "Active(file)", "Inactive(file)", "Unevictable"};
    static const char *vm[] = {"nr_inactive_anon", "nr_active_anon", "nr_inactive_file",
                               "nr_active_file",   "nr_unevictable", "pgactivate",
                               "pgdeactivate",     "pgrefill",       "pgscan_file",
                               "pgsteal_file"};
    unsigned long i;
    char why[96];

    for (i = 0; i < sizeof(mem) / sizeof(mem[0]); i++) {
        if (meminfo(mem[i]) < 0) {
            snprintf(why, sizeof(why), "no %s in /proc/meminfo", mem[i]);
            miss(why);
        }
    }
    for (i = 0; i < sizeof(vm) / sizeof(vm[0]); i++) {
        if (vmstat(vm[i]) < 0) {
            snprintf(why, sizeof(why), "no %s in /proc/vmstat", vm[i]);
            miss(why);
        }
    }
    /* Read in one pass of each line apart, so allow a few pages of skew. */
    if (labs(meminfo("Active") - meminfo("Active(anon)") - meminfo("Active(file)")) > 64 ||
        labs(meminfo("Inactive") - meminfo("Inactive(anon)") - meminfo("Inactive(file)")) > 64) {
        miss("Active or Inactive is not the sum of its parts");
    }
}

/** The `anon-listed` part. */
static void anon_rows(void)
{
    unsigned long size = 4ul << 20;
    long before = anon_listed(), after;
    unsigned char *m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    char why[96];

    if (m == MAP_FAILED) {
        miss("mmap of anonymous memory");
        return;
    }
    memset(m, 0x5a, size);
    after = anon_listed();
    if (after - before < (long)((3ul << 20) / PAGE)) {
        snprintf(why, sizeof(why), "anonymous lists grew by %ld pages for 1024 written",
                 after - before);
        miss(why);
    }
    munmap(m, size);
}

/**
 * Write anonymous chunks until reclaim has taken a quarter of the file's pages
 * from the process, whose RssFile was `rss1`, or until free memory nears the
 * reserve; then unmap the chunks.
 */
static void fill(long rss1)
{
    long total_kb, reserve_kb, steal0, rss_now;
    char why[160];

    total_kb = meminfo("MemTotal");
    reserve_kb = total_kb / 32 + 1024;
    steal0 = vmstat("pgsteal_file");
    for (;;) {
        long stolen = vmstat("pgsteal_file") - steal0;

        rss_now = rss_file();
        if (stolen >= (long)(LRU_FILE_PAGES / 4) && rss1 - rss_now >= (long)(LRU_FILE_PAGES / 4)) {
            break;
        }
        if (meminfo("MemFree") < reserve_kb || chunk_count >= LRU_CHUNKS) {
            snprintf(why, sizeof(why),
                     "memory fell to %ld kB free with %ld pages taken and RssFile %ld of %ld",
                     meminfo("MemFree"), stolen, rss_now, rss1);
            miss(why);
            break;
        }
        chunks[chunk_count] =
            mmap(NULL, LRU_CHUNK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (chunks[chunk_count] == MAP_FAILED) {
            miss("mmap of a chunk");
            break;
        }
        memset(chunks[chunk_count], 0x3c, LRU_CHUNK);
        chunk_count++;
    }
    printf("lrumusl: %lu KiB written, pgsteal_file %ld, RssFile %ld of %ld pages\n",
           chunk_count * (LRU_CHUNK / 1024), vmstat("pgsteal_file") - steal0, rss_file(), rss1);
    fflush(stdout);
    while (chunk_count > 0) {
        munmap(chunks[--chunk_count], LRU_CHUNK);
    }
}

/**
 * Check that the file mapping reads the file again after reclaim, by faults,
 * and that the written and the locked pages kept their bytes without one.
 */
static void check_pages(const unsigned char *map, const unsigned char *mine,
                        const unsigned char *locked)
{
    long f0, f1;
    char why[160];

    report_part("refault");
    f0 = faults();
    if (!intact(map, LRU_FILE_PAGES)) {
        miss("a page of the file mapping does not hold the file's bytes");
    }
    f1 = faults();
    if (f1 - f0 < (long)(LRU_FILE_PAGES / 64)) {
        snprintf(why, sizeof(why), "reading the mapping again took %ld faults", f1 - f0);
        miss(why);
    }

    report_part("kept");
    if (mine[0] != 0xa5 || mine[64] != pattern(0, 64)) {
        miss("the written private page lost its bytes");
    }
    f0 = faults();
    if (!intact(locked, LRU_LOCKED)) {
        miss("a locked page does not hold the file's bytes");
    }
    f1 = faults();
    if (f1 != f0) {
        snprintf(why, sizeof(why), "reading the locked pages took %ld faults", f1 - f0);
        miss(why);
    }
}

int main(int argc, char **argv)
{
    unsigned char *map = NULL, *mine = NULL, *locked = NULL;
    long rss0, rss1, listed0, listed1;
    int fd;
    char why[160];

    (void)argc;
    (void)argv;
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGHUP, on_signal);
    report_begin(report_case(environ, "guest.default.lrumusl"));

    report_part("report");
    report_rows();

    report_part("anon-listed");
    anon_rows();

    report_part("file-listed");
    fd = make_file();
    if (fd < 0) {
        miss("no file system on a disk to make the data file in");
        cleanup();
        report_finish();
        return 1;
    }
    listed0 = file_listed();
    rss0 = rss_file();
    map = mmap(NULL, LRU_FILE_PAGES * PAGE, PROT_READ, MAP_PRIVATE, fd, 0);
    mine = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    locked = mmap(NULL, LRU_LOCKED * PAGE, PROT_READ, MAP_PRIVATE, fd, 0);
    if (map == MAP_FAILED || mine == MAP_FAILED || locked == MAP_FAILED) {
        miss("mmap of the data file");
        cleanup();
        report_finish();
        return 1;
    }
    touch(map, LRU_FILE_PAGES);
    mine[0] = 0xa5;
    if (mlock(locked, LRU_LOCKED * PAGE) != 0) {
        snprintf(why, sizeof(why), "mlock: errno %d", errno);
        miss(why);
    }
    listed1 = file_listed();
    rss1 = rss_file();
    if (listed1 - listed0 < (long)(LRU_FILE_PAGES * 3 / 4) ||
        rss1 - rss0 < (long)(LRU_FILE_PAGES * 3 / 4)) {
        snprintf(why, sizeof(why), "file lists grew by %ld, RssFile by %ld, for %lu pages read",
                 listed1 - listed0, rss1 - rss0, LRU_FILE_PAGES);
        miss(why);
    }

    report_part("reclaimed");
    fill(rss1);

    check_pages(map, mine, locked);

    report_part("consistent");
    printf("lrumusl: RmapRecords %ld, RmapLost %ld, RmapStale %ld\n", meminfo("RmapRecords"),
           meminfo("RmapLost"), meminfo("RmapStale"));
    fflush(stdout);
    if (meminfo("RmapStale") != 0 || meminfo("RmapLost") != 0) {
        miss("the reverse map has stale or lost records");
    }

    munlock(locked, LRU_LOCKED * PAGE);
    munmap(locked, LRU_LOCKED * PAGE);
    munmap(mine, PAGE);
    munmap(map, LRU_FILE_PAGES * PAGE);
    close(fd);
    cleanup();
    report_finish();
    if (failures != 0) {
        return 1;
    }
    printf("LRUMUSL OK\n");
    return 0;
}
