/**
 * ext4_csum.c: the checksums of ext4's metadata, one for each kind of block
 * and for the superblock, the group descriptors and the inodes.
 */
#include "ext2_internal.h"
#include "crc32c.h"

/*
 * Each is a CRC-32C, stored little-endian. The superblock's begins at ~0. The
 * others begin at the volume's seed, carried over what names the block, so that
 * one written in another's place is found out: a descriptor's over its group's
 * number, an inode's over its number and its generation, an attribute block's
 * over its place on the volume. A bitmap's begins at the seed alone, and stands
 * in its group's descriptor. The bytes of the sum itself count as zeros. A
 * field with room for 16 bits has the low ones.
 *
 * A volume with `uninit_bg`, which mke2fs gave to ext4 until e2fsprogs 1.43,
 * has a CRC-16 in each descriptor and no other sum: from ~0 over the UUID, the
 * group's number and the descriptor without the sum's own bytes, as Linux's
 * `ext4_group_desc_csum` takes it.
 */
#define SB_CREATOR_OS          72
#define SB_UUID                104
#define SB_CSUM_TYPE           373
#define SB_CSUM_SEED           624
#define SB_CSUM                1020
#define SB_CSUM_CRC32C         1
#define DESC_BLOCK_BITMAP_CSUM 24
#define DESC_INODE_BITMAP_CSUM 26
#define DESC_CSUM              30
#define DESC_HIGH              32
#define INODE_GENERATION       100
#define INODE_CSUM             124
#define INODE_CSUM_HIGH        130
#define ATTR_CSUM              16

/** Carry `crc` over `bytes` zeros, 4 at most, a sum's own place. */
static uint32_t sum_zeros(uint32_t crc, uint32_t bytes)
{
    static const uint8_t none[4];

    return crc32c(crc, none, bytes);
}

/** Carry the CRC-16 `crc`, of the reflected polynomial 0xa001, over the `len`
 * bytes at `p`, half a byte at a time, with no inversion at either end. */
static uint16_t crc16(uint16_t crc, const uint8_t *p, uint32_t len)
{
    static const uint16_t half[16] = {0x0000, 0xCC01, 0xD801, 0x1400, 0xF001, 0x3C00,
                                      0x2800, 0xE401, 0xA001, 0x6C00, 0x7800, 0xB401,
                                      0x5000, 0x9C01, 0x8801, 0x4400};
    uint32_t i;

    for (i = 0; i < len; i++) {
        crc = (uint16_t)(crc >> 4 ^ half[(crc ^ p[i]) & 15u]);
        crc = (uint16_t)(crc >> 4 ^ half[(crc ^ p[i] >> 4) & 15u]);
    }
    return crc;
}

/** The volume's seed carried over the 32 bits of `a`. */
static uint32_t sum_from(const struct ext2_mount *em, uint32_t a)
{
    uint8_t le[4];

    LE32_PUT(le, a);
    return crc32c(em->csum.seed, le, sizeof(le));
}

int ext4_super_sound(const struct ext2_mount *em, const uint8_t *sb)
{
    return !em->csum.on || ext2_le32(sb + SB_CSUM) == crc32c(~0u, sb, SB_CSUM);
}

void ext4_super_sum(const struct ext2_mount *em, uint8_t *sb)
{
    uint32_t sum;

    if (em->csum.on) {
        sum = crc32c(~0u, sb, SB_CSUM);
        LE32_PUT(sb + SB_CSUM, sum);
    }
}

