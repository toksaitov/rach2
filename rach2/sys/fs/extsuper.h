#ifndef _EXTSUPER_H_
#define _EXTSUPER_H_

/*
 * What the superblock of an ext2, ext3 or ext4 volume says of it before
 * anything mounts it: the type to ask for, and whether it waits for a check.
 * The kernel asks for the root it finds, and init and bootctl, which include
 * this file by its path beside utils, for each volume they mount or judge. It
 * needs no other header, and reads nothing but the bytes it is given.
 */

/* Where the superblock begins on the volume, and how much of it is read. */
#define EXTSUPER_AT    1024
#define EXTSUPER_BYTES 1024

/* The room for the names `extsuper_features` writes. */
#define EXTSUPER_FEATURES_MAX 256

/* What `extsuper_unclean` finds. */
#define EXTSUPER_OPEN    1u /* the valid bit is clear: a stop came before the unmount */
#define EXTSUPER_ERRORS  2u /* the error bit is set: a fault was met */
#define EXTSUPER_JOURNAL 4u /* the journal holds changes that are not in their places */
#define EXTSUPER_TORN    8u /* the superblock's checksum is wrong */

/* The feature words, by their offsets in the superblock, and the features
 * that choose the type. */
#define EXTSUPER_COMPAT    92
#define EXTSUPER_INCOMPAT  96
#define EXTSUPER_RO_COMPAT 100

#define EXTSUPER_HAS_JOURNAL    0x4u   /* compatible */
#define EXTSUPER_FILETYPE       0x2u   /* incompatible */
#define EXTSUPER_NEEDS_RECOVERY 0x4u   /* incompatible */
#define EXTSUPER_JOURNAL_DEV    0x8u   /* incompatible: a journal's own device, no volume */
#define EXTSUPER_RO_EXT2        0x47u  /* sparse_super, large_file, btree_dir, extra_isize */
#define EXTSUPER_METADATA_CSUM  0x400u /* read-only compatible */

/* Where the superblock's own checksum stands, that of all bytes before it. */
#define EXTSUPER_CSUM 1020

/** The little-endian 32-bit word at `p`. */
static __inline__ unsigned long extsuper_word(const unsigned char *p)
{
    return (unsigned long)p[0] | (unsigned long)p[1] << 8 | (unsigned long)p[2] << 16 |
           (unsigned long)p[3] << 24;
}

/** The feature word at offset `word` of the superblock `sb`, 0 for a volume of
 * revision 0, which has none. */
static __inline__ unsigned long extsuper_flags(const unsigned char *sb, int word)
{
    return extsuper_word(sb + 76) == 0 ? 0 : extsuper_word(sb + word);
}

/**
 * The type of the volume whose superblock is the EXTSUPER_BYTES at `sb`: "ext4"
 * when it has a feature that ext3 lacks, "ext3" when it has a journal, "ext2"
 * otherwise, and NULL when it has no ext superblock or is a journal's own
 * device. It is the choice of Linux's blkid(8), but for extra_isize, which
 * Rach2's ext2 volumes have and blkid takes for ext4's.
 */
static __inline__ const char *extsuper_type(const unsigned char *sb)
{
    unsigned long incompat;

    if (sb[56] != 0x53 || sb[57] != 0xEF) {
        return 0;
    }
    incompat = extsuper_flags(sb, EXTSUPER_INCOMPAT);
    if (incompat & EXTSUPER_JOURNAL_DEV) {
        return 0;
    }
    if ((incompat & ~(unsigned long)(EXTSUPER_FILETYPE | EXTSUPER_NEEDS_RECOVERY)) != 0 ||
        (extsuper_flags(sb, EXTSUPER_RO_COMPAT) & ~(unsigned long)EXTSUPER_RO_EXT2) != 0) {
        return "ext4";
    }
    if ((extsuper_flags(sb, EXTSUPER_COMPAT) & EXTSUPER_HAS_JOURNAL) != 0 ||
        (incompat & EXTSUPER_NEEDS_RECOVERY) != 0) {
        return "ext3";
    }
    return "ext2";
}

/** Whether `type`, a type's name as /proc/mounts or fstab(5) gives it, is one
 * of the three. */
static __inline__ int extsuper_named(const char *type)
{
    return type[0] == 'e' && type[1] == 'x' && type[2] == 't' && type[3] >= '2' && type[3] <= '4' &&
           type[4] == '\0';
}

/**
 * Whether the superblock `sb` has a checksum and it is wrong. The checksum, a
 * CRC-32C, is its last word, and what a mount changes stands in its first 512
 * bytes, so a power cut between the two sectors of its write leaves the
 * checksum alone wrong. The sum is taken bit by bit, once for a volume.
 */
static __inline__ int extsuper_torn(const unsigned char *sb)
{
    unsigned long crc = 0xFFFFFFFFul;
    int i, bit;

    if (!(extsuper_flags(sb, EXTSUPER_RO_COMPAT) & EXTSUPER_METADATA_CSUM)) {
        return 0;
    }
    for (i = 0; i < EXTSUPER_CSUM; i++) {
        crc ^= sb[i];
        for (bit = 0; bit < 8; bit++) {
            crc = (crc >> 1) ^ ((crc & 1u) ? 0x82F63B78ul : 0);
        }
    }
    return crc != extsuper_word(sb + EXTSUPER_CSUM);
}

/**
 * Why the volume of the superblock `sb` waits for a check or a replay, as
 * EXTSUPER_ bits, or 0 for one that was unmounted whole. A volume that is
 * mounted for writing has EXTSUPER_JOURNAL with a journal and EXTSUPER_OPEN
 * without one, so an answer about a mounted volume says something only when
 * the mount is read-only.
 */
