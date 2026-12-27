/**
 * Fuzz harness for the mount of a volume with a journal (sys/fs/ext2_super.c,
 * ext2_journal.c) under the ext2 driver with the real journal. The input is a
 * mount, its type, flags and options, and a program over a volume of 1200
 * blocks of 1 KiB that the harness lays out: four files, a journal of 1024
 * blocks behind an indirect and a double indirect block, which is empty or has
 * one transaction with copies of the superblock, the descriptors, the blocks'
 * map and the first block of inodes, and an orphan file or none. The steps
 * change the superblock, the descriptor, inodes, the journal's pointers, its
 * superblock and its log, so that what the mount reads again after the replay
 * may be another volume than the one it looked at first.
 *
 * The volume may have ext4's features instead: descriptors of 64 bytes, four
 * groups whose tables stand together in the first, trees of extents, that of
 * the journal with a block of its own, an attribute block that two files share,
 * and the checksums of `metadata_csum` or none. The steps change its maps, its
 * directory and those blocks too. The checksums are made right after the steps,
 * also in the copies in the log, so that what a step changed is met behind
 * them; a step of their own changes a word afterwards.
 *
 * A volume that mounts is worked on, remounted both ways and unmounted, as the
 * input's last bytes say, on a disk that may fail one write. The rules:
 *
 * - A mount that may not write, by the device, or by its type or `noload` where
 *   there is a journal, writes nothing.
 * - A volume that no step changed mounts, every call on it succeeds, and no
 *   fault is found in it; the transaction in its log is replayed.
 * - After an unmount that succeeded the volume asks for no replay and its log
 *   is empty, and it mounts again as it was mounted.
 * - What the disk held after the write the input names, as at a loss of power,
 *   mounts again when no step changed the volume, and stops nothing otherwise.
 *
 * fuzz-deps: rach2/sys/fs/ext2xattr.c rach2/sys/fs/posixacl.c
 * fuzz-deps: rach2/sys/fs/ext2_alloc.c rach2/sys/fs/ext2_batch.c
 * fuzz-deps: rach2/sys/fs/ext2_check.c rach2/sys/fs/ext2_dir.c
 * fuzz-deps: rach2/sys/fs/ext2_file.c rach2/sys/fs/ext2_acl.c
 * fuzz-deps: rach2/sys/fs/ext2_fresh.c
 * fuzz-deps: rach2/sys/fs/ext2_seek.c
 * fuzz-deps: rach2/sys/fs/ext2_admit.c rach2/sys/fs/ext2_inode.c
 * fuzz-deps: rach2/sys/fs/ext2_map.c rach2/sys/fs/ext2_meta.c
 * fuzz-deps: rach2/sys/fs/ext2_names.c rach2/sys/fs/ext2_order.c
 * fuzz-deps: rach2/sys/fs/ext2_path.c rach2/sys/fs/ext2_super.c
 * fuzz-deps: rach2/sys/fs/ext2_journal.c rach2/sys/fs/ext2_tx.c
 * fuzz-deps: rach2/sys/fs/ext2_sync.c rach2/sys/fs/ext2_xattr_ops.c
 * fuzz-deps: rach2/sys/fs/ext2_orphan.c rach2/sys/fs/crc32c.c
 * fuzz-deps: rach2/sys/fs/ext2_refused.c
 * fuzz-deps: rach2/sys/fs/jbd2_recover.c rach2/sys/fs/jbd2_tx.c
 * fuzz-deps: rach2/sys/fs/jbd2_revoke.c rach2/sys/fs/jbd2_commit.c
 * fuzz-deps: rach2/sys/fs/jbd2_checkpoint.c
 * fuzz-deps: rach2/sys/fs/ext4_extents.c rach2/sys/fs/ext4_htree.c
 * fuzz-deps: rach2/sys/fs/ext4_hash.c rach2/sys/fs/ext4_csum.c
 * fuzz-deps: rach2/sys/fs/ext2.c rach2/sys/fs/bcache.c
 * fuzz-deps: rach2/sys/fs/fatcommon.c
 * fuzz-deps: rach2/sys/block/chain.c rach2/sys/fs/sleeplock.c
 * fuzz-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * fuzz-deps: tests/host/compat/disks_one.c tests/host/compat/work_one.c
 * fuzz-deps: tests/host/compat/ids_root.c tests/host/compat/walkseq_host.c
 * fuzz-deps: tests/host/compat/buffer_kernel.c
 * fuzz-deps: tests/host/compat/kheap_host.c
 * fuzz-deps: tests/host/compat/blockmax_host.c
 * fuzz-deps: tests/host/compat/pressure_host.c
 * fuzz-deps: tests/host/compat/atomic_host.c
 * fuzz-deps: tests/host/compat/frames_host.c tests/host/compat/mutex_none.c
 * fuzz-deps: tests/host/compat/kirq_on.c tests/host/compat/kirq_none.c
 * fuzz-deps: tests/host/compat/fsize_none.c tests/host/compat/spin_none.c
 * fuzz-deps: tests/host/compat/spinlock_host.c tests/host/compat/rcu_none.c
 * fuzz-deps: tests/host/compat/dcache_none.c tests/host/compat/psi_none.c
 * fuzz-deps: tests/host/compat/filemap_none.c
 * fuzz-deps: tests/host/compat/filecache_none.c
 * fuzz-deps: rach2/sys/mm/kmap.c tests/host/compat/kmap_host.c
 */
#include "../../rach2/sys/block/disk.h"
#include "../../rach2/sys/fs/ext2.h"
#include "../../rach2/sys/fs/ext2_internal.h"
#include "../../rach2/sys/fs/crc32c.h"
#include "ext2_common.h"
#include "fuzz.h"
#include "work_one.h"

