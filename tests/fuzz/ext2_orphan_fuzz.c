/**
 * Fuzz harness for the orphans of a volume with a journal
 * (sys/fs/ext2_orphan.c) under the ext2 driver. The input is a program over a
 * volume of 256 blocks of 1 KiB that the harness lays out: 48 files of four
 * shapes, a journal's inode and an orphan file of two blocks. Its steps note
 * files as orphans in either form, and change fields of the superblock, of
 * inodes, of the bitmaps and of the orphan file. The checksums of that file's
 * blocks are computed after the last step, unless the input says otherwise, or
 * the numbers behind them would never be read.
 *
 * The orphans must be ended in a bounded number of handles, none of which
 * changes more blocks than it asked room for, with nothing left in memory or on
 * the list, and nothing in the orphan file unless damage was reported, which an
 * input that only notes files, each once, must not see. No inode changes that
 * neither form named, nor the journal's, the orphan file's or one below the
 * first file's; a file with a link keeps its mode, its links and its size. The
 * same holds for a volume whose power went after the handle the input names,
 * mounted again. Files that still load are then noted and their notes taken
 * back in any order, and after each step the volume names those that are noted
 * and what it named before.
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
#include "ext2_common.h"
#include "fuzz.h"

extern int printf(const char *format, ...);
extern int fflush(void *f);
extern void abort(void);
extern int memcmp(const void *a, const void *b, unsigned long n);
extern void *memcpy(void *to, const void *from, unsigned long n);
extern void *memset(void *p, int c, unsigned long n);

#define SIZE   1024u
#define BLOCKS 256u
#define BYTES  (BLOCKS * SIZE)

/* The volume's blocks and inodes. */
#define SB          (1 * SIZE)
#define GROUP       (2 * SIZE)
#define BLOCK_MAP   (3 * SIZE)
#define INODE_MAP   (4 * SIZE)
#define TABLE       (5 * SIZE)
#define FIRST_DATA  13u
#define INODES      64u
#define ROOT_INO    2u
#define JOURNAL_INO 8u
#define FILE_INO    11u /* the orphan file */
#define FIRST_FILE  12u
#define FILES       48u
#define PER         ((SIZE - 8) / 4) /* the numbers in a block of the orphan file */

/* Offsets in the superblock and in an inode, from their starts. */
#define S_STATE       58
#define S_COMPAT      92
#define S_UUID        104
#define S_JOURNAL     224
#define S_LAST_ORPHAN 232
#define S_ORPHAN_FILE 640
#define I_SIZE        4
#define I_DTIME       20
#define I_LINKS       26
#define I_BLOCK       40
#define I_GENERATION  100

/* The more handles than this end the orphans, the less they end: each number of
 * the two forms takes a few. */
#define HANDLES 8192u

/* The room of a note at work: its own, the inode's table block, and the
 * superblock, where the store of a file of 2 GiB sets `large_file`. */
#define NOTE_ROOM (2 + EXT2_ORPHAN_ROOM)

/* The volume as laid out, once; as the input has made it; and at the handle the
 * input names. */
static uint8_t laid[BYTES], given[BYTES], stopped[BYTES];
static uint32_t orphan_blocks[2]; /* where the orphan file lies as laid out */
static uint8_t noted[INODES + 1]; /* the inodes that the input noted */
static int harmed;                /* the input did more than note files once */
static int listing;               /* the volume has no orphan file, the list alone */

/* The input. */
static const uint8_t *in, *in_end;

