/*
 * jbd2_recover.h: the replay of a journal of ext3 and ext4, the format of
 * Linux's jbd2 on the disk, and the blocks of the file that holds it.
 *
 * It knows no buffer cache and no inode in memory. Whoever calls it gives a
 * function that reads blocks of the volume, one that writes a block and one
 * that flushes, and says of the journal's inode what the disk says, so the
 * kernel's mount and the host's tests run the same code.
 */
#ifndef _JBD2_RECOVER_H_
#define _JBD2_RECOVER_H_

#include "../lib/kint.h"

/* ---- the format; every number in a journal is big-endian ---- */

/* The first word of a journal's superblock, descriptors, revoke blocks and
 * commit blocks. A block of the volume that begins with it goes into the
 * journal with that word 0 and JBD2_TAG_ESCAPE in its tag. */
#define JBD2_MAGIC 0xc03b3998u

/* The second word, the block's type; the third is its transaction's ID. */
#define JBD2_DESCRIPTOR 1u /* tags, then the blocks they name */
#define JBD2_COMMIT     2u /* the end of a transaction */
#define JBD2_SUPER_V1   3u /* a superblock that ends at s_errno */
#define JBD2_SUPER_V2   4u
#define JBD2_REVOKE     5u /* blocks whose older copies are not replayed */
#define JBD2_HEADER     12u

/* The superblock's bytes, the journal's first 1,024. The magic, s_sequence,
 * s_start and the checksum lie in its first sector, which a disk writes whole
 * or not at all. */
#define JBD2_S_BLOCKSIZE   12u
#define JBD2_S_MAXLEN      16u /* the blocks of the journal, this one counted */
#define JBD2_S_FIRST       20u /* the first block of the log */
#define JBD2_S_SEQUENCE    24u /* the ID of the first transaction in it */
#define JBD2_S_START       28u /* where that begins; 0 for an empty log */
#define JBD2_S_ERRNO       32u
#define JBD2_S_COMPAT      36u
#define JBD2_S_INCOMPAT    40u
#define JBD2_S_RO_COMPAT   44u
#define JBD2_S_UUID        48u
#define JBD2_S_NR_USERS    64u
#define JBD2_S_CHECKSUM_TY 80u /* one byte */
#define JBD2_S_CHECKSUM    252u
#define JBD2_SUPER_BYTES   1024u

#define JBD2_COMPAT_CHECKSUM 1u /* a CRC-32 of a transaction in its commit */

#define JBD2_INCOMPAT_REVOKE       1u
#define JBD2_INCOMPAT_64BIT        2u
#define JBD2_INCOMPAT_ASYNC_COMMIT 4u
#define JBD2_INCOMPAT_CSUM_V2      8u
#define JBD2_INCOMPAT_CSUM_V3      16u
#define JBD2_INCOMPAT_FAST_COMMIT  32u

#define JBD2_CRC32_CHKSUM  1u
#define JBD2_CRC32C_CHKSUM 4u

/* The commit block's fields after the header. */
#define JBD2_C_CHKSUM_TYPE 12u /* one byte */
#define JBD2_C_CHKSUM_SIZE 13u /* one byte */
#define JBD2_C_CHKSUM      16u
#define JBD2_C_SEC         48u /* the seconds since 1970, 64 bits */
#define JBD2_C_BYTES       64u

/* A revoke block's count of the bytes in use, its header's 16 among them. */
#define JBD2_R_COUNT  12u
#define JBD2_R_HEADER 16u

/* A tag's flags. The first tag of a descriptor is followed by a UUID of 16
 * bytes, as any without JBD2_TAG_SAME_UUID is. */
#define JBD2_TAG_ESCAPE    1u
#define JBD2_TAG_SAME_UUID 2u
#define JBD2_TAG_LAST      8u

/* The fewest blocks of a journal, by the file and by its superblock. */
#define JBD2_MIN_BLOCKS 1024u

/* ---- what the caller gives ---- */

/*
 * The volume under a replay. `read` fills `to` with `count` consecutive
 * blocks; `write` stores one, and may keep it in memory until `flush`, which
 * puts every block written on the medium, in any order, and fails when one of
 * them did. Each returns 0 or a negative errno, and may sleep.
 */
struct jbd2_volume {
    void *arg;
    int (*read)(void *arg, uint64_t blk, uint32_t count, uint8_t *to);
    int (*write)(void *arg, uint64_t blk, const uint8_t *from);
    int (*flush)(void *arg);
    uint64_t first;      /* the superblock's s_first_data_block */
    uint64_t blocks;     /* the blocks of the volume */
    uint32_t block_size; /* a power of two from 1,024 to 65,536 */
    /* The most pages of 4 KiB that the two maps of the journal's blocks may
     * take together, and as many again for the revokes, so that a journal in
     * many pieces leaves its revokes their room. */
    uint32_t pages;
};

