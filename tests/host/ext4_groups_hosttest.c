/*
 * ext4_groups_hosttest.c: the first use of a group, and the checksums of the
 * bitmaps, by the allocators of the ext2 driver on ext4 volumes
 * (rach2/sys/fs/ext2_alloc.c, ext4_csum.c), which the host's mke2fs makes.
 *
 * host-tools: mke2fs e2fsck
 * host-deps: tests/host/compat/command_host.c tests/host/compat/fixdir_host.c
 * host-deps: tests/host/compat/ext2_volume_host.c
 * host-deps: tools/etude/capture.c tools/etude/posix/exec.c
 * host-deps: tools/etude/posix/keeper.c tools/etude/posix/process.c
 * host-cflags: -I tools/etude/include
 * host-deps: rach2/sys/fs/ext2xattr.c rach2/sys/fs/posixacl.c
 * host-deps: rach2/sys/fs/ext2_alloc.c rach2/sys/fs/ext2_batch.c
 * host-deps: rach2/sys/fs/ext2_check.c rach2/sys/fs/ext2_dir.c
 * host-deps: rach2/sys/fs/ext2_file.c rach2/sys/fs/ext2_acl.c
 * host-deps: rach2/sys/fs/ext2_fresh.c
 * host-deps: rach2/sys/fs/ext2_seek.c
 * host-deps: rach2/sys/fs/ext2_admit.c rach2/sys/fs/ext2_inode.c
 * host-deps: rach2/sys/fs/ext2_map.c rach2/sys/fs/ext2_meta.c
 * host-deps: rach2/sys/fs/ext2_names.c rach2/sys/fs/ext2_order.c
 * host-deps: rach2/sys/fs/ext2_path.c rach2/sys/fs/ext2_super.c
 * host-deps: rach2/sys/fs/ext2_journal.c rach2/sys/fs/jbd2_recover.c
 * host-deps: rach2/sys/fs/ext2_xattr_ops.c
 * host-deps: tests/host/compat/disks_one.c tests/host/compat/work_one.c
 * host-deps: rach2/sys/fs/ext2_sync.c
 * host-deps: rach2/sys/fs/ext2_orphan.c rach2/sys/fs/crc32c.c
 * host-deps: rach2/sys/fs/ext2_refused.c
 * host-deps: rach2/sys/fs/ext4_extents.c rach2/sys/fs/ext4_htree.c
 * host-deps: rach2/sys/fs/ext4_hash.c rach2/sys/fs/ext4_csum.c
 * host-deps: rach2/sys/fs/ext2.c rach2/sys/fs/bcache.c rach2/sys/fs/fatcommon.c
 * host-deps: rach2/sys/block/chain.c rach2/sys/fs/sleeplock.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/ids_root.c tests/host/compat/walkseq_host.c
 * host-deps: tests/host/compat/buffer_kernel.c
 * host-deps: tests/host/compat/blockmax_host.c
 * host-deps: tests/host/compat/pressure_host.c tests/host/compat/atomic_host.c
 * host-deps: tests/host/compat/frames_host.c tests/host/compat/mutex_none.c
 * host-deps: tests/host/compat/kirq_on.c tests/host/compat/kirq_none.c
 * host-deps: tests/host/compat/fsize_none.c tests/host/compat/spin_none.c
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/rcu_none.c
 * host-deps: tests/host/compat/dcache_none.c tests/host/compat/psi_none.c
 * host-deps: tests/host/compat/jbd2_abort_host.c
 * host-deps: tests/host/compat/filemap_none.c
 * host-deps: tests/host/compat/filecache_none.c
 * host-deps: rach2/sys/mm/kmap.c tests/host/compat/kmap_host.c
 *
 * Each volume has small groups, most of which mke2fs has only marked as never
 * used, and the test fills all that such a mark says nothing of, the bitmaps
 * and the slots of the inode tables, with bytes that would be damage. The
 * journal is the model of ext2_volume_host.h.
 *
 * fill: files are made until neither an inode nor a block is left, and removed,
 * on volumes of each form; e2fsck judges them on the way.
 *
 * marks: a file takes its own group alone.
 *
 * Volumes with `uninit_bg`, the older checksum of the descriptors alone, are
 * among them.
 *
 * damage: a bitmap with a bad checksum and a descriptor that contradicts it;
 * the driver must say so once and go to another group.
 *
 * failures: the first file of a group is made while one allocation, one read or
 * one leave of the journal fails, each in turn.
 *
 * runs: the allocator asked for runs of blocks and given them back, by itself:
 * around a group's tables, up to its edge, beside blocks held back until a
 * commit, where the volume has few to spare, and where it contradicts itself.
 *
 * Each group runs alone with --NAME-only. The test includes no hosted header,
 * as ext2_hosttest.c does not.
 */
#include "ext2_volume_host.h"
#include "command_host.h"
#include "fixdir_host.h"

/* ---- the volumes ---- */

/* What mke2fs makes, with the tables of each group sixteen blocks further on in
 * it than in the one before, where `flex_bg` does not move them: the block
 * size, the features beside FEATURES, the blocks of a group, the groups of a
 * flexible one, or 0, and the inodes. */
struct shape {
    const char *name;
    int block;
    const char *features;
    int group, flex, inodes;
};

#define FEATURES "none,has_journal,ext_attr,filetype,sparse_super,large_file,extent,extra_isize"
#define SUMS     ",metadata_csum"
#define OLDER    ",uninit_bg" /* only the descriptors have sums, by a CRC-16 */

