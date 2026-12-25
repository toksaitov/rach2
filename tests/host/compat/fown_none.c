/* Descriptions without an owner, for a host test that links a kernel file
 * whose calls set, read or signal one (rach2/sys/fs/fowner.h). */
#include "fs/fowner.h"
#include "lib/kerrno.h"

/** No description takes an owner: -ENOMEM, as with no memory for one. */
int32_t fown_set(struct open_file *ofd, int type, int who)
{
    (void)ofd;
    (void)type;
    (void)who;
    return -ENOMEM;
}

/** No description has one. */
uint32_t fown_read(const struct open_file *ofd, int *type)
{
    (void)ofd;
    *type = FOWN_THREAD;
    return 0;
}

/** Take a reference to nothing. */
struct fown *fown_get(struct fown *f)
{
    return f;
}

/** Drop none. */
void fown_put(struct fown *f)
{
    (void)f;
}

/** Owe nobody a signal. */
void fown_owe_urgent(struct fown *f)
{
    (void)f;
}

/** No signal is owed: nothing to wait for. */
void fown_wait_sent(const struct fown *f)
{
    (void)f;
}

/** No signal is owed. */
void fown_post(struct fown *owed)
{
    (void)owed;
}
