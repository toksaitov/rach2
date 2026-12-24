/*
 * read-ahead.c: rach2-read-ahead, which has the kernel read the parts of files
 * that programs read as they start into the page cache, while nobody else uses
 * the disks and plenty of memory is free.
 *
 * Each argument is a list, of a line for each file: the file's size in bytes,
 * the runs of its pages of 4 KiB as FIRST+COUNT joined by commas, and its
 * path. A file of another size than its line says is another build's, and is
 * left out.
 */

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/openat2.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define PAGE   4096u
#define SECTOR 512u

/* The most file data that one request asks for. */
#define CHUNK (128u * 1024u)

/* An inode of ext2 or ext3 names the first 12 blocks of its file, and each
 * block of its map 1024 more, or 1024 blocks of the map. The disk reads such a
 * block alone, but a run of 128 KiB for one that follows the block read last,
 * as the first block of the map's second level follows the one that names it.
 * An ext4 file's extents take fewer blocks than this. */
#define DIRECT      12u
#define MAP_PAGES   1024u
#define MAP_SECTORS (PAGE / SECTOR)
#define MAP_RUN     (128u * 1024u / SECTOR)

/* Sectors of other reads and writes allowed in a quiet half second.
 * Small writes can also read the file's metadata. */
#define OTHER_READS  64u
#define OTHER_WRITES 256u

/* The sleep between two looks at a request in progress. */
#define STEP_US 100

/* How long the disks must rest from sustained activity before it goes on. */
#define QUIET_MS 500

/* A request that is not over so long after it was made, or a rest that ends so
 * much later than it should, says that others keep the processors or the disk
 * busy. In the idle class a thread then waits for its turn. */
#define LATE_MS 20

/* The bytes asked for between two looks at the free memory. */
#define MEMORY_STEP (1024u * 1024u)

/* How long after its start the program goes on. */
#define LIMIT_MS 120000u

struct disk_sample {
    uint64_t reads;     /* sectors read */
    uint64_t writes;    /* sectors written */
    unsigned long busy; /* requests in progress */
};

struct reader {
    struct disk_sample seen; /* disk counts at the last look */
    uint64_t other_reads;    /* sectors read for others in the current window */
    uint64_t other_writes;   /* sectors written in the current window */
    uint64_t window;         /* start of the accounting window, in now_ms */
    uint64_t bytes;          /* asked for since the start */
    uint64_t looked;         /* `bytes` at the last look at the memory */
    uint64_t at;             /* when it last asked or opened a file, in now_ms */
    uint64_t end;            /* when it stops, in now_ms */
    uint64_t map;            /* the last block of the file's map in use, by map_block */
    unsigned files;
    unsigned changed; /* files left out, gone or of another size */
    unsigned errors;  /* files whose runs are not pages of theirs */
    unsigned waits;   /* times it gave way */
    unsigned waited;  /* milliseconds it gave way */
    int trace;        /* print each pause and each rest that was not quiet */
};

/** The milliseconds of the monotonic clock. */
static uint64_t now_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

/** Say whether `name` is a partition of the preceding whole `disk`. */
static int is_partition(const char *name, const char *disk)
{
    size_t len = strlen(disk);

    if (!len || strncmp(name, disk, len) != 0) {
        return 0;
    }
    name += len;
    if (disk[len - 1] >= '0' && disk[len - 1] <= '9') {
        if (*name != 'p') {
            return 0;
        }
        name++;
    }
    return *name && !name[strspn(name, "0123456789")];
}

/**
 * Give the sectors that the whole disks have transferred since the boot,
 * and the requests in progress, in `*sample`. A partition's line,
 * whose name begins with its disk's, and a loop device's count what the
 * disk's line counts too. Returns -1 when no disk can be read, otherwise 0.
 */
static int disk_sample(struct disk_sample *sample)
{
    char line[512], name[64], disk[64] = "";
    int rc = 0;
    FILE *f = fopen("/proc/diskstats", "r");

    memset(sample, 0, sizeof(*sample));
    while (f && fgets(line, sizeof(line), f)) {
        uint64_t reads, writes;
        unsigned long flight;

        if (sscanf(line, "%*u %*u %63s %*u %*u %" SCNu64 " %*u %*u %*u %" SCNu64 " %*u %lu", name,
                   &reads, &writes, &flight) != 4 ||
            strncmp(name, "loop", 4) == 0 || is_partition(name, disk)) {
            continue;
        }
        strcpy(disk, name);
        sample->reads += reads;
        sample->writes += writes;
        sample->busy += flight;
    }
    if (!f || !*disk || ferror(f)) {
        rc = -1;
    }
    if (f) {
        fclose(f);
    }
    return rc;
}

