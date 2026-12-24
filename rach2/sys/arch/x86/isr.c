/*
 * isr.c: the PC's interrupts and exceptions: the handler chains of
 * ../../irq.h, the routers the entry stubs call, the signals of the
 * processor's exceptions, and the routing of lines 0 to 15 through the 8259
 * pair or the I/O APIC.
 */

#include "../arch.h"
#include "apictimer.h"
#include "smpboot.h"
#include "../../pci.h"
#include "ioapic.h"
#include "lapic.h"
#include "../../klog.h"
#include "isr.h"
#include "../../panic.h"
#include "../../serial.h"
#include "../../syscall.h"
#include "../../mm/pressure.h"

#include "../../lib/ksignal.h"
#include "../../lib/kirq.h"
#include "../../lib/kstring.h"
#include "../../lib/spinlock.h"
#include "../../proc/process.h"
#include "../../proc/ptrace.h"
#include "../../proc/rseq.h"
#include "../../proc/sched.h"
#include "../../proc/smp.h"
#include "../../timer.h"
#include "../../watchdog.h"
#include "debugreg.h"
#include "leave.h"
#if defined(__x86_64__)
#include "../x86_64/sysnr.h"
#else
#include "../i686/sysnr.h"
#include "../i686/tss.h"
#endif

/* ioctl's number in the table of the call in `p`: i386's 54 for a compat
 * call on x86-64, whose names ../x86_64/ia32_sysnr.h would redefine. */
#if defined(__x86_64__) && RACH2_IA32
#define CALL_IOCTL_NR(p) (SC_COMPAT(p) ? 54u : (uint32_t)SYS_IOCTL)
#else
#define CALL_IOCTL_NR(p) ((uint32_t)SYS_IOCTL)
#endif

#include "../../../kernel.h"

#if defined(__x86_64__)
/* The resumption of a faulting load of a selector, and the LDT loaded on a
 * processor that had not loaded it (arch/x86_64/context.c and ldt.c). */
int x86_64_fault_fixup(isr_params_t *p);
int ldt_fault(const isr_params_t *p);
#endif

/* The optional RDMSR and WRMSR instructions of msr.s and where a #GP at
 * each resumes (x86/kcpu.h). */
extern const char kcpu_rdmsr_insn[], kcpu_wrmsr_insn[], kcpu_msr_fault[];
extern const char kcpu_rdmsr_regs_insn[], kcpu_wrmsr_regs_insn[], kcpu_msr_regs_fault[];

/** Resume a #GP in kernel mode at one of msr.s's optional RDMSR or WRMSR
 * instructions at its failure return, as Linux's exception table resumes
 * rdmsr_safe: 1 when it was one, else 0. */
static int msr_fixup(isr_params_t *p)
{
    uintptr_t pc = (uintptr_t)FRAME_PC(p);

    if (p->vector != 13) {
        return 0;
    }
    if (pc == (uintptr_t)kcpu_rdmsr_insn || pc == (uintptr_t)kcpu_wrmsr_insn) {
        FRAME_PC(p) = (uintptr_t)kcpu_msr_fault;
        return 1;
    }
    if (pc == (uintptr_t)kcpu_rdmsr_regs_insn || pc == (uintptr_t)kcpu_wrmsr_regs_insn) {
        FRAME_PC(p) = (uintptr_t)kcpu_msr_regs_fault;
        return 1;
    }
    return 0;
}

/* The saved flags register of a frame: EFLAGS, or RFLAGS on x86-64. */
#if defined(__x86_64__)
#define FRAME_FLAGS(p) ((p)->rflags)
#else
#define FRAME_FLAGS(p) ((p)->eflags)
#endif

/* Every interrupt this kernel has routed through `_irq_router`, which is what
 * /proc/stat's `intr` line reports. */
static volatile uint32_t irq_count = 0;

/* One count per vector this kernel takes interrupts on, 32 to ISR_MSI_LAST,
 * which is what /proc/interrupts reports. */
static volatile uint32_t vector_count[ISR_MSI_LAST - 31];
/* Messages acknowledged at entry but whose chain has not finished. */
static volatile uint32_t vector_active[256];
static volatile uint32_t cpu_vector_count[NR_CPUS][ISR_MSI_LAST - 31];
static struct spinlock handler_lock = SPINLOCK_INIT_NAMED("isr_handlers");

/*
 * Each vector has a short chain of handlers, so that devices that share one
 * line can each install their own. PCI's level-triggered INTx lines are
 * often shared, since a chipset routes many devices' pins to a few lines.
 * On a shared line every chained handler runs and checks its own device's
 * status, so the device that raised the line is acknowledged; a handler
 * that never ran could not clear its device, the line would stay asserted,
 * and the interrupt would repeat without end.
 */
static isr_handler_t _isr_handlers[256][ISR_MAX_VECTOR_HANDLERS];

/* What each handler asked to be called, indexed as the chain is. A name is
 * the only thing /proc/interrupts can say about a line that a number cannot:
 * two devices on one line are two names on it. */
static const char *_isr_names[256][ISR_MAX_VECTOR_HANDLERS];

/* Each handler's flags (ISR_UNLOCKED), indexed as the chain is. */
static uint8_t _isr_flags[256][ISR_MAX_VECTOR_HANDLERS];

/* Nonzero for a vector whose chain has a handler and only handlers marked
 * ISR_UNLOCKED, which its router runs without the big lock. A change of a
 * chain clears it before the new handler goes on (`vector_unlocked`). */
static volatile uint8_t _isr_unlocked[256];

/*
 * How lines 0 to 15 reach the processor: through the 8259 pair, or through
 * the I/O APIC once `isr_lines_to_apic` has run. With the I/O APIC a line is
 * routed when a handler is registered on its vector, unless a local source
 * raises that vector itself (`lines_local`, the APIC timer on line 0's) or
 * the line is held masked (`lines_held`, the SCI until ACPICA takes it).
 * `lines_pci` are the lines a PCI device's interrupt line register gives and
 * the SCI's, which are level-triggered.
 */
static int lines_apic;
static uint16_t lines_local;
static uint16_t lines_held;
static uint16_t lines_pci;

/* The routers the entry stubs of i686/isr_handler.s and
 * x86_64/isr_handler.s call; x86-64's exceptions and interrupts reach the
 * first two through `x86_64_route` (x86_64/idt.c). */
void _isr_router(isr_params_t *params);
void isr_router_locked(isr_params_t *params);
void isr_syscall(isr_params_t *params);
void isr_syscall_at(isr_params_t *params, uint64_t start);
int isr_call_ioctl(const isr_params_t *params);
int isr_entry_lock(const isr_params_t *params);

void _irq_router(isr_params_t *params);

void isr_local_router(isr_params_t *params);

void isr_leave(isr_params_t *params);

/* The `cli` after the halt in `arch_idle_masked` (cpu.c). */
extern char arch_idle_resume[];

void isr_paranoid_router(isr_params_t *params);

/*
 * The architecturally-defined exception mnemonics, indexed by vector, for the
 * fault diagnostic. Vectors 22-31 are Intel-reserved.
 */
static const char *const _exception_names[32] = {"divide error",
                                                 "debug",
                                                 "non-maskable interrupt",
                                                 "breakpoint",
                                                 "overflow",
                                                 "BOUND range exceeded",
                                                 "invalid opcode",
                                                 "device not available",
                                                 "double fault",
                                                 "coprocessor segment overrun",
                                                 "invalid TSS",
                                                 "segment not present",
                                                 "stack-segment fault",
                                                 "general protection",
                                                 "page fault",
                                                 "reserved",
                                                 "x87 FPU error",
                                                 "alignment check",
                                                 "machine check",
                                                 "SIMD FP exception",
                                                 "virtualization",
                                                 "control protection",
                                                 "reserved",
                                                 "reserved",
                                                 "reserved",
                                                 "reserved",
                                                 "reserved",
                                                 "reserved",
                                                 "reserved",
                                                 "reserved",
                                                 "reserved",
                                                 "reserved"};

