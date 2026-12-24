/* usercopy.c: the copies between kernel and user memory of usercopy.h. */

#include "usercopy.h"
#include "paging.h"
#include "../proc/process.h"
#include "mm.h"
#include "../arch/arch.h"

#include "../lib/kstring.h"
#include "../lib/kerrno.h"

/** The length test is written as `len > USER_ADDR_MAX - addr`, so that a
 * range whose end wraps past the top of the address space is refused
 * without an overflow. */
int user_range_ok(uintptr_t addr, size_t len)
{
    if (len == 0 || proc_window_covers(current_proc, addr, len)) {
        return 1;
    }
    if (addr < USER_ADDR_MIN || addr >= USER_ADDR_MAX) {
        return 0;
    }
    if (len > USER_ADDR_MAX - addr) {
        return 0;
    }
    return 1;
}

int user_span_ok(uintptr_t addr, size_t len)
{
    return addr <= USER_ADDR_MAX && len <= USER_ADDR_MAX - addr;
}

void user_window_open(void *buf, uint32_t len)
{
    current_proc->uwin_base = (uintptr_t)buf;
    current_proc->uwin_len = len;
}

void user_window_close(void)
{
    current_proc->uwin_len = 0;
    current_proc->uwin_base = 0;
}

/**
 * Copy `n` bytes between `dst` and `src`, of which `addr` is the user end,
 * for the copies of usercopy.h, and return the bytes not copied, 0 when all
 * were and `n` for a range outside user space. A kernel buffer the thread
 * opened to the checks (`user_window_open`) is copied as kernel memory. A
 * user range is copied with no lock (`arch_user_copy`), and a page that is
 * not there, or not writable for a write, faults and is brought in by the
 * page fault handler under the regions' lock, as a user's own access would
 * be: Linux's copy is a string move with an exception table's entry
 * (arch/x86/include/asm/uaccess_64.h:119-131), and only its fault takes the
 * address space's lock (arch/x86/mm/fault.c:1329, 1361). Another thread's
 * unmap during the copy ends it at the page that went. The bytes not
 * copied of `dst` are left as they were.
 */
static size_t user_copy(void *dst, const void *src, uintptr_t addr, size_t n)
{
    if (n == 0) {
        return 0;
    }
    if (!user_range_ok(addr, n)) {
        return n;
    }
    if (proc_window_covers(current_proc, addr, n)) {
        k_memcpy(dst, src, n);
        return 0;
    }
    if (!current_proc || !current_proc->mm) {
        return n;
    }
    return arch_user_copy(dst, src, n);
}

/** What a short copy did not fill of `dst` is zeroed, as Linux's
 * `_copy_from_user` zeroes it (include/linux/uaccess.h:180-184). */
int copy_from_user(void *dst, const void __user *src, size_t n)
{
    size_t left = user_copy(dst, (const void __force *)src, (__force uintptr_t)src, n);

    if (left == 0) {
        return 0;
    }
    k_memset((char *)dst + (n - left), 0, left);
    return -EFAULT;
}

int copy_to_user(void __user *dst, const void *src, size_t n)
{
    return user_copy((void __force *)dst, src, (__force uintptr_t)dst, n) == 0 ? 0 : -EFAULT;
}

size_t copy_from_user_left(void *dst, const void __user *src, size_t n)
{
    return user_copy(dst, (const void __force *)src, (__force uintptr_t)src, n);
}

size_t copy_to_user_left(void __user *dst, const void *src, size_t n)
{
    return user_copy((void __force *)dst, src, (__force uintptr_t)dst, n);
}

int buffer_is_user(uintptr_t addr)
{
    return addr >= USER_ADDR_MIN && addr < USER_ADDR_MAX &&
           !proc_window_covers(current_proc, addr, 1);
}

/** `user_copy`, whose faults are not resolved unless `fault` is set. A copy
 * inside one that faults may not, so the flag is put back as it was. */
static size_t buffer_copy(void *dst, const void *src, uintptr_t addr, size_t n, int fault)
{
    uint32_t was;
    size_t left;

    if (fault || !current_proc) {
        return user_copy(dst, src, addr, n);
    }
    was = current_proc->user_nofault;
    current_proc->user_nofault = 1;
    left = user_copy(dst, src, addr, n);
    current_proc->user_nofault = was;
    return left;
}

size_t copy_to_buffer(void *dst, const void *src, size_t n, int fault)
{
    static const uint8_t zeros[256];
    size_t take, left;

    if (!buffer_is_user((uintptr_t)dst)) {
        if (src) {
            k_memcpy(dst, src, n);
        } else {
            k_memset(dst, 0, n);
        }
        return 0;
    }
    if (src) {
        return buffer_copy(dst, src, (uintptr_t)dst, n, fault);
    }
    for (; n > 0; n -= take, dst = (uint8_t *)dst + take) {
        take = n < sizeof(zeros) ? n : sizeof(zeros);
        left = buffer_copy(dst, zeros, (uintptr_t)dst, take, fault);
        if (left != 0) {
            return n - (take - left);
        }
    }
    return 0;
}