/* What `map` answers for a run that holds no journal. */
#define JBD2_MAP_HOLE      1
#define JBD2_MAP_UNWRITTEN 2

/*
 * The inode that s_journal_inum names, as the disk has it. `map` finds the
 * run that begins at `block` of the file: it stores where it lies and lowers
 * `*count`, the blocks asked for, to those that follow each other there, and
 * returns 0, one of JBD2_MAP_*, or a negative errno. `owned`, which may be
 * NULL, says whether any of the volume's superblocks, descriptors, bitmaps
 * and inode tables lies in a run.
 */
struct jbd2_inode {
    void *arg;
    int (*map)(void *arg, uint32_t block, uint64_t *phys, uint32_t *count);
    int (*owned)(void *arg, uint64_t phys, uint32_t count);
    uint64_t size;
    uint32_t mode;
    uint32_t links;
    uint32_t flags; /* i_flags */
};

/* ---- the journal's blocks ---- */

/* `count` blocks of the journal from its block `block`, at `phys` of the
 * volume. A revoke is kept in the same record: the block, and the transaction
 * that revoked it. */
struct jbd2_run {
    uint64_t phys;
    uint32_t block;
    uint32_t count;
};

/* Records in pages of their own under two levels of pages of pointers, since
 * a heap that has run for long has free pages and no long run of them. */
struct jbd2_table {
    struct jbd2_run ***root;
    uint32_t count; /* the records */
    uint32_t pages; /* the pages taken, those of pointers among them */
};

/** Record `i` of table `t`, below its count. */
struct jbd2_run *jbd2_table_at(const struct jbd2_table *t, uint32_t i);

/** Add a record at the end of a table of at most `most` pages: 0, -EFBIG when
 * it is full, or -ENOMEM. */
int jbd2_table_add(struct jbd2_table *t, const struct jbd2_run *run, uint32_t most);

/** Sort the table by `phys`, then by `block`, whatever order the disk gave it,
 * in time of `count` times its logarithm and with no memory. */
void jbd2_table_sort(struct jbd2_table *t);

/** The last record of a table so sorted that lies at `phys` or before it, or
 * NULL. */
struct jbd2_run *jbd2_table_find(const struct jbd2_table *t, uint64_t phys);

/** Whether two tables have the same records in the same order. */
int jbd2_table_same(const struct jbd2_table *a, const struct jbd2_table *b);

/** Give back the table's pages and leave it empty. */
void jbd2_table_free(struct jbd2_table *t);

/* Where the journal lies: its runs in the file's order and in the disk's. */
struct jbd2_log {
    struct jbd2_table by_block;
    struct jbd2_table by_phys;
    uint32_t blocks;
};

/**
 * Find and judge the blocks of the journal that `ino` holds: a regular file
 * with a link, of 1,024 blocks or more, with no hole, nothing unwritten, no
 * block twice, none outside the volume and none of its own tables. Returns 0,
 * with `log` to be given back by `jbd2_log_close`; or -EUCLEAN for an inode
 * that breaks a rule, -EFBIG for one in more runs than `vol->pages` holds,
 * -ENOMEM or what `map` failed with, with nothing to give back and the reason
 * in `*why`, a noun phrase for the log.
 */
int jbd2_log_open(struct jbd2_log *log, const struct jbd2_volume *vol, const struct jbd2_inode *ino,
                  const char **why);

/** Give back what `jbd2_log_open` took. A log of zeros is accepted. */
void jbd2_log_close(struct jbd2_log *log);

/** The blocks that follow each other on the volume from `block` of the
 * journal on, `block` counted, with its place in `*phys`; 0 past the end. */
uint32_t jbd2_log_block(const struct jbd2_log *log, uint32_t block, uint64_t *phys);

/** Whether block `phys` of the volume is one of the journal's. */
int jbd2_log_holds(const struct jbd2_log *log, uint64_t phys);

/* ---- the superblock ---- */

/* A journal's superblock, checked. */
struct jbd2_super {
    uint32_t version;   /* 1 or 2 */
    uint32_t first;     /* the log's blocks are first to last - 1 */
    uint32_t last;      /* s_maxlen */
    uint32_t sequence;  /* the ID of the first transaction in the log */
    uint32_t start;     /* where it begins, or 0 */
    uint32_t error;     /* s_errno: why an earlier mount stopped the journal */
    uint32_t compat;    /* 0 in version 1, as the next */
    uint32_t incompat;  /* JBD2_INCOMPAT_* */
    uint32_t seed;      /* the CRC-32C of the UUID, with checksums 2 and 3 */
    uint32_t tag_bytes; /* the bytes of a tag, a UUID after it not counted */
    uint32_t tail;      /* the bytes a checksum takes at the end of a block */
};

