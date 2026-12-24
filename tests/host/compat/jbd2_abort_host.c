/* The abort of a journal (fs/jbd2.h) for a host test that has a model of the
 * journal and not its code. */
#include "fs/jbd2.h"

/** Keep the first error in the journal's record, which nothing here waits on.
 */
void jbd2_abort(struct jbd2 *j, int error)
{
    j->error = j->error ? j->error : error;
}
