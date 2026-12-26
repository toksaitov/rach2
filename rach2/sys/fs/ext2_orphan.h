/*
 * ext2_orphan.h: the orphans' part of a mount, which ext2_internal.h takes in,
 * and the calls of ext2_orphan.c beside `ext2_orphan_add` and `_del`: those of
 * the mount, the inode table and the checksums.
 */
#ifndef _EXT2_ORPHAN_H_
#define _EXT2_ORPHAN_H_

#include "../lib/kint.h"
#include "../lib/spinlock.h"
#include "sleeplock.h"

struct ext2_meta;
struct ext2_mount;
struct ext2_node;

/* The room `ext2_orphan_add` or `ext2_orphan_del` takes in its caller's handle
 * beside the file's own table block: a block of the orphan file, the
 * superblock, or the table block of the file before it on the list. */
#define EXT2_ORPHAN_ROOM 1

/* The most blocks of an orphan file, as Linux's EXT4_MAX_ORPHAN_FILE_BLOCKS. */
#define EXT2_ORPHAN_FILE_MOST 512u

/* The chains of a mount's orphans by inode number, a power of two. */
#define EXT2_ORPHAN_CHAINS 64u

/* An orphan the volume has a note of, from the heap. */
struct ext2_orphan {
    struct ext2_orphan *chain;  /* the next one in its chain */
    struct ext2_orphan *before; /* on the list, the one that names it, or NULL for
                                 * the first, which the superblock names */
    uint32_t ino;
    uint32_t next; /* on the list, the number its `i_dtime` has, or 0 for the last */
    uint32_t slot; /* its place in the orphan file, counted from 1, or 0: on the list */
};

/*
 * What a mount knows of its orphans, the files the next mount ends after a stop
 * (ext2_orphan.c). `lock` orders the changes of the list, on the volume and in
 * memory, and keeps the notes that are on it; it is taken inside a handle, and
 * before `em->super` and any buffer. `look`, a spinlock, keeps the chains,
 * `noted`, each `next` and `room`; the encoder of an inode takes it with a
 * buffer held. A note in the orphan file needs no `lock`: whoever adds one
 * takes a place off `room` first, finds it under the hold of its block, and
 * alone may take the note back, since it has the lock of the note's file.
 */
struct ext2_orphans {
    struct sleep_lock lock;
    struct spinlock look;
    struct ext2_orphan *chains[EXT2_ORPHAN_CHAINS];
    uint32_t noted;       /* the orphans in the chains */
    uint32_t head;        /* the first of the list, as the superblock has it, or 0 */
    uint32_t ending;      /* the inode `ext2_orphan_end` loads now, or 0 */
    uint32_t journal_ino; /* the journal's inode, which is nobody's orphan, or 0 */
    uint32_t file_ino;    /* the orphan file's, or 0: the list is the only form */
    uint32_t seed;        /* what the checksums of its blocks begin with */
    uint32_t count;       /* its blocks */
    uint32_t per;         /* the numbers each has room for */
    uint64_t *blocks;     /* where they lie on the volume, a page */
    uint16_t *room;       /* the free places in each that nobody has taken off */
};

/** Make the locks of `em`'s orphans, before anything else uses the record. */
void ext2_orphans_init(struct ext2_mount *em);

/**
 * Read where the volume notes its orphans: the head of the list and, with the
 * feature `orphan_file`, that file, whose blocks are found and each judged by
 * its magic and checksum. For a mount that is to write, and to judge the file
 * for one that is to read, once the journal is replayed and the superblock's
 * fields, the descriptors and the checksums' seed are read, and before
 * `ext2_orphan_end`; it may be called again. Writes nothing. 0; -EIO for an
 * orphan file that is damaged, logged and reported, after which the volume is
 * not to be written, as Linux refuses the mount; or -errno.
 */
int ext2_orphan_open(struct ext2_mount *em);

/**
 * End the orphans a stop left, those of the list and then those of the file: an
 * inode without a link is freed at its put, and one with links is cut to its
 * size (`ext2_orphan_cut`). For a mount or remount that is to write, with the
 * journal open and no writer admitted, no lock held and `ext2_em_hold` not in
 * force. Each is ended in handles of its own and leaves its form with the last
 * change, so a stop anywhere leaves the rest to the next mount.
 *
 * What the disk names is checked before it is loaded. A number that is no
 * orphan's is reported (`ext2_mark_error`); on the list it ends the walk, with
 * the list emptied, since nothing behind it can be trusted, and in the file it
 * is passed over and stays for e2fsck, as in Linux. On a volume with
 * EXT2_ERROR_FS nothing is ended: the list is emptied and e2fsck finds what was
 * on it. 0, also after damage; -ENOMEM; or the error of the journal, whatever
 * the policy for errors, since the mount cannot write.
 */
int ext2_orphan_end(struct ext2_mount *em);

/** Whether the orphan file has no orphan, or the volume no such file: then
 * `orphan_present` may be cleared. */
int ext2_orphan_file_empty(struct ext2_mount *em);

/** Forget what the mount knows of its orphans and give the memory back; what
 * the volume says stays. Also for a mount that never opened them. */
void ext2_orphan_close(struct ext2_mount *em);

/**
 * Take the blocks past the end of file `n` out of it, and zero what is past the
 * end in its last block, then take its note back when it has a link: a
 * truncation cut in half, whose size is on the volume already. The caller has
 * `n`'s lock and no handle. 0 or -errno, with the note left.
 */
int ext2_orphan_cut(struct ext2_mount *em, struct ext2_node *n);

/**
 * What goes in the `i_dtime` of inode `ino`, which is live: the next orphan
 * after it on the list, or 0. The caller stores it in the same hold of the
 * inode's table block, since the removal of a neighbour changes it under that
 * hold. Takes a spinlock and sleeps nowhere.
 */
uint32_t ext2_orphan_next(struct ext2_mount *em, uint32_t ino);

/** Whether the volume has a note of inode `ino`: a file without a name that is
 * open, or one with a name whose cut has not ended. */
int ext2_orphan_noted(struct ext2_mount *em, uint32_t ino);

/** Whether the mount is ending inode `ino`, whose number it has checked, so
 * that a load may find it without a link. Never on a volume without a
 * journal. */
int ext2_orphan_ending(const struct ext2_mount *em, uint32_t ino);

/** The check of a block of the orphan file for `meta_rules`: its magic and, on
 * a volume with checksums, its own. 0, or -EIO with the fault logged. */
int ext2_orphan_check(const struct ext2_meta *m);

/** The checksum of a changed block of the orphan file, for `meta_rules`. */
void ext2_orphan_seal(struct ext2_meta *m);

#endif