static const struct shape shapes[] = {
    {"4K", 4096, SUMS, 512, 0, 256},
    {"4K, 64 bits", 4096, SUMS ",64bit", 512, 0, 256},
    {"4K, flexible", 4096, SUMS ",64bit,flex_bg,resize_inode", 512, 4, 256},
    {"4K, a seed", 4096, SUMS ",metadata_csum_seed,flex_bg,orphan_file", 1024, 8, 256},
    {"4K, flexible, no sums", 4096, ",flex_bg", 512, 4, 256},
    {"2K, flexible", 2048, SUMS ",64bit,flex_bg", 1024, 4, 256},
    {"1K", 1024, SUMS, 1024, 0, 256},
    {"1K, flexible", 1024, SUMS ",64bit,flex_bg,resize_inode", 1024, 4, 256},
    {"4K, older sums", 4096, OLDER, 512, 0, 256},
    {"4K, older sums, flexible", 4096, OLDER ",flex_bg,resize_inode,huge_file", 512, 4, 256},
    {"1K, older sums, 64 bits", 1024, OLDER ",64bit", 1024, 0, 256},
};
#define SHAPES ((int)(sizeof(shapes) / sizeof(shapes[0])))

/** The shape called `name`. */
static const struct shape *shape_named(const char *name)
{
    int i;

    for (i = 0; i < SHAPES - 1 && strcmp(shapes[i].name, name) != 0; i++) {
    }
    return &shapes[i];
}

#define OLD 0xA5 /* what the disk held before, wherever nobody has written */

/* The marks of a group in its descriptor. */
#define NO_INODES 1u
#define NO_BLOCKS 2u

/** Store the 16 bits `v` at `p`. */
static void wr16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

/** The bytes of a group's descriptor on the volume `v`. */
static uint32_t v_desc_bytes(const uint8_t *v)
{
    return rd32(v + SB + 96) & 0x80 ? rd16(v + SB + 254) : 32;
}

/** The descriptor of group `g` of `v`. */
static uint8_t *v_desc(uint8_t *v, uint32_t g)
{
    return v + (unsigned long)(rd32(v + SB + 20) + 1) * v_block(v) + g * v_desc_bytes(v);
}

/** The groups of `v`. */
static uint32_t v_groups(const uint8_t *v)
{
    uint32_t per = rd32(v + SB + 32);

    return (rd32(v + SB + 4) - rd32(v + SB + 20) + per - 1) / per;
}

/** The block that the 32 bits at byte `which` of group `g`'s descriptor name:
 * its block bitmap at 0, its inode bitmap at 4 and its inode table at 8. */
static uint8_t *v_table(uint8_t *v, uint32_t g, int which)
{
    return v + (unsigned long)rd32(v_desc(v, g) + which) * v_block(v);
}

/** The seed of the checksums of `v`. */
static uint32_t v_seed(const uint8_t *v)
{
    return rd32(v + SB + 96) & 0x2000 ? rd32(v + SB + 624) : slow_crc(~0u, v + SB + 104, 16);
}

/** Whether the descriptors of `v` have checksums, and the marks a meaning. */
static int v_summed(const uint8_t *v)
{
    return (rd32(v + SB + 100) & (EXT2_RO_METADATA_CSUM | EXT2_RO_UNINIT_BG)) != 0;
}

/** Make the checksum of group `g`'s descriptor right in `v`, and with `bitmaps`
 * those of its bitmaps in it, which only `metadata_csum` has. */
static void v_seal(uint8_t *v, uint32_t g, int bitmaps)
{
    static const uint8_t none[2];
    uint32_t bytes = v_desc_bytes(v), sum, i;
    uint8_t *gd = v_desc(v, g), number[4];

    if (!(rd32(v + SB + 100) & EXT2_RO_METADATA_CSUM)) {
        wr16(gd + 30, slow_desc_crc16(v, g, gd, bytes));
        return;
    }
    for (i = 0; bitmaps && i < 2; i++) {
        sum = slow_crc(v_seed(v), v_table(v, g, (int)i * 4), rd32(v + SB + 32 + i * 8) / 8);
        wr16(gd + 24 + i * 2, sum);
        if (bytes >= 64) {
            wr16(gd + 56 + i * 2, sum >> 16);
        }
    }
    wr32(number, g);
    sum = slow_crc(slow_crc(slow_crc(v_seed(v), number, 4), gd, 30), none, 2);
    wr16(gd + 30, slow_crc(sum, gd + 32, bytes - 32));
}

/** Fill in `v` the bitmaps that were never written, and the blocks of the inode
 * tables behind the inodes used, with OLD. The groups with a mark. */
static int v_spoil(uint8_t *v)
{
    uint32_t bs = v_block(v), ipg = rd32(v + SB + 40), per = bs / 256, g, used, at;
    int marked = 0;

    if (!v_summed(v)) {
        return 0;
    }
    for (g = 0; g < v_groups(v); g++) {
        const uint8_t *gd = v_desc(v, g);

        if (rd16(gd + 18) & NO_BLOCKS) {
            memset(v_table(v, g, 0), OLD, bs);
        }
        if (rd16(gd + 18) & NO_INODES) {
            memset(v_table(v, g, 4), OLD, bs);
        }
        used = rd16(gd + 18) & NO_INODES ? 0 : ipg - rd16(gd + 28);
        at = (used + per - 1) / per;
        memset(v_table(v, g, 8) + (unsigned long)at * bs, OLD, (ipg / per - at) * bs);
        marked += (rd16(gd + 18) & 3) != 0;
    }
    return marked;
}

/** A volume of the shape `s` in new memory, which becomes the size of the
 * disk. */
