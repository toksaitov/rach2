/**
 * Fuzz harness for the extent trees of rach2/sys/fs/ext4_extents.c under the
 * ext2 driver. The input is a program over a volume of 256 blocks of 1 KiB
 * that the harness lays out: files whose trees have no level to five under the
 * root, and two files with pointers, one of which names a block of another's
 * tree as its own. Its steps change numbers, entries and whole nodes of the
 * trees. The checksums are then made right, unless the input says otherwise, or
 * the numbers behind them would never be read.
 *
 * Each file is then looked up in an order the input names, at the blocks its
 * entries begin and end with. A second reader, with the same rules in other
 * words, says of every look-up what it must give: a run, or -EIO for damage in
 * a node on the way and for nothing else. Every look-up ends, and gives no
 * block that is not one for data.
 *
 * Then the files are changed as the input says, in handles of a model that has
 * no more room than was asked for. A file whose tree was whole, with blocks
 * that no node names twice and the bitmap knows, has a whole tree after it,
 * which maps what it did but for the change.
 *
 * fuzz-deps: rach2/sys/fs/ext2xattr.c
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
 * fuzz-deps: tests/host/compat/jbd2_abort_host.c
 * fuzz-deps: rach2/sys/fs/ext4_extents.c rach2/sys/fs/ext4_htree.c
 * fuzz-deps: rach2/sys/fs/ext4_hash.c rach2/sys/fs/ext4_csum.c
 * fuzz-deps: rach2/sys/fs/posixacl.c
 * fuzz-deps: tests/host/compat/ids_root.c tests/host/compat/walkseq_host.c
 * fuzz-deps: tests/host/compat/buffer_kernel.c
 * fuzz-deps: rach2/sys/fs/ext2.c rach2/sys/fs/bcache.c rach2/sys/fs/fatcommon.c
 * fuzz-deps: rach2/sys/block/chain.c rach2/sys/fs/sleeplock.c
 * fuzz-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * fuzz-deps: tests/host/compat/kheap_host.c tests/host/compat/blockmax_host.c
 * fuzz-deps: tests/host/compat/pressure_host.c tests/host/compat/atomic_host.c
 * fuzz-deps: tests/host/compat/frames_host.c
 * fuzz-deps: tests/host/compat/mutex_none.c tests/host/compat/kirq_on.c
 * fuzz-deps: tests/host/compat/kirq_none.c tests/host/compat/fsize_none.c
 * fuzz-deps: tests/host/compat/spin_none.c tests/host/compat/spinlock_host.c
 * fuzz-deps: tests/host/compat/rcu_none.c
 * fuzz-deps: tests/host/compat/dcache_none.c
 * fuzz-deps: tests/host/compat/filemap_none.c
 * fuzz-deps: tests/host/compat/psi_none.c
 * fuzz-deps: tests/host/compat/filecache_none.c
 * fuzz-deps: rach2/sys/mm/kmap.c tests/host/compat/kmap_host.c
 */
#include "../../rach2/sys/fs/ext2_internal.h"
#include "../../rach2/sys/fs/crc32c.h"
#include "ext2_common.h"
#include "fuzz.h"

extern int printf(const char *format, ...);
extern int fflush(void *f);
extern void abort(void);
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
#define FIRST_FILE 12u
#define FILES      9u
#define POINTERS   7u /* the first of the files with pointers */

/* Offsets in the superblock and in an inode, from their starts. */
#define S_UUID       104
#define I_FLAGS      32
#define I_BLOCK      40
#define I_GENERATION 100

#define ROOM  ((SIZE - 12) / 12) /* the entries of a block of a tree */
#define NODES 32u
#define END   0xFFFFFFFFu

#define EXTENTS 700u /* more than the files can have */
#define HANDLES 600u

/* The volume as laid out, once, and as the input has made it, with the nodes of
 * its trees: the block, or 0 for a root, and the inode whose tree it is in. */
static uint8_t laid[BYTES] __attribute__((aligned(8))), given[BYTES] __attribute__((aligned(8)));
static struct {
    uint32_t blk, ino;
} nodes[NODES];
static uint32_t node_count, next_block;

/* The input. */
static const uint8_t *in, *in_end;

