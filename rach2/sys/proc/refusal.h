/*
 * refusal.h: the end of a system call that was refused memory and that tells
 * its program so by another error than ENOMEM, and the wait of work that cannot
 * be undone, so that its call cannot run again.
 */

#ifndef REFUSAL_H
#define REFUSAL_H

#include "process.h"
#include "../lib/kerrno.h"
#include "../mm/pressure.h"

/**
 * What a system call that found no memory returns when Linux gives `error`,
 * negative, for it, as ENOLCK for a file lock: -ENOMEM when the refusal marked
 * the call (`call_refused`), so that it waits for reclaim and runs again
 * (`syscall_refused_again`), with `error` kept in the mark for the program once
 * the wait is over in vain; else `error`, at once. The call has changed nothing
 * or has undone it, and returns the value as it is. Not for a limit, whose
 * error is the caller's own.
 */
static __inline__ int32_t call_refused_as(int32_t error)
{
    if (!current_proc || !current_proc->call_refused) {
        return error;
    }
    current_proc->call_refused = (current_proc->call_refused & CALL_KIND) | (uint32_t)-error
                                                                                << CALL_ERRNO_SHIFT;
    return -ENOMEM;
}

/**
 * Keep `error`, negative, in the mark of a refusal as `call_refused_as` does,
 * and return `error` itself, for a layer whose callers judge it, as TCP sends
 * a segment again after ENOBUFS. The system call at the top turns it into its
 * own result with `call_refused_end`, by which it tells want of memory from a
 * full queue, which gives the same error and keeps nothing. Any context: an
 * interrupt handler's request changes no mark.
 */
static __inline__ int32_t call_refused_note(int32_t error)
{
    if (current_proc && current_proc->irq_depth == 0 && current_proc->call_refused) {
        current_proc->call_refused =
            (current_proc->call_refused & CALL_KIND) | (uint32_t)-error << CALL_ERRNO_SHIFT;
    }
    return error;
}

/** Whether `rc` is the error that the mark of the current thread's call keeps
 * (`call_refused_note`). */
static __inline__ int call_refused_is(int32_t rc)
{
    return rc < 0 && current_proc && current_proc->call_refused &&
           current_proc->call_refused >> CALL_ERRNO_SHIFT == (uint32_t)-rc;
}

/** What a system call returns that ends with `rc` from a layer that notes its
 * refusals (`call_refused_note`): the -ENOMEM with which it waits and runs
 * again for want of memory, else `rc`. */
static __inline__ int32_t call_refused_end(int32_t rc)
{
    return call_refused_is(rc) ? -ENOMEM : rc;
}

/** Take the mark off the current thread's call, which has sent or changed
 * something and is not to do so twice. Any context, as `call_refused_note`. */
static __inline__ void call_refused_forget(void)
{
    if (current_proc && current_proc->irq_depth == 0) {
        current_proc->call_refused = 0;
        current_proc->heap_refused = 0;
    }
}

/* The marks of a thread, kept around work that runs on its stack and is not
 * its call's, as the delivery of the loopback backlog. */
struct call_marks {
    uint32_t refused, heap, frame; /* its `call_refused`, `heap_refused` and `frame_refused` */
};

/** Keep the current thread's marks in `*was`. */
static __inline__ void call_marks_keep(struct call_marks *was)
{
    was->refused = current_proc ? current_proc->call_refused : 0;
    was->heap = current_proc ? current_proc->heap_refused : 0;
    was->frame = current_proc ? current_proc->frame_refused : 0;
}

/** Put back the marks that `call_marks_keep` kept in `*was`. */
static __inline__ void call_marks_put(const struct call_marks *was)
{
    if (current_proc) {
        current_proc->call_refused = was->refused;
        current_proc->heap_refused = was->heap;
        current_proc->frame_refused = was->frame;
    }
}

/** Forget what the running thread was refused so far, so that `refusal_wait`
 * goes by the next request alone. */
static __inline__ void refusals_forget(void)
{
    if (current_proc) {
        current_proc->call_refused = 0;
        current_proc->frame_refused = 0;
        current_proc->heap_refused = 0;
    }
}

/**
 * Whether work that was just refused memory asks again: once it has waited for
 * reclaim (`mem_call_wait`, whose `since` this is, 0 at first); 0 when nothing
 * was refused, for a thread that is ending, or after four seconds. For the part
 * of a call that has changed something and so cannot run again. With no
 * spinlock held and no lock that reclaim takes. May sleep.
 */
static __inline__ int refusal_wait(uint64_t *since)
{
    int again;

    if (!current_proc || !current_proc->call_refused) {
        return 0;
    }
    again = mem_call_wait(since) != 0;
    refusals_forget();
    return again;
}

/** `refusal_wait` for work whose loss outlasts its thread, which waits in one
 * that is ending and in the kernel's own too, and with `since` NULL without a
 * limit and whatever refused the request (`mem_work_wait`). */
static __inline__ int refusal_wait_work(uint64_t *since)
{
    int again;

    if (!current_proc || (since && !current_proc->call_refused)) {
        return 0;
    }
    again = mem_work_wait(since) != 0;
    refusals_forget();
    return again;
}

/** `refusal_wait` without a limit, for a call that has made what would stay
 * behind its error, as the file of an open: 1 once it has waited, past a
 * SIGKILL too, as Linux's allocator waits, and 0 for a victim of the OOM killer
 * and when the call was refused nothing, so that an -ENOMEM that a file
 * system's daemon answers stands. */
static __inline__ int refusal_wait_made(void)
{
    return current_proc && current_proc->call_refused && refusal_wait_work(NULL);
}

#endif
