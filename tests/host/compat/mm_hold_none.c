/* The holds of an address space's record (mm/mm.h) for a host test whose
 * spaces are its own and outlive every range registered on them. */
#include "../../../rach2/sys/mm/mm.h"

/** Nothing: the test frees no record. */
void mm_hold(struct mm *mm)
{
    (void)mm;
}

/** Nothing, as `mm_hold`. */
void mm_unhold(struct mm *mm)
{
    (void)mm;
}
