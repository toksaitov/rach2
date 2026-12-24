/*
 * jbd2_commit.c: the commit of a journal's transactions, the thread that makes
 * it, and the journal's beginning, end and abort (jbd2.h).
 */

#include "jbd2.h"
#include "../lib/kerrno.h"

int jbd2_open(const struct jbd2_setup *setup, struct jbd2 **out)
{
    (void)setup;
    *out = 0;
    return -EOPNOTSUPP;
}

int jbd2_commit_wait(struct jbd2 *j, uint32_t tid)
{
    (void)j;
    (void)tid;
    return -EOPNOTSUPP;
}
