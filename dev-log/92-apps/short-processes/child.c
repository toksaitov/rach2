/* Report the time at which the new program reaches main. */
#include <time.h>
#include <unistd.h>

/** Send the end of loader initialization to the parent and exit. */
int main(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) ||
        write(4, &now, sizeof(now)) != sizeof(now))
        return 1;
    return 0;
}
