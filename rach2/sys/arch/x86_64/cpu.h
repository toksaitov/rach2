#ifndef _X86_64_CPU_H_
#define _X86_64_CPU_H_

#include "../../lib/kint.h"

/*
 * The x86-64's part of `arch.h`: a 64-bit x86 processor in long mode with
 * four-level paging, entered from user mode by `syscall` and the interrupts.
 */

/*
 * RACH2_IA32, 1 unless the build says 0 (`make IA32=0`, rach2/Makefile):
 * whether the kernel has the i386 ABI, as a Linux built with
 * CONFIG_IA32_EMULATION. Under 0 the compat table, the gate of `int $0x80`,
 * the 32-bit entries, the i386 signal frames and the ELF32 loader compile
 * to nothing, and the names below that the shared code tests for them,
 * SC_COMPAT and IA32_SYSCALL_TABLE_SIZE, are not defined. The user's 32-bit
 * code segment stays, as in such a Linux's GDT, so that a 64-bit program
 * may still run 32-bit code of its own, which can make no system call.
 * Under 1 the boot option `ia32_emulation=` turns the ABI off at run time
 * (`ia32_enabled`, ia32_exec.c).
 */
#ifndef RACH2_IA32
#define RACH2_IA32 1
#endif

/*
 * The registers the common entry saves, in the order it pushes them: the
 * fifteen general registers, the vector and the error code, and the
 * processor's own frame, which in long mode always has the stack pointer
 * and segment. The `syscall` entry builds the same frame, with the vector
 * SYSCALL_VECTOR, the user's RIP and RFLAGS from RCX and R11, and the user
 * selectors (isr_handler.s). The gate of `int $0x80` gives its frame the
 * same vector, and the error code SC_ENTRY_IA32 where `syscall` gives 0,
 * so that the frame says which table its call is in (SC_COMPAT).
 */
struct isr_params {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vector;
    uint64_t error_code;
    uint64_t rip, cs, rflags, rsp, ss;
};

typedef struct isr_params isr_params_t;
typedef uint64_t phys_addr_t;

/*
 * The process record's register block: the kernel stack pointer
 * `switch_context` saved when the process last switched away, or the one
 * built for its first switch; the user's GS base, which arch_prctl's
 * ARCH_SET_GS sets, the switch away saves and the switch in loads; and the
 * DS, ES, FS and GS selectors, which the switch saves and loads in the same
 * way; and the three TLS descriptors of GDT entries 12 to 14, which
 * set_thread_area sets and the switch in writes into the processor's GDT
 * (percpu.h). The FS base, the thread pointer, is the record's `tls_base`.
 */
#define ARCH_TLS_ENTRIES 3
struct cpu_regs {
    uint64_t rsp;
    uint64_t gs_base;
    uint64_t tls[ARCH_TLS_ENTRIES]; /* each 0 for none */
    /* Each null or a user segment's selector at any RPL; DS and ES of a
     * thread that runs only in the kernel may have its data selector. */
    uint16_t ds_sel;
    uint16_t es_sel;
    uint16_t fs_sel;
    uint16_t gs_sel;
};

typedef struct cpu_regs cpu_regs_t;

/*
 * Linux x86-64's system call convention: the number in RAX, the arguments
 * in RDI, RSI, RDX, R10, R8 and R9, the result in RAX. A call by
 * `int $0x80` (SC_COMPAT) is i386's, from 32-bit code or 64-bit, as on
 * Linux: the number in EAX, the arguments in EBX, ECX, EDX, ESI, EDI and
 * EBP, each taken as 32 bits and zero-extended, and a number of the compat
 * table (ia32_systab.c). The result goes into RAX either way.
 */
#define SC_ENTRY_IA32  0x80u
#define SC_NR(p)       ((p)->rax)
#define SC_RET(p)      ((p)->rax)
#define SC_ARG(p, n)   SC_ARG_N(p, n)
#define SC_ARG_N(p, n) SC_ARG_##n(p)
#if RACH2_IA32
#define SC_COMPAT(p) ((p)->vector == 0x80u && (p)->error_code == SC_ENTRY_IA32)
#define SC_ARG_X(p, r64, r32) \
    (SC_COMPAT(p) ? (unsigned long)(uint32_t)(p)->r32 : (unsigned long)(p)->r64)
