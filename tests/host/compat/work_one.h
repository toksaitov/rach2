/* What a program of one thread asks of its queues of work (work_one.c). */
#ifndef _WORK_ONE_H_
#define _WORK_ONE_H_

/** Whether a work waits in the shared queue. */
int work_one_waits(void);

/** Run each work that waits in the shared queue, in the order queued, once: one
 * that it queues again waits for the next call. */
void work_one_run(void);

#endif
