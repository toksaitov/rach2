/**
 * Host test of the reads into a page frame and the copies between one and a
 * program's memory, with a temporary mapping to hold and without one.
 *
 * host-deps: rach2/sys/mm/kmap.c rach2/sys/lib/kstring.c
 * host-deps: rach2/sys/lib/kctypes.c
 *
 * Each row runs twice, the second time with every mapping of `kmap_hold`
 * taken: the bytes, the count and the error are the same, and no more is held
 * at the end. While the processor's own mapping is held nothing is read or
 * copied to a program, which could sleep.
 *
 * Returns 0 when every row passes, 1 otherwise.
 */
#include <stdio.h>
#include <string.h>

#include "lib/kerrno.h"
#include "mm/kmap.h"
#include "mm/paging.h"
#include "mm/usercopy.h"

/* The frame of the rows, at a physical address that is no host's, and a
 * program's memory, of which the first `user_good` bytes are there. */
#define FRAME 0x5000u
static uint8_t frame[PAGE_SIZE];
static uint8_t user[PAGE_SIZE];
static uint32_t user_good;

static int taken;     /* whether `kmap_hold` has none to give */
static int held, own; /* the mappings held, and the processor's own */
static int failures;

/** Count a failure of the row `what` unless `ok`. */
static void check(int ok, const char *what)
{
    if (!ok) {
        fprintf(stderr, "kmap-test: fail: %s, %s a mapping\n", what, taken ? "without" : "with");
        failures++;
    }
}

/** The frame's bytes, unless each mapping is taken. */
void *kmap_hold(uintptr_t phys)
{
    check(phys == FRAME, "the row's frame is mapped");
    if (taken) {
        return NULL;
    }
    held++;
    return frame;
}

/** Give back what `kmap_hold` gave. */
void kunmap_temp(void *va)
{
    check(va == (void *)frame, "the mapping given back is the frame's");
    held--;
}

/** The frame's bytes, as the processor's own mapping. */
void *kmap_cpu(uintptr_t phys, uint32_t *flags)
{
    check(phys == FRAME && own == 0, "a processor maps the row's frame once");
    *flags = 7;
    own++;
    return frame;
}

/** Give back what `kmap_cpu` gave, with its flags. */
void kunmap_cpu(void *va, uint32_t flags)
{
    check(va == (void *)frame && flags == 7, "the processor's mapping goes back as it came");
    own--;
}

/** The bytes of `n` at `addr` that the program's memory lacks. */
static size_t user_lacks(const uint8_t *addr, size_t n)
{
    size_t at = (size_t)(addr - user);

    check(own == 0, "no copy to or from a program is made under the processor's mapping");
    return at >= user_good ? n : n > user_good - at ? n - (user_good - at) : 0;
}

/** Copy to the program's memory up to the byte it lacks. */
size_t copy_to_user_left(void __user *dst, const void *src, size_t n)
{
    size_t left = user_lacks((const uint8_t *)dst, n);

    memcpy((void *)dst, src, n - left);
    return left;
}

/** Copy from the program's memory up to the byte it lacks. */
size_t copy_from_user_left(void *dst, const void __user *src, size_t n)
{
    size_t left = user_lacks((const uint8_t *)src, n);

    memcpy(dst, (const void *)src, n - left);
    return left;
}

/** `copy_to_user_left`, with the page brought in. */
size_t copy_to_buffer(void *dst, const void *src, size_t n, int fault)
{
    check(fault == BUFFER_FAULT, "a page the program lacks is brought in");
    return copy_to_user_left(dst, src, n);
}

/* What a row reads: `size` bytes, an error once `fails_at` is reached. */
struct source {
    uint32_t size;
    uint32_t fails_at;
    uint32_t calls;
};

/** The byte at `i` of a source. */
static uint8_t byte_of(uint32_t i)
{
    return (uint8_t)(i * 7u + i / 256u + 1u);
}

/** Read from a `struct source`, a `kmap_read_fn`. */
static int32_t source_read(void *ctx, uint8_t *to, uint32_t n, uint32_t done)
{
    struct source *s = (struct source *)ctx;
    uint32_t i;

    check(own == 0, "nothing is read under the processor's mapping");
    s->calls++;
    if (done + n > s->fails_at) {
        return -EIO;
    }
    for (i = 0; i < n && done + i < s->size; i++) {
        to[i] = byte_of(done + i);
    }
    return (int32_t)i;
}

