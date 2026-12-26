/**
 * growroot_hosttest.c: the table sector utils/growroot.c checks and writes
 * to grow the root partition, its GUID table bound, and its measurements.
 *
 * host-deps: utils/gptdisk.c
 *
 * The source is included with its system calls replaced. Device calls are
 * answered from memory and the /proc files from temporary host streams. The
 * table reread fails with EBUSY, stopping the run after the write, or
 * succeeds and publishes the new size. A run that gets past the table forks
 * real children, and the replacement `execve` changes counters shared with
 * the parent for each tool it stands for, apart from the calls that measure
 * them, and writes the log of problems that the first check is to have.
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static unsigned char initial[512], current[512], written[512];
static int read_fault, writer_reads, writes, rereads, failures, opens;
static int complete;         /* nonzero: the reread succeeds and the run completes */
static int filled;           /* nonzero: the entry has its last size before the run */
static const char *problems; /* what the first check logs, or NULL */
static int check_status;     /* and its exit status */
static const char *repair;   /* the argument the second check must have */
static pid_t parent_pid;

/* The machine's counters, in a mapping the forked children share. */
static struct counters {
    unsigned long long us, commands, flushes; /* the clock in microseconds */
    int tools, bad_args;                      /* tools run; wrong arguments */
} *meter;

#define CHECK(condition, detail)                                  \
    do {                                                          \
        if (!(condition)) {                                       \
            fprintf(stderr, "growroot-test: fail: %s\n", detail); \
            failures++;                                           \
        }                                                         \
    } while (0)

/** Open `path` as a temporary stream holding the inventory from before the
 *  writer opened the device: /proc/meminfo, or /proc/disk with the root's
 *  length grown once a completed reread published it, and the disk
 *  counters. Exits with status 2 when no stream can be made. */
static FILE *fake_fopen(const char *path, const char *mode)
{
    FILE *f = tmpfile();

    CHECK(strcmp(mode, "r") == 0, "proc files are only read");
    if (!f) {
        perror("growroot-test: tmpfile");
        exit(2);
    }
    if (strcmp(path, "/proc/meminfo") == 0) {
        fputs("MemTotal: 65536 kB\n", f);
    } else if (strcmp(path, "/proc/disk") == 0) {
        fprintf(f,
                "disk 0 ahci 0 131072 mbr fixture\n"
                "part 0 1 2048 %u mbr:83\n"
                "disk-commands %llu\ndisk-flushes %llu\n",
                filled || (complete && rereads) ? 129024u : 16384u, meter->commands,
                meter->flushes);
    } else {
        CHECK(0, "only the memory and disk inventories are opened");
    }
    rewind(f);
    return f;
}

/** Open a device as a descriptor the replacements know: 10 for the disk
 *  read during discovery, 12 for the disk opened to write, and 11 for the
 *  root partition, read for its ext2 magic. The writer's has O_DSYNC, so that
 *  each write is on the medium before the next. Counts open descriptors. */
static int fake_open(const char *path, int flags, ...)
{
    opens++;
    if (strcmp(path, "/dev/disk0") == 0) {
        CHECK(flags == O_RDONLY || flags == (O_RDWR | O_DSYNC),
              "the disk is opened to read, or to write with O_DSYNC");
        return flags == O_RDONLY ? 10 : 12;
    }
    CHECK(strcmp(path, "/dev/disk0p1") == 0 && flags == O_RDONLY,
          "the ext2 magic is read from the selected partition");
    return 11;
}

/** Read one sector: a superblock with the ext2 magic from the partition,
 *  `initial` for discovery and `current` for the writer. With `read_fault`
 *  1 the writer's first read fails with EIO, and with 2 it is a byte short;
 *  a later read succeeds. */
static ssize_t fake_read(int fd, void *buffer, size_t size)
{
    unsigned char *bytes = buffer;

    CHECK(size == 512, "each device read requests one sector");
    if (fd == 11) {
        memset(bytes, 0, size);
        bytes[56] = 0x53;
        bytes[57] = 0xEF;
    } else if (fd == 10) {
        memcpy(bytes, initial, size);
    } else {
        CHECK(fd == 12, "only the writer reads the current table");
        writer_reads++;
        if (writer_reads == 1 && read_fault == 1) {
            errno = EIO;
            return -1;
        }
        memcpy(bytes, current, size);
        if (writer_reads == 1 && read_fault == 2) {
            return 511;
        }
    }
    return (ssize_t)size;
}

