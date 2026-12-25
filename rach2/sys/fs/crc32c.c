/* The CRC-32C of ext4's metadata, as crc32c.h describes it: by the processor's
 * instruction, or eight bytes at a time in the way of sys/lib/crc32.c. */
#include "crc32c.h"

/* What `crc32c_use` named, or NULL for the tables. */
static uint32_t (*crc32c_by)(uint32_t crc, const void *p, uint32_t len);

/* crc32c_table[k][b]: the CRC of the byte b followed by k zero bytes. The
 * tables and the flag are volatile so that the compiler keeps the order of
 * their stores and loads, which x86 keeps between processors: a reader that
 * sees `crc32c_ready` set sees every entry. */
static volatile uint32_t crc32c_table[8][256];
static volatile int crc32c_ready;

/** Fill the tables and then set `crc32c_ready`. Two processors that fill them
 * at once store the same values. */
static void crc32c_fill(void)
{
    uint32_t i, c;
    int k;

    for (i = 0; i < 256; i++) {
        c = i;
        for (k = 0; k < 8; k++) {
            c = (c & 1u) ? (c >> 1) ^ 0x82f63b78u : c >> 1;
        }
        crc32c_table[0][i] = c;
    }
    for (i = 0; i < 256; i++) {
        for (k = 1; k < 8; k++) {
            c = crc32c_table[k - 1][i];
            crc32c_table[k][i] = (c >> 8) ^ crc32c_table[0][c & 0xffu];
        }
    }
    crc32c_ready = 1;
}

void crc32c_use(uint32_t (*by)(uint32_t crc, const void *p, uint32_t len))
{
    crc32c_by = by;
}

/** Carry `crc` over the `len` bytes at `bytes`, as crc32c.h says. */
uint32_t crc32c(uint32_t crc, const void *bytes, uint32_t len)
{
    const uint8_t *p = (const uint8_t *)bytes;
    uint32_t a, b;

    if (crc32c_by) {
        return crc32c_by(crc, bytes, len);
    }
    if (!crc32c_ready) {
        crc32c_fill();
    }
    while (len >= 8u) {
        a = crc ^
            ((uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24);
        b = (uint32_t)p[4] | (uint32_t)p[5] << 8 | (uint32_t)p[6] << 16 | (uint32_t)p[7] << 24;
        crc = crc32c_table[7][a & 0xffu] ^ crc32c_table[6][(a >> 8) & 0xffu] ^
              crc32c_table[5][(a >> 16) & 0xffu] ^ crc32c_table[4][a >> 24] ^
              crc32c_table[3][b & 0xffu] ^ crc32c_table[2][(b >> 8) & 0xffu] ^
              crc32c_table[1][(b >> 16) & 0xffu] ^ crc32c_table[0][b >> 24];
        p += 8;
        len -= 8u;
    }
    while (len-- > 0u) {
        crc = (crc >> 8) ^ crc32c_table[0][(crc ^ *p++) & 0xffu];
    }
    return crc;
}
