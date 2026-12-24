/*
 * flushcost.c: give each flush of a QEMU guest's disk a fixed cost.
 *
 * Preloaded into QEMU, it takes fdatasync's place: the call sleeps the
 * microseconds that the text file named by FLUSHCOST holds, read anew each
 * time, so that the cost can change while the guest runs, and syncs nothing.
 * The host's own disk then has no part in what a flush costs.
 */
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

int fdatasync(int fd)
{
    const char *path = getenv("FLUSHCOST");
    char text[16] = "";
    int f = path ? open(path, O_RDONLY | O_CLOEXEC) : -1;

    (void)fd;
    if (f >= 0) {
        if (read(f, text, sizeof(text) - 1) > 0 && atoi(text) > 0) {
            usleep((useconds_t)atoi(text));
        }
        close(f);
    }
    return 0;
}