/**
 * Read the superblock `raw`, JBD2_SUPER_BYTES long, of a journal whose file
 * has `blocks` blocks of `block_size` bytes. Returns 0, -EBADMSG when its
 * checksum is wrong, -EOPNOTSUPP for a journal whose features only `e2fsck`
 * replays, among them fast commits and asynchronous ones, or for one with
 * more than one user, and -EUCLEAN for one that breaks the format's rules;
 * then with the reason in `*why`.
 */
int jbd2_super_read(const uint8_t *raw, uint32_t block_size, uint32_t blocks,
                    struct jbd2_super *super, const char **why);

/** Store the ID of the next transaction and the start of the log, 0 for an
 * empty one, in the superblock `raw`, and its checksum where it has one. */
void jbd2_super_tail(uint8_t *raw, const struct jbd2_super *super, uint32_t sequence,
                     uint32_t start);

/* ---- the older checksum of a transaction ---- */

/** Fill the 256 numbers at `table` for `jbd2_crc_be`: the CRC-32 whose first
 * bit is a byte's highest, Linux's `crc32_be`, which JBD2_COMPAT_CHECKSUM
 * has. */
void jbd2_crc_be_fill(uint32_t *table);

/** Carry that CRC over the `len` bytes at `p`, with no inversion. A commit
 * block has it from ~0u over each descriptor of its transaction and the blocks
 * the descriptor names, as the log holds them. */
uint32_t jbd2_crc_be(const uint32_t *table, uint32_t crc, const uint8_t *p, uint32_t len);

/* ---- the replay ---- */

/* What a mount does about a journal, by `jbd2_mount_choice`. */
#define JBD2_LEAVE  0 /* not a block of it is read or written */
#define JBD2_REPLAY 1
#define JBD2_WIPE   2 /* what the log holds is out of date: it is made empty */
#define JBD2_CLEAR  3 /* never chosen: only the error of an earlier mount goes */

/**
 * What a mount does about the journal of a volume, whose needs_recovery flag is
 * `needs`, as Linux decides it: a read-only mount (`read_only`) replays too.
 * Returns one of the first three above; -EROFS when a replay is needed and the
 * device takes no write (`device_read_only`); or -EINVAL when it is needed and
 * `noload` forbids it on a writable mount.
 */
int jbd2_mount_choice(int needs, int read_only, int device_read_only, int noload);

/* What a replay found and did. */
struct jbd2_recovery {
    const char *why;       /* why it failed, a noun phrase, or NULL */
    uint32_t transactions; /* the whole transactions in the log */
    uint32_t written;      /* the blocks written to their places */
    uint32_t revokes;      /* the revokes read */
    uint32_t revoked;      /* the blocks passed over for one */
    uint32_t sequence;     /* the ID the next transaction gets, one behind every
                              ID the log may hold, of an empty log too */
    uint32_t error;        /* the superblock's s_errno, which stays there until
                              JBD2_CLEAR */
};

/**
 * Replay the journal in `log`, or with `how` JBD2_WIPE make it empty without
 * a replay. The blocks of every whole transaction go to their places, those
 * revoked by the same or a later one left out; then a flush, the journal's
 * superblock with an empty log, and a flush. Interrupted at any write it
 * leaves a volume that a second replay brings to the same end.
 *
 * With JBD2_CLEAR only the superblock's error is taken away, and flushed, and
 * the log is as it was. A mount asks for it once the volume's own superblock
 * has the error on the medium, as Linux's `ext4_clear_journal_err` does.
 *
 * The first transaction that is not whole ends the log. A wrong checksum is
 * judged as Linux's `do_one_pass` does. It ends the log too where the block
 * is left over from an older use of the journal: no commit block follows, or
 * one that is older than the commit before it. Otherwise it is an error.
 *
 * Returns 0, or a negative errno with the reason in `out->why`: what
 * `jbd2_super_read` refuses, -EUCLEAN for a tag that names a block outside
 * the volume or in the journal, -EFBIG when the revokes need more pages than
 * the volume allows and -EBADMSG for a descriptor or a revoke block with a
 * wrong checksum, each before anything is written; and -EBADMSG for a commit
 * or a copied block with one, or what a read or a write failed with. After
 * any error the journal is as it was. What the log has whole may then be in
 * its place, as after Linux's replay, and a later replay writes it again.
 */
int jbd2_recover(const struct jbd2_volume *vol, const struct jbd2_log *log, int how,
                 struct jbd2_recovery *out);

#endif
