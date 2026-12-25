/*
 * jbd2_recover_hosttest.c: the replay of a journal of ext3 and ext4,
 * rach2/sys/fs/jbd2_recover.c, and the CRC-32C under it.
 *
 * host-tools: mke2fs debugfs e2fsck
 * host-deps: rach2/sys/fs/jbd2_recover.c rach2/sys/fs/crc32c.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/kheap_host.c tests/host/compat/fixdir_host.c
 * host-deps: tests/host/compat/command_host.c
 * host-deps: tools/etude/capture.c tools/etude/posix/exec.c
 * host-deps: tools/etude/posix/keeper.c tools/etude/posix/process.c
 * host-cflags: -I tools/etude/include
 *
 * Three judges, none of which shares code with the replay:
 *
 *   a model      journals of random transactions, made here block by block in
 *                every format, whose end the model works out by the rule that
 *                a revoke hides every copy of its transaction and of those
 *                before it;
 *   the disk     which keeps what was written since the last flush apart, and
 *                at a cut of the power loses any part of it, or which fails a
 *                read, a write or a flush;
 *   e2fsck       which replays a copy of each image that mke2fs and debugfs
 *                made, whole and with each kind of block damaged.
 *
 * With `IMAGE LOG` the program is a tool in place of a test: it replays the
 * journal of an ext3 or ext4 image as a mount would and logs its writes, for
 * the rig that cuts the power under Linux, tests/system/ext4/cuts.py. With
 * `-e IMAGE...` it holds its replay of each image against e2fsck's and changes
 * none of them.
 *
 * The test includes no hosted header: the kernel headers define the
 * fixed-width types, and the C library calls it makes are declared below.
 */
#include "../../rach2/sys/fs/jbd2_recover.h"
#include "../../rach2/sys/fs/crc32c.h"
#include "../../rach2/sys/lib/kdef.h"
#include "../../rach2/sys/lib/kerrno.h"
#include "command_host.h"
#include "fixdir_host.h"

extern int printf(const char *fmt, ...);
extern int snprintf(char *s, unsigned long n, const char *fmt, ...);
extern void exit(int status);
extern void *fopen(const char *path, const char *mode);
extern int fseek(void *f, long off, int whence);
extern long ftell(void *f);
extern unsigned long fread(void *buf, unsigned long size, unsigned long n, void *f);
extern unsigned long fwrite(const void *buf, unsigned long size, unsigned long n, void *f);
extern int fclose(void *f);
extern int fflush(void *f);
extern unsigned long strlen(const char *s);
extern int open(const char *path, int flags, ...);
extern int close(int fd);
extern long pread(int fd, void *buf, unsigned long n, long at);
extern long pwrite(int fd, const void *buf, unsigned long n, long at);
extern unsigned long strtoul(const char *s, char **end, int base);
extern int strcmp(const char *a, const char *b);
extern char *strstr(const char *s, const char *needle);
extern int memcmp(const void *a, const void *b, unsigned long n);
extern void *memset(void *s, int c, unsigned long n);
extern void *memcpy(void *to, const void *from, unsigned long n);
extern void *calloc(unsigned long count, unsigned long size);
extern void free(void *p);

extern long kheap_host_pages_left;
extern long kheap_host_blocks;

static int fails;

/* Count and print a failed row, in the words of a printf. */
#define CHECK(cond, ...)         \
    do {                         \
        if (!(cond)) {           \
            printf("  FAIL: ");  \
            printf(__VA_ARGS__); \
            printf("\n");        \
            fflush(NULL);        \
            if (++fails > 40) {  \
                exit(1);         \
            }                    \
        }                        \
    } while (0)

/** Whether the reason `said` has `why` in it. */
static int says(const char *said, const char *why)
{
    return said != NULL && why != NULL && strstr(said, why) != NULL;
}

/* A generator with a state of its own, so that a row is the same each time. */
static uint32_t dice;

/** A number below `n`. */
static uint32_t roll(uint32_t n)
{
    dice ^= dice << 13;
    dice ^= dice >> 17;
    dice ^= dice << 5;
    return dice % n;
}

/** Store `v` at `p`, big-endian, in `n` bytes. */
static void big_put(uint8_t *p, int n, uint64_t v)
{
    while (n-- > 0) {
        p[n] = (uint8_t)v;
        v >>= 8;
    }
}

/** `n` bytes of zeros; without them the program ends. */
static void *memory(uint64_t n)
{
    void *p = calloc(1, n);

    if (!p) {
        printf("  FAIL: no memory\n");
        exit(1);
    }
    return p;
}

/** The number in the `n` bytes at `p`, the highest first. */
static uint64_t big(const uint8_t *p, int n)
{
    uint64_t v = 0;

    while (n-- > 0) {
        v = v << 8 | *p++;
    }
    return v;
}

/** The little-endian number of `n` bytes at `p`, as ext4 has its own. */
static uint64_t little(const uint8_t *p, int n)
{
    uint64_t v = 0;

    while (n-- > 0) {
        v = v << 8 | p[n];
    }
    return v;
}

/* ---- the checksums, a bit at a time ---- */

/** The CRC-32C by its definition. */
static uint32_t slow_crc32c(uint32_t crc, const uint8_t *p, uint32_t len)
{
    int k;

    while (len-- > 0) {
        crc ^= *p++;
        for (k = 0; k < 8; k++) {
            crc = (crc & 1) ? crc >> 1 ^ 0x82f63b78u : crc >> 1;
        }
    }
    return crc;
}

/** The CRC-32 of the older commit checksum by its definition. */
static uint32_t slow_crc32_be(uint32_t crc, const uint8_t *p, uint32_t len)
{
    int k;

    while (len-- > 0) {
        crc ^= (uint32_t)*p++ << 24;
        for (k = 0; k < 8; k++) {
            crc = (crc & 0x80000000u) ? crc << 1 ^ 0x04c11db7u : crc << 1;
        }
    }
    return crc;
}

/* The CRC of each byte by those definitions, for the journals made here. */
static uint32_t crc32c_of[256], crc32_be_of[256];

/** Fill them. */
static void sums_fill(void)
{
    uint8_t byte;
    int i;

    for (i = 0; i < 256; i++) {
        byte = (uint8_t)i;
        crc32c_of[i] = slow_crc32c(0, &byte, 1);
        crc32_be_of[i] = slow_crc32_be(0, &byte, 1);
    }
}

/** The CRC-32C, a byte at a time. */
static uint32_t sum_c(uint32_t crc, const uint8_t *p, uint32_t len)
{
    while (len-- > 0) {
        crc = crc >> 8 ^ crc32c_of[(crc ^ *p++) & 0xff];
    }
    return crc;
}

/** The CRC-32 of the older commit checksum, a byte at a time. */
static uint32_t sum_be(uint32_t crc, const uint8_t *p, uint32_t len)
{
    while (len-- > 0) {
        crc = crc << 8 ^ crc32_be_of[crc >> 24 ^ *p++];
    }
    return crc;
}

#if defined(__x86_64__) || defined(__i386__)
#include "../../rach2/sys/arch/x86/crc32c.c"
#endif

/** CRC-32C against the values RFC 3720 gives, and against the definition at
 * every alignment and short length, whole and in two pieces. */
static void crc_values(void)
{
    static uint8_t bytes[4096 + 16];
    uint32_t i, at, len;

    CHECK(~crc32c(~0u, "123456789", 9) == 0xe3069283u, "crc32c: the check value");
    memset(bytes, 0, 32);
    CHECK(~crc32c(~0u, bytes, 32) == 0x8a9136aau, "crc32c: 32 zeros");
    memset(bytes, 0xff, 32);
    CHECK(~crc32c(~0u, bytes, 32) == 0x62a8ab43u, "crc32c: 32 bytes of 0xff");
    for (i = 0; i < 32; i++) {
        bytes[i] = (uint8_t)i;
    }
    CHECK(~crc32c(~0u, bytes, 32) == 0x46dd794eu, "crc32c: 32 bytes that rise");
    CHECK(crc32c(7, bytes, 0) == 7, "crc32c: no bytes");
    for (i = 0; i < sizeof bytes; i++) {
        bytes[i] = (uint8_t)roll(256);
    }
    for (at = 0; at < 9; at++) {
        for (len = 0; len < 70; len++) {
            CHECK(crc32c(at * 77, bytes + at, len) == slow_crc32c(at * 77, bytes + at, len),
                  "crc32c: %u bytes from %u", len, at);
        }
        CHECK(crc32c(crc32c(~0u, bytes + at, 1000 + at), bytes + 1000 + 2 * at, 3000) ==
                  slow_crc32c(~0u, bytes + at, 4000 + at),
              "crc32c: in two pieces from %u", at);
    }
}

/** The rows of `crc_values` by the tables, and by the instruction of a PC's
 * processor that has it. */
static void crc_rows(void)
{
    crc_values();
#if defined(__x86_64__) || defined(__i386__)
    if (__builtin_cpu_supports("sse4.2")) {
        crc32c_use(arch_crc32c);
        crc_values();
        crc32c_use(0);
    }
#endif
}

/* ---- a disk ---- */

/*
 * A volume in memory: `medium` is what a cut of the power leaves for certain,
 * `bytes` what a read sees, and `waiting` marks the blocks written since the
 * last flush. Each write and each flush is an event; at event `cut_at`, from
 * 1, the power goes, and every call after that fails.
 */
struct disk {
    uint8_t *bytes, *medium, *waiting;
    uint32_t size;
    uint64_t blocks;
    long events, blocks_read;
    long cut_at;
    long fail_event;              /* the one that fails, or 0 */
    uint64_t bad;                 /* a block no read may cover, or 0 */
    int fail_ahead;               /* reads of more than one block fail */
    int lies;                     /* a flush answers and puts nothing out */
    uint64_t sealed_from, sealed; /* blocks a write of which is a fault */
};

/** Make `d` of `blocks` blocks of zeros. */
static void disk_make(struct disk *d, uint64_t blocks, uint32_t size)
{
    memset(d, 0, sizeof *d);
    d->size = size;
    d->blocks = blocks;
    d->bytes = memory(blocks * size);
    d->medium = memory(blocks * size);
    d->waiting = memory(blocks);
}

/** Give its memory back. */
static void disk_free(struct disk *d)
{
    free(d->bytes);
    free(d->medium);
    free(d->waiting);
    memset(d, 0, sizeof *d);
}

/** Put `from`, of the same size, in the place of all `d` holds, with nothing
 * waiting and no fault to come. */
static void disk_load(struct disk *d, const uint8_t *from)
{
    memcpy(d->bytes, from, d->blocks * d->size);
    memcpy(d->medium, from, d->blocks * d->size);
    memset(d->waiting, 0, d->blocks);
    d->events = d->blocks_read = d->cut_at = d->fail_event = 0;
    d->fail_ahead = d->lies = 0;
    d->bad = 0;
}

/** The power comes back: of the blocks that waited each is on the medium or
 * not, by a throw for each. */
static void disk_restart(struct disk *d)
{
    uint64_t i;

    for (i = 0; i < d->blocks; i++) {
        if (d->waiting[i] && roll(2)) {
            memcpy(d->medium + i * d->size, d->bytes + i * d->size, d->size);
        }
    }
    memcpy(d->bytes, d->medium, d->blocks * d->size);
    memset(d->waiting, 0, d->blocks);
    d->events = d->cut_at = 0;
    d->lies = 0;
}

