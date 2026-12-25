/* sparse_host.c: a file of many tebibytes for a host test's disk. It is in
 * memory, since the file system of a disk may have no file of 16 TiB. */
#define _GNU_SOURCE
#include "sparse_host.h"

#ifdef __linux__
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

static int sparse_fd = -1;

unsigned char *sparse_make(unsigned long long bytes, char *path, unsigned long room)
{
    void *map = MAP_FAILED;

    sparse_fd = memfd_create("rach2-sparse", MFD_CLOEXEC);
    if (sparse_fd >= 0 && ftruncate(sparse_fd, (off_t)bytes) == 0) {
        map = mmap(0, bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, sparse_fd, 0);
    }
    if (map == MAP_FAILED) {
        sparse_free(0, 0);
        return 0;
    }
    snprintf(path, room, "/proc/%ld/fd/%d", (long)getpid(), sparse_fd);
    return map;
}

void sparse_free(unsigned char *map, unsigned long long bytes)
{
    if (map) {
        munmap(map, bytes);
    }
    if (sparse_fd >= 0) {
        close(sparse_fd);
    }
    sparse_fd = -1;
}
#else
unsigned char *sparse_make(unsigned long long bytes, char *path, unsigned long room)
{
    (void)bytes;
    (void)path;
    (void)room;
    return 0;
}

void sparse_free(unsigned char *map, unsigned long long bytes)
{
    (void)map;
    (void)bytes;
}
#endif
