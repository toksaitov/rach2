/* The credentials of a host test whose threads all have the first process's
 * record, or one the test keeps and changes in place (proc/cred.h). */
#include "../../../rach2/sys/proc/process.h"

struct cred init_cred = {.refs = 1, .id = 1};

/** `c` itself; nothing here counts a record's holders. */
const struct cred *cred_get(const struct cred *c)
{
    return c;
}

/** The record of `p` itself. */
const struct cred *proc_cred_get(const process_t *p)
{
    return p->cred;
}

/** Nothing: no record here is freed. */
void cred_put(const struct cred *c)
{
    (void)c;
}

/** The first record, which stands for its copy too. */
struct cred *cred_copy(const struct cred *from)
{
    (void)from;
    return &init_cred;
}
