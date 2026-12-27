/*
 * memory_wait_host.h: the wait for memory that a test decides, for a row whose
 * heap or whose device's memory is short for a while.
 */
#ifndef MEMORY_WAIT_HOST_H
#define MEMORY_WAIT_HOST_H

/* Called at each wait for memory, when a test sets it: a row ends the shortage
 * in it. Returns 1 to have the request made again, or 0 to have it given up, as
 * a victim of the OOM killer gives it up. Every wait is given up while it is
 * NULL. */
extern int (*memory_wait_host)(void);

#endif