/** Whether the processor pushes an error code for exception `vector`: the
 * double fault, the TSS, segment, stack, protection and page faults, the
 * alignment check and the control protection exception. */
static int _has_error_code(uint32_t vector)
{
    return vector == 8 || (vector >= 10 && vector <= 14) || vector == 17 || vector == 21;
}

/** The si_code of the floating-point exception an FPU status names, as
 * Linux reports it: invalid operation, then division by zero, overflow,
 * underflow (with a denormal operand) and precision, among the flags
 * `status` raised and `mask` does not mask; 0 for none. */
static int32_t _fpe_code(uint32_t status, uint32_t mask)
{
    uint32_t raised = status & ~mask;

    if (raised & 0x01u) {
        return FPE_FLTINV;
    }
    if (raised & 0x04u) {
        return FPE_FLTDIV;
    }
    if (raised & 0x08u) {
        return FPE_FLTOVF;
    }
    if (raised & 0x12u) {
        return FPE_FLTUND;
    }
    if (raised & 0x20u) {
        return FPE_FLTRES;
    }
    return 0;
}

/**
 * Map a CPU exception to the signal and siginfo a user process receives, as
 * Linux's traps do: the precise causes to their signal and code with the
 * faulting instruction's address, and the protection faults to SIGSEGV or
 * SIGBUS with SI_KERNEL. A breakpoint's SIGTRAP is SI_KERNEL too, and a
 * single step's is TRAP_TRACE. A hardware breakpoint the thread no longer
 * has, which a tracer's end left in the processor's DR7, returns 0.
 */
static int _exception_signal(const isr_params_t *params, struct k_siginfo *info)
{
    uint32_t status;
    uint32_t mask;

    k_memset(info, 0, sizeof(*info));
    info->code = SI_KERNEL;
    switch (params->vector) {
    case 0: /* divide error */
        info->code = FPE_INTDIV;
        info->addr = FRAME_PC(params);
        return SIGFPE;
    case 1: /* debug: DR6 says whether a step or a breakpoint */
        info->code = debugreg_status();
        if (info->code == DEBUGREG_STALE) {
            return 0;
        }
        if (info->code == 0) {
            info->code = TRAP_TRACE;
        }
        info->addr = FRAME_PC(params);
        return SIGTRAP;
    case 3: /* breakpoint */
        return SIGTRAP;
    case 6: /* invalid opcode */
        info->code = ILL_ILLOPN;
        info->addr = FRAME_PC(params);
        return SIGILL;
    case 11: /* segment not present */
    case 12: /* stack-segment fault */
        return SIGBUS;
    case 16: /* x87 FPU error */
        __asm__ __volatile__("fnstsw %%ax; movzwl %%ax, %0" : "=r"(status) : : "eax");
        __asm__ __volatile__("fnstcw (%0)" : : "r"(&mask) : "memory");
        info->code = _fpe_code(status, mask & 0x3Fu);
        info->addr = FRAME_PC(params);
        return SIGFPE;
    case 17: /* alignment check */
        info->code = BUS_ADRALN;
        return SIGBUS;
    case 19: /* SIMD FP exception */
        /* `stmxcsr (%eax)` as bytes: the staged TinyCC's assembler lacks it. */
        __asm__ __volatile__(".byte 0x0f, 0xae, 0x18" : : "a"(&status) : "memory");
        info->code = _fpe_code(status & 0x3Fu, (status >> 7) & 0x3Fu);
        info->addr = FRAME_PC(params);
        return SIGFPE;
    default:
        return SIGSEGV;
    }
}

/**
 * The handler of every processor exception without one of its own
 * (`init_isr`), which takes no big lock: what it reads and changes is the
 * running thread's own, and a signal, the LDT and the log have locks of
 * their own.
 *
 * Without a handler the router would return to the faulting instruction,
 * which would fault again without end. A fault taken in user mode (the
 * saved `CS` is at RPL 3) is that process's own, so it gets the signal its
 * cause maps to, forced as Linux forces one: a handler the process
 * installed runs, a tracer takes the stop, and otherwise the process dies
 * and the cause is logged. A fault in kernel mode has no safe recovery and
 * panics.
 *
 * A debug exception in kernel mode, which only i686 takes here, is no
 * fault of the kernel's: a tracer's watchpoint hit by a copy to or from user
 * memory, or by a `MOV SS` that delayed its exception into the system call
 * gate. It is dropped, as Linux drops it (`debugreg_drop`), and the
 * single-step flag is cleared in the saved flags.
 */
static void _exception_handler(isr_params_t *params)
{
    const char *name = params->vector < 32 ? _exception_names[params->vector] : "unknown";

    if (params->vector == 1 && (params->cs & 3) != 3 && current_proc) {
        FRAME_FLAGS(params) &= ~0x100u;
        debugreg_drop();
        return;
    }

    if ((params->cs & 3) == 3) {
        struct k_siginfo info;
        int signo;

#if defined(__x86_64__)
        if (ldt_fault(params)) {
            return;
        }
#endif
        signo = _exception_signal(params, &info);

        if (signo == 0) {
            return;
        }
        current_proc->trap_nr = params->vector;
        current_proc->trap_err = params->error_code;
        current_proc->trap_addr = 0;
        signal_force(signo, &info);
        if (current_proc->sigacts[signo].handler == KSIG_DFL &&
            !(current_proc->ptrace & PT_TRACED)) {
#if defined(__x86_64__)
            klog(KLOG_WARN, "isr", "user exception: %s (vector %d, err 0x%x, rip 0x%lx): signal %d",
                 name, (uint32_t)params->vector, (uint32_t)params->error_code,
                 (unsigned long)params->rip, signo);
#else
            klog(KLOG_WARN, "isr", "user exception: %s (vector %d, err 0x%x, eip 0x%x): signal %d",
                 name, params->vector, params->error_code, params->eip, signo);
#endif
        }
        return;
    }

    if (msr_fixup(params)) {
        return;
    }
#if defined(__x86_64__)
    if (x86_64_fault_fixup(params)) {
        return;
    }
    klog(KLOG_CRIT, "isr", "kernel exception: %s (vector %d, err 0x%x, rip 0x%lx)", name,
         (uint32_t)params->vector, (uint32_t)params->error_code, (unsigned long)params->rip);
#else
    klog(KLOG_CRIT, "isr", "kernel exception: %s (vector %d, err 0x%x, eip 0x%x)", name,
         params->vector, params->error_code, params->eip);
#endif
    k_panic_note_fault(name, (uintptr_t)FRAME_PC(params),
                       _has_error_code(params->vector) ? (long)params->error_code : PANIC_NO_ERROR);
    k_panic("unrecoverable CPU exception in kernel mode");
}

/**
 * The NMI, vector 2, or the machine check, vector 18, which report a fault
 * of the machine and not of what was running: print it and stop, in user
 * mode as in kernel mode. An NMI the watchdog sent or raised, a backtrace
 * request or its counter's overflow, is the watchdog's (`watchdog_nmi`), and
 * returns; so is the NMI of another processor's stop, which this processor
 * takes there, leaving VMX or SVM operation and halting (`smp_stop_nmi`), as
 * Linux's `smp_stop_nmi_callback` does. The NMI is counted on the
 * processor while the watchdog takes it, so that klog keeps its records
 * for later (`klog_enter`). The paranoid router holds no lock,
 * so no signal may be posted here, and the panic begins before the record
 * is written, so that the console's lock, which the interrupted code may
 * hold, is not taken (`k_panic_begin`).
 */
