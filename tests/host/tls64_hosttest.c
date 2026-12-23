/**
 * Check x86-64's thread pointer and arch_prctl, `arch/x86_64/tls.c`, over a
 * model of the three base registers and the FS and GS selectors, compiled
 * with x86-64's `cpu.h`.
 *
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-cflags: -DRACH2_HOST_X86_64
 *
 * A base at or above USER_ADDR_MAX, the end of user space, makes ARCH_SET_FS,
 * ARCH_SET_GS and clone's CLONE_SETTLS fail with EPERM, and changes neither the
 * process record nor a register; the last user address below it, and 0, are
 * taken. ARCH_SET_FS loads the null selector into FS and then writes the
 * record's `tls_base` and FS's base, ARCH_SET_GS loads it into GS and then
 * writes the record's `gs_base` and the kernel GS base register, where the
 * program's base waits during a call; neither touches the other register's
 * selector or the kernel's own GS base. A selector load in the model leaves a
 * base no call asks for, as a load may on a processor, so a base written before
 * the load fails. ARCH_GET_FS and ARCH_GET_GS read the registers, which a
 * selector the program loaded may have changed, not the record. An address that
 * cannot be written is EFAULT, another code EINVAL, and a call with no process
 * ESRCH. A change of a TLS entry reaches a selector of it at any RPL.
 */
#include "arch/x86_64/percpu.h"

static struct cpu model_cpu;

/** Give TLS descriptor writes the model's GDT. */
static struct cpu *model_cpu_self(void)
{
    return &model_cpu;
}

#define cpu_self model_cpu_self
#include "arch/x86_64/tls.c"
#undef cpu_self
#include "lib/kstring.h"

extern int printf(const char *format, ...);

struct percpu cpu_table[NR_CPUS];
static process_t proc;
static isr_params_t frame;
static uint64_t fs_base, gs_base, kernel_gs_base;
static unsigned int fs_sel, gs_sel, ds_sel, es_sel;
static uint64_t stored;
static struct user_desc stored_desc;
static int failures;

/* The base a selector load leaves in the model, and the selector a
 * program loaded before each call. */
#define LOADED_BASE 0xBADBA5Eul
#define USER_SEL    0x2Bu

/* The address at which copy_to_user fails. */
#define BAD_ADDR 0x1000ul

static const unsigned long refused[] = {USER_ADDR_MAX, USER_ADDR_MAX + 1, ~0ul};
static const unsigned long taken[] = {0, 0x401000ul, USER_ADDR_MAX - 1};

/** Count a failure and print `row` when `ok` is 0. */
static void check(int ok, const char *row)
{
    if (!ok) {
        printf("tls64-hosttest: fail: %s\n", row);
        failures++;
    }
}

/** The register `msr` of the model; another one fails the test. */
static uint64_t *msr_of(uint32_t msr)
{
    switch (msr) {
    case MSR_FS_BASE:
        return &fs_base;
    case MSR_GS_BASE:
        return &gs_base;
    case MSR_KERNEL_GS_BASE:
        return &kernel_gs_base;
    default:
        check(0, "a register other than the three bases");
        return &stored;
    }
}

/** The thread's address space, which is the row's own: no count is taken. */
struct mm *proc_get_mm(const struct process *p)
{
    return p->mm;
}

/** Nothing: `proc_get_mm` took no count. */
void mm_put(struct mm *mm)
{
    (void)mm;
}

/** The model's register `msr`. */
uint64_t msr_read(uint32_t msr)
{
    return *msr_of(msr);
}

/** Write `value` to the model's register `msr`. */
void msr_write(uint32_t msr, uint64_t value)
{
    *msr_of(msr) = value;
}

/** The model's FS selector. */
unsigned int x86_64_fs_read(void)
{
    return fs_sel;
}

/** The model's GS selector. */
unsigned int x86_64_gs_read(void)
{
    return gs_sel;
}

/** A load into FS: the selector `sel`, and a base no call asks for. */
void x86_64_fs_load(unsigned int sel)
{
    fs_sel = sel;
    fs_base = LOADED_BASE;
}

/** A load into GS, between two `swapgs`: the program's base, in the kernel
 * GS base register, takes the load's. */
void x86_64_gs_load(unsigned int sel)
{
    gs_sel = sel;
    kernel_gs_base = LOADED_BASE;
}

/** The model's data segment selector. */
unsigned int x86_64_ds_read(void)
{
    return ds_sel;
}

/** The model's extra segment selector. */
unsigned int x86_64_es_read(void)
{
    return es_sel;
}

/** Load the model's data segment selector. */
void x86_64_ds_load(unsigned int sel)
{
    ds_sel = sel;
}

/** Load the model's extra segment selector. */
void x86_64_es_load(unsigned int sel)
{
    es_sel = sel;
}