/** Say whether a quarter of the memory is free. False when /proc/meminfo
 * cannot be read. */
static int memory_is_plenty(void)
{
    char line[128];
    unsigned long total = 0, spare = 0;
    FILE *f = fopen("/proc/meminfo", "r");

    while (f && fgets(line, sizeof(line), f)) {
        sscanf(line, "MemTotal: %lu", &total);
        sscanf(line, "MemFree: %lu", &spare);
    }
    if (f) {
        fclose(f);
    }
    return total && spare >= total / 4;
}

/** Whether others transferred too much for the disks to be quiet. */
static int active(uint64_t reads, uint64_t writes)
{
    return reads > OTHER_READS || writes > OTHER_WRITES;
}

/** Trace the look that begins a pause, or a rest that was not quiet: what the
 * disks did since `was`, `own` sectors of it at most still this program's. */
static void trace_activity(const struct reader *r, const char *event, const struct disk_sample *was,
                           uint64_t own, uint64_t reads, uint64_t writes, int late,
                           uint64_t elapsed)
{
    if (r->trace) {
        fprintf(stderr,
                "read-ahead: %s: busy %lu, read %" PRIu64 ", wrote %" PRIu64
                " sectors, own left %" PRIu64 ", other reads %" PRIu64 ", writes %" PRIu64
                ", late %d, %" PRIu64 " ms\n",
                event, r->seen.busy, r->seen.reads - was->reads, r->seen.writes - was->writes, own,
                reads, writes, late, elapsed);
    }
}

/** Take `reads` sectors from `*own`, those that this program asked for and has
 * not seen read, and return the ones beyond it. */
static uint64_t beyond(uint64_t *own, uint64_t reads)
{
    uint64_t mine = reads < *own ? reads : *own;

    *own -= mine;
    return reads - mine;
}

/**
 * Rest for QUIET_MS at a time until the disks were quiet in one rest that
 * ended on time. `own` is the most sectors that a request of this program's
 * may still bring. Returns 0, -1 when memory is no longer plenty, -2 if the
 * disk counts cannot be read, or -3 at the time limit.
 */
static int wait_quiet(struct reader *r, uint64_t own)
{
    const struct timespec half = {0, QUIET_MS * 1000000L};
    struct disk_sample was;
    uint64_t start, now, reads, writes;
    int again, late;

    do {
        was = r->seen;
        start = now_ms();
        nanosleep(&half, NULL);
        now = now_ms();
        if (now >= r->end) {
            return -3;
        }
        if (disk_sample(&r->seen) != 0) {
            return -2;
        }
        if (!memory_is_plenty()) {
            return -1;
        }
        reads = beyond(&own, r->seen.reads - was.reads);
        writes = r->seen.writes - was.writes;
        own = 0;
        late = now - start > QUIET_MS + LATE_MS;
        again = r->seen.busy || active(reads, writes) || late;
        if (again) {
            trace_activity(r, "rest", &was, own, reads, writes, late, now - start);
        }
    } while (again);
    r->other_reads = 0;
    r->other_writes = 0;
    r->window = now;
    return 0;
}

/**
 * Look until the disks have no request in progress, which ends those that this
 * program made, and give way to others when they transfer too much meanwhile
 * or LATE_MS pass. `own` is the most sectors that it has asked for since the
 * last look, and what is read beyond them is others', since the kernel reads
 * nothing for it that it has not asked for. A request that ends leaves the
 * count of those in progress just before its sectors are counted, so fewer
 * sectors than `own` are the pages that memory had only when the next look
 * finds no more. Returns what wait_quiet does.
 */
static int give_way(struct reader *r, uint64_t own)
{
    const struct timespec step = {0, STEP_US * 1000L};
    struct disk_sample was;
    uint64_t now, start;
    int idle = 0, late, rc;

    do {
        if (r->seen.busy) {
            nanosleep(&step, NULL);
        }
        was = r->seen;
        if (disk_sample(&r->seen) != 0) {
            return -2;
        }
        now = now_ms();
        if (now >= r->end) {
            return -3;
        }
        if (now - r->window >= QUIET_MS) {
            r->window = now;
            r->other_reads = 0;
            r->other_writes = 0;
        }
        r->other_reads += beyond(&own, r->seen.reads - was.reads);
        r->other_writes += r->seen.writes - was.writes;
        late = now - r->at > LATE_MS;
        if (late || active(r->other_reads, r->other_writes)) {
            trace_activity(r, "pause", &was, own, r->other_reads, r->other_writes, late,
                           now - r->at);
            start = now;
            rc = wait_quiet(r, own);
            r->waits++;
            r->waited += (unsigned)(now_ms() - start);
            return rc;
        }
        idle = r->seen.busy ? 0 : idle + 1;
    } while (idle == 0 || (idle == 1 && own > 0));
    return 0;
}