static __inline__ unsigned extsuper_unclean(const unsigned char *sb)
{
    unsigned state = (unsigned)sb[58] | (unsigned)sb[59] << 8; /* s_state */

    return ((state & 1u) ? 0 : EXTSUPER_OPEN) | ((state & 2u) ? EXTSUPER_ERRORS : 0) |
           ((extsuper_flags(sb, EXTSUPER_INCOMPAT) & EXTSUPER_NEEDS_RECOVERY) ? EXTSUPER_JOURNAL
                                                                              : 0) |
           (extsuper_torn(sb) ? EXTSUPER_TORN : 0);
}

/** Put the UUID of the superblock `sb` in `uuid`, as blkid(8) prints it. */
static __inline__ void extsuper_uuid(const unsigned char *sb, char uuid[37])
{
    static const char digits[] = "0123456789abcdef";
    int i, n = 0;

    for (i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) {
            uuid[n++] = '-';
        }
        uuid[n++] = digits[sb[104 + i] >> 4]; /* s_uuid */
        uuid[n++] = digits[sb[104 + i] & 15];
    }
    uuid[n] = '\0';
}

/** Append `name` to the text of `n` bytes in `out`, after a blank when there is
 * one before it; the new length, or `n` when it does not fit. */
static __inline__ int extsuper_append(char out[EXTSUPER_FEATURES_MAX], int n, const char *name)
{
    int len = 0, i;

    while (name[len] != '\0') {
        len++;
    }
    if (n + len + 2 > EXTSUPER_FEATURES_MAX) {
        return n;
    }
    if (n > 0) {
        out[n++] = ' ';
    }
    for (i = 0; i < len; i++) {
        out[n++] = name[i];
    }
    out[n] = '\0';
    return n;
}

/**
 * Put in `out` the features of the superblock `sb` that ext2 lacks, by the
 * names mke2fs(8) gives them and with a blank between two, for the message of
 * a refusal; "unknown" stands for those with no name here. A volume with
 * none gives an empty text.
 */
static __inline__ void extsuper_features(const unsigned char *sb, char out[EXTSUPER_FEATURES_MAX])
{
    static const struct {
        int word;
        unsigned long bit;
        const char *name;
    } names[] = {{EXTSUPER_COMPAT, 0x4ul, "has_journal"},
                 {EXTSUPER_COMPAT, 0x400ul, "fast_commit"},
                 {EXTSUPER_COMPAT, 0x1000ul, "orphan_file"},
                 {EXTSUPER_INCOMPAT, 0x1ul, "compression"},
                 {EXTSUPER_INCOMPAT, 0x4ul, "needs_recovery"},
                 {EXTSUPER_INCOMPAT, 0x8ul, "journal_dev"},
                 {EXTSUPER_INCOMPAT, 0x10ul, "meta_bg"},
                 {EXTSUPER_INCOMPAT, 0x40ul, "extent"},
                 {EXTSUPER_INCOMPAT, 0x80ul, "64bit"},
                 {EXTSUPER_INCOMPAT, 0x100ul, "mmp"},
                 {EXTSUPER_INCOMPAT, 0x200ul, "flex_bg"},
                 {EXTSUPER_INCOMPAT, 0x400ul, "ea_inode"},
                 {EXTSUPER_INCOMPAT, 0x1000ul, "dirdata"},
                 {EXTSUPER_INCOMPAT, 0x2000ul, "metadata_csum_seed"},
                 {EXTSUPER_INCOMPAT, 0x4000ul, "large_dir"},
                 {EXTSUPER_INCOMPAT, 0x8000ul, "inline_data"},
                 {EXTSUPER_INCOMPAT, 0x10000ul, "encrypt"},
                 {EXTSUPER_INCOMPAT, 0x20000ul, "casefold"},
                 {EXTSUPER_RO_COMPAT, 0x8ul, "huge_file"},
                 {EXTSUPER_RO_COMPAT, 0x10ul, "uninit_bg"},
                 {EXTSUPER_RO_COMPAT, 0x20ul, "dir_nlink"},
                 {EXTSUPER_RO_COMPAT, 0x100ul, "quota"},
                 {EXTSUPER_RO_COMPAT, 0x200ul, "bigalloc"},
                 {EXTSUPER_RO_COMPAT, 0x400ul, "metadata_csum"},
                 {EXTSUPER_RO_COMPAT, 0x800ul, "replica"},
                 {EXTSUPER_RO_COMPAT, 0x1000ul, "read-only"},
                 {EXTSUPER_RO_COMPAT, 0x2000ul, "project"},
                 {EXTSUPER_RO_COMPAT, 0x4000ul, "shared_blocks"},
                 {EXTSUPER_RO_COMPAT, 0x8000ul, "verity"},
                 {EXTSUPER_RO_COMPAT, 0x10000ul, "orphan_present"}};
    unsigned long incompat = extsuper_flags(sb, EXTSUPER_INCOMPAT) & ~(unsigned long)0x2u;
    unsigned long ro_compat =
        extsuper_flags(sb, EXTSUPER_RO_COMPAT) & ~(unsigned long)EXTSUPER_RO_EXT2;
    unsigned i;
    int n = 0;

    out[0] = '\0';
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (extsuper_flags(sb, names[i].word) & names[i].bit) {
            n = extsuper_append(out, n, names[i].name);
        }
        if (names[i].word == EXTSUPER_INCOMPAT) {
            incompat &= ~names[i].bit;
        } else if (names[i].word == EXTSUPER_RO_COMPAT) {
            ro_compat &= ~names[i].bit;
        }
    }
    if (incompat != 0 || ro_compat != 0) {
        (void)extsuper_append(out, n, "unknown");
    }
}

#endif /* _EXTSUPER_H_ */