/** Copy the model's user value, refusing BAD_ADDR and an oversized read. */
int copy_from_user(void *dst, const void __user *src, size_t n)
{
    if ((unsigned long)src == BAD_ADDR || n > sizeof(stored_desc)) {
        return -1;
    }
    k_memcpy(dst, n == sizeof(stored_desc) ? (void *)&stored_desc : (void *)&stored, n);
    return 0;
}

/** Copy `n` bytes to `stored`, which stands for any user address but
 * BAD_ADDR. */
int copy_to_user(void __user *dst, const void *src, size_t n)
{
    if ((unsigned long)dst == BAD_ADDR || (n != sizeof(stored) && n != sizeof(uint32_t))) {
        return -1;
    }
    k_memcpy(n == sizeof(uint32_t) ? (void *)&stored_desc.entry_number : (void *)&stored, src, n);
    return 0;
}

/** Give the running process its bases and the registers the same ones,
 * with the kernel's own GS base apart. */
static void setup(void)
{
    k_memset(&proc, 0, sizeof(proc));
    proc.tls_base = 0x500000ul;
    proc.regs.gs_base = 0x600000ul;
    fs_base = proc.tls_base;
    kernel_gs_base = proc.regs.gs_base;
    gs_base = 0xFFFFFFFF80100000ul;
    fs_sel = USER_SEL;
    gs_sel = USER_SEL;
    ds_sel = es_sel = 0;
    stored = 0;
    cpu_table[0].current = &proc;
}

/** arch_prctl with the code `code` and the address `addr`. */
static long prctl(unsigned long code, unsigned long addr)
{
    frame.rdi = code;
    frame.rsi = addr;
    return sys_arch_prctl(&frame);
}

/** Every base and selector unchanged since setup. */
static int unchanged(void)
{
    return proc.tls_base == 0x500000ul && fs_base == 0x500000ul &&
           proc.regs.gs_base == 0x600000ul && kernel_gs_base == 0x600000ul &&
           gs_base == 0xFFFFFFFF80100000ul && fs_sel == USER_SEL && gs_sel == USER_SEL;
}

/** CLONE_SETTLS fails with -EPERM for a base past user space, leaving
 * the base unset, and takes a user base. */
static void run_clone(void)
{
    uintptr_t base;
    unsigned int i;

    for (i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        base = 7;
        check(arch_clone_tls(refused[i], &base) == -EPERM && base == 7,
              "clone's base past user space");
    }
    for (i = 0; i < sizeof(taken) / sizeof(taken[0]); i++) {
        base = 7;
        check(arch_clone_tls(taken[i], &base) == 0 && base == taken[i], "clone's user base");
    }
}

/** ARCH_SET_FS and ARCH_SET_GS fail with -EPERM for a base past user
 * space and change nothing; a user base goes into the record and the
 * register, with the null selector loaded first. */
static void run_set(void)
{
    unsigned int i;

    for (i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        setup();
        check(prctl(ARCH_SET_FS, refused[i]) == -EPERM && unchanged(),
              "ARCH_SET_FS of a base past user space");
        check(prctl(ARCH_SET_GS, refused[i]) == -EPERM && unchanged(),
              "ARCH_SET_GS of a base past user space");
    }
    for (i = 0; i < sizeof(taken) / sizeof(taken[0]); i++) {
        setup();
        check(prctl(ARCH_SET_FS, taken[i]) == 0 && proc.tls_base == taken[i] &&
                  fs_base == taken[i] && proc.regs.gs_base == 0x600000ul &&
                  kernel_gs_base == 0x600000ul && fs_sel == 0 && gs_sel == USER_SEL,
              "ARCH_SET_FS of a user base");
        check(prctl(ARCH_SET_GS, taken[i]) == 0 && proc.regs.gs_base == taken[i] &&
                  kernel_gs_base == taken[i] && gs_base == 0xFFFFFFFF80100000ul && gs_sel == 0,
              "ARCH_SET_GS of a user base");
    }
}

/** ARCH_GET_FS and ARCH_GET_GS read the registers, not the record, and
 * give -EFAULT for an address that cannot be written. */
static void run_get(void)
{
    setup();
    fs_base = 0;
    kernel_gs_base = 0;
    stored = 1;
    check(prctl(ARCH_GET_FS, 0x7000ul) == 0 && stored == 0, "ARCH_GET_FS reads the register");
    stored = 1;
    check(prctl(ARCH_GET_GS, 0x7000ul) == 0 && stored == 0, "ARCH_GET_GS reads the register");
    setup();
    check(prctl(ARCH_GET_FS, 0x7000ul) == 0 && stored == 0x500000ul, "ARCH_GET_FS of a base");
    check(prctl(ARCH_GET_GS, 0x7000ul) == 0 && stored == 0x600000ul, "ARCH_GET_GS of a base");
    check(prctl(ARCH_GET_FS, BAD_ADDR) == -EFAULT && prctl(ARCH_GET_GS, BAD_ADDR) == -EFAULT,
          "a get to an address that cannot be written");
}

/** Another code gives -EINVAL and a call with no process -ESRCH, each
 * changing nothing. `arch_tls_set` writes FS's base, and `arch_tls_get`
 * reads it back. */
