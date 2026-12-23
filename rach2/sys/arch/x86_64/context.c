/*
 * context.c: the x86-64's context switch, the stacks a thread's first switch
 * finds, the frame an exec starts a program from, and the entry to user
 * mode. The process record is read here through the compiler's offsets; no
 * assembly knows its layout.
 */

#include "percpu.h"

#include "../arch.h"

#include "../../mm/mm.h"
#include "../../mm/paging.h"
#include "../../proc/process.h"
#include "../../lib/kstring.h"

/* The common entry's return (isr_handler.s), where a forked child's first
 * switch lands. */
extern void ret_from_fork(void);

/* The stack switch and the entry to user mode (switch.s). */
extern void x86_64_switch(uint64_t *save_sp, uint64_t load_sp);
extern void x86_64_enter_user(uintptr_t pc, uintptr_t sp, uintptr_t cs) K_NORETURN;

/* The registers x86_64_switch pushes: RBP, RBX and R12 to R15. */
#define SWITCH_SAVED 6

/* RFLAGS with interrupts on and bit 1, which the processor keeps set. */
#define RFLAGS_START 0x202u

/**
 * No assembly reads the process record on x86-64, so this checks instead
 * the four fields of `struct cpu` that the entry code and `arch_cpu_id` read
 * at fixed offsets (percpu.h). percpu.c checks them at build time too,
 * except under TinyCC, which cannot.
 */
int arch_context_check(void)
{
    const struct cpu *c = &cpus[0];

    return (const char *)&c->self != (const char *)c ||
           (const char *)&c->kernel_rsp - (const char *)c != 8 ||
           (const char *)&c->user_rsp - (const char *)c != 16 ||
           (const char *)&c->id - (const char *)c != 24;
}

/** Read the running thread's DS, ES, FS and GS selectors into `p`'s record,
 * and its FS base and its GS base, which IA32_KERNEL_GS_BASE has while the
 * kernel runs, where the selector names a descriptor, whose base the
 * program's load of it set. With a null selector the record has the base
 * already: only the kernel sets one then (arch_prctl), here and in the
 * record, since CR4.FSGSBASE is clear, and a program that loads the null
 * selector over it gets the kernel's back at the next switch, as with Linux's
 * save_base_legacy (arch/x86/kernel/process_64.c). */
static void arch_bases_save(process_t *p)
{
    p->regs.ds_sel = (uint16_t)x86_64_ds_read();
    p->regs.es_sel = (uint16_t)x86_64_es_read();
    p->regs.fs_sel = (uint16_t)x86_64_fs_read();
    p->regs.gs_sel = (uint16_t)x86_64_gs_read();
    if (p->regs.fs_sel != 0) {
        p->tls_base = msr_read(MSR_FS_BASE);
    }
    if (p->regs.gs_sel != 0) {
        p->regs.gs_base = msr_read(MSR_KERNEL_GS_BASE);
    }
}

/** Whether a load of `want` into a segment register that holds `now` is
 * needed: when they differ, and always for a selector of the thread's own,
 * whose descriptor may have changed under the same selector, as Linux
 * reloads it. */
static int sel_reload(unsigned int now, unsigned int want)
{
    return now != want || GDT_SEL_PER_THREAD(want);
}

/** Write `p`'s TLS descriptors into the running processor's GDT, where the
 * next load of one of their selectors reads them. */
static void arch_tls_load(const process_t *p)
{
    struct cpu *c = cpu_self();
    int i;

    for (i = 0; i < ARCH_TLS_ENTRIES; i++) {
        c->gdt[GDT_TLS_MIN + i] = p->regs.tls[i];
    }
}

/** Load `p`'s TLS descriptors and its address space's LDT, then its
 * selectors where `sel_reload` says, then its bases, since a load into FS
 * or GS sets the base as well. A selector whose descriptor is no longer
 * loadable is loaded as the null one (`x86_64_fault_fixup`). */
static void arch_bases_load(const process_t *p)
{
    arch_tls_load(p);
    ldt_switch(p->mm);
    if (sel_reload(x86_64_ds_read(), p->regs.ds_sel)) {
        x86_64_ds_load(p->regs.ds_sel);
    }
    if (sel_reload(x86_64_es_read(), p->regs.es_sel)) {
        x86_64_es_load(p->regs.es_sel);
    }
    if (sel_reload(x86_64_fs_read(), p->regs.fs_sel)) {
        x86_64_fs_load(p->regs.fs_sel);
    }
    if (sel_reload(x86_64_gs_read(), p->regs.gs_sel)) {
        x86_64_gs_load(p->regs.gs_sel);
    }
    msr_write(MSR_FS_BASE, p->tls_base);
    msr_write(MSR_KERNEL_GS_BASE, p->regs.gs_base);
}

