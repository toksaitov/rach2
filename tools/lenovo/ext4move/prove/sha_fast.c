/**
 * sha_fast: utils/sha256.h by OpenSSL, which uses the processor's own
 * instructions, so that a thousand cuts take minutes. The volpeer that goes to
 * a machine has utils/sha256.c.
 */
#define OPENSSL_SUPPRESS_DEPRECATED
#include <openssl/sha.h>

#include "sha256.h"

/* The caller's state is large enough for OpenSSL's, which lies in it. */
typedef char fits[sizeof(SHA256_CTX) <= sizeof(struct sha256) ? 1 : -1];

/** Begin a digest. */
void sha256_init(struct sha256 *s)
{
    SHA256_Init((SHA256_CTX *)(void *)s);
}

/** Take `n` more bytes. */
void sha256_update(struct sha256 *s, const unsigned char *p, size_t n)
{
    SHA256_Update((SHA256_CTX *)(void *)s, p, n);
}

/** Finish, writing the 32 bytes of the digest. */
void sha256_final(struct sha256 *s, unsigned char out[32])
{
    SHA256_Final(out, (SHA256_CTX *)(void *)s);
}
