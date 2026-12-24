/*
 * The copies between kernel and user memory. These helpers check a user
 * range and copy, so that a kernel touch of a bad user address becomes
 * -EFAULT in one place and not a panic in whichever system call
 * dereferenced it: `copy_from_user` and `copy_to_user` copy with no lock
 * and bring in a page that is not present in the page fault handler, as a
 * user's access would, ending short at a page it cannot serve, and the
 * others make their accesses in the same way. User
 * pointers are marked __user (lib/kuser.h), so that sparse reports one
 * dereferenced outside these helpers. Linux has the same names; BSD has
 * copyin, copyout and copyinstr.
 *
 * The copies back pages as a fault would, for the current process, and so
 * may sleep: taking frames back from the caches can wait on a writeback.
 * With no current process, or one without an address space, every non-empty
 * copy is -EFAULT.
 */
#ifndef _USERCOPY_H_
#define _USERCOPY_H_

#include "../arch/arch.h"
#include "../lib/kint.h"
#include "../lib/kuser.h"

/* A user's `size_t` length as the 32 bits the kernel's buffers count in,
 * a length past 4 GiB taken as the most that fits. */
#define USER_LEN32(n) ((n) == (uint32_t)(n) ? (uint32_t)(n) : 0xFFFFFFFFu)

/* The count of one read or write, at most Linux's MAX_RW_COUNT, the largest
 * int rounded down to a page, so that the bytes it moves fit the signed
 * 32-bit result the calls return: a larger count moves that many, as on
 * Linux, and never reads as an error. */
#define USER_RW_MAX    0x7FFFF000u
#define USER_RW_LEN(n) ((n) > USER_RW_MAX ? USER_RW_MAX : (uint32_t)(n))

/* Whether `v`, a result that is either a user address or a negative errno,
 * is the errno: one of the last 4095 values, as Linux's IS_ERR_VALUE has it.
 * A sign test is wrong, since on i686 an address above 2 GiB is negative as
 * a long. */
#define USER_ADDR_ERRNO(v) ((unsigned long)(v) > (unsigned long)-4096L)

/** 1 if [addr, addr + len) lies wholly within user space, USER_ADDR_MIN to
 * USER_ADDR_MAX (arch/arch.h), and does not wrap, or within the thread's
 * window (`user_window_open`); else 0. An empty range is always 1. */
int user_range_ok(uintptr_t addr, size_t len);

/** 1 if [addr, addr + len) ends at or below USER_ADDR_MAX and does not
 * wrap, as Linux's access_ok, which unlike `user_range_ok` takes a range
 * that starts below USER_ADDR_MIN, 0 among them; else 0. For a range kept
 * to be reached later, whose reach then fails on a page that is not
 * there. */
int user_span_ok(uintptr_t addr, size_t len);

/**
 * Let the calling thread's user-copy checks take the `len` bytes of kernel
 * memory at `buf` as a present, writable user range, until
 * `user_window_close`: `user_range_ok`, and with it `copy_from_user`,
 * `copy_to_user` and the system call layer's buffer checks, and
 * `vm_prefault_range`. sendfile, splice and copy_file_range open one
 * around a buffer they pass to the read and write paths of a descriptor,
 * which take only user addresses, as Linux's set_fs(KERNEL_DS) once let
 * kernel_read and kernel_write do. One window at a time; the thread's
 * other addresses are checked as before.
 */
void user_window_open(void *buf, uint32_t len);

/** Close the calling thread's window (`user_window_open`). */
void user_window_close(void);

/** Copy `n` bytes from the user address `src` into `dst`: 0, also for an
 * `n` of 0, or -EFAULT when a byte of the source is outside user space, in
 * no region that may be read, or cannot be backed. The bytes before the
 * fault are copied and the rest of `dst` is zeroed, as on Linux, so a
 * caller whose `dst` is live state copies into a local first and publishes
 * it only on success, or uses `copy_from_user_left`. */
int copy_from_user(void *dst, const void __user *src, size_t n);

/** Copy `n` bytes from `src` to the user address `dst`, after making each
 * copy-on-write page of it private: 0, also for an `n` of 0, or -EFAULT when
 * a byte of the destination is outside user space, in no region that may be
 * written, or cannot be backed. */
int copy_to_user(void __user *dst, const void *src, size_t n);

/** `copy_from_user`, but returning the bytes not copied, 0 when all were,
 * and leaving the bytes not copied of `dst` as they were, as Linux's
 * __copy_from_user does: for a destination whose old bytes must survive a
 * fault, such as a buffer object's pages a write goes into. */
size_t copy_from_user_left(void *dst, const void __user *src, size_t n);