static uint8_t *made(const struct shape *s)
{
    const char *path = fix_path("made.img");
    char bs[16], per[16], flex[16], inodes[16], features[256], out[2048];
    const char *argv[] = {host_tool_path("mke2fs"),
                          "-qF",
                          "-text4",
                          "-I256",
                          "-Jsize=4",
                          "-Elazy_itable_init=1,root_owner=0:0,stride=16",
                          "-b",
                          bs,
                          "-g",
                          per,
                          s->flex ? flex : "-q",
                          "-N",
                          inodes,
                          "-O",
                          features,
                          path,
                          s->block == 4096 ? "32M" : "16M",
                          0};
    uint8_t *v;

    snprintf(bs, sizeof(bs), "%d", s->block);
    snprintf(per, sizeof(per), "%d", s->group);
    snprintf(flex, sizeof(flex), "-G%d", s->flex);
    snprintf(inodes, sizeof(inodes), "%d", s->inodes);
    snprintf(features, sizeof(features), FEATURES "%s", s->features);
    remove(path);
    if (host_command(argv, 0, 0, out, sizeof(out)) != 0) {
        printf("ext4_groups_hosttest: mke2fs failed for %s: %s\n", s->name, out);
        exit(1);
    }
    v = file_read(path, &disk_bytes);
    free(disk);
    disk = memory(disk_bytes);
    dev.sector_count = disk_bytes / 512;
    return v;
}

/* ---- the files ---- */

static uint8_t bytes[1 << 20];

/** Make file `i` in the root with `size` bytes, or open it: 0 with its bytes
 * written, or the error of the call that failed. */
static int file_make(int i, uint32_t size)
{
    char name[16];
    void *n = 0, *h = 0;
    int32_t rc;

    snprintf(name, sizeof(name), "f%d", i);
    OPS->lock_node(&mnt, mnt.root);
    rc = OPS->create(&mnt, mnt.root, name, 0644, &n);
    OPS->unlock_node(&mnt, mnt.root);
    if (rc != 0) {
        return rc;
    }
    if (size != 0) {
        rc = OPS->open(&mnt, n, 0, &h);
        if (rc == 0) {
            rc = OPS->write(&mnt, h, bytes, size, 0);
            rc = rc < 0 ? rc : rc == (int32_t)size ? 0 : -ENOSPC;
            OPS->release(&mnt, h);
        }
    }
    ext2_put(&mnt, n);
    return rc;
}

/** Remove file `i`. */
static int file_remove(int i)
{
    char name[16];
    void *n = 0;
    int rc;

    snprintf(name, sizeof(name), "f%d", i);
    OPS->lock_node(&mnt, mnt.root);
    rc = OPS->lookup(&mnt, mnt.root, name, &n);
    if (rc == 0) {
        rc = OPS->unlink(&mnt, mnt.root, name);
    }
    OPS->unlock_node(&mnt, mnt.root);
    if (n) {
        ext2_put(&mnt, n);
    }
    return rc;
}

/** The groups of the mounted volume with one of the marks `bits`. */
static uint32_t marked(uint32_t bits)
{
    uint32_t g, n = 0;

    for (g = 0; ext4_groups_summed(&em->csum) && g < em->groups; g++) {
        n += (ext2_le16(ext2_gd(em, g) + EXT2_GD_FLAGS) & bits) != 0;
    }
    return n;
}

/** Unmount, judge the volume by e2fsck, and mount it again. */
static void judged(const char *what, const char *when)
{
    char text[96];
    uint8_t *v;

    snprintf(text, sizeof(text), "%s, %s", what, when);
    check(!(em->state & EXT2_ERROR_FS), "%s: damage was reported: %.160s", text, records);
    check(tx_short == 0 && tx_none == 0, "%s: %d handles too small, %d changes in none", text,
          tx_short, tx_none);
    volume_unmount();
    (void)sound(disk, text);
    v = memory(disk_bytes);
    memcpy(v, disk, disk_bytes);
    (void)volume_mount(v, 1);
    free(v);
}

/* ---- fill ---- */

/** Files on a volume of the shape `s` until no inode is left, then one that
 * takes the blocks that are, then none of them. */
static void fill_row(const struct shape *s)
{
    uint8_t *v = made(s);
    int spoilt = v_spoil(v), files = 0, i, rc = 0;
    uint32_t left;

    check((spoilt > 2) == v_summed(v), "%s: %d groups marked", s->name, spoilt);
    (void)sound(v, s->name);
    (void)volume_mount(v, 1);
    while (rc == 0) {
        rc = file_make(files, files % 3 == 0 ? 0 : (uint32_t)(files % 9) * 1000);
        files += rc == 0;
        if (files == 1 || files == 20 || files == 100) {
            judged(s->name, "with some files");
        }
    }
    check(rc == -ENOSPC && ext2_free_inodes(em) == 0, "%s: file %d: %d, %u inodes free", s->name,
          files, rc, (unsigned)ext2_free_inodes(em));
    judged(s->name, "with no inode free");
    for (i = 0; i < files && i < 40; i++) {
        check(file_remove(i) == 0, "%s: file %d is not removed", s->name, i);
    }
    for (i = 0, rc = 0; rc == 0 && i < 40; i++) {
        rc = file_make(i, sizeof(bytes));
    }
    check(rc == -ENOSPC, "%s: a file more: %d", s->name, rc);
    check(marked(NO_INODES | NO_BLOCKS) == 0, "%s: %u groups of a full volume have a mark", s->name,
          marked(NO_INODES | NO_BLOCKS));
    judged(s->name, "with no block free");
    left = (uint32_t)ext2_free_blocks(em);
    for (i = 0; i < files; i++) {
        rc = file_remove(i);
        check(rc == 0 || (rc == -ENOENT && i < 40), "%s: file %d is not removed: %d", s->name, i,
              rc);
    }
    judged(s->name, "empty again");
    printf("%s: %d groups marked, %d files, %u blocks free of a full volume\n", s->name, spoilt,
           files, left);
    volume_unmount();
    free(v);
}

/** A volume of every shape. */
static void fill_rows(void)
{
    int i;

    for (i = 0; i < SHAPES; i++) {
        fill_row(&shapes[i]);
    }
}

/* ---- marks ---- */

/** Make empty files, from file `i` on, until group `g`, where the driver makes
 * them, has no inode left: the number of the next file. */
static int group_fill(uint32_t g, int i)
{
    while (ext2_gd_count(ext2_gd(em, g), EXT2_GD_FREE_INODES) != 0 && i < 1000) {
        check(file_make(i++, 0) == 0, "a file of group %u was not made", (unsigned)g);
    }
    return i;
}

