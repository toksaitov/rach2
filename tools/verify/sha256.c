/**
 * sha256: print the SHA-256 digest of each argument file as lowercase hex.
 *
 * The vendor builds stop on a tarball whose digest is wrong, and the suites
 * compare staged artifacts by digest. This is FIPS 180-4 SHA-256 in plain C,
 * built by make or by the first script that needs it before make has run, so
 * the build needs only the host C compiler it already requires, and neither
 * coreutils' sha256sum nor Perl's shasum. One line is printed per file: the
 * 64 hex digits, two spaces and the file name, the layout of sha256sum, whose
 * first field the callers cut. The name `-` reads standard input.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/** The 64 round constants of FIPS 180-4, section 4.2.2. */
static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

/** The state of one digest in progress. */
struct sha256 {
    uint32_t h[8];           /* the hash value H0 to H7 */
    uint64_t bytes;          /* message bytes hashed so far, padding excluded */
    unsigned char block[64]; /* the partial block not yet compressed */
    size_t fill;             /* bytes used in `block`, 0 to 63 between calls */
};

/** Rotate `x` right by `n` bits, 0 < n < 32. */
static uint32_t ror(uint32_t x, int n)
{
    return (x >> n) | (x << (32 - n));
}

/** Fold the 64-byte block at `p` into the hash value of `s`. */
static void compress(struct sha256 *s, const unsigned char *p)
{
    uint32_t w[64], a, b, c, d, e, f, g, h;
    int i;

    for (i = 0; i < 16; i++)
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 |
               (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (i = 16; i < 64; i++) {
        uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);

        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = s->h[0];
    b = s->h[1];
    c = s->h[2];
    d = s->h[3];
    e = s->h[4];
    f = s->h[5];
    g = s->h[6];
    h = s->h[7];
    for (i = 0; i < 64; i++) {
        uint32_t s1 = ror(e, 6) ^ ror(e, 11) ^ ror(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + s1 + ch + K[i] + w[i];
        uint32_t s0 = ror(a, 2) ^ ror(a, 13) ^ ror(a, 22);
        uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = s0 + mj;

        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    s->h[0] += a;
    s->h[1] += b;
    s->h[2] += c;
    s->h[3] += d;
    s->h[4] += e;
    s->h[5] += f;
    s->h[6] += g;
    s->h[7] += h;
}

/** Start `s` on a new message with the initial hash value of FIPS 180-4. */
static void init(struct sha256 *s)
{
    static const uint32_t h0[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};

    memcpy(s->h, h0, sizeof(h0));
    s->bytes = 0;
    s->fill = 0;
}

/** Add `n` bytes at `p` to the message, compressing each block it fills. */
static void update(struct sha256 *s, const unsigned char *p, size_t n)
{
    s->bytes += n;
    while (n > 0) {
        size_t take = 64 - s->fill;

        if (take > n)
            take = n;
        memcpy(s->block + s->fill, p, take);
        s->fill += take;
        p += take;
        n -= take;
        if (s->fill == 64) {
            compress(s, s->block);
            s->fill = 0;
        }
    }
}

/**
 * Pad the message as FIPS 180-4 section 5.1.1 requires, compress the last
 * block, and write the 32-byte digest, big-endian, to `out`. `s` is spent
 * afterwards and must be started again with init.
 */
static void final(struct sha256 *s, unsigned char out[32])
{
    uint64_t bits = s->bytes * 8;
    unsigned char pad = 0x80;
    unsigned char zero = 0;
    unsigned char len[8];
    int i;

    update(s, &pad, 1);
    s->bytes -= 1;
    while (s->fill != 56) {
        update(s, &zero, 1);
        s->bytes -= 1;
    }
    for (i = 0; i < 8; i++)
        len[i] = (unsigned char)(bits >> (56 - 8 * i));
    update(s, len, 8);
    for (i = 0; i < 8; i++) {
        out[4 * i] = (unsigned char)(s->h[i] >> 24);
        out[4 * i + 1] = (unsigned char)(s->h[i] >> 16);
        out[4 * i + 2] = (unsigned char)(s->h[i] >> 8);
        out[4 * i + 3] = (unsigned char)s->h[i];
    }
}

/**
 * Print the digest of each file named in `argv`. A file that cannot be opened
 * or read to its end is reported on standard error, with no digest, and the
 * rest are still hashed. The exit status is 0 when every file was hashed, 1
 * when one could not be, and 2 when no file was named.
 */
int main(int argc, char **argv)
{
    int i, bad = 0;

    if (argc < 2) {
        fprintf(stderr, "usage: sha256 FILE ...\n");
        return 2;
    }
    for (i = 1; i < argc; i++) {
        FILE *f = strcmp(argv[i], "-") == 0 ? stdin : fopen(argv[i], "rb");
        struct sha256 s;
        unsigned char buf[65536], digest[32];
        size_t n;
        int j;

        if (f == NULL) {
            fprintf(stderr, "sha256: cannot open %s\n", argv[i]);
            bad = 1;
            continue;
        }
        init(&s);
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
            update(&s, buf, n);
        if (ferror(f)) {
            fprintf(stderr, "sha256: cannot read %s\n", argv[i]);
            bad = 1;
            if (f != stdin)
                fclose(f);
            continue;
        }
        if (f != stdin)
            fclose(f);
        final(&s, digest);
        for (j = 0; j < 32; j++)
            printf("%02x", digest[j]);
        printf("  %s\n", argv[i]);
    }
    return bad;
}