const char *ext4_csum_take(struct ext2_mount *em, const uint8_t *sb)
{
    em->csum.on = (em->ro_compat & EXT2_RO_METADATA_CSUM) != 0;
    em->csum.inodes = em->csum.on && ext2_le32(sb + SB_CREATOR_OS) == 0;
    em->csum.old = !em->csum.on && (em->ro_compat & EXT2_RO_UNINIT_BG) != 0;
    em->csum.uuid = em->csum.old ? crc16(0xFFFFu, sb + SB_UUID, 16) : 0;
    em->csum.seed = (em->incompat & EXT2_INCOMPAT_CSUM_SEED) ? ext2_le32(sb + SB_CSUM_SEED)
                                                             : crc32c(~0u, sb + SB_UUID, 16);
    if (em->csum.on && sb[SB_CSUM_TYPE] != SB_CSUM_CRC32C) {
        return "checksums of an unknown kind";
    }
    if (!ext4_super_sound(em, sb)) {
        if (!em->log.noload) {
            return "the superblock's checksum";
        }
        klog(KLOG_WARN, "ext2", "the superblock's checksum is wrong; only read, as noload asks");
    }
    return 0;
}

void ext4_super_seal(struct ext2_meta *m)
{
    ext4_super_sum(m->em, m->data + (1024u & (m->em->block_size - 1)));
}

/** The checksum of the descriptor `raw` of group `g`, on a volume whose
 * descriptors have them (`ext4_groups_summed`). */
static uint32_t desc_sum(const struct ext2_mount *em, uint32_t g, const uint8_t *raw)
{
    const uint8_t *rest = raw + DESC_CSUM + 2;
    uint32_t left = em->desc_size - DESC_CSUM - 2, crc;
    uint8_t le[4];

    if (em->csum.old) {
        LE32_PUT(le, g);
        return crc16(crc16(crc16(em->csum.uuid, le, sizeof(le)), raw, DESC_CSUM), rest, left);
    }
    crc = sum_zeros(crc32c(sum_from(em, g), raw, DESC_CSUM), 2);
    return crc32c(crc, rest, left) & 0xFFFFu;
}

int ext4_desc_sound(const struct ext2_mount *em, uint32_t g, const uint8_t *raw)
{
    return !ext4_groups_summed(&em->csum) || ext2_le16(raw + DESC_CSUM) == desc_sum(em, g, raw);
}

void ext4_desc_seal(struct ext2_meta *m)
{
    const struct ext2_mount *em = m->em;
    uint8_t *raw = m->data + ((uint32_t)ext2_gd_at(em, m->ino) & (em->block_size - 1));

    if (ext4_groups_summed(&em->csum)) {
        LE16_PUT(raw + DESC_CSUM, desc_sum(em, m->ino, raw));
    }
}

/** Whether the slot `raw` has the high half of its checksum. */
static int inode_sum_wide(const struct ext2_mount *em, const uint8_t *raw)
{
    return em->inode_size > EXT2_GOOD_OLD &&
           EXT2_GOOD_OLD + ext2_le16(raw + EXT2_EXTRA_ISIZE) >= INODE_CSUM_HIGH + 2u;
}

/** The checksum of the slot `raw` of inode `ino`, 32 bits of it. */
static uint32_t inode_sum(const struct ext2_mount *em, uint32_t ino, const uint8_t *raw)
{
    uint32_t at = INODE_CSUM + 2;
    uint32_t crc = crc32c(sum_from(em, ino), raw + INODE_GENERATION, 4);

    crc = sum_zeros(crc32c(crc, raw, INODE_CSUM), 2);
    if (inode_sum_wide(em, raw)) {
        crc = sum_zeros(crc32c(crc, raw + at, INODE_CSUM_HIGH - at), 2);
        at = INODE_CSUM_HIGH + 2;
    }
    return crc32c(crc, raw + at, em->inode_size - at);
}

int ext4_inode_sound(const struct ext2_mount *em, uint32_t ino, const uint8_t *raw)
{
    uint32_t sum, i;

    if (!em->csum.inodes) {
        return 1;
    }
    sum = inode_sum(em, ino, raw);
    if (ext2_le16(raw + INODE_CSUM) == (sum & 0xFFFFu) &&
        (!inode_sum_wide(em, raw) || ext2_le16(raw + INODE_CSUM_HIGH) == sum >> 16)) {
        return 1;
    }
    for (i = 0; i < em->inode_size && raw[i] == 0; i++) {
    }
    return i == em->inode_size;
}