/** Read, as struct jbd2_volume asks. */
static int disk_read(void *arg, uint64_t blk, uint32_t count, uint8_t *to)
{
    struct disk *d = arg;

    CHECK(count > 0 && blk < d->blocks && count <= d->blocks - blk, "disk: a read of %u at %llu",
          count, blk);
    if ((d->bad && d->bad >= blk && d->bad - blk < count) || (d->fail_ahead && count > 1) ||
        (d->cut_at && d->events >= d->cut_at)) {
        memset(to, 0xee, (unsigned long)count * d->size);
        return -EIO;
    }
    d->blocks_read += count;
    memcpy(to, d->bytes + blk * d->size, (unsigned long)count * d->size);
    return 0;
}

/** Write a block. */
static int disk_write(void *arg, uint64_t blk, const uint8_t *from)
{
    struct disk *d = arg;

    CHECK(blk < d->blocks, "disk: a write at %llu", blk);
    CHECK(blk < d->sealed_from || blk - d->sealed_from >= d->sealed,
          "disk: a write at %llu, sealed", blk);
    d->events++;
    if (d->events == d->fail_event || (d->cut_at && d->events > d->cut_at)) {
        return -EIO;
    }
    memcpy(d->bytes + blk * d->size, from, d->size);
    d->waiting[blk] = 1;
    return 0;
}

/** Flush. */
static int disk_flush(void *arg)
{
    struct disk *d = arg;
    uint64_t i;

    d->events++;
    if (d->events == d->fail_event || (d->cut_at && d->events >= d->cut_at)) {
        return -EIO;
    }
    for (i = 0; i < d->blocks && !d->lies; i++) {
        if (d->waiting[i]) {
            memcpy(d->medium + i * d->size, d->bytes + i * d->size, d->size);
            d->waiting[i] = 0;
        }
    }
    return 0;
}

/** `d` as a replay takes it, the first block 1 where the superblock is. */
static struct jbd2_volume disk_volume(struct disk *d)
{
    struct jbd2_volume vol;

    vol.arg = d;
    vol.read = disk_read;
    vol.write = disk_write;
    vol.flush = disk_flush;
    vol.first = d->size == 1024;
    vol.blocks = d->blocks;
    vol.block_size = d->size;
    vol.pages = 1024;
    return vol;
}

/* ---- a journal in pieces ---- */

/* The journal of a made-up volume: its pieces in the file's order. */
struct pieces {
    struct {
        uint64_t phys;
        uint32_t count;
        int kind; /* 0, or JBD2_MAP_* */
    } piece[64];
    int n;
    uint32_t most;  /* the most blocks one answer has, or 0 */
    uint64_t owned; /* a block of the volume's tables, or 0 */
};

/** Find a run of it, as struct jbd2_inode asks. */
static int pieces_map(void *arg, uint32_t block, uint64_t *phys, uint32_t *count)
{
    const struct pieces *p = arg;
    int i;

    for (i = 0; i < p->n && block >= p->piece[i].count; i++) {
        block -= p->piece[i].count;
    }
    if (i == p->n) {
        return JBD2_MAP_HOLE;
    }
    *phys = p->piece[i].phys + block;
    if (*count > p->piece[i].count - block) {
        *count = p->piece[i].count - block;
    }
    if (p->most && *count > p->most) {
        *count = p->most;
    }
    return p->piece[i].kind;
}

/** Whether the run has the block of the volume's tables. */
static int pieces_owned(void *arg, uint64_t phys, uint32_t count)
{
    const struct pieces *p = arg;

    return p->owned && p->owned >= phys && p->owned - phys < count;
}

/** The inode of a journal of `blocks` blocks in those pieces. */
static struct jbd2_inode pieces_inode(struct pieces *p, uint32_t blocks, uint32_t size)
{
    struct jbd2_inode ino;

    ino.arg = p;
    ino.map = pieces_map;
    ino.owned = pieces_owned;
    ino.size = (uint64_t)blocks * size;
    ino.mode = 0100600;
    ino.links = 1;
    ino.flags = 0;
    return ino;
}

/** One row of the journal's inode: the answer wanted and the reason. */
static void inode_row(const char *what, const struct jbd2_inode *ino, int want, const char *why)
{
    static struct disk d;
    struct jbd2_volume vol;
    struct jbd2_log log;
    const char *said = NULL;
    int rc;

    if (!d.bytes) {
        disk_make(&d, 8192, 1024);
    }
    vol = disk_volume(&d);
    rc = jbd2_log_open(&log, &vol, ino, &said);
    CHECK(rc == want, "inode: %s: %d, not %d", what, rc, want);
    CHECK(want == 0 || says(said, why), "inode: %s: said %s", what, said);
    if (rc == 0) {
        jbd2_log_close(&log);
    }
    CHECK(log.by_block.root == NULL && log.by_phys.root == NULL, "inode: %s: pages kept", what);
}

/** The rules for the inode that holds a journal, and the search for its
 * blocks. */
static void inode_rows(void)
{
    struct pieces p = {{{3000, 500, 0}, {100, 400, 0}, {500, 200, 0}, {5000, 924, 0}}, 4, 0, 0}, q;
    struct jbd2_inode ino = pieces_inode(&p, 2024, 1024), other;
    struct jbd2_volume vol;
    struct jbd2_log log;
    struct disk d;
    const char *why;
    uint64_t phys, i;
    uint32_t run;

#define TRY(what, change, rc, why)        \
    do {                                  \
        other = ino;                      \
        q = p;                            \
        other.arg = &q;                   \
        change;                           \
        inode_row(what, &other, rc, why); \
    } while (0)
#define WITH(what, change, why) TRY(what, change, -EUCLEAN, why)
    inode_row("sound", &ino, 0, NULL);
    TRY("a block at a time", q.most = 1, 0, NULL);
    WITH("a directory", other.mode = 0040700, "regular");
    WITH("mode 0", other.mode = 0, "regular");
    WITH("no link", other.links = 0, "removed");
    WITH("encrypted", other.flags = 0x800, "encrypted");
    WITH("1,023 blocks", other.size = 1023 * 1024 + 1023, "length");
    WITH("no block", other.size = 0, "length");
    WITH("more blocks than the volume", other.size = 8193 * 1024, "longer");
    WITH("2^63 bytes", other.size = (uint64_t)1 << 63, "length");
    WITH("a hole at the end", other.size += 1024, "hole");
    WITH("a hole inside", q.piece[1].kind = JBD2_MAP_HOLE, "hole");
    WITH("an unwritten run", q.piece[2].kind = JBD2_MAP_UNWRITTEN, "unwritten");
    WITH("a run at block 0", q.piece[1].phys = 0, "outside");
    WITH("a run past the volume", q.piece[3].phys = 8192 - 923, "outside");
    WITH("a run far past it", q.piece[3].phys = ~(uint64_t)0 - 3, "outside");
    WITH("the volume's table", q.owned = 699, "tables");
    WITH("a block twice", q.piece[3].phys = 699, "twice");
    WITH("the last block over a run's first", q.piece[3].phys = 2077, "twice");
    TRY("a run right before another", q.piece[3].phys = 2076, 0, NULL);
#undef WITH
#undef TRY

    disk_make(&d, 8192, 1024);
    vol = disk_volume(&d);
    CHECK(jbd2_log_open(&log, &vol, &ino, &why) == 0, "inode: open");
    CHECK(log.by_block.count == 3, "inode: %u runs, not 3 once two are joined", log.by_block.count);
    for (i = 0; i < 2024; i++) {
        uint64_t want;
        uint32_t left = 9999;

        pieces_map(&p, (uint32_t)i, &want, &left);
        run = jbd2_log_block(&log, (uint32_t)i, &phys);
        CHECK(phys == want && run >= left, "inode: block %llu at %llu, %u long", i, phys, run);
    }
    CHECK(jbd2_log_block(&log, 2024, &phys) == 0, "inode: a block past the end");
    for (i = 0; i < 8192; i++) {
        int in = (i >= 3000 && i < 3500) || (i >= 100 && i < 700) || (i >= 5000 && i < 5924);

        CHECK(jbd2_log_holds(&log, i) == in, "inode: whether it holds %llu", i);
    }
    jbd2_log_close(&log);
    /* Every second block of the volume: 1,024 runs in 4 leaves for each
     * table, which with their pages of pointers need 6 pages each. */
    {
        uint32_t step = 2;
        extern int comb_map(void *arg, uint32_t block, uint64_t *phys, uint32_t *count);

        other = ino;
        other.arg = &step;
        other.map = comb_map;
        other.owned = NULL;
        other.size = 1024 * 1024;
        CHECK(jbd2_log_open(&log, &vol, &other, &why) == 0 && log.by_block.count == 1024 &&
                  log.by_block.pages == 6,
              "inode: 1,024 runs");
        for (i = 0; i < 1024; i++) {
            CHECK(jbd2_log_block(&log, (uint32_t)i, &phys) == 1 && jbd2_log_holds(&log, phys) &&
                      !jbd2_log_holds(&log, phys + 1),
                  "inode: comb %llu", i);
        }
        jbd2_log_close(&log);
        vol.pages = 11;
        CHECK(jbd2_log_open(&log, &vol, &other, &why) == -EFBIG && says(why, "pieces"),
              "inode: more runs than the pages hold");
        vol.pages = 12;
        for (i = 0; i < 12; i++) {
            kheap_host_pages_left = (long)i;
            CHECK(jbd2_log_open(&log, &vol, &other, &why) == -ENOMEM, "inode: heap of %llu pages",
                  i);
        }
        kheap_host_pages_left = -1;
    }
    disk_free(&d);
}

/** The map of a journal in every second block, the last first. */
int comb_map(void *arg, uint32_t block, uint64_t *phys, uint32_t *count)
{
    *phys = 8000 - (uint64_t)block * *(uint32_t *)arg;
    *count = 1;
    return 0;
}

/* ---- journals made here ---- */

/* The formats: the superblock's version, its features and the block size. */
struct format {
    const char *name;
    int version;
    uint32_t compat, incompat, size;
};

static const struct format formats[] = {
    {"version 1", 1, 0, 0, 1024},
    {"plain", 2, 0, JBD2_INCOMPAT_REVOKE, 1024},
    {"plain, 4 KiB", 2, 0, JBD2_INCOMPAT_REVOKE, 4096},
    {"64 bits", 2, 0, JBD2_INCOMPAT_REVOKE | JBD2_INCOMPAT_64BIT, 2048},
    {"checksum 1", 2, JBD2_COMPAT_CHECKSUM, JBD2_INCOMPAT_REVOKE, 1024},
    {"checksum 1, 64 bits", 2, JBD2_COMPAT_CHECKSUM, JBD2_INCOMPAT_REVOKE | JBD2_INCOMPAT_64BIT,
     4096},
    {"checksum 2", 2, 0, JBD2_INCOMPAT_REVOKE | JBD2_INCOMPAT_CSUM_V2, 1024},
    {"checksum 2, 64 bits", 2, 0,
     JBD2_INCOMPAT_REVOKE | JBD2_INCOMPAT_CSUM_V2 | JBD2_INCOMPAT_64BIT, 4096},
    {"checksum 3", 2, 0, JBD2_INCOMPAT_REVOKE | JBD2_INCOMPAT_CSUM_V3, 4096},
    {"checksum 3, 64 bits", 2, 0,
     JBD2_INCOMPAT_REVOKE | JBD2_INCOMPAT_CSUM_V3 | JBD2_INCOMPAT_64BIT, 1024},
    {"checksum 3, 64 KiB", 2, 0, JBD2_INCOMPAT_REVOKE | JBD2_INCOMPAT_CSUM_V3 | JBD2_INCOMPAT_64BIT,
     65536},
};
#define FORMATS (int)(sizeof formats / sizeof formats[0])

/* What a journal is made of here. The journal lies in two pieces, the second
 * before the first. The volume's other blocks are 1 to TARGETS, or 0 to
 * TARGETS - 1. */
