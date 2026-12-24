/* ends.c: an init that ends at once and leaves a child behind, for ends.py,
 * which starts it from the kernel's own shell. */
#include <stdlib.h>
#include <unistd.h>
int main(void)
{
    if (fork() == 0) { usleep(100000); _exit(0); }
    write(1, "ends: begun\n", 12);
    exit(3);
}