static void run_other(void)
{
    setup();
    check(prctl(0x1005, 0x401000ul) == -EINVAL && unchanged(), "another code");
    cpu_table[0].current = NULL;
    check(prctl(ARCH_SET_FS, 0x401000ul) == -ESRCH && unchanged(), "a call with no process");
    setup();
    arch_tls_set(0x401000ul);
    check(fs_base == 0x401000ul && arch_tls_get() == 0x401000ul, "the thread pointer");
}

/** Compat clone needs an existing TLS slot, and LDT bases survive reads. */
static void run_compat_tls(void)
{
    uint32_t entry = 99;
    uint64_t desc = 0, ldt[2];
    struct mm space;

    setup();
    k_memset(&stored_desc, 0, sizeof(stored_desc));
    stored_desc.entry_number = (uint32_t)-1;
    stored_desc.base_addr = 0x12345000u;
    stored_desc.limit = 0xFFFFFu;
    stored_desc.flags = 0x51u;
    check(ia32_clone_tls(0x7000u, &entry, &desc) == -EINVAL &&
              stored_desc.entry_number == (uint32_t)-1 && desc == 0,
          "compat clone refuses entry -1 without allocating or writing it");
    stored_desc.entry_number = GDT_TLS_MIN;
    check(ia32_clone_tls(0x7000u, &entry, &desc) == 0 && entry == GDT_TLS_MIN,
          "compat clone takes an explicit TLS entry");
    ia32_clone_tls_set(&proc, entry, desc);
    check(tls_selector_base(&proc, (entry << 3) | 3u) == 0x12345000u,
          "TLS selector reads its descriptor base");
    k_memset(&space, 0, sizeof(space));
    ldt[0] = 0;
    ldt[1] = desc;
    space.ldt = ldt;
    space.ldt_entries = 2;
    proc.mm = &space;
    check(tls_selector_base(&proc, 15) == 0x12345000u, "LDT selector 15 reads entry 1's base");
    check(tls_selector_base(&proc, 7) == 0, "LDT selector 7 reads entry 0, unwritten, as 0");
    check(tls_selector_base(&proc, 23) == 0, "LDT selector 23 reads entry 2, past the table, as 0");
    proc.mm = NULL;
    check(tls_selector_base(&proc, 15) == 0, "an absent LDT has no base");
}

/**
 * A change of TLS entry 12 reaches a segment register or a saved selector
 * that names the entry at any of the four RPLs: set_thread_area loads DS,
 * ES, FS and GS again with the selector each holds, and FS's and GS's
 * records take the load's base, and with an empty descriptor loads the null
 * selector and base 0; compat clone's child takes the new base for each.
 */
static void run_tls_rpl(void)
{
    uint64_t desc;
    unsigned int rpl, sel;

    for (rpl = 0; rpl < 4; rpl++) {
        sel = (GDT_TLS_MIN << 3) | rpl;
        setup();
        fs_sel = gs_sel = ds_sel = es_sel = sel;
        k_memset(&stored_desc, 0, sizeof(stored_desc));
        stored_desc.entry_number = GDT_TLS_MIN;
        stored_desc.base_addr = 0x777000u;
        stored_desc.limit = 0xFFFFFu;
        stored_desc.flags = 0x51u;
        frame.rdi = 0x7000ul;
        check(sys_set_thread_area(&frame) == 0 && fs_sel == sel && gs_sel == sel && ds_sel == sel &&
                  es_sel == sel && proc.tls_base == LOADED_BASE && proc.regs.gs_base == LOADED_BASE,
              "set_thread_area loads a TLS selector again at each RPL");
        k_memset(&stored_desc, 0, sizeof(stored_desc));
        stored_desc.entry_number = GDT_TLS_MIN;
        check(sys_set_thread_area(&frame) == 0 && fs_sel == 0 && gs_sel == 0 && ds_sel == 0 &&
                  es_sel == 0 && proc.tls_base == 0 && proc.regs.gs_base == 0,
              "set_thread_area of an empty entry loads null at each RPL");
        stored_desc.base_addr = 0x12345000u;
        stored_desc.limit = 0xFFFFFu;
        stored_desc.flags = 0x51u;
        desc = user_desc_fill(&stored_desc);
        setup();
        proc.regs.fs_sel = proc.regs.gs_sel = (uint16_t)sel;
        proc.tls_base = proc.regs.gs_base = 0xBADul;
        ia32_clone_tls_set(&proc, GDT_TLS_MIN, desc);
        check(proc.tls_base == 0x12345000u && proc.regs.gs_base == 0x12345000u,
              "compat clone's child takes the TLS base at each RPL");
    }
}

/** Run every row; 0 when each passes, 1 otherwise. */
int main(void)
{
    run_clone();
    run_compat_tls();
    run_tls_rpl();
    run_set();
    run_get();
    run_other();
    if (failures != 0) {
        return 1;
    }
    printf("tls64-hosttest: ok\n");
    return 0;
}
