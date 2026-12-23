/* The index of a process's children (proc/process.h) for a host test of one
 * thread: made anew at each call from the test's `proc_list`. */
#include "proc/process.h"

/** The first record on the list whose parent is `ppid`, or NULL, with the
 * others behind it by `ppid_link` in the list's order. */
process_t *proc_children(uint32_t ppid)
{
    process_t *first = NULL, *last = NULL, *p;

    for (p = proc_list; p; p = p->next) {
        if (ppid == 0 || p->parent_pid != ppid) {
            continue;
        }
        p->ppid_link.next = NULL;
        if (last) {
            last->ppid_link.next = p;
        } else {
            first = p;
        }
        last = p;
    }
    return first;
}