#else
#define SC_ARG_X(p, r64, r32) ((unsigned long)(p)->r64)
#endif
#define SC_ARG_0(p) SC_ARG_X(p, rdi, rbx)
#define SC_ARG_1(p) SC_ARG_X(p, rsi, rcx)
#define SC_ARG_2(p) SC_ARG_X(p, rdx, rdx)
#define SC_ARG_3(p) SC_ARG_X(p, r10, rsi)
#define SC_ARG_4(p) SC_ARG_X(p, r8, rdi)
#define SC_ARG_5(p) SC_ARG_X(p, r9, rbp)

/* The architecture of the call in a frame, as seccomp's filters and
 * ptrace's system call information see it: i386's for an i386 call or for
 * a frame of 32-bit code, its CS 0x23 (percpu.h), as Linux's
 * `syscall_get_arch`. */
#define AUDIT_ARCH_I386 0x40000003u
#if RACH2_IA32
#define SC_AUDIT_ARCH(p) ((SC_COMPAT(p) || (p)->cs == 0x23u) ? AUDIT_ARCH_I386 : AUDIT_ARCH)
#endif

/* The compat table's size, one more than Linux i386's highest number, 462
 * (ia32_sysnr.h), and the calls seccomp's strict mode allows by i386's
 * numbers, as Linux's `mode1_syscalls_32`: read, write, exit and
 * sigreturn. */
#if RACH2_IA32
#define IA32_SYSCALL_TABLE_SIZE 463
#define SECCOMP_NR32_READ       3u
#define SECCOMP_NR32_WRITE      4u
#define SECCOMP_NR32_EXIT       1u
#define SECCOMP_NR32_SIGRETURN  119u
#endif

/* The length of the instruction a system call is made by, two bytes for
 * `syscall` and for `int $0x80`, which a restart rewinds the return address
 * over. */
#define SYSCALL_INSN_LEN 2u

/* restart_syscall's number, x86-64's 219, or i386's 0 for a compat call. */
#if RACH2_IA32
#define SC_RESTART_NR(p) (SC_COMPAT(p) ? 0u : 219u)
#else
#define SC_RESTART_NR(p) 219u
#endif

#define FRAME_PC(p)      ((p)->rip)
#define FRAME_SP(p)      ((p)->rsp)
#define FRAME_USER(p)    (((p)->cs & 3u) == 3u)
/* Whether the frame is a system call's entry, by `syscall` or `int $0x80`,
 * both of which build it with the vector SYSCALL_VECTOR, 0x80. */
#define FRAME_SYSCALL(p) ((p)->vector == 0x80u)
/* The frame pointer at the trap; the kernel is built with frame pointers. */
#define FRAME_FP(p)      ((p)->rbp)

/* Resume the frame with interrupts off: clear IF in its saved flags. */
#define FRAME_IRQ_OFF(p) ((p)->rflags &= ~0x200UL)
/* Whether the frame was taken with interrupts on: IF in its saved flags. */
#define FRAME_IRQ_ON(p)  (((p)->rflags & 0x200UL) != 0)

#define PAGE_SHIFT 12
#define PAGE_SIZE  0x1000

/* A device's interrupt runs on the stack of the thread it interrupts, and a
 * write-back through a loop device runs the write-back of the disk under it
 * on the same stack, so a kernel stack has twice Linux's 16 KiB
 * (THREAD_SIZE, arch/x86/include/asm/page_64_types.h), which has a stack of
 * its own for interrupts. loader.s reserves the boot stack by its own copy
 * of the size. */
#define KERNEL_STACK_SIZE 0x8000

/*
 * Four-level paging: a PML4 of 512 entries, each naming a page directory
 * pointer table, then a page directory, then a page table of 512 page
 * entries (arch/x86_64/mmu.c). The low twelve bits of an entry are the
 * i686's, with the same two marks of the kernel's own in bits the processor
 * ignores; bit 63 forbids instruction fetches where EFER.NXE is set (Intel
 * SDM Vol. 3A, 4.5). The physical address is bits 12 to 51.
 */