static void _hardware_fault_handler(isr_params_t *params)
{
    int ours;

    if (params->vector == 2) {
        this_cpu()->in_nmi++;
        ours = watchdog_nmi(params);
        this_cpu()->in_nmi--;
        if (ours) {
            return;
        }
    }
    k_panic_begin();
    klog_deliver_directly();
    klog(KLOG_CRIT, "isr", "hardware fault: %s (vector %d, pc 0x%lx)",
         _exception_names[params->vector], (int)params->vector, (unsigned long)FRAME_PC(params));
    k_panic_note_fault(_exception_names[params->vector], (uintptr_t)FRAME_PC(params),
                       PANIC_NO_ERROR);
    k_panic("the machine reported a fault");
}

#if defined(__x86_64__)
/**
 * The double fault, vector 8, on the interrupt stack its gate names
 * (arch/x86_64/idt.c), with the frame of what was running. It never
 * returns.
 *
 * A double fault is an exception raised while the processor delivers
 * another. The one this kernel meets is a page fault whose frame could not
 * be pushed, since the stack in use ran into the unmapped guard page below
 * it; the interrupt stack is why this handler can run at all. CR2 has the
 * address the push faulted at; one in the guard below the running thread's
 * kernel stack (`kstack_overrun_pid`) says that stack ran out, and the
 * diagnostic names the thread and logs the frames on that stack, from the
 * frame pointer the fault left, since the panic's own trace walks this
 * interrupt stack. Either way the kernel cannot go on and the handler
 * panics; its record goes out directly, even when the fault came
 * while another record was being written.
 */
static void _double_fault_handler(isr_params_t *params)
{
    uintptr_t cr2 = arch_fault_address();
    int pid;

    k_panic_begin();
    klog_deliver_directly();
    k_panic_note_fault("double fault", (uintptr_t)params->rip, PANIC_NO_ERROR);
    k_panic_note_address(cr2);
    pid = kstack_overrun_pid(cr2);
    if (pid >= 0) {
        klog(KLOG_CRIT, "isr",
             "kernel exception: double fault (vector 8, rip 0x%lx, rsp 0x%lx): "
             "pid %d ran past the end of its kernel stack at 0x%lx",
             (unsigned long)params->rip, (unsigned long)params->rsp, pid, cr2);
        watchdog_show_trace("isr", KLOG_CRIT, (uintptr_t)params->rbp, current_proc->kernel_stack);
        k_panic("double fault: a kernel stack ran out");
    }
    klog(KLOG_CRIT, "isr",
         "kernel exception: double fault (vector 8, rip 0x%lx, rsp 0x%lx, cr2 0x%lx)",
         (unsigned long)params->rip, (unsigned long)params->rsp, cr2);
    k_panic("unrecoverable CPU exception in kernel mode");
}
#else
/**
 * The double fault's task, which the processor enters through the task gate of
 * vector 8 and not by a call: it saves what was running into the processor's
 * `kernel_tss`, loads its `double_fault_tss` and starts here on that TSS's own
 * stack, with its error code, always 0, where a return address would be. It
 * never returns.
 *
 * A double fault is an exception raised while the processor delivers
 * another. The one this kernel meets is a page fault whose frame could not
 * be pushed, since the stack in use ran into the unmapped guard page below
 * it, and a gate that ran on that stack would fault a third time and reset
 * the machine. CR2 has the address the push faulted at; one in the guard
 * below the running thread's kernel stack (`kstack_overrun_pid`) says that
 * stack ran out, and the diagnostic names the thread. The instruction and
 * stack pointers are those the processor saved in `kernel_tss`. Either way
 * the kernel cannot go on and the handler panics; its record goes out
 * directly, even when the fault came while another record was being
 * written.
 */
void isr_double_fault(void)
{
    uint32_t cr2;
    int pid;

    __asm__ __volatile__("mov %%cr2, %0" : "=r"(cr2));
    k_panic_begin();
    klog_deliver_directly();
    k_panic_note_fault("double fault", (uintptr_t)kernel_tss[arch_cpu_id()].eip, PANIC_NO_ERROR);
    k_panic_note_address(cr2);
    pid = kstack_overrun_pid(cr2);
    if (pid >= 0) {
        klog(KLOG_CRIT, "isr",
             "kernel exception: double fault (vector 8, eip 0x%x, esp 0x%x): "
             "pid %d ran past the end of its kernel stack at 0x%x",
             kernel_tss[arch_cpu_id()].eip, kernel_tss[arch_cpu_id()].esp, pid, cr2);
        k_panic("double fault: a kernel stack ran out");
    }
    klog(KLOG_CRIT, "isr",
         "kernel exception: double fault (vector 8, eip 0x%x, esp 0x%x, cr2 0x%x)",
         kernel_tss[arch_cpu_id()].eip, kernel_tss[arch_cpu_id()].esp, cr2);
    k_panic("unrecoverable CPU exception in kernel mode");
}
#endif

/**
 * Every exception has a handler from here or from `init_paging`, so that a
 * fault yields a log record and a contained kill or panic, not a fault
 * repeated without end. The double fault is taken onto a stack of its own,
 * by a task gate on i686 and by an interrupt stack on x86-64, since a
 * kernel stack that runs into its guard page raises one: the page fault's
 * frame cannot be pushed there. The NMI and the machine check report a
 * fault of the machine and stop it, whatever was running.
 */
void init_isr(void)
{
    int vector;

    k_memset(&_isr_handlers, 0, sizeof(_isr_handlers));
    k_memset(&_isr_flags, 0, sizeof(_isr_flags));

    for (vector = 0; vector < 32; vector++) {
        if (vector != 2 && vector != 8 && vector != 14 && vector != 18) {
            register_isr_handler((uint8_t)vector, &_exception_handler, "exception");
            exception_unlock((uint8_t)vector);
        }
    }
    register_isr_handler(2, &_hardware_fault_handler, "nmi");
    register_isr_handler(18, &_hardware_fault_handler, "machine check");
#if defined(__x86_64__)
    register_isr_handler(8, &_double_fault_handler, "double fault");
#endif

    __asm__ __volatile__("sti");
}

/** Route line `line` through the I/O APIC to this processor, when it is
 * the I/O APIC's to route. */
static void line_route(int line)
{
    uint16_t bit = (uint16_t)(1u << line);

    if (!lines_apic || ((lines_local | lines_held) & bit) != 0) {
        return;
    }
    (void)ioapic_route_line(line, (lines_pci & bit) != 0, (uint8_t)IRQ_VECTOR(line),
                            (uint8_t)lapic_id());
}

/** Count one more in `*count`, which processors without the big lock count
 * too. */
static void count_up(volatile uint32_t *count)
{
    uint32_t n;

    do {
        n = *count;
    } while (arch_atomic_cmpxchg(count, n, n + 1u) != n);
}

/** Complete one message entry, which may have resumed on another CPU. */
static void count_down(volatile uint32_t *count)
{
    uint32_t n;

    do {
        n = *count;
    } while (arch_atomic_cmpxchg(count, n, n - 1u) != n);
}

/** Set `vector`'s mark from its chain: nonzero when it has a handler and
 * every handler on it carries ISR_UNLOCKED. Called with the big lock held,
 * after a change of the chain or its flags. */
static void vector_unlocked(uint8_t vector)
{
    int i, n = 0, all = 1;

    for (i = 0; i < ISR_MAX_VECTOR_HANDLERS; i++) {
        if (_isr_handlers[vector][i] != 0) {
            n++;
            all = all && (_isr_flags[vector][i] & ISR_UNLOCKED) != 0;
        }
    }
    _isr_unlocked[vector] = (uint8_t)(n > 0 && all);
}

/** Clear `vector`'s mark before a handler without ISR_UNLOCKED goes on its
 * chain, so that no router runs the new handler without the big lock. */
static void vector_relock(uint8_t vector)
{
    _isr_unlocked[vector] = 0;
    sched_mb();
}

/** A handler went on `vector`: when it is a line's, route the line. */
static void vector_registered(uint8_t vector)
{
    if (vector >= IRQ_VECTOR(0) && vector < IRQ_VECTOR(16)) {
        line_route(vector - IRQ_VECTOR(0));
    }
}