extern int printf(const char *format, ...);
extern int fflush(void *f);
extern void abort(void);
extern int memcmp(const void *a, const void *b, unsigned long n);
extern void *memcpy(void *to, const void *from, unsigned long n);
extern void *memset(void *p, int c, unsigned long n);
extern void bcopy(const void *from, void *to, unsigned long n);

extern struct disk disks_one; /* compat/disks_one.c */

#define SIZE   1024u
#define BLOCKS 1200u
#define BYTES  (BLOCKS * SIZE)

/* The volume's blocks and inodes. */
#define SB          (1 * SIZE)
#define GROUP       (2 * SIZE)
#define INODES      64u
#define ROOT_INO    2u
#define JOURNAL_INO 8u
#define ORPHAN_INO  11u /* the orphan file */
#define FIRST_FILE  12u
#define FILES       4u
#define LOG_BLOCKS  1024u
#define LOG_COPIES  4u /* the blocks of the transaction in the log */

/* Offsets in the superblock, in an inode and in the journal's superblock. */
#define S_STATE       58
#define S_COMPAT      92
#define S_INCOMPAT    96
#define S_RO_COMPAT   100
#define S_UUID        104
#define S_JOURNAL     224
#define S_DESC_SIZE   254
#define S_SUMS        373
#define S_SEED        624
#define S_ORPHAN_FILE 640
#define S_SUM         1020
#define I_SIZE        4
#define I_LINKS       26
#define I_FLAGS       32
#define I_BLOCK       40
#define I_GENERATION  100
#define I_ATTRS       104
#define J_START       28

#define RO_SUMS     0x400u  /* metadata_csum */
#define SEED_WORD   0x2000u /* metadata_csum_seed */
#define HAS_EXTENTS 0x80000u

/* A volume as laid out, once, and where its parts are, by blocks: one with
 * ext3's features and one with ext4's. */
struct layout {
    uint32_t groups, per, inodes_per;            /* its groups, and the blocks and inodes of one */
    uint32_t desc;                               /* the bytes of a descriptor */
    uint32_t block_map, inode_map, table, first; /* the first of each, and of the data */
    uint32_t next;                               /* the next free one, 0 before it is laid out */
    uint32_t root, orphans, attrs;               /* the directory, the orphan file, attributes */
    uint32_t log_at, log_index[4];               /* the journal's first and those of its map */
    uint8_t bytes[BYTES];
};
static struct layout third = {1, SIZE * 8, INODES, 32, 3, 4, 5, 21},
                     fourth = {4, 304, 16, 64, 3, 7, 11, 27};
static struct layout *on; /* the one of the input */

/* The volume as the input has made it, and at the write the input names. */
static uint8_t given[BYTES], stopped[BYTES];

/* The input. */
static const uint8_t *in, *in_end;

/* The mount the input asks for, by the bits of its first byte. */
#define M_TYPE    0x03
#define M_RO      0x04
#define M_NOLOAD  0x08
#define M_DEVICE  0x10 /* the device takes no write */
#define M_LOG     0x20 /* the log has a transaction */
#define M_ORPHANS 0x40 /* there is an orphan file */
#define M_PLAIN   0x80 /* there is no journal */

static int harmed; /* a step changed the volume */
static uint32_t writes, fail_at,
    stop_at;       /* the writes of the mount, and two numbers of them or 0 */
static int failed; /* the one came */

/** Stop the fuzzer with the rule that was broken. */
static void broken(const char *rule)
{
    printf("ext2_mount-fuzz: mount fault: %s\n", rule);
    fflush(0);
    abort();
}

/** Copy a whole volume. The host's `bcopy` does it, since `memcpy` here is the
 * kernel's, a byte at a time under the sanitizers' eyes. */
static void image_copy(uint8_t *to, const uint8_t *from)
{
    bcopy(from, to, BYTES);
}

/** The next byte of the input, 0 past its end. */
static uint32_t take(void)
{
    return in < in_end ? *in++ : 0u;
}

/** The next number of the input: a byte below 0xF0 as it is, so that most name
 * something, and after another byte all four of a word. */
static uint32_t number(void)
{
    uint32_t v = take(), i;

    if (v >= 0xF0) {
        for (i = 0, v = 0; i < 4; i++) {
            v = v << 8 | take();
        }
    }
    return v;
}

/** The 32 bits at `p`. */
static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/** Store `v` in the 16 bits at `p`. */
static void wr16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

/** Store `v` in the 32 bits at `p`. */
static void wr32(uint8_t *p, uint32_t v)
{
    wr16(p, v);
    wr16(p + 2, v >> 16);
}

/** Store `v` in the 32 bits at `p` as the journal has its numbers, the highest
 * byte first. */
