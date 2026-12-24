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
 * A volume that mounts is worked on, remounted both ways and unmounted, as the
 * input's last bytes say, on a disk that may fail one write. The rules:
 *
 * - A mount that may not write, by its type, `noload` or the device, writes
 *   nothing.
 * - A volume that no step changed mounts, and every call on it succeeds; the
 *   transaction in its log is replayed.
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
 * fuzz-deps: rach2/sys/fs/ext2_admit.c rach2/sys/fs/ext2_inode.c
 * fuzz-deps: rach2/sys/fs/ext2_map.c rach2/sys/fs/ext2_meta.c
 * fuzz-deps: rach2/sys/fs/ext2_names.c rach2/sys/fs/ext2_order.c
 * fuzz-deps: rach2/sys/fs/ext2_path.c rach2/sys/fs/ext2_super.c
 * fuzz-deps: rach2/sys/fs/ext2_journal.c rach2/sys/fs/ext2_tx.c
 * fuzz-deps: rach2/sys/fs/ext2_sync.c rach2/sys/fs/ext2_xattr_ops.c
 * fuzz-deps: rach2/sys/fs/ext2_orphan.c rach2/sys/fs/crc32c.c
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
 */
#include "../../rach2/sys/block/disk.h"
#include "../../rach2/sys/fs/ext2.h"
#include "../../rach2/sys/fs/ext2_internal.h"
#include "ext2_common.h"
#include "fuzz.h"
#include "work_one.h"

extern int printf(const char *format, ...);
extern int fflush(void *f);
extern void abort(void);
extern int memcmp(const void *a, const void *b, unsigned long n);
extern void *memcpy(void *to, const void *from, unsigned long n);
extern void *memset(void *p, int c, unsigned long n);

extern struct disk disks_one; /* compat/disks_one.c */

#define SIZE   1024u
#define BLOCKS 1200u
#define BYTES  (BLOCKS * SIZE)

/* The volume's blocks and inodes. */
#define SB          (1 * SIZE)
#define GROUP       (2 * SIZE)
#define BLOCK_MAP   (3 * SIZE)
#define INODE_MAP   (4 * SIZE)
#define TABLE       (5 * SIZE)
#define FIRST_DATA  21u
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
#define S_JOURNAL     224
#define S_ORPHAN_FILE 640
#define I_SIZE        4
#define I_LINKS       26
#define I_BLOCK       40
#define J_START       28

/* The volume as laid out, once; as the input has made it; and at the write the
 * input names. */
static uint8_t laid[BYTES], given[BYTES], stopped[BYTES];
static uint32_t next_block, log_at, log_index[4]; /* the journal's first block and its pointers' */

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

/** The slot of inode `ino`, inside the count, in the volume `v`. */
static uint8_t *slot_of(uint8_t *v, uint32_t ino)
{
    return v + TABLE + (ino - 1) * 256;
}

/* ---- the volume ---- */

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
    wr16(slot + 128, 32);
    return slot;
}

/** Put the name of `len` bytes for `ino` in the root's block at `at`, in a
 * record of `room` bytes. Where the next one goes. */
static uint32_t name_lay(uint32_t at, uint32_t ino, const char *name, uint32_t len, uint32_t room,
                         int kind)
{
    wr32(laid + at, ino);
    wr16(laid + at + 4, room);
    laid[at + 6] = (uint8_t)len;
    laid[at + 7] = (uint8_t)kind;
    memcpy(laid + at + 8, name, len);
    return at + room;
}