void isr_lines_to_apic(uint16_t pci, uint16_t local)
{
    int line;

    lines_apic = 1;
    lines_pci = pci;
    lines_local = local;
    for (line = 0; line < 16; line++) {
        if (_isr_handlers[IRQ_VECTOR(line)][0] != 0) {
            line_route(line);
        }
    }
}

int isr_lines_apic(void)
{
    return lines_apic;
}

void isr_line_hold(int line)
{
    if (line < 0 || line > 15) {
        return;
    }
    lines_held |= (uint16_t)(1u << line);
    ioapic_mask_line(line);
}

void isr_line_release(int line, int level)
{
    uint16_t bit;

    if (line < 0 || line > 15) {
        return;
    }
    bit = (uint16_t)(1u << line);
    lines_held &= (uint16_t)~bit;
    if (level) {
        lines_pci |= bit;
    }
    if (!lines_apic) {
        pic_unmask_irq((uint8_t)line);
    } else if (_isr_handlers[IRQ_VECTOR(line)][0] != 0) {
        line_route(line);
    }
}

/** Return the free message vectors under the big lock. */
int isr_free_vector_count(void)
{
    return vector_free_count();
}

/**
 * The lowest message vector not yet given to a device, marked as given;
 * -1 with a record when every one is taken.
 */
int isr_alloc_vector(void)
{
    return isr_alloc_vector_aligned(1);
}

/**
 * The lowest free message vector that is a multiple of `align`, marked as
 * given (`vector_take`); -1 with a record when none is free. An `align`
 * that is not a power of two from 1 to 32 is taken as 1.
 */
int isr_alloc_vector_aligned(int align)
{
    int v = vector_take(align);

    if (v < 0) {
        klog(KLOG_ERR, "isr", "vector: none free for a device, aligned to %d", align);
    }
    return v;
}

/**
 * Give a message vector back: empty its chain of handlers and mark it free.
 * A vector outside the pool, or one not given, is left alone.
 */
void isr_free_vector(int vector)
{
    int i;
    uint32_t flags = spin_lock_irqsave(&handler_lock);

    if (!vector_taken(vector)) {
        spin_unlock_irqrestore(&handler_lock, flags);
        return;
    }
    vector_relock((uint8_t)vector);
    for (i = 0; i < ISR_MAX_VECTOR_HANDLERS; i++) {
        _isr_handlers[vector][i] = 0;
        _isr_names[vector][i] = 0;
        _isr_flags[vector][i] = 0;
    }
    (void)vector_give(vector);
    spin_unlock_irqrestore(&handler_lock, flags);
}

/**
 * Append `handler` to a vector's chain.
 *
 * `name` is what /proc/interrupts calls this handler; it is a literal that
 * outlives the call, since only the pointer is kept. Re-registering an
 * already-installed handler is a no-op, so an init path that runs twice does
 * not invoke it twice, and the name it registered under the first time
 * stands. A full chain is reported and the handler is dropped.
 */
void register_isr_handler(uint8_t vector, isr_handler_t handler, const char *name)
{
    int i;
    uint32_t irqflags = spin_lock_irqsave(&handler_lock);

    for (i = 0; i < ISR_MAX_VECTOR_HANDLERS; i++) {
        if (_isr_handlers[vector][i] == handler) {
            spin_unlock_irqrestore(&handler_lock, irqflags);
            return;
        }
    }
    for (i = 0; i < ISR_MAX_VECTOR_HANDLERS; i++) {
        if (_isr_handlers[vector][i] == 0) {
            vector_relock(vector);
            _isr_flags[vector][i] = 0;
            _isr_handlers[vector][i] = handler;
            _isr_names[vector][i] = name;
            vector_registered(vector);
            spin_unlock_irqrestore(&handler_lock, irqflags);
            return;
        }
    }
    klog(KLOG_ERR, "isr", "handler: vector %d chain full", vector);
    spin_unlock_irqrestore(&handler_lock, irqflags);
}

void isr_register_flags(uint8_t vector, isr_handler_t handler, unsigned int flags)
{
    int i;
    uint32_t irqflags = spin_lock_irqsave(&handler_lock);

    for (i = 0; i < ISR_MAX_VECTOR_HANDLERS; i++) {
        if (_isr_handlers[vector][i] == handler && handler != 0) {
            _isr_flags[vector][i] = (uint8_t)flags;
            vector_unlocked(vector);
            spin_unlock_irqrestore(&handler_lock, irqflags);
            return;
        }
    }
    klog(KLOG_ERR, "isr", "handler: not on vector %d's chain", vector);
    spin_unlock_irqrestore(&handler_lock, irqflags);
}

void exception_unlock(uint8_t vector)
{
    int i;
    uint32_t irqflags = spin_lock_irqsave(&handler_lock);

    if (vector >= 32) {
        spin_unlock_irqrestore(&handler_lock, irqflags);
        return;
    }
    for (i = 0; i < ISR_MAX_VECTOR_HANDLERS; i++) {
        if (_isr_handlers[vector][i] != 0) {
            _isr_flags[vector][i] |= ISR_UNLOCKED;
        }
    }
    vector_unlocked(vector);
    spin_unlock_irqrestore(&handler_lock, irqflags);
}

/**
 * Replace a vector's entire chain with a single `handler`.
 *
 * For a deliberate sole owner of a vector, where no other handler must share
 * it: the keyboard IRQ installs its handler this way instead of chaining. The
 * name goes with it, and the chain's other names go with the handlers.
 */
void set_isr_handler(uint8_t vector, isr_handler_t handler, const char *name)
{
    int i;
    uint32_t irqflags = spin_lock_irqsave(&handler_lock);

    vector_relock(vector);
    _isr_flags[vector][0] = 0;
    _isr_handlers[vector][0] = handler;
    _isr_names[vector][0] = name;
    for (i = 1; i < ISR_MAX_VECTOR_HANDLERS; i++) {
        _isr_handlers[vector][i] = 0;
        _isr_names[vector][i] = 0;
        _isr_flags[vector][i] = 0;
    }
    vector_registered(vector);
    spin_unlock_irqrestore(&handler_lock, irqflags);
}

/**
 * Run every handler chained on the interrupt's vector.
 *
 * Each shared-line handler inspects its own device first and returns quickly
 * when the interrupt is not its own.
 */
static void _dispatch(isr_params_t *params)
{
    isr_handler_t handlers[ISR_MAX_VECTOR_HANDLERS];
    uint32_t flags;
    int i, needs_lock = 0, took_lock = 0;

    if (params->vector == 2 || params->vector == 8 || params->vector == 18) {
        /* These chains are immutable once processors take NMIs. */
        for (i = 0; i < ISR_MAX_VECTOR_HANDLERS; i++) {
            if (_isr_handlers[params->vector][i]) {
                _isr_handlers[params->vector][i](params);
            }
        }
        return;
    }
    flags = spin_lock_irqsave(&handler_lock);
    for (i = 0; i < ISR_MAX_VECTOR_HANDLERS; i++) {
        handlers[i] = _isr_handlers[params->vector][i];
        if (handlers[i] && !(_isr_flags[params->vector][i] & ISR_UNLOCKED)) {
            needs_lock = 1;
        }
    }
    spin_unlock_irqrestore(&handler_lock, flags);
    if (needs_lock && params->vector > IRQ_VECTOR(0) && params->vector <= ISR_MSI_LAST &&
        params->vector != ISR_SYSCALL_VECTOR && !this_cpu()->bkl_depth) {
        bkl_enter();
        took_lock = 1;
    }
    for (i = 0; i < ISR_MAX_VECTOR_HANDLERS; i++) {
        if (handlers[i]) {
            handlers[i](params);
        }
    }
    if (took_lock) {
        bkl_exit();
    }
}

/* The vector of a system call's frame on both kernels, `int $0x80`'s, which
 * x86-64's `syscall` entry gives its frame too (SYSCALL_VECTOR of each
 * architecture's sysnr.h). */