/**
 * The switch is C around `x86_64_switch` (switch.s), which saves the
 * callee-saved registers on the outgoing thread's kernel stack and takes
 * the incoming one's; everything else is set before it, by the outgoing
 * thread for the incoming one.
 *
 * The outgoing thread's selectors and bases are read back into its record
 * first (`arch_bases_save`): a program loads a selector into DS, ES, FS or
 * GS without a system call, and a load into FS or GS sets that base to the
 * descriptor's, 0. Then the incoming thread's kernel stack becomes the one
 * the next entry from user mode takes; its selectors and bases are loaded
 * (`arch_bases_load`), the GS base where the `swapgs` of the return finds
 * it; SS gets the kernel's data selector, for a return by `sysretl`
 * (`x86_64_ss_kernel`); and its page directory is loaded when it has one
 * and the processor does not have it loaded, or a shootdown passed it by.
 *
 * A thread with no directory of its own, an idle task or a kernel thread,
 * runs in whatever is loaded, whose upper half is every directory's, so a
 * process that blocks and wakes again here finds its directory still
 * loaded; `smp_space_release` takes a directory back from every processor
 * before it is freed, and `smp_tlb_shootdown` marks it stale meanwhile. The
 * directory is compared with the one this processor has loaded, never with
 * the outgoing record's: a thread that gave up its address space at its end
 * still runs in it until it switches away, and the directory may be freed
 * once it has.
 */
void switch_context(process_t *old, process_t *new_proc)
{
    struct percpu *cpu = this_cpu();

    arch_bases_save(old);
    cpu_set_kernel_stack(new_proc->kernel_stack);
    arch_bases_load(new_proc);
    x86_64_ss_kernel();

    if (new_proc->space_root != 0 && (new_proc->page_dir != cpu->space || cpu->space_stale)) {
        cpu->space = new_proc->page_dir;
        cpu->space_stale = 0;
        arch_space_load(new_proc->space_root);
    }

    x86_64_switch(&old->regs.rsp, new_proc->regs.rsp);
}

/**
 * The stack, from high to low address: a zero where `entry_point`'s own
 * return address would be, which also leaves the stack as a call would, 8
 * bytes past a 16-byte boundary; `entry_point`, which the switch's `ret`
 * takes; and the six registers `x86_64_switch` pops, all zero.
 */
void arch_context_init(process_t *proc, void (*entry_point)(void))
{
    uint64_t *sp = (uint64_t *)proc->kernel_stack;
    int i;

    *--sp = 0;
    *--sp = (uint64_t)(uintptr_t)entry_point;
    for (i = 0; i < SWITCH_SAVED; i++) {
        *--sp = 0;
    }
    proc->regs.rsp = (uint64_t)(uintptr_t)sp;
}

/**
 * The stack, from high to low address: a copy of the parent's frame with 0
 * in RAX and `newsp`, when it is not 0, in RSP; `ret_from_fork`, which runs
 * the switch's tail and returns through the frame; and the six
 * registers `x86_64_switch` pops, all zero. The child returns to user mode
 * through `iretq`, with RCX and R11 as the parent's `syscall` left them.
 * Its DS, ES, FS and GS selectors and its GS base are the parent's as they
 * are now, read from the processor, and its TLS descriptors are the
 * parent's; its FS base, which the caller sets, is the parent's too
 * (`arch_tls_get`) unless `CLONE_SETTLS` gives it one (`arch_clone_tls`).
 */
void arch_fork_frame(process_t *child, const isr_params_t *params, uintptr_t newsp)
{
    uint64_t *sp = (uint64_t *)child->kernel_stack;
    isr_params_t *frame;
    int i;

    sp -= sizeof(isr_params_t) / sizeof(uint64_t);
    frame = (isr_params_t *)sp;
    k_memcpy(frame, params, sizeof(isr_params_t));
    SC_RET(frame) = 0;
    if (newsp) {
        FRAME_SP(frame) = newsp;
    }
    *--sp = (uint64_t)(uintptr_t)ret_from_fork;
    for (i = 0; i < SWITCH_SAVED; i++) {
        *--sp = 0;
    }
    child->regs.rsp = (uint64_t)(uintptr_t)sp;
    if (current_proc) {
        child->regs.ds_sel = (uint16_t)x86_64_ds_read();
        child->regs.es_sel = (uint16_t)x86_64_es_read();
        child->regs.fs_sel = (uint16_t)x86_64_fs_read();
        child->regs.gs_sel = (uint16_t)x86_64_gs_read();
        child->regs.gs_base = msr_read(MSR_KERNEL_GS_BASE);
        k_memcpy(child->regs.tls, current_proc->regs.tls, sizeof(child->regs.tls));
    }
}