/** Give the block of a file's map that names page `page`, counted from 1, or 0
 * for the inode itself. */
static uint64_t map_block(uint64_t page)
{
    return page < DIRECT ? 0 : 1 + (page - DIRECT) / MAP_PAGES;
}

/**
 * Give the most sectors of the map that a request for the pages `first` to
 * `last` may bring, when the file's requests go upwards: those of each block of
 * the map that no earlier one used, and of the one above them all.
 */
static uint64_t map_sectors(struct reader *r, uint64_t first, uint64_t last)
{
    uint64_t from = map_block(first), to = map_block(last), sum = 0;

    if (from <= r->map) {
        from = r->map + 1;
    }
    if (to >= from) {
        sum = (to - from + 1) * MAP_SECTORS + (to > 1 && r->map <= 1 ? MAP_RUN : 0);
        r->map = to;
    }
    return sum;
}

/**
 * Have the kernel read `count` pages of `fd` from page `first`, of a file of
 * `size` bytes, a chunk at a time, and give way after each. POSIX_FADV_WILLNEED
 * reads the pages that memory lacks and returns without waiting for them. A
 * read(2) would wait, and would also start the next 128 KiB at each page that
 * an earlier program's reading ahead has marked, under POSIX_FADV_RANDOM too,
 * and mark their first page in turn. Returns 0, 1 when the file has no such
 * pages, or what give_way returned when that is not 0.
 */
static int ask_run(struct reader *r, int fd, uint64_t first, uint64_t count, uint64_t size)
{
    uint64_t pages = (size + PAGE - 1) / PAGE, end = first + count, at;

    if (first >= pages || count > pages - first) {
        return 1;
    }
    for (at = first; at < end; at += CHUNK / PAGE) {
        uint64_t want = end - at < CHUNK / PAGE ? end - at : CHUNK / PAGE;
        uint64_t own = want * (PAGE / SECTOR) + map_sectors(r, at, at + want - 1);
        int rc;

        r->at = now_ms();
        if (posix_fadvise(fd, (off_t)(at * PAGE), (off_t)(want * PAGE), POSIX_FADV_WILLNEED) != 0) {
            return 1;
        }
        r->bytes += want * PAGE;
        rc = give_way(r, own);
        if (rc == 0 && r->bytes - r->looked >= MEMORY_STEP) {
            r->looked = r->bytes;
            rc = memory_is_plenty() ? 0 : -1;
        }
        if (rc != 0) {
            return rc;
        }
    }
    return 0;
}

/** Open a file named by a list, keeping the walk within its source root. */
static int open_file(const char *path)
{
    static const char *const roots[] = {"/nix/store", "/run/rach2-gnu"};
    struct open_how how = {0};
    unsigned i;

    how.flags = O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK;
    how.resolve = RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS | RESOLVE_NO_XDEV;
    for (i = 0; i < sizeof(roots) / sizeof(roots[0]); i++) {
        size_t len = strlen(roots[i]);
        int dir, fd;

        if (strncmp(path, roots[i], len) != 0 || path[len] != '/') {
            continue;
        }
        dir = open(roots[i], O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (dir < 0) {
            return -1;
        }
        fd = syscall(SYS_openat2, dir, path + len + 1, &how, sizeof(how));
        close(dir);
        return fd;
    }
    return -1;
}

/**
 * Ask for the runs `runs` of the file `path`, whose size must be `size`.
 * Returns 0, -1 when memory is no longer plenty, -2 if the disk counts cannot
 * be read, or -3 at the time limit.
 */
static int read_file(struct reader *r, const char *path, uint64_t size, char *runs)
{
    struct stat st;
    char *run;
    int fd, rc = 0;

    if (!memory_is_plenty()) {
        return -1;
    }
    fd = open_file(path);

    if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || (uint64_t)st.st_size != size) {
        r->changed++;
        if (fd >= 0) {
            close(fd);
        }
        return 0;
    }
    r->files++;
    r->map = 0;
    r->at = now_ms();
    /* The path's own blocks are not another's reads. */
    if (disk_sample(&r->seen) != 0) {
        close(fd);
        return -2;
    }
    if (r->seen.busy) {
        rc = give_way(r, 0);
    }
    for (run = strtok(runs, ","); run && rc == 0; run = strtok(NULL, ",")) {
        uint64_t first, count;

        if (sscanf(run, "%" SCNu64 "+%" SCNu64, &first, &count) == 2) {
            rc = ask_run(r, fd, first, count, size);
        } else {
            rc = 1;
        }
    }
    close(fd);
    if (rc > 0) {
        r->errors++;
    }
    return rc < 0 ? rc : 0;
}