/** The first file `i` of group `g`, whose table has bytes that nobody wrote:
 * the group and no other loses its marks, one block of its table is zeroed, and
 * the descriptor says how far the table is used. */
static void first_file(const struct shape *s, uint32_t g, int i)
{
    uint32_t inodes = marked(NO_INODES), blocks = marked(NO_BLOCKS), bs = em->block_size, at;
    uint32_t flags = ext2_le16(ext2_gd(em, g) + EXT2_GD_FLAGS), old = 0;
    const uint8_t *slots;

    check(flags & NO_INODES, "%s: group %u has no mark", s->name, (unsigned)g);
    check(file_make(i, 0) == 0, "%s: no first file in group %u", s->name, (unsigned)g);
    check((ext2_le16(ext2_gd(em, g) + EXT2_GD_FLAGS) & (NO_INODES | NO_BLOCKS)) == 0,
          "%s: group %u keeps a mark", s->name, (unsigned)g);
    check(marked(NO_INODES) == inodes - 1 &&
              marked(NO_BLOCKS) == blocks - ((flags & NO_BLOCKS) != 0),
          "%s: another group than %u lost its mark", s->name, (unsigned)g);
    check(ext2_gd_count(ext2_gd(em, g), EXT2_GD_UNUSED) == em->ipg - 1,
          "%s: %u inodes unused behind the first", s->name,
          (unsigned)ext2_gd_count(ext2_gd(em, g), EXT2_GD_UNUSED));
    judged(s->name, "with the first file of a group");
    slots = v_table(disk, g, 8);
    for (at = 256; at < bs; at++) {
        old += slots[at] != 0;
    }
    check(old == 0, "%s: %u old bytes behind the first inode", s->name, (unsigned)old);
    for (at = bs; at < em->ipg * 256; at++) {
        old += slots[at] == OLD;
    }
    check(old == em->ipg * 256 - bs, "%s: more than a block of the table is written", s->name);
}

/** The first files of the second group and of the third, the first of which
 * mke2fs gave its block bitmap, for the superblock's copy there. */
static void marks_row(const struct shape *s)
{
    uint8_t *v = made(s);
    uint32_t g;
    int i = 0;

    (void)v_spoil(v);
    (void)volume_mount(v, 1);
    check(marked(NO_INODES) > 2 && marked(NO_BLOCKS) > 0, "%s: no marks", s->name);
    for (g = 1; g < 3; g++) {
        i = group_fill(g - 1, i);
        first_file(s, g, i++);
    }
    volume_unmount();
    free(v);
}

/** Files of the first group whose blocks reach into the third, which has its
 * own tables there and no file: only the mark of its blocks goes. */
static void data_row(const struct shape *s)
{
    uint8_t *v = made(s);
    uint32_t inodes, blocks;
    int i;

    (void)v_spoil(v);
    (void)volume_mount(v, 1);
    inodes = marked(NO_INODES);
    blocks = marked(NO_BLOCKS);
    for (i = 0; i < 5; i++) {
        check(file_make(i, sizeof(bytes)) == 0, "%s: no file %d", s->name, i);
    }
    check(marked(NO_INODES) == inodes && marked(NO_BLOCKS) == blocks - 1,
          "%s: %u and %u groups of %u and %u have marks", s->name, (unsigned)marked(NO_INODES),
          (unsigned)marked(NO_BLOCKS), (unsigned)inodes, (unsigned)blocks);
    judged(s->name, "with data in the third group");
    volume_unmount();
    free(v);
}

/** Descriptors of 32 bytes and of 64, and tables in the group and outside. */
static void marks_rows(void)
{
    marks_row(shape_named("4K"));
    marks_row(shape_named("4K, flexible"));
    marks_row(shape_named("1K, flexible"));
    marks_row(shape_named("4K, older sums"));
    marks_row(shape_named("1K, older sums, 64 bits"));
    data_row(shape_named("4K"));
    data_row(shape_named("4K, older sums"));
}

/* ---- damage ---- */

/* What is wrong with the volume's first group, whose descriptor has a right
 * checksum of its own. */
static const struct damage {
    const char *name;
    int which;        /* the bitmap that it spoils, 0 or 4 */
    uint32_t at, bit; /* the byte that changes, from the bitmap on, and its bits */
    int gd;           /* or from the group's descriptor on */
    const char *said;
} damages[] = {
    {"a bit of the block bitmap", 0, 63, 0x80, 0, "block bitmap"},
    {"a bit of the inode bitmap", 4, 1, 0x80, 0, "inode bitmap"},
    {"the block bitmap's sum", 0, 24, 1, 1, "block bitmap"},
    {"its high half", 0, 57, 0x80, 1, "block bitmap"},
    {"the inode bitmap's sum", 4, 27, 1, 1, "inode bitmap"},
    {"its high half", 4, 58, 1, 1, "inode bitmap"},
    {"inodes that nobody used", 4, 28, 0, 1, "is free among those never used"},
};
#define DAMAGES ((int)(sizeof(damages) / sizeof(damages[0])))

/** How often `said` stands in the records. */
static int times(const char *said)
{
    const char *p = records;
    int n = 0;

    while ((p = strstr(p, said)) != 0) {
        p++;
        n++;
    }
    return n;
}

/** The damage `d` in the volume `v`, which has a file in its first group: the
 * driver says so once, takes nothing more there and frees nothing, and goes on
 * in the next group; or with the policy `ro` it allocates no more. */
