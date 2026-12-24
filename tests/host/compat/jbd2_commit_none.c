/* The commit and the checkpoint of a journal (fs/jbd2.h) for a test that links
 * fs/jbd2_tx.c and opens no journal: whatever reaches them stops the test. */
#include "../../../rach2/sys/fs/jbd2.h"

/** Not reached: no journal opens. */
int jbd2_open(const struct jbd2_setup *setup, struct jbd2 **out)
{
    (void)setup;
    (void)out;
    __builtin_trap();
}

/** Not reached. */
int jbd2_close(struct jbd2 *j)
{
    (void)j;
    __builtin_trap();
}

/** Not reached. */
void jbd2_commit_ask(struct jbd2 *j, uint32_t tid)
{
    (void)j;
    (void)tid;
    __builtin_trap();
}

/** Not reached. */
int jbd2_commit_wait(struct jbd2 *j, uint32_t tid)
{
    (void)j;
    (void)tid;
    __builtin_trap();
}

/** Not reached. */
int jbd2_sync(struct jbd2 *j)
{
    (void)j;
    __builtin_trap();
}

/** Not reached. */
int jbd2_turn_here(struct jbd2 *j)
{
    (void)j;
    __builtin_trap();
}

/** Not reached. */
void jbd2_abort(struct jbd2 *j, int error)
{
    (void)j;
    (void)error;
    __builtin_trap();
}

/** Not reached. */
void jbd2_wrote(void *arg, struct bbuf *b, uint32_t sectors, uint64_t version, int rc)
{
    (void)arg;
    (void)b;
    (void)sectors;
    (void)version;
    (void)rc;
    __builtin_trap();
}
