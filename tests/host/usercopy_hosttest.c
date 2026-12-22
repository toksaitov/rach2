/**
 * Host test of the kernel's accesses to user memory when a page goes between
 * one access and the next, as reclaim takes it.
 *
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-inputs: rach2/sys/arch/x86_64/usercopy.s
 * host-cflags: -DRACH2_HOST_X86_64
 * host-cflags: -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast
 *
 * The calls are the kernel's usercopy.c. On Linux on x86-64 the accesses are
 * the kernel's too, x86-64's usercopy.s with the table of its fixups,
 * userfix.c: user memory is host pages at a user address, and a page that
 * reclaim took is one the host may not touch, so that the access itself
 * faults. The handler of that signal is a model of the page fault handler: it
 * ends the access at its fixup when the thread's faults are not to be
 * resolved, or when the page is in no region, and otherwise brings the page
 * in and runs the instruction again. A fault outside the accesses of
 * usercopy.s, which a check made before the access does not rule out, is
 * the kernel's panic and fails its row. On another host, whose assembler or
 * signal frame is not that one, the accesses are models in C that ask the
 * same handler before each byte or word, and every row runs over them.
 *
 * Returns 0 when every row passes, 1 otherwise.
 */
#if defined(__linux__) && defined(__x86_64__)
#define REAL_FAULTS 1
#else
#define REAL_FAULTS 0
#endif

#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#if REAL_FAULTS
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>
#endif

#include "mm/usercopy.c"

#define USER_PAGES 4

#if REAL_FAULTS
#include "arch/x86/userfix.c"

__asm__(".include \"rach2/sys/arch/x86_64/usercopy.s\"\n.text\n");

/* The user pages, which main maps there. */
static char *const memory = (char *)0x10000000ul;
static sigjmp_buf panicked;
#else
static char memory[USER_PAGES * PAGE_SIZE] __attribute__((aligned(PAGE_SIZE)));
#endif

/* What the model's page tables and regions hold for a page: no region, one
 * that reclaim or nobody yet has the page of, a page that is shared by a
 * fork and may be read alone, and a page that may be written. */
enum page_state { PAGE_HOLE, PAGE_AWAY, PAGE_COW, PAGE_HERE };

static enum page_state pages[USER_PAGES];
static process_t thread;
static struct mm space;
struct percpu cpu_table[NR_CPUS] = {{.current = &thread}};

/* The page reclaim takes when the next fault brings another in, or -1. */
static int taken_on_fault = -1;
static int resolved, ended, failures;
static const char *row;

/** Fail the row under way for `what`. */
static void fail(const char *what)
{
    printf("usercopy-hosttest: failed: %s: %s\n", row, what);
    failures++;
}

#define CHECK(condition, what) \
    do {                       \
        if (!(condition)) {    \
            fail(what);        \
        }                      \
    } while (0)

/** The host's address of the user page `page`. */
static char *user_page(int page)
{
    return memory + (size_t)page * PAGE_SIZE;
}

/** Put `page` in `state`, with its bytes as they were, and let the host's
 * page tables, where the faults are real, allow what that state allows. */
static void page_set(int page, enum page_state state)
{
    pages[page] = state;
#if REAL_FAULTS
    if (mprotect(user_page(page), PAGE_SIZE,
                 state == PAGE_HERE  ? PROT_READ | PROT_WRITE
                 : state == PAGE_COW ? PROT_READ
                                     : PROT_NONE) != 0) {
        perror("usercopy-hosttest: mprotect");
        failures++;
    }
#endif
}

/** Every page there and zero, with nothing counted, for the row `name`. */
static void row_begin(const char *name)
{
    int i;

    row = name;
    for (i = 0; i < USER_PAGES; i++) {
        page_set(i, PAGE_HERE);
        memset(user_page(i), 0, PAGE_SIZE);
    }
    thread.mm = &space;
    thread.user_nofault = 0;
    taken_on_fault = -1;
    resolved = 0;
    ended = 0;
}