/**
 * Every general register is zeroed, RDX among them, which the x86-64 ELF
 * ABI reads as a function to register with atexit when it is not 0, and
 * RFLAGS has IF alone, with bit 1, which is always set. DS, ES, FS and GS
 * take the null selector, as Linux gives a 64-bit program, the GS base goes
 * back to 0, in the processor and in the record, and the TLS descriptors
 * are cleared, as Linux's exec clears them; the caller sets the FS base,
 * after the selector load here. The new address space has no LDT, which
 * the processor takes now. An i386 image, which the process's address
 * space marks, starts in 32-bit code, CS 0x23, with DS and ES the user's
 * data selector, as Linux's `start_thread_ia32` starts it.
 */
void arch_exec_frame(isr_params_t *p, uintptr_t entry, uintptr_t sp)
{
    int compat = current_proc && current_proc->mm && current_proc->mm->compat;
    uint16_t data = compat ? (uint16_t)GDT_USER_DATA : (uint16_t)0;

    k_memset(p, 0, (size_t)((char *)&p->vector - (char *)p));
    p->rip = entry;
    p->rsp = sp;
    p->cs = compat ? GDT_USER_CODE32 : GDT_USER_CODE;
    p->ss = GDT_USER_DATA;
    p->rflags = RFLAGS_START;
    if (current_proc) {
        current_proc->regs.ds_sel = data;
        current_proc->regs.es_sel = data;
        current_proc->regs.fs_sel = 0;
        current_proc->regs.gs_sel = 0;
        current_proc->regs.gs_base = 0;
        k_memset(current_proc->regs.tls, 0, sizeof(current_proc->regs.tls));
        arch_tls_load(current_proc);
        ldt_switch(current_proc->mm);
    }
    x86_64_ds_load(data);
    x86_64_es_load(data);
    x86_64_fs_load(0);
    x86_64_gs_load(0);
    msr_write(MSR_KERNEL_GS_BASE, 0);
}

/**
 * The thread entering user mode here was not switched to, so its kernel stack,
 * TLS descriptors, selectors and bases are loaded here, as `switch_context`
 * would load them; `x86_64_enter_user` (switch.s) then returns to user mode
 * through the frame of an interrupt from it. An i386 image takes CS 0x23
 * and the user data selector in DS and ES, as `arch_exec_frame` gives it.
 */
void arch_enter_user(uintptr_t pc, uintptr_t sp)
{
    uintptr_t cs = GDT_USER_CODE;

    if (current_proc) {
        if (current_proc->mm && current_proc->mm->compat) {
            cs = GDT_USER_CODE32;
            current_proc->regs.ds_sel = GDT_USER_DATA;
            current_proc->regs.es_sel = GDT_USER_DATA;
        }
        cpu_set_kernel_stack(current_proc->kernel_stack);
        arch_bases_load(current_proc);
    }
    x86_64_enter_user(pc, sp, cs);
}

/* The loads of a selector that may fault, and where each resumes
 * (switch.s). */
extern const char x86_64_ds_load_insn[], x86_64_ds_load_null[];
extern const char x86_64_es_load_insn[], x86_64_es_load_null[];
extern const char x86_64_fs_load_insn[], x86_64_fs_load_null[];
extern const char x86_64_gs_load_insn[], x86_64_gs_load_null[];

/**
 * The load of a selector faults with #NP for a segment not present, #SS
 * for SS, and #GP for any other refusal. The fault of the load into GS
 * comes in with the user's GS base loaded, which the common entry has
 * swapped already (isr_handler.s), and its resumption swaps back.
 */
int x86_64_fault_fixup(isr_params_t *p)
{
    static const struct {
        const char *insn, *resume;
    } fixups[] = {
        {x86_64_ds_load_insn, x86_64_ds_load_null},
        {x86_64_es_load_insn, x86_64_es_load_null},
        {x86_64_fs_load_insn, x86_64_fs_load_null},
        {x86_64_gs_load_insn, x86_64_gs_load_null},
    };
    unsigned int i;

    if (p->vector < 11 || p->vector > 13) {
        return 0;
    }
    for (i = 0; i < sizeof(fixups) / sizeof(fixups[0]); i++) {
        if (p->rip == (uint64_t)(uintptr_t)fixups[i].insn) {
            p->rip = (uint64_t)(uintptr_t)fixups[i].resume;
            return 1;
        }
    }
    return 0;
}
