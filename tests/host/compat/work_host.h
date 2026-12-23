/* What compat/work_host.c gives a test beside the calls of work.h. */
#ifndef WORK_HOST_H
#define WORK_HOST_H

/** Run each work whose time has come, in the order queued, those that these
 * queue too, but none more than twice, so that one which queues itself for
 * ever ends the pass. */
void works_pass(void);

#endif
