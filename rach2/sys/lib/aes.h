/*
 * aes.h: AES-256 (FIPS 197) and XTS-AES-256 (IEEE 1619), for swap, which
 * encrypts each page it writes to a slot (mm/swap.c).
 */
#ifndef _AES_H_
#define _AES_H_

#include "kint.h"

/*
 * Two codes compute the cipher. The portable one is bitsliced, as BearSSL's
 * aes_ct is: it looks up no table, so its time and the cache lines it
 * touches do not depend on the key or the data. Where the processor has
 * AES-NI and its SSE registers are on, the instructions compute it instead
 * (`arch_aes_encrypt4` in arch/arch.h), some twenty times faster, with the
 * registers they use kept and put back around each data unit, so that the
 * running thread's own stay as they were.
 *
 * Nothing here sleeps or takes a lock; a key is its caller's to keep from
 * changing under a use. The file compiles hosted, where a host test runs
 * both codes.
 */

/* An XTS key: two AES-256 keys, K1 for the data and K2 for the tweak. */
#define AES_XTS_KEY_LEN 64

/* An XTS key, expanded for both codes. */
struct aes_xts {
    uint32_t sk1[120]; /* K1's round keys, bitsliced: 8 words for each of 15 */
    uint32_t sk2[120]; /* K2's */
    uint8_t ek1[240];  /* K1's round keys for AESENC, 16 bytes for each */
    uint8_t dk1[240];  /* K1's for AESDEC, the inverse cipher's order */
    uint8_t ek2[240];  /* K2's for AESENC */
};

/**
 * Choose the code: AES-NI when `ni` is nonzero, the portable one when it is
 * 0. The caller answers for the processor: `ni` only where it has AES-NI
 * and its SSE registers are on. Returns the choice; the portable code is
 * the choice before the first call.
 */
int aes_use_ni(int ni);

/** Whether the AES-NI code is the one in use. */
int aes_ni(void);

/** Expand the AES_XTS_KEY_LEN bytes of `key`, K1 then K2, into `x`. The
 * caller wipes `key` after. */
void aes_xts_setkey(struct aes_xts *x, const uint8_t *key);

/** Clear every byte of `x`. */
void aes_xts_wipe(struct aes_xts *x);

/**
 * Encrypt the data unit of `len` bytes at `src` into `dst` with the key `x`
 * and the data unit's sequence number `unit`, the tweak, as IEEE 1619 does.
 * `len` is a multiple of 16; a unit with a partial block, which takes
 * ciphertext stealing, is not supported. `dst` may be `src`.
 */
void aes_xts_encrypt(const struct aes_xts *x, uint64_t unit, void *dst, const void *src,
                     uint32_t len);

/** Decrypt as `aes_xts_encrypt` encrypts. */
void aes_xts_decrypt(const struct aes_xts *x, uint64_t unit, void *dst, const void *src,
                     uint32_t len);

/**
 * Check the code in use against known answers: the AES-256 vector of FIPS
 * 197, appendix C.3, both ways, and vectors 10 and 14 of IEEE 1619, annex
 * B, each a data unit of 512 bytes, both ways. 0 when every answer is
 * right, otherwise the number of the first that is wrong.
 */
int aes_selftest(void);

#endif /* _AES_H_ */