/** Lay out the journal, 1024 blocks in a row, whose log is empty. */
static void journal_lay(void)
{
    uint8_t *slot = inode_lay(JOURNAL_INO, 0100600, 1, LOG_BLOCKS * SIZE, LOG_BLOCKS + 5), *j;
    uint32_t i, k;

    log_at = next_block;
    for (i = 0; i < LOG_BLOCKS; i++) {
        k = block_take();
        if (i < 12) {
            wr32(slot + I_BLOCK + 4 * i, k);
            continue;
        }
        if (i == 12) {
            log_index[0] = BLOCKS - 5;
            wr32(slot + I_BLOCK + 48, log_index[0]);
            wr32(slot + I_BLOCK + 52, BLOCKS - 4);
            for (k = 0; k < 3; k++) {
                log_index[k + 1] = BLOCKS - 3 + k;
                wr32(laid + (BLOCKS - 4) * SIZE + 4 * k, BLOCKS - 3 + k);
            }
        }
        wr32(laid + log_index[(i - 12) / 256] * SIZE + (i - 12) % 256 * 4, log_at + i);
    }
    j = laid + log_at * SIZE;
    wr32be(j, 0xC03B3998u);
    wr32be(j + 4, 4);
    wr32be(j + 12, SIZE);
    wr32be(j + 16, LOG_BLOCKS);
    wr32be(j + 20, 1);
    wr32be(j + 24, 5);
    wr32be(j + 64, 1);
    for (i = BLOCKS - 6; i < SIZE * 8; i++) {
        laid[BLOCK_MAP + i / 8] |= (uint8_t)(1u << (i % 8));
    }
}

/** Lay out the volume, whole and unmounted, with an orphan file that no feature
 * names yet. */
static void volume_lay(void)
{
    static const char *const names[FILES] = {"f0", "f1", "f2", "f3"};
    uint8_t *sb = laid + SB, *slot;
    uint32_t i, at, orphans, spare;

    for (next_block = 1; next_block < FIRST_DATA;) {
        (void)block_take();
    }
    for (i = 1; i < ORPHAN_INO; i++) {
        laid[INODE_MAP + (i - 1) / 8] |= (uint8_t)(1u << ((i - 1) % 8));
    }
    slot = inode_lay(ROOT_INO, 0040755, 2, SIZE, 1);
    wr32(slot + I_BLOCK, at = block_take());
    at = name_lay(at * SIZE, ROOT_INO, ".", 1, 12, 2);
    at = name_lay(at, ROOT_INO, "..", 2, 12, 2);
    for (i = 0; i < FILES; i++) {
        at = name_lay(at, FIRST_FILE + i, names[i], 2, i + 1 < FILES ? 12 : SIZE - 60, 1);
        slot = inode_lay(FIRST_FILE + i, 0100644, 1, 2 * SIZE - 100 * i, 2);
        wr32(slot + I_BLOCK, block_take());
        wr32(slot + I_BLOCK + 4, block_take());
        memset(laid + rd32(slot + I_BLOCK) * SIZE, 'a' + (int)i, 2 * SIZE);
    }
    slot = inode_lay(ORPHAN_INO, 0100600, 1, SIZE, 1);
    wr32(slot + I_BLOCK, orphans = block_take());
    wr32(laid + orphans * SIZE + SIZE - 8, 0x0b10ca04);
    journal_lay();
    spare = BLOCKS - 5 - next_block;
    for (i = INODES; i < SIZE * 8; i++) {
        laid[INODE_MAP + i / 8] |= (uint8_t)(1u << (i % 8));
    }
    wr32(sb, INODES);
    wr32(sb + 4, BLOCKS);
    wr32(sb + 12, spare);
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
    wr32(sb + 84, ORPHAN_INO);
    wr16(sb + 88, 256);
    wr32(sb + S_COMPAT, 4);
    wr32(sb + S_INCOMPAT, 2);
    wr32(sb + 100, 1);
    memset(sb + 104, 0x3C, 16);
    wr32(sb + S_JOURNAL, JOURNAL_INO);
    wr32(laid + GROUP, 3);
    wr32(laid + GROUP + 4, 4);
    wr32(laid + GROUP + 8, 5);
    wr16(laid + GROUP + 12, spare);
    wr16(laid + GROUP + 14, INODES - FIRST_FILE - FILES + 1);
    wr16(laid + GROUP + 16, 1);
}

/** Put a transaction in the log of `given`: a descriptor, copies of the first
 * blocks of metadata as they are, and a commit. */