typedef uint64_t pte_t;
#define MMU_TABLE_ENTRIES 512u
#define PTE_P             0x001UL /* present */
#define PTE_W             0x002UL /* writable */
#define PTE_U             0x004UL /* reachable from user mode */
#define PTE_NOCACHE       0x018UL /* write-through, cache-disabled: PWT and PCD */
#define PTE_WC            0x008UL /* PWT alone: PAT entry 1 (arch/x86/pat.c) */
#define PTE_ACCESSED      0x020UL /* reached since the bit was cleared */
#define PTE_DIRTY         0x040UL /* written since the bit was cleared */
#define PTE_PS            0x080UL /* in a PDPT or directory entry: a 1 GiB or 2 MiB page */
/* Bit 8, in a page's own entry: a load of CR3 keeps its translation, where
 * CR4.PGE is set (Intel SDM Vol. 3A, 4.10.2.4). The kernel's half is the
 * same in every address space, so its image, its heap and the direct map
 * have it. PTE_GLOBAL is `mmu_global`, which mmu.c makes PTE_G where the
 * processor has the bit, and 0 elsewhere. */
#define PTE_G             0x100UL
#define PTE_GLOBAL        mmu_global
extern pte_t mmu_global;
/* Bit 9: a page shared copy-on-write, as on i686. */
#define PTE_COW        0x200UL
/* Bit 10: a resident page of a PROT_NONE region, as on i686. */
#define PTE_NONE       0x400UL
/* Bit 11: a page a read brought in zeroed, as on i686. */
#define PTE_ZEROFILL   0x800UL
/* Bit 63: no instruction fetch from the page. Set only where the processor
 * has the bit and the loader turned EFER.NXE on: elsewhere it is reserved,
 * and an entry with it faults. PTE_NOEXEC, which the shared code sets on a
 * page without PROT_EXEC, is `mmu_nx`, which mmu.c makes PTE_NX or 0. */
#define PTE_NX         0x8000000000000000UL
#define PTE_NOEXEC     mmu_nx
/* Bits 59 to 62: the page's protection key, whose rights PKRU holds where
 * CR4.PKE is set (../../fpu.h); 0, the default key, elsewhere. */
#define PTE_PKEY       0x7800000000000000UL
#define PTE_PKEY_SHIFT 59
extern pte_t mmu_nx;
#define PTE_FLAGS   0xFFF0000000000FFFUL
#define PTE_ADDR(e) ((e) & ~(pte_t)PTE_FLAGS)

/*
 * The boot's window, 64 MiB: the kernel image, the boot data, the page
 * tables the boot carves and the DMA buffers a device is given the physical
 * address of live below it. The kernel reaches it, as it reaches all
 * physical memory, through the direct map at KVA_DIRECT, and the image at
 * KVA_IMAGE as well, never at its physical address, since the lower half is
 * user space.
 */
#define HARD_MEMORY_LIMIT 0x4000000

/* Whether a window of the MMIO region maps its aligned spans of 2 MiB with
 * one large page each (mm/paging.c, `mmu_kernel_large`): the region's
 * directory is shared by every PML4, so a directory entry changed at any
 * time is seen by every process. */
#define KVA_MMIO_LARGE 1

/* Whether a user directory entry may map a 2 MiB page of anonymous memory,
 * a transparent huge page (mm/paging.c, `mmu_user_huge_set`), as Linux's
 * HAVE_ARCH_TRANSPARENT_HUGEPAGE on x86-64. */
#define MMU_HUGE 1

/*
 * The kernel's virtual layout, the upper half of the 48-bit address space.
 * Each region has PML4 entries of its own, and every one of the upper
 * half's entries that the kernel uses exists from the boot and is copied
 * into every page directory, so a mapping made below one later is seen by
 * every process (mmu.c). The windows' eight entries, 4 TiB from KVA_HEAP,
 * exist whether a window uses them yet or not, and a window added later
 * goes there. The regions:
 *
 *   0xFFFF800000000000   64 TiB  all physical memory, the direct map, in the
 *                                largest pages the processor has
 *   0xFFFFC00000000000  512 GiB  the heap (mm/kheap.c), the region of its
 *                                PML4 entry, of which the boot gives the
 *                                heap an eighth of memory, 256 MiB at the
 *                                least, and makes the page tables of that
 *                                part; grown a frame at a time
 *   0xFFFFC08000000000  128 MiB  MMIO, a controller's BAR mapped wherever
 *                                it is
 *   0xFFFFC18000000000   64 MiB  the boot modules
 *   0xFFFFC20000000000  512 MiB  the page-cache window (mm/pagecache.h), at
 *                                most
 *   0xFFFFFFFF80000000    2 GiB  the kernel image, at its physical address
 *                                plus this base (-mcmodel=kernel), in 2 MiB
 *                                pages where a whole one has one use
 */
