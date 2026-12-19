/* AES-256 and XTS-AES-256, bitsliced and with AES-NI, as aes.h says. */
#include "aes.h"

#include "kdef.h"
#include "ksha256.h"
#include "../arch/arch.h"

/* The rounds of AES-256 and the words of its expanded key. */
#define ROUNDS 14
#define WORDS  (4 * (ROUNDS + 1))

static int use_ni;

/** The little-endian word at `p`. */
static uint32_t le32_get(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/** Store `v` at `p`, little-endian. */
static void le32_put(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/* ---- the portable code ---- */

/*
 * The state of two blocks is eight words, q[0] to q[7]. Before `ortho`, the
 * even words hold the four little-endian words of the first block and the
 * odd ones the second's; after it, word i holds bit i of each of the 32
 * bytes, so that one logical operation on the eight words works on bit i
 * of every byte at once. `ortho` is its own inverse.
 */

/** Swap the bits of `x` and `y` that `cl` and `ch` select, `s` apart. */
#define SWAPN(cl, ch, s, x, y)                                        \
    do {                                                              \
        uint32_t a_ = (x), b_ = (y);                                  \
        (x) = (a_ & (uint32_t)(cl)) | ((b_ & (uint32_t)(cl)) << (s)); \
        (y) = ((a_ & (uint32_t)(ch)) >> (s)) | (b_ & (uint32_t)(ch)); \
    } while (0)

/** Zero the `n` bytes at `p` through a volatile pointer, so that a store
 * to memory nothing reads afterwards, such as key material on the stack,
 * is not left out by the compiler. */
static void wipe(void *p, uint32_t n)
{
    volatile uint8_t *v = (volatile uint8_t *)p;
    uint32_t i;

    for (i = 0; i < n; i++) {
        v[i] = 0;
    }
}

/** Move the eight words of `q` between the block form and the bit form. */
static void ortho(uint32_t *q)
{
    SWAPN(0x55555555u, 0xAAAAAAAAu, 1, q[0], q[1]);
    SWAPN(0x55555555u, 0xAAAAAAAAu, 1, q[2], q[3]);
    SWAPN(0x55555555u, 0xAAAAAAAAu, 1, q[4], q[5]);
    SWAPN(0x55555555u, 0xAAAAAAAAu, 1, q[6], q[7]);

    SWAPN(0x33333333u, 0xCCCCCCCCu, 2, q[0], q[2]);
    SWAPN(0x33333333u, 0xCCCCCCCCu, 2, q[1], q[3]);
    SWAPN(0x33333333u, 0xCCCCCCCCu, 2, q[4], q[6]);
    SWAPN(0x33333333u, 0xCCCCCCCCu, 2, q[5], q[7]);

    SWAPN(0x0F0F0F0Fu, 0xF0F0F0F0u, 4, q[0], q[4]);
    SWAPN(0x0F0F0F0Fu, 0xF0F0F0F0u, 4, q[1], q[5]);
    SWAPN(0x0F0F0F0Fu, 0xF0F0F0F0u, 4, q[2], q[6]);
    SWAPN(0x0F0F0F0Fu, 0xF0F0F0F0u, 4, q[3], q[7]);
}

/**
 * SubBytes on every byte of the bit form `q`: the circuit of 113 gates of
 * Boyar and Peralta ("A new combinational logic minimization technique
 * with applications to cryptology", 2009), as BearSSL computes it. Its
 * inputs x0 to x7 and outputs s0 to s7 run from the high bit down.
 */
static void sbox(uint32_t *q)
{
    uint32_t x0, x1, x2, x3, x4, x5, x6, x7;
    uint32_t y1, y2, y3, y4, y5, y6, y7, y8, y9, y10, y11, y12, y13, y14, y15, y16, y17, y18, y19,
        y20, y21;
    uint32_t z0, z1, z2, z3, z4, z5, z6, z7, z8, z9, z10, z11, z12, z13, z14, z15, z16, z17;
    uint32_t t0, t1, t2, t3, t4, t5, t6, t7, t8, t9, t10, t11, t12, t13, t14, t15, t16, t17, t18,
        t19, t20, t21, t22, t23, t24, t25, t26, t27, t28, t29, t30, t31, t32, t33, t34, t35, t36,
        t37, t38, t39, t40, t41, t42, t43, t44, t45, t46, t47, t48, t49, t50, t51, t52, t53, t54,
        t55, t56, t57, t58, t59, t60, t61, t62, t63, t64, t65, t66, t67;
    uint32_t s0, s1, s2, s3, s4, s5, s6, s7;

    x0 = q[7];
    x1 = q[6];
    x2 = q[5];
    x3 = q[4];
    x4 = q[3];
    x5 = q[2];
    x6 = q[1];
    x7 = q[0];

    /* The top linear transformation. */
    y14 = x3 ^ x5;
    y13 = x0 ^ x6;
    y9 = x0 ^ x3;
    y8 = x0 ^ x5;
    t0 = x1 ^ x2;
    y1 = t0 ^ x7;
    y4 = y1 ^ x3;
    y12 = y13 ^ y14;
    y2 = y1 ^ x0;
    y5 = y1 ^ x6;
    y3 = y5 ^ y8;
    t1 = x4 ^ y12;
    y15 = t1 ^ x5;
    y20 = t1 ^ x1;
    y6 = y15 ^ x7;
    y10 = y15 ^ t0;
    y11 = y20 ^ y9;
    y7 = x7 ^ y11;
    y17 = y10 ^ y11;
    y19 = y10 ^ y8;
    y16 = t0 ^ y11;
    y21 = y13 ^ y16;
    y18 = x0 ^ y16;

    /* The non-linear middle. */
    t2 = y12 & y15;
    t3 = y3 & y6;
    t4 = t3 ^ t2;
    t5 = y4 & x7;
    t6 = t5 ^ t2;
    t7 = y13 & y16;
    t8 = y5 & y1;
    t9 = t8 ^ t7;
    t10 = y2 & y7;
    t11 = t10 ^ t7;
    t12 = y9 & y11;
    t13 = y14 & y17;
    t14 = t13 ^ t12;
    t15 = y8 & y10;
    t16 = t15 ^ t12;
    t17 = t4 ^ t14;
    t18 = t6 ^ t16;
    t19 = t9 ^ t14;
    t20 = t11 ^ t16;
    t21 = t17 ^ y20;
    t22 = t18 ^ y19;
    t23 = t19 ^ y21;
    t24 = t20 ^ y18;

    t25 = t21 ^ t22;
    t26 = t21 & t23;
    t27 = t24 ^ t26;
    t28 = t25 & t27;
    t29 = t28 ^ t22;
    t30 = t23 ^ t24;
    t31 = t22 ^ t26;
    t32 = t31 & t30;
    t33 = t32 ^ t24;
    t34 = t23 ^ t33;
    t35 = t27 ^ t33;
    t36 = t24 & t35;
    t37 = t36 ^ t34;
    t38 = t27 ^ t36;
    t39 = t29 & t38;
    t40 = t25 ^ t39;

    t41 = t40 ^ t37;
    t42 = t29 ^ t33;
    t43 = t29 ^ t40;
    t44 = t33 ^ t37;
    t45 = t42 ^ t41;
    z0 = t44 & y15;
    z1 = t37 & y6;
    z2 = t33 & x7;
    z3 = t43 & y16;
    z4 = t40 & y1;
    z5 = t29 & y7;
    z6 = t42 & y11;
    z7 = t45 & y17;
    z8 = t41 & y10;
    z9 = t44 & y12;
    z10 = t37 & y3;
    z11 = t33 & y4;
    z12 = t43 & y13;
    z13 = t40 & y5;
    z14 = t29 & y2;
    z15 = t42 & y9;
    z16 = t45 & y14;
    z17 = t41 & y8;

    /* The bottom linear transformation. */
    t46 = z15 ^ z16;
    t47 = z10 ^ z11;
    t48 = z5 ^ z13;
    t49 = z9 ^ z10;
    t50 = z2 ^ z12;
    t51 = z2 ^ z5;
    t52 = z7 ^ z8;
    t53 = z0 ^ z3;
    t54 = z6 ^ z7;
    t55 = z16 ^ z17;
    t56 = z12 ^ t48;
    t57 = t50 ^ t53;
    t58 = z4 ^ t46;
    t59 = z3 ^ t54;
    t60 = t46 ^ t57;
    t61 = z14 ^ t57;
    t62 = t52 ^ t58;
    t63 = t49 ^ t58;
    t64 = z4 ^ t59;
    t65 = t61 ^ t62;
    t66 = z1 ^ t63;
    s0 = t59 ^ t63;
    s6 = t56 ^ ~t62;
    s7 = t48 ^ ~t60;
    t67 = t64 ^ t65;
    s3 = t53 ^ t66;
    s4 = t51 ^ t66;
    s5 = t47 ^ t65;
    s1 = t64 ^ ~s3;
    s2 = t55 ^ ~t67;

    q[7] = s0;
    q[6] = s1;
    q[5] = s2;
    q[4] = s3;
    q[3] = s4;
    q[2] = s5;
    q[1] = s6;
    q[0] = s7;
}

/**
 * The inverse affine map of SubBytes with its constant, on the bit form
 * `q`: B(x ^ 0x63), so that InvSubBytes is this, SubBytes, and this again,
 * since SubBytes is A(I(x)) ^ 0x63 and the inversion I is its own inverse.
 */
static void inv_affine(uint32_t *q)
{
    uint32_t q0 = ~q[0], q1 = ~q[1], q2 = q[2], q3 = q[3], q4 = q[4], q5 = ~q[5], q6 = ~q[6],
             q7 = q[7];

    q[7] = q1 ^ q4 ^ q6;
    q[6] = q0 ^ q3 ^ q5;
    q[5] = q7 ^ q2 ^ q4;
    q[4] = q6 ^ q1 ^ q3;
    q[3] = q5 ^ q0 ^ q2;
    q[2] = q4 ^ q7 ^ q1;
    q[1] = q3 ^ q6 ^ q0;
    q[0] = q2 ^ q5 ^ q7;
}

/** InvSubBytes on every byte of the bit form `q`. */
static void inv_sbox(uint32_t *q)
{
    inv_affine(q);
    sbox(q);
    inv_affine(q);
}

/** XOR the eight words of round key `sk` into `q`. */
static void add_round_key(uint32_t *q, const uint32_t *sk)
{
    int i;

    for (i = 0; i < 8; i++) {
        q[i] ^= sk[i];
    }
}

/** ShiftRows on the bit form: each word holds a row in each of its bytes. */
static void shift_rows(uint32_t *q)
{
    int i;

    for (i = 0; i < 8; i++) {
        uint32_t x = q[i];

        q[i] = (x & 0x000000FFu) | ((x & 0x0000FC00u) >> 2) | ((x & 0x00000300u) << 6) |
               ((x & 0x00F00000u) >> 4) | ((x & 0x000F0000u) << 4) | ((x & 0xC0000000u) >> 6) |
               ((x & 0x3F000000u) << 2);
    }
}

/** InvShiftRows on the bit form. */
static void inv_shift_rows(uint32_t *q)
{
    int i;

    for (i = 0; i < 8; i++) {
        uint32_t x = q[i];

        q[i] = (x & 0x000000FFu) | ((x & 0x00003F00u) << 2) | ((x & 0x0000C000u) >> 6) |
               ((x & 0x000F0000u) << 4) | ((x & 0x00F00000u) >> 4) | ((x & 0x03000000u) << 6) |
               ((x & 0xFC000000u) >> 2);
    }
}

/** Rotate `x` by 16 bits. */
static uint32_t rotr16(uint32_t x)
{
    return (x << 16) | (x >> 16);
}

/** MixColumns on the bit form. */
static void mix_columns(uint32_t *q)
{
    uint32_t q0 = q[0], q1 = q[1], q2 = q[2], q3 = q[3], q4 = q[4], q5 = q[5], q6 = q[6], q7 = q[7];
    uint32_t r0 = (q0 >> 8) | (q0 << 24), r1 = (q1 >> 8) | (q1 << 24), r2 = (q2 >> 8) | (q2 << 24),
             r3 = (q3 >> 8) | (q3 << 24), r4 = (q4 >> 8) | (q4 << 24), r5 = (q5 >> 8) | (q5 << 24),
             r6 = (q6 >> 8) | (q6 << 24), r7 = (q7 >> 8) | (q7 << 24);

    q[0] = q7 ^ r7 ^ r0 ^ rotr16(q0 ^ r0);
    q[1] = q0 ^ r0 ^ q7 ^ r7 ^ r1 ^ rotr16(q1 ^ r1);
    q[2] = q1 ^ r1 ^ r2 ^ rotr16(q2 ^ r2);
    q[3] = q2 ^ r2 ^ q7 ^ r7 ^ r3 ^ rotr16(q3 ^ r3);
    q[4] = q3 ^ r3 ^ q7 ^ r7 ^ r4 ^ rotr16(q4 ^ r4);
    q[5] = q4 ^ r4 ^ r5 ^ rotr16(q5 ^ r5);
    q[6] = q5 ^ r5 ^ r6 ^ rotr16(q6 ^ r6);
    q[7] = q6 ^ r6 ^ r7 ^ rotr16(q7 ^ r7);
}

/** InvMixColumns on the bit form. */
static void inv_mix_columns(uint32_t *q)
{
    uint32_t q0 = q[0], q1 = q[1], q2 = q[2], q3 = q[3], q4 = q[4], q5 = q[5], q6 = q[6], q7 = q[7];
    uint32_t r0 = (q0 >> 8) | (q0 << 24), r1 = (q1 >> 8) | (q1 << 24), r2 = (q2 >> 8) | (q2 << 24),
             r3 = (q3 >> 8) | (q3 << 24), r4 = (q4 >> 8) | (q4 << 24), r5 = (q5 >> 8) | (q5 << 24),
             r6 = (q6 >> 8) | (q6 << 24), r7 = (q7 >> 8) | (q7 << 24);

    q[0] = q5 ^ q6 ^ q7 ^ r0 ^ r5 ^ r7 ^ rotr16(q0 ^ q5 ^ q6 ^ r0 ^ r5);
    q[1] = q0 ^ q5 ^ r0 ^ r1 ^ r5 ^ r6 ^ r7 ^ rotr16(q1 ^ q5 ^ q7 ^ r1 ^ r5 ^ r6);
    q[2] = q0 ^ q1 ^ q6 ^ r1 ^ r2 ^ r6 ^ r7 ^ rotr16(q0 ^ q2 ^ q6 ^ r2 ^ r6 ^ r7);
    q[3] = q0 ^ q1 ^ q2 ^ q5 ^ q6 ^ r0 ^ r2 ^ r3 ^ r5 ^
           rotr16(q0 ^ q1 ^ q3 ^ q5 ^ q6 ^ q7 ^ r0 ^ r3 ^ r5 ^ r7);
    q[4] = q1 ^ q2 ^ q3 ^ q5 ^ r1 ^ r3 ^ r4 ^ r5 ^ r6 ^ r7 ^
           rotr16(q1 ^ q2 ^ q4 ^ q5 ^ q7 ^ r1 ^ r4 ^ r5 ^ r6);
    q[5] =
        q2 ^ q3 ^ q4 ^ q6 ^ r2 ^ r4 ^ r5 ^ r6 ^ r7 ^ rotr16(q2 ^ q3 ^ q5 ^ q6 ^ r2 ^ r5 ^ r6 ^ r7);
    q[6] = q3 ^ q4 ^ q5 ^ q7 ^ r3 ^ r5 ^ r6 ^ r7 ^ rotr16(q3 ^ q4 ^ q6 ^ q7 ^ r3 ^ r6 ^ r7);
    q[7] = q4 ^ q5 ^ q6 ^ r4 ^ r6 ^ r7 ^ rotr16(q4 ^ q5 ^ q7 ^ r4 ^ r7);
}

/** Encrypt the two blocks of the bit form `q` with the round keys `sk`. */
static void ct_encrypt(const uint32_t *sk, uint32_t *q)
{
    int r;

    add_round_key(q, sk);
    for (r = 1; r < ROUNDS; r++) {
        sbox(q);
        shift_rows(q);
        mix_columns(q);
        add_round_key(q, sk + 8 * r);
    }
    sbox(q);
    shift_rows(q);
    add_round_key(q, sk + 8 * ROUNDS);
}

/** Decrypt the two blocks of the bit form `q` with the round keys `sk`. */
static void ct_decrypt(const uint32_t *sk, uint32_t *q)
{
    int r;

    add_round_key(q, sk + 8 * ROUNDS);
    for (r = ROUNDS - 1; r > 0; r--) {
        inv_shift_rows(q);
        inv_sbox(q);
        add_round_key(q, sk + 8 * r);
        inv_mix_columns(q);
    }
    inv_shift_rows(q);
    inv_sbox(q);
    add_round_key(q, sk);
}

/** Run the two blocks at `b`, 32 bytes, through the portable code in place:
 * encrypt when `enc`, otherwise decrypt. */
static void ct_blocks2(const uint32_t *sk, uint8_t *b, int enc)
{
    uint32_t q[8];
    int i;

    for (i = 0; i < 4; i++) {
        q[2 * i] = le32_get(b + 4 * i);
        q[2 * i + 1] = le32_get(b + 16 + 4 * i);
    }
    ortho(q);
    if (enc) {
        ct_encrypt(sk, q);
    } else {
        ct_decrypt(sk, q);
    }
    ortho(q);
    for (i = 0; i < 4; i++) {
        le32_put(b + 4 * i, q[2 * i]);
        le32_put(b + 16 + 4 * i, q[2 * i + 1]);
    }
}

/** SubWord of the key schedule, by the portable S-box. */
static uint32_t sub_word(uint32_t x)
{
    uint32_t q[8];
    int i;

    for (i = 0; i < 8; i++) {
        q[i] = x;
    }
    ortho(q);
    sbox(q);
    ortho(q);
    return q[0];
}

int aes_use_ni(int ni)
{
    use_ni = ni != 0;
    return use_ni;
}

int aes_ni(void)
{
    return use_ni;
}

/* ---- keys ---- */

/** The product of `x` and 2 in AES's field. */
static uint32_t xtime(uint32_t x)
{
    return ((x << 1) ^ (0x1Bu & (0u - (x >> 7)))) & 0xFFu;
}

/** InvMixColumns on the four columns of the round key `in` into `out`, for
 * the inverse cipher's order that AESDEC takes. */
static void inv_mix_key(const uint8_t *in, uint8_t *out)
{
    int c;

    for (c = 0; c < 4; c++) {
        uint32_t a[4], x2[4], x4[4], x8[4], m9[4], m11[4], m13[4], m14[4];
        int i;

        for (i = 0; i < 4; i++) {
            a[i] = in[4 * c + i];
            x2[i] = xtime(a[i]);
            x4[i] = xtime(x2[i]);
            x8[i] = xtime(x4[i]);
            m9[i] = x8[i] ^ a[i];
            m11[i] = x8[i] ^ x2[i] ^ a[i];
            m13[i] = x8[i] ^ x4[i] ^ a[i];
            m14[i] = x8[i] ^ x4[i] ^ x2[i];
        }
        out[4 * c + 0] = (uint8_t)(m14[0] ^ m11[1] ^ m13[2] ^ m9[3]);
        out[4 * c + 1] = (uint8_t)(m9[0] ^ m14[1] ^ m11[2] ^ m13[3]);
        out[4 * c + 2] = (uint8_t)(m13[0] ^ m9[1] ^ m14[2] ^ m11[3]);
        out[4 * c + 3] = (uint8_t)(m11[0] ^ m13[1] ^ m9[2] ^ m14[3]);
    }
}

/**
 * Expand the AES-256 key `key` into the bitsliced round keys `sk`, the
 * AESENC ones `ek` and, when `dk` is not NULL, the AESDEC ones. The
 * schedule of FIPS 197, section 5.2, with each word little-endian, so that
 * a word's low byte is its first.
 */
static void expand(const uint8_t *key, uint32_t *sk, uint8_t *ek, uint8_t *dk)
{
    uint32_t w[WORDS], q[8], tmp, rcon = 1;
    int i, r;

    for (i = 0; i < 8; i++) {
        w[i] = le32_get(key + 4 * i);
    }
    for (i = 8; i < WORDS; i++) {
        tmp = w[i - 1];
        if (i % 8 == 0) {
            tmp = sub_word((tmp << 24) | (tmp >> 8)) ^ rcon;
            rcon = xtime(rcon);
        } else if (i % 8 == 4) {
            tmp = sub_word(tmp);
        }
        w[i] = w[i - 8] ^ tmp;
    }
    for (r = 0; r <= ROUNDS; r++) {
        for (i = 0; i < 4; i++) {
            q[2 * i] = q[2 * i + 1] = w[4 * r + i];
            le32_put(ek + 16 * r + 4 * i, w[4 * r + i]);
        }
        ortho(q);
        for (i = 0; i < 8; i++) {
            sk[8 * r + i] = q[i];
        }
    }
    if (dk) {
        for (i = 0; i < 16; i++) {
            dk[i] = ek[16 * ROUNDS + i];
            dk[16 * ROUNDS + i] = ek[i];
        }
        for (r = 1; r < ROUNDS; r++) {
            inv_mix_key(ek + 16 * (ROUNDS - r), dk + 16 * r);
        }
    }
    wipe(w, sizeof(w));
    wipe(q, sizeof(q));
}

void aes_xts_setkey(struct aes_xts *x, const uint8_t *key)
{
    expand(key, x->sk1, x->ek1, x->dk1);
    expand(key + 32, x->sk2, x->ek2, NULL);
}

void aes_xts_wipe(struct aes_xts *x)
{
    wipe(x, sizeof(*x));
}

/* ---- XTS ---- */

/* The blocks one step of XTS takes: four for AES-NI, two for the portable
 * code, which runs one step in two halves. */
#define STEP 4

/** Multiply the tweak `t`, four little-endian words, by the field's
 * primitive element: a shift left of the 128-bit number, and 0x87 into the
 * low byte for the bit shifted out, as IEEE 1619 section 5.2 says. */
static void tweak_next(uint32_t *t)
{
    uint32_t carry = t[3] >> 31;

    t[3] = (t[3] << 1) | (t[2] >> 31);
    t[2] = (t[2] << 1) | (t[1] >> 31);
    t[1] = (t[1] << 1) | (t[0] >> 31);
    t[0] = (t[0] << 1) ^ (0x87u & (0u - carry));
}

/** Encrypt the one block `b` with K2's round keys of `x`, by the code in
 * use, which `arch_aes_begin` has made ready when it is AES-NI. */
static void tweak_first(const struct aes_xts *x, uint64_t unit, uint32_t *t)
{
    uint8_t b[16 * STEP];
    int i;

    for (i = 0; i < 16 * STEP; i++) {
        b[i] = 0;
    }
    le32_put(b, (uint32_t)unit);
    le32_put(b + 4, (uint32_t)(unit >> 32));
    if (use_ni) {
        arch_aes_encrypt4(x->ek2, b);
    } else {
        ct_blocks2(x->sk2, b, 1);
    }
    for (i = 0; i < 4; i++) {
        t[i] = le32_get(b + 4 * i);
    }
}

/** XTS of `len` bytes from `src` to `dst`: encrypt when `enc`, otherwise
 * decrypt. */
static void xts(const struct aes_xts *x, uint64_t unit, uint8_t *dst, const uint8_t *src,
                uint32_t len, int enc)
{
    uint8_t save[ARCH_AES_SAVE], b[16 * STEP];
    uint32_t t[4], tw[4 * STEP], off, n, i, k;

    if (use_ni) {
        arch_aes_begin(save);
    }
    tweak_first(x, unit, t);
    for (off = 0; off < len; off += n * 16u) {
        n = (len - off) / 16u < STEP ? (len - off) / 16u : STEP;
        for (i = 0; i < STEP; i++) {
            for (k = 0; k < 4; k++) {
                tw[4 * i + k] = t[k];
                le32_put(b + 16 * i + 4 * k,
                         i < n ? le32_get(src + off + 16 * i + 4 * k) ^ t[k] : 0u);
            }
            if (i < n) {
                tweak_next(t);
            }
        }
        if (use_ni) {
            if (enc) {
                arch_aes_encrypt4(x->ek1, b);
            } else {
                arch_aes_decrypt4(x->dk1, b);
            }
        } else {
            ct_blocks2(x->sk1, b, enc);
            if (n > 2) {
                ct_blocks2(x->sk1, b + 32, enc);
            }
        }
        for (i = 0; i < n; i++) {
            for (k = 0; k < 4; k++) {
                le32_put(dst + off + 16 * i + 4 * k, le32_get(b + 16 * i + 4 * k) ^ tw[4 * i + k]);
            }
        }
    }
    if (use_ni) {
        arch_aes_end(save);
    }
    wipe(b, sizeof(b));
}

void aes_xts_encrypt(const struct aes_xts *x, uint64_t unit, void *dst, const void *src,
                     uint32_t len)
{
    xts(x, unit, dst, src, len, 1);
}

void aes_xts_decrypt(const struct aes_xts *x, uint64_t unit, void *dst, const void *src,
                     uint32_t len)
{
    xts(x, unit, dst, src, len, 0);
}

/* ---- the known answers ---- */

/* FIPS 197, appendix C.3: the key is the bytes 0 to 31. */
static const uint8_t fips_plain[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                       0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
static const uint8_t fips_cipher[16] = {0x8e, 0xa2, 0xb7, 0xca, 0x51, 0x67, 0x45, 0xbf,
                                        0xea, 0xfc, 0x49, 0x90, 0x4b, 0x49, 0x60, 0x89};

/* IEEE 1619, annex B, vectors 10 to 14: K1 and K2, the digits of e and pi. */
static const uint8_t ieee_key[64] = {
    0x27, 0x18, 0x28, 0x18, 0x28, 0x45, 0x90, 0x45, 0x23, 0x53, 0x60, 0x28, 0x74, 0x71, 0x35, 0x26,
    0x62, 0x49, 0x77, 0x57, 0x24, 0x70, 0x93, 0x69, 0x99, 0x59, 0x57, 0x49, 0x66, 0x96, 0x76, 0x27,
    0x31, 0x41, 0x59, 0x26, 0x53, 0x58, 0x97, 0x93, 0x23, 0x84, 0x62, 0x64, 0x33, 0x83, 0x27, 0x95,
    0x02, 0x88, 0x41, 0x97, 0x16, 0x93, 0x99, 0x37, 0x51, 0x05, 0x82, 0x09, 0x74, 0x94, 0x45, 0x92};

/* A known answer of XTS: the data unit `unit` of `len` bytes, byte i of
 * which is (i * mul + add) mod 256, and the SHA-256 of its ciphertext under
 * `ieee_key`, from OpenSSL's XTS. */
struct xts_answer {
    uint64_t unit;
    uint32_t len, mul, add;
    uint8_t sha[KSHA256_LEN];
};

static const struct xts_answer xts_answers[] = {
    /* IEEE 1619 vector 10: the bytes 0 to 255 twice, unit 0xff. */
    {0xffULL, 512, 1, 0, {0xe9, 0x7e, 0x97, 0x4f, 0xa3, 0x93, 0xaf, 0x79, 0x4f, 0x7a, 0x46,
                          0x84, 0x39, 0x58, 0x14, 0xcf, 0x82, 0x0d, 0xe6, 0x0a, 0x01, 0xea,
                          0xec, 0x67, 0x7d, 0x87, 0xb4, 0x52, 0xe3, 0x16, 0xb3, 0x64}},
    /* IEEE 1619 vector 14: the same, unit 0xffffffffff. */
    {0xffffffffffULL, 512, 1, 0, {0xaf, 0xba, 0x71, 0xab, 0xc4, 0xe9, 0x5b, 0x18, 0x6d, 0x89, 0xa6,
                                  0x3a, 0x54, 0x37, 0xc1, 0xba, 0xfc, 0xfd, 0x1a, 0x18, 0xca, 0x27,
                                  0x39, 0x70, 0xc5, 0x34, 0xab, 0xa4, 0xf8, 0xd0, 0x52, 0x82}},
    /* A page, as swap writes it. */
    {0x123456789aULL, 4096, 7, 3, {0x00, 0xd0, 0x07, 0x28, 0x08, 0xd9, 0xb5, 0xdc, 0x6c, 0x08, 0x20,
                                   0xe0, 0xb6, 0x23, 0x41, 0x70, 0x11, 0x28, 0x22, 0xc9, 0x85, 0x34,
                                   0xa8, 0xbd, 0x3b, 0x0b, 0xf5, 0x44, 0x02, 0xd4, 0x6b, 0xf0}},
};

/* The data unit the self-test works in, and its key. */
static uint8_t test_unit[4096];
static struct aes_xts test_key;

/** Whether the `n` bytes at `a` and `b` are the same. */
static int same(const uint8_t *a, const uint8_t *b, uint32_t n)
{
    uint8_t d = 0;
    uint32_t i;

    for (i = 0; i < n; i++) {
        d |= (uint8_t)(a[i] ^ b[i]);
    }
    return d == 0;
}

/** Fill the self-test's unit with the pattern of `v`. */
static void fill(const struct xts_answer *v)
{
    uint32_t i;

    for (i = 0; i < v->len; i++) {
        test_unit[i] = (uint8_t)(i * v->mul + v->add);
    }
}

/** Whether the self-test's unit holds the pattern of `v`. */
static int filled(const struct xts_answer *v)
{
    uint32_t i;

    for (i = 0; i < v->len; i++) {
        if (test_unit[i] != (uint8_t)(i * v->mul + v->add)) {
            return 0;
        }
    }
    return 1;
}

int aes_selftest(void)
{
    uint8_t key[32], b[16 * STEP], save[ARCH_AES_SAVE], sha[KSHA256_LEN];
    struct ksha256 h;
    uint32_t i;
    int rc = 0;

    for (i = 0; i < 32; i++) {
        key[i] = (uint8_t)i;
    }
    expand(key, test_key.sk1, test_key.ek1, test_key.dk1);
    for (i = 0; i < 16 * STEP; i++) {
        b[i] = fips_plain[i % 16];
    }
    if (use_ni) {
        arch_aes_begin(save);
        arch_aes_encrypt4(test_key.ek1, b);
        arch_aes_end(save);
    } else {
        ct_blocks2(test_key.sk1, b, 1);
        ct_blocks2(test_key.sk1, b + 32, 1);
    }
    for (i = 0; i < STEP && rc == 0; i++) {
        rc = same(b + 16 * i, fips_cipher, 16) ? 0 : 1;
    }
    if (rc == 0) {
        if (use_ni) {
            arch_aes_begin(save);
            arch_aes_decrypt4(test_key.dk1, b);
            arch_aes_end(save);
        } else {
            ct_blocks2(test_key.sk1, b, 0);
            ct_blocks2(test_key.sk1, b + 32, 0);
        }
        for (i = 0; i < STEP && rc == 0; i++) {
            rc = same(b + 16 * i, fips_plain, 16) ? 0 : 2;
        }
    }
    aes_xts_setkey(&test_key, ieee_key);
    for (i = 0; rc == 0 && i < sizeof(xts_answers) / sizeof(xts_answers[0]); i++) {
        const struct xts_answer *v = &xts_answers[i];

        fill(v);
        aes_xts_encrypt(&test_key, v->unit, test_unit, test_unit, v->len);
        ksha256_init(&h);
        ksha256_update(&h, test_unit, v->len);
        ksha256_final(&h, sha);
        if (!same(sha, v->sha, KSHA256_LEN)) {
            rc = 3 + 2 * (int)i;
            break;
        }
        aes_xts_decrypt(&test_key, v->unit, test_unit, test_unit, v->len);
        if (!filled(v)) {
            rc = 4 + 2 * (int)i;
        }
    }
    aes_xts_wipe(&test_key);
    return rc;
}
