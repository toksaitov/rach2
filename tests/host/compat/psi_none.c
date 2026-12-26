/* Pressure stall information for a host test that counts no stalls
 * (mm/psi.h): every mark is taken and given back with nothing counted. */
#include "../../../rach2/sys/mm/psi.h"

/** Mark a memory stall: nothing counted. */
void psi_memstall_enter(unsigned long *pflags)
{
    *pflags = 1;
}

/** End a memory stall. */
void psi_memstall_leave(unsigned long *pflags)
{
    (void)pflags;
}

/** Mark a memory stall for a group's limit: nothing counted. */
void psi_memstall_limit_enter(unsigned long *pflags)
{
    *pflags = 1;
}

/** End a memory stall for a group's limit. */
void psi_memstall_limit_leave(unsigned long *pflags)
{
    (void)pflags;
}

/** Mark a sleep inside a memory stall: nothing counted. */
int psi_memsleep_enter(void)
{
    return 0;
}

/** End a sleep inside a memory stall. */
void psi_memsleep_leave(int token)
{
    (void)token;
}

/** Mark a wait for a disk: nothing counted. */
int psi_io_enter(void)
{
    return 1;
}

/** End a wait for a disk. */
void psi_io_leave(int token)
{
    (void)token;
}

/** No unit to judge. */
void psi_units_judge(void (*judge)(uint32_t unit, uint32_t full, struct psi_hold *hold, void *arg),
                     void *arg)
{
    (void)judge;
    (void)arg;
}

/** Every thread is in the one unit. */
int psi_unit_holds(uint32_t unit, const struct process *p)
{
    (void)unit;
    (void)p;
    return 1;
}

/** Nothing to follow. */
void psi_sched_note(struct process *p)
{
    (void)p;
}