#define JOURNAL 1100u
#define TARGETS 300u
#define VOLUME  1500u
#define PIECE_1 900u /* where the first 600 blocks of it lie */
#define PIECE_2 350u /* and the other 500 */

/* A place in the log to come back to, for the rows that damage a block. */
struct mark {
    uint32_t type; /* the block's type, or 0 for a copied one */
    uint32_t transaction;
    uint32_t block;  /* the journal's */
    uint64_t target; /* of a copied block */
};

/* A journal being made: the volume, where the next block goes, and what a
 * replay of it must leave. */
struct maker {
    const struct format *f;
    struct pieces pieces;
    uint8_t *volume, *want;
    uint32_t first, start, at, used; /* in the journal; `used` from `start` */
    uint32_t sequence, n;            /* the first ID; the transactions made */
    uint32_t seed, crc;
    uint64_t time;
    struct copy {
        uint32_t n;
        uint64_t blk;
        uint8_t *bytes;
    } copy[4096];
    int copies;
    struct {
        uint32_t n;
        uint64_t blk;
    } revoke[8192];
    int revokes;
    struct mark mark[4096];
    int marks;
};

/** The bytes of block `block` of the journal in `volume`. */
static uint8_t *journal_block(const struct maker *m, uint8_t *volume, uint32_t block)
{
    uint64_t phys = block < 600 ? PIECE_1 + block : PIECE_2 + (block - 600);

    return volume + phys * m->f->size;
}

/** The next block of the log, which is noted as `type`. */
static uint8_t *maker_next(struct maker *m, uint32_t type, uint64_t target)
{
    uint8_t *p = journal_block(m, m->volume, m->at);
    struct mark *mark = &m->mark[m->marks++];

    mark->type = type;
    mark->transaction = m->n;
    mark->block = m->at;
    mark->target = target;
    if (++m->at == JOURNAL) {
        m->at = m->first;
    }
    m->used++;
    if (type) {
        memset(p, 0, m->f->size);
        big_put(p, 4, JBD2_MAGIC);
        big_put(p + 4, 4, type);
        big_put(p + 8, 4, m->sequence + m->n);
    }
    return p;
}

/** The bytes of a checksum at the end of a record. */
static uint32_t tail(const struct format *f)
{
    return (f->incompat & (JBD2_INCOMPAT_CSUM_V2 | JBD2_INCOMPAT_CSUM_V3)) ? 4 : 0;
}

/** Set the checksum of a descriptor or a revoke block. */
static void record_sum(const struct maker *m, uint8_t *p)
{
    if (tail(m->f)) {
        big_put(p + m->f->size - 4, 4, 0);
        big_put(p + m->f->size - 4, 4, sum_c(m->seed, p, m->f->size));
    }
}

/** Set a commit block's checksum. */
static void commit_sum(const struct maker *m, uint8_t *p)
{
    if (m->f->compat & JBD2_COMPAT_CHECKSUM) {
        p[12] = JBD2_CRC32_CHKSUM;
        p[13] = 4;
        big_put(p + 16, 4, m->crc);
    } else if (tail(m->f)) {
        big_put(p + 16, 4, 0);
        big_put(p + 16, 4, sum_c(m->seed, p, m->f->size));
    }
}

/** Set the journal superblock's checksum in `volume`. */
static void super_sum(const struct maker *m, uint8_t *volume)
{
    uint8_t *p = journal_block(m, volume, 0);

    if (tail(m->f)) {
        big_put(p + 252, 4, 0);
        big_put(p + 252, 4, sum_c(~0u, p, 1024));
    }
}

/** Begin a journal of format `f`, whose log starts at block `start` with the
 * transaction `sequence`, on a volume of noise. */
static void maker_begin(struct maker *m, const struct format *f, uint32_t start, uint32_t sequence)
{
    uint8_t *volume = m->volume, *want = m->want, *p;
    unsigned long bytes = (unsigned long)VOLUME * f->size, i;

    while (m->copies > 0) {
        free(m->copy[--m->copies].bytes);
    }
    memset(m, 0, sizeof *m);
    free(volume);
    free(want);
    m->volume = memory(bytes);
    m->want = memory(bytes);
    for (i = 0; i < bytes; i += 4) {
        uint32_t word = (uint32_t)i * 2654435761u ^ sequence;

        memcpy(m->volume + i, &word, 4);
    }
    m->f = f;
    m->pieces.n = 2;
    m->pieces.piece[0].phys = PIECE_1;
    m->pieces.piece[0].count = 600;
    m->pieces.piece[1].phys = PIECE_2;
    m->pieces.piece[1].count = 500;
    m->first = 1;
    m->start = m->at = start;
    m->sequence = sequence;
    m->time = 1000;
    m->crc = ~0u;
    p = journal_block(m, m->volume, 0);
    memset(p, 0, 1024);
    big_put(p, 4, JBD2_MAGIC);
    big_put(p + 4, 4, f->version == 1 ? JBD2_SUPER_V1 : JBD2_SUPER_V2);
    big_put(p + 12, 4, f->size);
    big_put(p + 16, 4, JOURNAL);
    big_put(p + 20, 4, 1);
    big_put(p + 24, 4, sequence);
    big_put(p + 28, 4, start);
    if (f->version == 2) {
        big_put(p + 36, 4, f->compat);
        big_put(p + 40, 4, f->incompat);
        big_put(p + 64, 4, 1);
    } else {
        memset(p + 36, 0xa5, 1024 - 36); /* version 1 says nothing of these */
    }
    for (i = 0; f->version == 2 && i < 16; i++) {
        p[48 + i] = (uint8_t)(i * 17 + 3);
    }
    if (tail(f)) {
        p[80] = JBD2_CRC32C_CHKSUM;
        m->seed = sum_c(~0u, p + 48, 16);
    }
    super_sum(m, m->volume);
}

/** The most tags of one descriptor, with `uuids` a UUID after each. */
static uint32_t tags_most(const struct format *f, int uuids)
{
    uint32_t bytes = f->incompat & JBD2_INCOMPAT_CSUM_V3
                         ? 16
                         : 8 + (f->incompat & JBD2_INCOMPAT_CSUM_V2 ? 2 : 0) +
                               (f->incompat & JBD2_INCOMPAT_64BIT ? 4 : 0);

    return uuids ? (f->size - 12 - tail(f)) / (bytes + 16) : (f->size - 28 - tail(f)) / bytes;
}

/** Add a descriptor with `count` copies of random bytes for the blocks in
 * `blk`; an eighth of them begin with the magic. */
static void maker_blocks(struct maker *m, const uint64_t *blk, uint32_t count, int uuids)
{
    uint32_t size = m->f->size, incompat = m->f->incompat, i, flags, sum, words;
    uint8_t *descriptor = maker_next(m, JBD2_DESCRIPTOR, 0), *tag = descriptor + 12, *p, *bytes;
    uint8_t sequence[4];
    struct copy *copy;

    big_put(sequence, 4, m->sequence + m->n);
    for (i = 0; i < count; i++) {
        bytes = memory(size);
        for (words = 0; words < size; words += 4) {
            big_put(bytes + words, 4, words < 64 ? roll(~0u) : words * i);
        }
        flags = i > 0 && !uuids ? JBD2_TAG_SAME_UUID : 0;
        flags |= i == count - 1 ? JBD2_TAG_LAST : 0;
        if (roll(8) == 0) {
            big_put(bytes, 4, JBD2_MAGIC);
            flags |= JBD2_TAG_ESCAPE;
        }
        copy = &m->copy[m->copies++];
        copy->n = m->n;
        copy->blk = blk[i];
        copy->bytes = bytes;
        p = maker_next(m, 0, blk[i]);
        memcpy(p, bytes, size);
        if (flags & JBD2_TAG_ESCAPE) {
            memset(p, 0, 4);
        }
        big_put(tag, 4, blk[i] & 0xffffffffu);
        big_put(tag + 4, 4, flags);
        sum = tail(m->f) ? sum_c(sum_c(m->seed, sequence, 4), p, size) : 0;
        if (incompat & JBD2_INCOMPAT_64BIT) {
            big_put(tag + 8, 4, blk[i] >> 32);
        }
        if (incompat & JBD2_INCOMPAT_CSUM_V3) {
            big_put(tag + 12, 4, sum);
            tag += 16;
        } else {
            if (incompat & JBD2_INCOMPAT_CSUM_V2) {
                big_put(tag + 4, 2, sum & 0xffff);
                tag += 2;
            }
            tag += incompat & JBD2_INCOMPAT_64BIT ? 12 : 8;
        }
        if (!(flags & JBD2_TAG_SAME_UUID)) {
            memset(tag, 0x5a, 16);
            tag += 16;
        }
    }
    record_sum(m, descriptor);
    if (m->f->compat & JBD2_COMPAT_CHECKSUM) {
        uint32_t at = m->mark[m->marks - 1 - count].block;

        for (i = 0; i <= count; i++) {
            m->crc = sum_be(m->crc, journal_block(m, m->volume, at), size);
            at = at + 1 == JOURNAL ? m->first : at + 1;
        }
    }
}

/** Add a revoke block for the `count` blocks in `blk`. */
static void maker_revokes(struct maker *m, const uint64_t *blk, uint32_t count)
{
    uint32_t bytes = m->f->incompat & JBD2_INCOMPAT_64BIT ? 8 : 4, i;
    uint8_t *p = maker_next(m, JBD2_REVOKE, 0);

    for (i = 0; i < count; i++) {
        big_put(p + 16 + i * bytes, (int)bytes, blk[i]);
        m->revoke[m->revokes].n = m->n;
        m->revoke[m->revokes++].blk = blk[i];
    }
    big_put(p + 12, 4, 16 + count * bytes);
    record_sum(m, p);
}

/** Add a commit block, and begin the next transaction. */
static void maker_commit(struct maker *m)
{
    uint8_t *p = maker_next(m, JBD2_COMMIT, 0);

    big_put(p + 48, 8, m->time++);
    commit_sum(m, p);
    m->crc = ~0u;
    m->n++;
}

/** Work out what a replay of the first `n` transactions leaves in place, the
 * journal's superblock apart, by looking at each copy for a revoke. */
static void maker_model(struct maker *m, uint32_t n)
{
    int i, k;

    memcpy(m->want, m->volume, (unsigned long)VOLUME * m->f->size);
    for (i = 0; i < m->copies; i++) {
        for (k = 0; k < m->revokes; k++) {
            if (m->revoke[k].blk == m->copy[i].blk && m->revoke[k].n >= m->copy[i].n &&
                m->revoke[k].n < n) {
                break;
            }
        }
        if (k == m->revokes && m->copy[i].n < n) {
            memcpy(m->want + m->copy[i].blk * m->f->size, m->copy[i].bytes, m->f->size);
        }
    }
}

/** Fill `blk` with `count` different blocks of the volume. */
static void targets_roll(const struct maker *m, uint64_t *blk, uint32_t count)
{
    uint32_t first = m->f->size == 1024, i = roll(TARGETS), step = 1 + 2 * roll(5);

    /* The step is odd and no multiple of 3 or 5 but by the count of 300, so
     * that what repeats is rare; a block twice in a transaction is a case. */
    while (count-- > 0) {
        *blk++ = first + i;
        i = (i + step) % TARGETS;
    }
}

/** Make a journal of random transactions up to `room` blocks of the log, the
 * last without a commit, over the rest of an older use of the same log. */
