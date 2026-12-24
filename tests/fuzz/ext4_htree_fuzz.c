/**
 * Fuzz harness for the indexed directories (rach2/sys/fs/ext4_htree.c): the
 * input is a directory, which nothing reads yet.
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
