/*
 * crc32c.c: the CRC32 instruction of SSE4.2 for fs/crc32c.c, as ../arch.h
 * declares it. It works on general registers and touches none of SSE's.
 */

#include "../arch.h"

/*
 * The instruction is given as bytes, which TinyCC's assembler lacks: F2 0F 38
 * then F1 for four bytes at a time, or eight with the prefix 48, and F0 for
 * one, and a ModRM byte, 02: the CRC is in %eax and the bytes are at %edx.
 */
#if defined(__x86_64__)
#define CRC_WORD ".byte 0xf2,0x48,0x0f,0x38,0xf1,0x02"
#else
#define CRC_WORD ".byte 0xf2,0x0f,0x38,0xf1,0x02"
#endif
#define CRC_BYTE ".byte 0xf2,0x0f,0x38,0xf0,0x02"

uint32_t arch_crc32c(uint32_t crc, const void *bytes, uint32_t len)
{
    const uint8_t *p = (const uint8_t *)bytes;
    uintptr_t sum = crc;

    while (len >= sizeof(sum)) {
        __asm__ __volatile__(CRC_WORD : "+a"(sum) : "d"(p) : "memory");
        p += sizeof(sum);
        len -= sizeof(sum);
    }
    while (len > 0) {
        __asm__ __volatile__(CRC_BYTE : "+a"(sum) : "d"(p) : "memory");
        p++;
        len--;
    }
    return (uint32_t)sum;
}