static void wr32be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/** The 16 bits at `p`. */
static uint32_t rd16(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

/** The slot of inode `ino`, inside the count, in the volume `v`. */
static uint8_t *slot_of(uint8_t *v, uint32_t ino)
{
    return v + on->table * SIZE + (ino - 1) * 256;
}

/* ---- the volume ---- */

/** Set bit `n` of the bitmaps of all groups from block `map` on, `per` bits for
 * each. */
static void bit_lay(uint32_t map, uint32_t per, uint32_t n)
{
    on->bytes[(map + n / per) * SIZE + n % per / 8] |= (uint8_t)(1u << (n % per % 8));
}

/** Take the next free block of the volume being laid out. */
static uint32_t block_take(void)
{
    bit_lay(on->block_map, on->per, on->next - 1);
    return on->next++;
}

/** Lay out inode `ino`, a live one, with `blocks` blocks counted. */
static uint8_t *inode_lay(uint32_t ino, uint32_t mode, uint32_t links, uint32_t size,
                          uint32_t blocks)
{
    uint8_t *slot = slot_of(on->bytes, ino);

    bit_lay(on->inode_map, on->inodes_per, ino - 1);
    wr16(slot, mode);
    wr32(slot + I_SIZE, size);
    wr16(slot + I_LINKS, links);
    wr32(slot + 28, blocks * 2);
    wr16(slot + 128, 32);
    return slot;
}

/** Put the name of `len` bytes for `ino` in the root's block at `at`, in a
 * record of `room` bytes. Where the next one goes. */
static uint32_t name_lay(uint32_t at, uint32_t ino, const char *name, uint32_t len, uint32_t room,
                         int kind)
{
    wr32(on->bytes + at, ino);
    wr16(on->bytes + at + 4, room);
    on->bytes[at + 6] = (uint8_t)len;
    on->bytes[at + 7] = (uint8_t)kind;
    memcpy(on->bytes + at + 8, name, len);
    return at + room;
}

/** Lay out the node of an extent tree at `node`, with room for `most` entries,
 * whose one entry maps `count` blocks from `phys` on, or with a `count` of 0
 * names the leaf `phys`. */
static void node_lay(uint8_t *node, uint32_t most, uint32_t phys, uint32_t count)
{
    wr16(node, 0xF30A);
    wr16(node + 2, 1);
    wr16(node + 4, most);
    wr16(node + 6, count == 0);
    if (count == 0) {
        wr32(node + 16, phys);
    } else {
        wr16(node + 16, count);
        wr32(node + 20, phys);
    }
}

/** Give the inode at `slot` the `count` blocks from `phys` on, at most 12. */
static void blocks_lay(uint8_t *slot, uint32_t phys, uint32_t count)
{
    uint32_t i;

    if (on == &fourth) {
        wr32(slot + I_FLAGS, HAS_EXTENTS);
        node_lay(slot + I_BLOCK, 4, phys, count);
        return;
    }
    for (i = 0; i < count; i++) {
        wr32(slot + I_BLOCK + 4 * i, phys + i);
    }
}

/** Map the journal, whose inode is at `slot` and whose blocks begin at
 * `on->log_at`, by pointers in the inode and in five blocks at the volume's
 * end. */
static void log_map_pointers(uint8_t *slot)
{
    uint32_t i, k;

    blocks_lay(slot, on->log_at, 12);
    for (k = 0; k < 4; k++) {
        on->log_index[k] = BLOCKS - (k ? 4 - k : 5);
    }
    wr32(slot + I_BLOCK + 48, on->log_index[0]);
    wr32(slot + I_BLOCK + 52, BLOCKS - 4);
    for (k = 0; k < 3; k++) {
        wr32(on->bytes + (BLOCKS - 4) * SIZE + 4 * k, on->log_index[k + 1]);
    }
    for (i = 12; i < LOG_BLOCKS; i++) {
        wr32(on->bytes + on->log_index[(i - 12) / 256] * SIZE + (i - 12) % 256 * 4, on->log_at + i);
    }
    for (i = BLOCKS - 5; i < BLOCKS; i++) {
        bit_lay(on->block_map, on->per, i - 1);
    }
}

/** Map it by four extents in a leaf of its own. */
static void log_map_extents(uint8_t *slot)
{
    uint32_t leaf = BLOCKS - 5, k;
    uint8_t *node = on->bytes + leaf * SIZE;

    wr32(slot + I_FLAGS, HAS_EXTENTS);
    node_lay(slot + I_BLOCK, 4, leaf, 0);
    node_lay(node, (SIZE - 16) / 12, on->log_at, LOG_BLOCKS / 4);
    wr16(node + 2, 4);
    for (k = 1; k < 4; k++) {
        wr32(node + 12 + 12 * k, k * LOG_BLOCKS / 4);
        wr16(node + 16 + 12 * k, LOG_BLOCKS / 4);
        wr32(node + 20 + 12 * k, on->log_at + k * LOG_BLOCKS / 4);
    }
    for (k = 0; k < 4; k++) {
        on->log_index[k] = leaf;
    }
    bit_lay(on->block_map, on->per, leaf - 1);
}

/** Lay out the journal, 1024 blocks in a row, whose log is empty. */
static void journal_lay(void)
{
    uint8_t *slot = inode_lay(JOURNAL_INO, 0100600, 1, LOG_BLOCKS * SIZE,
                              LOG_BLOCKS + (on == &fourth ? 1 : 5)),
            *j;
    uint32_t i;

    on->log_at = on->next;
    for (i = 0; i < LOG_BLOCKS; i++) {
        (void)block_take();
    }
    if (on == &fourth) {
        log_map_extents(slot);
    } else {
        log_map_pointers(slot);
    }
    j = on->bytes + on->log_at * SIZE;
    wr32be(j, 0xC03B3998u);
    wr32be(j + 4, 4);
    wr32be(j + 12, SIZE);
    wr32be(j + 16, LOG_BLOCKS);
    wr32be(j + 20, 1);
    wr32be(j + 24, 5);
    wr32be(j + 64, 1);
}

/** Lay out one block of attributes, `user.a`, that the files 2 and 3 share. */
static void attrs_lay(void)
{
    uint8_t *block, *slot;
    uint32_t i;

    on->attrs = block_take();
    block = on->bytes + on->attrs * SIZE;
    wr32(block, 0xEA020000u);
    wr32(block + 4, 2);
    wr32(block + 8, 1);
    block[32] = 1; /* the name's length and its index */
    block[33] = 1;
    wr16(block + 34, SIZE - 4);
    wr32(block + 40, 4);
    wr32(block + 44, 0x610000); /* the hash of the name and four zeros */
    block[48] = 'a';
    for (i = 2; i < FILES; i++) {
        slot = slot_of(on->bytes, FIRST_FILE + i);
        wr32(slot + I_ATTRS, on->attrs);
        wr32(slot + 28, 3 * 2);
    }
}

/** Fill the bitmaps behind what a group has, and count what is free in each
 * group and in all, for the descriptors and the superblock. */
static void groups_lay(void)
{
    uint32_t g, i, free_blocks = 0, free_inodes = 0;

    for (g = 0; g < on->groups; g++) {
        uint8_t *blocks = on->bytes + (on->block_map + g) * SIZE,
                *inodes = on->bytes + (on->inode_map + g) * SIZE,
                *desc = on->bytes + GROUP + g * on->desc;
        uint32_t has = BLOCKS - 1 - g * on->per, spare = 0, unused = 0;

        for (i = 0; i < SIZE * 8; i++) {
            if (i >= has || i >= on->per) {
                blocks[i / 8] |= (uint8_t)(1u << (i % 8));
            }
            if (i >= on->inodes_per) {
                inodes[i / 8] |= (uint8_t)(1u << (i % 8));
            }
            spare += !(blocks[i / 8] >> (i % 8) & 1);
            unused += !(inodes[i / 8] >> (i % 8) & 1);
        }
        wr32(desc, on->block_map + g);
        wr32(desc + 4, on->inode_map + g);
        wr32(desc + 8, on->table + g * on->inodes_per / 4);
        wr16(desc + 12, spare);
        wr16(desc + 14, unused);
        wr16(desc + 16, g == 0);
        free_blocks += spare;
        free_inodes += unused;
    }
    wr32(on->bytes + SB + 12, free_blocks);
    wr32(on->bytes + SB + 16, free_inodes);
}

/** Lay out the volume, whole and unmounted, with an orphan file that no feature
 * names yet. */
static void volume_lay(void)
{
    static const char *const names[FILES] = {"f0", "f1", "f2", "f3"};
    uint8_t *sb = on->bytes + SB, *slot;
    uint32_t i, at, tail = on == &fourth ? 12 : 0;

    for (on->next = 1; on->next < on->first;) {
        (void)block_take();
    }
    for (i = 1; i < ORPHAN_INO; i++) {
        bit_lay(on->inode_map, on->inodes_per, i - 1);
    }
    slot = inode_lay(ROOT_INO, 0040755, 2, SIZE, 1);
    blocks_lay(slot, on->root = block_take(), 1);
    at = name_lay(on->root * SIZE, ROOT_INO, ".", 1, 12, 2);
    at = name_lay(at, ROOT_INO, "..", 2, 12, 2);
    for (i = 0; i < FILES; i++) {
        at = name_lay(at, FIRST_FILE + i, names[i], 2, i + 1 < FILES ? 12 : SIZE - 60 - tail, 1);
        slot = inode_lay(FIRST_FILE + i, 0100644, 1, 2 * SIZE - 100 * i, 2);
        blocks_lay(slot, on->next, 2);
        memset(on->bytes + on->next * SIZE, 'a' + (int)i, 2 * SIZE);
        (void)block_take();
        (void)block_take();
    }
    if (tail) {
        (void)name_lay(at, 0, "", 0, tail, 0xDE); /* the checksum's place */
        attrs_lay();
    }
    slot = inode_lay(ORPHAN_INO, 0100600, 1, SIZE, 1);
    blocks_lay(slot, on->orphans = block_take(), 1);
    wr32(on->bytes + on->orphans * SIZE + SIZE - 8, 0x0b10ca04);
    journal_lay();
    groups_lay();
    wr32(sb, INODES);
    wr32(sb + 4, BLOCKS);
    wr32(sb + 20, 1); /* the first data block; the sizes' logarithms stay 0 */
    wr32(sb + 32, on->per);
    wr32(sb + 36, on->per);
    wr32(sb + 40, on->inodes_per);
    wr16(sb + 54, 0xFFFF);
    wr16(sb + 56, 0xEF53);
    wr16(sb + S_STATE, 1);
    wr16(sb + 60, 1);
    wr32(sb + 76, 1);
    wr32(sb + 84, ORPHAN_INO);
    wr16(sb + 88, 256);
    wr32(sb + S_COMPAT, 4);
    wr32(sb + S_INCOMPAT, 2);
    wr32(sb + S_RO_COMPAT, 1);
    memset(sb + S_UUID, 0x3C, 16);
    wr32(sb + S_JOURNAL, JOURNAL_INO);
    if (on == &fourth) {
        wr32(sb + S_COMPAT, 0x20C);   /* sparse_super2, with no copy, and ext_attr */
        wr32(sb + S_INCOMPAT, 0x2C2); /* extent, 64bit, flex_bg */
        wr32(sb + S_RO_COMPAT, 0x6A); /* huge_file, dir_nlink, extra_isize */
        wr16(sb + S_DESC_SIZE, on->desc);
        sb[372] = 2; /* the logarithm of a flexible group's groups */
        sb[S_SUMS] = 1;
        wr32(sb + S_SEED, 0x12345678);
    }
}

/** The block that the copy `i` in the log is of: the superblock, the
 * descriptors, the first group's block bitmap and the first block of inodes. */
static uint32_t copied(uint32_t i)
{
    return i == 3 ? on->table : i + 1;
}

/** Put a transaction in the log of `given`: a descriptor, copies of the first
 * blocks of metadata as they are, and a commit. */
static void log_lay(void)
{
    uint8_t *log = given + on->log_at * SIZE, *tag = log + SIZE + 12;
    uint32_t i;

    given[SB + S_INCOMPAT] |= 4; /* needs_recovery */
    wr32be(log + J_START, 1);
    wr32be(log + SIZE, 0xC03B3998u);
    wr32be(log + SIZE + 4, 1);
    wr32be(log + SIZE + 8, 5);
    for (i = 0; i < LOG_COPIES; i++) {
        wr32be(tag, copied(i));
        wr32be(tag + 4, (i ? 2u : 0u) | (i + 1 == LOG_COPIES ? 8u : 0u));
        tag += i ? 8 : 24; /* the first has the journal's UUID behind it */
        memcpy(log + (2 + i) * SIZE, given + copied(i) * SIZE, SIZE);
    }
    wr32be(log + (2 + LOG_COPIES) * SIZE, 0xC03B3998u);
    wr32be(log + (2 + LOG_COPIES) * SIZE + 4, 2);
    wr32be(log + (2 + LOG_COPIES) * SIZE + 8, 5);
}

/** Mark the groups of `given` behind the first as ones whose inodes nobody has
 * used, as mke2fs leaves them on a volume with checksums: their bitmaps of
 * inodes and their tables hold what the disk had before. */
static void inodes_unused(void)
{
    uint32_t g, blocks = on->inodes_per / 4;

    for (g = 1; g < on->groups; g++) {
        uint8_t *desc = given + GROUP + g * on->desc;

        wr16(desc + 18, 1); /* the bitmap of inodes is not made */
        wr16(desc + 28, on->inodes_per);
        memset(given + (on->inode_map + g) * SIZE, 0xA5, SIZE);
        memset(given + (on->table + g * blocks) * SIZE, 0xA5, blocks * SIZE);
    }
}

/* ---- its checksums ---- */

/** Block `b` of `given`, or with `copies` its copy in the log, or NULL when the
 * log has none. */
static uint8_t *sealed_at(uint32_t b, int copies)
{
    uint32_t i;

    for (i = 0; copies && i < LOG_COPIES; i++) {
        if (copied(i) == b) {
            return given + (on->log_at + 2 + i) * SIZE;
        }
    }
    return copies ? 0 : given + b * SIZE;
}

/** The checksum from `seed` over the numbers `a` and `b`, the first of which
 * names what is summed. */
static uint32_t seed_of(uint32_t seed, uint32_t a, uint32_t b)
{
    uint8_t le[8];

    wr32(le, a);
    wr32(le + 4, b);
    return crc32c(seed, le, sizeof(le));
}

/** Make the checksum of each inode of the first `count`, whose slots are at
 * `slots`, but of one that is all zeros. */
static void slots_seal(uint32_t seed, uint8_t *slots, uint32_t count)
{
    static const uint8_t none[256];
    uint32_t i, sum;

    for (i = 0; i < count; i++) {
        uint8_t *slot = slots + i * 256;
        int wide = rd16(slot + 128) >= 4;

        if (memcmp(slot, none, 256) == 0) {
            continue;
        }
        wr16(slot + 124, 0);
        if (wide) {
            wr16(slot + 130, 0);
        }
        sum = crc32c(seed_of(seed, i + 1, rd32(slot + I_GENERATION)), slot, 256);
        wr16(slot + 124, sum);
        if (wide) {
            wr16(slot + 130, sum >> 16);
        }
    }
}

/** Make the checksums of the blocks that one inode or none owns: the directory,
 * the leaf of the journal's tree, the orphan file and the attributes. */
static void blocks_seal(uint32_t seed)
{
    uint8_t *leaf = given + on->log_index[0] * SIZE, *dir = given + on->root * SIZE,
            *orphans = given + on->orphans * SIZE, *attrs = given + on->attrs * SIZE;
    uint32_t end = 12 + 12 * rd16(leaf + 4), sum;

    wr32(dir + SIZE - 4,
         crc32c(seed_of(seed, ROOT_INO, rd32(slot_of(given, ROOT_INO) + I_GENERATION)), dir,
                SIZE - 12));
    if (end <= SIZE - 4) {
        wr32(leaf + end,
             crc32c(seed_of(seed, JOURNAL_INO, rd32(slot_of(given, JOURNAL_INO) + I_GENERATION)),
                    leaf, end));
    }
    sum = seed_of(seed, ORPHAN_INO, rd32(slot_of(given, ORPHAN_INO) + I_GENERATION));
    wr32(orphans + SIZE - 4, crc32c(seed_of(sum, on->orphans, 0), orphans, SIZE - 8));
    wr32(attrs + 16, 0);
    wr32(attrs + 16, crc32c(seed_of(seed, on->attrs, 0), attrs, SIZE));
}

/** Make the checksums of the descriptors at `descs`, each with those of its
 * group's bitmaps, as they are after a replay with `copies`. */
static void descs_seal(uint32_t seed, uint8_t *descs, int copies)
{
    uint32_t g, k, sum;
    uint8_t le[4];

    for (g = 0; g < on->groups; g++) {
        uint8_t *desc = descs + g * on->desc;

        for (k = 0; k < 2; k++) {
            uint32_t map = (k ? on->inode_map : on->block_map) + g;
            const uint8_t *bits = sealed_at(map, copies);

            sum =
                crc32c(seed, bits ? bits : given + map * SIZE, (k ? on->inodes_per : on->per) / 8);
            wr16(desc + 24 + 2 * k, sum);
            if (on->desc > 32) {
                wr16(desc + 56 + 2 * k, sum >> 16);
            }
        }
        wr16(desc + 30, 0);
        wr32(le, g);
        wr16(desc + 30, crc32c(crc32c(seed, le, 4), desc, on->desc));
    }
}

/** Make right every checksum of `given`, or with `copies` of the blocks in its
 * log, when the superblock there says that there are any. */
static void seal(int copies)
{
    uint8_t *sb = copies ? sealed_at(SB / SIZE, 1) : given + SB;
    uint32_t seed;

    if (!(rd32(sb + S_RO_COMPAT) & RO_SUMS)) {
        return;
    }
    seed = rd32(sb + S_INCOMPAT) & SEED_WORD ? rd32(sb + S_SEED) : crc32c(~0u, sb + S_UUID, 16);
    slots_seal(seed, sealed_at(on->table, copies), copies ? 4 : INODES);
    if (!copies && on == &fourth) {
        blocks_seal(seed);
    }
    descs_seal(seed, sealed_at(GROUP / SIZE, copies), copies);
    wr32(sb + S_SUM, crc32c(~0u, sb, S_SUM));
}

/* ---- the input's steps ---- */

/* The words that steps change once the checksums are made. */
#define LATE 4
static uint32_t late[LATE][2], lates; /* the place, and the bits to turn */

/** Change a word of a block that ext4's features bring, or of a bitmap, or
 * with `op` 9 have one of the volume's first blocks changed later (`late`). */
static void step_fourth(uint32_t op)
{
    uint32_t blocks[6], at;

    if (op % 11 == 9) {
        if (lates < LATE) {
            late[lates][0] = (1 + number() % (on->first + 12)) * SIZE + take() * 4;
            late[lates++][1] = 1u << take() % 32;
        }
        return;
    }
    blocks[0] = on->block_map + op / 11 % 4;
    blocks[1] = on->inode_map + op / 11 % 4;
    blocks[2] = on->root;
    blocks[3] = on->attrs;
    blocks[4] = on->orphans;
    blocks[5] = on->log_index[0];
    at = blocks[take() % 6] * SIZE;
    at += take() * 4;
    wr32(given + at, number());
}

/** Make one change to the volume `given`, as the input says. */
static void step(void)
{
    /* What the mount goes by: the counts, the sizes, the state, the features,
     * the journal's inode, the orphans, and the options kept on the disk. */
    static const uint16_t fields[] = {0,  4,  20, 24, 28,  32,  36,  40,  56,  60,  76,
                                      84, 88, 92, 96, 100, 224, 228, 232, 256, 348, S_ORPHAN_FILE};
    uint32_t op = take(), at, log = on->log_at * SIZE;

    harmed = 1;
    if (on == &fourth) {
        if (op % 11 >= 9) {
            step_fourth(op);
            return;
        }
        op = op / 11 * 9 + op % 11; /* the steps below, as evenly */
    }
    switch (op % 9) {
    case 0:
        at = SB + fields[take() % (sizeof(fields) / sizeof(fields[0]))];
        wr32(given + at, number());
        break;
    case 1: /* one bit of a field, as a feature is */
        at = SB + fields[take() % (sizeof(fields) / sizeof(fields[0]))];
        op = take();
        given[at + op / 8 % 4] ^= (uint8_t)(1u << (op % 8));
        break;
    case 2: /* half a word of the superblock */
        at = SB + take() * 2 + op / 9 % 2 * 512;
        wr16(given + at, number());
        break;
    case 3:
        at = GROUP + take() % (on->groups * on->desc / 2) * 2;
        wr16(given + at, number());
        break;
    case 4: /* any word of an inode, the journal's half of the time */
        at = op / 9 % 2 ? JOURNAL_INO : take() % INODES + 1;
        at = on->table * SIZE + (at - 1) * 256 + take() % 64 * 4;
        wr32(given + at, number());
        break;
    case 5: /* one of the journal's pointers */
        at = on->log_index[op / 9 % 4] * SIZE + take() * 4;
        wr32(given + at, number());
        break;
    case 6: /* the journal's superblock */
        at = log + take() % 64 * 4;
        wr32be(given + at, number());
        break;
    case 7: /* its descriptor or its commit */
        at = log + (op / 9 % 2 ? 1 : 2 + LOG_COPIES) * SIZE + take() % 64 * 4;
        wr32be(given + at, number());
        break;
    default: /* what the replay puts in place: the fields above in the copy of the
              * superblock, or a word of another copy */
        at = op / 9 % LOG_COPIES;
        at = log + (2 + at) * SIZE +
             (at ? take() * 4u : fields[take() % (sizeof(fields) / sizeof(fields[0]))]);
        wr32(given + at, number());
        break;
    }
}

/* ---- the disk ---- */

/** A write of the device: the one the input names fails, and another is the
 * last before the power goes. */
static int disk_write(block_device_t *d, uint64_t lba, uint32_t count, const void *buf)
{
    int rc;

    writes++;
    if (writes == fail_at) {
        failed = 1;
        return -EIO;
    }
    rc = img_write(d, lba, count, buf);
    if (writes == stop_at) {
        image_copy(stopped, fs_image);
    }
    return rc;
}

/* ---- a mount and the work on it ---- */

static struct vfs_mount volume;
static const struct vfs_type *const types[] = {&vfs_ext3_type, &vfs_ext4_type, &vfs_ext2_type,
                                               &vfs_ext4_type};

/** Whether a call that answered `rc` may have: on a volume that no step
 * changed, and a disk that failed nothing, only 0 and more. */
static int went(int rc, const char *what)
{
    if (rc < 0 && !harmed && !failed) {
        broken(what);
    }
    return rc >= 0;
}

/** Mount the bytes `v` as `how` says; the mount's answer. */
static int volume_mount(const uint8_t *v, uint32_t how, const char *options)
{
    int rc;

    if (v != fs_image) {
        image_copy(fs_image, v);
    }
    fs_image_bytes = BYTES;
    fs_dev.sector_size = 512;
    fs_dev.sector_count = BYTES / 512;
    fs_dev.write = disk_write;
    fs_dev.flags = BLOCK_FAULT_SAFE | (how & M_DEVICE ? BLOCK_READ_ONLY : 0);
    disks_one.removable = 1; /* no superblock stops the kernel */
    writes = 0;
    failed = 0;
    memset(&volume, 0, sizeof(volume));
    volume.type = types[how & M_TYPE];
    volume.dev = &fs_dev;
    volume.source = "fuzz";
    volume.ns.holder = -1;
    volume.flags = how & M_RO ? VFS_MS_RDONLY : 0;
    rc = volume.type->mount(&volume, &fs_dev, volume.flags, options);
    if (rc != 0) {
        (void)bcache_drop(&fs_dev);
        if (work_one_waits()) {
            broken("a work left by a mount that was refused");
        }
    }
    return rc;
}

/** Unmount as the VFS does. The first error it met. */
static int volume_unmount(void)
{
    const struct vfs_ops *ops = volume.type->ops;
    int rc = ops->sync(&volume), prepared = 0, flushed;

    work_one_run();
    rc = rc == 0 && (fs_dev.flags & BLOCK_WRITE_FAILED) ? -EIO : rc;
    if (rc == 0) {
        rc = ops->prepare_unmount(&volume);
        prepared = rc == 0;
    }
    rc = rc == 0 ? bcache_sync(&fs_dev) : rc;
    flushed = bcache_flush(&fs_dev);
    rc = rc == 0 ? flushed : rc;
    if (rc != 0 && prepared) {
        ops->abort_unmount(&volume);
    }
    (void)bcache_drop(&fs_dev);
    ops->put(&volume, volume.root);
    ops->unmount(&volume);
    if (work_one_waits() || bcache_invalidate(&fs_dev) != 0) {
        broken("a work or a buffer left by an unmount");
    }
    return rc;
}

/** Write, read or cut a file of the root, or take its name away, as `op`
 * says. */
static void file_work(uint32_t op)
{
    static uint8_t buf[6000];
    const struct vfs_ops *ops = volume.type->ops;
    char name[3] = {'f', 0, 0};
    void *node, *open;
    int writes_too = !(volume.flags & VFS_MS_RDONLY);

    name[1] = (char)('0' + op % 6);
    memset(buf, (int)op, sizeof(buf));
    if (ops->lookup(&volume, volume.root, name, &node) != 0) {
        if (writes_too) {
            ops->lock_node(&volume, volume.root);
            if (went(ops->create(&volume, volume.root, name, 0600, &node), "a create fails")) {
                ops->put(&volume, node);
            }
            ops->unlock_node(&volume, volume.root);
        }
        return;
    }
    if (op / 6 % 4 == 3 && writes_too) {
        ops->lock_node(&volume, volume.root);
        ops->lock_node(&volume, node);
        (void)went(ops->unlink(&volume, volume.root, name), "an unlink fails");
        ops->unlock_node(&volume, node);
        ops->unlock_node(&volume, volume.root);
    }
    if (ops->open(&volume, node, 0, &open) == 0) {
        ops->lock_node(&volume, node);
        if (op / 6 % 4 == 0 && writes_too) {
            (void)went(ops->write(&volume, open, buf, sizeof(buf), op * 64), "a write fails");
        }
        ops->unlock_node(&volume, node);
        (void)went(ops->read(&volume, open, buf, sizeof(buf), 0), "a read fails");
        if (op / 6 % 4 == 1) {
            (void)went(ops->fsync(&volume, open), "an fsync fails");
        }
        ops->release(&volume, open);
    }
    ops->put(&volume, node);
}

/** Work on the mounted volume, by eight bytes of the input, and remount it. */
static void volume_work(void)
{
    const struct vfs_ops *ops = volume.type->ops;
    uint32_t i, op, flags;
    int rc;

    for (i = 0; i < 8 && in < in_end; i++) {
        op = take();
        if (op < 0xE0) {
            file_work(op);
            continue;
        }
        if (op < 0xE8) {
            (void)went(ops->sync(&volume), "a sync fails");
            work_one_run();
            continue;
        }
        flags = op % 2 ? VFS_MS_RDONLY : 0;
        if (!flags && ((fs_dev.flags & BLOCK_READ_ONLY) || volume.write_error)) {
            continue; /* the VFS refuses it */
        }
        rc = ops->remount(&volume, flags, "");
        if (rc == 0) {
            volume.flags = (volume.flags & ~VFS_MS_RDONLY) | flags;
        }
    }
}

/** Judge the volume after an unmount that succeeded, of a mount by `how` that
 * may write. One that was mounted to read alone is mounted so again, since more
 * is asked of a volume to be written: the orphan file, for one. */
static void judge(uint32_t how)
{
    const uint8_t *log = fs_image + on->log_at * SIZE;

    if (rd32(fs_image + SB + S_INCOMPAT) & 4) {
        broken("needs_recovery is set after an unmount");
    }
    if (!harmed && (rd16(fs_image + SB + S_STATE) & 2)) {
        broken("a volume that no step changed is marked as having errors");
    }
    if (!harmed && !(how & M_PLAIN) && rd32(log + J_START) != 0) {
        broken("the log is not empty after an unmount");
    }
    fail_at = stop_at = 0;
    how &= volume.flags & VFS_MS_RDONLY ? M_TYPE | M_RO : M_TYPE;
    if (volume_mount(fs_image, how, "") != 0) {
        broken("a volume does not mount after its unmount");
    }
    (void)went(volume_unmount(), "the second unmount fails");
}

/** Make the volume `given` of the input's first bytes, `how` it is mounted, and
 * of its `steps` steps. `kind` 0 is one with ext3's features, and of ext4's 1
 * has no checksums and 2 and 3 have them, from the UUID and from a word of the
 * superblock. */
static void volume_make(uint32_t how, uint32_t steps, uint32_t kind)
{
    uint32_t i;

    on = kind ? &fourth : &third;
    if (on->next == 0) {
        volume_lay();
        bcache_set_limit(4096); /* room for a journal */
    }
    image_copy(given, on->bytes);
    if (kind >= 2) {
        wr32(given + SB + S_RO_COMPAT, rd32(given + SB + S_RO_COMPAT) | RO_SUMS);
        inodes_unused();
    }
    if (kind == 3) {
        wr32(given + SB + S_INCOMPAT, rd32(given + SB + S_INCOMPAT) | SEED_WORD);
    }
    if (how & M_ORPHANS) {
        wr32(given + SB + S_COMPAT, rd32(given + SB + S_COMPAT) | 0x1000);
        wr32(given + SB + S_ORPHAN_FILE, ORPHAN_INO);
    }
    if (how & M_PLAIN) {
        wr32(given + SB + S_COMPAT, rd32(given + SB + S_COMPAT) & ~4u);
    } else if (how & M_LOG) {
        log_lay();
    }
    for (lates = 0; steps > 0 && in < in_end; steps--) {
        step();
    }
    seal(0);
    if (!(how & M_PLAIN) && (how & M_LOG)) {
        seal(1);
    }
    for (i = 0; i < lates; i++) {
        wr32(given + late[i][0], rd32(given + late[i][0]) ^ late[i][1]);
    }
    image_copy(stopped, given);
}

/** Whether Linux mounts a volume that no step changed as `how` says: ext4 alone
 * knows its features, ext3 has a journal, ext2 replays none, `noload` leaves
 * none to replay behind a mount that writes, and a device that takes no write
 * replays none. */
static int mounts(uint32_t how)
{
    const struct vfs_type *type = types[how & M_TYPE];

    if (on == &fourth && type != &vfs_ext4_type) {
        return 0;
    }
    if (how & M_PLAIN) {
        return type != &vfs_ext3_type;
    }
    if (!(how & M_LOG)) {
        return 1;
    }
    if (type == &vfs_ext2_type) {
        return 0;
    }
    return how & M_NOLOAD ? (how & (M_RO | M_DEVICE)) != 0 : !(how & M_DEVICE);
}

/** Whether a mount as `how` says may write nothing, the replay included: on a
 * device that takes no write, of a volume with a journal that the type or
 * `noload` passes by, and of one with ext4's features and no journal. */
static int writes_nothing(uint32_t how)
{
    int logged = (rd32(given + SB + S_COMPAT) & 4) != 0;

    return (how & M_DEVICE) != 0 ||
           (logged && ((how & M_NOLOAD) || types[how & M_TYPE] == &vfs_ext2_type)) ||
           (on == &fourth && (how & M_PLAIN) && !harmed);
}

/** Work on the volume that `how` has mounted, unmount it and judge it; `silent`
 * when the mount may write nothing. */
static void mounted_work(uint32_t how, int silent)
{
    int rc, writable = !silent && !(how & M_RO);

    if (!harmed && !failed && writable != !(volume.flags & VFS_MS_RDONLY)) {
        broken(writable ? "a mount that may write only reads" : "a mount to read may write");
    }
    volume_work();
    rc = volume_unmount();
    (void)went(rc, "the unmount fails");
    if (silent && writes != 0) {
        broken("a mount wrote that may not");
    }
    if (rc == 0 && !failed && !silent) {
        judge(how);
    }
}

/** Make the volume the input describes and mount it, work on it and unmount it;
 * then mount what a loss of power would have left. */
int LLVMFuzzerTestOneInput(const unsigned char *data, unsigned long size)
{
    static const char *const options[] = {"", "errors=continue", "errors=remount-ro",
                                          "data=ordered"};
    static const char *const noload[] = {"noload", "noload,errors=continue",
                                         "norecovery,errors=remount-ro", "data=ordered,noload"};
    uint32_t how, more;
    int rc, silent, sound;

    in = data;
    in_end = data + size;
    harmed = 0;
    how = take();
    more = take();
    fail_at = take();
    stop_at = take();
    volume_make(how, more >> 2 & 15, more >> 6);
    silent = writes_nothing(how);
    sound = mounts(how);
    rc = volume_mount(given, how, how & M_NOLOAD ? noload[more & 3] : options[more & 3]);
    if (!harmed && !failed && sound != (rc == 0)) {
        broken(rc ? "a sound volume is refused" : "a volume mounts that is to be refused");
    }
    if (rc == 0) {
        mounted_work(how, silent);
    } else if (silent && writes != 0) {
        broken("a refused mount wrote that may not");
    }
    fail_at = stop_at = 0;
    if (sound && volume_mount(stopped, how & M_PLAIN ? 1 : how & M_TYPE, "") == 0) {
        (void)volume_unmount();
    } else if (sound && !harmed && !silent) {
        broken("a volume does not mount after a loss of power");
    }
    return 0;
}