/** Stop the fuzzer with the rule that was broken. */
static void broken(const char *rule)
{
    printf("ext2_orphan-fuzz: orphan fault: %s\n", rule);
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

/* ---- the journal's model, in place of ext2_tx.c ---- */

/* The caller's handle, as in tests/host/ext2_orphan_hosttest.c: how deep it is
 * joined, the blocks and the releases it asked room for, and the blocks it
 * changed and the number it released. */
static struct {
    int depth;
    uint32_t room, used, revokes, forgot;
    uint64_t blocks[BLOCKS];
} tx;

static uint32_t handles, stop_at;
static struct ext2_mount *em; /* the mounted volume */
static struct jbd2 journal;   /* its address alone counts here */

/** The end of a handle: what is changed by now is whole. */
static void tx_end_all(void)
{
    int changed = tx.used != 0;

    tx.used = tx.forgot = 0;
    if (em) {
        ext2_held_drop(em, 1);
    }
    if (changed && ++handles > HANDLES) {
        broken("more handles than the volume names orphans");
    }
    if (changed && handles == stop_at) {
        bcache_sync(&fs_dev);
        memcpy(stopped, fs_image, BYTES);
    }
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
    tx.room = blocks;
    tx.revokes = revokes;
    return 1;
}

void ext2_tx_end(struct ext2_tx *t)
{
    if (t->em && --tx.depth == 0) {
        tx_end_all();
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

/** Each handle's changes are whole at its end, so all have one number. */
uint32_t ext2_tx_tid(const struct ext2_mount *mount)
{
    (void)mount;
    return 1;
}

int ext2_tx_wait(struct ext2_mount *mount, uint32_t tid)
{
    (void)mount;
    (void)tid;
    return 0;
}

/* ---- the volume ---- */

static uint32_t next_block;

/** Take the next free block of the volume being laid out. */
static uint32_t block_take(void)
{
    uint32_t bit = next_block - 1;

    laid[BLOCK_MAP + bit / 8] |= (uint8_t)(1u << (bit % 8));
    return next_block++;
}

/** Lay out inode `ino`, a live one, with `blocks` blocks counted. */
static uint8_t *inode_lay(uint32_t ino, uint32_t mode, uint32_t links, uint32_t size,
                          uint32_t blocks)
{
    uint8_t *slot = slot_of(laid, ino);

    laid[INODE_MAP + (ino - 1) / 8] |= (uint8_t)(1u << ((ino - 1) % 8));
    wr16(slot, mode);
    wr32(slot + I_SIZE, size);
    wr16(slot + I_LINKS, links);
    wr32(slot + 28, blocks * 2);
    wr32(slot + I_GENERATION, ino * 7);
    return slot;
}

/** Put the two entries of an empty directory in block `blk`. */
static void dir_lay(uint32_t blk, uint32_t ino)
{
    uint8_t *p = laid + blk * SIZE;

    wr32(p, ino);
    wr16(p + 4, 12);
    p[6] = 1;
    p[7] = 2;
    p[8] = '.';
    wr32(p + 12, ROOT_INO);
    wr16(p + 16, SIZE - 12);
    p[18] = 2;
    p[19] = 2;
    p[20] = '.';
    p[21] = '.';
}

/** Lay out file `ino`, by turns a file of two blocks whose size is in the
 * first, one with a block behind its indirect block, a directory, and a link
 * whose text is in the inode. */
static void file_lay(uint32_t ino)
{
    uint8_t *slot;
    uint32_t blk;

    switch (ino % 4) {
    case 0:
        slot = inode_lay(ino, 0100644, 1, 700, 2);
        wr32(slot + I_BLOCK, block_take());
        wr32(slot + I_BLOCK + 4, block_take());
        memset(laid + rd32(slot + I_BLOCK) * SIZE, 0x5A, SIZE);
        break;
    case 1:
        slot = inode_lay(ino, 0100644, 1, 12 * SIZE + 900, 3);
        wr32(slot + I_BLOCK, block_take());
        wr32(slot + I_BLOCK + 48, blk = block_take());
        wr32(laid + blk * SIZE, block_take());
        wr32(laid + blk * SIZE + 40, block_take());
        break;
    case 2:
        slot = inode_lay(ino, 0040755, 2, SIZE, 1);
        wr32(slot + I_BLOCK, block_take());
        dir_lay(rd32(slot + I_BLOCK), ino);
        break;
    default:
        slot = inode_lay(ino, 0120777, 1, 4, 0);
        memcpy(slot + I_BLOCK, "fast", 4);
        break;
    }
}

/** Lay out the volume, whole and unmounted. */
static void volume_lay(void)
{
    uint8_t *sb = laid + SB, *slot;
    uint32_t i;

    for (next_block = 1; next_block < FIRST_DATA;) {
        (void)block_take();
    }
    for (i = 1; i < FILE_INO; i++) {
        laid[INODE_MAP + (i - 1) / 8] |= (uint8_t)(1u << ((i - 1) % 8));
    }
    slot = inode_lay(ROOT_INO, 0040755, 2, SIZE, 1);
    wr32(slot + I_BLOCK, block_take());
    dir_lay(rd32(slot + I_BLOCK), ROOT_INO);
    slot = inode_lay(JOURNAL_INO, 0100600, 1, SIZE, 1);
    wr32(slot + I_BLOCK, block_take());
    slot = inode_lay(FILE_INO, 0100600, 1, 2 * SIZE, 2);
    for (i = 0; i < 2; i++) {
        orphan_blocks[i] = block_take();
        wr32(slot + I_BLOCK + 4 * i, orphan_blocks[i]);
        wr32(laid + orphan_blocks[i] * SIZE + PER * 4, 0x0b10ca04);
    }
    for (i = 0; i < FILES; i++) {
        file_lay(FIRST_FILE + i);
    }
    /* The map's bits past the volume and the inodes are set. */
    for (i = BLOCKS - 1; i < SIZE * 8; i++) {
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
    wr16(sb + S_STATE, 1);
    wr16(sb + 60, 1);
    wr32(sb + 76, 1);
    wr32(sb + 84, FILE_INO);
    wr16(sb + 88, 128);
    wr32(sb + S_COMPAT, 0x1000); /* orphan_file; the journal's bit stays out, or
                                  * the mount would open a journal */
    wr32(sb + 96, 2);
    wr32(sb + 100, 1);
    memset(sb + S_UUID, 0x3C, 16);
    wr32(sb + S_JOURNAL, JOURNAL_INO);
    wr32(sb + S_ORPHAN_FILE, FILE_INO);
    wr32(laid + GROUP, 3);
    wr32(laid + GROUP + 4, 4);
    wr32(laid + GROUP + 8, 5);
    wr16(laid + GROUP + 12, BLOCKS - next_block);
    wr16(laid + GROUP + 14, INODES - FIRST_FILE - FILES + 1);
    wr16(laid + GROUP + 16, 1 + FILES / 4);
}

/* ---- the input's steps ---- */

/** Note a file as an orphan of the volume `given`, in either form, with its
 * links as they are or taken. */
static void step_note(int listed)
{
    uint32_t v = take(), ino = FIRST_FILE + v % FILES, place, i;
    uint8_t *slot = slot_of(given, ino);

    if (v >= 128) {
        wr16(slot + I_LINKS, 0);
    }
    /* A link whose text is in its inode has nothing to cut. */
    harmed |= noted[ino] || (ino % 4 == 3 && v < 128);
    noted[ino] = 1;
    if (listed || listing) {
        wr32(slot + I_DTIME, rd32(given + SB + S_LAST_ORPHAN));
        wr32(given + SB + S_LAST_ORPHAN, ino);
        return;
    }
    place = take() % (2 * PER);
    for (i = 0; i < 2 * PER; i++, place = (place + 1) % (2 * PER)) {
        uint8_t *at = given + orphan_blocks[place / PER] * SIZE + place % PER * 4;

        if (rd32(at) == 0) {
            wr32(at, ino);
            return;
        }
    }
}

/** The slot in `given` of the inode the input names next, never the root's,
 * without which nothing mounts. */
static uint8_t *step_slot(void)
{
    uint32_t ino = take() % INODES + 1;

    return slot_of(given, ino == ROOT_INO ? FILE_INO : ino);
}

/** Make one change to the volume `given`, as the input says. */
static void step(void)
{
    static const uint16_t fields[] = {S_LAST_ORPHAN, S_JOURNAL, S_ORPHAN_FILE, S_STATE};
    uint32_t op = take(), at;
    uint8_t *slot;

    harmed |= op % 9 > 1;
    switch (op % 9) {
    case 0:
        step_note(1);
        break;
    case 1:
        step_note(0);
        break;
    case 2: /* a field of the superblock that names an inode, or its state */
        at = fields[op / 9 % 4];
        if (at == S_STATE) {
            wr16(given + SB + at, 1 | (take() & 2));
        } else {
            wr32(given + SB + at, number());
        }
        break;
    case 3: /* the number after an inode */
        slot = step_slot();
        wr32(slot + I_DTIME, number());
        break;
    case 4: /* any word of an inode */
        slot = step_slot();
        at = take() % 32 * 4;
        wr32(slot + at, number());
        break;
    case 5: /* half a word, as the mode and the links are */
        slot = step_slot();
        at = take() % 64 * 2;
        wr16(slot + at, number());
        break;
    case 6: /* a number of the orphan file, or its magic */
        at = take() % (2 * (PER + 1));
        at = orphan_blocks[at / (PER + 1)] * SIZE + at % (PER + 1) * 4;
        wr32(given + at, number());
        break;
    case 7: /* a bit of the inodes' map or of the blocks' */
        at = take();
        given[(op / 9 % 2 ? INODE_MAP : BLOCK_MAP) + at / 8] ^= (uint8_t)(1u << (at % 8));
        break;
    default: /* a pointer in an indirect block, which file 13 + 4k has */
        slot = slot_of(laid, FIRST_FILE + 1 + take() % (FILES / 4) * 4);
        at = rd32(slot + I_BLOCK + 48) * SIZE;
        at += take() * 4;
        wr32(given + at, number());
        break;
    }
}

/** Compute the checksums of the two blocks the orphan file was laid out in, as
 * those of the file that the superblock names now. */
static void seal(void)
{
    uint8_t le[8];
    uint32_t i, sum, seed, ino = rd32(given + SB + S_ORPHAN_FILE);

    if (ino == 0 || ino > INODES) {
        return;
    }
    seed = crc32c(~0u, given + SB + S_UUID, 16);
    wr32(le, ino);
    wr32(le + 4, rd32(slot_of(given, ino) + I_GENERATION));
    seed = crc32c(seed, le, 8);
    for (i = 0; i < 2; i++) {
        wr32(le, orphan_blocks[i]);
        wr32(le + 4, 0);
        sum = crc32c(seed, le, 8);
        sum = crc32c(sum, given + orphan_blocks[i] * SIZE, PER * 4);
        wr32(given + orphan_blocks[i] * SIZE + PER * 4 + 4, sum);
    }
}

/* ---- the judge ---- */

/** Note in `named` each inode that `v` names as an orphan: those its list comes
 * by, and the numbers of its orphan file's blocks. */
static void names_of(uint8_t *v, uint8_t *named)
{
    uint32_t ino = rd32(v + SB + S_LAST_ORPHAN), i;

    memset(named, 0, INODES + 1);
    while (ino != 0 && ino <= INODES && !named[ino]) {
        named[ino] = 1;
        ino = rd32(slot_of(v, ino) + I_DTIME);
    }
    for (i = 0; i < 2 * PER; i++) {
        ino = rd32(v + orphan_blocks[i / PER] * SIZE + i % PER * 4);
        if (ino != 0 && ino <= INODES) {
            named[ino] = 1;
        }
    }
}

/** The numbers in the two blocks of the orphan file of `v` that are not 0. */
static uint32_t entries_of(const uint8_t *v)
{
    uint32_t i, n = 0;

    for (i = 0; i < 2 * PER; i++) {
        n += rd32(v + orphan_blocks[i / PER] * SIZE + i % PER * 4) != 0;
    }
    return n;
}

/** Judge the inodes of `after`, which was `before` until its orphans were
 * ended. */
static void inodes_judge(uint8_t *before, uint8_t *after)
{
    uint8_t named[INODES + 1];
    uint32_t ino;

    names_of(before, named);
    for (ino = 1; ino <= INODES; ino++) {
        const uint8_t *old = slot_of(before, ino), *now = slot_of(after, ino);

        if (memcmp(old, now, 128) == 0) {
            continue;
        }
        if (!named[ino]) {
            broken("an inode changed that nothing named");
        }
        if (!(before[INODE_MAP + (ino - 1) / 8] >> ((ino - 1) % 8) & 1)) {
            broken("an inode changed that is free");
        }
        if (ino < FILE_INO || ino == rd32(before + SB + S_JOURNAL) ||
            (!listing && ino == rd32(before + SB + S_ORPHAN_FILE))) {
            broken("an inode changed that is no file's");
        }
        if (rd16(old + I_LINKS) != 0 &&
            (rd16(old) != rd16(now) || rd16(old + I_LINKS) != rd16(now + I_LINKS) ||
             rd32(old + I_SIZE) != rd32(now + I_SIZE))) {
            broken("a file with a link lost its mode, its links or its size");
        }
    }
}

static struct vfs_mount volume;

/** Mount the volume `v` as its journal has left it and read its orphans, and
 * with `end` end them. The checksums of the orphan file are judged with `sums`.
 * What the call answered, or 1 when the volume did not mount. */
static int volume_mount(const uint8_t *v, int sums, int end)
{
    int rc;

    memcpy(fs_image, v, BYTES);
    wr16(fs_image + SB + S_STATE, 1); /* a journal's volume is not checked */
    fs_image_bytes = BYTES;
    fs_dev.sector_size = 512;
    fs_dev.sector_count = BYTES / 512;
    (void)bcache_invalidate(&fs_dev);
    memset(&volume, 0, sizeof(volume));
    memset(&tx, 0, sizeof(tx));
    handles = 0;
    volume.type = &vfs_ext4_type;
    volume.dev = &fs_dev;
    volume.ns.holder = -1;
    if (vfs_ext4_type.mount(&volume, &fs_dev, 0, "errors=continue") != 0) {
        return 1;
    }
    em = volume.priv;
    em->mode = EXT2_MODE_RW; /* which blocks of 1 KiB are not without a journal */
    volume.flags &= ~VFS_MS_RDONLY;
    em->state |= rd16(v + SB + S_STATE) & EXT2_ERROR_FS;
    if (sums) {
        ext2_sums_begin(em, v + SB + S_UUID);
    }
    em->journal = &journal;
    rc = ext2_orphan_open(em);
    if (rc != 0 && rc != -EIO) {
        broken("the orphans are not read, for no damage");
    }
    if (rc == 0 && end) {
        rc = ext2_orphan_end(em);
        if (rc != 0) {
            broken("the end of the orphans fails");
        }
        if (em->orphans.noted != 0 || em->orphans.head != 0) {
            broken("orphans are left in memory");
        }
    }
    return rc;
}

/** Unmount, and leave the volume in `fs_image`. */
static void volume_unmount(void)
{
    ext2_orphan_close(em);
    em->journal = 0;
    (void)vfs_ext2_type.ops->prepare_unmount(&volume);
    vfs_ext2_type.ops->put(&volume, volume.root);
    vfs_ext2_type.ops->unmount(&volume);
    bcache_sync(&fs_dev);
    em = 0;
}

/** End the orphans of the volume `v` and judge it by what it was. Returns
 * whether its orphans were read. */
static int ended(uint8_t *v, int sums)
{
    int rc = volume_mount(v, sums, 1), errors, empty;

    if (rc == 1) {
        broken("the volume does not mount");
    }
    errors = (em->state & EXT2_ERROR_FS) != 0;
    empty = ext2_orphan_file_empty(em);
    if (!harmed && (rc != 0 || errors)) {
        broken("damage is reported on a volume that has none");
    }
    volume_unmount();
    inodes_judge(v, fs_image);
    if (rc == 0 && rd32(fs_image + SB + S_LAST_ORPHAN) != 0) {
        broken("the list has a head");
    }
    if (rc == 0 && !errors && !empty) {
        broken("the orphan file has orphans, and no damage was reported");
    }
    if (rc == 0 && !listing && rd32(v + SB + S_ORPHAN_FILE) == FILE_INO &&
        memcmp(slot_of(v, FILE_INO), slot_of(laid, FILE_INO), 128) == 0 &&
        empty != (entries_of(fs_image) == 0)) {
        broken("the orphan file is not as empty as the mount says");
    }
    return rc == 0;
}

/** Judge that the volume names, beside `entries` old numbers of its orphan
 * file, the orphans the mount has a note of, no more and no fewer. */
static void work_judge(uint32_t entries)
{
    uint32_t ino, n = 0;

    bcache_sync(&fs_dev);
    for (ino = rd32(fs_image + SB + S_LAST_ORPHAN); ino != 0 && ino <= INODES && n <= INODES;
         ino = rd32(slot_of(fs_image, ino) + I_DTIME)) {
        n++;
    }
    if (ino != 0 || n + entries_of(fs_image) != entries + em->orphans.noted) {
        broken("the volume names other orphans than the mount at work");
    }
}

/** Note the file `n` as an orphan, or take its note back, in a handle. */
static void work(struct ext2_node *n, int add, uint32_t entries)
{
    struct ext2_tx t;
    int rc;

    ext2_node_lock(n);
    (void)ext2_tx_begin(em, &t, NOTE_ROOM, 0);
    rc = add ? ext2_orphan_add(em, n) : ext2_orphan_del(em, n);
    if (ext2_inode_store(em, n) != 0 || rc != 0) {
        broken("a file that loads is not noted, or its note not taken back");
    }
    ext2_tx_end(&t);
    ext2_node_unlock(n);
    work_judge(entries);
}

/** Note four files that the input names and take the notes back in the order it
 * says, on the volume `v`, whose orphans were ended. */
static void worked(uint8_t *v, int sums)
{
    struct ext2_node *held[4];
    uint32_t i, k, entries = entries_of(v), order = take();
    int rc;

    if (volume_mount(v, sums, 0) != 0) {
        /* A file that shared a block with the orphan file was cut in it. */
        if (!harmed) {
            broken("the orphans are not read again");
        }
        volume_unmount();
        return;
    }
    for (i = 0; i < 4; i++) {
        held[i] = ext2_node_for(em, FIRST_FILE + take() % FILES, &rc);
        if (held[i]) {
            work(held[i], 1, entries);
        }
    }
    for (i = 0; i < 8; i++) {
        k = i < 4 ? order >> (i * 2) & 3 : i - 4;
        if (held[k]) {
            work(held[k], 0, entries);
        }
    }
    for (k = 0; k < 4; k++) {
        if (held[k]) {
            ext2_put(&volume, held[k]);
        }
    }
    if (em->orphans.noted != 0 || em->orphans.head != 0) {
        broken("a note is left in memory");
    }
    volume_unmount();
    if (rd32(fs_image + SB + S_LAST_ORPHAN) != 0 || entries_of(fs_image) != entries) {
        broken("a note is left on the volume");
    }
}

/** Make the volume the input describes, end its orphans, end them again from
 * the handle where the power went, and note files at work. */
int LLVMFuzzerTestOneInput(const unsigned char *data, unsigned long size)
{
    static uint8_t left[BYTES];
    uint32_t flags, steps, at;

    if (next_block == 0) {
        volume_lay();
    }
    memcpy(given, laid, BYTES);
    in = data;
    in_end = data + size;
    memset(noted, 0, sizeof(noted));
    flags = take();
    at = take();
    harmed = (flags & 3) == 3;
    listing = (flags & 4) != 0;
    if (listing) {
        wr32(given + SB + S_COMPAT, 0);
    }
    for (steps = 0; steps < 200 && in < in_end; steps++) {
        step();
    }
    if (!(flags & 2)) {
        seal();
    }
    stop_at = at;
    memcpy(stopped, given, BYTES);
    if (!ended(given, flags & 1)) {
        return 0;
    }
    memcpy(left, fs_image, BYTES);
    stop_at = 0;
    if (at != 0) {
        (void)ended(stopped, flags & 1);
    }
    in = data;
    in_end = data + (size < 7 ? size : 7);
    worked(left, flags & 1);
    return 0;
}
