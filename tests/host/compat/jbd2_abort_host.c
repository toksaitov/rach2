/* The abort of a journal (fs/jbd2.h) for a host test that has a model of the
 * journal and not its code, and whose mounts open none. */
#include "fs/jbd2.h"

/** Keep the first error in the journal's record, which nothing here waits on.
 */
void jbd2_abort(struct jbd2 *j, int error)
{
    j->error = j->error ? j->error : error;
}

/** Not reached: no mount of the test goes by its volume's journal. */
int jbd2_open(const struct jbd2_setup *setup, struct jbd2 **out)
{
    (void)setup;
    (void)out;
    __builtin_trap();
}

/** Not reached, as `jbd2_open`. */
int jbd2_close(struct jbd2 *j)
{
    (void)j;
    __builtin_trap();
}

/** No block differs in the log, which there is none of: 0. */
int jbd2_kept(struct jbd2 *j, uint64_t *blk)
{
    (void)j;
    (void)blk;
    return 0;
}
