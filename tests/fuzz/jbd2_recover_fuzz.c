/**
 * Fuzz harness for the replay of an ext3 or ext4 journal
 * (sys/fs/jbd2_recover.c). The input is a program that lays out a journal of
 * 1,024 blocks of 1 KiB on a volume of 4,096: its format, then steps that put
 * descriptors, copies, revokes, commits and raw blocks in the log and change
 * bytes of what is there. Every checksum is computed after the change, unless
 * the step says otherwise, or the numbers behind it would never be read. With
 * its first bit set the input is the map of the journal's inode in place of
 * a journal.
 *
 * A replay must end within four readings of the journal, read nothing but the
 * journal, write nothing outside the volume or in the journal but its
 * superblock, that only after a flush, and leave the superblock alone when it
 * fails. After it succeeds a second does nothing. Cut at an event the input
 * names, with any part of what was not flushed lost, and made again, it ends
 * in the same volume.
 *
 * fuzz-deps: rach2/sys/fs/jbd2_recover.c rach2/sys/fs/crc32c.c
 * fuzz-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * fuzz-deps: tests/host/compat/kheap_host.c
 */
#include "../../rach2/sys/fs/jbd2_recover.h"
#include "../../rach2/sys/fs/crc32c.h"
#include "../../rach2/sys/lib/kdef.h"
#include "../../rach2/sys/lib/kerrno.h"
#include "../../rach2/sys/lib/kstring.h"
#include "fuzz.h"

extern int printf(const char *format, ...);
extern void abort(void);
extern int memcmp(const void *a, const void *b, unsigned long n);

#define SIZE    1024u
#define VOLUME  4096u
#define JOURNAL 1024u
#define PIECE_1 2000u /* where the journal's first 600 blocks lie */
#define PIECE_2 1000u /* and the other 424 */
#define EVENTS  4096u

/* The volume, what of it a cut leaves for certain, and the blocks that are
 * not zeros in either, which the next input clears. */
static uint8_t volume[VOLUME][SIZE], medium[VOLUME][SIZE], ended[VOLUME][SIZE], made[VOLUME][SIZE];
static uint8_t waiting[VOLUME], touched[VOLUME];
static uint32_t blocks_read, events, cut_at;
static int flushed;

/* The input. */
static const uint8_t *in, *in_end;

/** Stop the fuzzer with the rule that was broken. */
static void broken(const char *rule)
{
    printf("jbd2_recover-fuzz: replay fault: %s\n", rule);
    abort();
}

/** The next `n` bytes of the input as a number, zeros past its end. */
static uint32_t take(int n)
{
    uint32_t v = 0;

    while (n-- > 0) {
        v = v << 8 | (in < in_end ? *in++ : 0u);
    }
    return v;
}

