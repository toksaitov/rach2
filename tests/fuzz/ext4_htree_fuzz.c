/**
 * Fuzz harness for the indexed directories of rach2/sys/fs/ext4_htree.c and
 * ext2_dir.c under the ext2 driver. The input is a program over a volume of 256
 * blocks of 1 KiB that the harness lays out: a directory with an index of two
 * levels, one with an index of one, one of a single block and one of three
 * blocks without an index. Its steps change words of the index, records of
 * names, whole blocks, sizes and flags. The checksums are then made right,
 * unless the input says otherwise, or the numbers behind them would never be
 * read.
 *
 * A second reader, with the same rules in other words, says of each directory
 * whether it is whole. In a whole one every name must be found and no other,
 * and a listing must give each once. Names are then put in and taken out, each
 * in a handle, and a directory that was whole must be so again, with the names
 * it should have. In a damaged one a name that is found must be there, every
 * walk and every listing must end, and no change may damage a whole one.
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
 * fuzz-deps: rach2/sys/fs/ext2_journal.c rach2/sys/fs/jbd2_recover.c
 * fuzz-deps: tests/host/compat/disks_one.c tests/host/compat/work_none.c
 * fuzz-deps: rach2/sys/fs/ext2_sync.c rach2/sys/fs/ext2_xattr_ops.c
 * fuzz-deps: rach2/sys/fs/ext2_orphan.c rach2/sys/fs/crc32c.c
 * fuzz-deps: rach2/sys/fs/ext2_refused.c
 * fuzz-deps: rach2/sys/fs/ext4_extents.c rach2/sys/fs/ext4_htree.c
 * fuzz-deps: rach2/sys/fs/ext4_hash.c rach2/sys/fs/ext4_csum.c
 * fuzz-deps: rach2/sys/fs/ext2.c rach2/sys/fs/bcache.c
 * fuzz-deps: rach2/sys/fs/fatcommon.c
 * fuzz-deps: rach2/sys/block/chain.c rach2/sys/fs/sleeplock.c
 * fuzz-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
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
 * fuzz-deps: tests/host/compat/jbd2_abort_host.c
 * fuzz-deps: tests/host/compat/filecache_none.c
 * fuzz-deps: rach2/sys/mm/kmap.c tests/host/compat/kmap_host.c
 */
#include "../../rach2/sys/fs/ext2_internal.h"
#include "../../rach2/sys/fs/crc32c.h"
#include "../../rach2/sys/fs/jbd2.h"
#include "ext2_common.h"
#include "fuzz.h"

extern int printf(const char *format, ...);
extern int snprintf(char *s, unsigned long n, const char *format, ...);
extern int fflush(void *f);
extern void abort(void);
extern unsigned long strlen(const char *s);
extern int strcmp(const char *a, const char *b);
extern int memcmp(const void *a, const void *b, unsigned long n);
extern void *memcpy(void *to, const void *from, unsigned long n);
extern void *memset(void *p, int c, unsigned long n);

#define SIZE   1024u
#define BLOCKS 256u
#define BYTES  (BLOCKS * SIZE)

/* The volume's blocks and inodes. */
#define SB         (1 * SIZE)
#define GROUP      (2 * SIZE)
#define BLOCK_MAP  (3 * SIZE)
#define INODE_MAP  (4 * SIZE)
#define TABLE      (5 * SIZE)
#define FIRST_DATA 13u
#define INODES     64u
#define ROOT_INO   2u
#define FILE_INO   12u /* the file that every name names */
#define FIRST_DIR  13u
#define DIRS       4u

/* Offsets in the superblock and in an inode, from their starts. */
#define S_UUID       104
#define I_FLAGS      32
#define I_BLOCK      40
#define I_GENERATION 100

#define TAIL    12u
#define INDEXED 0x1000u
#define NAMES   256u /* the names there are, 64 of them for each directory */
#define EACH    (NAMES / DIRS)
#define MOST    40u   /* the blocks a directory may grow to */
#define ENTRIES 4200u /* more than the records that 48 blocks can have */

/* The volume as laid out, once without checksums and once with them, and as
 * the input has made it. */
static uint8_t laid[2][BYTES] __attribute__((aligned(8))), given[BYTES] __attribute__((aligned(8)));
static uint32_t next_block;
static uint32_t sums; /* the volume has checksums */

static struct ext4_hash_seed seed = {{0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476}, 1, 1};

/* The input. */
static const uint8_t *in, *in_end;

