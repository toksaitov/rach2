/* Print a local value for the CLion debugger to inspect. */

#include <stdio.h>

/** Print the result of the calculation and return zero. */
int
main(void)
{
    int value;

    value = 6 * 7;
    printf("%d\n", value);
    return 0;
}