/** `copy_to_user`, but returning the bytes not copied, 0 when all were, as
 * Linux's copy_to_user does: the bytes before a fault are in `dst`, for a
 * caller that counts them in its result. */
size_t copy_to_user_left(void __user *dst, const void *src, size_t n);

/* Whether a copy of a buffer brings in a page of the caller's memory that
 * is not there, for `copy_to_buffer` and `copy_from_buffer`. */
#define BUFFER_FAULT   1
#define BUFFER_NOFAULT 0

/**
 * Copy `n` bytes from `src`, or zeros for NULL, to `dst`, the buffer a file
 * is read into: the calling process's memory, or the kernel's own, which an
 * address outside user space or in the thread's window
 * (`user_window_open`) is. Returns the bytes not copied, 0 when all were;
 * those before them are in `dst`. With BUFFER_FAULT a page that is not
 * there comes in as in `copy_to_user`, which may sleep; with BUFFER_NOFAULT
 * the copy ends there and takes no lock, for a caller that holds a file's
 * lock or a spinlock, which lets it go, brings the page in
 * (`vm_prefault_range`) and tries again, as Linux's file reads copy with
 * page faults disabled (`copy_folio_to_iter_atomic`). No check beforehand
 * says that a page stays, since an unmap waits for no file's lock.
 */
size_t copy_to_buffer(void *dst, const void *src, size_t n, int fault);

/**
 * Copy `n` bytes to `dst` from `src`, the buffer a file is written from,
 * which is memory of either kind and with `fault` as in `copy_to_buffer`.
 * Returns the bytes not copied, which are left as they were in `dst`.
 */
size_t copy_from_buffer(void *dst, const void *src, size_t n, int fault);

/** Whether `addr`, of a buffer as `copy_to_buffer` takes, is the calling
 * process's memory and not the kernel's. */
int buffer_is_user(uintptr_t addr);

/**
 * Read the aligned 32-bit user word at `src` into `*val` in one load, which a
 * store from another processor cannot tear, with the checks and the faults
 * of `copy_from_user`; 0, or -EFAULT for an address that is not aligned or
 * that `copy_from_user` would answer with -EFAULT.
 */
int get_user_u32(uint32_t *val, uintptr_t src);

/**
 * Store `value` in the aligned 32-bit user word at `dst` if it holds `old`,
 * in one compare-and-exchange no other processor's access comes between,
 * with the checks and the faults of `copy_to_user`; what the word held
 * goes to `*prev`. 0, or -EFAULT for an address that is not aligned or that
 * `copy_to_user` would answer with -EFAULT.
 */
int cmpxchg_user_u32(uintptr_t dst, uint32_t old, uint32_t value, uint32_t *prev);

/**
 * `get_user_u32` for a caller that may not sleep, as under a spinlock: a
 * fault of the load is not resolved and nothing is brought in
 * (`struct process`'s `user_nofault`). 0, or -EFAULT for an address
 * that is not aligned or not in user space, or whose page is not there, in
 * which case the caller lets its locks go, brings the page in
 * (`vm_prefault_range`) and tries again, as Linux's futex_get_value_locked
 * asks of its callers (kernel/futex/core.c:466).
 */
int get_user_u32_nofault(uint32_t *val, uintptr_t src);

/**
 * `cmpxchg_user_u32` under the same conditions as `get_user_u32_nofault`,
 * as Linux's futex_cmpxchg_value_locked (kernel/futex/core.c:455): 0, with
 * what the word held in `*prev`, or -EFAULT for a page that is not there or
 * not writable now, which leaves the word as it was.
 */
int cmpxchg_user_u32_nofault(uintptr_t dst, uint32_t old, uint32_t value, uint32_t *prev);

/**
 * Copy the NUL-terminated string at the user address `src` into `dst`, at
 * most `n` bytes. Each page is brought in as the copy reaches it, so a string
 * that ends before a page outside every region is copied. Returns the
 * length, the NUL not counted but copied; -EINVAL for an `n` of 0; -EFAULT
 * when a byte lies outside user space or cannot be read; -ENAMETOOLONG when
 * no NUL is among the first `n` bytes, and `dst` then has `n` bytes and no
 * NUL.
 */
int strncpy_from_user(char *dst, const char __user *src, uint32_t n);

/**
 * The length of the NUL-terminated string at the user address `src`, the
 * NUL not counted, when its NUL is among the first `n` bytes; the pages come
 * in as `strncpy_from_user`'s do. -ENAMETOOLONG when the NUL is
 * not there, -EFAULT for an address the caller may not read, and -EINVAL
 * for an `n` of 0. The string can change before the caller reads it again,
 * so a copy after bounds itself by this length.
 */
int strnlen_user(const char __user *src, uint32_t n);

#endif /* _USERCOPY_H_ */
