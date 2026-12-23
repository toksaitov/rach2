#ifndef _KSTRING_H_
#define _KSTRING_H_

/* The string and memory functions of the freestanding kernel. */

#include "kdef.h"
#include "kint.h"
#include "kctypes.h"

/** Returns the length of the null-terminated string `str`. */
size_t k_strlen(const char *str);

/** Returns the length of `str`, or `n` when none of its first `n` bytes is
 * NUL; it reads no byte past those. */
size_t k_strnlen(const char *str, size_t n);

/** The length of the first part of the string `path`: its bytes before the
 * first '/' or the NUL. */
size_t k_part_len(const char *path);

/** Whether the `n` bytes at `a` and at `b` are the same. */
int k_bytes_same(const char *a, const char *b, size_t n);

/** A hash of the `n` bytes at `p`, none of them a NUL, and of `seed`, for a
 * table in memory: a word at a time, as Linux hashes a name
 * (`hash_name`, fs/namei.c), so that its value is not the same on every
 * architecture. */
uint32_t k_bytes_hash(uintptr_t seed, const char *p, size_t n);

/** Reverses the characters of the null-terminated string `str` in place. */
void k_strreverse(char *str);

/** Upper-cases the letters of the null-terminated string `str` in place. */
void k_strtoupper(char *str);

/** Writes `n` bytes of `c`, taken as an unsigned char like memset's, to
 * `ptr` and returns `ptr`. */
void *k_memset(void *ptr, int c, size_t n);

/**
 * Copies `n` bytes from `src` to `dest` and returns `dest`. The regions
 * must not overlap.
 */
void *k_memcpy(void *dest, const void *src, size_t n);

/** Copies `n` bytes from `src` to `dest`; the regions may overlap. */
void *k_memmove(void *dest, const void *src, size_t n);

/*
 * The standard names, which the compilers emit calls to on their own: gcc
 * for struct copies, large initializers and, at -O2, `strlen`, and tcc for
 * struct assignment and initializer holes. Each is the `k_` form under the
 * standard name, with the compiler's own size type, which its builtin
 * prototype check requires. Kernel code calls the `k_` forms.
 */
__SIZE_TYPE__ strlen(const char *s);
void *memset(void *ptr, int c, __SIZE_TYPE__ n);
void *memcpy(void *dest, const void *src, __SIZE_TYPE__ n);
void *memmove(void *dest, const void *src, __SIZE_TYPE__ n);

/**
 * Copies up to `n` characters from `src` to `dest` and returns `dest`.
 * If `src` is shorter than `n`, the remainder of `dest` is null-padded;
 * if it is not, `dest` is not terminated.
 */
char *k_strncpy(char *dest, const char *src, size_t n);

#endif