/**
 * The page fault handler's model for an access to `addr`: 1 with its page
 * brought in, and the page `taken_on_fault` names taken meanwhile, or 0 for
 * an access that ends at its fixup.
 */
static int fault_served(uintptr_t addr, int write)
{
    uintptr_t base = (uintptr_t)memory;
    int page = -1;

    if (addr >= base && addr < base + USER_PAGES * PAGE_SIZE) {
        page = (int)((addr - base) / PAGE_SIZE);
    }
    if (thread.user_nofault || page < 0 || pages[page] == PAGE_HOLE) {
        ended++;
        return 0;
    }
    page_set(page, write ? PAGE_HERE : PAGE_COW);
    resolved++;
    if (taken_on_fault >= 0 && taken_on_fault != page) {
        page_set(taken_on_fault, PAGE_AWAY);
        taken_on_fault = -1;
    }
    return 1;
}

#if REAL_FAULTS
/** The host's fault as the kernel's: one of an instruction in no entry of
 * the table is the panic. */
static void page_fault_signal(int signo, siginfo_t *info, void *context)
{
    greg_t *regs = ((ucontext_t *)context)->uc_mcontext.gregs;
    isr_params_t frame;

    (void)signo;
    memset(&frame, 0, sizeof(frame));
    FRAME_PC(&frame) = (uintptr_t)regs[REG_RIP];
    if (!arch_user_fixup(&frame)) {
        siglongjmp(panicked, 1);
    }
    if (!fault_served((uintptr_t)info->si_addr, (regs[REG_ERR] & 2) != 0)) {
        regs[REG_RIP] = (greg_t)FRAME_PC(&frame);
    }
}
#else
/** Whether the byte or word at `at` can be touched, its fault served; the
 * thread's window is kernel memory and never faults. */
static int touch(const void *at, int write)
{
    uintptr_t addr = (uintptr_t)at, base = (uintptr_t)memory;

    if (proc_window_covers(&thread, addr, 1)) {
        return 1;
    }
    if (addr >= base && addr < base + USER_PAGES * PAGE_SIZE &&
        pages[(addr - base) / PAGE_SIZE] >= (write ? PAGE_HERE : PAGE_COW)) {
        return 1;
    }
    return fault_served(addr, write);
}

/** Whether `at` is in the user pages, for the copies, whose user end is one
 * of two. */
static int is_user(const void *at)
{
    return (uintptr_t)at - (uintptr_t)memory < USER_PAGES * PAGE_SIZE;
}

size_t arch_user_copy(void *dst, const void *src, size_t n)
{
    char *to = dst;
    const char *from = src;

    for (; n != 0; n--, to++, from++) {
        if (is_user(dst) ? !touch(to, 1) : !touch(from, 0)) {
            break;
        }
        *to = *from;
    }
    return n;
}

size_t arch_user_strcpy(char *dst, const char *src, size_t n)
{
    size_t i;

    for (i = 0; i < n; i++) {
        if (!touch(src + i, 0)) {
            return ARCH_USER_FAULT;
        }
        dst[i] = src[i];
        if (dst[i] == '\0') {
            break;
        }
    }
    return i;
}

size_t arch_user_strlen(const char *src, size_t n)
{
    size_t i;

    for (i = 0; i < n; i++) {
        if (!touch(src + i, 0)) {
            return ARCH_USER_FAULT;
        }
        if (src[i] == '\0') {
            break;
        }
    }
    return i;
}

int arch_user_load(uint32_t *val, const uint32_t *src)
{
    if (!touch(src, 0)) {
        return 1;
    }
    *val = *src;
    return 0;
}

int arch_user_cmpxchg(uint32_t *dst, uint32_t old, uint32_t value, uint32_t *prev)
{
    if (!touch(dst, 1)) {
        return 1;
    }
    *prev = *dst;
    if (*prev == old) {
        *dst = value;
    }
    return 0;
}
#endif

