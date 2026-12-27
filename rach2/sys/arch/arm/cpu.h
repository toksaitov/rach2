#ifndef _ARM_CPU_H_
#define _ARM_CPU_H_

#include "../../lib/kint.h"

/*
 * The 32-bit ARM's part of `arch.h`, for an ARMv7-A processor in SVC mode
 * with short-descriptor paging, entered from user mode by `svc` and the
 * exceptions. No code implements this architecture: the header exists so
 * that the shared code is compiled for it (`make check-arch`), and a port
 * begins from it.
 */

/* The registers an exception entry saves: r0 to r12, the user mode's
 * stack pointer and link register, the return address, the saved state,
 * and what the entry was. */
struct isr_params {
    uint32_t r[13];
    uint32_t sp, lr, pc, cpsr;
    uint32_t vector;
    uint32_t error_code; /* the fault status */
};

typedef struct isr_params isr_params_t;

/* The process record's register block: the kernel stack pointer the context
 * switch saved when the process last switched away. */
struct cpu_regs {
    uint32_t sp;
};

typedef struct cpu_regs cpu_regs_t;
typedef uint32_t phys_addr_t;

/* Linux ARM EABI's system call convention: the number in r7, the arguments
 * in r0 to r5, the result in r0. */
#define SC_NR(p)     ((p)->r[7])
#define SC_RET(p)    ((p)->r[0])
#define SC_ARG(p, n) ((unsigned long)(p)->r[n])

/* The length of the instruction a system call is made by, `svc`'s four
 * bytes, which a restart rewinds the return address over. */
#define SYSCALL_INSN_LEN 4u

/* restart_syscall's number, arm's 0. */
#define SC_RESTART_NR(p) 0u

#define FRAME_PC(p)      ((p)->pc)
#define FRAME_SP(p)      ((p)->sp)
#define FRAME_USER(p)    (((p)->cpsr & 0x1Fu) == 0x10u)
/* Whether the frame was taken with interrupts on: the I mask bit clear. */
#define FRAME_IRQ_ON(p)  (((p)->cpsr & 0x80u) == 0u)
/* Whether the frame is a system call's entry: `svc`, as vector 2 of the
 * numbering a port's entry gives, its place in the vector table. */
#define FRAME_SYSCALL(p) ((p)->vector == 2u)

#define PAGE_SHIFT 12
#define PAGE_SIZE  0x1000

/* A kernel stack. */
#define KERNEL_STACK_SIZE 0x4000

/* A page table entry and the leaf table's count of them; the bits are the
 * kernel's names for what a port's MMU code makes of them. */
typedef uint32_t pte_t;
#define MMU_TABLE_ENTRIES 256u
#define PTE_P             0x001u
#define PTE_W             0x002u
#define PTE_U             0x004u
#define PTE_NOCACHE       0x008u
#define PTE_DIRTY         0x010u
#define PTE_COW           0x020u
#define PTE_NONE          0x040u
#define PTE_NOEXEC        0x080u
#define PTE_ZEROFILL      0x100u
#define PTE_ACCESSED      0x400u /* 0x200 is the shared code's swap mark */
/* No protection keys. */
#define PTE_PKEY          0u
#define PTE_PKEY_SHIFT    0
#define PTE_FLAGS         0xFFFu
#define PTE_ADDR(e)       ((e) & ~(pte_t)PTE_FLAGS)

/* The kernel's layout: what the port's MMU code chooses. */
#define HARD_MEMORY_LIMIT 0x2000000

/* Physical memory from the kernel (arch.h), as the port's MMU code maps
 * it. */
void *phys_to_virt(phys_addr_t p);
phys_addr_t virt_to_phys(const volatile void *v);

/* A device's register at the kernel address `a` (arch.h). A port defines
 * them with the barriers its memory model asks of a device access. */
uint8_t mmio_read8(uintptr_t a);
uint16_t mmio_read16(uintptr_t a);
uint32_t mmio_read32(uintptr_t a);
void mmio_write8(uintptr_t a, uint8_t v);
void mmio_write16(uintptr_t a, uint16_t v);
void mmio_write32(uintptr_t a, uint32_t v);