void ext4_inode_seal(struct ext2_meta *m)
{
    const struct ext2_mount *em = m->em;
    uint8_t *raw = m->data + ((uint32_t)ext2_inode_offset(em, m->ino) & (em->block_size - 1));
    uint32_t sum;

    if (!em->csum.inodes) {
        return;
    }
    sum = inode_sum(em, m->ino, raw);
    LE16_PUT(raw + INODE_CSUM, sum);
    if (inode_sum_wide(em, raw)) {
        LE16_PUT(raw + INODE_CSUM_HIGH, sum >> 16);
    }
}

/** The checksum of the attribute block `m`. */
static uint32_t attr_sum(const struct ext2_meta *m)
{
    uint8_t le[8];
    uint32_t crc;

    LE32_PUT(le, (uint32_t)m->blk);
    LE32_PUT(le + 4, (uint32_t)(m->blk >> 32));
    crc = crc32c(crc32c(m->em->csum.seed, le, sizeof(le)), m->data, ATTR_CSUM);
    crc = sum_zeros(crc, 4);
    return crc32c(crc, m->data + ATTR_CSUM + 4, m->em->block_size - ATTR_CSUM - 4);
}

int ext4_attr_check(const struct ext2_meta *m)
{
    if (m->em->csum.on && ext2_le32(m->data + ATTR_CSUM) != attr_sum(m)) {
        klog(KLOG_WARN, "ext2", "inode %d: attribute block %llu has a bad checksum", (int)m->ino,
             (uint64_t)m->blk);
        return -EUCLEAN;
    }
    return 0;
}

void ext4_attr_seal(struct ext2_meta *m)
{
    uint32_t sum;

    if (m->em->csum.on) {
        sum = attr_sum(m);
        LE32_PUT(m->data + ATTR_CSUM, sum);
    }
}

/** The checksum of the bitmap `m`, over the bytes that have a bit for a block
 * or an inode of the group. */
static uint32_t bitmap_sum(const struct ext2_meta *m)
{
    const struct ext2_mount *em = m->em;
    uint32_t bits = m->kind == META_BLOCK_BITMAP ? em->bpg >> em->cluster_shift : em->ipg;

    return crc32c(em->csum.seed, m->data, bits / 8);
}

/** The place in a descriptor of the low 16 bits of the checksum of the bitmap
 * `m`. The high ones stand DESC_HIGH bytes behind it, where the descriptor is
 * that long. */
static uint8_t *bitmap_sum_at(const struct ext2_meta *m)
{
    return ext2_gd(m->em, m->ino) +
           (m->kind == META_BLOCK_BITMAP ? DESC_BLOCK_BITMAP_CSUM : DESC_INODE_BITMAP_CSUM);
}

int ext4_bitmap_check(const struct ext2_meta *m)
{
    const uint8_t *at = bitmap_sum_at(m);
    uint32_t sum;

    if (!m->em->csum.on) {
        return 0;
    }
    sum = bitmap_sum(m);
    if (ext2_le16(at) == (sum & 0xFFFFu) &&
        (m->em->desc_size < EXT2_GD_BYTES || ext2_le16(at + DESC_HIGH) == sum >> 16)) {
        return 0;
    }
    klog(KLOG_WARN, "ext2", "group %d: %s bitmap %llu has a bad checksum", (int)m->ino,
         m->kind == META_BLOCK_BITMAP ? "block" : "inode", (uint64_t)m->blk);
    return -EUCLEAN;
}

void ext4_bitmap_seal(struct ext2_meta *m)
{
    uint8_t *at = bitmap_sum_at(m);
    uint32_t sum;

    if (!m->em->csum.on) {
        return;
    }
    sum = bitmap_sum(m);
    LE16_PUT(at, sum);
    if (m->em->desc_size >= EXT2_GD_BYTES) {
        LE16_PUT(at + DESC_HIGH, sum >> 16);
    }
}