#define SYSCALL_ENTRY 0x80u

/**
 * Note an entry from user mode's cycle count (`entry_cycles`), which tick
 * accounting reads (`sched_account_tick`), when the cycle account is on
 * (`sched_cycle_account`), and mark one that is not a system call with -1
 * in the interrupted thread's `orig_nr`, as Linux writes -1 in `orig_ax` on
 * every such entry, so that its tracer and its core file read -1 there and
 * not the number of the last call. Only the thread itself writes the field
 * while it runs, so no lock is needed.
 */
static void user_entry(const isr_params_t *params)
{
    if (!FRAME_USER(params)) {
        return;
    }
    if (sched_cycle_account) {
        this_cpu()->entry_cycles = arch_cycles();
    }
    if (params->vector != SYSCALL_ENTRY && current_proc) {
        current_proc->orig_nr = -1;
    }
}

/**
 * Panic at once for an exception taken while the panic reads the running
 * process or walks its stack (`k_panic_reading`), before the exception's
 * handler takes a lock; return otherwise. Interrupts are off through the
 * panic, so the exception is the read's own, and the panic that follows
 * reports the first one again (`k_panic`). A processor the panic stopped
 * may hold a lock for good, so waiting for one here could spin for ever
 * and the second report, the countdown and the restart would never come.
 * Linux's oops path takes no lock a halted processor can hold: a fault in
 * an oops re-enters it under `die_lock`, which its owner passes through
 * (arch/x86/kernel/dumpstack.c:351-373), and a kernel fault with page
 * faults disabled takes no mmap lock (arch/x86/mm/fault.c:1270-1273).
 */
static void panic_if_reading(const isr_params_t *params)
{
    const char *name;

    if (!k_panic_reading()) {
        return;
    }
    name = params->vector < 32 ? _exception_names[params->vector] : "unknown";
    k_panic_note_fault(name, (uintptr_t)FRAME_PC(params),
                       _has_error_code(params->vector) ? (long)params->error_code : PANIC_NO_ERROR);
    if (params->vector == 14) {
        k_panic_note_address(arch_fault_address());
    }
    k_panic("exception in the panic's read of the process or its stack");
}

/**
 * Charge the hold under way to the ioctl(2) request of the system call in
 * `params`, of either ABI, for bkl/calls. Returns the request's slot plus
 * one, which `smp_call_end` takes, or 0 for another call or a request no
 * slot took. With or without the big lock; `ia32_fast_syscall` (vdso32.c)
 * calls it as `_isr_router` does.
 */
int isr_call_ioctl(const isr_params_t *params)
{
    if ((uint32_t)SC_NR(params) != CALL_IOCTL_NR(params)) {
        return 0;
    }
    return bkl_note_ioctl((uint32_t)SC_ARG(params, 1));
}

/**
 * Take the big lock for the exception or system call in `params` unless it
 * runs without it, and record which in the thread's frame records
 * (`bkl_frame_push`), for `isr_leave`. A system call is judged by its
 * handler and ABI and the thread's state (`syscall_entry_locked`), an
 * exception by its chain (`exception_unlock`), which has the mark on each
 * vector. Returns nonzero when the lock
 * was taken. Interrupts are off.
 */
int isr_entry_lock(const isr_params_t *params)
{
    int locked = params->vector == SYSCALL_ENTRY ? syscall_entry_locked(params)
                                                 : !_isr_unlocked[params->vector];

    if (locked) {
        bkl_enter();
    }
    bkl_frame_push(locked);
    return locked;
}

/**
 * Run the system call in `params`, as Linux's `do_syscall_64` does, with
 * interrupts off; `isr_leave` makes its return. `start` is the cycle count
 * of the entry, 0 with the cycle account off. A call that runs without the
 * big lock (`syscall_entry_locked`) pushes a frame record of 0 and does
 * nothing else of the lock's: the entry's name for bkl/calls is not kept,
 * and a hold the call takes is charged to it by its number
 * (`bkl_mark_hold`). A call that takes the lock records the frame, names
 * the hold and keeps the entry's name around the handler
 * (`isr_router_locked`). Either counts in bkl/calls under its number and
 * an ioctl's request, and with the cycle account on its time too
 * (`smp_call_end`). The gate has one handler, the dispatcher
 * (`arch_syscall_init`). Inline in both of its callers, so that the native
 * entry's call costs no more than one function.
 */
static __inline__ void syscall_run(isr_params_t *params, uint64_t start)
{
    process_t *p = current_proc;
    uint32_t nr = (uint32_t)SC_NR(params);
    int ioctl = 0, compat = SC_COMPAT(params);

    if (syscall_entry_locked(params)) {
        bkl_enter();
        bkl_frame_push(1);
        ioctl = isr_call_ioctl(params);
        isr_router_locked(params);
    } else {
        p->bkl_frames <<= 1;
        if (nr == CALL_IOCTL_NR(params)) {
            ioctl = bkl_note_ioctl((uint32_t)SC_ARG(params, 1));
        }
        _isr_handlers[SYSCALL_ENTRY][0](params);
    }
    smp_call_end(nr, compat, ioctl, start);
}

/**
 * Run the system call in `params` (`syscall_run`), with the cycle count
 * read here when the cycle account is on and noted as the entry's from
 * user mode (`entry_cycles`).
 */
void isr_syscall(isr_params_t *params)
{
    uint64_t start = 0;

    if (sched_cycle_account) {
        start = arch_cycles();
        if (FRAME_USER(params)) {
            this_cpu()->entry_cycles = start;
        }
    }
    syscall_run(params, start);
}

/**
 * Run the system call in `params` (`syscall_run`) from an entry that read
 * its cycle count `start` itself, 0 with the cycle account off: the i386
 * fast entry, `ia32_fast_syscall` (vdso32.c), whose copy of the saved EBP
 * comes before the call and counts in its time.
 */
void isr_syscall_at(isr_params_t *params, uint64_t start)
{
    syscall_run(params, start);
}

/**
 * Run the handler chain of a processor exception or a system call
 * (`isr_syscall`), under the big lock unless the entry runs without it
 * (`isr_entry_lock`); `isr_leave` gives the lock back. `params` is the
 * saved register frame, so that a handler can change the saved registers,
 * a system call's result for one. An exception during the panic's read of
 * the process or its stack panics before its handler runs
 * (`panic_if_reading`).
 */
void _isr_router(isr_params_t *params)
{
    if (params->vector == SYSCALL_ENTRY) {
        isr_syscall(params);
        return;
    }
    user_entry(params);
    panic_if_reading(params);
    (void)isr_entry_lock(params);
    isr_router_locked(params);
}

/** Dispatch a saved frame, with the big lock held when its entry took it
 * (`isr_entry_lock`); isr_leave releases it. */
void isr_router_locked(isr_params_t *params)
{
    int32_t nr = params->vector == SYSCALL_ENTRY ? (int32_t)SC_NR(params) : -1;
    struct bkl_entry_saved saved;

    bkl_note_entry((uint32_t)params->vector, nr, bkl_frame_top());
    bkl_entry_push(&saved, (uint32_t)params->vector, nr,
                   nr >= 0 && (uint32_t)nr == CALL_IOCTL_NR(params), (uint32_t)SC_ARG(params, 1));
#ifdef DEBUG
    klog(KLOG_DEBUG, "isr", "interrupt: vector 0x%X", params->vector);
#endif

    _dispatch(params);
    bkl_entry_pop(&saved);
}

int isr_call_entry(const process_t *p, uint32_t *cmd)
{
    const isr_params_t *f = proc_user_frame(p);
    int32_t nr = p->orig_nr;

    *cmd = 0;
    if (nr < 0) {
        return -1;
    }
    if ((uint32_t)nr == CALL_IOCTL_NR(f)) {
        *cmd = (uint32_t)SC_ARG(f, 1);
        return BKL_PROFILE_IOCTL;
    }
    return nr < BKL_ENTRY_SYSCALLS ? (int)nr : BKL_KEY_BIGCALL;
}

