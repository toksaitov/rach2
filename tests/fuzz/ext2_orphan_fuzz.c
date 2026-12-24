/**
 * Fuzz harness for the orphan file (rach2/sys/fs/ext2_orphan.c): the input is a
 * block of it, which nothing reads yet.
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