/** Keep the only device write in `written`, and charge it three commands,
 *  a flush and 20 ms to the counters. */
static ssize_t fake_write(int fd, const void *buffer, size_t size)
{
    CHECK(fd == 12 && size == 512, "only a whole MBR sector is written");
    writes++;
    meter->commands += 3;
    meter->flushes++;
    meter->us += 20000;
    memcpy(written, buffer, size);
    return (ssize_t)size;
}

/** Accept the magic read's offset and rewinds of the table descriptor. */
static off_t fake_lseek(int fd, off_t offset, int whence)
{
    CHECK(whence == SEEK_SET && ((fd == 11 && offset == 1024) || (fd == 12 && offset == 0)),
          "device seeks use the superblock or the first sector");
    return offset;
}

/** The table reread, BLKRRPART (0x125F), charged two commands and 10 ms:
 *  it publishes the larger partition when `complete` is set and fails with
 *  EBUSY otherwise. */
static int fake_ioctl(int fd, unsigned long request, ...)
{
    CHECK(fd == 12 && request == 0x125Fu, "the kernel is asked to reread the table");
    rereads++;
    meter->commands += 2;
    meter->us += 10000;
    if (complete) {
        return 0;
    }
    errno = EBUSY;
    return -1;
}

/** Count releases of the three substituted descriptors, and close an end of
 *  the pipe that the problems go through. */
static int fake_close(int fd)
{
    if (fd < 10 || fd > 12) {
        return close(fd);
    }
    opens--;
    return 0;
}

/** The monotonic clock, from `meter->us`, which advances only when a model
 *  operation does work. */
static int fake_clock_gettime(clockid_t id, struct timespec *t)
{
    CHECK(id == CLOCK_MONOTONIC, "measurement uses the monotonic clock");
    t->tv_sec = (time_t)(meter->us / 1000000);
    t->tv_nsec = (long)(meter->us % 1000000) * 1000;
    return 0;
}

/** Say whether `args` are the words of `want`, both ended by NULL. */
static int same_words(char *const args[], const char *const want[])
{
    int i;

    for (i = 0; args[i] != NULL && want[i] != NULL; i++) {
        if (strcmp(args[i], want[i]) != 0) {
            return 0;
        }
    }
    return args[i] == NULL && want[i] == NULL;
}

/**
 * Say whether the check that writes nothing was started as growroot must start
 * it, and write the row's `problems` to the log that its words name.
 */
static int readonly_check(const char *path, char *const args[])
{
    char text[64];
    const char *const want[] = {"e2fsck", "-E", text, "-fn", "/dev/disk0p1", NULL};
    int log = -1;

    if (args[0] == NULL || args[1] == NULL || args[2] == NULL ||
        sscanf(args[2], "problem_log=/proc/self/fd/%d", &log) != 1) {
        return 0;
    }
    snprintf(text, sizeof(text), "problem_log=/proc/self/fd/%d", log);
    return strcmp(path, "/sbin/e2fsck") == 0 && same_words(args, want) &&
           (!problems || dprintf(log, "%s", problems) > 0);
}

/**
 * Stand for a tool in a forked child: the first call must run `e2fsck -fn`
 * on the root with a problem log in an open descriptor, the second e2fsck
 * with `repair`, the third `resize2fs`. The first writes `problems` to its
 * log and exits with `check_status`, the others exit 0. Each charges its own
 * commands, flushes and time to the shared counters; a call with other
 * arguments, or from the parent, is counted in `bad_args` and exits 125. The
 * parent sees the counts only through the shared mapping, once `waitpid` has
 * collected the child.
 */
static int fake_execve(const char *path, char *const args[], char *const env[])
{
    const char *const mend[] = {"e2fsck", repair, "/dev/disk0p1", NULL};
    const char *const grow[] = {"resize2fs", "/dev/disk0p1", NULL};
    int n = meter->tools;
    int ok = getpid() != parent_pid && env != NULL;

    if (n == 0) {
        ok = ok && readonly_check(path, args);
    } else if (n == 1) {
        ok = ok && strcmp(path, "/sbin/e2fsck") == 0 && same_words(args, mend);
    } else {
        ok = ok && n == 2 && strcmp(path, "/sbin/resize2fs") == 0 && same_words(args, grow);
    }
    if (!ok) {
        meter->bad_args++;
        _exit(125);
    }
    meter->commands += n == 0 ? 7 : n == 1 ? 11 : 17;
    meter->flushes += n == 0 ? 0 : n == 1 ? 2 : 3;
    meter->us += n == 0 ? 40000 : n == 1 ? 50000 : 60000;
    meter->tools++;
    _exit(n == 0 ? check_status : 0);
}

