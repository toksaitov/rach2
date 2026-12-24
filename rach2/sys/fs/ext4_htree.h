/* ext4_htree.h: the indexed directories' part of a mount, which ext2_internal.h
 * takes in: the hashes of names (ext4_hash.c). */
#ifndef _EXT4_HTREE_H_
#define _EXT4_HTREE_H_

#include "../lib/kint.h"

/* The hashes a directory's index may be sorted by, as its root and the
 * superblock name them. */
#define EXT4_HASH_LEGACY   0u
#define EXT4_HASH_HALF_MD4 1u
#define EXT4_HASH_TEA      2u

/* The hash after every name's (`ext4_name_hash`). */
#define EXT4_HASH_END 0xFFFFFFFEu

/* What a mount's indexed directories hash their names by (ext4_hash.c). */
struct ext4_hash_seed {
    uint32_t word[4];  /* the superblock's `s_hash_seed`; zeros for the default */
    uint32_t version;  /* the EXT4_HASH_ of a new index, `s_def_hash_version` */
    int unsigned_char; /* a name's bytes count from 0 to 255, not from -128 */
};

/* A name's place in a directory's order: by `major`, and by `minor` among the
 * names that share it. */
struct ext4_name_hash {
    uint32_t major; /* even, and below EXT4_HASH_END */
    uint32_t minor; /* 0 with EXT4_HASH_LEGACY */
};

/* ext4_hash.c */
void ext4_hash_seed_read(struct ext4_hash_seed *seed, const uint8_t *super);
int ext4_name_hash(const struct ext4_hash_seed *seed, uint32_t version, const char *name,
                   uint32_t len, struct ext4_name_hash *hash);

#endif