size_t copy_from_buffer(void *dst, const void *src, size_t n, int fault)
{
    if (!buffer_is_user((uintptr_t)src)) {
        k_memcpy(dst, src, n);
        return 0;
    }
    return buffer_copy(dst, src, (uintptr_t)src, n, fault);
}

/** Whether the aligned word at the user address `addr` may be tried: it lies
 * in user space, or in the thread's window, and there is an address space to
 * find it in. */
static int user_word_ok(uintptr_t addr)
{
    return (addr & 3u) == 0 && user_range_ok(addr, 4) && current_proc && current_proc->mm;
}

/** The load is one instruction that takes no lock and may fault, as
 * `user_copy`'s string move, so that a page reclaimed just before it comes in
 * again. */
int get_user_u32(uint32_t *val, uintptr_t src)
{
    if (!user_word_ok(src) || arch_user_load(val, (const uint32_t *)src) != 0) {
        return -EFAULT;
    }
    return 0;
}

int cmpxchg_user_u32(uintptr_t dst, uint32_t old, uint32_t value, uint32_t *prev)
{
    if (!user_word_ok(dst) || arch_user_cmpxchg((uint32_t *)dst, old, value, prev) != 0) {
        return -EFAULT;
    }
    return 0;
}

/** The access is tried, and its fault is what says that the page is not
 * there, since reclaim may take a page after any check made before it: the
 * regions' lock held to read does not keep reclaim out, which takes it to
 * read as well. */
int get_user_u32_nofault(uint32_t *val, uintptr_t src)
{
    int left;

    if (!user_word_ok(src)) {
        return -EFAULT;
    }
    current_proc->user_nofault = 1;
    left = arch_user_load(val, (const uint32_t *)src);
    current_proc->user_nofault = 0;
    return left != 0 ? -EFAULT : 0;
}

int cmpxchg_user_u32_nofault(uintptr_t dst, uint32_t old, uint32_t value, uint32_t *prev)
{
    int left;

    if (!user_word_ok(dst)) {
        return -EFAULT;
    }
    current_proc->user_nofault = 1;
    left = arch_user_cmpxchg((uint32_t *)dst, old, value, prev);
    current_proc->user_nofault = 0;
    return left != 0 ? -EFAULT : 0;
}

/**
 * The bytes from `addr` that a string of at most `n` may lie in: those to
 * the end of the thread's window when it holds `addr`, else those to the end
 * of user space, or 0 for an address in neither or with no address space. So
 * a string that ends before the edge is taken, and only one that reaches it
 * fails.
 */
static uint32_t user_string_room(uintptr_t addr, uint32_t n)
{
    uintptr_t room;

    if (proc_window_covers(current_proc, addr, 1)) {
        room = current_proc->uwin_len - (addr - current_proc->uwin_base);
    } else if (!user_range_ok(addr, 1) || !current_proc || !current_proc->mm) {
        return 0;
    } else {
        room = USER_ADDR_MAX - addr;
    }
    return room < n ? (uint32_t)room : n;
}

/** What a string call returns for `len`, the answer of `arch_user_strcpy` or
 * `arch_user_strlen` over `room` bytes of the `n` asked for: a string that
 * ran to the edge of user space or of the window is one that runs into
 * memory it may not read. */
static int user_string_end(size_t len, uint32_t room, uint32_t n)
{
    if (len == ARCH_USER_FAULT || (len == room && room < n)) {
        return -EFAULT;
    }
    return len == room ? -ENAMETOOLONG : (int)len;
}

/** The copy takes no lock and faults its pages in as it reaches them, as
 * `user_copy`'s, and as Linux's strncpy_from_user, whose loads have exception
 * table's entries (lib/strncpy_from_user.c). Each byte is read once and
 * tested as it was copied, so a concurrent store to the string cannot make
 * the copy end without its NUL. */
int strncpy_from_user(char *dst, const char __user *src, uint32_t n)
{
    uint32_t room;

    if (n == 0) {
        return -EINVAL;
    }
    room = user_string_room((__force uintptr_t)src, n);
    return user_string_end(arch_user_strcpy(dst, (const char __force *)src, room), room, n);
}

int strnlen_user(const char __user *src, uint32_t n)
{
    uint32_t room;

    if (n == 0) {
        return -EINVAL;
    }
    room = user_string_room((__force uintptr_t)src, n);
    return user_string_end(arch_user_strlen((const char __force *)src, room), room, n);
}
