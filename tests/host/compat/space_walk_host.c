/* The walk over the processes' address spaces (mm/mm.h) for a host test of one
 * thread: the kernel's own over the test's `proc_list`, without the counts of
 * the records and the spaces, which nothing ends meanwhile. */
#include "mm/mm.h"
#include "proc/process.h"

/** Begin a walk that marks what it gives with `mark` at `member`. */
void space_walk_begin(struct space_walk *w, size_t member, uint32_t mark)
{
    w->at = NULL;
    w->mm = NULL;
    w->member = member;
    w->mark = mark;
}

/** The next space that has a directory and lacks the walk's mark, or NULL. */
struct mm *space_walk_next(struct space_walk *w)
{
    process_t *p = w->at ? w->at->next : proc_list;
    uint32_t *mark;

    for (; p; p = p->next) {
        mark = p->mm ? (uint32_t *)(void *)((char *)p->mm + w->member) : NULL;
        if (mark && p->mm->dir && *mark != w->mark) {
            *mark = w->mark;
            break;
        }
    }
    w->at = p;
    w->mm = p ? p->mm : NULL;
    return w->mm;
}

/** End the walk, which holds nothing. */
void space_walk_end(struct space_walk *w)
{
    w->at = NULL;
    w->mm = NULL;
}