#define clock_gettime fake_clock_gettime
#define execve        fake_execve
#define fopen         fake_fopen
#define open          fake_open
#define read          fake_read
#define write         fake_write
#define lseek         fake_lseek
#define ioctl         fake_ioctl
#define close         fake_close
#define main          growroot_main
#include "growroot.c"
#undef main
#undef close
#undef ioctl
#undef lseek
#undef write
#undef read
#undef open
#undef fopen
#undef execve
#undef clock_gettime

/** Store `value` little-endian in the four bytes at `p`, written apart from
 *  growroot's own code. */
static void put32(unsigned char *p, unsigned long value)
{
    int i;

    for (i = 0; i < 4; i++) {
        p[i] = (unsigned char)(value >> (i * 8));
    }
}

/** Reset discovery and device state for an MBR disk of 64 MiB with an 8 MiB
 *  Linux partition at sector 2048, and the counters to their start. */
static void fixture(void)
{
    memset(initial, 0, sizeof(initial));
    memset(initial, 0x5A, 440);
    put32(initial + 440, 1);
    initial[446 + 4] = 0x83;
    put32(initial + 446 + 8, 2048);
    put32(initial + 446 + 12, 16384);
    initial[510] = 0x55;
    initial[511] = 0xAA;
    memcpy(current, initial, sizeof(current));
    memset(written, 0, sizeof(written));
    read_fault = writer_reads = writes = rereads = opens = complete = 0;
    filled = check_status = 0;
    problems = NULL;
    repair = "-fp";
    memset(meter, 0, sizeof(*meter));
    meter->us = 1000000;
    meter->commands = 100;
    meter->flushes = 20;
    nparts = ndisks = 0;
    memset(parts, 0, sizeof(parts));
    memset(disk_sectors, 0, sizeof(disk_sectors));
    memset(disk_table, 0, sizeof(disk_table));
}

/** Run growroot on the root by MBR id, require it to stop with status 1, at
 *  the failed reread or at a check, and require every descriptor closed. */
static void invoke(void)
{
    char *args[] = {"growroot", "MBRID=1,1", NULL};

    CHECK(growroot_main(2, args) == 1, "validation or the simulated busy disk stops the run");
    CHECK(opens == 0, "all device descriptors close");
}

/** Run growroot and require that it neither wrote nor asked for a reread;
 *  `detail` names the row. */
static void refused(const char *detail)
{
    invoke();
    CHECK(writes == 0 && rereads == 0, detail);
}

/** Run growroot with `--measure` to completion, its standard output
 *  captured, and compare each of the eight measurement lines, before and
 *  after each of four phases, with the counters the model operations
 *  changed apart from growroot's `measured`. Exits with status 2 when the
 *  output cannot be captured. */
