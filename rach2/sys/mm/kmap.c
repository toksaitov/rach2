/*
 * The reads into a page frame and the copies between one and a program's
 * memory that need no temporary mapping to be free (kmap.h).
 */
#include "kmap.h"

#include "../lib/kdef.h"
#include "../lib/kstring.h"
#include "paging.h"
#include "usercopy.h"

/* The frame of the physical address `at`, and the place of `at` in it. */
#define FRAME_OF(at) ((at) & ~(uintptr_t)(PAGE_SIZE - 1u))
#define PLACE_IN(at) ((uint32_t)((at) & (PAGE_SIZE - 1u)))

/** Copy `n` bytes between `buf` and the physical address `at`, to the frame
 * when `write`, through the processor's own mapping. */
static void piece_copy(uintptr_t at, uint8_t *buf, uint32_t n, int write)
{
    uint32_t flags;
    uint8_t *va = kmap_cpu(FRAME_OF(at), &flags);

    if (write) {
        k_memcpy(va + PLACE_IN(at), buf, n);
    } else {
        k_memcpy(buf, va + PLACE_IN(at), n);
    }
    kunmap_cpu(va, flags);
}

/** `kmap_read` in pieces by way of the stack. */
static K_NOINLINE int32_t read_pieces(uintptr_t at, uint32_t n, kmap_read_fn read, void *ctx)
{
    uint8_t buf[KMAP_PIECE];
    uint32_t done = 0, take;
    int32_t got;

    while (done < n) {
        take = n - done < sizeof(buf) ? n - done : (uint32_t)sizeof(buf);
        got = read(ctx, buf, take, done);
        if (got < 0) {
            return got;
        }
        piece_copy(at + done, buf, (uint32_t)got, 1);
        done += (uint32_t)got;
        if ((uint32_t)got < take) {
            break;
        }
    }
    return (int32_t)done;
}

int32_t kmap_read(uintptr_t at, uint32_t n, kmap_read_fn read, void *ctx)
{
    uint8_t *va = kmap_hold(FRAME_OF(at));
    int32_t got;

    if (!va) {
        return read_pieces(at, n, read, ctx);
    }
    got = read(ctx, va + PLACE_IN(at), n, 0);
    kunmap_temp(va);
    return got;
}

/* The copies between a frame and other memory: to a program's, to a program's
 * or the kernel's, and from a program's. */
enum kmap_copy { KMAP_TO_USER, KMAP_TO_BUFFER, KMAP_FROM_USER };

/** Copy `n` bytes as `how` says between `va` and the memory at `addr`: the
 * bytes not copied. */
static size_t copy_part(enum kmap_copy how, uint8_t *va, uintptr_t addr, size_t n)
{
    if (how == KMAP_TO_BUFFER) {
        return copy_to_buffer((void *)addr, va, n, BUFFER_FAULT);
    }
    return how == KMAP_TO_USER ? copy_to_user_left((void __user *)addr, va, n)
                               : copy_from_user_left(va, (const void __user *)addr, n);
}

/** `copy_frame` in pieces by way of the stack. */
static K_NOINLINE size_t copy_pieces(enum kmap_copy how, uintptr_t at, uintptr_t addr, size_t n)
{
    uint8_t buf[KMAP_PIECE];
    size_t done = 0, left = 0;
    uint32_t take;

    while (done < n && left == 0) {
        take = n - done < sizeof(buf) ? (uint32_t)(n - done) : (uint32_t)sizeof(buf);
        if (how != KMAP_FROM_USER) {
            piece_copy(at + done, buf, take, 0);
        }
        left = copy_part(how, buf, addr + done, take);
        take -= (uint32_t)left;
        if (how == KMAP_FROM_USER) {
            piece_copy(at + done, buf, take, 1);
        }
        done += take;
    }
    return n - done;
}

/** Copy `n` bytes as `how` says between the physical address `at`, in one
 * frame, and the memory at `addr`: the bytes not copied. */
static size_t copy_frame(enum kmap_copy how, uintptr_t at, uintptr_t addr, size_t n)
{
    uint8_t *va = kmap_hold(FRAME_OF(at));
    size_t left;

    if (!va) {
        return copy_pieces(how, at, addr, n);
    }
    left = copy_part(how, va + PLACE_IN(at), addr, n);
    kunmap_temp(va);
    return left;
}

size_t kmap_to_user(void __user *dst, uintptr_t at, size_t n)
{
    return copy_frame(KMAP_TO_USER, at, (__force uintptr_t)dst, n);
}

size_t kmap_to_buffer(void *dst, uintptr_t at, size_t n)
{
    return copy_frame(KMAP_TO_BUFFER, at, (uintptr_t)dst, n);
}

size_t kmap_from_user(uintptr_t at, const void __user *src, size_t n)
{
    return copy_frame(KMAP_FROM_USER, at, (__force uintptr_t)src, n);
}

void kmap_zero(uintptr_t at, uint32_t n)
{
    uint32_t flags;
    uint8_t *va = kmap_cpu(FRAME_OF(at), &flags);

    k_memset(va + PLACE_IN(at), 0, n);
    kunmap_cpu(va, flags);
}