/** Stop the fuzzer with the rule that was broken. */
static void broken(const char *rule)
{
    printf("ext4_htree-fuzz: directory fault: %s\n", rule);
    fflush(0);
    abort();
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

/** The 16 bits at `p`. */
static uint32_t rd16(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

/** The 32 bits at `p`. */
static uint32_t rd32(const uint8_t *p)
{
    return rd16(p) | rd16(p + 2) << 16;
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

/** The slot of inode `ino`, inside the count, in the volume `v`. */
static uint8_t *slot_of(uint8_t *v, uint32_t ino)
{
    return v + TABLE + (ino - 1) * 128;
}

/** Block `i` of directory `f` in the volume `v`, or NULL without one for data.
 */
static uint8_t *block_of(uint8_t *v, uint32_t f, uint32_t i)
{
    const uint8_t *map = slot_of(v, FIRST_DIR + f) + I_BLOCK;
    uint32_t b;

    if (i >= 12) {
        b = rd32(map + 48);
        if (b < FIRST_DATA || b >= BLOCKS || i >= 12 + SIZE / 4) {
            return 0;
        }
        map = v + b * SIZE - 48;
    }
    b = rd32(map + i * 4);
    return b < FIRST_DATA || b >= BLOCKS ? 0 : v + b * SIZE;
}

/** The blocks that the size of directory `f` says, MOST + 1 at most. */
static uint32_t blocks_of(uint8_t *v, uint32_t f)
{
    uint32_t n = rd32(slot_of(v, FIRST_DIR + f) + 4) / SIZE;

    return n > MOST ? MOST + 1 : n;
}

/** Name `i`: its number and as many letters as make a block of names full with
 * some seven of them. */
static const char *name_of(uint32_t i)
{
    static char names[NAMES][EXT2_NAME_MAX + 1];
    uint32_t n, k;

    if (!names[i][0]) {
        n = (uint32_t)snprintf(names[i], 16, "%u-", i);
        for (k = i * 97 % 243; k > 0; k--) {
            names[i][n++] = (char)('a' + (i + k) % 26);
        }
    }
    return names[i];
}

/** The hash of name `i` by `version`. */
static struct ext4_name_hash hash_of(uint32_t i, uint32_t version)
{
    struct ext4_name_hash hash = {0, 0};

    (void)ext4_name_hash(&seed, version, name_of(i), (uint32_t)strlen(name_of(i)), &hash);
    return hash;
}

/* ---- the volume ---- */

/** Take the next free block of the volume `v` being laid out. */
static uint32_t block_take(uint8_t *v)
{
    uint32_t bit = next_block - 1;

    v[BLOCK_MAP + bit / 8] |= (uint8_t)(1u << (bit % 8));
    return next_block++;
}

/** Lay out inode `ino`, a live one. */
static uint8_t *inode_lay(uint8_t *v, uint32_t ino, uint32_t mode)
{
    uint8_t *slot = slot_of(v, ino);

    v[INODE_MAP + (ino - 1) / 8] |= (uint8_t)(1u << ((ino - 1) % 8));
    wr16(slot, mode);
    wr16(slot + 26, 2);
    wr32(slot + I_GENERATION, ino * 7);
    return slot;
}

/** Put a record at `p`: `rec_len` bytes for the `len` bytes of `name`. */
static void record_lay(uint8_t *p, uint32_t ino, uint32_t rec_len, const char *name, uint32_t len,
                       uint32_t type)
{
    wr32(p, ino);
    wr16(p + 4, rec_len);
    p[6] = (uint8_t)len;
    p[7] = (uint8_t)type;
    memcpy(p + 8, name, len);
}

/** Begin the next block of directory `f`, with its tail. */
static uint8_t *dir_block(uint8_t *v, uint32_t f)
{
    uint8_t *slot = slot_of(v, FIRST_DIR + f), *p;
    uint32_t i = rd32(slot + 4) / SIZE, b;

    if (i == 12) {
        wr32(slot + I_BLOCK + 48, block_take(v));
        wr32(slot + 28, rd32(slot + 28) + 2);
    }
    b = block_take(v);
    wr32(i < 12 ? slot + I_BLOCK + i * 4 : v + rd32(slot + I_BLOCK + 48) * SIZE + (i - 12) * 4, b);
    wr32(slot + 4, (i + 1) * SIZE);
    wr32(slot + 28, rd32(slot + 28) + 2);
    p = v + b * SIZE;
    wr16(p + 4, SIZE - sums * TAIL);
    if (sums) {
        record_lay(p + SIZE - TAIL, 0, TAIL, "", 0, 0xDE);
    }
    return p;
}

/** Lay out the index block at `p`, with its entries from byte `first` on. */
static void index_lay(uint8_t *p, uint32_t first)
{
    wr16(p + first, (SIZE - first) / 8 - sums);
    wr16(p + first + 2, 0);
}

/** Add to the index block at `p` an entry for block `below`. */
static void entry_lay(uint8_t *p, uint32_t first, uint32_t hash, uint32_t below)
{
    uint32_t count = rd16(p + first + 2);

    if (count > 0) {
        wr32(p + first + count * 8, hash);
    }
    wr32(p + first + count * 8 + 4, below);
    wr16(p + first + 2, count + 1);
}

/** Lay out directory `f` with the first `names` of its own: with `depth` levels
 * of an index by `version`, or none, its blocks of names some two thirds full.
 */
static void dir_lay(uint8_t *v, uint32_t f, uint32_t names, uint32_t depth, uint32_t version)
{
    uint8_t *slot = inode_lay(v, FIRST_DIR + f, 0040755), *root, *node = 0, *leaf = 0;
    uint32_t order[EACH], i, k, at = 0, last = 0, leaves = 0;

    for (i = 0; i < names; i++) {
        uint32_t held = f * EACH + i;

        for (k = i;
             k > 0 && depth && hash_of(order[k - 1], version).major > hash_of(held, version).major;
             k--) {
            order[k] = order[k - 1];
        }
        order[k] = held;
    }
    root = dir_block(v, f);
    record_lay(root, FIRST_DIR + f, 12, ".", 1, 2);
    record_lay(root + 12, ROOT_INO, SIZE - 12 - (depth ? 0 : sums * TAIL), "..", 2, 2);
    if (depth) {
        wr32(slot + I_FLAGS, INDEXED);
        memset(root + 24, 0, SIZE - 24);
        root[28] = (uint8_t)version;
        root[29] = 8;
        root[30] = (uint8_t)(depth - 1);
        index_lay(root, 32);
    } else {
        leaf = root;
        at = 24;
        last = 12;
    }
    for (i = 0; i < names; i++) {
        const char *name = name_of(order[i]);
        uint32_t len = (uint32_t)strlen(name), need = (8 + len + 3) & ~3u;
        uint32_t hash = hash_of(order[i], version).major;

        if (!leaf || at + need > (depth ? 700 : SIZE - TAIL)) {
            if (leaf) {
                wr16(leaf + last + 4, SIZE - sums * TAIL - last);
            }
            if (depth == 2 && leaves % 5 == 0) {
                node = dir_block(v, f);
                memset(node, 0, SIZE);
                wr16(node + 4, SIZE);
                index_lay(node, 8);
                entry_lay(root, 32, hash, rd32(slot + 4) / SIZE - 1);
            }
            leaf = dir_block(v, f);
            if (depth) {
                entry_lay(depth == 2 ? node : root, depth == 2 ? 8 : 32, hash,
                          rd32(slot + 4) / SIZE - 1);
            }
            leaves++;
            at = 0;
        } else {
            wr16(leaf + last + 4, at - last);
        }
        record_lay(leaf + at, FILE_INO, 0, name, len, 1);
        last = at;
        at += need;
    }
    wr16(leaf + last + 4, SIZE - sums * TAIL - last);
}

/** Lay out the volume `v`, whole and unmounted. */
static void volume_lay(uint8_t *v)
{
    uint8_t *sb = v + SB, *slot;
    uint32_t i, blk;

    next_block = 1;
    while (next_block < FIRST_DATA) {
        (void)block_take(v);
    }
    for (i = 1; i < FILE_INO; i++) {
        v[INODE_MAP + (i - 1) / 8] |= (uint8_t)(1u << ((i - 1) % 8));
    }
    slot = inode_lay(v, ROOT_INO, 0040755);
    blk = block_take(v);
    wr32(slot + 4, SIZE);
    wr32(slot + I_BLOCK, blk);
    record_lay(v + blk * SIZE, ROOT_INO, 12, ".", 1, 2);
    record_lay(v + blk * SIZE + 12, ROOT_INO, SIZE - 12, "..", 2, 2);
    (void)inode_lay(v, FILE_INO, 0100644);
    dir_lay(v, 0, 56, 2, 1);
    dir_lay(v, 1, 30, 1, 2);
    dir_lay(v, 2, 5, 0, 1);
    dir_lay(v, 3, 20, 0, 1);
    if (next_block > BLOCKS / 2) {
        broken("the volume has no room for its directories");
    }
    for (i = BLOCKS - 1; i < SIZE * 8; i++) { /* the maps' bits past the end */
        v[BLOCK_MAP + i / 8] |= (uint8_t)(1u << (i % 8));
    }
    for (i = INODES; i < SIZE * 8; i++) {
        v[INODE_MAP + i / 8] |= (uint8_t)(1u << (i % 8));
    }
    wr32(sb, INODES);
    wr32(sb + 4, BLOCKS);
    wr32(sb + 12, BLOCKS - next_block);
    wr32(sb + 16, INODES - FILE_INO - DIRS);
    wr32(sb + 20, 1); /* the first data block; the sizes' logarithms stay 0 */
    wr32(sb + 32, SIZE * 8);
    wr32(sb + 36, SIZE * 8);
    wr32(sb + 40, INODES);
    wr16(sb + 54, 0xFFFF);
    wr16(sb + 56, 0xEF53);
    wr16(sb + 58, 1);
    wr16(sb + 60, 1);
    wr32(sb + 76, 1);
    wr32(sb + 84, 11);
    wr16(sb + 88, 128);
    wr32(sb + 96, 2); /* the mount is told of the journal once it stands */
    wr32(sb + 100, 1);
    memset(sb + S_UUID, 0x3C, 16);
    for (i = 0; i < 4; i++) {
        wr32(sb + 236 + i * 4, seed.word[i]);
    }
    sb[252] = 1;
    wr32(sb + 352, 2);
    wr32(v + GROUP, 3);
    wr32(v + GROUP + 4, 4);
    wr32(v + GROUP + 8, 5);
    wr16(v + GROUP + 12, BLOCKS - next_block);
    wr16(v + GROUP + 14, INODES - FILE_INO - DIRS);
    wr16(v + GROUP + 16, DIRS + 1);
}

/* ---- the input's steps ---- */

/** Make one change to the volume `given`, as the input says. */
static void step(void)
{
    uint32_t op = take(), f = take() % DIRS, i = take(), k = take(), first, at;
    uint8_t *p = block_of(given, f, i % (blocks_of(given, f) + 1));
    const uint8_t *q;

    p = p ? p : block_of(given, f, 0);
    if (!p) {
        return;
    }
    first = rd16(p + 4) == SIZE ? 8 : 32;
    switch (op % 8) {
    case 0: /* a field of the root, or of a record in its place */
        p[24 + k % 8] = (uint8_t)take();
        break;
    case 1: /* the count of an index block, or its room */
        wr16(p + first + k % 2 * 2, number());
        break;
    case 2: /* the block of an entry */
        wr32(p + first + 4 + k % 12 * 8, number());
        break;
    case 3: /* the hash of an entry, or one as it is in another */
        at = first + 8 + k % 11 * 8;
        wr32(p + at, op & 0x80 ? rd32(p + first + 8 + take() % 11 * 8) + take() % 2 : number());
        break;
    case 4: /* a byte of a record's head */
        for (at = 0; k > 0 && rd16(p + at + 4) >= 8 && at + rd16(p + at + 4) < SIZE - 8; k--) {
            at += rd16(p + at + 4);
        }
        k = take();
        p[at + k % 8] = (uint8_t)take();
        break;
    case 5: /* one block over another, of the same directory or not */
        k = k % (blocks_of(given, i % DIRS) + 1);
        q = block_of(given, i % DIRS, k);
        p = block_of(given, f, take() % (blocks_of(given, f) + 1));
        if (p && q && p != q) {
            memcpy(p, q, SIZE);
        }
        break;
    case 6: /* the size of the directory */
        wr32(slot_of(given, FIRST_DIR + f) + 4, op & 0x80 ? number() : k % 48 * SIZE);
        break;
    default: /* whether it has an index */
        p = slot_of(given, FIRST_DIR + f) + I_FLAGS;
        wr32(p, rd32(p) ^ INDEXED);
        break;
    }
}

/** The byte of the directory's block `p` where its checksum is, or 0, and the
 * bytes that it covers from the start. */
static uint32_t sum_place(const uint8_t *p, uint32_t *covered)
{
    uint32_t first = rd16(p + 4) == SIZE ? 8 : 32;
    uint32_t end = first + rd16(p + first) * 8, used = first + rd16(p + first + 2) * 8;

    if (rd32(p + SIZE - TAIL) == 0 && rd32(p + SIZE - TAIL + 4) == 0xDE00000Cu) {
        *covered = SIZE - TAIL;
        return SIZE - 4;
    }
    *covered = used;
    return used <= end && end + 8 <= SIZE ? end + 4 : 0;
}

/** The checksum of the directory's block `p`, whose place is `at`. */
static uint32_t sum_of(uint8_t *v, uint32_t f, const uint8_t *p, uint32_t at, uint32_t covered)
{
    static const uint8_t zero[4];
    uint8_t le[8];
    uint32_t crc;

    wr32(le, FIRST_DIR + f);
    wr32(le + 4, rd32(slot_of(v, FIRST_DIR + f) + I_GENERATION));
    crc = crc32c(crc32c(crc32c(~0u, v + SB + S_UUID, 16), le, 8), p, covered);
    return at == SIZE - 4 && covered == SIZE - TAIL ? crc
                                                    : crc32c(crc32c(crc, p + at - 4, 4), zero, 4);
}

/** Make the checksums of all blocks of directories right where they have a
 * place. */
static void seal(void)
{
    uint32_t f, i, at, covered;

    for (f = 0; f < DIRS; f++) {
        for (i = 0; i < blocks_of(given, f); i++) {
            uint8_t *p = block_of(given, f, i);

            at = p ? sum_place(p, &covered) : 0;
            if (at != 0) {
                wr32(p + at, sum_of(given, f, p, at, covered));
            }
        }
    }
}

/* ---- the second reader ---- */

/* What it reads of a directory. */
static struct view {
    uint8_t *v;
    uint32_t f, blocks, version;
    uint8_t met[MOST + 1]; /* the blocks an index names */
    uint8_t has[NAMES];    /* the directory's names */
} view;

/** The number of the `len` bytes `name`, or NAMES for a name there is not. */
static uint32_t name_number(const uint8_t *name, uint32_t len)
{
    uint32_t i, k = 0;

    for (i = 0; i < len && i < 4 && name[i] >= '0' && name[i] <= '9'; i++) {
        k = k * 10 + (name[i] - '0');
    }
    return k < NAMES && strlen(name_of(k)) == len && memcmp(name_of(k), name, len) == 0 ? k : NAMES;
}

/** Whether block `i` of the view has a right checksum, if it needs one. */
static int sum_right(const struct view *w, uint32_t i)
{
    const uint8_t *p = block_of(w->v, w->f, i);
    uint32_t covered, at = sums ? sum_place(p, &covered) : 0;

    return !sums || (at != 0 && rd32(p + at) == sum_of(w->v, w->f, p, at, covered));
}

/** Whether block `i` from byte `at` on is one of names whose hashes are at
 * `low` or past it and not past `high`, none met before, and note them. */
static int leaf_whole(struct view *w, uint32_t i, uint32_t at, uint32_t low, uint32_t high)
{
    const uint8_t *p = block_of(w->v, w->f, i);
    uint32_t end = SIZE - sums * TAIL, len, k;

    if (!sum_right(w, i) || (sums && rd32(p + SIZE - TAIL + 4) != 0xDE00000Cu)) {
        return 0;
    }
    for (; at < end; at += len) {
        len = rd16(p + at + 4);
        if (len < 12 || len % 4 || len > end - at || p[at + 6] + 8u > len) {
            return 0;
        }
        if (rd32(p + at) == 0) {
            continue;
        }
        k = name_number(p + at + 8, p[at + 6]);
        if (rd32(p + at) != FILE_INO || k == NAMES || w->has[k]++ || p[at + 7] != 1 ||
            hash_of(k, w->version).major < low || hash_of(k, w->version).major > high) {
            return 0;
        }
    }
    return 1;
}

/** Whether index block `i` and all that is below it, `depth` levels, are sound
 * for hashes from `low` to `high`, both of which may be met. */
static int index_whole(struct view *w, uint32_t i, uint32_t first, uint32_t depth, uint32_t low,
                       uint32_t high)
{
    const uint8_t *p = block_of(w->v, w->f, i), *e = p + first;
    uint32_t count = rd16(e + 2), k, from, to, below;

    if (!sum_right(w, i) || rd16(e) != (SIZE - first) / 8 - sums || !count || count > rd16(e) ||
        (first == 8 && (rd32(p) != 0 || rd16(p + 4) != SIZE))) {
        return 0;
    }
    for (k = 0; k < count; k++) {
        below = rd32(e + k * 8 + 4);
        from = k ? rd32(e + k * 8) : low;
        to = k + 1 < count ? rd32(e + k * 8 + 8) : high;
        if (below == 0 || below >= w->blocks || w->met[below]++ || (from & ~1u) > (to & ~1u) ||
            from < low || to > high || to == 0) {
            return 0;
        }
        /* A hash is even, and at `to` only when that has its lowest bit set. */
        to -= k + 1 < count && !(to & 1u);
        if (depth > 1 ? !index_whole(w, below, 8, depth - 1, from & ~1u, to)
                      : !leaf_whole(w, below, 0, from & ~1u, to)) {
            return 0;
        }
    }
    return 1;
}

/** Whether directory `f` of the volume `v` is whole, with its names into
 * `view.has`: a block that its size leaves out is damage too. */
static int dir_whole(uint8_t *v, uint32_t f)
{
    struct view *w = &view;
    const uint8_t *slot = slot_of(v, FIRST_DIR + f), *p;
    uint32_t i;

    memset(w, 0, sizeof(*w));
    w->v = v;
    w->f = f;
    w->blocks = blocks_of(v, f);
    w->version = 1;
    if (w->blocks == 0 || w->blocks > MOST || rd32(slot + 4) % SIZE) {
        return 0;
    }
    for (i = 0; i <= MOST; i++) {
        if ((block_of(v, f, i) != 0) != (i < w->blocks)) {
            return 0;
        }
    }
    p = block_of(v, f, 0);
    if (rd32(p) != FIRST_DIR + f || rd32(p + 4) != 0x0201000Cu || p[8] != '.' ||
        rd32(p + 12) != ROOT_INO || rd16(p + 18) != 0x0202 || rd16(p + 20) != 0x2E2E) {
        return 0;
    }
    if (!(rd32(slot + I_FLAGS) & INDEXED)) {
        i = 12 + rd16(p + 16);
        if (i < 24 || i % 4 || i > SIZE - sums * TAIL || !leaf_whole(w, 0, i, 0, ~0u)) {
            return 0;
        }
        for (i = 1; i < w->blocks && leaf_whole(w, i, 0, 0, ~0u); i++) {
        }
        return i == w->blocks;
    }
    w->version = p[28];
    return rd16(p + 16) == SIZE - 12 && rd32(p + 24) == 0 && p[28] <= 2 && p[29] == 8 &&
           p[30] <= 1 && p[31] == 0 && index_whole(w, 0, 32, p[30] + 1u, 0, ~0u);
}

/* ---- the journal's model, in place of ext2_tx.c ---- */

static struct ext2_mount *em;
static struct jbd2 journal;
static struct {
    uint32_t depth, room, used;
    uint64_t blocks[BLOCKS];
} tx;

int ext2_tx_begin(struct ext2_mount *mount, struct ext2_tx *t, uint32_t blocks, uint32_t revokes)
{
    (void)revokes;
    t->em = 0;
    if (!mount->journal) {
        return 0;
    }
    if (tx.depth++ == 0) {
        tx.room = blocks;
        tx.used = 0;
    }
    t->em = mount;
    return 0;
}

/** A handle has the room it asks for. */
int ext2_tx_holds(struct ext2_mount *mount, uint32_t blocks, uint32_t revokes)
{
    (void)mount;
    (void)blocks;
    (void)revokes;
    return 1;
}

int ext2_tx_more(struct ext2_mount *mount, uint32_t blocks, uint32_t revokes)
{
    (void)mount;
    (void)revokes;
    tx.room += blocks;
    return 0;
}

int ext2_tx_room(struct ext2_mount *mount, uint32_t blocks, uint32_t revokes)
{
    (void)revokes;
    if (mount->journal && tx.room - tx.used < blocks) {
        broken("a release in the handle of a name");
    }
    return 0;
}

void ext2_tx_end(struct ext2_tx *t)
{
    if (t->em && --tx.depth == 0) {
        ext2_held_drop(t->em, 1);
    }
    t->em = 0;
}

/** The superblock alone may change in no handle, for a report of damage. */
int ext2_tx_access(struct ext2_mount *mount, struct bbuf *b, uint32_t at, uint32_t len, int fresh)
{
    uint64_t blk = ((uint64_t)b->blk * mount->cache_bytes + at) / SIZE;
    uint64_t last = ((uint64_t)b->blk * mount->cache_bytes + at + len - 1) / SIZE;
    uint32_t i;

    (void)fresh;
    if (!mount->journal || (tx.depth == 0 && last == SB / SIZE)) {
        return 0;
    }
    if (tx.depth == 0) {
        broken("a change in no handle");
    }
    for (; blk <= last; blk++) {
        for (i = 0; i < tx.used && tx.blocks[i] != blk; i++) {
        }
        if (i == tx.used) {
            if (tx.used == BLOCKS || tx.used == tx.room) {
                broken("a handle changes more blocks than it has room for");
            }
            tx.blocks[tx.used++] = blk;
        }
    }
    return 0;
}

int ext2_tx_dirty(struct ext2_mount *mount, struct bbuf *b, uint32_t at, uint32_t len)
{
    (void)at;
    (void)len;
    if (!mount->journal) {
        return 0;
    }
    bcache_dirty(b);
    return 1;
}

/** Each handle's changes are whole at its end, so all have one number. */
uint32_t ext2_tx_tid(const struct ext2_mount *mount)
{
    (void)mount;
    return 1;
}

int ext2_tx_forget(struct ext2_mount *mount, ext2_blk_t blk)
{
    (void)blk;
    if (mount->journal) {
        broken("a block forgotten");
    }
    return 0;
}

/** What the allocator gives back in the handle that took it needs nothing. */
int ext2_tx_untake(struct ext2_mount *mount, ext2_blk_t blk)
{
    (void)mount;
    (void)blk;
    return 0;
}

int ext2_tx_data(struct ext2_mount *mount, const struct ext2_node *n, uint64_t from, uint64_t len)
{
    (void)mount;
    (void)n;
    (void)from;
    (void)len;
    return 0;
}

/** Drop nothing: a removed file's data goes to the disk like any other. */
void ext2_tx_data_drop(struct ext2_mount *mount, const struct ext2_node *n)
{
    (void)mount;
    (void)n;
}

/** Nor the data of blocks that a file gives up. */
void ext2_tx_data_cut(struct ext2_mount *mount, const struct ext2_node *n, ext2_blk_t blk,
                      uint32_t count)
{
    (void)mount;
    (void)n;
    (void)blk;
    (void)count;
}

void ext2_tx_note(struct ext2_mount *mount, struct ext2_node *n, int data)
{
    (void)mount;
    (void)n;
    (void)data;
}

int ext2_tx_wait(struct ext2_mount *mount, uint32_t tid)
{
    (void)mount;
    (void)tid;
    return 0;
}

/* ---- the judge ---- */

static struct vfs_mount volume;
static struct ext2_node *target; /* the file that every name names */

/* Each directory as the driver has it: its node, whether it is whole, and then
 * the names it must have. */
static struct {
    struct ext2_node *n;
    int whole;
    uint8_t has[NAMES];
} dirs[DIRS];

/** Look for name `i` in directory `f`, and judge the answer. */
static void look(uint32_t f, uint32_t i)
{
    struct ext2_node *d = dirs[f].n;
    struct ext2_scan sc;
    uint32_t at = 0, prev = 0;
    int rc;

    ext2_node_lock_shared(d);
    rc = ext2_dir_find(em, d, name_of(i), &at, &prev, &sc);
    ext2_node_unlock_shared(d);
    if (rc != 0 && rc != 1 && rc != -EIO) {
        broken("a search fails, for no damage");
    }
    if (rc == 1 && (strcmp(sc.name, name_of(i)) != 0 || at >= d->size || prev > at ||
                    at - prev >= SIZE || sc.ino == 0)) {
        broken("a search finds what is not the name");
    }
    if (dirs[f].whole && rc != dirs[f].has[i]) {
        broken(rc < 0 ? "a sound directory is refused"
               : rc   ? "a name is found that is not there"
                      : "a name is not found");
    }
}

/* What a listing gave. */
static struct {
    uint32_t most, got, all, strange;
    uint8_t times[NAMES];
} ls;

/** Take an entry, when the call has room for it. */
static int ls_put(void *arg, const struct vfs_dirent *ent, uint32_t next)
{
    uint32_t i, len = (uint32_t)strlen(ent->name);

    (void)arg;
    (void)next;
    if (ls.got == ls.most) {
        return 1;
    }
    ls.got++;
    if (ls.all++ == ENTRIES) {
        broken("a listing does not end");
    }
    i = name_number((const uint8_t *)ent->name, len);
    if (i < NAMES) {
        ls.times[i] = (uint8_t)(ls.times[i] < 2 ? ls.times[i] + 1 : 2);
    } else {
        ls.strange++;
    }
    return 0;
}

/** List directory `f`, `most` names a call, and judge what comes. */
static void list(uint32_t f, uint32_t most)
{
    uint32_t cursor = 0, i;
    void *open;
    int rc;

    memset(&ls, 0, sizeof(ls));
    ls.most = most;
    if (ext2_open(&volume, dirs[f].n, 0, &open) != 0) {
        broken("a directory does not open");
    }
    do {
        ls.got = 0;
        rc = ext2_iterate(&volume, open, &cursor, ls_put, 0);
    } while (rc == 0 && ls.got > 0);
    ext2_release(&volume, open);
    if (rc != 0 && rc != -EIO) {
        broken("a listing fails, for no damage");
    }
    for (i = 0; dirs[f].whole && i < NAMES; i++) {
        if (rc != 0 || ls.times[i] != dirs[f].has[i] || ls.strange != 2) {
            broken(rc ? "a listing of a sound directory fails"
                      : "a listing leaves a name out, or gives one twice");
        }
    }
}

/** Put name `i` in directory `f`, or take it out when it is there. */
static void turn(uint32_t f, uint32_t i)
{
    struct ext2_node *d = dirs[f].n;
    struct ext2_room room;
    struct ext2_scan sc;
    struct ext2_tx t;
    uint32_t at, prev;
    int rc, there;

    ext2_node_lock(d);
    (void)ext2_tx_begin(em, &t, EXT2_DIR_ADD_ROOM + 1, 0);
    there = ext2_dir_find(em, d, name_of(i), &at, &prev, &sc);
    rc = there < 0 ? there : 0;
    if (there == 1) {
        rc = ext2_dir_remove_at(em, d, at, prev, &sc, 0);
    } else if (there == 0) {
        rc = ext2_dir_find_room(em, d, name_of(i), (uint32_t)strlen(name_of(i)), &room);
        rc = rc == 0 ? ext2_dir_add(em, d, name_of(i), target, DIR_BACK, &room) : rc;
    }
    ext2_tx_end(&t);
    ext2_node_unlock(d);
    if (!dirs[f].whole) {
        return;
    }
    if (rc != 0 && rc != -ENOSPC) {
        broken("a change of a sound directory fails");
    }
    dirs[f].has[i] = rc == 0 ? there == 0 : dirs[f].has[i];
}

/** Copy the volume `from` to `to`, by words, since the kernel's memcpy, which
 * stands for the library's here, takes most of an input's time by bytes. */
static void volume_copy(uint8_t *to, const uint8_t *from)
{
    uint32_t at;

    for (at = 0; at < BYTES; at += 8) {
        __builtin_memcpy(to + at, from + at, 8);
    }
}

/** Mount the volume `given` as one with a journal. */
static void volume_mount(void)
{
    uint32_t f;
    int rc;

    volume_copy(fs_image, given);
    fs_image_bytes = BYTES;
    fs_dev.sector_size = 512;
    fs_dev.sector_count = BYTES / 512;
    (void)bcache_invalidate(&fs_dev);
    memset(&volume, 0, sizeof(volume));
    volume.type = &vfs_ext2_type;
    volume.dev = &fs_dev;
    volume.ns.holder = -1;
    if (vfs_ext2_type.mount(&volume, &fs_dev, 0, "errors=continue") != 0) {
        broken("the volume does not mount");
    }
    em = volume.priv;
    em->mode = EXT2_MODE_RW;
    volume.flags &= ~VFS_MS_RDONLY;
    em->compat |= EXT2_COMPAT_HAS_JOURNAL | EXT2_COMPAT_DIR_INDEX;
    if (sums) {
        ext2_sums_begin(em, given + SB + S_UUID);
    }
    memset(&journal, 0, sizeof(journal));
    memset(&tx, 0, sizeof(tx));
    em->journal = &journal;
    for (f = 0; f < DIRS; f++) {
        dirs[f].n = ext2_node_for(em, FIRST_DIR + f, &rc);
    }
    target = ext2_node_for(em, FILE_INO, &rc);
}

/** Unmount, and leave the volume in `given`. */
static void volume_unmount(void)
{
    uint32_t f;

    for (f = 0; f < DIRS; f++) {
        if (dirs[f].n) {
            ext2_put(&volume, dirs[f].n);
        }
    }
    ext2_put(&volume, target);
    em->journal = 0;
    em->csum.on = 0;
    em->compat &= ~(EXT2_COMPAT_HAS_JOURNAL | EXT2_COMPAT_DIR_INDEX);
    (void)vfs_ext2_type.ops->prepare_unmount(&volume);
    vfs_ext2_type.ops->put(&volume, volume.root);
    vfs_ext2_type.ops->unmount(&volume);
    (void)bcache_sync(&fs_dev);
    volume_copy(given, fs_image);
}

/** Make the volume in `given` that the input describes, with the flags `flags`,
 * and note which of its directories are whole. */
static void volume_make(uint32_t flags)
{
    uint32_t steps = flags >> 2 & 15, f;

    volume_copy(given, laid[sums]);
    seal();
    for (f = steps; f > 0 && in < in_end; f--) {
        step();
    }
    if (!(flags & 2)) {
        seal();
    }
    for (f = 0; f < DIRS; f++) {
        dirs[f].whole = dir_whole(given, f);
        memcpy(dirs[f].has, view.has, NAMES);
        if (!dirs[f].whole && steps == 0) {
            broken("a directory is laid out wrong");
        }
    }
}

/** Look for the names of each directory, and list it, `most` names a call. */
static void directories_read(uint32_t most)
{
    uint32_t f, i;

    for (f = 0; f < DIRS; f++) {
        if (!dirs[f].n && dirs[f].whole) {
            broken("a sound directory does not load");
        }
        for (i = f * EACH; dirs[f].n && i < (f + 1) * EACH; i++) {
            look(f, i);
        }
        if (dirs[f].n) {
            list(f, most);
        }
    }
}

/** Make the changes that the rest of the input names, `turns` at most, and list
 * each directory again. */
static void directories_change(uint32_t turns, uint32_t most)
{
    uint32_t f, i, sound = 0;

    for (; turns > 0 && in < in_end && !journal.error; turns--) {
        f = take() % DIRS;
        i = take();
        if (dirs[f].n) {
            turn(f, i);
        }
    }
    for (f = 0; f < DIRS; f++) {
        sound += dirs[f].whole != 0;
        if (dirs[f].n && !journal.error) {
            list(f, most);
        }
    }
    if (journal.error && sound == DIRS) {
        broken("the journal stops, with every directory sound");
    }
}

/** Make the volume the input describes, mount it, read its directories, change
 * them, and read them again. */
int LLVMFuzzerTestOneInput(const unsigned char *data, unsigned long size)
{
    uint32_t flags, most, turns, f;

    if (next_block == 0) {
        for (sums = 0; sums < 2; sums++) {
            volume_lay(laid[sums]);
        }
    }
    in = data;
    in_end = data + size;
    flags = take();
    most = take() % 40 + 1;
    turns = take();
    sums = flags & 1;
    volume_make(flags);
    volume_mount();
    directories_read(most);
    directories_change(turns, most);
    volume_unmount();
    for (f = 0; f < DIRS && !journal.error; f++) {
        if (dirs[f].whole && (!dir_whole(given, f) || memcmp(view.has, dirs[f].has, NAMES) != 0)) {
            broken("a sound directory is not whole after changes, or has other names");
        }
    }
    return 0;
}