static void measured_run(void)
{
    static const unsigned long long times[] = {1000000, 1030000, 1030000, 1070000,
                                               1070000, 1120000, 1120000, 1180000};
    static const unsigned commands[] = {100, 105, 105, 112, 112, 123, 123, 140};
    static const unsigned flushes[] = {20, 21, 21, 21, 21, 23, 23, 26};
    static const char *phases[] = {"table", "check-readonly", "check-repair", "resize"};
    char *args[] = {"growroot", "MBRID=1,1", "--measure", NULL};
    char line[512], phase[32], edge[16], extra;
    unsigned long long us, cmd, flush;
    FILE *output = tmpfile();
    int saved, rc, n = 0;

    if (!output || fflush(stdout) || (saved = dup(STDOUT_FILENO)) < 0 ||
        dup2(fileno(output), STDOUT_FILENO) < 0) {
        perror("growroot-test: capture");
        exit(2);
    }
    fixture();
    complete = 1;
    rc = growroot_main(3, args);
    fflush(stdout);
    if (dup2(saved, STDOUT_FILENO) < 0) {
        perror("growroot-test: restore stdout");
        exit(2);
    }
    close(saved);
    CHECK(rc == 0 && meter->tools == 3 && meter->bad_args == 0 && opens == 0,
          "the measured run completes table publication and all three children");
    rewind(output);
    while (fgets(line, sizeof(line), output)) {
        if (strncmp(line, "growroot: measure:", 18) != 0) {
            continue;
        }
        rc = sscanf(line,
                    "growroot: measure: %31s %15s monotonic-us %llu "
                    "disk-commands %llu disk-flushes %llu %c",
                    phase, edge, &us, &cmd, &flush, &extra);
        CHECK(rc == 5 && n < 8, "eight complete measurement records");
        if (rc == 5 && n < 8) {
            CHECK(strcmp(phase, phases[n / 2]) == 0 &&
                      strcmp(edge, n % 2 ? "after" : "before") == 0,
                  "measurement edges follow the operation order");
            CHECK(us == times[n] && cmd == commands[n] && flush == flushes[n],
                  "phase samples match the independent operation counters");
        }
        n++;
    }
    CHECK(n == 8, "all four phases are measured");
    fclose(output);
}

/**
 * Run growroot over the volume of a row: `again` says that the entry has its
 * size already, `status` and `log` what the first check ends with and logs,
 * and `second` the argument of the second check, or NULL when the run must
 * stop with status 1 after the first. The table is written only on a first
 * run.
 */
static void volume(const char *row, int again, int status, const char *log, const char *second)
{
    char *args[] = {"growroot", "MBRID=1,1", NULL};
    int rc;

    fixture();
    complete = 1;
    filled = again;
    if (again) {
        put32(initial + 446 + 12, 129024);
        memcpy(current, initial, sizeof(current));
    }
    problems = log;
    check_status = status;
    repair = second ? second : "";
    fflush(stdout);
    rc = growroot_main(2, args);
    CHECK(rc == (second ? 0 : 1) && meter->tools == (second ? 3 : 1) && meter->bad_args == 0, row);
    CHECK(writes == !again && opens == 0, "only a first run writes the table");
}

/**
 * Judge volumes by the problems e2fsck logs. The first log is that of a grow
 * stopped inside resize2fs: the resize inode, pass 5 and the clock.
 */
static void volumes(void)
{
#define CUT                                                            \
    "<problem_log time=\"1\">\n<header code=\"0x010000\"/>\n"          \
    "<problem code=\"0x000030\" answer=\"0\" ino=\"7\"/>\n"            \
    "<problem code=\"0x000031\" answer=\"0\"/>\n"                      \
    "<problem code=\"0x01000e\" answer=\"0\" ino=\"7\" blk=\"99\"/>\n" \
    "<problem code=\"0x05000d\" answer=\"0\" ino=\"3\" ino2=\"4\"/>\n"
    static const char other[] =
        CUT "<problem code=\"0x01000e\" answer=\"0\" ino=\"12\" ino2=\"7\"/>\n";
    static const char name[] = CUT "<problem code=\"0x020004\" answer=\"0\" ino=\"7\"/>\n";
    static const char clock[] = "<problem code=\"0x000032\" answer=\"0\"/>\n";

    volume("what a cut grow leaves is mended by the next run", 1, 4, CUT, "-fy");
    volume("so is a resize inode that the check passes with status 0", 1, 0, CUT, "-fy");
    volume("a first run mends nothing", 0, 4, CUT, NULL);
    volume("a wrong block of a file is refused", 1, 4, other, NULL);
    volume("a wrong name is refused", 1, 4, name, NULL);
    volume("a check that did not end is refused", 1, 12, CUT, NULL);
    volume("a failure that logs nothing is refused", 1, 4, NULL, NULL);
    volume("a sound volume is grown again without a repair", 1, 0, NULL, "-fp");
    volume("a clock that is behind is no fault", 1, 0, clock, "-fp");
#undef CUT
}

/** Put entry `n` of `t` over sectors `first` to `last`, used, or clear it
 *  when `last` is below `first`. */
static void gpt_entry(struct gptdisk *t, int n, unsigned long long first, unsigned long long last)
{
    unsigned char *e = gptdisk_entry(t, n);

    memset(e, 0, 128);
    if (last >= first) {
        memset(e, 0xAF, 16);
        gptdisk_put64(e + 32, first);
        gptdisk_put64(e + 40, last);
    }
}

