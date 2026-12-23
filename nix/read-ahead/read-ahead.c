/*
 * read-ahead.c: rach2-read-ahead, which reads the parts of files that
 * programs read as they start into the page cache, while nobody else reads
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

/* The most file data that one read asks for. */
#define CHUNK (128u * 1024u)

/* The most sectors that the kernel reads ahead of a chunk. A page in memory can
 * carry the mark that an earlier program's reading ahead left on it. A read
 * that meets the mark starts the next window of up to 128 KiB,
 * POSIX_FADV_RANDOM or not, and marks that window's first page in turn, so the
 * next chunk's read starts one too, and so on to the file's end. */
#define AHEAD (128u * 1024u / SECTOR)

/* An inode of ext2 names the first 12 blocks of its file, and each block of
 * its map 1024 more, or 1024 blocks of the map. The cache of the disk's blocks
 * fills a run of 128 KiB when it lacks one of them. */
#define DIRECT      12u
#define MAP_PAGES   1024u
#define MAP_SECTORS (128u * 1024u / SECTOR)

/* Sectors of other reads and writes allowed in a quiet half second.
 * Small writes can also read the file's metadata. */
#define OTHER_READS  64u
#define OTHER_WRITES 256u

/* While a request is in progress, or more came than was asked for, it looks
 * again after each STEP_MS, for PROBE_MS at most. */
#define STEP_MS  1
#define PROBE_MS 20

/* How long the disks must rest from sustained activity before it goes on. */
#define QUIET_MS 500

/* A read of a chunk, or a rest, that takes so much longer than it should says
 * that others keep the processors or the disk busy. In the idle class a thread
 * then waits for its turn, and a read may hold a lock of the file meanwhile. */
#define LATE_MS 20

/* The bytes read between two looks at the free memory. */
#define MEMORY_STEP (1024u * 1024u)

/* How long after its start the program goes on. */
#define LIMIT_MS 120000u

struct disk_sample {
    uint64_t reads;  /* sectors read */
    uint64_t writes; /* sectors written */
    unsigned long busy; /* requests in progress */
};

/* What the disks did during a rest. */
struct moved {
    uint64_t reads;   /* sectors read */
    uint64_t writes;  /* sectors written */
    uint64_t elapsed; /* the rest's length in ms */
    int late;         /* it ended LATE_MS late or more */
};

struct reader {
    struct disk_sample seen; /* disk counts at the last look */
    uint64_t other_reads;  /* unmatched read sectors in the current window */
    uint64_t other_writes; /* write sectors in the current window */
    uint64_t window; /* start of the accounting window, in now_ms */
    uint64_t bytes;  /* read from files since the start */
    uint64_t looked; /* `bytes` at the last look at the memory */
    uint64_t at;     /* when it last looked, in now_ms */
    uint64_t end;    /* when it stops, in now_ms */
    uint64_t map;    /* the last block of the file's map in use, by map_block */
    unsigned files;
    unsigned changed; /* files left out, gone or of another size */
    unsigned errors;  /* files whose reads failed */
    unsigned waits;   /* times it gave way */
    unsigned waited;  /* milliseconds it gave way */
    unsigned probes;  /* times it looked again */
    unsigned probed;  /* milliseconds it looked again */
    int trace;       /* print each look and rest that found others */
};

static unsigned char buffer[CHUNK];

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

/** Trace a look after a read, or a rest, that did not find the disks quiet. */
static void trace_activity(const struct reader *r, const char *event,
                           const struct disk_sample *was, uint64_t elapsed,
                           uint64_t own, uint64_t reads, uint64_t writes, int late)
{
    if (r->trace) {
        fprintf(stderr,
                "read-ahead: %s: busy %lu, read %" PRIu64 ", wrote %" PRIu64
                " sectors, own %" PRIu64 ", other reads %" PRIu64 ", writes %" PRIu64
                ", late %d, %" PRIu64 " ms\n",
                event, r->seen.busy, r->seen.reads - was->reads, r->seen.writes - was->writes,
                own, reads, writes, late, elapsed);
    }
}

/** Take `reads` sectors from `*own`, those that this program may have caused,
 * and return the ones beyond it. */
static uint64_t beyond(uint64_t *own, uint64_t reads)
{
    uint64_t mine = reads < *own ? reads : *own;

    *own -= mine;
    return reads - mine;
}

