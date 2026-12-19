/* LZ4's block format, compression and safe decompression, as lz4.h
 * describes it. */
#include "lz4.h"

#define MINMATCH     4u  /* the shortest match */
#define LASTLITERALS 5u  /* the last bytes of a block, which are literals */
#define MFLIMIT      12u /* the last match starts this far from the end */
#define MAX_DISTANCE 65535u
#define ML_BITS      4u
#define ML_MASK      15u
#define RUN_MASK     15u
/* The search for a match steps one byte further each 64 misses in a row,
 * so that data with no matches is passed quickly. */
#define SKIP_TRIGGER 6u

/** The four bytes at `p`, least significant first. */
static uint32_t read32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/** The hash of the four bytes `v`, Knuth's multiplicative hash. */
static uint32_t hash4(uint32_t v)
{
    return (v * 2654435761u) >> (32u - LZ4_HASH_LOG);
}

/** The bytes from `ip` that equal those from `match`, stopping at `limit`. */
static size_t count_match(const uint8_t *ip, const uint8_t *match, const uint8_t *limit)
{
    const uint8_t *start = ip;

    while (ip < limit && *ip == *match) {
        ip++;
        match++;
    }
    return (size_t)(ip - start);
}

/** Copy `n` bytes from `src` to `dst`, which do not overlap. */
static void copy_bytes(uint8_t *dst, const uint8_t *src, size_t n)
{
    while (n--) {
        *dst++ = *src++;
    }
}

/** Write the count `n`, which is at least 15 and goes on from a token's
 * field, as bytes of 255 and a last one below it, at `op`: the next byte. */
static uint8_t *put_count(uint8_t *op, size_t n)
{
    for (; n >= 255u; n -= 255u) {
        *op++ = 255u;
    }
    *op++ = (uint8_t)n;
    return op;
}

/** Start a sequence at `op` with the `lit` literals at `anchor`, whose room
 * the caller has checked: its token, with a match length of 0, goes in
 * `*token`, and the result is the byte after the literals. */
static uint8_t *put_literals(uint8_t *op, uint8_t **token, const uint8_t *anchor, size_t lit)
{
    *token = op++;
    if (lit >= RUN_MASK) {
        **token = (uint8_t)(RUN_MASK << ML_BITS);
        op = put_count(op, lit - RUN_MASK);
    } else {
        **token = (uint8_t)(lit << ML_BITS);
    }
    copy_bytes(op, anchor, lit);
    return op + lit;
}

/** Write the last sequence, the literals from `anchor` to `iend`, at `op`
 * of a block that ends at `oend`: the end of the block, or NULL when it
 * does not fit. */
static uint8_t *last_literals(uint8_t *op, uint8_t *oend, const uint8_t *anchor,
                              const uint8_t *iend)
{
    size_t run = (size_t)(iend - anchor);
    uint8_t *token;

    if ((size_t)(oend - op) < run + 1u + (run + 255u - RUN_MASK) / 255u) {
        return NULL;
    }
    return put_literals(op, &token, anchor, run);
}

/**
 * The reference library's LZ4_compress_generic for one input in memory
 * with a 16-bit table: look for four bytes seen before through their hash,
 * stepping further after each 64 misses; extend a match back over the
 * literals before it and forward as far as it goes; write the literals and
 * the match as a sequence; and test the position right after a match before
 * searching again.
 */
