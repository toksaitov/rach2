/*
 * jbd2_commit.h: what the commit and the checkpoint of a journal share: its
 * thread's record, the pages set aside for it, and the journal's superblock.
 * Only jbd2_commit.c and jbd2_checkpoint.c include it; the rest is in jbd2.h.
 *
 * One turn at a time is made for a journal, by its thread or, where no thread
 * runs, by who waits (`jbd2_turn_here`). Whoever makes it has the pages, the
 * superblock and the list `j->placing` to itself: other processes only take
 * blocks off the lists of its transactions, under `j->lock`.
 */
#ifndef _JBD2_COMMIT_H_
#define _JBD2_COMMIT_H_

#include "../proc/work.h"
#include "jbd2.h"
#include "jbd2_recover.h"

/* The thread of a journal: a queue whose only work serves it until it is
 * closed. A queue stays for good (work.h), so it is kept for the next one. */
struct jbd2_thread {
    struct workq *queue;
    struct jbd2_thread *next; /* the next that serves no journal */
};

/* `j->commit`. */
struct jbd2_commit {
    struct jbd2 *j;
    struct jbd2_thread *thread;
    struct work work;        /* the thread's service of `j` */
    int stop;                /* the thread is to end it; under `j->lock` */
    int serving;             /* the thread has the record from `jbd2_open` until
                                its service has ended; under `j->lock` */
    int turning;             /* a turn is under way; under `j->lock` */
    int noted;               /* the abort's error is in the superblock, or was tried */
    struct jbd2_super super; /* as the superblock was last written, or read */
    uint32_t waiting;        /* the transactions of `j->placing` */
    uint32_t tried_tid;      /* `done_tid` when a checkpoint nobody asked for could
                                not empty enough: the next commit may free more */
    int tried;               /* whether there is one */
    int64_t seconds;         /* the last commit's time */
    uint8_t *raw;            /* the superblock's block */
    uint8_t *page;           /* the descriptor, revoke or commit block being made,
                                or the blocks a checkpoint is to write */
    uint8_t *run;            /* blocks that follow each other in the log, written
                                at once: `run_count` of at most `run_most` */
    uint32_t run_pages;
    uint32_t run_most;
    uint32_t run_at; /* the first one's place in the log */
    uint32_t run_count;
    uint32_t runs;       /* the runs written */
    uint32_t *crc_table; /* for JBD2_COMPAT_CHECKSUM, or NULL */
};

/** Write the journal's superblock, without a flush: the log begins at its block
 * `start` with transaction `sequence`, or is empty, with `start` 0, and that is
 * the next one. 0 or -errno. */
int jbd2_super_write(struct jbd2 *j, uint32_t sequence, uint32_t start);

/** Whether somebody waits for the commit of the running transaction. */
int jbd2_commit_asked(struct jbd2 *j);

#endif