static void maker_random(struct maker *m, const struct format *f, uint32_t room)
{
    uint64_t blk[TARGETS];
    uint32_t left, count, most, i;
    static const uint32_t sequences[] = {1, 77, 0xfffffffau, 0};

    maker_begin(m, f, 1 + roll(JOURNAL - 1), sequences[roll(4)]);
    for (;;) {
        for (i = 1 + roll(3); i > 0; i--) {
            most = tags_most(f, 0);
            most = most < 40 ? most : 40;
            count = 1 + roll(roll(4) ? 6 : most);
            left = room - m->used;
            if (left < count + 4) {
                goto full;
            }
            targets_roll(m, blk, count);
            maker_blocks(m, blk, count, count <= tags_most(f, 1) && roll(6) == 0);
            if (f->version == 2 && roll(3) == 0) {
                count = roll(20);
                targets_roll(m, blk, count);
                maker_revokes(m, blk, count);
            }
        }
        maker_commit(m);
    }
full:
    maker_model(m, m->n);
}

/** Open the journal of `m` on `d`. */
static void maker_open(struct maker *m, struct jbd2_log *log, const struct jbd2_volume *vol)
{
    struct jbd2_inode ino = pieces_inode(&m->pieces, JOURNAL, m->f->size);
    const char *why;
    int rc = jbd2_log_open(log, vol, &ino, &why);

    if (rc != 0) {
        printf("  FAIL: %s: the journal does not open: %d %s\n", m->f->name, rc, why);
        exit(1);
    }
}

/** Whether `bytes` is the volume `m` wants, with the journal's superblock
 * empty and the ID `sequence` in it. */
static int maker_reached(const struct maker *m, uint8_t *bytes, uint32_t sequence)
{
    static uint8_t *want;
    uint8_t *super;

    free(want);
    want = memory((unsigned long)VOLUME * m->f->size);
    memcpy(want, m->want, (unsigned long)VOLUME * m->f->size);
    super = journal_block(m, want, 0);
    big_put(super + 24, 4, sequence);
    big_put(super + 28, 4, 0);
    super_sum(m, want);
    return memcmp(want, bytes, (unsigned long)VOLUME * m->f->size) == 0;
}

/* The one maker, whose tables are large. */
static struct maker maker;

/** Replays of random journals of each format against the model, made twice. */
static void random_rows(void)
{
    struct maker *m = &maker;
    struct jbd2_recovery out;
    struct jbd2_volume vol;
    struct jbd2_log log;
    struct disk d;
    int f, k, rc;

    for (f = 0; f < FORMATS; f++) {
        disk_make(&d, VOLUME, formats[f].size);
        vol = disk_volume(&d);
        for (k = 0; k < (formats[f].size > 4096 ? 2 : 16); k++) {
            dice = 1000u * (uint32_t)f + (uint32_t)k + 1;
            maker_random(m, &formats[f], k == 0 ? JOURNAL - 1 : 20 + roll(JOURNAL - 21));
            disk_load(&d, m->volume);
            d.fail_ahead = k % 7 == 3;
            maker_open(m, &log, &vol);
            rc = jbd2_recover(&vol, &log, JBD2_REPLAY, &out);
            CHECK(rc == 0 && out.why == NULL, "%s %d: %d, %s", m->f->name, k, rc, out.why);
            CHECK(out.transactions == m->n && out.sequence == m->sequence + m->n + 1,
                  "%s %d: %u transactions, not %u", m->f->name, k, out.transactions, m->n);
            CHECK(maker_reached(m, d.bytes, m->sequence + m->n + 1),
                  "%s %d: the volume is not the model's", m->f->name, k);
            CHECK(memcmp(d.bytes, d.medium, VOLUME * (unsigned long)d.size) == 0,
                  "%s %d: a write after the last flush", m->f->name, k);
            CHECK(d.blocks_read <= 4 * (long)JOURNAL, "%s %d: %ld blocks read", m->f->name, k,
                  d.blocks_read);
            d.events = 0;
            rc = jbd2_recover(&vol, &log, JBD2_REPLAY, &out);
            CHECK(rc == 0 && d.events == 0 && out.transactions == 0,
                  "%s %d: the second replay writes", m->f->name, k);
            jbd2_log_close(&log);
        }
        disk_free(&d);
    }
}

/* ---- the power ---- */

/** Cut the power at each event of a replay, and once more in the replay after
 * it, and replay until one ends: the same volume each time. With a disk that
 * lies about its flushes, cut 16 times at the last two events, some cut must
 * be lost, or the row proves nothing. */
static void cut_rows(void)
{
    struct maker *m = &maker;
    struct jbd2_recovery out;
    struct jbd2_volume vol;
    struct jbd2_log log;
    struct disk d;
    long events, at, i;
    int f, lies, lost, rc;

    for (f = 0; f < FORMATS - 1; f++) {
        disk_make(&d, VOLUME, formats[f].size);
        vol = disk_volume(&d);
        for (lies = 0; lies < 2; lies++) {
            dice = 500u + (uint32_t)f;
            maker_random(m, &formats[f], 70);
            disk_load(&d, m->volume);
            maker_open(m, &log, &vol);
            (void)jbd2_recover(&vol, &log, JBD2_REPLAY, &out);
            events = d.events;
            lost = 0;
            for (i = 0; i < (lies ? 16 : events); i++) {
                at = lies ? events - i % 2 : i + 1;
                disk_load(&d, m->volume);
                d.cut_at = at;
                d.lies = lies;
                rc = jbd2_recover(&vol, &log, JBD2_REPLAY, &out);
                CHECK((rc != 0 && out.why) || at == events, "%s: cut %ld: no error", m->f->name,
                      at);
                disk_restart(&d);
                d.cut_at = 1 + (long)roll((uint32_t)events);
                (void)jbd2_recover(&vol, &log, JBD2_REPLAY, &out);
                disk_restart(&d);
                rc = jbd2_recover(&vol, &log, JBD2_REPLAY, &out);
                if (rc != 0 || !maker_reached(m, d.bytes, m->sequence + m->n + 1)) {
                    lost++;
                }
            }
            CHECK(lies ? lost > 0 : lost == 0, "%s: %d of %ld cuts lost, %s", m->f->name, lost, i,
                  lies ? "without flushes" : "with them");
            jbd2_log_close(&log);
        }
        disk_free(&d);
    }
}

/** Fail each write and each flush in turn, then each page of memory. The replay
 * says so, the journal is left as it was until every block is in its place,
 * and the next replay ends as if nothing had been. */
static void fault_rows(void)
{
    struct maker *m = &maker;
    struct jbd2_recovery out;
    struct jbd2_volume vol;
    struct jbd2_log log;
    struct disk d;
    long events, at, blocks;
    int f, rc = 0, heap;

    for (f = 1; f < FORMATS - 1; f += 3) {
        disk_make(&d, VOLUME, formats[f].size);
        vol = disk_volume(&d);
        dice = 900u + (uint32_t)f;
        maker_random(m, &formats[f], 100);
        disk_load(&d, m->volume);
        maker_open(m, &log, &vol);
        (void)jbd2_recover(&vol, &log, JBD2_REPLAY, &out);
        events = d.events;
        for (heap = 0; heap < 2; heap++) {
            for (at = 1; heap || at <= events; at++) {
                disk_load(&d, m->volume);
                d.fail_event = heap ? 0 : at;
                kheap_host_pages_left = heap ? at - 1 : -1;
                blocks = kheap_host_blocks;
                rc = jbd2_recover(&vol, &log, JBD2_REPLAY, &out);
                CHECK(kheap_host_blocks == blocks, "%s: fault %ld: memory kept", m->f->name, at);
                if (heap && kheap_host_pages_left > 0) {
                    break;
                }
                kheap_host_pages_left = -1;
                CHECK((heap && rc == 0) || (rc == (heap ? -ENOMEM : -EIO) && out.why),
                      "%s: fault %ld: %d", m->f->name, at, rc);
                CHECK(rc == 0 || at == events ||
                          memcmp(journal_block(m, d.bytes, 0), journal_block(m, m->volume, 0),
                                 d.size) == 0,
                      "%s: fault %ld: the journal is changed", m->f->name, at);
                CHECK(!heap || rc == 0 || d.events == 0, "%s: page %ld: %ld writes", m->f->name, at,
                      d.events);
                d.fail_event = 0;
                rc = jbd2_recover(&vol, &log, JBD2_REPLAY, &out);
                CHECK(rc == 0 && maker_reached(m, d.bytes, m->sequence + m->n + 1),
                      "%s: fault %ld: the replay after it", m->f->name, at);
            }
            CHECK(rc == 0, "%s: a replay with enough memory: %d", m->f->name, rc);
            kheap_host_pages_left = -1;
        }
        jbd2_log_close(&log);
        disk_free(&d);
    }
}

/** Make each block of the log unreadable in turn. A record of a whole
 * transaction stops the replay; a copy does so when it is wanted, and one that
 * is revoked, or of the transaction without an end, is not read for its own
 * sake. */
static void unreadable_rows(void)
{
    struct maker *m = &maker;
    struct jbd2_recovery out;
    struct jbd2_volume vol;
    struct jbd2_log log;
    struct disk d;
    int f, i, rc, passed, stopped;

    for (f = 1; f < FORMATS - 1; f++) {
        disk_make(&d, VOLUME, formats[f].size);
        vol = disk_volume(&d);
        dice = 40u + (uint32_t)f;
        maker_random(m, &formats[f], 80);
        maker_open(m, &log, &vol);
        passed = stopped = 0;
        for (i = -1; i < m->marks; i++) {
            disk_load(&d, m->volume);
            (void)jbd2_log_block(&log, i < 0 ? 0 : m->mark[i].block, &d.bad);
            rc = jbd2_recover(&vol, &log, JBD2_REPLAY, &out);
            CHECK((rc == 0 && out.why == NULL) || (rc == -EIO && out.why), "%s: block %d: %d",
                  m->f->name, i, rc);
            if (rc == 0) {
                CHECK(i >= 0 && m->mark[i].type == 0 &&
                          maker_reached(m, d.bytes, m->sequence + m->n + 1),
                      "%s: unreadable block %d passed over", m->f->name, i);
                passed++;
                continue;
            }
            stopped++;
            CHECK(memcmp(journal_block(m, d.bytes, 0), journal_block(m, m->volume, 0), d.size) == 0,
                  "%s: unreadable block %d: the journal is changed", m->f->name, i);
            d.bad = 0;
            rc = jbd2_recover(&vol, &log, JBD2_REPLAY, &out);
            CHECK(rc == 0 && maker_reached(m, d.bytes, m->sequence + m->n + 1),
                  "%s: unreadable block %d: the replay after it", m->f->name, i);
        }
        /* The older checksum is over every copy, so it wants them all. */
        CHECK(stopped > 0 && (passed > 0 || (m->f->compat & JBD2_COMPAT_CHECKSUM)),
              "%s: %d unreadable blocks stopped it, %d did not", m->f->name, stopped, passed);
        jbd2_log_close(&log);
        disk_free(&d);
    }
}

/* ---- damage ---- */

/** A journal of five transactions and one without a commit, each of two
 * descriptors with three copies and, for the third, one revoke block, and no
 * block copied twice. */
static void maker_plain(struct maker *m, const struct format *f)
{
    uint64_t blk[3];
    uint32_t n, k, i, next = 10;

    dice = 31;
    maker_begin(m, f, JOURNAL - 20, 500);
    for (n = 0; n < 6; n++) {
        for (k = 0; k < 2; k++) {
            for (i = 0; i < 3; i++) {
                blk[i] = next++;
            }
            maker_blocks(m, blk, 3, 0);
        }
        if (n == 2) {
            blk[0] = 11;
            maker_revokes(m, blk, 1);
        }
        if (n < 5) {
            maker_commit(m);
        }
    }
    maker_model(m, m->n);
}

/** The `nth` block of the log noted as `type` in transaction `n`, in the
 * maker's volume. */
