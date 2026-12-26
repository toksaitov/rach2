/* ext4_csum.h: the checksums' part of a mount, which ext2_internal.h takes in,
 * and the checksum of each kind of metadata that has no file of its own:
 * directories have theirs in ext4_htree.c, extents in ext4_extents.c and the
 * orphan file in ext2_orphan.c. */
#ifndef _EXT4_CSUM_H_
#define _EXT4_CSUM_H_

#include "../lib/kint.h"

struct ext2_meta;
struct ext2_mount;

/* What the checksums of a mount's metadata begin with (ext4_csum.c). */
struct ext4_csum_seed {
    int on;        /* the volume has `metadata_csum` */
    uint32_t seed; /* the sum of its UUID, or the superblock's own seed */
    int inodes;    /* and its inodes have sums, as Linux gives them to its own volumes */
    int old;       /* the volume has the older `uninit_bg` alone: only descriptors have sums */
    uint16_t uuid; /* with `old`, the CRC-16 of the UUID, with which each of those begins */
};

/** Whether the group descriptors of a volume have checksums, by either feature,
 * and with them the marks of a group's bitmaps that nobody has written and the
 * count of its inodes never used (EXT2_GD_FLAGS, EXT2_GD_UNUSED). */
static __inline__ int ext4_groups_summed(const struct ext4_csum_seed *csum)
{
    return csum->on || csum->old;
}

/** Take into `em->csum` what the superblock `sb`, 1,024 bytes, says of the
 * checksums, `em`'s features read already. NULL, or what is wrong with it, for
 * the refusal of the mount. With `noload`, which never lets a volume with
 * checksums be written, a wrong one of the superblock is only logged, since a
 * power cut in its write leaves that and the files can still be looked at. */
const char *ext4_csum_take(struct ext2_mount *em, const uint8_t *sb);

/** Whether the superblock `sb`, 1,024 bytes, has the right checksum, or the
 * volume of `em` none. */
int ext4_super_sound(const struct ext2_mount *em, const uint8_t *sb);

/** Put the checksum into the superblock `sb`, on a volume that has them. */
void ext4_super_sum(const struct ext2_mount *em, uint8_t *sb);

/** Whether the descriptor `raw` of group `g`, `em->desc_size` bytes as the disk
 * has them, has the right checksum, or the volume none. */
int ext4_desc_sound(const struct ext2_mount *em, uint32_t g, const uint8_t *raw);

/** Whether the slot `raw` of inode `ino`, `em->inode_size` bytes, has the right
 * checksum, or none is due: a slot of zeros was never used. */
int ext4_inode_sound(const struct ext2_mount *em, uint32_t ino, const uint8_t *raw);

/* The checks and the seals of `meta_rules`: a check gives 0, or -EUCLEAN with
 * the damage logged, and a seal puts the checksum into the changed block, both
 * nothing on a volume without checksums. */
void ext4_super_seal(struct ext2_meta *m);
/** The descriptor of group `m->ino` alone. */
void ext4_desc_seal(struct ext2_meta *m);
/** The slot of inode `m->ino` alone. */
void ext4_inode_seal(struct ext2_meta *m);
/** A bitmap of group `m->ino`, whose sum is in the group's descriptor: the
 * check reads it in memory, and the seal puts it there, for the store of the
 * descriptor that follows each change of a bitmap in the same handle. */
int ext4_bitmap_check(const struct ext2_meta *m);
void ext4_bitmap_seal(struct ext2_meta *m);
int ext4_attr_check(const struct ext2_meta *m);
void ext4_attr_seal(struct ext2_meta *m);

#endif
