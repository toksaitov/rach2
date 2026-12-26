/* What a program of one thread asks of its queues of work (work_one.c). */
#ifndef _WORK_ONE_H_
#define _WORK_ONE_H_

/** Whether a work waits in the shared queue. */
int work_one_waits(void);

/* While set, asked at each work queued in the shared queue: with 1 the work
 * runs at once and does not wait, as another processor's thread would run it
 * before the caller goes on. The work must not need what the caller holds. */
extern int (*work_one_early)(void);

/** Run each work that waits in the shared queue, in the order queued, once: one
 * that it queues again waits for the next call. */
void work_one_run(void);

#endif