#define KVA_BASE         0xFFFF800000000000UL
#define KVA_DIRECT       0xFFFF800000000000UL
#define KVA_DIRECT_SIZE  0x0000400000000000UL
#define KVA_HEAP         0xFFFFC00000000000UL
#define KVA_HEAP_SIZE    0x0000008000000000UL
#define KVA_MMIO         0xFFFFC08000000000UL
#define KVA_MMIO_SIZE    0x08000000UL
#define KVA_MODULES      0xFFFFC18000000000UL
#define KVA_MODULES_SIZE 0x04000000UL
#define KVA_PCWIN        0xFFFFC20000000000UL
#define KVA_IMAGE        0xFFFFFFFF80000000UL

/* Physical memory from the kernel (arch.h): an address of the direct map,
 * and back from one of the direct map or of the image (mmu.c). Every frame
 * has one, so a frame is reached there and never through a temporary
 * mapping (`kmap_temp`, mm/paging.c). */
#define ARCH_DIRECT_MAP_ALL 1
#define phys_to_virt(p)     ((void *)(KVA_DIRECT + (uintptr_t)(p)))
#define virt_to_phys(v)     mmu_virt_to_phys(v)
phys_addr_t mmu_virt_to_phys(const volatile void *v);

/* A device's register at the kernel address `a` (map_mmio's): a read or a
 * write of 8, 16 or 32 bits through a volatile pointer. The page is mapped
 * uncached, and the processor keeps uncached accesses in program order, so
 * none needs a barrier (Intel SDM Vol. 3A, "Methods of Caching Available"). */
#define mmio_read8(a)      (*(const volatile uint8_t *)(uintptr_t)(a))
#define mmio_read16(a)     (*(const volatile uint16_t *)(uintptr_t)(a))
#define mmio_read32(a)     (*(const volatile uint32_t *)(uintptr_t)(a))
#define mmio_write8(a, v)  ((void)(*(volatile uint8_t *)(uintptr_t)(a) = (uint8_t)(v)))
#define mmio_write16(a, v) ((void)(*(volatile uint16_t *)(uintptr_t)(a) = (uint16_t)(v)))
#define mmio_write32(a, v) ((void)(*(volatile uint32_t *)(uintptr_t)(a) = (uint32_t)(v)))

/* The page fault's vector, and what its error code says (Intel SDM Vol.
 * 3A, 4.7): a write, and an access from user mode. */
#define PAGE_FAULT_VECTOR 14
#define FAULT_WRITE(p)    (((p)->error_code & 0x2u) != 0)
#define FAULT_USER(p)     (((p)->error_code & 0x4u) != 0)
/* An instruction fetch, which the error code reports where NX is on. */
#define FAULT_EXEC(p)     (((p)->error_code & 0x10u) != 0)
/* A data access that the page's protection key and PKRU refused. */
#define FAULT_PK(p)       (((p)->error_code & 0x20u) != 0)

/* `rep movsq` and `rep stosq` move the words of k_memcpy and k_memset. */
#define ARCH_STRING_WORDS 1

/* User space: from 64 KiB, below which a null pointer's neighbours fault,
 * to the end of the lower half of the 48-bit address space, less its last
 * page, which `sysret` must never return into (mmu.c). */
#define USER_ADDR_MIN 0x0000000000010000UL
#define USER_ADDR_MAX 0x00007FFFFFFFF000UL

/* A new image's layout: a position-independent program's base, the top
 * page of its stack, and the address below which a mapping without a hint
 * goes, above the heap, as Linux's mmap_base places it. */
#define ELF_ET_DYN_BASE 0x0000555555554000UL
#define USER_STACK_BASE 0x00007FFFFFFFE000UL
#define USER_MMAP_BASE  0x00007F0000000000UL