int isr_call_compat(const process_t *p)
{
    return !p->kthread_entry && p->in_syscall && SC_COMPAT(proc_user_frame(p));
}

/**
 * Dispatch the NMI, the double fault or the machine check, which arrive at
 * any instruction, without the big lock: their handlers report and stop,
 * and the processor they interrupted may hold the lock, spin for it, or be
 * between the exchange that takes it and the count of its depth. On x86-64
 * each arrives on an interrupt stack of its own. On i686 the NMI and the
 * machine check arrive on the stack in use, and the double fault starts a
 * task of its own (`isr_double_fault`), which does not come here.
 */
void isr_paranoid_router(isr_params_t *params)
{
    _dispatch(params);
}

/**
 * The return from a router to the interrupted code, with interrupts off:
 * give back the big lock the router took, after the work of a return to
 * user mode when the thread's work bits or ended threads call for it
 * (`isr_leave_work`), and note the cycle count of a return to user mode
 * (`user_cycles`) when the cycle account is on, so that a tick held while
 * interrupts were off in the kernel and taken at the return's first user
 * instruction charges the kernel's time as system time
 * (`sched_account_tick`). A forked child's first return comes here too,
 * with the depth its fork gave it.
 */
void isr_leave(isr_params_t *params)
{
    process_t *p = current_proc;
    int locked;

    if (p) {
        locked = (int)(p->bkl_frames & 1u);
        p->bkl_frames >>= 1;
    } else {
        locked = bkl_frame_pop();
    }
    if (!FRAME_USER(params)) {
        if (locked) {
            bkl_exit();
        }
        return;
    }
    if ((p->work & WORK_EXIT) != 0) {
        isr_leave_work(params, p, locked);
    } else if (locked) {
        bkl_exit();
    }
    if (sched_cycle_account) {
        this_cpu()->user_cycles = arch_cycles();
    }
}

/**
 * Take a local vector, without the big lock: the interprocessor interrupt,
 * whose request is in this processor's record (`smp_ipi`), and the APIC's
 * spurious vector, which needs no end-of-interrupt.
 *
 * The interprocessor interrupt ends before its requests are served, as
 * Linux's sysvec handlers end theirs first (arch/x86/kernel/smp.c:
 * 248-270): a kick the service sends exits under KVM, and an exit takes
 * back a paravirtual end of interrupt still pending (`lapic_eoi`). A
 * request left after the service reads its record comes with an interrupt
 * of its own, taken after the return, since interrupts stay off.
 *
 * An interprocessor interrupt that finds user mode with a requested
 * reschedule, signal work or its thread's rseq marked takes the switch
 * after its end of interrupt, without the big lock, then returns through
 * `isr_leave`, which takes the lock for signal work or the rseq area, so
 * that a move updates the area, a barrier aborts its section and a signal
 * another processor posted (`sched_wake_signal`) is taken before user code
 * resumes, as Linux's return from the reschedule interrupt runs
 * exit_to_user_mode_loop for _TIF_SIGPENDING. An interrupt in kernel mode
 * leaves the request for the system call's next scheduling point. One that
 * ended an idle halt marks the idle task awake (`sched_idle_awake`), as the
 * device's and the timer's router does.
 */
void isr_local_router(isr_params_t *params)
{
    int eoi_word_set = lapic_eoi_enter();

    user_entry(params);
    if (FRAME_PC(params) == (unsigned long)arch_idle_resume) {
        sched_idle_awake();
    } else if (this_cpu()->idle_poll == CPU_POLL_ON) {
        this_cpu()->idle_poll = CPU_POLL_KICKED;
    }
    if (params->vector == IPI_VECTOR) {
        lapic_eoi((uint32_t)params->vector, eoi_word_set);
        smp_ipi();
        timer_service_ipi();
        if (FRAME_USER(params) && current_proc &&
            (current_proc->work & (WORK_RESCHED | WORK_RSEQ | WORK_SIGNAL)) != 0) {
            bkl_frame_push(0);
            isr_leave(params);
        }
        return;
    }
    lapic_spurious();
}

/**
 * Run the chain of a device's interrupt with the depth `in_interrupt` reads
 * kept around it: an allocation made by a handler is the kernel's, whoever
 * was running. The timers of the processor's tree come before a tick's other
 * work, but after it where only the tick's own handler counts the ticks, since
 * a timer may stand for one.
 */
static void irq_dispatch(isr_params_t *params, int timer_kind)
{
    struct bkl_entry_saved saved;
    int queue = (timer_kind & APIC_HR_QUEUE) != 0;
    int after = queue && (timer_kind & APIC_HR_TICK) != 0 && !timer_tick_shared();
    uint64_t t = arch_cycles();

    irq_enter();
    bkl_entry_push(&saved, (uint32_t)params->vector, -1, 0, 0);
    if (params->vector != IRQ_VECTOR(0)) {
        _dispatch(params);
    } else {
        if (queue && !after) {
            apic_queue_interrupt(params);
            t = bkl_tick_charge(BKL_TICK_QUEUE, t);
        }
        if ((timer_kind & APIC_HR_TICK) != 0) {
            _dispatch(params);
        } else if ((timer_kind & APIC_HR_SLICE) != 0) {
            apic_slice_interrupt();
            (void)bkl_tick_charge(BKL_TICK_SLICE_END, t);
        }
        if (after) {
            t = arch_cycles();
            apic_queue_interrupt(params);
            (void)bkl_tick_charge(BKL_TICK_QUEUE, t);
        }
    }
    bkl_entry_pop(&saved);
    irq_leave();
}

/* For each message vector, a run of its chain under way on some processor,
 * and a message that came since that run's chain began
 * (`irq_dispatch_edge`). */
static volatile unsigned int edge_busy[ISR_MSI_LAST + 1];
static volatile unsigned int edge_again[ISR_MSI_LAST + 1];

/**
 * Run the chain of a message vector, whose end of interrupt the caller has
 * already sent, once for each message, as Linux's handle_edge_irq does
 * (kernel/irq/chip.c:787-838): a message that comes while a run of the
 * chain is under way, on this processor once a handler turns interrupts on,
 * or on another the vector was moved to, is noted (`edge_again`) and run by
 * that run once its chain returns, so that no handler runs inside itself.
 */
static void irq_dispatch_edge(isr_params_t *params)
{
    uint32_t v = params->vector;

    (void)arch_atomic_xchg(&edge_again[v], 1u);
    do {
        if (arch_atomic_xchg(&edge_busy[v], 1u) != 0) {
            return; /* the run under way sees `edge_again` */
        }
        while (arch_atomic_xchg(&edge_again[v], 0u) != 0) {
            irq_dispatch(params, 0);
        }
        (void)arch_atomic_xchg(&edge_busy[v], 0u);
    } while (edge_again[v] != 0);
}

/** Whether `vector` is one of the timer's: the tick's, or the local APIC
 * timer's between ticks (`apic_hr_vector`). */
static int timer_vector(uint32_t vector)
{
    int hr = apic_hr_vector();

    return vector == IRQ_VECTOR(0) || (hr != 0 && vector == (uint32_t)hr);
}

/**
 * The vectors that count are those from IRQ_VECTOR(0) to ISR_MSI_LAST:
 * the 8259's and the I/O APIC's lines, the tick's among them, the local
 * APIC timer's between ticks, and the messages of PCI devices. Above them
 * are the interprocessor and spurious vectors. With x2APIC each word is a
 * register read, which a hypervisor may trap, so the caller looks only
 * every few microseconds. While the 8259 delivers the lines, with no
 * local APIC, as under `rach2.nomsi`, or through the local APIC's `LINT0`,
 * whose ExtINT delivery sets none of its request bits, the 8259's request
 * register is read as well (`pic_waiting`).
 */