static void damage_row(const uint8_t *made, const struct damage *d, int ro)
{
    uint8_t *v = memory(disk_bytes), *gd;
    uint64_t blocks, inodes, taken;
    int rc;

    memcpy(v, made, disk_bytes);
    gd = v_desc(v, 0);
    if (d->bit == 0) {
        wr16(gd + d->at, rd32(v + SB + 40) - 1);
    } else {
        (d->gd ? gd : v_table(v, 0, d->which))[d->at] ^= (uint8_t)d->bit;
    }
    v_seal(v, 0, 0);
    (void)volume_mount(v, 1);
    em->errors = ro ? EXT2_ERRORS_RO : EXT2_ERRORS_CONTINUE;
    blocks = ext2_free_blocks(em);
    inodes = ext2_free_inodes(em);
    records[0] = 0;
    em->alloc_hint = em->first_data;
    rc = file_make(500, 100);
    check(rc == (ro ? -EROFS : 0), "%s: a new file: %d: %.120s", d->name, rc, records);
    check(times(d->said) == 1 && (em->state & EXT2_ERROR_FS), "%s: said %d times: %.160s", d->name,
          times(d->said), records);
    check(!ro || d->which == 0 || file_remove(500) == -ENOENT, "%s: an inode was taken", d->name);
    if (!ro) {
        taken = ext2_gd_count(ext2_gd(em, 0), d->which ? EXT2_GD_FREE_INODES : EXT2_GD_FREE_BLOCKS);
        check(taken > 0 && (d->which ? inodes - ext2_free_inodes(em) == taken + 1
                                     : blocks - ext2_free_blocks(em) == taken + 1),
              "%s: the free counts went from %u and %u to %u and %u", d->name, (unsigned)blocks,
              (unsigned)inodes, (unsigned)ext2_free_blocks(em), (unsigned)ext2_free_inodes(em));
        blocks = ext2_free_blocks(em);
        inodes = ext2_free_inodes(em);
        check(file_remove(0) == 0, "%s: a file there is not removed: %.120s", d->name, records);
        check(d->which ? ext2_free_inodes(em) == inodes : ext2_free_blocks(em) == blocks,
              "%s: something there was freed", d->name);
        check(file_make(501, 100) == 0 && times(d->said) == 1, "%s: said again: %.160s", d->name,
              records);
    }
    volume_unmount();
    free(v);
}

/** The free counts of every marked group a little too low, which their first
 * use sets right. */
static void counts_row(const struct shape *s)
{
    uint8_t *v = made(s);
    uint32_t g, blocks, inodes;
    int i, rc;

    (void)v_spoil(v);
    for (g = 0; g < v_groups(v); g++) {
        uint8_t *gd = v_desc(v, g);

        if (rd16(gd + 18) & NO_BLOCKS) {
            wr16(gd + 12, rd16(gd + 12) - (g % 2 ? 1 : 7));
        }
        if (rd16(gd + 18) & NO_INODES) {
            wr16(gd + 14, rd16(gd + 14) - 1);
            wr16(gd + 28, g % 2 ? 0 : 3);
        }
        v_seal(v, g, 0);
    }
    (void)volume_mount(v, 1);
    i = group_fill(0, 0);
    rc = file_make(i++, 100);
    check(rc == 0 && ext2_gd_count(ext2_gd(em, 1), EXT2_GD_UNUSED) == em->ipg - 1,
          "%s, wrong counts: %u inodes unused behind the first", s->name,
          (unsigned)ext2_gd_count(ext2_gd(em, 1), EXT2_GD_UNUSED));
    for (; rc == 0; i++) {
        rc = file_make(i, 100);
    }
    check(rc == -ENOSPC && marked(NO_INODES) == 0, "%s, wrong counts: file %d: %d", s->name, i, rc);
    for (i = 0, rc = 0; i < 40; i++) {
        (void)file_remove(i);
    }
    for (i = 0; rc == 0; i++) {
        rc = file_make(i, sizeof(bytes));
    }
    check(rc == -ENOSPC && marked(NO_BLOCKS) == 0, "%s, wrong counts, full: %d", s->name, rc);
    for (g = 0, blocks = inodes = 0; g < em->groups; g++) {
        blocks += ext2_gd_count(ext2_gd(em, g), EXT2_GD_FREE_BLOCKS);
        inodes += ext2_gd_count(ext2_gd(em, g), EXT2_GD_FREE_INODES);
    }
    check(ext2_free_blocks(em) == blocks && ext2_free_inodes(em) == inodes,
          "%s: the mount counts %u and %u free, its groups %u and %u", s->name,
          (unsigned)ext2_free_blocks(em), (unsigned)ext2_free_inodes(em), (unsigned)blocks,
          (unsigned)inodes);
    judged(s->name, "with counts set right");
    volume_unmount();
    free(v);
}

/** Each damage on descriptors of 64 bytes, and those that 32 bytes can have,
 * with inode tables of four blocks a group. */
static void damage_rows(void)
{
    static const char *const names[] = {"1K", "1K, flexible"};
    uint8_t *v, *with = 0;
    int i, k;

    for (k = 0; k < 2; k++) {
        v = made(shape_named(names[k]));
        (void)v_spoil(v);
        (void)volume_mount(v, 1);
        check(file_make(0, 5000) == 0, "%s: no file", names[k]);
        volume_unmount();
        with = memory(disk_bytes);
        memcpy(with, disk, disk_bytes);
        for (i = 0; i < DAMAGES; i++) {
            if (k == 1 || !damages[i].gd || damages[i].at < 32) {
                damage_row(with, &damages[i], 0);
                damage_row(with, &damages[i], 1);
            }
        }
        free(with);
        free(v);
    }
    counts_row(shape_named("4K, flexible"));
    counts_row(shape_named("1K"));
    counts_row(shape_named("4K, older sums, flexible"));
}

/* ---- failures ---- */

/** The free blocks of the mounted volume by its groups' descriptors. */
static uint64_t groups_free(void)
{
    uint64_t n = 0;
    uint32_t g;

    for (g = 0; g < em->groups; g++) {
        n += ext2_gd_count(ext2_gd(em, g), EXT2_GD_FREE_BLOCKS);
    }
    return n;
}