/** `strncpy_from_user`: the whole string when its pages went before the copy
 * or during it, and -EFAULT only for a page in no region. */
static void string_copy_rows(void)
{
    char *s = user_page(1) - 5;
    char got[PAGE_SIZE];

    row_begin("a string whose page reclaim took");
    strcpy(user_page(0) + 8, "/bin/sh");
    page_set(0, PAGE_AWAY);
    CHECK(strncpy_from_user(got, user_page(0) + 8, sizeof(got)) == 7, "the copy's length");
    CHECK(memcmp(got, "/bin/sh", 8) == 0, "the copy's bytes");
    CHECK(resolved == 1, "the page did not fault in once");

    row_begin("a string over two pages, the first taken as the second comes in");
    strcpy(s, "0123456789");
    page_set(1, PAGE_AWAY);
    taken_on_fault = 0;
    CHECK(strncpy_from_user(got, s, sizeof(got)) == 10, "the copy's length");
    CHECK(memcmp(got, "0123456789", 11) == 0, "the copy's bytes");
    CHECK(resolved == 1, "the page did not fault in once");

    row_begin("a string that runs into a page in no region");
    memset(s, 'a', 5);
    page_set(1, PAGE_HOLE);
    CHECK(strncpy_from_user(got, s, sizeof(got)) == -EFAULT, "the copy did not fail");
    CHECK(ended == 1, "the copy did not end at its fixup");
    CHECK(strncpy_from_user(got, s, 5) == -ENAMETOOLONG, "a bound before the page");
    s[4] = '\0';
    CHECK(strncpy_from_user(got, s, sizeof(got)) == 4, "a string that ends before the page");

    row_begin("a string copy's bound");
    strcpy(user_page(0), "abc");
    memset(got, 'z', 8);
    CHECK(strncpy_from_user(got, user_page(0), 3) == -ENAMETOOLONG, "no room for the NUL");
    CHECK(memcmp(got, "abcz", 4) == 0, "a byte past the bound was written");
    CHECK(strncpy_from_user(got, user_page(0), 4) == 3, "room for the NUL alone");
    CHECK(memcmp(got, "abc\0z", 5) == 0, "the bytes at the bound");
    CHECK(strncpy_from_user(got, user_page(0), 0) == -EINVAL, "a bound of 0");
    CHECK(strncpy_from_user(got, NULL, 4) == -EFAULT, "a string at address 0");
}

/** `strnlen_user`: the rows of `string_copy_rows` for the length alone, and
 * the bounds of the thread's window, which both take alike. */
static void string_length_rows(void)
{
    char *s = user_page(1) - 5;
    char window[8];

    row_begin("the length of a string whose page reclaim took");
    strcpy(user_page(0) + 8, "/bin/sh");
    page_set(0, PAGE_AWAY);
    CHECK(strnlen_user(user_page(0) + 8, 100) == 7, "the length");
    CHECK(resolved == 1, "the page did not fault in once");

    row_begin("the length of a string over two pages that reclaim took");
    strcpy(s, "0123456789");
    page_set(0, PAGE_AWAY);
    page_set(1, PAGE_AWAY);
    taken_on_fault = 0;
    CHECK(strnlen_user(s, 100) == 10, "the length");
    CHECK(resolved == 2, "the pages did not each fault in once");

    row_begin("the length of a string that runs into a page in no region");
    memset(s, 'a', 5);
    page_set(1, PAGE_HOLE);
    CHECK(strnlen_user(s, 100) == -EFAULT, "the length did not fail");
    CHECK(ended == 1, "the length did not end at its fixup");
    CHECK(strnlen_user(s, 5) == -ENAMETOOLONG, "a bound before the page");
    s[4] = '\0';
    CHECK(strnlen_user(s, 100) == 4, "a string that ends before the page");
    CHECK(strnlen_user(s, 0) == -EINVAL, "a bound of 0");
    CHECK(strnlen_user((const char *)USER_ADDR_MAX, 4) == -EFAULT, "a string past user space");

    row_begin("a string in the thread's window");
    memset(window, 'w', sizeof(window));
    user_window_open(window, sizeof(window));
    CHECK(strnlen_user(window, 100) == -EFAULT, "a string that runs past the window");
    CHECK(strnlen_user(window + 2, 6) == -ENAMETOOLONG, "a bound at the window's end");
    window[7] = '\0';
    CHECK(strnlen_user(window + 2, 100) == 5, "a string that ends in the window");
    user_window_close();
    thread.mm = NULL;
    CHECK(strnlen_user(user_page(0), 4) == -EFAULT, "a string with no address space");
}

