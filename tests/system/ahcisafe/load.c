/*
 * load.c: process 1 of the ahcisafe cases: writers of numbered blocks on an
 * ext2 volume of QEMU's AHCI disk, which the host faults while they write,
 * and the check of every block read back after the fault.
 *
 * The host makes the volume with a file /wK for each writer K of BLOCKS
 * blocks of 4 KiB, each block's sectors holding a record of sequence 0
 * (`record`). Writer K writes its blocks in the order `block_of` gives, its
 * write S holding sequence S. An even writer writes through the page cache
 * and calls fdatasync after every BATCH writes; an odd one opens its file
 * with O_DIRECT, whose write on ext2 ends with the file's fdatasync, and
 * reads each block back at once with O_DIRECT. Each tells the host on the
 * console the last write a successful sync covered, `ahcisafe: acked K S`.
 * A writer stops at its first error and asks fdatasync once more, so that
 * a failed write the page cache took is answered too.
 *
 * Once every writer has stopped, the load says the counters of /proc/disk,
 * then `ahcisafe: stopped`, and waits for the host's line, which the host
 * sends once it has let go of a write it held; it then unmounts the volume,
 * mounts it again read-only and checks every block (`verify`). A boot that
 * finds /started on the volume, which the load makes before its writers
 * start, is the boot after a reset or a power cut: it asks the host for the
 * writes acknowledged before it, as the host read them from the console, and
 * checks the volume against them.
 *
 * The kernel's arguments: `safe.writers=N` (8), `safe.blocks=B` (256),
 * `safe.batch=N` (8), and `safe.writes=N`, the writes after which a writer
 * stops when no fault has come (4000).
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#define VOLUME      "/v"
#define MARKER      VOLUME "/started"
#define BLOCK       4096
#define SECTOR      512
#define PER_BLOCK   (BLOCK / SECTOR)
#define MAGIC       0x41485331u /* "1SHA" read as bytes: the record's first word */
#define STRIDE      37u         /* the step of `block_of`, prime to every BLOCKS */
#define MAX_WRITERS 16

/* What a writer tells the load when it ends, in one write of a pipe. */
struct result {
    int32_t writer;
    int32_t err;    /* errno of the first failed call, or 0 */
    int32_t synced; /* errno of the fdatasync after it, or 0 */
    int32_t pad;
    int64_t acked; /* the last write a successful sync covered */
    int64_t tried; /* the last write begun */
};

static char cmdline[4096];
static long writers, blocks, batch, writes;
/* A pipe holding one byte, which a process takes to write a line of the
 * console, so that the lines of several processes stay whole. */
static int token[2];

/** Power off at once, which ends QEMU; it does not return. */
static void power_off(void)
{
    sync();
    reboot(RB_POWER_OFF);
    _exit(1);
}

/** Write a line of the console, whole, among the load's processes. */
static void __attribute__((format(printf, 1, 2))) say(const char *fmt, ...)
{
    char line[256];
    va_list ap;
    char c;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n < 0 || n >= (int)sizeof(line)) {
        n = (int)sizeof(line) - 1;
    }
    if (read(token[0], &c, 1) != 1) {
        power_off();
    }
    if (write(1, line, (size_t)n) != n) {
        power_off();
    }
    if (write(token[1], "c", 1) != 1) {
        power_off();
    }
}

/** End the load with `ahcisafe: fail: ` and the reason, and power off. */
static void __attribute__((format(printf, 1, 2), noreturn)) fail(const char *fmt, ...)
{
    char why[200];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(why, sizeof(why), fmt, ap);
    va_end(ap);
    say("ahcisafe: fail: %s\n", why);
    power_off();
    _exit(1);
}

/** Fail with `what` and errno's text unless `ok`. */
static void require(int ok, const char *what)
{
    if (!ok) {
        fail("%s: %s", what, strerror(errno));
    }
}

/** The value of the kernel's argument `key`, such as `safe.blocks=`, or
 * `dflt` when the command line has none. */
static long opt(const char *key, long dflt)
{
    const char *at = strstr(cmdline, key);

    return at ? strtol(at + strlen(key), NULL, 10) : dflt;
}

/** The CRC-32 of zlib, which Python's zlib.crc32 computes too, of `len`
 * bytes at `buf`. */
