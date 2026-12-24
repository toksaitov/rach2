/* A sleeping lock (fs/sleeplock.h) for a host test of one thread: it is always
 * free or the caller's, so a take never waits. A give without a take ends the
 * test, and so does a lock left held at the end (`sleep_locks_held`). */
#include "../../../rach2/sys/fs/sleeplock.h"

extern int printf(const char *fmt, ...);
extern void exit(int status);

/* The takes not yet given back, over every lock. */
int sleep_locks_held;

/** Make `l` a free lock. */
void sleep_lock_init(struct sleep_lock *l, struct sleep_lock_record *record, int flags)
{
    l->depth = 0;
    l->record = record;
    l->flags = flags;
}

/** Take `l`, once more by depth when it is held. */
void sleep_lock_take(struct sleep_lock *l)
{
    l->depth++;
    sleep_locks_held++;
}

/** `sleep_lock_take`, which never waits: 0. */
int sleep_lock_take_until(struct sleep_lock *l, uint64_t until)
{
    (void)until;
    sleep_lock_take(l);
    return 0;
}

/** Give back one take of `l`. */
void sleep_lock_give(struct sleep_lock *l)
{
    if (l->depth == 0) {
        printf("sleep_lock_give: a lock nobody holds\n");
        exit(1);
    }
    l->depth--;
    sleep_locks_held--;
}
