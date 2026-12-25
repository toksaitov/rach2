/*
 * ext2_journal.h: the journal's part of a mount, which ext2_internal.h takes
 * in, and the calls of ext2_journal.c: the replay at a mount, the marks in the
 * superblock, and the journal's opening and end.
 */
#ifndef _EXT2_JOURNAL_H_
#define _EXT2_JOURNAL_H_

#include "../proc/work.h"
#include "jbd2_recover.h"

struct ext2_mount;
struct jbd2;

/* The blocks the largest call of the driver takes in one handle, for
 * `bcache_journal_room`: a rename that leaves a whiteout changes 69
 * (`RENAME_ROOM`, `WHITEOUT_ROOM`), which take 72 of a log with blocks of
 * 1 KiB. */
#define EXT2_LOG_CALL 72u

/* The most pages of 4 KiB that the replay's maps of the journal may take, and
 * as many again for its revokes (`struct jbd2_volume`): 8 MiB each, which keep
 * a journal of a quarter of a million pieces, and half a million revokes, each
 * a block of metadata freed since the last checkpoint. */
#define EXT2_LOG_PAGES 2048u

/* What the superblock says of the volume's errors, by its offsets: their
 * count, then the time, inode, block, function and line of the first and of
 * the last; and in four bytes further on the high parts of the two times and
 * the two errnos. */
#define EXT2_SB_ERRORS       404
#define EXT2_SB_ERRORS_BYTES 108
#define EXT2_SB_ERRORS_MORE  632

/*
 * What a mount keeps of its volume's journal beside `em->journal`, which is the
 * open one. `users` and `ending` are under `em->admit_lock`, and so is a change
 * of `em->journal`.
 */
struct ext2_log {
    /* The volume has a journal and this mount goes by it: `em->journal` is open
     * while the mount is writable, and nothing is written past it then. */
    int used;
    int noload; /* the mount's option of that name */
    /* Where the journal lies, from `ext2_log_load` until its end. */
    struct jbd2_log place;
    uint32_t next;  /* the ID of its next transaction */
    int error;      /* the errno an earlier mount left in it, or 0 */
    uint32_t users; /* the calls that hold it open (`ext2_journal_hold`) */
    int ending;     /* it is being closed; who wants to hold it waits */
    /* What the superblock had of errors before a replay, which puts it into the
     * older images of that block that the log has (`errors_put`): the bit in
     * `s_state`, and the bytes at EXT2_SB_ERRORS and EXT2_SB_ERRORS_MORE. */
    uint32_t error_bit;
    uint8_t errors[EXT2_SB_ERRORS_BYTES + 4];
    /* Stores the superblock after an error met where that cannot be done
     * (`ext2_mark_error`). */
    struct work error_work;
};

/** Make the part of the new record `em`. */
void ext2_log_init(struct ext2_mount *em);

/**
 * Find the journal of the volume of `em`, whose superblock and descriptors are
 * read, judge its inode, and do what `how`, JBD2_REPLAY or JBD2_WIPE, says
 * (`jbd2_recover`), past the cache, whose dirty blocks of the device are
 * written first. A replay leaves the superblock the errors it had. After one
 * the caller drops the cache's blocks and reads the volume again. No journal
 * is open. 0, with the place kept for `ext2_log_begin`; or -errno, logged with
 * its reason, with the volume unchanged but for blocks a replay put in their
 * places.
 */
int ext2_log_load(struct ext2_mount *em, int how);

/**
 * Look, once the volume is read again after a replay, that the journal lies
 * where `ext2_log_load` found it: a transaction may have changed its inode, or
 * its number in the superblock, and the driver would then write a log to blocks
 * that are a file's or free. No sound volume has one that did. 0; or -errno,
 * -EUCLEAN for a journal that has moved or is none any more, logged, for the
 * mount to refuse the volume.
 */
int ext2_log_again(struct ext2_mount *em);

/**
 * Make the mount one that writes: read where the orphans are, put the marks of
 * a volume in use on the medium, `needs_recovery` and with an orphan file
 * `orphan_present`, and with them the error bit for an error that an earlier
 * mount left in the journal, open the journal that `ext2_log_load` found, and
 * end the orphans a stop left. The caller has set `em->opening`, lets no writer
 * in, and sets the mode after it. 0; or, with no journal open, -errno, or 1 for
 * a volume that is to be read only, with the reason in `*why`. One whose marks
 * a replay has left is then the caller's to clear (`ext2_log_leave`), which
 * finds the journal by its place still.
 */
int ext2_log_begin(struct ext2_mount *em, const char **why);

/**
 * End the writing of the mount: the journal's last commit, every block in its
 * place, the journal empty, and only then the marks cleared and the
 * superblock's counts and state stored; the mode goes from EXT2_MODE_RW to
 * EXT2_MODE_RO with the store. `orphan_present` stays while the orphan file has
 * one. The caller has let no writer in and synced the volume. 0; or the error
 * after which the marks stay for a replay, with the journal closed all the
 * same.
 */
int ext2_log_end(struct ext2_mount *em);

/** Clear the marks of a volume that was replayed and is mounted to be read,
 * whose orphans wait for a mount that writes. 0 or -errno. */
int ext2_log_leave(struct ext2_mount *em);

/**
 * Abort the journal `j` of `em` and put the error bit in the superblock on the
 * medium, past the journal and the cache, for a kernel that stops next
 * (EXT2_ERRORS_PANIC): no thread runs after that to note the error. The next
 * mount keeps the bit over its replay. Waits for the disk alone, since the
 * caller may hold a buffer or have a handle open. A failure is logged.
 */
void ext2_log_panic(struct ext2_mount *em, struct jbd2 *j);

/** Give back what the mount has of its journal, at the end of the record. One
 * that is open still, since the volume could not be written or the device has
 * gone, is aborted, so that the next mount replays it. */
void ext2_log_drop(struct ext2_mount *em);

/**
 * The open journal of `em` for a call from outside admission (`ext2_em_admit`),
 * a sync or an fsync, which `ext2_journal_let` gives back; NULL without one.
 * While the journal ends it waits for that, after which all that was changed is
 * on the medium. Whoever holds it takes no node's lock and waits for no
 * admission, since the end of the journal waits for it with the gate closed.
 */
struct jbd2 *ext2_journal_hold(struct ext2_mount *em);

/** `ext2_journal_hold` that waits for nothing, under any lock but
 * `em->admit_lock` and those inside it: NULL also while the journal ends. */
struct jbd2 *ext2_journal_try(struct ext2_mount *em);

/** Give back a hold. */
void ext2_journal_let(struct ext2_mount *em);

#endif