/** The first file of a group, with one byte or a few, on the volume `v`, while
 * the allocation, the read or the leave number `at` fails, by `kind`, the last
 * for want of memory or of room in the handle: whether there was one of that
 * number. The volume's count must be that of its groups,
 * and the volume sound, and take the file at the second try. */
static int failure_row(const uint8_t *v, const char *name, int kind, long at)
{
    static const char *const kinds[] = {"allocation", "read", "leave", "room"};
    char what[96];
    int rc, met;

    snprintf(what, sizeof(what), "%s, %s %ld fails", name, kinds[kind], at);
    (void)volume_mount(v, 1);
    (void)(kind == 0 ? (heap_left = at) : kind == 1 ? (reads_left = at) : (leaves_left = at));
    leaves_error = kind == 3 ? -ENOSPC : -ENOMEM;
    rc = file_make(700, 5000);
    met = (kind == 0 ? heap_left : kind == 1 ? reads_left : leaves_left) <= 0;
    heap_left = reads_left = leaves_left = -1;
    leaves_error = -ENOMEM;
    check(rc == 0 || rc == -ENOMEM || rc == -EIO || (kind == 3 && rc == -ENOSPC), "%s: %d", what,
          rc);
    check(ext2_free_blocks(em) == groups_free(), "%s: %d blocks free, %d by the groups", what,
          (int)ext2_free_blocks(em), (int)groups_free());
    if (rc != 0) {
        rc = file_make(701, 5000);
        check(rc == 0, "%s: the second try: %d: %.160s", what, rc, records);
    }
    volume_unmount();
    (void)sound(disk, what);
    return met;
}

/** Every failure on a volume of the shape `s` whose first group has no inode
 * left. */
static void failures_shape(const struct shape *s)
{
    uint8_t *v = made(s), *with;
    long at[4];
    int kind;

    (void)v_spoil(v);
    (void)volume_mount(v, 1);
    (void)group_fill(0, 0);
    volume_unmount();
    with = memory(disk_bytes);
    memcpy(with, disk, disk_bytes);
    leaves_new = 1;
    for (kind = 0; kind < 4; kind++) {
        for (at[kind] = 0; failure_row(with, s->name, kind, at[kind]); at[kind]++) {
        }
    }
    leaves_new = 0;
    printf("%s: %ld allocations, %ld reads and %ld leaves failed, %ld for want of room\n", s->name,
           at[0], at[1], at[2], at[3]);
    free(with);
    free(v);
}

/** Blocks as large as the cache's, and four of them in one. */
static void failures_rows(void)
{
    failures_shape(shape_named("4K, 64 bits"));
    failures_shape(shape_named("1K, flexible"));
    failures_shape(shape_named("4K, older sums"));
}

/* ---- runs ---- */

/** Take up to `most` blocks from `hint` on for `what` (EXT2_ALLOC_), in a
 * handle of its own: how many, with the first in `*first`. */
static int run_take(ext2_blk_t hint, int what, uint32_t most, ext2_blk_t *first)
{
    struct ext2_tx t;
    int rc;

    (void)ext2_tx_begin(em, &t, 3, 0);
    rc = ext2_alloc_run(em, hint, what, most, first);
    ext2_tx_end(&t);
    return rc;
}

/** Give back the `count` blocks from `first` on, `how` as in `ext2_block_free`,
 * in a handle of its own: how many the volume counts free more. */
static int run_give(ext2_blk_t first, uint32_t count, int how)
{
    uint64_t had = ext2_free_blocks(em);
    struct ext2_tx t;

    (void)ext2_tx_begin(em, &t, 6, how & EXT2_FREE_META ? count : 0);
    check(ext2_block_free(em, 0, first, count, how) == 0, "a run is not freed: %.120s", records);
    ext2_tx_end(&t);
    return (int)(ext2_free_blocks(em) - had);
}

/** Runs around the tables that the third group of a volume without `flex_bg`
 * has in its middle, and up to its end. */
static void run_edges(void)
{
    ext2_blk_t tables = ext2_gd_place(em, 2, EXT2_BLOCK_BITMAP), end = ext2_group_first(em, 3), b;

    check(run_take(tables - 10, 0, 50, &b) == 10 && b == tables - 10, "a run up to the tables");
    check(ext2_alloc_hint(em) == tables, "the hint is not the block after the run");
    check(run_take(tables, 0, 20, &b) == 20 && b == tables + 2, "a run behind the tables");
    check(run_take(b + 20, EXT2_ALLOC_HERE, 5, &b) == 5 && b == tables + 22, "it goes on");
    check(run_take(tables + 2, EXT2_ALLOC_HERE, 5, &b) == 0, "a run goes on in a taken block");
    check(run_take(tables + 1, EXT2_ALLOC_HERE, 5, &b) == 0, "a run goes on in a table");
    check(run_take(end - 4, 0, 50, &b) == 4 && b == end - 4, "a run up to the group's end");
    records[0] = 0;
    check(run_give(tables - 10, 32, 0) == 30 && times("out of range") == 2,
          "a run with the tables in it is freed: %.200s", records);
    check(run_give(tables + 22, 5, 0) == 5 && run_give(end - 4, 4, 0) == 4, "the rest is freed");
}

/** Blocks freed in a transaction that has not committed are not given out, and
 * end the run before them; a commit gives them back. */
static void run_held(ext2_blk_t at)
{
    ext2_blk_t b;

    tx_holds = 1;
    check(run_take(at, 0, 10, &b) == 10 && b == at && run_give(at, 10, 0) == 10, "ten blocks");
    check(run_take(at - 5, 0, 20, &b) == 5 && b == at - 5, "a run up to blocks held back");
    check(run_take(at, 0, 3, &b) == 3 && b == at + 10, "a run behind blocks held back");
    check(run_give(at - 5, 5, 0) == 5 && run_give(at + 10, 3, 0) == 3 && ext2_held_any(em),
          "nothing is held back");
    (void)ext2_tx_wait(em, 0);
    check(!ext2_held_any(em), "a commit leaves something held back");
    check(run_take(at - 5, 0, 18, &b) == 18 && b == at - 5, "all of them after a commit");
    tx_holds = 0;
    tx_forgot = 0;
    check(run_give(at - 5, 18, EXT2_FREE_META) == 18 && tx_forgot == 18,
          "%d blocks of 18 are forgotten", tx_forgot);
}

