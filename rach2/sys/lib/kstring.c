/* The string and memory functions of the freestanding kernel. */
#include "kstring.h"

#include "../arch/arch.h"

/**
 * The bytes to the first word boundary and those after the last whole word go
 * one at a time, and the words between at once: `word - ones` borrows into the
 * top bit of a byte only from a NUL there or below it, and `~word` drops the
 * bytes that had that bit themselves, as Linux's `has_zero` finds a NUL.
 */
size_t k_strnlen(const char *str, size_t n)
{
    const unsigned long ones = ~0UL / 0xFFu;
    size_t i = 0;

    while (i < n && ((uintptr_t)(str + i) & (sizeof(ones) - 1u)) != 0) {
        if (str[i] == '\0') {
            return i;
        }
        i++;
    }
    while (n - i >= sizeof(ones)) {
        unsigned long word = *(const unsigned long *)(const void *)(str + i);

        if (((word - ones) & ~word & (ones << 7)) != 0) {
            break;
        }
        i += sizeof(ones);
    }
    while (i < n && str[i] != '\0') {
        i++;
    }
    return i;
}

/**
 * An empty string is left untouched; without that guard the length-minus-one
 * upper index would wrap to SIZE_MAX and walk off the buffer.
 */
void k_strreverse(char *str)
{
    size_t i, j, len;
    char c;

    len = k_strlen(str);
    if (len == 0) {
        return;
    }
    j = len - 1;
    for (i = 0; i < j; ++i, --j) {
        c = str[i];
        str[i] = str[j];
        str[j] = c;
    }
}

void k_strtoupper(char *str)
{
    while (*str) {
        *str = k_toupper(*str);
        ++str;
    }
}

/*
 * The functions below work a machine word at a time where the architecture's
 * cpu.h defines ARCH_STRING_WORDS, which says that a word may be read at any
 * address, that its lowest byte is the first and that there are string
 * instructions for long copies and fills: `arch_copy_words`,
 * `arch_copy_words_down` and `arch_fill_words` (on an x86, `rep movs` and
 * `rep stos` with the direction flag cleared, since a user program may leave
 * it set at a system call). A byte loop does the tail. Elsewhere, and in the
 * host tests, the byte loop is the whole function, and the tests of the tail
 * run against it.
 */
#if defined(ARCH_STRING_WORDS) && !defined(RACH2_HOSTTEST)
#define KSTRING_WORDS 1

#define WORD      sizeof(unsigned long)
/* 0x01 in every byte of a word: ~0 / 0xFF. */
#define ONES      (~0UL / 0xFFu)
/* The words up to which a copy is a loop: the string instructions take some 30
 * cycles before their first word. */
#define FEW_WORDS 16u

/* The word at the address `p`. */
#define WORD_AT(p) (*(const unsigned long *)(const void *)(p))
#endif

/** The bytes of `str` before its NUL or, with `stop` not zero, before the
 * first `stop`. The words are read at their own alignment, so that none
 * reaches into a page the string does not. The lowest zero byte of a word is
 * found as Linux's `has_zero` finds it (asm/word-at-a-time.h). */
static size_t span(const char *str, char stop)
{
#ifdef KSTRING_WORDS
    size_t before = (uintptr_t)str % WORD;
    const char *p = str - before;
    unsigned long other = ONES * (unsigned char)stop;
    unsigned long w = WORD_AT(p) | ((1UL << (8 * before)) - 1);
    unsigned long zero;

    for (;;) {
        /* The bytes before `str` read as 0xFF, which neither search takes
         * unless it is `stop`. */
        zero = (((w - ONES) & ~w) | (((w ^ other) - ONES) & ~(w ^ other))) & (ONES * 0x80u);
        if (zero) {
            break;
        }
        p += WORD;
        w = WORD_AT(p);
    }
    /* 0x01 in each byte below the lowest found, which the product counts. */
    zero = ((((zero - 1) & ~zero) >> 7) & ONES) * ONES >> (8 * WORD - 8);
    return (size_t)(p - str) + zero;
#else
    const char *end;

    for (end = str; *end && *end != stop; ++end)
        ;
    return end - str;
#endif
}

size_t k_strlen(const char *str)
{
    return span(str, '\0');
}

size_t k_part_len(const char *path)
{
    return span(path, '/');
}

int k_bytes_same(const char *a, const char *b, size_t n)
{
#ifdef KSTRING_WORDS
    if (n >= WORD) {
        for (; n > WORD; n -= WORD, a += WORD, b += WORD) {
            if (WORD_AT(a) != WORD_AT(b)) {
                return 0;
            }
        }
        return WORD_AT(a + n - WORD) == WORD_AT(b + n - WORD);
    }
#endif
    while (n && *a == *b) {
        a++;
        b++;
        n--;
    }
    return n == 0;
}

/* 2^64 over the golden ratio, or the odd low half of it in a word of 32
 * bits. */
#define HASH_FACTOR (((0x9E3779B9UL << 16) << 16) | 0x7F4A7C15UL)
#define HASH_BITS   (8 * sizeof(unsigned long))
#define HASH_MIX(h, w)                 \
    do {                               \
        (h) ^= (w);                    \
        (h) *= HASH_FACTOR;            \
        (h) ^= (h) >> (HASH_BITS / 2); \
    } while (0)