/* The bounds of the offsets a new image's layout moves by when addresses
 * are randomized (`exec_layout`), each a power of two, in pages but for the
 * last, as Linux x86-64 draws them: the stack's top down by less than
 * 16 GiB, the mmap base down and a position-independent program up by less
 * than 1 TiB each, the heap's start up by less than 32 MiB, and the entry
 * stack pointer down by less than 8 KiB. */
#define ASLR_STACK_PAGES 0x00400000UL
#define ASLR_MMAP_PAGES  0x10000000UL
#define ASLR_BRK_PAGES   0x00002000UL
#define ASLR_SP_BYTES    8192UL

#define ELF_CLASS   2u          /* ELFCLASS64 */
#define ELF_MACHINE 62u         /* EM_X86_64 */
#define AUDIT_ARCH  0xC000003Eu /* AUDIT_ARCH_X86_64 */
#define ARCH_NAME   "x86_64"

/*
 * An i386 program's address space, an ELFCLASS32 image of EM_386 that the
 * loader takes beside the native class, as Linux lays out a compat task's:
 * it ends at IA32_TASK_SIZE, which is its stack's top; a mapping without a
 * hint goes below IA32_MMAP_BASE, 128 MiB below that, Linux's least gap for
 * the stack; a position-independent program linked at 0 goes at
 * IA32_ET_DYN_BASE. Randomized, the stack's top goes down by less than
 * 8 MiB and the mmap base down and a program's base up by less than 1 MiB,
 * the bounds of Linux's mmap_rnd_compat_bits and its compat STACK_RND_MASK;
 * the heap and the stack pointer move as a 64-bit program's do.
 */
#define IA32_TASK_SIZE        0xFFFFE000UL
#define IA32_MMAP_BASE        0xF7FFE000UL
#define IA32_ET_DYN_BASE      0x00400000UL
#define IA32_ASLR_STACK_PAGES 0x00000800UL
#define IA32_ASLR_MMAP_PAGES  0x00000100UL

/* The calls seccomp's strict mode allows, by this ABI's numbers: read,
 * write, exit and rt_sigreturn, as Linux's `mode1_syscalls` has them. */
#define SECCOMP_NR_READ      0u
#define SECCOMP_NR_WRITE     1u
#define SECCOMP_NR_EXIT      60u
#define SECCOMP_NR_SIGRETURN 15u

/* The words of x86-64's `user_regs_struct`, which ptrace(2)'s register
 * set and a core file's NT_PRSTATUS note have, and the type of the user
 * and group ids in the core file's NT_PRPSINFO note, Linux's
 * `__kernel_uid_t`. */
#define ARCH_GREGS 27
typedef unsigned int core_uid_t;

/* The system call table's size, one more than Linux x86-64's highest
 * number, 462, which Rach2's own ping at 400 lies below (sysnr.h); and
 * clone's TLS argument and child tid address, which x86-64 orders child
 * tid first. */
#define SYSCALL_TABLE_SIZE 463
#define SC_CLONE_TLS       4
#define SC_CLONE_CTID      3

/* The 8259 pair's sixteen lines arrive on vectors 32 to 47, and a device's
 * messages on 48 to 239, but 128 (x86/vector.h). */
#define IRQ_VECTOR(line) (32 + (line))
#define ISR_DEVICE_FIRST 32
#define ISR_DEVICE_LAST  0xEF

/* The running processor's index in the per-processor table
 * (proc/percpu.h): the `id` of the processor's own record, which GS's base
 * points at in the kernel, at offset 24 (percpu.h). A host test runs as
 * processor 0, or, built with RACH2_HOST_CPU, as the processor its own
 * `host_cpu` names. */
#if defined(RACH2_HOSTTEST) && defined(RACH2_HOST_CPU)
extern unsigned int host_cpu;
#define arch_cpu_id() host_cpu
#elif defined(RACH2_HOSTTEST)
#define arch_cpu_id() 0u
#else
static __inline__ unsigned int arch_cpu_id(void)
{
    unsigned int id;

    __asm__ __volatile__("movl %%gs:24, %0" : "=r"(id));
    return id;
}
#endif

#endif /* _X86_64_CPU_H_ */