static uint8_t *maker_find(struct maker *m, uint32_t type, uint32_t n, int nth)
{
    int i;

    for (i = 0; i < m->marks; i++) {
        if (m->mark[i].type == type && m->mark[i].transaction == n && nth-- == 0) {
            return journal_block(m, m->volume, m->mark[i].block);
        }
    }
    printf("  FAIL: no such block\n");
    exit(1);
    return NULL;
}

/** Replay what the maker holds, whose first `n` transactions are to be found
 * whole: `rc` is wanted, with `why` in the reason, and the model's end. After
 * a fault the journal is as it was, and with `none` nothing is written. */
static void damage_row(const char *what, struct maker *m, uint32_t n, int want, const char *why,
                       int none)
{
    struct jbd2_recovery out;
    struct jbd2_volume vol;
    struct jbd2_log log;
    struct disk d;
    int rc;

    disk_make(&d, VOLUME, m->f->size);
    vol = disk_volume(&d);
    disk_load(&d, m->volume);
    maker_open(m, &log, &vol);
    rc = jbd2_recover(&vol, &log, JBD2_REPLAY, &out);
    CHECK(rc == want, "%s: %s: %d, not %d", m->f->name, what, rc, want);
    CHECK(want == 0 ? out.why == NULL : says(out.why, why), "%s: %s: said %s", m->f->name, what,
          out.why);
    CHECK(none || out.transactions == n, "%s: %s: %u transactions, not %u", m->f->name, what,
          out.transactions, n);
    if (none) {
        CHECK(d.events == 0, "%s: %s: %ld writes", m->f->name, what, d.events);
    } else if (want == 0) {
        CHECK(maker_reached(m, d.bytes, m->sequence + n + 1), "%s: %s: not the model's volume",
              m->f->name, what);
    } else {
        CHECK(memcmp(d.bytes, m->want, VOLUME * (unsigned long)d.size) == 0,
              "%s: %s: not the model's volume", m->f->name, what);
        CHECK(memcmp(d.medium, m->want, VOLUME * (unsigned long)d.size) == 0,
              "%s: %s: what was written is not flushed", m->f->name, what);
    }
    jbd2_log_close(&log);
    disk_free(&d);
}

/** Each kind of block damaged, in the middle of the log and at its end, judged
 * as Linux's do_one_pass does. */
static void damage_rows(void)
{
    struct maker *m = &maker;
    uint8_t *p;
    uint32_t b;
    int f, i, sums;

    for (f = 0; f < FORMATS - 1; f++) {
        sums = tail(&formats[f]) != 0;
        maker_plain(m, &formats[f]);
        damage_row("whole", m, 5, 0, NULL, 0);

        maker_plain(m, &formats[f]);
        *maker_find(m, JBD2_COMMIT, 3, 0) ^= 1;
        maker_model(m, 3);
        damage_row("no commit block", m, 3, 0, NULL, 0);

        maker_plain(m, &formats[f]);
        maker_find(m, JBD2_COMMIT, 0, 0)[11] ^= 1;
        maker_model(m, 0);
        damage_row("the first of another ID", m, 0, 0, NULL, 0);

        maker_plain(m, &formats[f]);
        maker_find(m, JBD2_DESCRIPTOR, 5, 1)[20] ^= 1;
        maker_find(m, 0, 5, 1)[77] ^= 1;
        maker_model(m, 5);
        damage_row("the end without a commit", m, 5, 0, NULL, 0);

        for (i = 0; i < 5 && (sums || formats[f].compat); i += 2) {
            maker_plain(m, &formats[f]);
            maker_find(m, JBD2_COMMIT, (uint32_t)i, 0)[sums ? 58 : 18] ^= 0x40;
            maker_model(m, (uint32_t)i);
            damage_row("a commit block", m, (uint32_t)i, -EBADMSG, "commit", 0);
        }
        if (formats[f].compat) {
            maker_plain(m, &formats[f]);
            maker_find(m, 0, 2, 4)[100] ^= 1;
            maker_model(m, 2);
            damage_row("a copy under the older checksum", m, 2, -EBADMSG, "commit", 0);
            maker_plain(m, &formats[f]);
            p = maker_find(m, JBD2_COMMIT, 2, 0);
            memset(p + 12, 0, 8);
            maker_model(m, 5);
            damage_row("a commit block without the older checksum", m, 5, 0, NULL, 0);
            p[12] = 4;
            maker_model(m, 2);
            damage_row("a commit block with an unknown one", m, 2, -EBADMSG, "commit", 0);
        }
        if (!sums) {
            continue;
        }
        for (i = 0; i < 5; i += 2) {
            maker_plain(m, &formats[f]);
            maker_find(m, JBD2_DESCRIPTOR, (uint32_t)i, 1)[14] ^= 1;
            damage_row("a descriptor", m, 5, -EBADMSG, "record", 1);

            /* Transaction 0's second copy, block 11, is revoked: one more
             * damaged byte there changes nothing. */
            maker_plain(m, &formats[f]);
            maker_find(m, 0, 0, 1)[9] ^= 1;
            p = maker_find(m, 0, (uint32_t)i, 5);
            p[m->f->size - 1] ^= 1;
            memcpy(m->want + (10 + 6 * (uint32_t)i + 5) * m->f->size,
                   m->volume + (10 + 6 * (uint32_t)i + 5) * m->f->size, m->f->size);
            for (b = 0; b < JOURNAL; b++) {
                memcpy(journal_block(m, m->want, b), journal_block(m, m->volume, b), m->f->size);
            }
            damage_row("a copy", m, 5, -EBADMSG, "copied", 0);
        }
        maker_plain(m, &formats[f]);
        maker_find(m, JBD2_REVOKE, 2, 0)[19] ^= 1;
        damage_row("a revoke block", m, 5, -EBADMSG, "record", 1);

        /* A block with an older time than the commit before it was left by an
         * earlier use of the log, and ends it without a word. */
        maker_plain(m, &formats[f]);
        memset(maker_find(m, JBD2_COMMIT, 3, 0) + 48, 0, 8);
        maker_model(m, 3);
        damage_row("an old commit block", m, 3, 0, NULL, 0);
        maker_find(m, JBD2_DESCRIPTOR, 3, 0)[14] ^= 1;
        maker_model(m, 3);
        damage_row("an old descriptor", m, 3, 0, NULL, 0);

        /* A commit block of which the disk wrote the first sector alone. */
        maker_plain(m, &formats[f]);
        memset(maker_find(m, JBD2_COMMIT, 2, 0) + 512, 0xcc, m->f->size - 512);
        maker_model(m, 5);
        damage_row("the first sector of a commit block", m, 5, 0, NULL, 0);
    }
}

/* ---- a journal made to hurt ---- */

/** Set the block that tag `i` of the descriptor `p` names, and the
 * checksum. */
static void tag_aim(struct maker *m, uint8_t *p, int i, uint64_t blk)
{
    uint32_t bytes = m->f->incompat & JBD2_INCOMPAT_CSUM_V3
                         ? 16
                         : 8 + (m->f->incompat & JBD2_INCOMPAT_CSUM_V2 ? 2u : 0u) +
                               (m->f->incompat & JBD2_INCOMPAT_64BIT ? 4u : 0u);
    uint8_t *tag = p + 12 + (i ? 16 + (uint32_t)i * bytes : 0);

    big_put(tag, 4, blk & 0xffffffffu);
    if (m->f->incompat & JBD2_INCOMPAT_64BIT) {
        big_put(tag + 8, 4, blk >> 32);
    }
    record_sum(m, p);
}

/** Tags that lead out of the volume or into the journal, counts past a block,
 * a log that never ends, and revokes without number. */