/* The kernel's regions, placed after the user range so that the shared code
 * compiles; a port's MMU code chooses where they are. */
#define KVA_BASE         USER_ADDR_MAX
#define KVA_HEAP         KVA_BASE
#define KVA_HEAP_SIZE    0x10000000u
#define KVA_PCWIN        (KVA_BASE + 0x10000000u)
#define KVA_PCWIN_SIZE   0x20000000u
#define KVA_MMIO         (KVA_BASE + 0x30000000u)
#define KVA_MMIO_SIZE    0x08000000u
#define KVA_TEMP         (KVA_BASE + 0x38000000u)
#define KVA_TEMP_SLOTS   1024u
#define KVA_MODULES      (KVA_BASE + 0x38400000u)
#define KVA_MODULES_SIZE 0x04000000u

/* The page fault: the data abort, as vector 3 of the numbering a port's
 * entry gives the exceptions, which need not be the abort's place in the
 * vector table (4); bit 11 (WnR) of the data fault status register marks a
 * write. */
#define PAGE_FAULT_VECTOR 3
#define FAULT_WRITE(p)    (((p)->error_code & 0x800u) != 0)
#define FAULT_USER(p)     FRAME_USER(p)
/* A fetch is a prefetch abort, an exception of its own, which a port's
 * entry tells apart; the data abort above is never one. */
#define FAULT_EXEC(p)     ((void)(p), 0)
#define FAULT_PK(p)       ((void)(p), 0)

#define USER_ADDR_MIN 0x00010000UL
#define USER_ADDR_MAX 0xC0000000UL

/* A new image's layout: a position-independent program's base, the top
 * page of its stack, and the address below which a mapping without a hint
 * goes, above the heap, as Linux's mmap_base places it. */
#define ELF_ET_DYN_BASE 0x00400000UL
#define USER_STACK_BASE 0xBEFFF000UL
#define USER_MMAP_BASE  0xB0000000UL

/* The bounds of the offsets a new image's layout moves by when addresses
 * are randomized (`exec_layout`): 0, since no image runs on this
 * architecture. */
#define ASLR_STACK_PAGES 0UL
#define ASLR_MMAP_PAGES  0UL
#define ASLR_BRK_PAGES   0UL
#define ASLR_SP_BYTES    0UL

#define ELF_CLASS   1u          /* ELFCLASS32 */
#define ELF_MACHINE 40u         /* EM_ARM */
#define AUDIT_ARCH  0x40000028u /* AUDIT_ARCH_ARM */
#define ARCH_NAME   "armv7l"

/* The calls seccomp's strict mode allows, by this ABI's numbers: read,
 * write, exit and sigreturn, as Linux's `mode1_syscalls` has them. */
#define SECCOMP_NR_READ      3u
#define SECCOMP_NR_WRITE     4u
#define SECCOMP_NR_EXIT      1u
#define SECCOMP_NR_SIGRETURN 119u

/* The words of ARM's `user_regs_struct`, which ptrace(2)'s register
 * set and a core file's NT_PRSTATUS note have, and the type of the user
 * and group ids in the core file's NT_PRPSINFO note, Linux's
 * `__kernel_uid_t`. */
#define ARCH_GREGS 18
typedef unsigned short core_uid_t;

/* The system call table's size, one more than Linux ARM's highest number,
 * 462; and clone's TLS argument and child tid address, which ARM orders as
 * i386 does, TLS first. */
#define SYSCALL_TABLE_SIZE 463
#define SC_CLONE_TLS       3
#define SC_CLONE_CTID      4

/* A GIC's shared peripheral interrupts are numbered from 32. */
#define IRQ_VECTOR(line) (32 + (line))
#define ISR_DEVICE_FIRST 32
#define ISR_DEVICE_LAST  1019

/* The running processor's index in the per-processor table
 * (proc/percpu.h). A port that starts other processors reads it from a
 * register each has its own value of, as x86-64 does through GS. */
#define arch_cpu_id() 0u

#endif /* _ARM_CPU_H_ */