static uint32_t crc32(const void *buf, size_t len)
{
    static uint32_t table[256];
    const unsigned char *p = buf;
    uint32_t crc = 0xFFFFFFFFu;
    uint32_t k;
    int j;

    if (table[1] == 0) {
        for (k = 0; k < 256; k++) {
            uint32_t c = k;

            for (j = 0; j < 8; j++) {
                c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            }
            table[k] = c;
        }
    }
    while (len--) {
        crc = table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

/** Store `v` at `p` little-endian, as check.py reads it on every host. */
static void put32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

/** The little-endian word at `p`. */
static uint32_t get32(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/**
 * Fill the 512 bytes at `p` with the record of writer `w`, block `b`, sector
 * `s` and sequence `seq`: the magic, the four numbers, the sequence in two
 * words, bytes that the numbers choose, so that a sector of another write
 * differs everywhere, and the CRC-32 of the rest in the last word. check.py
 * makes the records of sequence 0 the same way.
 */
static void record(unsigned char *p, uint32_t w, uint32_t b, uint32_t s, uint64_t seq)
{
    uint32_t i;

    put32(p, MAGIC);
    put32(p + 4, w);
    put32(p + 8, b);
    put32(p + 12, s);
    put32(p + 16, (uint32_t)seq);
    put32(p + 20, (uint32_t)(seq >> 32));
    for (i = 24; i < SECTOR - 4; i++) {
        p[i] = (unsigned char)(w * 131u + b * 31u + s * 17u + (uint32_t)seq * 7u + i);
    }
    put32(p + SECTOR - 4, crc32(p, SECTOR - 4));
}

/** The block of its file that writer `w` writes at its write `seq`, 1 on;
 * check.py has the same order. */
static uint32_t block_of(uint32_t w, uint64_t seq)
{
    return (uint32_t)((seq * STRIDE + w * 11u) % (uint64_t)blocks);
}

/** The last write of writer `w` to block `b` at or before its write `acked`,
 * or 0 when none was. */
static uint64_t last_write(uint32_t w, uint32_t b, uint64_t acked)
{
    uint64_t first;

    for (first = 1; first <= (uint64_t)blocks; first++) {
        if (block_of(w, first) == b) {
            break;
        }
    }
    if (acked < first) {
        return 0;
    }
    return first + (acked - first) / (uint64_t)blocks * (uint64_t)blocks;
}

/** Fill `buf` with block `b` of writer `w` at its write `seq`. */
static void fill(unsigned char *buf, uint32_t w, uint32_t b, uint64_t seq)
{
    uint32_t s;

    for (s = 0; s < PER_BLOCK; s++) {
        record(buf + s * SECTOR, w, b, s, seq);
    }
}

/**
 * Judge block `b` of writer `w` as read into `buf`, the writer's syncs having
 * covered its writes up to `acked`: each sector must be a whole record of its
 * writer, block and place, of sequence 0 or of a write to this block, and no
 * older than the last write the syncs covered. Return 0, or -1 with the
 * fault in `why`.
 */
static int judge(const unsigned char *buf, uint32_t w, uint32_t b, uint64_t acked, char *why,
                 size_t len)
{
    uint64_t least = last_write(w, b, acked);
    uint32_t s;

    for (s = 0; s < PER_BLOCK; s++) {
        const unsigned char *p = buf + s * SECTOR;
        uint64_t seq = (uint64_t)get32(p + 16) | (uint64_t)get32(p + 20) << 32;

        if (get32(p) != MAGIC || get32(p + SECTOR - 4) != crc32(p, SECTOR - 4)) {
            snprintf(why, len, "w%u block %u sector %u is no whole record", w, b, s);
            return -1;
        }
        if (get32(p + 4) != w || get32(p + 8) != b || get32(p + 12) != s) {
            snprintf(why, len, "w%u block %u sector %u holds w%u block %u sector %u", w, b, s,
                     get32(p + 4), get32(p + 8), get32(p + 12));
            return -1;
        }
        if (seq != 0 && block_of(w, seq) != b) {
            snprintf(why, len, "w%u block %u sector %u holds write %llu, of block %u", w, b, s,
                     (unsigned long long)seq, block_of(w, seq));
            return -1;
        }
        if (seq < least) {
            snprintf(why, len, "w%u block %u sector %u holds write %llu, older than %llu acked", w,
                     b, s, (unsigned long long)seq, (unsigned long long)least);
            return -1;
        }
    }
    return 0;
}

/**
 * Read every block of every writer's file from the volume, mounted read-only
 * afresh so that nothing is read from a cache of the mount that wrote it, and
 * judge each against `acked`. Say `ahcisafe: verified N blocks` or fail.
 */
static void verify(const int64_t *acked)
{
    static unsigned char buf[BLOCK * 16];
    char path[32], why[160];
    long w, b, k;

    for (w = 0; w < writers; w++) {
        int fd;

        snprintf(path, sizeof(path), VOLUME "/w%ld", w);
        fd = open(path, O_RDONLY);
        require(fd >= 0, path);
        for (b = 0; b < blocks; b += 16) {
            long n = blocks - b < 16 ? blocks - b : 16;
            ssize_t got = pread(fd, buf, (size_t)(n * BLOCK), (off_t)b * BLOCK);

            if (got != n * BLOCK) {
                fail("read back %s at block %ld: %s", path, b, got < 0 ? strerror(errno) : "short");
            }
            for (k = 0; k < n; k++) {
                if (judge(buf + k * BLOCK, (uint32_t)w, (uint32_t)(b + k), (uint64_t)acked[w], why,
                          sizeof(why)) != 0) {
                    fail("read back: %s", why);
                }
            }
        }
        require(close(fd) == 0, path);
    }
    say("ahcisafe: verified %ld blocks\n", writers * blocks);
}

/** Read a line of the host's from the console into `line`. */
static void host_line(char *line, size_t len)
{
    size_t n = 0;
    char c;

    for (;;) {
        require(read(0, &c, 1) == 1, "the host's line");
        if (c == '\n') {
            break;
        }
        if (c != '\r' && n + 1 < len) {
            line[n++] = c;
        }
    }
    line[n] = 0;
}

/**
 * Say the counters of /proc/disk's first record, each line as `ahcisafe:
 * disk: LINE`, up to its first line of a disk, so that a run records the
 * commands, flushes and requests in flight its load took.
 */
static void say_counters(void)
{
    static char text[16384];
    char *line, *next;
    ssize_t n;
    int fd = open("/proc/disk", O_RDONLY);

    require(fd >= 0, "/proc/disk");
    n = read(fd, text, sizeof(text) - 1);
    require(n >= 0 && close(fd) == 0, "/proc/disk");
    text[n] = 0;
    for (line = text; *line && strncmp(line, "disk ", 5) != 0; line = next) {
        next = strchr(line, '\n');
        next = next ? next + 1 : line + strlen(line);
        say("ahcisafe: disk: %.*s\n", (int)(next - line - (next[-1] == '\n')), line);
    }
}

/**
 * Writer `w`: write its file until a call fails or `writes` writes are done,
 * then hand its result to the load through `out`. Does not return.
 */
static void writer(long w, int out)
{
    static unsigned char buf[BLOCK] __attribute__((aligned(BLOCK)));
    static unsigned char back[BLOCK] __attribute__((aligned(BLOCK)));
    struct result r;
    char path[32];
    int direct = w & 1;
    uint64_t seq;
    int fd;

    memset(&r, 0, sizeof(r));
    r.writer = (int32_t)w;
    snprintf(path, sizeof(path), VOLUME "/w%ld", w);
    fd = open(path, O_RDWR | (direct ? O_DIRECT : 0));
    require(fd >= 0, path);
    for (seq = 1; seq <= (uint64_t)writes; seq++) {
        uint32_t b = block_of((uint32_t)w, seq);
        off_t at = (off_t)b * BLOCK;
        int sync_now = direct || seq % (uint64_t)batch == 0;

        r.tried = (int64_t)seq;
        fill(buf, (uint32_t)w, b, seq);
        if (pwrite(fd, buf, BLOCK, at) != BLOCK) {
            r.err = errno ? errno : EIO;
            break;
        }
        if (!direct && sync_now && fdatasync(fd) != 0) {
            r.err = errno;
            break;
        }
        if (direct) {
            /* An O_DIRECT write is durable on return: it must read back. */
            if (pread(fd, back, BLOCK, at) != BLOCK) {
                r.err = errno ? errno : EIO;
                break;
            }
            if (memcmp(buf, back, BLOCK) != 0) {
                fail("w%ld block %u reads back other bytes at once after write %llu", w, b,
                     (unsigned long long)seq);
            }
        }
        if (sync_now) {
            r.acked = (int64_t)seq;
            if (seq % (uint64_t)batch == 0) {
                say("ahcisafe: acked %ld %llu\n", w, (unsigned long long)seq);
            }
        }
    }
    if (r.err != 0) {
        r.synced = fdatasync(fd) == 0 ? 0 : errno;
    }
    close(fd);
    say("ahcisafe: writer %ld acked %lld tried %lld err %d synced %d\n", w, (long long)r.acked,
        (long long)r.tried, (int)r.err, (int)r.synced);
    if (write(out, &r, sizeof(r)) != (ssize_t)sizeof(r)) {
        fail("w%ld: hand on the result: %s", w, strerror(errno));
    }
    _exit(0);
}

/**
 * The boot after a reset or a power cut: read the writes acknowledged before
 * it from the host, `acked A0 A1 ...`, and check the volume against them.
 */
static void verify_boot(void)
{
    int64_t acked[MAX_WRITERS];
    char line[512], *p;
    long w;

    say("ahcisafe: verify\n");
    host_line(line, sizeof(line));
    if (strncmp(line, "acked", 5) != 0) {
        fail("the host's line is not the writes acknowledged: %s", line);
    }
    p = line + 5;
    for (w = 0; w < writers; w++) {
        char *end;

        acked[w] = strtoll(p, &end, 10);
        if (end == p) {
            fail("the host's line names %ld writers of %ld", w, writers);
        }
        p = end;
    }
    verify(acked);
    require(umount(VOLUME) == 0, "unmount the volume");
    say("ahcisafe: unmounted\n");
    power_off();
}

/** Make /started on the volume and sync it, before any writer starts. */
static void mark_started(void)
{
    int fd = open(MARKER, O_CREAT | O_EXCL | O_WRONLY, 0644);

    require(fd >= 0 && fsync(fd) == 0 && close(fd) == 0, MARKER);
    fd = open(VOLUME, O_RDONLY | O_DIRECTORY);
    require(fd >= 0 && fsync(fd) == 0 && close(fd) == 0, VOLUME);
}

/**
 * Mount /proc, read the kernel's arguments into `cmdline` and the load's
 * numbers from them, make the console's token, and stop the console's echo,
 * which would split the guest's lines with the host's.
 */
static void setup(void)
{
    struct termios tty;
    int fd;

    if ((mkdir("/proc", 0555) != 0 && errno != EEXIST) ||
        (mount("proc", "/proc", "proc", 0, NULL) != 0 && errno != EBUSY)) {
        power_off();
    }
    fd = open("/proc/cmdline", O_RDONLY);
    if (fd < 0 || read(fd, cmdline, sizeof(cmdline) - 1) < 0 || close(fd) != 0) {
        power_off();
    }
    if (pipe(token) != 0 || write(token[1], "c", 1) != 1) {
        power_off();
    }
    writers = opt("safe.writers=", 8);
    blocks = opt("safe.blocks=", 256);
    batch = opt("safe.batch=", 8);
    writes = opt("safe.writes=", 4000);
    if (writers < 1 || writers > MAX_WRITERS || blocks < 1 || blocks % STRIDE == 0 || batch < 1 ||
        writes < 1) {
        fail("the load's arguments");
    }
    if (tcgetattr(0, &tty) == 0) {
        tty.c_lflag &= ~(tcflag_t)ECHO;
        tcsetattr(0, TCSANOW, &tty);
    }
}

/** Start the writers, and wait for each one's result, its acknowledged
 * writes going into `acked`, and for its end. */
static void run_writers(int64_t *acked)
{
    int results[2];
    long w;

    require(pipe(results) == 0, "the results' pipe");
    for (w = 0; w < writers; w++) {
        pid_t pid = fork();

        require(pid >= 0, "fork a writer");
        if (pid == 0) {
            close(results[0]);
            writer(w, results[1]);
        }
    }
    close(results[1]);
    for (w = 0; w < writers; w++) {
        struct result r;

        if (read(results[0], &r, sizeof(r)) != (ssize_t)sizeof(r) || r.writer < 0 ||
            r.writer >= writers) {
            fail("a writer ended with no result");
        }
        acked[r.writer] = r.acked;
    }
    close(results[0]);
    while (wait(NULL) > 0) {
    }
}

/**
 * Mount the first disk's volume, then check it if this boot follows a reset
 * or a cut, or else start the writers, wait for them, wait for the host's
 * line, and check what they left on the volume mounted again. Power off.
 */
int main(void)
{
    int64_t acked[MAX_WRITERS];
    struct stat st;
    char line[64];

    setup();
    require((mkdir(VOLUME, 0755) == 0 || errno == EEXIST) &&
                mount("/dev/disk0", VOLUME, "ext2", MS_RDONLY, NULL) == 0,
            "mount the volume read-only");
    if (stat(MARKER, &st) == 0) {
        verify_boot();
    }
    require(umount(VOLUME) == 0 && mount("/dev/disk0", VOLUME, "ext2", 0, NULL) == 0,
            "mount the volume");
    mark_started();
    say("ahcisafe: load %ld writers of %ld blocks\n", writers, blocks);
    run_writers(acked);
    say_counters();
    say("ahcisafe: stopped\n");
    host_line(line, sizeof(line));
    require(umount(VOLUME) == 0, "unmount the volume after the writers");
    require(mount("/dev/disk0", VOLUME, "ext2", MS_RDONLY, NULL) == 0,
            "mount the volume read-only again");
    verify(acked);
    require(umount(VOLUME) == 0, "unmount the volume");
    say("ahcisafe: unmounted\n");
    power_off();
    return 1;
}
