/**
 * ext4_hash.c: the hashes of names that a directory's index is sorted by, as
 * Linux's fs/ext4/hash.c has them. They are the format's: a name hashed
 * otherwise is looked for in the wrong block.
 */
#include "ext2_internal.h"

/* The superblock's fields for the hashes, from its start. */
#define SB_HASH_SEED    236
#define SB_HASH_VERSION 252
#define SB_FLAGS        352

/* The bit of `s_flags` of a volume first written where a char has no sign. */
#define FLAG_UNSIGNED_HASH 2u

/**
 * Read into `seed` what the superblock at `super` says of the hashes. Of its
 * two bits for the sign of a name's bytes only the unsigned one is asked: a
 * volume with neither was made before there were any, and on x86, where a char
 * is signed, Linux takes it for signed too.
 */
void ext4_hash_seed_read(struct ext4_hash_seed *seed, const uint8_t *super)
{
    uint32_t i;

    for (i = 0; i < 4; i++) {
        seed->word[i] = ext2_le32(super + SB_HASH_SEED + i * 4);
    }
    seed->version = super[SB_HASH_VERSION];
    seed->unsigned_char = (ext2_le32(super + SB_FLAGS) & FLAG_UNSIGNED_HASH) != 0;
}

/** The value of byte `c` of a name, which is negative from 128 on when the
 * volume counts bytes as signed. */
static uint32_t name_byte(const struct ext4_hash_seed *seed, char c)
{
    uint32_t byte = (uint8_t)c;

    return byte >= 128 && !seed->unsigned_char ? byte - 256u : byte;
}

/** The oldest hash, of ext3's first indexes. */
static uint32_t hash_legacy(const struct ext4_hash_seed *seed, const char *name, uint32_t len)
{
    uint32_t hash, last = 0x12A3FE2Du, before = 0x37ABE8F9u, i;

    for (i = 0; i < len; i++) {
        hash = before + (last ^ (name_byte(seed, name[i]) * 7152373u));
        if (hash & 0x80000000u) {
            hash -= 0x7FFFFFFFu;
        }
        before = last;
        last = hash;
    }
    return last << 1;
}

/** Fill the `words` words at `in` with the next bytes of a name, `len` of which
 * are left at `name`: four to a word, the first in its high byte, and for the
 * words or bytes the name has no more for, the length in each byte. */
static void hash_input(const struct ext4_hash_seed *seed, const char *name, uint32_t len,
                       uint32_t *in, uint32_t words)
{
    uint32_t pad = (len & 0xFFu) * 0x01010101u, i, at;

    for (i = 0; i < words; i++) {
        in[i] = pad;
        for (at = i * 4; at < i * 4 + 4 && at < len; at++) {
            in[i] = (in[i] << 8) + name_byte(seed, name[at]);
        }
    }
}

/** Mix the four words at `in` into the first two of `state`: the Tiny
 * Encryption Algorithm of Wheeler and Needham with `in` as the key and 16
 * rounds. */
static void mix_tea(uint32_t *state, const uint32_t *in)
{
    uint32_t a = state[0], b = state[1], sum = 0;
    int round;

    for (round = 0; round < 16; round++) {
        sum += 0x9E3779B9u;
        a += ((b << 4) + in[0]) ^ (b + sum) ^ ((b >> 5) + in[1]);
        b += ((a << 4) + in[2]) ^ (a + sum) ^ ((a >> 5) + in[3]);
    }
    state[0] += a;
    state[1] += b;
}

/** Mix the eight words at `in` into the four of `state`: the three rounds of
 * MD4 (RFC 1320) with half its steps each. */
static void mix_half_md4(uint32_t *state, const uint32_t *in)
{
    static const uint8_t order[3][8] = {
        {0, 1, 2, 3, 4, 5, 6, 7}, {1, 3, 5, 7, 0, 2, 4, 6}, {3, 7, 2, 6, 1, 5, 0, 4}};
    static const uint8_t turn[3][4] = {{3, 7, 11, 19}, {3, 5, 9, 13}, {3, 9, 11, 15}};
    static const uint32_t add[3] = {0, 0x5A827999u, 0x6ED9EBA1u};
    uint32_t v[4], p, q, r, f, *to;
    uint32_t round, step;

    k_memcpy(v, state, sizeof(v));
    for (round = 0; round < 3; round++) {
        for (step = 0; step < 8; step++) {
            to = &v[(4 - step % 4) % 4];
            p = v[(5 - step % 4) % 4];
            q = v[(6 - step % 4) % 4];
            r = v[(7 - step % 4) % 4];
            f = round == 0 ? r ^ (p & (q ^ r)) : round == 1 ? (p & q) + ((p ^ q) & r) : p ^ q ^ r;
            f += *to + in[order[round][step]] + add[round];
            *to = f << turn[round][step % 4] | f >> (32 - turn[round][step % 4]);
        }
    }
    for (step = 0; step < 4; step++) {
        state[step] += v[step];
    }
}

/**
 * The hash of the `len` bytes of `name` into `*hash`, by the EXT4_HASH_
 * `version` and the volume's `seed`. The lowest bit of `major` is left clear,
 * since an index uses it to say that a hash goes on from the block before, and
 * the last value is kept for the end of a directory (EXT4_HASH_END). 0, or
 * -EINVAL for a version there is none of.
 */
int ext4_name_hash(const struct ext4_hash_seed *seed, uint32_t version, const char *name,
                   uint32_t len, struct ext4_name_hash *hash)
{
    uint32_t state[4] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u};
    uint32_t in[8], words = version == EXT4_HASH_TEA ? 4 : 8, at;

    if (version > EXT4_HASH_TEA) {
        return -EINVAL;
    }
    if (seed->word[0] | seed->word[1] | seed->word[2] | seed->word[3]) {
        k_memcpy(state, seed->word, sizeof(state));
    }
    hash->minor = 0;
    if (version == EXT4_HASH_LEGACY) {
        hash->major = hash_legacy(seed, name, len);
    } else {
        for (at = 0; at < len; at += words * 4) {
            hash_input(seed, name + at, len - at, in, words);
            if (version == EXT4_HASH_TEA) {
                mix_tea(state, in);
            } else {
                mix_half_md4(state, in);
            }
        }
        hash->major = state[version == EXT4_HASH_TEA ? 0 : 1];
        hash->minor = state[version == EXT4_HASH_TEA ? 1 : 2];
    }
    hash->major &= ~1u;
    if (hash->major == EXT4_HASH_END) {
        hash->major = EXT4_HASH_END - 2;
    }
    return 0;
}