size_t lz4_compress(struct lz4_state *st, const uint8_t *src, size_t len, uint8_t *dst, size_t cap)
{
    const uint8_t *ip = src, *anchor = src, *iend = src + len;
    const uint8_t *mflimit_plus_one, *matchlimit;
    uint8_t *op = dst, *oend = dst + cap;
    uint32_t forward_h, i;

    if (len > LZ4_MAX_INPUT) {
        return 0;
    }
    if (len < MFLIMIT + 1u) {
        op = last_literals(op, oend, anchor, iend);
        return op ? (size_t)(op - dst) : 0;
    }
    mflimit_plus_one = iend - MFLIMIT + 1;
    matchlimit = iend - LASTLITERALS;
    for (i = 0; i < (1u << LZ4_HASH_LOG); i++) {
        st->table[i] = 0;
    }
    st->table[hash4(read32(ip))] = 0;
    ip++;
    forward_h = hash4(read32(ip));
    for (;;) {
        const uint8_t *match, *forward_ip = ip;
        uint32_t step = 1, search = 1u << SKIP_TRIGGER;
        uint8_t *token;
        size_t lit, ml;

        /* Find a match. */
        for (;;) {
            uint32_t h = forward_h, cur;

            ip = forward_ip;
            forward_ip += step;
            step = search++ >> SKIP_TRIGGER;
            if (forward_ip > mflimit_plus_one) {
                goto last;
            }
            cur = (uint32_t)(ip - src);
            match = src + st->table[h];
            forward_h = hash4(read32(forward_ip));
            st->table[h] = (uint16_t)cur;
            if ((uint32_t)(match - src) + MAX_DISTANCE >= cur && read32(match) == read32(ip)) {
                break;
            }
        }
        /* Extend it back over the literals. */
        while (ip > anchor && match > src && ip[-1] == match[-1]) {
            ip--;
            match--;
        }
        /* The literals. */
        lit = (size_t)(ip - anchor);
        if ((size_t)(oend - op) < 1u + lit + (2u + 1u + LASTLITERALS) + lit / 255u) {
            return 0;
        }
        op = put_literals(op, &token, anchor, lit);
        for (;;) {
            /* The match: its distance, then its length. */
            *op++ = (uint8_t)(ip - match);
            *op++ = (uint8_t)((size_t)(ip - match) >> 8);
            ml = count_match(ip + MINMATCH, match + MINMATCH, matchlimit);
            ip += ml + MINMATCH;
            if ((size_t)(oend - op) < (1u + LASTLITERALS) + (ml + 240u) / 255u) {
                return 0;
            }
            if (ml >= ML_MASK) {
                *token = (uint8_t)(*token + ML_MASK);
                op = put_count(op, ml - ML_MASK);
            } else {
                *token = (uint8_t)(*token + ml);
            }
            anchor = ip;
            if (ip >= mflimit_plus_one) {
                goto last;
            }
            st->table[hash4(read32(ip - 2))] = (uint16_t)(ip - 2 - src);
            /* A match right here starts a sequence with no literals. */
            {
                uint32_t h = hash4(read32(ip)), cur = (uint32_t)(ip - src);

                match = src + st->table[h];
                st->table[h] = (uint16_t)cur;
                if ((uint32_t)(match - src) + MAX_DISTANCE < cur || read32(match) != read32(ip)) {
                    break;
                }
            }
            token = op++;
            *token = 0;
        }
        forward_h = hash4(read32(++ip));
    }
last:
    op = last_literals(op, oend, anchor, iend);
    return op ? (size_t)(op - dst) : 0;
}

/** Read the bytes that go on from a count of 15 at `*ip`, before `iend`,
 * into `*n`: 0, or -1 when the input ends first. */
static int get_count(const uint8_t **ip, const uint8_t *iend, size_t *n)
{
    uint32_t s;

    do {
        if (*ip >= iend) {
            return -1;
        }
        s = *(*ip)++;
        *n += s;
    } while (s == 255u);
    return 0;
}

long lz4_decompress(const uint8_t *src, size_t len, uint8_t *dst, size_t cap)
{
    const uint8_t *ip = src, *iend = src + len;
    uint8_t *op = dst, *oend = dst + cap;

    if (len == 0) {
        return -1;
    }
    for (;;) {
        uint32_t token;
        size_t lit, ml, off;
        const uint8_t *from;

        if (ip >= iend) {
            return -1;
        }
        token = *ip++;
        lit = token >> ML_BITS;
        if (lit == RUN_MASK && get_count(&ip, iend, &lit) != 0) {
            return -1;
        }
        if (lit > (size_t)(iend - ip) || lit > (size_t)(oend - op)) {
            return -1;
        }
        copy_bytes(op, ip, lit);
        ip += lit;
        op += lit;
        if (ip == iend) {
            break; /* the last sequence has no match */
        }
        if (iend - ip < 2) {
            return -1;
        }
        off = (size_t)ip[0] | (size_t)ip[1] << 8;
        ip += 2;
        if (off == 0 || off > (size_t)(op - dst)) {
            return -1;
        }
        ml = token & ML_MASK;
        if (ml == ML_MASK && get_count(&ip, iend, &ml) != 0) {
            return -1;
        }
        ml += MINMATCH;
        if (ml > (size_t)(oend - op)) {
            return -1;
        }
        /* A byte at a time: a match may overlap what it writes. */
        for (from = op - off; ml--;) {
            *op++ = *from++;
        }
    }
    return (long)(op - dst);
}