int arch_irq_waiting(void)
{
    uint32_t w, bits;

    if (pic_waiting()) {
        return 1;
    }
    for (w = IRQ_VECTOR(0) / 32u; w <= ISR_MSI_LAST / 32u; w++) {
        bits = lapic_request_word(w);
        if (w == IRQ_VECTOR(0) / 32u) {
            bits &= ~((1u << (IRQ_VECTOR(0) % 32u)) - 1u);
        }
        if (w == ISR_MSI_LAST / 32u && ISR_MSI_LAST % 32u != 31u) {
            bits &= (1u << (ISR_MSI_LAST % 32u + 1u)) - 1u;
        }
        if (bits != 0) {
            return 1;
        }
    }
    return 0;
}

/** Keep a PCI message pending in software until its chain completes. */
static void message_enter(uint32_t vector, int timer)
{
    if (!timer && vector >= ISR_MSI_FIRST && vector <= ISR_MSI_LAST) {
        count_up(&vector_active[vector]);
    }
}

/**
 * Take the big lock, unless every handler of the chain runs without it
 * (`isr_register_flags`) or the vector is the tick's, count a device's
 * interrupt, run its vector's chain and end it at the controller it came
 * through; `isr_leave` gives the lock back.
 *
 * A message from a PCI device, vector 48 and up, has no 8259 line to
 * acknowledge, and is an edge: the local APIC's end-of-interrupt comes
 * before the chain, as Linux's handle_edge_irq acknowledges a message
 * before its handler (`apic_ack_irq`, kernel/irq/chip.c:812), since a
 * handler's register reads and the kicks of the threads it wakes exit under
 * KVM, and an exit takes back a paravirtual end of interrupt still pending
 * (`lapic_eoi`), which then costs an exit of its own. A second message
 * sets the processor's request bit and comes once the chain is done, or
 * inside it once a handler turns interrupts on, when the run under way
 * takes it (`irq_dispatch_edge`).
 *
 * Through the 8259, vectors at or above 40 come from the slave and need
 * both controllers acknowledged; the master is always acknowledged. The end
 * is sent before the chain runs, so that a fast device can raise its line
 * again without being lost.
 *
 * Through the I/O APIC, the local APIC's end-of-interrupt comes after the
 * chain, unlike a message's, as Linux's handle_fasteoi_irq ends a level
 * line after its handler (kernel/irq/chip.c:687-736): a level-triggered
 * line is still asserted until its handler has quieted the device, and an
 * end sent before would have the I/O APIC send it again at once. The
 * tick's vector is the exception. Its handler may switch to another process
 * before it returns, and while its vector is in service the local APIC
 * blocks every vector of its priority and below, the lines' included; it is
 * an edge, and is ended first, as through the 8259.
 *
 * After the chain, a process a device woke runs now, or at its system
 * call's exit, when the wake asked this processor to switch
 * (`sched_irq_exit`): woken only at the next tick, a disk's caller that
 * slept for its command would get one command a scheduler round. Only the
 * tick's handler counts a slice and asks for a switch when it has run out
 * (`sched_tick`), as Linux's return to user mode switches only when the
 * tick or a wake set TIF_NEED_RESCHED (kernel/entry/common.c:104-105). The
 * time from the router's entry to that point is the interrupt's, which the
 * scheduler's task clock leaves out (`irq_time_exit`); the switch comes
 * after it.
 *
 * The tick takes no big lock here: its handler runs the clock's pass, the
 * accounting and the timer pass without it, each under a spinlock of its
 * own, and takes the lock itself, by a try, only for the work that still
 * needs it (`timer_handler`, kernel.c), as Linux's tick takes no global
 * lock (kernel/time/tick-sched.c:253-278, kernel/time/timer.c:2514-2529).
 * A holder of the lock on another processor, such as the sound mix's, so
 * takes nothing from this processor's ticks or from its user code.
 *
 * The timer's interrupts, the tick and the one between ticks, end first
 * when the lines go through the I/O APIC, as Linux's
 * sysvec_apic_timer_interrupt ends its own before it programs the timer
 * (arch/x86/kernel/apic/apic.c:1053): the count written next exits under
 * KVM, and an exit takes back a paravirtual end of interrupt still pending
 * (`lapic_eoi`), which then costs an exit of its own. Interrupts stay off
 * until the handler is done, so the vector cannot come again within it.
 *
 * Every interrupt first lets the local APIC timer go on from an interrupt
 * between ticks or a tick (`apic_hr_entry`), before the big lock, so that a
 * wait for the lock does not hold back the next tick; an interrupt at the
 * tick's vector that the clock says is not the tick is acknowledged and
 * goes no further, returning as a tick does, with a frame of its own that
 * holds no lock, so that `isr_leave` pops no frame of the code it
 * interrupted. The timer's interrupts, the tick and the one between
 * ticks, note when they came and when they went on, which a timed wake
 * they make is measured from (`waketime_expire`). The interrupt between
 * ticks takes the big lock only by a try, to post the signals of the timers
 * it runs (`timer_queue_pass`).
 * Every tick runs the lockup detectors' part (`watchdog_tick`) first, since
 * a processor locked up with interrupts off may hold the big lock for good.
 * The third timer interrupt in a row whose handlers ran past the timer's
 * next expiry holds the timer off before it returns (`apic_hr_leave`), so
 * that the code it interrupted runs before the next.
 *
 * An interrupt that ended a halt, which it knows by the frame's address,
 * marks the idle task awake (`sched_idle_awake`) and resumes with interrupts
 * off. Otherwise a tick already pending at the
 * `iret`, which a wait for the big lock longer than a tick makes likely,
 * arrives before the `cli` that follows the halt, and the processor stays in
 * this router, still marked idle, with ready work on its queue.
 */
/** Count the start of a device's or the timer's interrupt, with interrupts
 * off: the outermost one notes the cycle count. */
static void irq_time_enter(struct percpu *cpu)
{
    if (cpu->irq_depth++ == 0) {
        cpu->irq_entry_cycles = arch_cycles();
    }
}

/**
 * Count the end of an interrupt's handler, before any switch it asks for:
 * the outermost one adds its cycles to `irq_cycles`, which the scheduler's
 * task clock leaves out (`sched_clock_task`), as Linux's irqtime_account_irq
 * adds a hard interrupt's time at its exit (kernel/sched/cputime.c:50-77).
 * A reader on another processor reads the count within `irq_seq`.
 */
static void irq_time_exit(struct percpu *cpu)
{
    if (--cpu->irq_depth == 0) {
        cpu->irq_seq++;
        cpu->irq_cycles += arch_cycles() - cpu->irq_entry_cycles;
        cpu->irq_seq++;
    }
}

/** End an interrupt that went through its chain: close its time, then take
 * the switch a wake or the tick asked for (`sched_irq_exit`). */
static void irq_leave_chain(struct percpu *cpu)
{
    irq_time_exit(cpu);
    sched_irq_exit();
}

/** Charge the cycles since `begun` to row `row` of `bkl/tick` when the
 * interrupt is the local timer's, as `timer` says. */
static void timer_charge(int timer, int row, uint64_t begun)
{
    if (timer) {
        (void)bkl_tick_charge(row, begun);
    }
}