/** `get_user_u32`. */
static void load_rows(void)
{
    uint32_t *word = (uint32_t *)(void *)user_page(2);
    uintptr_t at = (uintptr_t)word;
    uint32_t got = 0;

    row_begin("the load of a word whose page reclaim took");
    *word = 0x12345678u;
    page_set(2, PAGE_AWAY);
    CHECK(get_user_u32(&got, at) == 0 && got == 0x12345678u, "the word");
    CHECK(resolved == 1, "the page did not fault in once");

    row_begin("the load of a word in no region");
    page_set(2, PAGE_HOLE);
    CHECK(get_user_u32(&got, at) == -EFAULT && ended == 1, "the load did not end at its fixup");
    CHECK(get_user_u32(&got, at - PAGE_SIZE + 2) == -EFAULT, "an address that is not aligned");
}

/** `cmpxchg_user_u32`. */
static void exchange_rows(void)
{
    uint32_t *word = (uint32_t *)(void *)user_page(2);
    uintptr_t at = (uintptr_t)word;
    uint32_t got = 0;

    row_begin("the exchange of a word whose page reclaim took");
    *word = 5;
    page_set(2, PAGE_AWAY);
    CHECK(cmpxchg_user_u32(at, 5, 9, &got) == 0 && got == 5, "what the word held");
    CHECK(*word == 9, "the exchange did not store");
    CHECK(resolved == 1, "the page did not fault in once");
    page_set(2, PAGE_COW);
    CHECK(cmpxchg_user_u32(at, 8, 7, &got) == 0 && got == 9, "an exchange that differs");
    CHECK(*word == 9 && pages[2] == PAGE_HERE, "an exchange that differs stored, or took no fault");

    row_begin("the exchange of a word in no region");
    page_set(2, PAGE_HOLE);
    CHECK(cmpxchg_user_u32(at, 0, 1, &got) == -EFAULT && ended == 1,
          "the exchange did not end at its fixup");
    CHECK(cmpxchg_user_u32(USER_ADDR_MAX, 0, 1, &got) == -EFAULT, "a word past user space");
}

/** `get_user_u32_nofault`: a miss is reported and brings nothing in, and the
 * word is found once the caller has brought it in. */
static void nofault_load_rows(void)
{
    uint32_t *word = (uint32_t *)(void *)user_page(2);
    uintptr_t at = (uintptr_t)word;
    uint32_t got = 77;

    row_begin("a word loaded with no fault");
    *word = 5;
    page_set(2, PAGE_COW);
    CHECK(get_user_u32_nofault(&got, at) == 0 && got == 5, "a page that is there");
    got = 77;
    page_set(2, PAGE_AWAY);
    CHECK(get_user_u32_nofault(&got, at) == -EFAULT, "a page reclaim took");
    CHECK(got == 77, "a miss wrote the answer");
    CHECK(resolved == 0 && pages[2] == PAGE_AWAY, "a miss brought the page in");
    CHECK(thread.user_nofault == 0, "the thread's faults stay off after a miss");
    page_set(2, PAGE_HERE);
    CHECK(get_user_u32_nofault(&got, at) == 0 && got == 5, "the page back");
}