/** Sleep for `delay` ms and give what the disks did meanwhile in `*m`. Returns
 * 0, -2 if the disk counts cannot be read, or -3 at the time limit. */
static int rest(struct reader *r, unsigned delay, struct moved *m)
{
    const struct timespec t = {0, delay * 1000000L};
    struct disk_sample was = r->seen;
    uint64_t start = now_ms();

    nanosleep(&t, NULL);
    r->at = now_ms();
    if (r->at >= r->end) {
        return -3;
    }
    if (disk_sample(&r->seen) != 0) {
        return -2;
    }
    m->reads = r->seen.reads - was.reads;
    m->writes = r->seen.writes - was.writes;
    m->elapsed = r->at - start;
    m->late = m->elapsed > delay + LATE_MS;
    return 0;
}

/**
 * Rest for QUIET_MS at a time until the disks were quiet in one rest that
 * ended on time. `own` is the most sectors that a request of this program's
 * may still bring. Returns 0, -1 when memory is no longer plenty, -2 if the
 * disk counts cannot be read, or -3 at the time limit.
 */
static int wait_quiet(struct reader *r, uint64_t own)
{
    struct disk_sample was;
    struct moved m;
    uint64_t reads;
    int again, rc;

    do {
        was = r->seen;
        rc = rest(r, QUIET_MS, &m);
        if (rc == 0 && !memory_is_plenty()) {
            rc = -1;
        }
        if (rc != 0) {
            return rc;
        }
        reads = beyond(&own, m.reads);
        own = 0;
        again = r->seen.busy || active(reads, m.writes) || m.late;
        if (again) {
            trace_activity(r, "rest", &was, m.elapsed, m.reads - reads, reads, m.writes, m.late);
        }
    } while (again);
    r->other_reads = 0;
    r->other_writes = 0;
    r->window = r->at;
    return 0;
}

/** Give way to others, by wait_quiet, and account for the whole pause. `late`
 * says whether a read or a rest had ended late. */
static int pause_reader(struct reader *r, uint64_t own, int late)
{
    uint64_t start = now_ms();
    int rc;

    trace_activity(r, "pause", &r->seen, 0, own, r->other_reads, r->other_writes, late);
    rc = wait_quiet(r, own);
    r->waits++;
    r->waited += (unsigned)(now_ms() - start);
    return rc;
}

/**
 * Tell a request of the kernel's reading ahead, which the last read started,
 * from another program's: look each STEP_MS until one of them has passed with
 * no request in progress. Of what the disks read, `own` sectors at most are
 * this program's, and none once no request is in progress, since it asks for
 * nothing meanwhile. Give way when others transfer too much, a step ends late
 * or a request is still in progress after PROBE_MS. Returns what wait_quiet does.
 */
static int probe(struct reader *r, uint64_t own)
{
    uint64_t start = now_ms(), took = 0;
    struct moved m = {0};
    int done = 0, idle, rc;

    while (!done && !m.late && (!r->seen.busy || took < PROBE_MS) &&
           !active(r->other_reads, r->other_writes)) {
        idle = !r->seen.busy;
        if (idle) {
            own = 0;
        }
        rc = rest(r, STEP_MS, &m);
        if (rc != 0) {
            return rc;
        }
        r->other_reads += beyond(&own, m.reads);
        r->other_writes += m.writes;
        done = idle && !r->seen.busy;
        took = r->at - start;
    }
    r->probes++;
    r->probed += (unsigned)took;
    if (done && !m.late && !active(r->other_reads, r->other_writes)) {
        return 0;
    }
    return pause_reader(r, own, m.late);
}

/**
 * Look, after a chunk, at what others do, `asked` being the most sectors that
 * this program has asked for since the last look: give way while they use the
 * disks or keep it waiting. The kernel can have read AHEAD sectors more, which
 * are taken for its own only when probe then sees the disks rest. Returns 0,
 * -1 when memory is no longer plenty, -2 if the disk counts cannot be read, or
 * -3 at the time limit.
 */