/** Store `v` at `p`, big-endian. */
static void put(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/** Whether block `blk` of the volume is the journal's. */
static int in_journal(uint64_t blk)
{
    return (blk >= PIECE_1 && blk < PIECE_1 + 600) || (blk >= PIECE_2 && blk < PIECE_2 + 424);
}

/** The bytes of block `block` of the journal, to be changed. */
static uint8_t *journal(uint32_t block)
{
    uint32_t phys = block < 600 ? PIECE_1 + block : PIECE_2 + (block - 600);

    touched[phys] = 1;
    return volume[phys];
}

/** Read blocks of the volume. */
static int fuzz_read(void *arg, uint64_t blk, uint32_t count, uint8_t *to)
{
    uint32_t i;

    (void)arg;
    if (count == 0 || blk >= VOLUME || count > VOLUME - blk) {
        broken("a read outside the volume");
    }
    for (i = 0; i < count; i++) {
        if (!in_journal(blk + i)) {
            broken("a read outside the journal");
        }
        memcpy(to + i * SIZE, volume[blk + i], SIZE);
    }
    blocks_read += count;
    return cut_at && events >= cut_at ? -EIO : 0;
}

/** Write a block, unless the power is gone. */
static int fuzz_write(void *arg, uint64_t blk, const uint8_t *from)
{
    (void)arg;
    if (blk == 0 || blk >= VOLUME) {
        broken("a write outside the volume");
    }
    if (in_journal(blk) && (blk != PIECE_1 || !flushed)) {
        broken("a write in the journal");
    }
    if (++events > EVENTS) {
        broken("more writes than the log has blocks");
    }
    if (cut_at && events > cut_at) {
        return -EIO;
    }
    memcpy(volume[blk], from, SIZE);
    waiting[blk] = touched[blk] = 1;
    flushed = 0;
    return 0;
}

/** Flush the volume, unless the power is gone. */
static int fuzz_flush(void *arg)
{
    uint32_t i;

    (void)arg;
    events++;
    if (cut_at && events >= cut_at) {
        return -EIO;
    }
    for (i = 0; i < VOLUME; i++) {
        if (waiting[i]) {
            memcpy(medium[i], volume[i], SIZE);
            waiting[i] = 0;
        }
    }
    flushed = 1;
    return 0;
}

/** The map of the journal's two pieces. */
static int fuzz_map(void *arg, uint32_t block, uint64_t *phys, uint32_t *count)
{
    uint32_t left = block < 600 ? 600 - block : JOURNAL - block;

    (void)arg;
    *phys = block < 600 ? PIECE_1 + block : PIECE_2 + (block - 600);
    *count = *count < left ? *count : left;
    return 0;
}

/** A map the input makes up: each run is where it says, as long as it
 * says. */
static int input_map(void *arg, uint32_t block, uint64_t *phys, uint32_t *count)
{
    uint32_t how = take(1);

    (void)arg;
    (void)block;
    *phys = take(how & 1 ? 4 : 2);
    if (how & 2) {
        *phys |= (uint64_t)take(4) << 32;
    }
    *count = take(how & 4 ? 4 : 1);
    return how >= 0xf8 ? (int)(how & 3) : 0;
}

/** The checksums of the format. */
static uint32_t sums(uint32_t incompat)
{
    return incompat & (JBD2_INCOMPAT_CSUM_V2 | JBD2_INCOMPAT_CSUM_V3);
}

/** The CRC-32C of the block `p` with the four bytes at `at` zero, stored
 * there. */
static void sum_put(uint8_t *p, uint32_t seed, uint32_t at)
{
    put(p + at, 0);
    put(p + at, crc32c(seed, p, SIZE));
}

/** Set the checksum of the record in the journal's block `block`. */
static void record_sum(uint32_t block, uint32_t seed)
{
    uint8_t *p = journal(block);

    sum_put(p, seed, p[7] == JBD2_COMMIT ? JBD2_C_CHKSUM : SIZE - 4);
}

/* The journal under construction. */
struct build {
    uint32_t incompat, seed, sequence, at, used;
};

/** The next block of the log, with the header of a record when `type` is not
 * 0. */
static uint8_t *build_next(struct build *b, uint32_t type)
{
    uint8_t *p = journal(b->at);

    b->at = b->at + 1 == JOURNAL ? 1 : b->at + 1;
    b->used++;
    memset(p, 0, SIZE);
    if (type) {
        put(p, JBD2_MAGIC);
        put(p + 4, type);
        put(p + 8, b->sequence);
    }
    return p;
}

/** A block number from the input: one of the volume's, or any. */
static uint64_t build_target(void)
{
    uint32_t v = take(2);
    uint64_t high;

    if (v == 0xffff) {
        high = take(4);
        return high << 32 | take(4);
    }
    return v & 0x8000 ? v & 0x7fff : v % 64 + 1;
}

/** Put a descriptor in the log and the copies it describes, each of a byte of
 * its own. */
static void build_descriptor(struct build *b)
{
    uint32_t record = b->at, count = take(1) % 24 + 1, i, flags, sum;
    uint8_t *p = build_next(b, JBD2_DESCRIPTOR), *tag = p + JBD2_HEADER, *copy, sequence[4];
    uint64_t blk;

    put(sequence, b->sequence);
    for (i = 0; i < count && tag + 32 <= p + SIZE - 4; i++) {
        flags = take(1);
        flags = i > 0 && !(flags & 0x40) ? flags | JBD2_TAG_SAME_UUID : flags;
        flags = i == count - 1 ? flags | JBD2_TAG_LAST : flags;
        blk = build_target();
        copy = build_next(b, 0);
        memset(copy, (int)(b->used & 0xff), SIZE);
        put(copy + 4, b->sequence);
        sum = crc32c(crc32c(b->seed, sequence, 4), copy, SIZE);
        put(tag, (uint32_t)blk);
        put(tag + 4, flags & 0xffu);
        if (b->incompat & JBD2_INCOMPAT_64BIT) {
            put(tag + 8, (uint32_t)(blk >> 32));
        }
        if (b->incompat & JBD2_INCOMPAT_CSUM_V3) {
            put(tag + 12, sum);
            tag += 16;
        } else {
            if (b->incompat & JBD2_INCOMPAT_CSUM_V2) {
                tag[4] = (uint8_t)(sum >> 8);
                tag[5] = (uint8_t)sum;
                tag += 2;
            }
            tag += b->incompat & JBD2_INCOMPAT_64BIT ? 12 : 8;
        }
        tag += flags & JBD2_TAG_SAME_UUID ? 0 : 16;
    }
    if (sums(b->incompat)) {
        record_sum(record, b->seed);
    }
}

/** Put a revoke block in the log. */
static void build_revoke(struct build *b)
{
    uint32_t record = b->at, count = take(1) % 64, i, at = JBD2_R_HEADER;
    uint8_t *p = build_next(b, JBD2_REVOKE);
    uint64_t blk;

    for (i = 0; i < count; i++) {
        blk = build_target();
        if (b->incompat & JBD2_INCOMPAT_64BIT) {
            put(p + at, (uint32_t)(blk >> 32));
            at += 4;
        }
        put(p + at, (uint32_t)blk);
        at += 4;
    }
    put(p + JBD2_R_COUNT, at);
    if (sums(b->incompat)) {
        record_sum(record, b->seed);
    }
}

/** Put a commit block in the log, and begin the next transaction. */
static void build_commit(struct build *b)
{
    uint32_t record = b->at;
    uint8_t *p = build_next(b, JBD2_COMMIT);

    p[JBD2_C_SEC + 7] = (uint8_t)take(1);
    if (sums(b->incompat)) {
        record_sum(record, b->seed);
    }
    b->sequence++;
}

/** Change a byte of a block of the log, or of the superblock, and set its
 * checksum unless `keep`. */
static void build_change(struct build *b, int super, int keep)
{
    uint32_t block = super ? 0 : take(2) % JOURNAL, at = take(2) % SIZE;
    uint8_t *p = journal(block);

    p[at] = (uint8_t)take(1);
    if (sums(b->incompat) && block != 0 && !keep) {
        record_sum(block, b->seed);
    }
}

/** Lay out the journal the input describes. */
static void build(void)
{
    static const uint32_t formats[8] = {
        JBD2_INCOMPAT_REVOKE,
        JBD2_INCOMPAT_REVOKE | JBD2_INCOMPAT_64BIT,
        JBD2_INCOMPAT_CSUM_V2,
        JBD2_INCOMPAT_CSUM_V2 | JBD2_INCOMPAT_64BIT,
        JBD2_INCOMPAT_CSUM_V3,
        JBD2_INCOMPAT_CSUM_V3 | JBD2_INCOMPAT_64BIT,
        0,
        JBD2_INCOMPAT_REVOKE,
    };
    uint32_t format = take(1) & 15, start = take(2) % (JOURNAL - 1) + 1, step;
    uint8_t *p = journal(0);
    struct build b;

    b.incompat = formats[format & 7];
    b.sequence = take(4);
    b.at = start;
    b.used = 0;
    put(p, JBD2_MAGIC);
    put(p + 4, format == 6 ? JBD2_SUPER_V1 : JBD2_SUPER_V2);
    put(p + JBD2_S_BLOCKSIZE, SIZE);
    put(p + JBD2_S_MAXLEN, JOURNAL);
    put(p + JBD2_S_FIRST, 1);
    put(p + JBD2_S_SEQUENCE, b.sequence);
    put(p + JBD2_S_START, start);
    put(p + JBD2_S_COMPAT, format == 7 ? JBD2_COMPAT_CHECKSUM : 0);
    put(p + JBD2_S_INCOMPAT, b.incompat);
    p[JBD2_S_CHECKSUM_TY] = JBD2_CRC32C_CHKSUM;
    b.seed = crc32c(~0u, p + JBD2_S_UUID, 16);
    while (in < in_end && b.used < 2 * JOURNAL) {
        step = take(1);
        switch (step & 7) {
        case 0:
        case 1:
            build_descriptor(&b);
            break;
        case 2:
            build_revoke(&b);
            break;
        case 3:
        case 4:
            build_commit(&b);
            break;
        case 5:
        case 6:
            build_change(&b, (step & 7) == 6, step & 8);
            break;
        default:
            b.sequence += (step >> 3) - 16u;
        }
    }
    sum_put(p, ~0u, JBD2_S_CHECKSUM);
}

/** Replay the journal once, up to event `cut` when it is not 0. */
static int replay(const struct jbd2_volume *vol, uint32_t cut, struct jbd2_recovery *out)
{
    struct jbd2_inode ino;
    struct jbd2_log log;
    const char *why;
    int rc;

    ino.arg = NULL;
    ino.map = fuzz_map;
    ino.owned = NULL;
    ino.size = JOURNAL * SIZE;
    ino.mode = 0100600;
    ino.links = 1;
    ino.flags = 0;
    if (jbd2_log_open(&log, vol, &ino, &why) != 0) {
        broken("a sound journal inode refused");
    }
    blocks_read = events = 0;
    flushed = 0;
    cut_at = cut;
    rc = jbd2_recover(vol, &log, JBD2_REPLAY, out);
    cut_at = 0;
    jbd2_log_close(&log);
    if (blocks_read > 4 * JOURNAL) {
        broken("more than four readings of the journal");
    }
    if ((rc != 0) != (out->why != NULL)) {
        broken("an error without a reason, or a reason without an error");
    }
    return rc;
}

/** Make `to` what `from` is, in the blocks that are not zeros. */
static void copy(uint8_t (*to)[SIZE], uint8_t (*from)[SIZE])
{
    uint32_t i;

    for (i = 0; i < VOLUME; i++) {
        if (touched[i]) {
            memcpy(to[i], from[i], SIZE);
        }
    }
}

/** Whether two volumes are the same. */
static int same(uint8_t (*a)[SIZE], uint8_t (*b)[SIZE])
{
    uint32_t i;

    for (i = 0; i < VOLUME; i++) {
        if (touched[i] && memcmp(a[i], b[i], SIZE) != 0) {
            return 0;
        }
    }
    return 1;
}

/** Replay the journal of the input, and once more with a cut. */
static void run_journal(const struct jbd2_volume *vol)
{
    uint32_t cut = take(1), lost = take(1), i;
    struct jbd2_recovery out;
    uint8_t super[SIZE];
    int rc;

    build();
    copy(made, volume);
    copy(medium, volume);
    memcpy(super, journal(0), SIZE);
    rc = replay(vol, 0, &out);
    if (rc != 0) {
        if (memcmp(super, journal(0), SIZE) != 0) {
            broken("a journal changed by a replay that failed");
        }
        return;
    }
    copy(ended, volume);
    if (replay(vol, 0, &out) != 0 || events != 0) {
        broken("a second replay that writes or fails");
    }
    if (cut != 0) {
        for (i = 0; i < VOLUME; i++) {
            if (touched[i]) {
                memcpy(volume[i], made[i], SIZE);
                memcpy(medium[i], made[i], SIZE);
            }
        }
        (void)replay(vol, cut, &out);
        for (i = 0; i < VOLUME; i++) {
            if (waiting[i] && (lost >> i % 7 & 1)) {
                memcpy(volume[i], medium[i], SIZE);
            }
            waiting[i] = 0;
        }
        if (replay(vol, 0, &out) != 0 || !same(volume, ended)) {
            broken("a cut replay made again ends in another volume");
        }
    }
}

/** Open a journal whose inode and map the input makes up, and look at each of
 * its blocks. */
static void run_map(const struct jbd2_volume *vol)
{
    static uint8_t seen[VOLUME];
    struct jbd2_inode ino;
    struct jbd2_log log;
    const char *why = NULL;
    uint64_t phys;
    uint32_t i;
    int rc;

    ino.arg = NULL;
    ino.map = input_map;
    ino.owned = NULL;
    ino.size = (uint64_t)take(1) << 32;
    ino.size |= take(4);
    ino.mode = 0100000 | take(2);
    ino.links = take(1);
    ino.flags = take(2);
    rc = jbd2_log_open(&log, vol, &ino, &why);
    if (rc != 0) {
        if (why == NULL || log.by_block.root != NULL || log.by_phys.root != NULL) {
            broken("a refused inode without a reason, or with its tables");
        }
        return;
    }
    memset(seen, 0, sizeof seen);
    for (i = 0; i < log.blocks; i++) {
        if (jbd2_log_block(&log, i, &phys) == 0 || phys == 0 || phys >= VOLUME || seen[phys]) {
            broken("a journal with a block outside the volume or twice");
        }
        seen[phys] = 1;
    }
    for (i = 0; i < VOLUME; i++) {
        if (jbd2_log_holds(&log, i) != seen[i]) {
            broken("a block taken for the journal's that is not");
        }
    }
    jbd2_log_close(&log);
}

/** Run one input. */
int LLVMFuzzerTestOneInput(const unsigned char *data, unsigned long size)
{
    struct jbd2_volume vol;
    uint32_t i, how;

    in = data;
    in_end = data + size;
    vol.arg = NULL;
    vol.read = fuzz_read;
    vol.write = fuzz_write;
    vol.flush = fuzz_flush;
    vol.first = 1;
    vol.blocks = VOLUME;
    vol.block_size = SIZE;
    how = take(1);
    vol.pages = how & 2 ? 12 : 256;
    if (how & 1) {
        run_map(&vol);
    } else {
        run_journal(&vol);
    }
    for (i = 0; i < VOLUME; i++) {
        if (touched[i]) {
            memset(volume[i], 0, SIZE);
            memset(medium[i], 0, SIZE);
            memset(ended[i], 0, SIZE);
            memset(made[i], 0, SIZE);
        }
        touched[i] = waiting[i] = 0;
    }
    return 0;
}
