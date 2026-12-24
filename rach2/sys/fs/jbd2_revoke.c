/**
 * jbd2_revoke.c: the revokes of a journal: the blocks that no older
 * transaction may write again at a replay, since they were freed.
 */
#include "jbd2.h"