/**
 * Bound a GUID table's root, entry 3 over sectors 2048 to 18431 of 131072,
 * by the entries beside it: one starting in the root and ending past it lies
 * in the growth and stops the grow; one after it bounds the growth; with
 * neither, the growth reaches the backup array at the disk's end.
 */
static void gpt_bounds(void)
{
    static struct gptdisk t;
    unsigned long long limit = 0;

    memset(&t, 0, sizeof(t));
    t.sectors = 131072;
    t.entries = 128;
    t.entry_size = 128;
    gpt_entry(&t, 1, 34, 2047);
    gpt_entry(&t, 3, 2048, 18431);
    gpt_entry(&t, 4, 18000, 32767);
    CHECK(gpt_limit(&t, 3, 18432, &limit) == 4,
          "an entry from inside the root into the space after it stops the grow");
    gpt_entry(&t, 4, 18432, 32767);
    CHECK(gpt_limit(&t, 3, 18432, &limit) == 0 && limit == 18432,
          "an entry right after the root bounds the growth");
    gpt_entry(&t, 4, 1, 0);
    CHECK(gpt_limit(&t, 3, 18432, &limit) == 0 && limit == 131072 - 1 - 32,
          "with none after it, the growth reaches the backup array");
}

/**
 * Run the rows: a valid table written once, from the sector the writer
 * checked, with only the root's length and ending CHS bytes changed; a
 * failed or short writer read; and a changed disk id, signature, partition
 * type, start or length, or a new or extended partition in the space to
 * grow into, each of which stops the run before the write. Then the rows of
 * `measured_run`, `volumes` and `gpt_bounds`. Returns 0 when every check
 * passed, 1 when one failed, and 2 when the shared counters cannot be made.
 */
int main(void)
{
    unsigned char expected[512];
    int fault;
    FILE *shared = tmpfile();

    if (!shared || ftruncate(fileno(shared), sizeof(*meter)) != 0) {
        perror("growroot-test: shared counters");
        return 2;
    }
    meter = mmap(NULL, sizeof(*meter), PROT_READ | PROT_WRITE, MAP_SHARED, fileno(shared), 0);
    if (meter == MAP_FAILED) {
        perror("growroot-test: mmap");
        return 2;
    }
    parent_pid = getpid();

    fixture();
    memcpy(expected, initial, sizeof(expected));
    expected[446 + 5] = 0xFE;
    expected[446 + 6] = expected[446 + 7] = 0xFF;
    put32(expected + 446 + 12, 129024);
    invoke();
    CHECK(writer_reads == 1, "the writer uses the sector it checked without rereading");
    CHECK(writes == 1 && rereads == 1, "a valid table is written and reread once");
    CHECK(memcmp(written, expected, sizeof(expected)) == 0,
          "only the target length and ending CHS bytes change");
    for (fault = 1; fault <= 2; fault++) {
        fixture();
        read_fault = fault;
        refused("a failed or short writer read makes no write");
    }
    fixture();
    current[440] ^= 1;
    refused("a changed disk identity makes no write");
    fixture();
    current[510] = 0;
    refused("an invalid MBR signature makes no write");
    fixture();
    current[446 + 4] = 0x0C;
    refused("a changed partition type makes no write");
    fixture();
    put32(current + 446 + 8, 4096);
    refused("a changed partition start makes no write");
    fixture();
    put32(current + 446 + 12, 32768);
    refused("a changed partition length makes no write");
    fixture();
    current[462 + 4] = 0x83;
    put32(current + 462 + 8, 20000);
    put32(current + 462 + 12, 4096);
    refused("a new partition in the grow space makes no write");
    fixture();
    current[462 + 4] = 0x0F;
    put32(current + 462 + 8, 20000);
    put32(current + 462 + 12, 4096);
    refused("an extended partition in the grow space makes no write");
    measured_run();
    volumes();
    gpt_bounds();
    munmap(meter, sizeof(*meter));
    fclose(shared);
    if (failures) {
        return 1;
    }
    puts("growroot-test: result: ten table cases, nine volumes, three GUID table bounds and four "
         "measured phases passed");
    return 0;
}
