/*
 * refusal.h: the end of a system call that was refused memory and that tells
 * its program so by another error than ENOMEM.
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

#endif