/** Blocks that nothing was put into are given out again in the transaction that
 * freed them, and the next search begins there unless others were taken
 * since. */
static void run_unused(ext2_blk_t at)
{
    ext2_blk_t b, c;

    tx_holds = 1;
    tx_forgot = 0;
    check(run_take(at, 0, 10, &b) == 10 && b == at, "ten blocks");
    check(run_give(at + 4, 6, EXT2_FREE_UNUSED) == 6 && !ext2_held_any(em) && tx_forgot == 0,
          "unused blocks are held back");
    check(ext2_alloc_hint(em) == at + 4, "the next search leaves a gap");
    check(run_take(at + 4, 0, 6, &b) == 6 && b == at + 4, "the unused blocks are not given out");
    check(run_take(at + 10, 0, 5, &c) == 5 && c == at + 10, "five behind them");
    check(run_give(at + 4, 6, EXT2_FREE_UNUSED) == 6 && ext2_alloc_hint(em) == at + 15,
          "the next search begins before blocks another has");
    check(run_give(at, 4, 0) == 4 && run_give(c, 5, 0) == 5 && ext2_held_any(em), "the rest");
    (void)ext2_tx_wait(em, 0);
    tx_holds = 0;
}

/** Blocks that an operation took and gives back, which no commit has named, are
 * given out again in the same transaction. */
static void run_unnamed(ext2_blk_t at)
{
    uint64_t had = ext2_free_blocks(em);
    struct ext2_tx t;
    ext2_blk_t b;
    int i;

    tx_holds = 1;
    check(run_take(at, 0, 3, &b) == 3 && b == at, "three blocks");
    (void)ext2_tx_begin(em, &t, 3, 0);
    for (i = 3; i-- > 0;) {
        ext2_block_unwind(em, at + (uint32_t)i);
    }
    ext2_tx_end(&t);
    check(ext2_free_blocks(em) == had && !ext2_held_any(em), "blocks given back are held back");
    check(run_take(at, 0, 3, &b) == 3 && b == at, "blocks given back are not given out");
    check(run_give(at, 3, 0) == 3 && ext2_held_any(em), "blocks of a file are not held back");
    (void)ext2_tx_wait(em, 0);
    tx_holds = 0;
}

/** Blocks freed twice, and a group whose count is lower than its bitmap has. */
static void run_damage(ext2_blk_t at)
{
    uint32_t bit, g = ext2_group_of(em, at, &bit), was;
    ext2_blk_t b;

    check(run_take(at, 0, 10, &b) == 10 && run_give(at + 5, 5, 0) == 5, "half of ten blocks");
    records[0] = 0;
    check(run_give(at, 10, 0) == 5 && times("5 of them free already") == 1 &&
              (em->state & EXT2_ERROR_FS),
          "ten blocks, of which five are free: %.160s", records);
    em->state &= (uint16_t)~EXT2_ERROR_FS;
    was = ext2_gd_count(ext2_gd(em, g), EXT2_GD_FREE_BLOCKS);
    ext2_gd_count_set(ext2_gd(em, g), EXT2_GD_FREE_BLOCKS, 3);
    check(run_take(at, 0, 50, &b) == 3, "more blocks than the group counts free");
    ext2_gd_count_set(ext2_gd(em, g), EXT2_GD_FREE_BLOCKS, ext2_group_blocks(em, g) - 2);
    check(run_give(b, 3, 0) == 2 && times("its free count is wrong") == 1 &&
              ext2_gd_count(ext2_gd(em, g), EXT2_GD_FREE_BLOCKS) == ext2_group_blocks(em, g),
          "a count of free blocks past the group's size: %.160s", records);
    em->state &= (uint16_t)~EXT2_ERROR_FS;
    ext2_gd_count_set(ext2_gd(em, g), EXT2_GD_FREE_BLOCKS, was);
    ext2_count_blocks(em, 1, 0);
}

/** A run is no longer than what the volume's count leaves beside the blocks
 * kept for the nodes of trees, of which a node takes one still. */
static void run_spare(ext2_blk_t at)
{
    uint64_t was = ext2_free_blocks(em);
    ext2_blk_t b, node;

    ext2_count_blocks(em, (int)(ext2_node_spare(em) + 3) - (int)was, 0);
    check(run_take(at, 0, 50, &b) == 3 && b == at, "more blocks than the volume has to spare");
    check(run_take(at, 0, 1, &node) == -ENOSPC, "a block kept for nodes is given to a file");
    check(run_take(at, EXT2_ALLOC_NODE, 1, &node) == 1 && node == at + 3, "a node gets none");
    ext2_count_blocks(em, (int)was - (int)ext2_free_blocks(em) - 4, 0);
    check(run_give(at, 4, 0) == 4 && ext2_free_blocks(em) == was, "the four");
}

/** The blocks of a file with pointers: a run ends at a block that is taken,
 * though it is longer than one step of the map. */