/** Whether the frame has a source's first `n` bytes at `at` and the pattern of
 * `fill_frame` elsewhere. */
static int frame_has(uint32_t at, uint32_t n)
{
    uint32_t i;

    for (i = 0; i < PAGE_SIZE; i++) {
        if (frame[i] != (i >= at && i < at + n ? byte_of(i - at) : 0xEE)) {
            return 0;
        }
    }
    return 1;
}

/** Read `n` bytes to `at` of a new frame from a source: what `kmap_read`
 * gives. */
static int32_t read_row(uint32_t at, uint32_t n, uint32_t size, uint32_t fails_at, uint32_t *calls)
{
    struct source s;
    int32_t got;

    s.size = size;
    s.fails_at = fails_at;
    s.calls = 0;
    memset(frame, 0xEE, sizeof(frame));
    got = kmap_read(FRAME + at, n, source_read, &s);
    *calls = s.calls;
    return got;
}

/** The reads: whole, of a part, short and failed. */
static void read_rows(void)
{
    uint32_t calls;

    check(read_row(0, PAGE_SIZE, 9999, 9999, &calls) == PAGE_SIZE && frame_has(0, PAGE_SIZE) &&
              calls == (taken ? PAGE_SIZE / KMAP_PIECE : 1u),
          "a page is read whole");
    check(read_row(700, 1100, 9999, 9999, &calls) == 1100 && frame_has(700, 1100),
          "a part of a page is read, and nothing beside it changes");
    check(read_row(0, PAGE_SIZE, 1300, 9999, &calls) == 1300 && frame_has(0, 1300) &&
              calls == (taken ? 3u : 1u),
          "a read that ends early gives what there was, and is not asked again");
    check(read_row(0, PAGE_SIZE, 1024, 9999, &calls) == 1024 && frame_has(0, 1024),
          "one that ends where a piece ends too");
    check(read_row(0, PAGE_SIZE, 0, 9999, &calls) == 0 && frame_has(0, 0) && calls == 1,
          "one past the end gives nothing");
    check(read_row(0, PAGE_SIZE, 9999, 2000, &calls) == -EIO,
          "one that fails in the middle gives its error, not a count");
}

/** The copies: whole, and cut at a byte the program lacks. */
static void copy_rows(void)
{
    static uint8_t was[PAGE_SIZE];
    uint32_t i;

    for (i = 0; i < PAGE_SIZE; i++) {
        frame[i] = byte_of(i);
    }
    user_good = PAGE_SIZE;
    memset(user, 0, sizeof(user));
    check(kmap_to_user((void __user *)user, FRAME + 100, 3000) == 0 &&
              memcmp(user, frame + 100, 3000) == 0 && user[3000] == 0,
          "a program gets the bytes asked for");
    memset(user, 0, sizeof(user));
    check(kmap_to_buffer(user, FRAME, PAGE_SIZE) == 0 && memcmp(user, frame, PAGE_SIZE) == 0,
          "a buffer gets a page");
    user_good = 1500;
    memset(user, 0, sizeof(user));
    check(kmap_to_user((void __user *)user, FRAME, PAGE_SIZE) == PAGE_SIZE - 1500u &&
              memcmp(user, frame, 1500) == 0 && user[1500] == 0,
          "a copy to a program that lacks a page counts what is missing");
    for (i = 0; i < PAGE_SIZE; i++) {
        user[i] = (uint8_t)(i ^ 0x5Au);
    }
    memcpy(was, frame, sizeof(was));
    check(kmap_from_user(FRAME + 8, (const void __user *)user, 4000) == 2500 &&
              memcmp(frame + 8, user, 1500) == 0 && memcmp(frame, was, 8) == 0 &&
              memcmp(frame + 1508, was + 1508, PAGE_SIZE - 1508u) == 0,
          "a copy from one leaves the bytes it did not get as they were");
    kmap_zero(FRAME + 4000, 96);
    check(frame[3999] == was[3999] && frame[4000] == 0 && frame[4095] == 0,
          "the end of a page is zeroed");
}

/** Run every row with a mapping and without one. */
int main(void)
{
    for (taken = 0; taken < 2; taken++) {
        read_rows();
        copy_rows();
        check(held == 0 && own == 0, "every mapping is given back");
    }
    if (failures == 0) {
        printf("kmap-test: ok\n");
    }
    return failures != 0;
}