static int give_way(struct reader *r, uint64_t asked)
{
    struct disk_sample was = r->seen;
    uint64_t reads, others, start, elapsed, own = asked;
    int late;

    if (disk_sample(&r->seen) != 0) {
        return -2;
    }
    reads = r->seen.reads - was.reads;
    start = now_ms();
    elapsed = start - r->at;
    late = elapsed > LATE_MS;
    if (start >= r->end) {
        return -3;
    }
    r->at = start;
    if (start - r->window >= QUIET_MS) {
        r->window = start;
        r->other_reads = 0;
        r->other_writes = 0;
    }
    if (r->bytes - r->looked >= MEMORY_STEP) {
        r->looked = r->bytes;
        if (!memory_is_plenty()) {
            return -1;
        }
    }
    others = beyond(&own, reads);
    r->other_writes += r->seen.writes - was.writes;
    if (!r->seen.busy && !late && !active(r->other_reads + others, r->other_writes)) {
        r->other_reads += others;
        return 0;
    }
    own = asked + AHEAD;
    r->other_reads += beyond(&own, reads);
    trace_activity(r, "look", &was, elapsed, asked, r->other_reads, r->other_writes, late);
    return late ? pause_reader(r, own, late) : probe(r, own);
}

/** Give the block of a file's map that names page `page`, counted from 1, or 0
 * for the inode itself. */
static uint64_t map_block(uint64_t page)
{
    return page < DIRECT ? 0 : 1 + (page - DIRECT) / MAP_PAGES;
}

/**
 * Give the most sectors of the map that a read of the pages `first` to `last`
 * may bring, when the file's reads go upwards: those of each block of the map
 * that no earlier read used, and of the one above them all.
 */
static uint64_t map_sectors(struct reader *r, uint64_t first, uint64_t last)
{
    uint64_t from = map_block(first), to = map_block(last), sum = 0;

    if (from <= r->map) {
        from = r->map + 1;
    }
    if (to >= from) {
        sum = to - from + 1 + (to > 1 && r->map <= 1);
        r->map = to;
    }
    return sum * MAP_SECTORS;
}

/**
 * Read `count` pages of `fd` from page `first`, a chunk at a time, up to
 * `size` bytes. The disk reads the file's last page whole. Returns 0, 1 on a
 * read error, or what give_way returned when that is not 0.
 */
static int read_run(struct reader *r, int fd, uint64_t first, uint64_t count, uint64_t size)
{
    uint64_t pages = (size + PAGE - 1) / PAGE, at, end;

    if (first >= pages || count > pages - first) {
        return 1;
    }
    at = first * PAGE;
    end = (first + count) * PAGE;
    if (end > size) {
        end = size;
    }

    while (at < end) {
        size_t want = end - at < CHUNK ? (size_t)(end - at) : CHUNK;
        uint64_t own = (want + PAGE - 1) / PAGE * (PAGE / SECTOR) +
                       map_sectors(r, at / PAGE, (at + want - 1) / PAGE);
        ssize_t got = pread(fd, buffer, want, (off_t)at);
        int rc;

        if (got <= 0) {
            return 1;
        }
        at += (uint64_t)got;
        r->bytes += (uint64_t)got;
        rc = give_way(r, own);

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
 * Read the runs `runs` of the file `path`, whose size must be `size`. The
 * file's readahead is off, so that the disk reads what is asked alone.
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
    posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM);
    r->files++;
    r->map = 0;
    /* The path's own blocks are not another's reads. */
    if (disk_sample(&r->seen) != 0) {
        close(fd);
        return -2;
    }
    if (r->seen.busy) {
        trace_activity(r, "open", &r->seen, 0, 0, r->other_reads, r->other_writes, 0);
        rc = probe(r, 0);
    }
    r->at = now_ms();
    for (run = strtok(runs, ","); run && rc == 0; run = strtok(NULL, ",")) {
        uint64_t first, count;

        if (sscanf(run, "%" SCNu64 "+%" SCNu64, &first, &count) == 2) {
            rc = read_run(r, fd, first, count, size);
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
 * Read what the list `path` names and say what it was. Returns 0, 1 when the
 * list cannot be read or a file read fails, -1 when memory is no longer
 * plenty, -2 if the disk counts cannot be read, or -3 at the time limit.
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
            " ms, %u left out, %u read errors, gave way %u times for %u ms"
            ", looked again %u times for %u ms\n",
            name, (r->bytes - was.bytes) >> 20, r->files - was.files, now_ms() - start,
            r->changed - was.changed, r->errors - was.errors, r->waits - was.waits,
            r->waited - was.waited, r->probes - was.probes, r->probed - was.probed);
    return rc < 0 ? rc : rc || r->errors != was.errors;
}

/** Read each list of the arguments in turn, once the disks rest. */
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