static void run_pointers(ext2_blk_t at)
{
    struct ext2_node *n;
    struct ext2_run run;
    struct ext2_tx t;
    ext2_blk_t b;
    void *made = 0;

    OPS->lock_node(&mnt, mnt.root);
    check(OPS->create(&mnt, mnt.root, "pointers", 0644, &made) == 0, "a file: %.120s", records);
    OPS->unlock_node(&mnt, mnt.root);
    n = made;
    check(run_take(at + 65, 0, 1, &b) == 1 && b == at + 65, "a block in the way");
    ext2_count_blocks(em, 0, at);
    ext2_node_lock(n);
    (void)ext2_tx_begin(em, &t, EXT2_MAP_ROOM + 2, 0);
    n->flags &= ~(uint32_t)EXT4_EXTENTS_FL;
    memset(n->block, 0, sizeof(n->block));
    ext2_node_size_set(n, 76ull * em->block_size);
    check(ext2_map(em, n, 12, 200, EXT2_MAP_TAKE, &run) == 0 && run.phys == at + 1 &&
              run.count == 64,
          "a run of pointers of %u blocks", run.count);
    check(ext2_block_at(em, n, 75, &b) == 0 && b == at + 64, "its last block");
    check(ext2_inode_store(em, n) == 0, "its inode");
    ext2_tx_end(&t);
    ext2_node_unlock(n);
    OPS->put(&mnt, n);
    check(run_give(at + 65, 1, 0) == 1, "the block in the way");
}

/* Pages 8 to 23 of the file of pointers read ahead: how many have ended, and
 * how many of them before the block of pointers was in the cache. */
static uint32_t ahead_ended, ahead_before;

/** Count the `count` pages that end; `arg` is the file's node. */
static void ahead_end(void *arg, uint32_t index, const uintptr_t *frames, uint32_t count,
                      int status)
{
    const struct ext2_node *n = arg;

    (void)index;
    (void)frames;
    check(status == 0, "a page read ahead: %d", status);
    ahead_ended += count;
    ahead_before += bcache_cached(em->dev, n->block[EXT2_NDIR]) ? 0 : count;
}

/** A read ahead starts the pages it has the places of before it waits for the
 * block of pointers that maps the next, in the file `run_pointers` made, on a
 * volume mounted anew. */
static void run_ahead(void)
{
    static uint8_t page[2 * PAGE_SIZE];
    uintptr_t frames[16];
    struct block_frames_done done;
    void *node = 0, *open = 0;
    uint32_t i;
    int rc;

    for (i = 0; i < 16; i++) {
        frames[i] = ((uintptr_t)page + PAGE_SIZE - 1) & ~(uintptr_t)(PAGE_SIZE - 1);
    }
    check(OPS->lookup(&mnt, mnt.root, "pointers", &node) == 0, "the file: %.120s", records);
    check(OPS->open(&mnt, node, 0, &open) == 0, "its open");
    check(!bcache_cached(em->dev, ((struct ext2_node *)node)->block[EXT2_NDIR]),
          "the block of pointers is in the cache of a new mount");
    ahead_ended = ahead_before = 0;
    done.fn = ahead_end;
    done.arg = node;
    done.index = 0;
    rc = OPS->read_frames(&mnt, open, 8, 16, frames, &done);
    check(rc == 16 && ahead_ended == 16 && ahead_before == 4,
          "a read ahead over a block of pointers: %d, %u pages, %u before it", rc, ahead_ended,
          ahead_before);
    OPS->release(&mnt, open);
    OPS->put(&mnt, node);
}

/** The runs of a volume without `flex_bg`, and of one whose third group begins
 * with free blocks: one goes over the group's edge only when it is freed. */
static void runs_rows(void)
{
    uint8_t *v = made(shape_named("4K"));
    ext2_blk_t third, b;
    uint32_t had[2];

    (void)volume_mount(v, 1);
    third = ext2_group_first(em, 2);
    run_edges();
    run_held(third + 200);
    run_unused(third + 200);
    run_unnamed(third + 200);
    run_damage(third + 300);
    run_spare(third + 400);
    run_pointers(third + 100);
    judged("4K", "with runs taken and freed");
    volume_unmount();
    free(v);
    v = disk_copy();
    (void)volume_mount(v, 1);
    run_ahead();
    volume_unmount();
    free(v);

    v = made(shape_named("1K, flexible"));
    (void)volume_mount(v, 1);
    third = ext2_group_first(em, 2);
    had[0] = ext2_gd_count(ext2_gd(em, 1), EXT2_GD_FREE_BLOCKS);
    had[1] = ext2_gd_count(ext2_gd(em, 2), EXT2_GD_FREE_BLOCKS);
    check(run_take(third - 20, 0, 40, &b) == 20 && b == third - 20, "a run up to the third group");
    check(run_take(third, EXT2_ALLOC_HERE, 20, &b) == 0, "a run goes on in the next group");
    check(run_take(third, 0, 20, &b) == 20 && b == third, "a run from the third group on");
    check(run_give(third - 20, 40, 0) == 40 &&
              had[0] == ext2_gd_count(ext2_gd(em, 1), EXT2_GD_FREE_BLOCKS) &&
              had[1] == ext2_gd_count(ext2_gd(em, 2), EXT2_GD_FREE_BLOCKS),
          "both freed at once");
    judged("1K, flexible", "with a run freed over a group's edge");
    volume_unmount();
    free(v);
}

int main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*rows)(void);
    } groups[] = {{"fill", fill_rows},
                  {"marks", marks_rows},
                  {"damage", damage_rows},
                  {"failures", failures_rows},
                  {"runs", runs_rows}};
    char flag[32];
    unsigned i;

    host_command_server();
    setenv("E2FSPROGS_FAKE_TIME", "1000000000", 1);
    for (i = 0; i < sizeof(bytes); i++) {
        bytes[i] = (uint8_t)(i * 7 + i / 251);
    }
    for (i = 0; i < sizeof(groups) / sizeof(groups[0]); i++) {
        snprintf(flag, sizeof(flag), "--%s-only", groups[i].name);
        if (argc < 2 || strcmp(argv[1], flag) == 0) {
            groups[i].rows();
        }
    }
    free(disk);
    if (fails) {
        printf("ext4_groups_hosttest: %d rows failed\n", fails);
        return 1;
    }
    fix_passed();
    printf("ext4_groups_hosttest: pass\n");
    return 0;
}
