/* The copies of a file's buffer (mm/usercopy.h) for a host test in which
 * every buffer is the kernel's own memory, so that no page is ever missing. */
#include "../../../rach2/sys/mm/usercopy.h"
#include "../../../rach2/sys/lib/kstring.h"

/** Copy all `n` bytes, or zeros for a null `src`: 0 left. */
size_t copy_to_buffer(void *dst, const void *src, size_t n, int fault)
{
    (void)fault;
    if (src) {
        k_memcpy(dst, src, n);
    } else {
        k_memset(dst, 0, n);
    }
    return 0;
}

/** Copy all `n` bytes: 0 left. */
size_t copy_from_buffer(void *dst, const void *src, size_t n, int fault)
{
    (void)fault;
    k_memcpy(dst, src, n);
    return 0;
}
