/* syncwalk: what an fsync of a directory costs with many files in the name
 * cache.
 *
 * It makes as many files as its argument says on an empty ext2 file system,
 * which it mounts from /dev/disk0 on /mnt, and times 40 fsyncs of one
 * directory, each after a change of a file's mode, once with 1,000 files made
 * and once with them all. Such an fsync writes the whole device. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define EACH  1000 /* files in a directory */
#define TIMES 40

/** The monotonic clock, in milliseconds. */
static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

/** The order of two times, for qsort. */
static int by_time(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;

    return (x > y) - (x < y);
}

/** Time the fsyncs of the first directory with `files` files made. */
static void measure(int files)
{
    double took[TIMES];
    char path[64];
    int i, dir = open("/mnt/d0", O_RDONLY);

    sync();
    for (i = 0; i < TIMES; i++) {
        snprintf(path, sizeof(path), "/mnt/d0/f%d", i);
        chmod(path, 0600 + (mode_t)(i % 8));
        took[i] = now();
        if (fsync(dir) != 0) {
            perror("syncwalk: fsync");
        }
        took[i] = now() - took[i];
    }
    close(dir);
    qsort(took, TIMES, sizeof(took[0]), by_time);
    printf("syncwalk: %d files: middle %.3f ms, longest %.3f ms\n", files, took[TIMES / 2],
           took[TIMES - 1]);
}

int main(int argc, char **argv)
{
    int files = argc > 1 ? atoi(argv[1]) : EACH, i, fd;
    char path[64];

    if (mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0) {
        perror("syncwalk: mount");
        return 1;
    }
    for (i = 0; i < files; i++) {
        if (i % EACH == 0) {
            snprintf(path, sizeof(path), "/mnt/d%d", i / EACH);
            mkdir(path, 0755);
        }
        snprintf(path, sizeof(path), "/mnt/d%d/f%d", i / EACH, i % EACH);
        fd = open(path, O_CREAT | O_WRONLY, 0644);
        if (fd < 0) {
            perror(path);
            return 1;
        }
        close(fd);
        if (i + 1 == EACH || i + 1 == files) {
            measure(i + 1);
        }
    }
    umount("/mnt");
    return 0;
}
