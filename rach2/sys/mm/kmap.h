/*
 * Work on one page frame that may sleep: a read of a file or a disk into it,
 * and a copy between it and a program's memory. Each goes through a temporary
 * mapping that is held meanwhile (`kmap_hold`, mm/paging.h), and through a
 * small buffer on the stack when every such mapping is held, so that none
 * fails for want of a mapping or waits for one. Linux's kmap waits there
 * (mm/highmem.c, map_new_virtual), which stands for good when each holder
 * waits for a thread that needs a mapping too, and its kmap_local, which
 * always has room, is of no use to a driver that fills the page from another
 * thread.
 */
#ifndef _KMAP_H_
#define _KMAP_H_

#include "../arch/arch.h"
#include "../lib/kint.h"
#include "../lib/kuser.h"

/* The bytes `kmap_read` asks for at a time without a mapping, a sector. */
#define KMAP_PIECE 512u

/** Read `n` bytes, from byte `done` of what `kmap_read` was asked for, to
 * the kernel's memory at `to`: the bytes read, fewer than `n` only at the end
 * of what there is to read, or a negative errno. May sleep. */
typedef int32_t (*kmap_read_fn)(void *ctx, uint8_t *to, uint32_t n, uint32_t done);

/**
 * Fill `n` bytes at the physical address `at`, which lie in one frame, by
 * `read`, called with `ctx`: once for all of them through a mapping, or for
 * KMAP_PIECE bytes at a time, from the first, when there is none. The bytes
 * read, fewer than `n` only when `read` gave fewer; or its error, after which
 * the bytes are not to be used. The caller keeps the frame. May sleep.
 */
int32_t kmap_read(uintptr_t at, uint32_t n, kmap_read_fn read, void *ctx);

/** `copy_to_user_left` (mm/usercopy.h) from the `n` bytes at the physical
 * address `at`, which lie in one frame, to a program's memory at `dst`: the
 * bytes not copied. The caller keeps the frame. May sleep. */
size_t kmap_to_user(void __user *dst, uintptr_t at, size_t n);

/** `kmap_to_user` for `dst` that is a program's memory or the kernel's, as
 * `copy_to_buffer` takes it with BUFFER_FAULT: the caller has checked an
 * address that a program gave. */
size_t kmap_to_buffer(void *dst, uintptr_t at, size_t n);

/** `copy_from_user_left` (mm/usercopy.h) from a program's memory at `src` to
 * the `n` bytes at the physical address `at`, which lie in one frame: the
 * bytes not copied, which are left as they were. The caller keeps the frame.
 * May sleep. */
size_t kmap_from_user(uintptr_t at, const void __user *src, size_t n);

/** Zero the `n` bytes at the physical address `at`, which lie in one frame.
 * Any context but between `kmap_cpu` and `kunmap_cpu`. */
void kmap_zero(uintptr_t at, uint32_t n);

#endif