static void log_lay(void)
{
    static const uint32_t copied[LOG_COPIES] = {SB / SIZE, GROUP / SIZE, BLOCK_MAP / SIZE,
                                                TABLE / SIZE};
    uint8_t *log = given + log_at * SIZE, *tag = log + SIZE + 12;
    uint32_t i;

    wr32(given + SB + S_INCOMPAT, 6); /* needs_recovery */
    wr32be(log + J_START, 1);
    wr32be(log + SIZE, 0xC03B3998u);
    wr32be(log + SIZE + 4, 1);
    wr32be(log + SIZE + 8, 5);
    for (i = 0; i < LOG_COPIES; i++) {
        wr32be(tag, copied[i]);
        wr32be(tag + 4, (i ? 2u : 0u) | (i + 1 == LOG_COPIES ? 8u : 0u));
        tag += i ? 8 : 24; /* the first has the journal's UUID behind it */
        memcpy(log + (2 + i) * SIZE, given + copied[i] * SIZE, SIZE);
    }
    wr32be(log + (2 + LOG_COPIES) * SIZE, 0xC03B3998u);
    wr32be(log + (2 + LOG_COPIES) * SIZE + 4, 2);
    wr32be(log + (2 + LOG_COPIES) * SIZE + 8, 5);
}

/* ---- the input's steps ---- */

/** Make one change to the volume `given`, as the input says. */
static void step(void)
{
    /* What the mount goes by: the counts, the sizes, the state, the features,
     * the journal's inode, the orphans, and the options kept on the disk. */
    static const uint16_t fields[] = {0,  4,  20, 24, 28,  32,  36,  40,  56,  60,  76,
                                      84, 88, 92, 96, 100, 224, 228, 232, 256, 348, S_ORPHAN_FILE};
    uint32_t op = take(), at, log = log_at * SIZE;

    harmed = 1;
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
        at = GROUP + take() % 16 * 2;
        wr16(given + at, number());
        break;
    case 4: /* any word of an inode, the journal's half of the time */
        at = op / 9 % 2 ? JOURNAL_INO : take() % INODES + 1;
        at = TABLE + (at - 1) * 256 + take() % 64 * 4;
        wr32(given + at, number());
        break;
    case 5: /* one of the journal's pointers */
        at = log_index[op / 9 % 4] * SIZE + take() * 4;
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
        memcpy(stopped, fs_image, BYTES);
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
        memcpy(fs_image, v, BYTES);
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
    const uint8_t *log = fs_image + log_at * SIZE;

    if (rd32(fs_image + SB + S_INCOMPAT) & 4) {
        broken("needs_recovery is set after an unmount");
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
 * of its `steps` steps. */
static void volume_make(uint32_t how, uint32_t steps)
{
    if (next_block == 0) {
        volume_lay();
        bcache_set_limit(4096); /* room for a journal */
    }
    memcpy(given, laid, BYTES);
    if (how & M_ORPHANS) {
        wr32(given + SB + S_COMPAT, 0x1004);
        wr32(given + SB + S_ORPHAN_FILE, ORPHAN_INO);
    }
    if (how & M_PLAIN) {
        wr32(given + SB + S_COMPAT, rd32(given + SB + S_COMPAT) & ~4u);
    } else if (how & M_LOG) {
        log_lay();
    }
    for (; steps > 0 && in < in_end; steps--) {
        step();
    }
    memcpy(stopped, given, BYTES);
}

/** Whether Linux mounts a volume that no step changed as `how` says: ext3 has a
 * journal, ext2 replays none, `noload` leaves none to replay behind a mount
 * that writes, and a device that takes no write replays none. */
static int mounts(uint32_t how)
{
    const struct vfs_type *type = types[how & M_TYPE];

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

/** Whether a mount as `how` says may write nothing, the replay included. */
static int writes_nothing(uint32_t how)
{
    return (how & (M_NOLOAD | M_DEVICE)) != 0 ||
           (types[how & M_TYPE] == &vfs_ext2_type && (rd32(given + SB + S_COMPAT) & 4));
}

/** Work on the volume that `how` has mounted, unmount it and judge it; `silent`
 * when the mount may write nothing. */
static void mounted_work(uint32_t how, int silent)
{
    int rc, writable = !silent && !(how & (M_RO | M_PLAIN));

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
    volume_make(how, more >> 2);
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
