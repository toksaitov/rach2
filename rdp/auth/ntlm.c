/*
 * ntlm.c: the hashes of NTLMv2 that rdpd computes from a user's RDP
 * credential: MD4, the NT hash, NTOWFv2, and the check of a response.
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/crypto.h>

#include "auth.h"

/* MD4's round functions and its step, as RFC 1320 gives them. */
#define MD4_F(x, y, z)                   (((x) & (y)) | (~(x) & (z)))
#define MD4_G(x, y, z)                   (((x) & (y)) | ((x) & (z)) | ((y) & (z)))
#define MD4_H(x, y, z)                   ((x) ^ (y) ^ (z))
#define MD4_ROT(x, s)                    (((x) << (s)) | ((x) >> (32 - (s))))
#define MD4_STEP(f, a, b, c, d, x, s, k) ((a) = MD4_ROT((a) + f((b), (c), (d)) + (x) + (k), (s)))

/** Run MD4's three rounds over one 64-byte block. */
static void md4_block(uint32_t st[4], const uint8_t *p)
{
    static const int r2[16] = {0, 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, 3, 7, 11, 15};
    static const int r3[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
    static const int s1[4] = {3, 7, 11, 19}, s2[4] = {3, 5, 9, 13}, s3[4] = {3, 9, 11, 15};
    uint32_t x[16], a = st[0], b = st[1], c = st[2], d = st[3], t;
    int i;

    for (i = 0; i < 16; i++)
        x[i] = (uint32_t)p[i * 4] | (uint32_t)p[i * 4 + 1] << 8 | (uint32_t)p[i * 4 + 2] << 16 |
               (uint32_t)p[i * 4 + 3] << 24;
    for (i = 0; i < 16; i++) {
        MD4_STEP(MD4_F, a, b, c, d, x[i], s1[i % 4], 0u);
        t = d, d = c, c = b, b = a, a = t;
    }
    for (i = 0; i < 16; i++) {
        MD4_STEP(MD4_G, a, b, c, d, x[r2[i]], s2[i % 4], 0x5a827999u);
        t = d, d = c, c = b, b = a, a = t;
    }
    for (i = 0; i < 16; i++) {
        MD4_STEP(MD4_H, a, b, c, d, x[r3[i]], s3[i % 4], 0x6ed9eba1u);
        t = d, d = c, c = b, b = a, a = t;
    }
    st[0] += a;
    st[1] += b;
    st[2] += c;
    st[3] += d;
}

/** MD4 of `len` bytes. OpenSSL 3 keeps MD4 in its legacy provider. */
void rdp_md4(const void *data, size_t len, uint8_t out[16])
{
    uint32_t st[4] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u};
    const uint8_t *p = data;
    uint8_t tail[128];
    uint64_t bits = (uint64_t)len * 8;
    size_t rest, padded, i;

    for (; len >= 64; len -= 64, p += 64)
        md4_block(st, p);
    rest = len;
    memset(tail, 0, sizeof(tail));
    memcpy(tail, p, rest);
    tail[rest] = 0x80;
    padded = rest < 56 ? 64 : 128;
    for (i = 0; i < 8; i++)
        tail[padded - 8 + i] = (uint8_t)(bits >> (8 * i));
    md4_block(st, tail);
    if (padded == 128)
        md4_block(st, tail + 64);
    for (i = 0; i < 16; i++)
        out[i] = (uint8_t)(st[i / 4] >> (8 * (i % 4)));
    OPENSSL_cleanse(tail, sizeof(tail));
}

/**
 * Append the UTF-16LE form of UTF-8 `s` to `out`, which has room for
 * 2 * strlen(s) * 2 bytes, upper-casing ASCII when `upper`. Returns the
 * bytes written, or -EINVAL when `s` is not UTF-8.
 */
static long utf16le(const char *s, int upper, uint8_t *out)
{
    const unsigned char *p = (const unsigned char *)s;
    long n = 0;

    while (*p) {
        uint32_t c;
        int more;

        if (*p < 0x80) {
            c = *p++;
            more = 0;
        } else if ((*p & 0xe0) == 0xc0) {
            c = *p++ & 0x1f;
            more = 1;
        } else if ((*p & 0xf0) == 0xe0) {
            c = *p++ & 0x0f;
            more = 2;
        } else if ((*p & 0xf8) == 0xf0) {
            c = *p++ & 0x07;
            more = 3;
        } else {
            return -EINVAL;
        }
        while (more--) {
            if ((*p & 0xc0) != 0x80)
                return -EINVAL;
            c = c << 6 | (*p++ & 0x3f);
        }
        if (c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff))
            return -EINVAL;
        if (upper && c >= 'a' && c <= 'z')
            c -= 'a' - 'A';
        if (c >= 0x10000) {
            uint32_t v = c - 0x10000;
            uint32_t hi = 0xd800 | (v >> 10), lo = 0xdc00 | (v & 0x3ff);

            out[n++] = (uint8_t)hi;
            out[n++] = (uint8_t)(hi >> 8);
            out[n++] = (uint8_t)lo;
            out[n++] = (uint8_t)(lo >> 8);
        } else {
            out[n++] = (uint8_t)c;
            out[n++] = (uint8_t)(c >> 8);
        }
    }
    return n;
}

/** MD4 of the password's UTF-16LE form. */
int rdp_nt_hash(const char *password, uint8_t out[16])
{
    size_t len = strlen(password);
    uint8_t *u = malloc(len * 4 + 1);
    long n;

    if (!u)
        return -ENOMEM;
    n = utf16le(password, 0, u);
    if (n >= 0)
        rdp_md4(u, (size_t)n, out);
    OPENSSL_cleanse(u, len * 4 + 1);
    free(u);
    return n < 0 ? (int)n : 0;
}

/** HMAC-MD5 of `len` bytes under a 16-byte key. Returns 0 or -EIO. */
static int hmac_md5(const uint8_t key[16], const uint8_t *data, size_t len, uint8_t out[16])
{
    unsigned int outlen = 16;

    if (!HMAC(EVP_md5(), key, 16, data, len, out, &outlen) || outlen != 16)
        return -EIO;
    return 0;
}

/** Check NTProofStr and give the SessionBaseKey. */
int rdp_ntlmv2_check(const uint8_t nthash[16], const char *user, const char *domain,
                     const uint8_t *proof, size_t proof_len, const uint8_t ntproofstr[16],
                     uint8_t basekey[16])
{
    size_t room = (strlen(user) + strlen(domain)) * 4 + 1;
    uint8_t *name = malloc(room);
    uint8_t ntowf[16], mine[16];
    long a, b;
    int err = 0, ok = 0;

    if (!name)
        return -ENOMEM;
    a = utf16le(user, 1, name);
    b = a < 0 ? -EINVAL : utf16le(domain, 0, name + a);
    if (a < 0 || b < 0)
        err = -EINVAL;
    if (!err)
        err = hmac_md5(nthash, name, (size_t)(a + b), ntowf);
    if (!err)
        err = hmac_md5(ntowf, proof, proof_len, mine);
    if (!err && CRYPTO_memcmp(mine, ntproofstr, 16) == 0) {
        err = hmac_md5(ntowf, ntproofstr, 16, basekey);
        ok = err == 0;
    }
    OPENSSL_cleanse(ntowf, sizeof(ntowf));
    OPENSSL_cleanse(name, room);
    free(name);
    return err ? err : ok;
}