/** Stop the fuzzer with the rule that was broken. */
static void broken(const char *rule)
{
    printf("ext4_extents-fuzz: extent fault: %s\n", rule);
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

/** Copy the volume `from` to `to`, by words, since the inputs wait for it. */
static void volume_copy(void *to, const void *from)
{
    const uint64_t *source = from;
    uint64_t *copy = to;
    uint32_t i;

    for (i = 0; i < BYTES / 8; i++) {
        copy[i] = source[i];
    }
}

/** The slot of inode `ino`, inside the count, in the volume `v`. */
static uint8_t *slot_of(uint8_t *v, uint32_t ino)
{
    return v + TABLE + (ino - 1) * 128;
}

/* ---- the journal's model, in place of ext2_tx.c ---- */

/* The caller's handle, as in tests/host/ext2_orphan_hosttest.c: how deep it is
 * joined, the blocks and the releases it asked room for, and the blocks it
 * changed and the number it released. */
static struct {
    int depth;
    uint32_t room, used, revokes, forgot;
    uint64_t blocks[BLOCKS];
} tx;

static uint32_t handles;
static struct jbd2 journal; /* its address alone counts here */

/** The end of a handle that changed something. */
static void tx_end_all(void)
{
    if (tx.used != 0 && ++handles > HANDLES) {
        broken("a change in more handles than the file has blocks");
    }
    tx.used = tx.forgot = 0;
}

int ext2_tx_begin(struct ext2_mount *mount, struct ext2_tx *t, uint32_t blocks, uint32_t revokes)
{
    t->em = 0;
    if (!mount->journal) {
        return 0;
    }
    if (tx.depth++ == 0) {
        tx.room = blocks;
        tx.revokes = revokes;
    }
    t->em = mount;
    return 0;
}

/** A handle has the room it asks for, up to the blocks it is counted by. */
int ext2_tx_holds(struct ext2_mount *mount, uint32_t blocks, uint32_t revokes)
{
    (void)revokes;
    return !mount->journal || blocks <= BLOCKS;
}

int ext2_tx_more(struct ext2_mount *mount, uint32_t blocks, uint32_t revokes)
{
    (void)mount;
    tx.room += blocks;
    tx.revokes += revokes;
    return 0;
}

/** Room that the handle has not is never the transaction's to give. */
int ext2_tx_room(struct ext2_mount *mount, uint32_t blocks, uint32_t revokes)
{
    if (!mount->journal || (tx.room - tx.used >= blocks && tx.revokes - tx.forgot >= revokes)) {
        return 0;
    }
    if (tx.depth != 1) {
        broken("a release in a handle that is shared");
    }
    tx_end_all();
    ext2_held_drop(mount, 1);
    tx.room = blocks;
    tx.revokes = revokes;
    return 1;
}

void ext2_tx_end(struct ext2_tx *t)
{
    if (t->em && --tx.depth == 0) {
        tx_end_all();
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
    if (mount->journal && (tx.depth == 0 || tx.forgot++ == tx.revokes)) {
        broken("a block forgotten in no handle, or past its room");
    }
    return 0;
}

int ext2_tx_untake(struct ext2_mount *mount, ext2_blk_t blk)
{
    (void)blk;
    if (mount->journal && tx.depth == 0) {
        broken("a block given back in no handle");
    }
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

/* ---- the volume ---- */

/** Take the next `count` free blocks of the volume being laid out. */
static uint32_t block_take(uint32_t count)
{
    uint32_t first = next_block, bit;

    for (bit = first - 1; bit < first - 1 + count; bit++) {
        laid[BLOCK_MAP + bit / 8] |= (uint8_t)(1u << (bit % 8));
    }
    next_block += count;
    return first;
}

/** Lay out inode `ino`, a live one. */
static uint8_t *inode_lay(uint32_t ino, uint32_t mode, uint32_t size)
{
    uint8_t *slot = slot_of(laid, ino);

    laid[INODE_MAP + (ino - 1) / 8] |= (uint8_t)(1u << ((ino - 1) % 8));
    wr16(slot, mode);
    wr32(slot + 4, size);
    wr16(slot + 26, 1);
    wr32(slot + I_GENERATION, ino * 7);
    return slot;
}

/** The place of node `i` in the volume `v`. */
static uint8_t *node_at(uint8_t *v, uint32_t i)
{
    return nodes[i].blk ? v + nodes[i].blk * SIZE : slot_of(v, nodes[i].ino) + I_BLOCK;
}

/** A node of inode `ino`'s tree, its root for `blk` 0, `height` above the
 * leaves and with no entry yet. Those of every second file have no more room
 * than for what they get, so that one entry more splits them. */
static uint32_t node_lay(uint32_t ino, uint32_t blk, uint32_t height)
{
    uint8_t *p;

    nodes[node_count].blk = blk;
    nodes[node_count].ino = ino;
    p = node_at(laid, node_count);
    wr16(p, 0xF30A);
    wr16(p + 4, blk == 0 ? 4 : ino % 2 ? ROOM : height ? 2 : 8);
    wr16(p + 6, height);
    return node_count++;
}

/** Add to the node `i` the child `blk`, whose first block of the file is
 * `index`. */
static void child_lay(uint32_t i, uint32_t index, uint32_t blk)
{
    uint8_t *p = node_at(laid, i), *e = p + 12 + rd16(p + 2) * 12;

    wr32(e, index);
    wr32(e + 4, blk);
    wr16(p + 2, rd16(p + 2) + 1);
}

/** Add to the leaf `i` `count` extents of `len` blocks, every second unwritten,
 * from block `index` of the file on, each `step` behind the one before. */
static void extents_lay(uint32_t i, uint32_t index, uint32_t step, uint32_t len, uint32_t count)
{
    uint8_t *p = node_at(laid, i);

    while (count-- > 0) {
        uint8_t *e = p + 12 + rd16(p + 2) * 12;

        wr32(e, index);
        wr16(e + 4, len | (rd16(p + 2) % 2 ? 0x8000u : 0));
        wr32(e + 8, block_take(len));
        wr16(p + 2, rd16(p + 2) + 1);
        index += step;
    }
}

/** Lay out the tree of file `f` of the volume: with `f` levels under the root
 * for the first six, the last level of two leaves, and none for the seventh. */
static void tree_lay(uint32_t f)
{
    uint32_t ino = FIRST_FILE + f, depth = f < 6 ? f : 0, up, blk;
    uint8_t *slot = inode_lay(ino, 0100644, 900 * SIZE);

    wr32(slot + I_FLAGS, 0x80000);
    up = node_lay(ino, 0, depth);
    if (f == 6) {
        return;
    }
    while (depth > 1) {
        blk = block_take(1);
        child_lay(up, 5, blk);
        up = node_lay(ino, blk, --depth);
    }
    if (depth == 0) {
        extents_lay(up, 3, 9, 5, 4);
        return;
    }
    blk = block_take(1);
    child_lay(up, 5, blk);
    extents_lay(node_lay(ino, blk, 0), 5, 4, 2, 8);
    blk = block_take(1);
    child_lay(up, 70, blk);
    up = node_lay(ino, blk, 0);
    extents_lay(up, 70, 30, 5, 2);
    if (ino % 2 == 0) {
        wr16(node_at(laid, up) + 4, 2);
    }
}

/** Lay out the volume, whole and unmounted. */
static void volume_lay(void)
{
    uint8_t *sb = laid + SB, *slot;
    uint32_t i, blk;

    next_block = 1;
    (void)block_take(FIRST_DATA - 1);
    for (i = 1; i < FIRST_FILE; i++) {
        laid[INODE_MAP + (i - 1) / 8] |= (uint8_t)(1u << ((i - 1) % 8));
    }
    slot = inode_lay(ROOT_INO, 0040755, SIZE);
    blk = block_take(1);
    wr32(slot + I_BLOCK, blk);
    wr32(laid + blk * SIZE, ROOT_INO);
    wr16(laid + blk * SIZE + 4, SIZE);
    laid[blk * SIZE + 6] = 1;
    laid[blk * SIZE + 7] = 2;
    laid[blk * SIZE + 8] = '.';
    for (i = 0; i < POINTERS; i++) {
        tree_lay(i);
    }
    /* A pointer block of its own, and one that is a leaf of the third tree. */
    slot = inode_lay(FIRST_FILE + POINTERS, 0100644, 300 * SIZE);
    blk = block_take(1);
    wr32(slot + I_BLOCK + 48, blk);
    wr32(laid + blk * SIZE + 8, block_take(1));
    slot = inode_lay(FIRST_FILE + POINTERS + 1, 0100644, 300 * SIZE);
    for (i = 0; nodes[i].ino != FIRST_FILE + 2; i++) {
    }
    wr32(slot + I_BLOCK + 48, nodes[i + 2].blk);
    if (next_block > BLOCKS) {
        broken("the volume has no room for its files");
    }
    for (i = BLOCKS - 1; i < SIZE * 8; i++) { /* the maps' bits past the end */
        laid[BLOCK_MAP + i / 8] |= (uint8_t)(1u << (i % 8));
    }
    for (i = INODES; i < SIZE * 8; i++) {
        laid[INODE_MAP + i / 8] |= (uint8_t)(1u << (i % 8));
    }
    wr32(sb, INODES);
    wr32(sb + 4, BLOCKS);
    wr32(sb + 12, BLOCKS - next_block);
    wr32(sb + 16, INODES - FIRST_FILE - FILES + 1);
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
    wr32(sb + 96, 2); /* the mount is told of the extents once it stands */
    wr32(sb + 100, 1);
    memset(sb + S_UUID, 0x3C, 16);
    wr32(laid + GROUP, 3);
    wr32(laid + GROUP + 4, 4);
    wr32(laid + GROUP + 8, 5);
    wr16(laid + GROUP + 12, BLOCKS - next_block);
    wr16(laid + GROUP + 14, INODES - FIRST_FILE - FILES + 1);
    wr16(laid + GROUP + 16, 1);
}

/* ---- the input's steps ---- */

/** Make one change to the volume `given`, as the input says. */
static void step(void)
{
    uint32_t op = take(), i = take() % node_count, at, k;
    uint8_t *p = node_at(given, i);

    k = take() % (nodes[i].blk ? ROOM : 4u);
    if (op >= 0xF8) { /* blocks in use that are free in the bitmap, or the reverse */
        given[BLOCK_MAP + k % (BLOCKS / 8)] ^= (uint8_t)number();
        return;
    }
    switch (op % 6) {
    case 0: /* a field of the header */
        wr16(p + k % 4 * 2, number());
        break;
    case 1: /* half a word of an entry */
        wr16(p + 12 + k * 12 + op / 6 % 6 * 2, number());
        break;
    case 2: /* an entry, put after the last or in place of one */
        at = number();
        if (op & 0x80) {
            k = rd16(p + 2) % (nodes[i].blk ? ROOM : 4u);
            wr16(p + 2, k + 1);
        }
        wr32(p + 12 + k * 12, at);
        at = number();
        wr32(p + 12 + k * 12 + 4, at);
        wr32(p + 12 + k * 12 + 8, number());
        break;
    case 3: /* a child that is another node, a parent's too */
        wr32(p + 12 + k % 8 * 12 + 4, nodes[take() % node_count].blk);
        wr16(p + 12 + k % 8 * 12 + 8, 0);
        break;
    case 4: /* one node over another */
        at = take() % node_count;
        if (nodes[i].blk && nodes[at].blk) {
            memcpy(p, given + nodes[at].blk * SIZE, SIZE);
        }
        break;
    default: /* a word of the pointer files' map, or of any inode's */
        p = slot_of(given, FIRST_FILE + take() % FILES) + I_BLOCK;
        wr32(p + k % 15 * 4, op & 0x80 ? nodes[i].blk : number());
        break;
    }
}

/** The checksum of the tree's block `p` for inode `ino`, up to `len`. */
static uint32_t sum_of(const uint8_t *p, uint32_t len, uint32_t ino)
{
    uint8_t le[8];

    wr32(le, ino);
    wr32(le + 4, rd32(slot_of(given, ino) + I_GENERATION));
    return crc32c(crc32c(crc32c(~0u, given + SB + S_UUID, 16), le, 8), p, len);
}

/** Make the checksums of all blocks of trees, as those of the inode each was
 * laid out for. */
static void seal(void)
{
    uint32_t i;

    for (i = 0; i < node_count; i++) {
        uint8_t *p = given + nodes[i].blk * SIZE;
        uint32_t at = 12 + rd16(p + 4) * 12;

        if (nodes[i].blk && at + 4 <= SIZE) {
            wr32(p + at, sum_of(p, at, nodes[i].ino));
        }
    }
}

/* ---- the second reader ---- */

static int sums; /* the volume has checksums */

/** Whether `count` blocks from `blk` on are all ones for data. */
static int for_data(uint64_t blk, uint32_t count)
{
    return count > 0 && blk >= FIRST_DATA && blk + count <= BLOCKS;
}

/** Whether the node `p`, of at most `room` entries, has the form of one. */
static int node_whole(const uint8_t *p, uint32_t room)
{
    uint32_t i, count = rd16(p + 2), height = rd16(p + 6);
    uint64_t from = 0;

    if (rd16(p) != 0xF30A || rd16(p + 4) - 1u >= room || count > rd16(p + 4) || height > 5 ||
        (height && !count)) {
        return 0;
    }
    for (i = 1; i <= count; i++) {
        const uint8_t *e = p + i * 12;
        uint32_t len = rd16(e + 4);
        uint64_t blk = (uint64_t)rd16(e + 6) << 32 | rd32(e + 8);

        len = len > 0x8000 ? len - 0x8000 : len;
        if (height) {
            blk = (uint64_t)rd16(e + 8) << 32 | rd32(e + 4);
            len = 1;
        }
        if (rd32(e) < from || !for_data(blk, len) || (uint64_t)rd32(e) + len > END) {
            return 0;
        }
        from = (uint64_t)rd32(e) + len;
    }
    return 1;
}

/* What `block_whole` found of each block, for the inode asked for last. */
static struct {
    uint32_t ino, is;
} found[BLOCKS];

/** Whether block `blk` has the form of a node, found once for each input: 0; 1
 * with the checksum of one of inode `ino`'s tree; or 2 with another file's,
 * which the driver sees unless it has read the block for that file before. */
static uint32_t block_whole(uint32_t blk, uint32_t ino)
{
    const uint8_t *p = given + blk * SIZE;
    uint32_t len = 12 + rd16(p + 4) * 12, i;

    if (found[blk].ino == ino) {
        return found[blk].is;
    }
    found[blk].ino = ino;
    found[blk].is = (uint32_t)node_whole(p, ROOM);
    if (found[blk].is && sums && rd32(p + len) != sum_of(p, len, ino)) {
        for (i = 0; i < POINTERS && rd32(p + len) != sum_of(p, len, FIRST_FILE + i); i++) {
        }
        found[blk].is = i < POINTERS ? 2 : 0;
    }
    return found[blk].is;
}

/** What a look-up of block `index` of the file with the tree of inode `ino`
 * must give, up to the end of what is there, into `run`: 0, or -EIO for damage
 * in a node on the way. Sets `*strange` when a block on it is another file's
 * too. */
static int second_look(uint32_t ino, uint32_t index, struct ext2_run *run, int *strange)
{
    const uint8_t *p = slot_of(given, ino) + I_BLOCK, *e;
    uint32_t height, i, end = END, from = index, len, first;

    if (!node_whole(p, 4)) {
        return -EIO;
    }
    for (height = rd16(p + 6);; height--) {
        for (i = rd16(p + 2); i > 1 && rd32(p + i * 12) > index; i--) {
            end = rd32(p + i * 12);
        }
        e = p + 12 * (i ? i : 1);
        if (height == 0) {
            break;
        }
        first = rd32(e);
        p = given + rd32(e + 4) * SIZE;
        if (!block_whole(rd32(e + 4), ino) || rd16(p + 6) != height - 1) {
            return -EIO;
        }
        *strange |= block_whole(rd32(e + 4), ino) == 2;
        i = rd16(p + 2);
        len = rd16(p + i * 12 + 4);
        len = height > 1 ? 1 : len > 0x8000 ? len - 0x8000 : len;
        if (i && (rd32(p + 12) != first || (uint64_t)rd32(p + i * 12) + len > end)) {
            return -EIO;
        }
    }
    run->phys = 0;
    run->state = EXT2_RUN_HOLE;
    if (i > 0 && rd32(e) > index) { /* before the first of all */
        end = rd32(e);
    } else if (i > 0) {
        len = rd16(e + 4);
        first = rd32(e);
        from = first + (len > 0x8000 ? len - 0x8000 : len);
        if (index < from) {
            run->phys = ((uint64_t)rd16(e + 6) << 32 | rd32(e + 8)) + (index - first);
            run->state = len > 0x8000 ? EXT2_RUN_UNWRITTEN : 0;
            end = from;
        }
    }
    run->count = end - index;
    return 0;
}

/* ---- the judge ---- */

static struct vfs_mount volume;
static struct ext2_mount *em;

/** Look up block `index` of file `n`, and `most` blocks from it on, and judge
 * the answer. */
static void look(struct ext2_node *n, uint32_t index, uint32_t most)
{
    struct ext2_run run, want;
    int rc = ext2_map_find(em, n, index, most, &run), must, strange = 0;

    if (rc != 0 && rc != -EIO && rc != -EFBIG) {
        broken("a look-up fails, for no damage");
    }
    if (rc == 0 && !(run.state & EXT2_RUN_HOLE) && !for_data(run.phys, run.count)) {
        broken("a look-up gives blocks that are not for data");
    }
    if (rc == 0 && (run.count == 0 || run.count > most)) {
        broken("a look-up gives a run of no block, or of more than were asked for");
    }
    if (!ext4_has_tree(em, n)) {
        return;
    }
    if (index == END) {
        if (rc != -EFBIG) {
            broken("a look-up past the last block a file may have");
        }
        return;
    }
    must = second_look(n->ino, index, &want, &strange);
    if (rc != must && !(strange && rc == -EIO)) {
        broken(rc ? "a sound way to a block is refused"
                  : "damage on the way to a block is not seen");
    }
    want.count = want.count < most ? want.count : most;
    if (rc == 0 && (run.phys != want.phys || run.count != want.count || run.state != want.state)) {
        broken("a look-up gives another run than the tree has");
    }
}

/** Look up file `f` before each entry of its tree's first nodes, at its first
 * block, inside it and behind it, and at the first blocks of the file. */
static void looks(uint32_t f, uint32_t most, int forget)
{
    int rc;
    struct ext2_node *n = ext2_node_for(em, FIRST_FILE + f, &rc);
    uint32_t i, k;

    if (!n) {
        return;
    }
    for (i = 0; i < node_count; i++) {
        const uint8_t *p = node_at(given, i);
        uint32_t count = rd16(p + 2) < 14 ? rd16(p + 2) : 14;

        for (k = 1; nodes[i].ino == n->ino && k <= count; k++) {
            uint32_t at = rd32(p + k * 12), len = rd16(p + k * 12 + 4) & 0x7FFF;

            n->extent.count = forget ? 0 : n->extent.count;
            look(n, at, most);
            look(n, at - 1, most);
            look(n, at + len, most);
            look(n, at + len / 2, most);
        }
    }
    for (i = 0; i < 6; i++) {
        look(n, i, most);
    }
    ext2_put(&volume, n);
}

/* ---- the changes ---- */

/* The map of a file as the volume has it. */
struct map {
    uint32_t count;
    struct {
        uint32_t index, count, phys;
        int state;
    } e[EXTENTS];
};

static uint8_t named[BLOCKS]; /* the blocks that the walk of a tree has met */

/** Whether `count` blocks from `blk` on, for data or a node, are met here for
 * the first time and in use by the bitmap of the volume. */
static int named_once(uint32_t blk, uint32_t count)
{
    const uint8_t *bits = fs_image + BLOCK_MAP;

    for (; count > 0; count--, blk++) {
        if (named[blk]++ || !(bits[(blk - 1) / 8] >> ((blk - 1) % 8) & 1)) {
            return 0;
        }
    }
    return 1;
}

/** Add the node `p`, `height` above the leaves, and what lies below it to
 * `map`; it maps blocks up to `end`. Whether all of it is whole. */
static int map_node(const uint8_t *p, uint32_t ino, uint32_t height, uint32_t end, struct map *map)
{
    uint32_t i, count = rd16(p + 2), last;

    for (i = 1; i <= count; i++) {
        const uint8_t *e = p + i * 12, *child;
        uint32_t len = rd16(e + 4), blk = rd32(e + 4), at;

        last = i < count ? rd32(e + 12) : end;
        if (rd32(e) >= last) {
            return 0;
        }
        if (height == 0) {
            if (map->count == EXTENTS) {
                broken("a file has more extents than the volume has blocks");
            }
            map->e[map->count].index = rd32(e);
            map->e[map->count].count = len > 0x8000 ? len - 0x8000 : len;
            map->e[map->count].phys = rd32(e + 8);
            map->e[map->count].state = len > 0x8000 ? EXT2_RUN_UNWRITTEN : 0;
            len = map->e[map->count++].count;
            if (len > last - rd32(e) || !named_once(rd32(e + 8), len)) {
                return 0;
            }
            continue;
        }
        child = fs_image + blk * SIZE;
        at = 12 + rd16(child + 4) * 12;
        if (!node_whole(child, ROOM) || rd16(child + 6) != height - 1 ||
            (rd16(child + 2) != 0 && rd32(child + 12) != rd32(e)) || !named_once(blk, 1) ||
            (sums && rd32(child + at) != sum_of(child, at, ino)) ||
            !map_node(child, ino, height - 1, last, map)) {
            return 0;
        }
    }
    return 1;
}

/** Read the map of inode `ino` from the volume into `map`. Whether its tree is
 * whole. */
static int map_read(uint32_t ino, struct map *map)
{
    const uint8_t *root = slot_of(fs_image, ino) + I_BLOCK;

    bcache_sync(&fs_dev);
    map->count = 0;
    memset(named, 0, sizeof(named));
    return node_whole(root, 4) && map_node(root, ino, rd16(root + 6), END, map);
}

/** What `map` has at block `index`: the block of the volume, 0 for none, and
 * the state. */
static uint32_t map_at(const struct map *map, uint32_t index, int *state)
{
    uint32_t i;

    for (i = 0; i < map->count; i++) {
        if (index - map->e[i].index < map->e[i].count) {
            *state = map->e[i].state;
            return map->e[i].phys + (index - map->e[i].index);
        }
    }
    *state = EXT2_RUN_HOLE;
    return 0;
}

/* A change of a file's blocks [`from`, `to`), and what came of it: `how` is one
 * of EXT2_MAP_, EXT4_MAP_ZERO or one of these. */
#define RELEASE  (-1)
#define COLLAPSE 5 /* what is behind the range takes its place */
#define INSERT   6 /* a hole as long as the range is put before it */

struct change {
    int how, rc;
    uint32_t from, to;
    struct ext2_run run;
};

/** The block of the file that block `index` was before the move `c`, or END for
 * none. */
static uint32_t moved_from(const struct change *c, uint32_t index)
{
    uint32_t by = c->to - c->from;

    if (c->rc != 0 || c->how < COLLAPSE || index < c->from) {
        return index;
    }
    if (c->how == COLLAPSE) {
        return index < END - by ? index + by : END;
    }
    return index < c->to ? END : index - by;
}

/** Judge block `index` after the change `c`, by the maps before and after. */
static void change_at(const struct map *was, const struct map *is, const struct change *c,
                      uint32_t index)
{
    int had, has;
    uint32_t before = map_at(was, moved_from(c, index), &had), after = map_at(is, index, &has);

    if (c->how < COLLAPSE && index - c->from < c->to - c->from) {
        if (c->how < 0 && (c->rc == 0 || has == EXT2_RUN_HOLE)) {
            before = 0;
            had = EXT2_RUN_HOLE;
        } else if (c->rc == 0 && (c->run.state & EXT2_RUN_NEW)) {
            if (had != EXT2_RUN_HOLE) {
                broken("a block is taken where the file had one");
            }
            before = (uint32_t)c->run.phys + (index - c->from);
            had = c->how == EXT2_MAP_TAKE ? 0 : EXT2_RUN_UNWRITTEN;
        } else if (c->rc == 0 && c->how == EXT2_MAP_WRITTEN && had == EXT2_RUN_UNWRITTEN) {
            had = 0;
        } else if (c->rc == 0 && c->how == EXT4_MAP_ZERO) {
            had = EXT2_RUN_UNWRITTEN;
        }
    }
    if (before != after || had != has) {
        broken("a change leaves a map that is not what was asked for");
    }
}

/** Judge the change `c` by the maps before and after it, at and around each end
 * of an extent, also where a move takes it, and of the change. */
static void change_judge(const struct map *was, const struct map *is, const struct change *c)
{
    const struct map *map = was;
    uint32_t i, k;

    for (k = 0; k < 2; k++, map = is) {
        for (i = 0; i < map->count; i++) {
            uint32_t at = map->e[i].index, end = at + map->e[i].count;

            change_at(was, is, c, at);
            change_at(was, is, c, at - 1);
            change_at(was, is, c, end - 1);
            change_at(was, is, c, end);
            if (c->how >= COLLAPSE) {
                change_at(was, is, c,
                          c->how == INSERT ? end - 1 + (c->to - c->from)
                                           : end - 1 - (c->to - c->from));
            }
        }
    }
    change_at(was, is, c, c->from);
    change_at(was, is, c, c->from - 1);
    change_at(was, is, c, c->to - 1);
    change_at(was, is, c, c->to);
}

/** Judge what a look-up of block `index` of `n` finds once `n` has the map
 * `is`. */
static void found_after(struct ext2_node *n, const struct map *is, uint32_t index)
{
    struct ext2_run run;
    int state;
    uint32_t phys = map_at(is, index, &state);

    if (index != END && (ext2_map_find(em, n, index, 1, &run) != 0 || run.count != 1 ||
                         run.phys != phys || run.state != state)) {
        broken("a look-up after a change finds what was there before it");
    }
}

/** Make the change `c` of `n`, in a handle of its own but for a release and a
 * move, which have their own ones, and set what came of it. */
static void change_make(struct ext2_node *n, struct change *c)
{
    struct ext2_tx t;

    handles = 0;
    if (c->how < 0) {
        c->rc = ext2_unmap(em, n, c->from, c->to);
        return;
    }
    if (c->how >= COLLAPSE) {
        c->rc = ext4_extent_shift(em, n, c->how == COLLAPSE ? c->to : c->from, c->to - c->from,
                                  c->how == COLLAPSE);
        return;
    }
    (void)ext2_tx_begin(em, &t, EXT2_MAP_ROOM + 2, 0);
    c->rc = c->how == EXT4_MAP_ZERO
                ? ext4_extent_map(em, n, c->from, c->to - c->from, c->how, &c->run)
                : ext2_map(em, n, c->from, c->to - c->from, c->how, &c->run);
    if (c->rc == 0 && (c->run.count == 0 || c->run.count > c->to - c->from)) {
        broken("a change of no block, or of more than were asked for");
    }
    if (!n->fenced && ext2_inode_store(em, n) != 0) {
        broken("the inode is not stored");
    }
    ext2_tx_end(&t);
    c->to = c->rc == 0 ? c->from + c->run.count : c->to;
}

/** Judge the file `n`, whose tree was whole with the map `was` and `blocks` in
 * its inode, after the change `c`. */
static void whole_after(struct ext2_node *n, const struct map *was, const struct change *c,
                        uint32_t blocks)
{
    static struct map is;

    if (c->rc == -EIO) {
        broken("a change of a whole tree fails");
    }
    if (!map_read(n->ino, &is)) {
        broken("a change leaves a tree that is not whole");
    }
    change_judge(was, &is, c);
    if (c->how < 0 && c->rc == 0 && c->from == 0 && c->to == END && n->block[1] >> 16 != 0) {
        broken("a file without a block keeps nodes");
    }
    found_after(n, &is, c->from);
    found_after(n, &is, c->to - 1);
    if (c->rc != 0 && c->how >= 0 && n->blocks != blocks) {
        broken("a change that failed counts blocks");
    }
}

/** Have the file `n` as `fallocate` has it before the change `c`: one with a
 * tree, and before a move long enough, with the range that a collapse takes out
 * released. Whether the change may be made. */
static int range_ready(struct ext2_node *n, const struct change *c)
{
    uint64_t bytes = (uint64_t)(c->to - c->from) * SIZE;

    handles = 0;
    if (!ext4_has_tree(em, n) || c->how == EXT4_MAP_ZERO) {
        return ext4_has_tree(em, n);
    }
    if (c->from >= c->to || n->size > (uint64_t)END * SIZE) {
        return 0;
    }
    if (n->size < bytes) {
        ext2_node_size_set(n, bytes);
    }
    return c->how == INSERT || ext2_unmap(em, n, c->from, c->to) == 0;
}

/** Change a file as the input says, and judge it when it was whole. */
static void change(void)
{
    static struct map was;
    uint32_t which = take(), f = which % POINTERS, op = take(), blocks;
    struct ext2_node *n;
    struct change c;
    int rc, whole;

    n = ext2_node_for(em, FIRST_FILE + f, &rc);
    if (!n) {
        return;
    }
    ext2_node_lock(n);
    c.how = which >= 0xC0 ? EXT4_MAP_ZERO + (int)(op % 3) : (int)(op % 5) - 1;
    c.from = number();
    c.to = c.from + number() % (op & 0x80 ? 200 : 6) + 1;
    c.to = c.to < c.from || (op & 0x40) ? END : c.to;
    if (c.how >= EXT4_MAP_ZERO && !range_ready(n, &c)) {
        ext2_node_unlock(n);
        ext2_put(&volume, n);
        return;
    }
    whole = ext4_has_tree(em, n) && map_read(n->ino, &was);
    blocks = n->blocks;
    if (op & 0x20) { /* with the last run of the file kept */
        (void)ext2_map_find(em, n, c.from, 1, &c.run);
    }
    change_make(n, &c);
    if (n->fenced) {
        broken("a change stopped half way, and the journal did not fail");
    }
    if (c.rc != 0 && c.rc != -EIO && c.rc != -ENOSPC && c.rc != -EFBIG && c.rc != -EOPNOTSUPP &&
        (c.rc != -EINVAL || c.how != INSERT)) {
        broken("a change fails, for no damage and with room");
    }
    if (whole) {
        whole_after(n, &was, &c, blocks);
    }
    ext2_node_unlock(n);
    ext2_put(&volume, n);
}

/** Make the volume the input describes, mount it, look up its files and change
 * them. */
int LLVMFuzzerTestOneInput(const unsigned char *data, unsigned long size)
{
    uint32_t flags, order, most, steps, i;

    if (next_block == 0) {
        volume_lay();
    }
    volume_copy(given, laid);
    in = data;
    in_end = data + size;
    flags = take();
    order = take();
    most = take() + 1;
    steps = flags & 8 ? take() % 16 : 100;
    while (steps-- > 0 && in < in_end) {
        step();
    }
    if (!(flags & 2)) {
        seal();
    }
    sums = flags & 1;
    memset(found, 0, sizeof(found));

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
    em->incompat |= EXT4_INCOMPAT_EXTENTS;
    if (sums) {
        ext2_sums_begin(em, given + SB + S_UUID);
    }
    for (i = 0; i < FILES; i++) {
        looks((order + i * (order / 16 % 8 + 1)) % FILES, most, flags & 4);
    }
    em->mode = EXT2_MODE_RW;
    volume.flags &= ~VFS_MS_RDONLY;
    em->journal = &journal;
    memset(&tx, 0, sizeof(tx));
    for (steps = 0; steps < 12 && in < in_end; steps++) {
        change();
    }
    em->journal = 0;
    em->incompat &= ~EXT4_INCOMPAT_EXTENTS;
    em->csum.on = 0;
    (void)vfs_ext2_type.ops->prepare_unmount(&volume);
    vfs_ext2_type.ops->put(&volume, volume.root);
    vfs_ext2_type.ops->unmount(&volume);
    return 0;
}