void _irq_router(isr_params_t *params)
{
    int eoi_word_set = lapic_eoi_enter();
    struct percpu *cpu = this_cpu();
    int timer = timer_vector(params->vector);
    uint32_t wake_irq = timer ? waketime_clock() : 0;
    int locked = 1, timer_kind;
    uint64_t begun = arch_cycles();
#if defined(__x86_64__)
    uintptr_t fp = (uintptr_t)params->rbp;
#else
    uintptr_t fp = (uintptr_t)params->ebp;
#endif

    message_enter(params->vector, timer);
    user_entry(params);
    irq_time_enter(cpu);
    if (FRAME_PC(params) == (unsigned long)arch_idle_resume) {
        FRAME_IRQ_OFF(params);
        sched_idle_awake();
    } else if (cpu->idle_poll == CPU_POLL_ON) {
        cpu->idle_poll = CPU_POLL_KICKED;
    }
    if (lines_apic && (timer || params->vector >= 48)) {
        lapic_eoi((uint32_t)params->vector, eoi_word_set);
    }
    timer_kind = apic_hr_entry(params->vector);
    if (!timer_kind) {
        count_up(&irq_count);
        count_up(&vector_count[params->vector - 32]);
        count_up(&cpu_vector_count[arch_cpu_id()][params->vector - 32]);
        bkl_frame_push(0); /* isr_leave pops it as a tick's without the lock */
        timer_charge(timer, BKL_TICK_STALE, begun);
        irq_time_exit(cpu);
        return;
    }
    if (params->vector == IRQ_VECTOR(0) && (timer_kind & APIC_HR_TICK) != 0) {
        bkl_tick_hold((uintptr_t)FRAME_PC(params), fp);
        if (!FRAME_USER(params) && FRAME_PC(params) != (unsigned long)arch_idle_resume) {
            bkl_profile_sample((uintptr_t)FRAME_PC(params), fp);
        }
        watchdog_tick(params);
    }
    if (params->vector != IRQ_VECTOR(0)) {
        locked = !_isr_unlocked[params->vector];
        if (locked) {
            bkl_enter();
        }
    } else {
        locked = 0;
    }
    bkl_frame_push(locked);
    if (timer) {
        cpu->wake_irq_start = wake_irq;
        cpu->wake_irq_locked = waketime_clock();
    }
    bkl_note_entry((uint32_t)params->vector, -1, locked);
    if (locked) {
        bkl_hold_sample((uintptr_t)FRAME_PC(params), fp);
    }
    count_up(&irq_count);
    if (params->vector >= 32 && params->vector <= ISR_MSI_LAST) {
        count_up(&vector_count[params->vector - 32]);
        count_up(&cpu_vector_count[arch_cpu_id()][params->vector - 32]);
    }

#ifdef DEBUG
    klog(KLOG_DEBUG, "isr", "irq: vector 0x%X", params->vector);
#endif

    if (params->vector >= 48) {
        irq_dispatch_edge(params);
        if (!timer) {
            count_down(&vector_active[params->vector]);
        }
        irq_leave_chain(cpu); /* a woken reader runs now, or at the call's exit */
        return;
    }

    if (lines_apic) {
        timer_charge(timer, BKL_TICK_ENTER, begun);
        irq_dispatch(params, timer_kind);
        if (params->vector != IRQ_VECTOR(0)) {
            lapic_eoi((uint32_t)params->vector, eoi_word_set);
        }
        if (timer) {
            apic_hr_leave(params->vector);
        }
        timer_charge(timer, BKL_TICK_INTERRUPT, begun);
        irq_leave_chain(cpu);
        return;
    }

    if (params->vector >= 40) {
        reset_slave_pic();
    }

    reset_master_pic();

    irq_dispatch(params, timer_kind);
    if (timer) {
        apic_hr_leave(params->vector);
    }
    irq_leave_chain(cpu);
}

/**
 * The count of interrupts taken on `vector`, for /proc/interrupts.
 *
 * Vectors below 32 are exceptions, and those above ISR_MSI_LAST are the
 * interprocessor interrupt and the APIC's spurious vector, none of which
 * this counts, any more than the system call gate, 128; their count is 0.
 */
uint32_t isr_vector_count(int vector)
{
    if (vector < 32 || vector > ISR_MSI_LAST) {
        return 0;
    }
    return vector_count[vector - 32];
}

/**
 * The name the handler in `slot` of `vector` registered under, or null.
 *
 * The slots are walked by /proc/interrupts, which prints every name a vector
 * has: a shared PIC line is one vector and two devices.
 */
const char *isr_vector_name(int vector, int slot)
{
    uint32_t flags;
    const char *name;

    if (vector < 0 || vector >= 256 || slot < 0 || slot >= ISR_MAX_VECTOR_HANDLERS) {
        return 0;
    }
    flags = spin_lock_irqsave(&handler_lock);
    name = _isr_names[vector][slot];
    spin_unlock_irqrestore(&handler_lock, flags);
    return name;
}

/** Read the count owned by one processor, zero outside the table. */
uint32_t isr_vector_cpu_count(int vector, int cpu)
{
    if (vector < 32 || vector > ISR_MSI_LAST || cpu < 0 || cpu >= NR_CPUS) {
        return 0;
    }
    return cpu_vector_count[cpu][vector - 32];
}

/** Every interrupt routed since the boot, for /proc/stat's `intr` line. */
uint32_t isr_interrupt_total(void)
{
    return irq_count;
}

const char *isr_vector_source(int vector)
{
    if (vector == ISR_SYSCALL_VECTOR) {
        return NULL;
    }
    if (vector >= ISR_MSI_FIRST && vector <= ISR_MSI_LAST) {
        return "MSI";
    }
    if (!lines_apic) {
        return "PIC";
    }
    if (vector >= IRQ_VECTOR(0) && vector < IRQ_VECTOR(16) &&
        (lines_local & (1u << (vector - IRQ_VECTOR(0)))) != 0) {
        return "LAPIC";
    }
    return "IO-APIC";
}

int isr_msi_ready(void)
{
    return lapic_ready();
}

int isr_line_pending(int line)
{
    if (lines_apic) {
        return isr_vector_pending(IRQ_VECTOR(line)) || ioapic_line_pending(line);
    }
    return pic_irq_pending((uint8_t)line);
}

/* A synchronous APIC query; only the callback writes pending. */
struct pending_query {
    uint8_t vector;
    int pending;
};

/** Read only this processor's controller; no locks or big lock are taken. */
static void pending_on_cpu(void *arg)
{
    struct pending_query *q = arg;

    q->pending = lapic_pending(q->vector);
}

/** Whether `vector` has an entry under way, or a message pending at
 * another online processor's controller or, with `here`, at this one's. */
static int vector_pending(int vector, int here)
{
    struct pending_query q;
    int c;

    if (vector < 0 || vector >= 256) {
        return 0;
    }
    if (vector_active[vector] || (here && lapic_pending((uint8_t)vector))) {
        return 1;
    }
    q.vector = (uint8_t)vector;
    for (c = 0; c < NR_CPUS; c++) {
        if (c == (int)arch_cpu_id() || !cpu_table[c].online) {
            continue;
        }
        q.pending = 0;
        smp_call(c, pending_on_cpu, &q);
        if (q.pending || vector_active[vector]) {
            return 1;
        }
    }
    return 0;
}

/** Read every online controller, since a migrated vector can still be
 * pending on a previous destination. An acknowledged entry waiting for
 * the big lock or running its chain remains pending in vector_active. */
int isr_vector_pending(int vector)
{
    return vector_pending(vector, 1);
}

void isr_vector_sync(int vector)
{
    int on = kirq_enabled();
    uint32_t flags;

    while (vector_pending(vector, on)) {
        flags = kirq_save();
        bkl_yield();
        kirq_restore(flags); /* with interrupts on, one pending here is taken now */
        arch_relax();
    }
}

uint32_t isr_spurious_count(void)
{
    return lapic_spurious_count();
}

/** Forward PCI messages pending at normal shutdown, after PCI has moved
 * their destinations, before the processor halts. No lock is taken, so
 * a panic's NMI stop can call this too, with no shutdown table published. */
void isr_cpu_offline(void)
{
    int v;

    for (v = ISR_MSI_FIRST; v <= ISR_MSI_LAST; v++) {
        int cpu = pci_msi_stop_target(v);

        if (cpu >= 0 && cpu != (int)arch_cpu_id() && lapic_pending((uint8_t)v)) {
            lapic_send_ipi(smpboot_apic_id(cpu), (uint8_t)v);
        }
    }
}
