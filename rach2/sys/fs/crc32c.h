/*
 * crc32c.h: the CRC-32C of the reflected polynomial 0x82f63b78, Castagnoli's,
 * which ext4 and its journal keep over their metadata. It keeps no state but
 * its tables, so it may run in any context, and compiles hosted.
 */
#ifndef _CRC32C_H_
#define _CRC32C_H_

#include "../lib/kint.h"

/**
 * Carry the CRC `crc` over the `len` bytes at `p`, with no inversion at either
 * end, as Linux's `crc32c` and e2fsprogs's `ext2fs_crc32c_le` do: a checksum
 * on a volume starts at ~0u or at a seed that did, and is stored as it comes
 * out. The CRC-32C of other formats, iSCSI's among them, is
 * `~crc32c(~0u, p, len)`. Without the processor's instruction (`crc32c_use`)
 * the first call fills 8 KiB of tables.
 */
uint32_t crc32c(uint32_t crc, const void *p, uint32_t len);

/** Have every later `crc32c` run `by`, the same function by an instruction of
 * the processor (`arch_crc32c`), or the tables again for NULL. The kernel calls
 * it at boot, on one processor. */
void crc32c_use(uint32_t (*by)(uint32_t crc, const void *p, uint32_t len));

#endif
