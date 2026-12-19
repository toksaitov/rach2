/*
 * lz4.h: LZ4's block format, which zswap compresses swapped pages into
 * (mm/zswap.c), as Linux's lib/lz4 gives it: a compressor that finds
 * matches through a hash of four bytes, the LZ4_compress_default of the
 * reference library with its acceleration of 1, and a decompressor that
 * reads and writes nothing outside the two buffers it is given, whatever
 * the input, as LZ4_decompress_safe. It touches no hardware and keeps no
 * state but the caller's, so it may run in any context and compiles hosted.
 *
 * A block is a run of sequences. Each is a token, whose high four bits are
 * the count of literals and whose low four bits the length of the match
 * after them less 4, a count of 15 going on in bytes of 255 and a last byte
 * below it; the literals; and, but in the last sequence, the match's
 * distance back, from 1 to 65535, in two bytes, least significant first,
 * and the rest of its length. The last 5 bytes of a block are literals, and
 * the last match starts at least 12 bytes before its end, as the format
 * requires of a compressor.
 */
#ifndef _LZ4_H_
#define _LZ4_H_

#include "kdef.h"
#include "kint.h"

/* The bits of the compressor's hash, and so its table of 4096 entries. */
#define LZ4_HASH_LOG 12

/* The longest input `lz4_compress` takes: a position in the table is 16
 * bits, as the reference library's byU16 table for an input under 64 KiB. */
#define LZ4_MAX_INPUT 65535u

/* The most bytes `len` bytes of input can take compressed, as the reference
 * library's LZ4_COMPRESSBOUND. */
#define LZ4_BOUND(len) ((len) + (len) / 255u + 16u)

/* The compressor's state: the position of the last four bytes seen with
 * each hash. Its contents need not be kept between calls. */
struct lz4_state {
    uint16_t table[1u << LZ4_HASH_LOG];
};

/**
 * Compress the `len` bytes at `src`, at most LZ4_MAX_INPUT, into one block
 * at `dst`, of `cap` bytes, with `st` as its table: the bytes written, or 0
 * when the block would not fit in `cap`, or for more input than it takes.
 * Nothing past `dst + cap` is written.
 */
size_t lz4_compress(struct lz4_state *st, const uint8_t *src, size_t len, uint8_t *dst, size_t cap);

/**
 * Decompress the block of `len` bytes at `src` into `dst`, of `cap` bytes:
 * the bytes written, or -1 for a block that is malformed, ends early or
 * would write past `dst + cap`, which may have written part of `dst`. It
 * reads nothing outside `src` and writes nothing outside `dst`.
 */
long lz4_decompress(const uint8_t *src, size_t len, uint8_t *dst, size_t cap);

#endif /* _LZ4_H_ */
