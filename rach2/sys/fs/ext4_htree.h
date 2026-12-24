/* ext4_htree.h: the directories of ext3 and ext4: the hashes of names
 * (ext4_hash.c), the index of a directory and the listing in its order
 * (ext4_htree.c), and what ext2_dir.c gives them. ext2_internal.h takes it in
 * before its own structures. */
#ifndef _EXT4_HTREE_H_
#define _EXT4_HTREE_H_

#include "../lib/kint.h"

struct ext2_dir_handle;
struct ext2_meta;
struct ext2_mount;
struct ext2_node;
struct ext2_window;
struct ext4_dir_list;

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

/* On a volume with checksums a block of names ends with an empty record of
 * EXT2_TAIL bytes that has the block's, told from others by a type that no file
 * has. */
#define EXT2_TAIL    12u
#define EXT2_FT_TAIL 0xDEu

/* The most index blocks above a leaf, without the feature `large_dir`. */
#define EXT4_HTREE_DEPTH 2

/* An index block on the way to a leaf. */
struct ext4_htree_step {
    uint32_t block;        /* which of the directory's */
    uint32_t first;        /* the byte of it at which its entries begin */
    uint32_t at;           /* the entry the way goes through, */
    uint32_t count, limit; /* of so many, in room for so many */
};

/* The way from a directory's root to a leaf, read through the window `w`. It
 * holds while the caller has the directory's lock and changes no block. */
struct ext4_htree_way {
    struct ext2_mount *em;
    const struct ext2_node *d;
    struct ext2_window *w;
    struct ext4_htree_step step[EXT4_HTREE_DEPTH];
    uint32_t depth;             /* the steps there are, 1 or 2 */
    uint32_t leaf;              /* the directory's block the way ends at, */
    uint32_t low;               /* whose names have this hash or a later one */
    uint32_t left;              /* the leaves it may still go on to */
    uint32_t version;           /* the root's EXT4_HASH_ */
    struct ext4_name_hash hash; /* of the name looked for */
};

/* What the calls of the index answer beside 0, 1 and -errno. */
#define EXT4_HTREE_DAMAGED 2 /* the index cannot be used, and that is reported */
#define EXT4_HTREE_NONE    3 /* the directory can have no index */

/* `ext2_room.found` for a place in the block where the index looks for the
 * name; 1 is a place in any block, which an indexed directory has no use for.
 */
#define EXT2_ROOM_HASHED 2

/* The most blocks that a name added to a directory changes beside the inode's
 * own, on a volume with a journal: a full block and a full index block are each
 * split in two, or a full root goes one level down, so 3 blocks that were there
 * change and 2 are new, each with its map. */
#define EXT2_DIR_ADD_ROOM (2 * EXT2_MAP_ROOM + 5)

/* ext4_hash.c */
void ext4_hash_seed_read(struct ext4_hash_seed *seed, const uint8_t *super);
int ext4_name_hash(const struct ext4_hash_seed *seed, uint32_t version, const char *name,
                   uint32_t len, struct ext4_name_hash *hash);

/* ext4_htree.c */
int ext2_dir_check(const struct ext2_meta *m);
void ext2_dir_seal(struct ext2_meta *m);
uint32_t ext2_dir_end(const struct ext2_mount *em);
int ext4_dir_hashed(const struct ext2_mount *em);
int ext4_dir_indexed(const struct ext2_mount *em, const struct ext2_node *d);
int ext4_htree_find(struct ext4_htree_way *way, struct ext2_mount *em, const struct ext2_node *d,
                    struct ext2_window *w, const char *name, uint32_t name_len);
int ext4_htree_next(struct ext4_htree_way *way, uint32_t *from);
int ext4_htree_split(struct ext2_mount *em, struct ext2_node *d, const char *name,
                     uint32_t name_len);
int ext4_htree_make(struct ext2_mount *em, struct ext2_node *d);
int ext4_htree_drop(struct ext2_mount *em, struct ext2_node *d);
int ext4_list_begin(struct ext2_mount *em, struct ext2_dir_handle *h, uint32_t cursor);
int ext4_list_next(struct ext2_mount *em, struct ext2_dir_handle *h, struct ext2_window *w,
                   uint32_t *at, uint32_t *next);
void ext4_list_take(struct ext4_dir_list *list, const char *name);
void ext4_list_free(struct ext4_dir_list *list);

/* ext2_dir.c, for ext4_htree.c and the callers on a volume with a journal */
int ext2_dir_word(struct ext2_mount *em, const struct ext2_node *d, struct ext2_window *w,
                  uint32_t at, uint8_t raw[8], const uint8_t **word);
uint32_t ext2_dirent_len(uint32_t name_len);
uint32_t ext2_name_sum(const char *name);
void ext2_dir_forget(struct ext2_mount *em, struct ext2_node *d, uint32_t at);
int ext2_dir_hold(struct ext2_mount *em, const struct ext2_node *d, uint32_t index, int use,
                  struct ext2_meta *m);
int ext2_dir_write(struct ext2_mount *em, const struct ext2_node *d, uint64_t off, const void *raw,
                   uint32_t len);
int ext2_dir_append(struct ext2_mount *em, struct ext2_node *d, const uint8_t *image,
                    uint32_t *index);
void ext2_dir_block_end(const struct ext2_mount *em, uint8_t *block, uint32_t last);
int ext2_dir_make(struct ext2_mount *em, struct ext2_node *n, uint32_t parent);

#endif