static void hostile_rows(void)
{
    struct maker *m = &maker;
    struct jbd2_recovery out;
    struct jbd2_volume vol;
    struct jbd2_log log;
    struct disk d;
    uint64_t blk[256];
    uint8_t *p;
    uint32_t i, k;
    int f, rc, same;

    for (f = 0; f < FORMATS - 1; f++) {
        if (formats[f].compat) {
            continue; /* the damaged checksum would be found first */
        }
#define AIM(n, to, want, why, none)                              \
    do {                                                         \
        maker_plain(m, &formats[f]);                             \
        tag_aim(m, maker_find(m, JBD2_DESCRIPTOR, n, 1), 2, to); \
        maker_model(m, 5);                                       \
        damage_row("a tag at " #to, m, 5, want, why, none);      \
    } while (0)
        AIM(4, VOLUME, -EUCLEAN, "outside", 1);
        AIM(4, 0xffffffffu, -EUCLEAN, "outside", 1);
        AIM(4, PIECE_1, -EUCLEAN, "itself", 1);
        AIM(4, PIECE_1 + 599, -EUCLEAN, "itself", 1);
        AIM(4, PIECE_2 + 499, -EUCLEAN, "itself", 1);
        AIM(5, VOLUME, 0, NULL, 0);
        if (formats[f].size == 1024) {
            AIM(4, 0, -EUCLEAN, "outside", 1);
        }
        if (formats[f].incompat & JBD2_INCOMPAT_64BIT) {
            AIM(4, (uint64_t)1 << 32 | 20, -EUCLEAN, "outside", 1);
            AIM(4, ~(uint64_t)0, -EUCLEAN, "outside", 1);
        }
#undef AIM
        if (formats[f].version == 2) {
            maker_plain(m, &formats[f]);
            p = maker_find(m, JBD2_REVOKE, 2, 0);
            big_put(p + 12, 4, m->f->size - tail(m->f) + 1);
            record_sum(m, p);
            damage_row("a revoke count past the block", m, 5, -EUCLEAN, "count", 1);
            big_put(p + 12, 4, 0xffffffffu);
            record_sum(m, p);
            damage_row("a revoke count of 2^32 - 1", m, 5, -EUCLEAN, "count", 1);
            big_put(p + 12, 4, 3);
            record_sum(m, p);
            m->revokes = 0;
            maker_model(m, 5);
            damage_row("a revoke count below the header", m, 5, 0, NULL, 0);
        }

        /* A log of one transaction's records and nothing else goes round. */
        for (k = 0; k < 2; k++) {
            maker_begin(m, &formats[f], 700, 9);
            while (m->used < JOURNAL - 1) {
                p = maker_next(m, k ? JBD2_REVOKE : JBD2_DESCRIPTOR, 0);
                big_put(p + 12, 4, k ? 16 : 0);
                memset(p + 16, 0, m->f->size - 16 - tail(m->f));
                record_sum(m, p);
            }
            maker_model(m, 0);
            damage_row(k ? "nothing but revokes" : "nothing but descriptors", m, 0, 0, NULL, 0);
        }
    }

    /* More revokes than the memory holds: refused when they are of different
     * blocks, and none too many when they are of the same. The maps of the
     * journal take all that they may, which leaves the revokes as much. */
    f = 1;
    for (same = 0; same < 3; same++) {
        maker_begin(m, &formats[f], 1, 9);
        for (i = 0; i < 30; i++) {
            for (k = 0; k < 250; k++) {
                blk[k] = same == 0 ? 1 + i * 45 + k % 45 : same == 1 ? 1 + k : VOLUME + i * 250 + k;
            }
            maker_revokes(m, blk, 250);
            blk[0] = 1 + i;
            maker_blocks(m, blk, 1, 0);
            maker_commit(m);
        }
        maker_model(m, m->n);
        disk_make(&d, VOLUME, m->f->size);
        vol = disk_volume(&d);
        vol.pages = 6;
        disk_load(&d, m->volume);
        maker_open(m, &log, &vol);
        rc = jbd2_recover(&vol, &log, JBD2_REPLAY, &out);
        if (same == 0) {
            CHECK(rc == -EFBIG && says(out.why, "memory") && d.events == 0,
                  "revokes of %u blocks in 4 pages of them: %d", 30u * 45, rc);
        } else {
            CHECK(rc == 0 && maker_reached(m, d.bytes, 9 + 31), "revokes, kind %d: %d", same, rc);
            CHECK(out.revokes == 7500, "revokes, kind %d: %u read", same, out.revokes);
        }
        jbd2_log_close(&log);
        disk_free(&d);
    }
}

/* ---- the superblock ---- */

/** What a superblock may say, one field changed at a time. */
static void super_rows(void)
{
    static const struct {
        const char *what;
        uint32_t at;
        int bytes;
        uint32_t value;
        int want;
        const char *why;
    } rows[] = {
        {"as it is", 32, 4, 0, 0, NULL},
        {"another magic", 0, 4, JBD2_MAGIC + 1, -EUCLEAN, "without"},
        {"a descriptor", 4, 4, JBD2_DESCRIPTOR, -EUCLEAN, "without"},
        {"version 3", 4, 4, 6, -EUCLEAN, "without"},
        {"another block size", 12, 4, 2048, -EUCLEAN, "size"},
        {"longer than the file", 16, 4, JOURNAL + 1, -EUCLEAN, "length"},
        {"shorter than the file", 16, 4, 1024, 0, NULL},
        {"too short", 16, 4, 1023, -EUCLEAN, "length"},
        {"no first block", 20, 4, 0, -EUCLEAN, "length"},
        {"too few blocks after the first", 20, 4, JOURNAL - 1022, -EUCLEAN, "length"},
        {"just enough", 20, 4, JOURNAL - 1023, 0, NULL},
        {"a start past the end", 28, 4, JOURNAL, -EUCLEAN, "starts"},
        {"a start at the end", 28, 4, JOURNAL - 1, 0, NULL},
        {"a start in the superblock's place", 28, 4, 0xffffffffu, -EUCLEAN, "starts"},
        {"an error of an earlier mount", 32, 4, 5, 0, NULL},
        {"an unknown compatible feature", 36, 4, 0x80, 0, NULL},
        {"an unknown incompatible one", 40, 4, 0x40, -EOPNOTSUPP, "unknown"},
        {"an unknown read-only one", 44, 4, 1, -EOPNOTSUPP, "unknown"},
        {"asynchronous commits", 40, 4, JBD2_INCOMPAT_ASYNC_COMMIT, -EOPNOTSUPP, "asynchronous"},
        {"fast commits", 40, 4, JBD2_INCOMPAT_FAST_COMMIT, -EOPNOTSUPP, "fast"},
        {"two volumes", 64, 4, 2, -EOPNOTSUPP, "more than one"},
        {"no user", 64, 4, 0, 0, NULL},
    };
    static const struct format sums3 = {"checksum 3", 2, 0, JBD2_INCOMPAT_CSUM_V3, 1024};
    struct maker *m = &maker;
    struct jbd2_super super;
    const char *why;
    uint8_t *p;
    unsigned i;
    int rc, f;

    for (f = 0; f < 2; f++) {
        for (i = 0; i < sizeof rows / sizeof rows[0]; i++) {
            maker_begin(m, f ? &sums3 : &formats[1], 100, 77);
            p = journal_block(m, m->volume, 0);
            big_put(p + rows[i].at, rows[i].bytes,
                    rows[i].at == 40 ? rows[i].value | m->f->incompat : rows[i].value);
            super_sum(m, m->volume);
            why = NULL;
            rc = jbd2_super_read(p, 1024, JOURNAL, &super, &why);
            CHECK(rc == rows[i].want, "superblock: %s: %d, not %d", rows[i].what, rc, rows[i].want);
            CHECK(rc == 0 || says(why, rows[i].why), "superblock: %s: said %s", rows[i].what, why);
        }
    }
    maker_begin(m, &sums3, 5, 77);
    p = journal_block(m, m->volume, 0);
    for (i = 0; i < 1024; i++) {
        p[i] ^= 0x10;
        /* The bit of byte 43 is checksum 3 itself. */
        CHECK(i == 43 || jbd2_super_read(p, 1024, JOURNAL, &super, &why) != 0,
              "superblock: byte %u", i);
        p[i] ^= 0x10;
    }
    p[80] = 1;
    super_sum(m, m->volume);
    CHECK(jbd2_super_read(p, 1024, JOURNAL, &super, &why) == -EUCLEAN && says(why, "kind"),
          "superblock: checksum type 1");
    p[80] = 4;
    big_put(p + 36, 4, JBD2_COMPAT_CHECKSUM);
    super_sum(m, m->volume);
    CHECK(jbd2_super_read(p, 1024, JOURNAL, &super, &why) == -EUCLEAN && says(why, "two kinds"),
          "superblock: checksums 1 and 3");
    big_put(p + 36, 4, 0);
    big_put(p + 40, 4, JBD2_INCOMPAT_CSUM_V2 | JBD2_INCOMPAT_CSUM_V3);
    super_sum(m, m->volume);
    CHECK(jbd2_super_read(p, 1024, JOURNAL, &super, &why) == -EUCLEAN && says(why, "two kinds"),
          "superblock: checksums 2 and 3");
}

/* ---- a journal made empty, and the choice at a mount ---- */

/** A log that is thrown away: only the superblock is written, whatever the
 * log holds, and no ID it may hold is given out again; and then the replay of
 * the empty log, which writes nothing and skips an ID as Linux does. */
static void wipe_rows(void)
{
    struct maker *m = &maker;
    struct jbd2_recovery out;
    struct jbd2_volume vol;
    struct jbd2_log log;
    struct disk d;
    uint32_t next;
    int kind, rc;

    for (kind = 0; kind < 3; kind++) {
        maker_plain(m, &formats[9]);
        if (kind) {
            maker_find(m, kind == 1 ? JBD2_COMMIT : JBD2_DESCRIPTOR, 2, 0)[58] ^= 1;
        }
        maker_model(m, 0);
        disk_make(&d, VOLUME, m->f->size);
        vol = disk_volume(&d);
        disk_load(&d, m->volume);
        maker_open(m, &log, &vol);
        rc = jbd2_recover(&vol, &log, JBD2_WIPE, &out);
        CHECK(rc == 0 && d.events == 2 && out.why == NULL, "wipe %d: %d, %ld events", kind, rc,
              d.events);
        CHECK(out.sequence == 500 + (kind ? 2 + 1 + JOURNAL - 1 : 5 + 1), "wipe %d: ID %u", kind,
              out.sequence);
        next = out.sequence;
        CHECK(maker_reached(m, d.bytes, next), "wipe %d: the volume", kind);
        rc = jbd2_recover(&vol, &log, JBD2_REPLAY, &out);
        CHECK(rc == 0 && d.events == 2 && out.transactions == 0 && out.sequence == next + 1,
              "wipe %d: the empty log: %d, %ld events, ID %u after %u", kind, rc, d.events,
              out.sequence, next);
        jbd2_log_close(&log);
        disk_free(&d);
    }
}

/** What a mount does, for each of its four facts. */
static void choice_rows(void)
{
    static const int want[16] = {
        /* no replay needed: writable, then read-only, each on a device that
         * can be written and on one that cannot, without noload and with */
        JBD2_WIPE, JBD2_LEAVE, JBD2_LEAVE, JBD2_LEAVE, JBD2_LEAVE, JBD2_LEAVE, JBD2_LEAVE,
        JBD2_LEAVE,
        /* needed */
        JBD2_REPLAY, -EINVAL, -EROFS, -EINVAL, JBD2_REPLAY, JBD2_LEAVE, -EROFS, JBD2_LEAVE};
    int i;

    for (i = 0; i < 16; i++) {
        CHECK(jbd2_mount_choice(i >> 3, i >> 2 & 1, i >> 1 & 1, i & 1) == want[i], "choice %d", i);
    }
}

/* ---- the volumes of others ---- */

/* An ext2, ext3 or ext4 volume, as far as its journal's inode. */
struct ext {
    struct jbd2_volume vol;
    uint8_t inode[128]; /* the first 128 bytes of the journal's inode */
    uint8_t *block;     /* room for a block of the map */
};

/** The entry of the extent tree at `node`, of `room` bytes, that covers
 * `block`: the last that begins at it or before. */
static const uint8_t *extent_find(const uint8_t *node, uint32_t room, uint32_t block)
{
    uint32_t n = (uint32_t)little(node + 2, 2), i;
    const uint8_t *found = NULL;

    for (i = 0; i < n && 12 + 12 * i + 12 <= room; i++) {
        if (little(node + 12 + 12 * i, 4) <= block) {
            found = node + 12 + 12 * i;
        }
    }
    return found;
}

/** Find a run of the journal in a tree of extents. */
static int ext_map_extents(struct ext *e, uint32_t block, uint64_t *phys, uint32_t *count)
{
    const uint8_t *node = e->inode + 40, *entry;
    uint32_t room = 60, first, len, depth, level;

    for (level = 0; level <= 5; level++) {
        if (little(node, 2) != 0xf30a) {
            return -EUCLEAN;
        }
        depth = (uint32_t)little(node + 6, 2);
        entry = extent_find(node, room, block);
        if (!entry) {
            return JBD2_MAP_HOLE;
        }
        first = (uint32_t)little(entry, 4);
        if (depth == 0) {
            len = (uint32_t)little(entry + 4, 2);
            *phys = (little(entry + 6, 2) << 32 | little(entry + 8, 4)) + (block - first);
            level = len > 0x8000 ? JBD2_MAP_UNWRITTEN : 0;
            len = level ? len - 0x8000 : len;
            if (block - first >= len) {
                return JBD2_MAP_HOLE;
            }
            *count = *count < len - (block - first) ? *count : len - (block - first);
            return (int)level;
        }
        if (e->vol.read(e->vol.arg, little(entry + 8, 2) << 32 | little(entry + 4, 4), 1,
                        e->block)) {
            return -EIO;
        }
        node = e->block;
        room = e->vol.block_size;
    }
    return -EUCLEAN;
}

/** Find a run of the journal, as struct jbd2_inode asks. */
static int ext_map(void *arg, uint32_t block, uint64_t *phys, uint32_t *count)
{
    struct ext *e = arg;
    uint32_t each = e->vol.block_size / 4, span = 1, at = block, level;
    uint64_t next;

    if (little(e->inode + 32, 4) & 0x80000) {
        return ext_map_extents(e, block, phys, count);
    }
    *count = 1;
    if (block < 12) {
        *phys = little(e->inode + 40 + 4 * block, 4);
        return *phys ? 0 : JBD2_MAP_HOLE;
    }
    at -= 12;
    for (level = 0; level < 3 && at >= span * each; level++) {
        at -= span * each;
        span *= each;
    }
    next = little(e->inode + 40 + 4 * (12 + level), 4);
    for (; next && e->vol.read(e->vol.arg, next, 1, e->block) == 0; span /= each) {
        next = little(e->block + 4 * (at / span % each), 4);
        if (span == 1) {
            *phys = next;
            return next ? 0 : JBD2_MAP_HOLE;
        }
    }
    return next ? -EIO : JBD2_MAP_HOLE;
}

/** Take the volume whose superblock is `super` and whose blocks `vol` reads,
 * and open its journal. */
static int ext_open(struct ext *e, const uint8_t *super, struct jbd2_volume *vol,
                    struct jbd2_log *log, const char **why)
{
    uint32_t ino = (uint32_t)little(super + 224, 4), per_group = (uint32_t)little(super + 40, 4);
    uint32_t wide = little(super + 96, 4) & 0x80 ? (uint32_t)little(super + 254, 2) : 32;
    uint32_t inode_size = (uint32_t)little(super + 88, 2), size = 1024u << little(super + 24, 4);
    struct jbd2_inode inode;
    uint64_t at;
    int rc;

    *why = "no volume with a journal in it";
    if (little(super + 56, 2) != 0xef53 || !(little(super + 92, 4) & 4) || !ino || !per_group) {
        return -EINVAL;
    }
    vol->block_size = size;
    vol->first = little(super + 20, 4);
    vol->blocks = little(super + 4, 4);
    if (wide > 32) {
        vol->blocks |= little(super + 336, 4) << 32;
    }
    e->vol = *vol;
    e->block = memory(size);
    at = (vol->first + 1) * size + (uint64_t)((ino - 1) / per_group) * wide;
    if (e->vol.read(e->vol.arg, at / size, 1, e->block)) {
        return -EIO;
    }
    at = at % size;
    at = little(e->block + at + 8, 4) | (wide > 32 ? little(e->block + at + 40, 4) << 32 : 0);
    at = at * size + (uint64_t)((ino - 1) % per_group) * inode_size;
    if (e->vol.read(e->vol.arg, at / size, 1, e->block)) {
        return -EIO;
    }
    memcpy(e->inode, e->block + at % size, sizeof e->inode);
    inode.arg = e;
    inode.map = ext_map;
    inode.owned = NULL;
    inode.mode = (uint32_t)little(e->inode, 2);
    inode.links = (uint32_t)little(e->inode + 26, 2);
    inode.flags = (uint32_t)little(e->inode + 32, 4);
    inode.size = little(e->inode + 4, 4) | little(e->inode + 108, 4) << 32;
    rc = jbd2_log_open(log, vol, &inode, why);
    free(e->block);
    return rc;
}

/** Read the file at `path` whole, to `kept` when that has room for its
 * `*size` bytes, or to memory of its own. */
static uint8_t *file_read(const char *path, uint64_t *size, uint8_t *kept)
{
    void *f = fopen(path, "rb");
    uint8_t *bytes = NULL;
    uint64_t room = kept ? *size : 0;

    if (f && fseek(f, 0, 2) == 0) {
        *size = (uint64_t)ftell(f);
        bytes = kept && *size == room ? kept : memory(*size);
        if (fseek(f, 0, 0) != 0 || fread(bytes, 1, *size, f) != *size) {
            bytes = NULL;
        }
    }
    if (f) {
        fclose(f);
    }
    if (!bytes) {
        printf("  FAIL: %s cannot be read\n", path);
        exit(1);
    }
    return bytes;
}

/** Write `bytes` to the file at `path`, pieces of zeros as holes, since an
 * image has little else. */
static void file_write(const char *path, const uint8_t *bytes, uint64_t size)
{
    void *f = fopen(path, "wb");
    uint64_t at, n;
    int ok = f != NULL;

    for (at = 0; ok && at < size; at += n) {
        n = size - at < 4096 ? size - at : 4096;
        if (at + n < size && bytes[at] == 0 && memcmp(bytes + at, bytes + at + 1, n - 1) == 0) {
            continue;
        }
        ok = fseek(f, (long)at, 0) == 0 && fwrite(bytes + at, 1, n, f) == n;
    }
    if (!ok || fclose(f) != 0) {
        printf("  FAIL: %s cannot be written\n", path);
        exit(1);
    }
}

/* The fields that e2fsck changes in a superblock and a replay leaves alone. A
 * journal's are its own only after a replay that failed, when e2fsck gives the
 * journal up and has the whole volume checked, and of an empty log, whose ID
 * to skip it writes. */
static struct field {
    const char *name;
    int journal;
    uint32_t at, bytes;
    int seen;
} fields[] = {
    {"s_mtime", 0, 44, 4, 0},           {"s_wtime", 0, 48, 4, 0},
    {"s_mnt_count", 0, 52, 2, 0},       {"s_state", 0, 58, 2, 0},
    {"needs_recovery", 0, 96, 4, 0},    {"orphan_present", 0, 102, 1, 0},
    {"s_kbytes_written", 0, 376, 8, 0}, {"s_checksum", 0, 1020, 4, 0},
    {"s_sequence", 1, 24, 4, 0},        {"s_start", 1, 28, 4, 0},
    {"s_errno", 1, 32, 4, 0},           {"the journal's s_checksum", 1, 252, 4, 0},
};

/** Whether byte `at` of a superblock, the journal's when `journal`, is one
 * that may differ, which is noted. */
static int field_may_differ(int journal, uint64_t at)
{
    unsigned i;

    for (i = 0; i < sizeof fields / sizeof fields[0]; i++) {
        if (fields[i].journal == journal && at >= fields[i].at &&
            at < fields[i].at + fields[i].bytes) {
            fields[i].seen = 1;
            return 1;
        }
    }
    return 0;
}

/** Compare `ours` with `theirs`, `size` bytes each: the count of the bytes
 * that differ and may not, the first of them in `*first`. `journal` is the
 * byte of the journal's superblock, whose fields may differ when `loose`. */
static long volumes_differ(const uint8_t *ours, const uint8_t *theirs, uint64_t size,
                           uint64_t journal, int loose, uint64_t *first)
{
    uint64_t at, i;
    long count = 0;

    for (at = 0; at < size; at += 1024) {
        if (memcmp(ours + at, theirs + at, 1024) == 0) {
            continue;
        }
        for (i = at; i < at + 1024; i++) {
            if (ours[i] == theirs[i] || (at == 1024 && field_may_differ(0, i - at)) ||
                (at == journal && loose && field_may_differ(1, i - at))) {
                continue;
            }
            if (count++ == 0) {
                *first = i;
            }
        }
    }
    return count;
}

/** Replay a copy of `image` here and one by e2fsck, and compare them. Returns
 * what the replay here did. Hundreds of images of one size come one after
 * another, so the memory of the last is kept. */
static int judge(const char *what, const uint8_t *image, uint64_t bytes, struct jbd2_recovery *out)
{
    static struct disk d;
    static uint8_t *theirs;
    static uint64_t room;
    const char *path = fix_path("e2fsck.img");
    const char *argv[] = {host_tool_path("e2fsck"), "-y", "-E", "journal_only", path, NULL};
    struct jbd2_volume vol;
    struct jbd2_log log;
    struct ext e;
    const char *why;
    uint64_t journal = 0, size = bytes, first = 0;
    long differ;
    int rc, empty;

    if (room != bytes) {
        disk_free(&d);
        free(theirs);
        disk_make(&d, bytes >> 10, 1024);
        theirs = memory(bytes);
        room = bytes;
    }
    d.size = 1024;
    d.blocks = bytes >> 10;
    disk_load(&d, image);
    vol = disk_volume(&d);
    /* The disk's blocks become the volume's once the superblock is read. */
    d.size = 1024u << little(image + 1024 + 24, 4);
    d.blocks = bytes / d.size;
    rc = ext_open(&e, image + 1024, &vol, &log, &why);
    CHECK(rc == 0, "%s: the journal does not open: %d %s", what, rc, why);
    if (rc != 0) {
        return rc;
    }
    (void)jbd2_log_block(&log, 0, &journal);
    rc = jbd2_recover(&vol, &log, JBD2_REPLAY, out);
    jbd2_log_close(&log);
    file_write(path, image, bytes);
    (void)host_command(argv, fix_path("e2fsck.out"), fix_path("e2fsck.err"), NULL, 0);
    if (file_read(path, &size, theirs) != theirs) {
        CHECK(0, "%s: e2fsck changed the image's length", what);
        return rc;
    }
    journal *= d.size;
    empty = rc == 0 && little(image + journal + JBD2_S_START, 4) == 0;
    CHECK(!empty || big(theirs + journal + JBD2_S_SEQUENCE, 4) == out->sequence,
          "%s: an empty log's next ID is %u", what, out->sequence);
    differ = volumes_differ(d.bytes, theirs, bytes, journal, rc != 0 || empty, &first);
    CHECK(differ == 0,
          "%s: %ld bytes differ from e2fsck's, the first at block %llu byte %llu; %d %s", what,
          differ, first / d.size, first % d.size, rc, out->why ? out->why : "");
    return rc;
}

/* The volumes that mke2fs makes and debugfs writes a journal on. */
static const struct {
    const char *name, *type, *block, *features, *open;
    int version_1;
} images[] = {
    {"ext3, 4 KiB", "ext3", "4096", "^resize_inode", "jo", 0},
    {"ext3, 1 KiB", "ext3", "1024", "^resize_inode", "jo", 0},
    {"ext3, version 1", "ext3", "1024", "^resize_inode", "jo", 1},
    {"ext3, checksum 1", "ext3", "1024", "^metadata_csum", "jo -c", 0},
    {"ext4, 64 bits", "ext4", "4096", "64bit,^metadata_csum", "jo", 0},
    {"ext4, checksum 1", "ext4", "4096", "64bit,^metadata_csum", "jo -c", 0},
    {"ext4, checksum 2", "ext4", "1024", "64bit,metadata_csum", "jo -c -v 2", 0},
    {"ext4, checksum 3", "ext4", "4096", "64bit,metadata_csum", "jo -c -v 3", 0},
    {"ext4, checksum 3, 32 bits", "ext4", "2048", "^64bit,metadata_csum", "jo -c", 0},
};

/** The first of the 20 last blocks, which nothing uses, of the images' 12 MiB
 * in blocks of `size` bytes. */
static uint32_t image_spare(const char *size)
{
    return (12u << 20) / (uint32_t)strtoul(size, NULL, 10) - 20;
}

/** Make image `i` in memory. Its journal has five transactions of copies,
 * with revokes of blocks before, after and beside them where the format takes
 * any, and one without a commit. */
static uint8_t *image_make(int i, uint64_t *bytes)
{
    /* Each line: the blocks copied, from the first spare one on, and those
     * revoked; the last has no commit. */
    static const struct {
        int copied[4], revoked[2];
    } lines[] = {{{0, 1, 2, 3}, {3, 1}},
                 {{1, 4, 5, -1}, {5, 9}},
                 {{2, 0, 6, -1}, {0, 0}},
                 {{7, -1, -1, -1}, {0, 0}}};
    const char *path = fix_path("made.img"), *data = fix_path("blocks"), *cmds = fix_path("cmds");
    const char *mke2fs[] = {host_tool_path("mke2fs"),
                            "-q",
                            "-F",
                            "-t",
                            images[i].type,
                            "-b",
                            images[i].block,
                            "-O",
                            images[i].features,
                            "-J",
                            "size=4",
                            "-E",
                            "lazy_itable_init=0",
                            path,
                            "12M",
                            NULL};
    const char *debugfs[] = {host_tool_path("debugfs"), "-w", "-f", cmds, path, NULL};
    int plain = images[i].version_1 || strstr(images[i].name, "checksum 1") != NULL;
    uint8_t *bytes_of, *image;
    char text[2048];
    uint32_t spare = image_spare(images[i].block);
    unsigned long n, line;
    int k;

    bytes_of = memory(16 * 4096);
    for (k = 0; k < 16 * 4096; k++) {
        bytes_of[k] = (uint8_t)(roll(256));
    }
    for (k = 0; k < 16; k += 3) {
        big_put(bytes_of + k * 4096, 4, JBD2_MAGIC); /* copies that are escaped */
    }
    file_write(data, bytes_of, 16 * 4096);
    free(bytes_of);
    n = (unsigned long)snprintf(text, sizeof text, "%s\n", images[i].open);
    for (line = 0; line < sizeof lines / sizeof lines[0]; line++) {
        n +=
            (unsigned long)snprintf(text + n, sizeof text - n, "jw %s-b %u", line == 3 ? "-c " : "",
                                    spare + (uint32_t)lines[line].copied[0]);
        for (k = 1; k < 4 && lines[line].copied[k] >= 0; k++) {
            n += (unsigned long)snprintf(text + n, sizeof text - n, ",%u",
                                         spare + (uint32_t)lines[line].copied[k]);
        }
        n += (unsigned long)snprintf(text + n, sizeof text - n, " %s\n", data);
        if (!plain && lines[line].revoked[0]) {
            n += (unsigned long)snprintf(text + n, sizeof text - n, "jw -r %u,%u\n",
                                         spare + (uint32_t)lines[line].revoked[0],
                                         spare + (uint32_t)lines[line].revoked[1]);
        }
    }
    n += (unsigned long)snprintf(text + n, sizeof text - n, "jc\n");
    file_write(cmds, (uint8_t *)text, n);
    CHECK(host_command(mke2fs, fix_path("mke2fs.out"), fix_path("mke2fs.err"), NULL, 0) == 0,
          "%s: mke2fs", images[i].name);
    CHECK(host_command(debugfs, fix_path("debugfs.out"), fix_path("debugfs.err"), NULL, 0) == 0,
          "%s: debugfs", images[i].name);
    image = file_read(path, bytes, NULL);
    return image;
}

/* The blocks at the front of an image's journal that hold its log, the
 * superblock among them. */
#define IMAGE_LOG 24u

/** Find the bytes in `image` where they lie. */
static void image_journal(uint8_t *image, uint64_t bytes, uint8_t *at[IMAGE_LOG])
{
    struct jbd2_volume vol;
    struct jbd2_log log;
    struct disk d;
    struct ext e;
    const char *why;
    uint64_t phys = 0;
    uint32_t i;

    disk_make(&d, bytes >> 10, 1024);
    disk_load(&d, image);
    vol = disk_volume(&d);
    d.size = 1024u << little(image + 1024 + 24, 4);
    d.blocks = bytes / d.size;
    CHECK(ext_open(&e, image + 1024, &vol, &log, &why) == 0, "an image's journal: %s", why);
    for (i = 0; i < IMAGE_LOG; i++) {
        (void)jbd2_log_block(&log, i, &phys);
        at[i] = image + phys * d.size;
    }
    jbd2_log_close(&log);
    disk_free(&d);
}

/** Each image as it was made, and then with one byte of each block of its log
 * changed in turn: a word of the ID, of a tag or a count, and of a commit's
 * time. */
static void image_rows(void)
{
    static const uint32_t changed[] = {11, 15, 55};
    struct jbd2_recovery out;
    uint8_t *image, *p, *at[IMAGE_LOG];
    uint64_t bytes;
    char what[128];
    uint32_t block, k;
    int i, rc, refused, judged = 0;

    dice = 4242;
    for (i = 0; i < (int)(sizeof images / sizeof images[0]); i++) {
        image = image_make(i, &bytes);
        image_journal(image, bytes, at);
        p = at[0];
        if (images[i].version_1) {
            big_put(p + 4, 4, JBD2_SUPER_V1);
            memset(p + 36, 0, 1024 - 36);
        }
        CHECK(little(image + 1024 + 96, 4) & 4, "%s: no journal to replay", images[i].name);
        rc = judge(images[i].name, image, bytes, &out);
        CHECK(rc == 0 && out.transactions >= 3 && out.written >= 6, "%s: %d, %u transactions",
              images[i].name, rc, out.transactions);
        refused = 0;
        for (block = 1; block < IMAGE_LOG; block++) {
            for (k = 0; k < 3; k++) {
                p = at[block] + changed[k];
                *p ^= 1;
                snprintf(what, sizeof what, "%s, byte %u of block %u", images[i].name, changed[k],
                         block);
                refused += judge(what, image, bytes, &out) != 0;
                *p ^= 1;
                judged++;
            }
        }
        /* The version without checksums sees only a changed ID. */
        CHECK((refused > 0) == (strstr(images[i].name, "checksum") != NULL),
              "%s: %d damaged journals refused", images[i].name, refused);
        free(image);
    }
    printf("jbd2_recover_hosttest: %d damaged images as e2fsck leaves them; they differ in:",
           judged);
    for (k = 0; k < sizeof fields / sizeof fields[0]; k++) {
        if (fields[k].seen) {
            printf(" %s", fields[k].name);
        }
    }
    printf("\n");
}

/* ---- the program as a tool ---- */

#define LOG_SECTOR 512u
#define LOG_MAGIC  0x6a736677736872ull /* of Linux's dm-log-writes */
#define LOG_FLUSH  1

/* The image a tool replays in its place, and the log of what it wrote. */
struct tool {
    int fd;
    uint32_t size;
    void *log;
    uint64_t entries;
};

/** Store `v` in the `n` bytes at `p`, the lowest first. */
static void little_put(uint8_t *p, int n, uint64_t v)
{
    for (; n-- > 0; v >>= 8) {
        *p++ = (uint8_t)v;
    }
}

/** Log an entry of `bytes` bytes written at `at`, or a flush. */
static int tool_log(struct tool *t, uint64_t at, const uint8_t *from, uint32_t bytes)
{
    uint8_t head[LOG_SECTOR] = {0};

    little_put(head, 8, at / LOG_SECTOR);
    little_put(head + 8, 8, bytes / LOG_SECTOR);
    little_put(head + 16, 8, bytes ? 0 : LOG_FLUSH);
    t->entries++;
    return fwrite(head, 1, sizeof head, t->log) == sizeof head &&
                   fwrite(from, 1, bytes, t->log) == bytes
               ? 0
               : -EIO;
}

/** Read blocks of the image. */
static int tool_read(void *arg, uint64_t blk, uint32_t count, uint8_t *to)
{
    const struct tool *t = arg;
    unsigned long bytes = (unsigned long)count * t->size;

    return pread(t->fd, to, bytes, (long)(blk * t->size)) == (long)bytes ? 0 : -EIO;
}

/** Write one. */
static int tool_write(void *arg, uint64_t blk, const uint8_t *from)
{
    struct tool *t = arg;

    return pwrite(t->fd, from, t->size, (long)(blk * t->size)) == (long)t->size
               ? tool_log(t, blk * t->size, from, t->size)
               : -EIO;
}

/** Log a flush, which the image itself needs none of. */
static int tool_flush(void *arg)
{
    return tool_log(arg, 0, NULL, 0);
}

/** What a mount does after the replay: read the superblock anew, since the
 * log may have held it, and take needs_recovery from it. */
static int tool_unmark(struct tool *t)
{
    uint64_t blk = 1024 / t->size;
    uint8_t *block = memory(t->size), *super = block + 1024 % t->size;
    int rc = tool_read(t, blk, 1, block);

    if (rc == 0) {
        little_put(super + 96, 4, little(super + 96, 4) & ~4ull);
        if (little(super + 100, 4) & 0x400) {
            little_put(super + 1020, 4, slow_crc32c(~0u, super, 1020));
        }
        rc = tool_write(t, blk, block);
    }
    free(block);
    return rc ? rc : tool_flush(t);
}

/** Do with the journal of the image at `path`, in its place, what a mount
 * does, and write to the file `log` each write and flush, as dm-log-writes
 * and QEMU's blklogwrites do: 0, or 1 with the reason printed. */
static int tool_replay(const char *path, const char *log_path)
{
    struct jbd2_recovery out = {0};
    struct jbd2_volume vol;
    struct jbd2_log log;
    struct tool t = {0};
    struct ext e;
    uint8_t super[1024], head[LOG_SECTOR] = {0};
    const char *why = "a file that cannot be read or written";
    int rc = -EIO, how;

    t.fd = open(path, 2);
    t.log = fopen(log_path, "wb");
    if (t.fd >= 0 && t.log && fwrite(head, 1, sizeof head, t.log) == sizeof head &&
        pread(t.fd, super, sizeof super, 1024) == (long)sizeof super) {
        t.size = 1024u << (little(super + 24, 4) & 15);
        vol.arg = &t;
        vol.read = tool_read;
        vol.write = tool_write;
        vol.flush = tool_flush;
        vol.pages = 65536;
        rc = ext_open(&e, super, &vol, &log, &why);
        if (rc == 0) {
            how = jbd2_mount_choice((little(super + 96, 4) & 4) != 0, 0, 0, 0);
            rc = how == JBD2_LEAVE ? 0 : jbd2_recover(&vol, &log, how, &out);
            why = out.why;
            if (rc == 0 && how == JBD2_REPLAY) {
                rc = tool_unmark(&t);
            }
            jbd2_log_close(&log);
        }
        little_put(head, 8, LOG_MAGIC);
        little_put(head + 8, 8, 1);
        little_put(head + 16, 8, t.entries);
        little_put(head + 24, 4, LOG_SECTOR);
        if (fseek(t.log, 0, 0) != 0 || fwrite(head, 1, sizeof head, t.log) != sizeof head) {
            rc = -EIO;
        }
    }
    if (t.log && fclose(t.log) != 0) {
        rc = -EIO;
    }
    if (t.fd >= 0) {
        close(t.fd);
    }
    printf("replay: %s: %d: %s: %u transactions, %u blocks written, %u revoked\n",
           rc ? "failed" : "done", rc, why ? why : "ok", out.transactions, out.written,
           out.revoked);
    return rc != 0;
}

/** Say how the program is a tool. */
static int usage(void)
{
    printf("usage: jbd2_recover_hosttest [--GROUP-only]\n"
           "       jbd2_recover_hosttest IMAGE LOG\n"
           "       jbd2_recover_hosttest -e IMAGE...\n"
           "The second replays the journal in the image's place, as a mount does, and\n"
           "writes each write and flush to LOG in the format of dm-log-writes. The third\n"
           "holds the replay of each image against e2fsck's and changes neither.\n");
    return 2;
}

/** Judge each image named against e2fsck. */
static int tool_judge(int count, char **paths)
{
    struct jbd2_recovery out;
    uint8_t *image;
    uint64_t bytes;
    int i, rc;

    for (i = 0; i < count; i++) {
        image = file_read(paths[i], &bytes, NULL);
        rc = judge(paths[i], image, bytes, &out);
        printf("judge: %s: %d: %s: %u transactions, %u blocks written, %u revoked\n", paths[i], rc,
               out.why ? out.why : "ok", out.transactions, out.written, out.revoked);
        free(image);
    }
    if (fails == 0) {
        fix_passed();
    }
    return fails != 0;
}

/* The rows, each group with the option that runs it alone. */
static const struct {
    const char *option;
    void (*rows)(void);
} groups[] = {
    {"--crc-only", crc_rows},       {"--inode-only", inode_rows},
    {"--super-only", super_rows},   {"--choice-only", choice_rows},
    {"--random-only", random_rows}, {"--cuts-only", cut_rows},
    {"--faults-only", fault_rows},  {"--unreadable-only", unreadable_rows},
    {"--damage-only", damage_rows}, {"--hostile-only", hostile_rows},
    {"--wipe-only", wipe_rows},     {"--images-only", image_rows},
};

int main(int argc, char **argv)
{
    int i, ran = 0;

    if (argc > 1) {
        if (strcmp(argv[1], "-e") == 0 && argc > 2) {
            return tool_judge(argc - 2, argv + 2);
        }
        if (argv[1][0] != '-' && argc == 3) {
            return tool_replay(argv[1], argv[2]);
        }
    }
    sums_fill();
    for (i = 0; i < (int)(sizeof groups / sizeof groups[0]); i++) {
        if (argc < 2 || strcmp(argv[1], groups[i].option) == 0) {
            dice = 1;
            groups[i].rows();
            ran++;
        }
    }
    if (!ran) {
        return usage();
    }
    maker_begin(&maker, &formats[1], 1, 1);
    free(maker.volume);
    free(maker.want);
    if (fails) {
        printf("jbd2_recover_hosttest: %d failed\n", fails);
        return 1;
    }
    fix_passed();
    printf("jbd2_recover_hosttest: ok\n");
    return 0;
}