/** `cmpxchg_user_u32_nofault`, as `nofault_load_rows`. */
static void nofault_exchange_rows(void)
{
    uint32_t *word = (uint32_t *)(void *)user_page(2);
    uintptr_t at = (uintptr_t)word;
    uint32_t got = 77;

    row_begin("a word exchanged with no fault");
    *word = 5;
    CHECK(cmpxchg_user_u32_nofault(at, 5, 6, &got) == 0 && got == 5 && *word == 6,
          "a page that is there");
    page_set(2, PAGE_AWAY);
    CHECK(cmpxchg_user_u32_nofault(at, 6, 7, &got) == -EFAULT, "a page reclaim took");
    page_set(2, PAGE_COW);
    CHECK(cmpxchg_user_u32_nofault(at, 6, 7, &got) == -EFAULT, "a page not writable now");
    CHECK(*word == 6, "a miss changed the word");
    CHECK(resolved == 0 && pages[2] == PAGE_COW, "a miss brought the page in");
    CHECK(thread.user_nofault == 0, "the thread's faults stay off after a miss");
    page_set(2, PAGE_HERE);
    CHECK(cmpxchg_user_u32_nofault(at, 6, 7, &got) == 0 && got == 6 && *word == 7, "the page back");
}

/** The copies: whole over a page that went, and short by the exact bytes at
 * one in no region, whether a word or a byte faults first. */
static void copy_rows(void)
{
    char got[64];
    int n;

    row_begin("a copy over a page reclaim took");
    memcpy(user_page(1) - 8, "abcdefghijklmnop", 16);
    page_set(0, PAGE_AWAY);
    page_set(1, PAGE_AWAY);
    CHECK(copy_from_user(got, user_page(1) - 8, 16) == 0, "the copy in");
    CHECK(memcmp(got, "abcdefghijklmnop", 16) == 0, "its bytes");
    CHECK(resolved == 2, "its pages did not each fault in once");
    page_set(1, PAGE_COW);
    CHECK(copy_to_user(user_page(1), "xyz", 3) == 0, "the copy out");
    CHECK(memcmp(user_page(1), "xyzl", 4) == 0, "the bytes out");

    row_begin("a copy that runs into a page in no region");
    page_set(1, PAGE_HOLE);
    for (n = 0; n < 24; n++) {
        CHECK(copy_from_user_left(got, user_page(1) - n, (size_t)n + 13) == 13, "the bytes left");
    }
}

#if REAL_FAULTS
/** Map the user pages and take the host's faults: 1, or 0 with the host's
 * error printed. */
static int faults_begin(void)
{
    struct sigaction action;

    if (mmap(memory, USER_PAGES * PAGE_SIZE, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != memory) {
        perror("usercopy-hosttest: mmap");
        return 0;
    }
    memset(&action, 0, sizeof(action));
    action.sa_sigaction = page_fault_signal;
    action.sa_flags = SA_SIGINFO | SA_NODEFER;
    if (sigaction(SIGSEGV, &action, NULL) != 0) {
        perror("usercopy-hosttest: sigaction");
        return 0;
    }
    return 1;
}
#endif

/** Run each group of rows; a fault outside the accesses ends its group. */
int main(void)
{
    static void (*const groups[])(void) = {
        string_copy_rows,  string_length_rows,    load_rows, exchange_rows,
        nofault_load_rows, nofault_exchange_rows, copy_rows,
    };
    unsigned int i;

#if REAL_FAULTS
    if (!faults_begin()) {
        return 1;
    }
#endif
    for (i = 0; i < sizeof(groups) / sizeof(groups[0]); i++) {
#if REAL_FAULTS
        if (sigsetjmp(panicked, 1) != 0) {
            fail("the kernel panicked: a page fault in kernel mode");
            continue;
        }
#endif
        groups[i]();
    }
    if (failures != 0) {
        return 1;
    }
    printf("usercopy-hosttest: ok\n");
    return 0;
}
