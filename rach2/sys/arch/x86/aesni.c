/*
 * aesni.c: the AES instructions for lib/aes.c, as ../arch.h declares them,
 * on four blocks at a time so that the processor overlaps their rounds.
 */

#include "../arch.h"

/* The registers the calls change. The kernel compiles with no SSE register
 * in use, so it names none; a hosted build, whose compiler may keep values
 * in them, defines the list before it includes this file. */
#ifndef AES_NI_CLOBBERS
#define AES_NI_CLOBBERS
#endif

/*
 * The AES instructions are given as bytes, which TinyCC's assembler lacks:
 * 66 0F 38 then DC for AESENC, DD for AESENCLAST, DE for AESDEC and DF for
 * AESDECLAST, and a ModRM byte whose register field is the state, %xmm0 to
 * %xmm3, and whose r/m field is the round key, %xmm4: C4, CC, D4 or DC.
 */
#define OP4(op)                            \
    ".byte 0x66,0x0f,0x38," op ",0xc4\n\t" \
    ".byte 0x66,0x0f,0x38," op ",0xcc\n\t" \
    ".byte 0x66,0x0f,0x38," op ",0xd4\n\t" \
    ".byte 0x66,0x0f,0x38," op ",0xdc\n\t"

/* One round of the four states with the instruction `op`, its key at byte
 * `off` of the keys in %1. */
#define ROUND(off, op) "movups " #off "(%1), %%xmm4\n\t" OP4(op)

/* Rounds 1 to 13 of AES-256. */
#define MIDDLE(op)                                                                         \
    ROUND(16, op)                                                                          \
    ROUND(32, op)                                                                          \
    ROUND(48, op)                                                                          \
    ROUND(64, op) ROUND(80, op) ROUND(96, op) ROUND(112, op) ROUND(128, op) ROUND(144, op) \
        ROUND(160, op) ROUND(176, op) ROUND(192, op) ROUND(208, op)

/* Load the four blocks at %0 and XOR round key 0 into each. */
#define LOAD                    \
    "movups (%0), %%xmm0\n\t"   \
    "movups 16(%0), %%xmm1\n\t" \
    "movups 32(%0), %%xmm2\n\t" \
    "movups 48(%0), %%xmm3\n\t" \
    "movups (%1), %%xmm4\n\t"   \
    "pxor %%xmm4, %%xmm0\n\t"   \
    "pxor %%xmm4, %%xmm1\n\t"   \
    "pxor %%xmm4, %%xmm2\n\t"   \
    "pxor %%xmm4, %%xmm3\n\t"

/* Store the four states at %0. */
#define STORE                   \
    "movups %%xmm0, (%0)\n\t"   \
    "movups %%xmm1, 16(%0)\n\t" \
    "movups %%xmm2, 32(%0)\n\t" \
    "movups %%xmm3, 48(%0)\n\t"

void arch_aes_begin(uint8_t *save)
{
    __asm__ __volatile__("movups %%xmm0, (%0)\n\t"
                         "movups %%xmm1, 16(%0)\n\t"
                         "movups %%xmm2, 32(%0)\n\t"
                         "movups %%xmm3, 48(%0)\n\t"
                         "movups %%xmm4, 64(%0)"
                         :
                         : "r"(save)
                         : "memory");
}

void arch_aes_end(const uint8_t *save)
{
    __asm__ __volatile__("movups (%0), %%xmm0\n\t"
                         "movups 16(%0), %%xmm1\n\t"
                         "movups 32(%0), %%xmm2\n\t"
                         "movups 48(%0), %%xmm3\n\t"
                         "movups 64(%0), %%xmm4"
                         :
                         : "r"(save)
                         : "memory" AES_NI_CLOBBERS);
}

void arch_aes_encrypt4(const uint8_t *ek, uint8_t *b)
{
    __asm__ __volatile__(LOAD MIDDLE("0xdc") ROUND(224, "0xdd") STORE
                         :
                         : "r"(b), "r"(ek)
                         : "memory" AES_NI_CLOBBERS);
}

void arch_aes_decrypt4(const uint8_t *dk, uint8_t *b)
{
    __asm__ __volatile__(LOAD MIDDLE("0xde") ROUND(224, "0xdf") STORE
                         :
                         : "r"(b), "r"(dk)
                         : "memory" AES_NI_CLOBBERS);
}
