#ifndef SPARSE_HOST_H
#define SPARSE_HOST_H

/*
 * A file of many tebibytes for a host test's disk (sparse_host.c), of which
 * only the pages that are written take memory. The header includes nothing, as
 * fixdir_host.h does not.
 */

/**
 * Make a file of `bytes` bytes, all zero, and map it whole: the map, with a
 * path by which another program opens the same file in `path` of `room` bytes,
 * or NULL when the host has no such file. The path is good while the test runs.
 */
unsigned char *sparse_make(unsigned long long bytes, char *path, unsigned long room);

/** Unmap and remove the file of `sparse_make`, one at a time. */
void sparse_free(unsigned char *map, unsigned long long bytes);

#endif /* SPARSE_HOST_H */
