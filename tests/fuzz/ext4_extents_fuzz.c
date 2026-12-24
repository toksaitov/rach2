/**
 * Fuzz harness for the extent trees (rach2/sys/fs/ext4_extents.c): the input
 * is a block of one, which nothing reads yet.
 *
 * fuzz-deps:
 */
#include "../fuzz/fuzz.h"

/** Take the input and do nothing with it. */
int LLVMFuzzerTestOneInput(const unsigned char *data, unsigned long size)
{
    (void)data;
    (void)size;
    return 0;
}