/**
 * Ask for what the list `path` names and say what it was. Returns 0, 1 when the
 * list cannot be read or names pages that a file does not have, -1 when memory
 * is no longer plenty, -2 if the disk counts cannot be read, or -3 at the time
 * limit.
 */
static int read_list(struct reader *r, const char *path)
{
    struct reader was = *r;
    const char *name = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
    uint64_t start = now_ms();
    char *line = NULL;
    size_t room = 0;
    ssize_t len;
    int rc = 0;
    FILE *f = fopen(path, "re");

    if (!f) {
        fprintf(stderr, "read-ahead: %s: %s\n", path, strerror(errno));
        return 1;
    }
    while (rc == 0 && (len = getline(&line, &room, f)) > 0) {
        char *runs, *file;
        unsigned gone;

        line[strcspn(line, "\n")] = 0;
        if (line[0] == '#') {
            if (sscanf(line, "# %u files left out at build time", &gone) == 1 && gone) {
                fprintf(stderr, "read-ahead: %s: %u files left out at build time\n", name, gone);
            }
            continue;
        }
        runs = strchr(line, ' ');
        file = runs ? strchr(runs + 1, ' ') : NULL;
        if (!file) {
            continue;
        }
        *runs++ = 0;
        *file++ = 0;
        rc = read_file(r, file, strtoull(line, NULL, 10), runs);
    }
    free(line);
    if (ferror(f)) {
        fprintf(stderr, "read-ahead: %s: cannot finish reading list\n", name);
        rc = 1;
    }
    fclose(f);
    fprintf(stderr,
            "read-ahead: %s: %" PRIu64 " MiB of %u files in %" PRIu64
            " ms, %u left out, %u bad lines, gave way %u times for %u ms\n",
            name, (r->bytes - was.bytes) >> 20, r->files - was.files, now_ms() - start,
            r->changed - was.changed, r->errors - was.errors, r->waits - was.waits,
            r->waited - was.waited);
    return rc < 0 ? rc : rc || r->errors != was.errors;
}

/** Ask for what each list of the arguments names in turn, once the disks
 * rest. */
int main(int argc, char **argv)
{
    struct reader r = {0};
    int i, rc, lock = -1, status = 0;

    if (argc < 2 || argv[1][0] == '-') {
        fprintf(stderr, "usage: rach2-read-ahead LIST...\n");
        return 2;
    }
    if (getenv("RACH2_READ_AHEAD_LOCK")) {
        lock = open("/run/rach2-read-ahead.lock", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB) != 0) {
            if (lock >= 0 && errno == EWOULDBLOCK) {
                fprintf(stderr, "read-ahead: another reader is running\n");
                return 0;
            }
            fprintf(stderr, "read-ahead: lock: %s\n", strerror(errno));
            return 1;
        }
    }
    r.trace = getenv("RACH2_READ_AHEAD_TRACE") != NULL;
    r.end = now_ms() + LIMIT_MS;
    rc = !memory_is_plenty() ? -1 : disk_sample(&r.seen) != 0 ? -2 : wait_quiet(&r, 0);
    for (i = 1; i < argc && rc >= 0; i++) {
        rc = read_list(&r, argv[i]);
        status |= rc > 0;
    }
    if (rc == -1) {
        fprintf(stderr, "read-ahead: stopped: less than a quarter of the memory is free\n");
    } else if (rc == -2) {
        fprintf(stderr, "read-ahead: stopped: cannot read disk counts\n");
        status = 1;
    } else if (rc == -3) {
        fprintf(stderr, "read-ahead: stopped: two minutes have passed\n");
    }
    if (lock >= 0) {
        close(lock);
    }
    return status || r.errors != 0;
}