uint32_t k_bytes_hash(uintptr_t seed, const char *p, size_t n)
{
    unsigned long h = 0;
    unsigned long w = 0;
    size_t i = 0;

    HASH_MIX(h, seed);
#ifdef KSTRING_WORDS
    if (n >= WORD) {
        for (; i + WORD < n; i += WORD) {
            HASH_MIX(h, WORD_AT(p + i));
        }
        w = WORD_AT(p + n - WORD); /* the last word, some bytes twice */
        i = n;
    }
#endif
    for (; i < n; i++) {
        w = w << 8 | (unsigned char)p[i];
        if (i % sizeof(w) == sizeof(w) - 1) {
            HASH_MIX(h, w);
            w = 0;
        }
    }
    HASH_MIX(h, w);
    /* A product carries upwards alone, so the last bytes of a word reach the
     * low bits, which pick a chain, only in the round after its own. */
    HASH_MIX(h, 0);
    return (uint32_t)h;
}

void *k_memset(void *ptr, int c, size_t n)
{
    char *str = (char *)ptr;
#ifdef KSTRING_WORDS
    size_t words = n / sizeof(unsigned long);

    if (words) {
        /* The byte in every byte of a word: ~0 / 0xFF is 0x01 in each. */
        unsigned long fill = (unsigned long)(unsigned char)c * (~0UL / 0xFFu);

        arch_fill_words(str, fill, words);
        str += words * sizeof(unsigned long);
        n %= sizeof(unsigned long);
    }
#endif
    while (n--) {
        *str++ = c;
    }
    return ptr;
}

void *k_memcpy(void *dest, const void *src, size_t n)
{
    char *d = (char *)dest;
    const char *s = (const char *)src;
#ifdef KSTRING_WORDS
    size_t words = n / WORD;

    if (words > FEW_WORDS) {
        arch_copy_words(d, s, words);
        d += words * WORD;
        s += words * WORD;
        n %= WORD;
    }
    for (; n >= WORD; n -= WORD, d += WORD, s += WORD) {
        *(unsigned long *)(void *)d = WORD_AT(s);
    }
#endif
    while (n--) {
        *d++ = *s++;
    }
    return dest;
}

/**
 * When the destination starts inside the source, a forward copy would overwrite
 * source bytes before they are read, so the copy runs backward from the last
 * byte: the bytes past the last whole word, then the words by
 * `arch_copy_words_down` where the architecture has it. A process's regions are
 * one sorted array, and each mapping placed below the others moves it all up,
 * so a thread's stack and guard page move every region. Every other arrangement
 * copies forward through `k_memcpy`, which is safe with the destination below
 * the source or apart from it, in words as in bytes: each word is read before
 * the word at or below it is written.
 *
 * The overlap test compares addresses as integers, not as pointers: a
 * relational compare of pointers into two different objects is undefined in
 * C, and a copy between two separate structs is this function's normal case
 * under tcc.
 */
void *k_memmove(void *dest, const void *src, size_t n)
{
    char *d = (char *)dest;
    const char *s = (const char *)src;
    uintptr_t du = (uintptr_t)dest;
    uintptr_t su = (uintptr_t)src;

    if (du > su && du - su < n) {
#ifdef KSTRING_WORDS
        size_t words = n / WORD;

        n %= WORD;
#endif
        d += n;
        s += n;
#ifdef KSTRING_WORDS
        d += words * WORD;
        s += words * WORD;
#endif
        while (n--) {
            *--d = *--s;
        }
#ifdef KSTRING_WORDS
        if (words > FEW_WORDS) {
            arch_copy_words_down(d - WORD, s - WORD, words);
            words = 0;
        }
        for (; words; words--) {
            d -= WORD;
            s -= WORD;
            *(unsigned long *)(void *)d = WORD_AT(s);
        }
#endif
        return dest;
    }
    return k_memcpy(dest, src, n);
}

/**
 * The standard memory routines and `strlen`, as wrappers over the `k_`
 * bodies above. A kernel linked without a libc must define what its
 * compiler emits, or those calls fail at link time. The bodies stay in the
 * `k_` forms because the host test runs this file under AddressSanitizer,
 * which rewrites every call to a standard memory name into its own checked
 * copy; a body under the standard name would be unreachable there. The
 * size parameter is `__SIZE_TYPE__`, the type each compiler's builtin
 * prototype expects, which `-Werror` enforces on these definitions.
 */
void *memset(void *ptr, int c, __SIZE_TYPE__ n)
{
    return k_memset(ptr, c, (size_t)n);
}

void *memcpy(void *dest, const void *src, __SIZE_TYPE__ n)
{
    return k_memcpy(dest, src, (size_t)n);
}

__SIZE_TYPE__ strlen(const char *s)
{
    return k_strlen(s);
}

void *memmove(void *dest, const void *src, __SIZE_TYPE__ n)
{
    return k_memmove(dest, src, (size_t)n);
}

char *k_strncpy(char *dest, const char *src, size_t n)
{
    size_t i;
    for (i = 0; i < n && src[i] != '\0'; i++) {
        dest[i] = src[i];
    }
    for (; i < n; i++) {
        dest[i] = '\0';
    }
    return dest;
}
