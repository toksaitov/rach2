#ifndef _I686_CPU_H_
#define _I686_CPU_H_

#include "../../lib/kint.h"

/*
 * The i686's part of `arch.h`: a 32-bit x86 processor in protected mode with
 * two-level paging, entered from user mode by `int 0x80` and the interrupts.
 */

/*
 * The registers the common entry (isr_handler.s) saves, in the order it
 * pushes them: the segment registers, `pushal`'s eight, the vector and the
 * error code it pushed, and the processor's own frame. `esp` is the one
 * `pushal` saw and is not restored; `user_esp` and `user_ss` are present
 * only on an entry from user mode.
 */
struct isr_params {
    uint32_t gs, fs, es, ds;
    uint32_t edi, esi, ebp, esp, ebx, edx, ecx, eax;
    uint32_t vector;
    uint32_t error_code;
    uint32_t eip, cs, eflags, user_esp, user_ss;
};

typedef struct isr_params isr_params_t;
typedef uint32_t phys_addr_t;

/*
 * The process record's register block. Only `esp` is used: the kernel stack
 * pointer `switch_context` saved when the process last switched away, or the
 * one built for its first switch (context.c). The other fields are read by
 * nothing; they keep `esp` at the offset switch.s reads.
 */
struct cpu_regs {
    uint32_t edi;
    uint32_t esi;
    uint32_t ebp;
    uint32_t esp_dummy;
    uint32_t ebx;
    uint32_t edx;
    uint32_t ecx;
    uint32_t eax;
    uint32_t eip;
    uint32_t eflags;
    uint32_t esp; /* Kernel stack pointer for switch_context */
};

typedef struct cpu_regs cpu_regs_t;

/* Linux i386's system call convention: the number in EAX, the arguments in
 * EBX, ECX, EDX, ESI, EDI and EBP, the result in EAX. */
#define SC_NR(p)       ((p)->eax)
#define SC_RET(p)      ((p)->eax)
#define SC_ARG(p, n)   SC_ARG_N(p, n)
#define SC_ARG_N(p, n) SC_ARG_##n(p)
#define SC_ARG_0(p)    ((unsigned long)(p)->ebx)
#define SC_ARG_1(p)    ((unsigned long)(p)->ecx)
#define SC_ARG_2(p)    ((unsigned long)(p)->edx)
#define SC_ARG_3(p)    ((unsigned long)(p)->esi)
#define SC_ARG_4(p)    ((unsigned long)(p)->edi)
#define SC_ARG_5(p)    ((unsigned long)(p)->ebp)

/* The length of the instruction a system call is made by, `int $0x80`'s two
 * bytes, which a restart rewinds the return address over. */
#define SYSCALL_INSN_LEN 2u

/* restart_syscall's number, i386's 0. */
#define SC_RESTART_NR(p) 0u

#define FRAME_PC(p)      ((p)->eip)
#define FRAME_SP(p)      ((p)->user_esp)
#define FRAME_USER(p)    (((p)->cs & 3u) == 3u)
/* Whether the frame is a system call's entry, by `int $0x80`. */
#define FRAME_SYSCALL(p) ((p)->vector == 0x80u)
/* The frame pointer at the trap; the kernel is built with frame pointers. */
#define FRAME_FP(p)      ((p)->ebp)

/* Resume the frame with interrupts off: clear IF in its saved flags. */
#define FRAME_IRQ_OFF(p) ((p)->eflags &= ~0x200u)
/* Whether the frame was taken with interrupts on: IF in its saved flags. */
#define FRAME_IRQ_ON(p)  (((p)->eflags & 0x200u) != 0)

#define PAGE_SHIFT 12
#define PAGE_SIZE  0x1000

/* A kernel stack: twice Linux's 8 KiB (THREAD_SIZE,
 * arch/x86/include/asm/page_32_types.h), which has a stack of its own for
 * interrupts; the frames are half as wide as x86-64's, and the heap has less
 * than a gigabyte of addresses. loader.s reserves the boot stack by its own
 * copy of the size. */
#define KERNEL_STACK_SIZE 0x4000

/*
 * Two-level paging without PAE: a directory of 1024 entries, each naming a
 * table of 1024 page entries (arch/i686/mmu.c). An entry's bits are the
 * processor's (Intel SDM Vol. 3A, 4.3) and two the processor ignores, which
 * the kernel keeps its own marks in.
 */
typedef uint32_t pte_t;
#define MMU_TABLE_ENTRIES 1024u
#define PTE_P             0x001u /* present */
#define PTE_W             0x002u /* writable */
#define PTE_U             0x004u /* reachable from user mode */
#define PTE_NOCACHE       0x018u /* write-through, cache-disabled: PWT and PCD */
#define PTE_WC            0x008u /* PWT alone: PAT entry 1 (arch/x86/pat.c) */
#define PTE_ACCESSED      0x020u /* reached since the bit was cleared */
#define PTE_DIRTY         0x040u /* written since the bit was cleared */
/* Bit 9: a page shared copy-on-write. Present, user, read-only and PTE_COW
 * means "shared, copy on the next write"; the fault handler tells a
 * copy-on-write write from a write to a read-only region by this bit. */
#define PTE_COW           0x200u
/* Bit 10: a resident page of a PROT_NONE region. The entry keeps its frame
 * and the page its contents, but the present and user bits are clear, so
 * any access faults, the kernel's too; fork and teardown own it as a user
 * page by this bit, and mprotect makes it present again. With the user bit
 * and no present bit it marks an entry an unmap is taking away
 * (mm/paging.h, PTE_PROTNONE and PTE_GOING). */
#define PTE_NONE          0x400u
/* Bit 11: a page of anonymous memory that a read brought in zeroed. While
 * PTE_DIRTY is clear beside it nothing has stored into the page, and it is
 * what Linux maps its zero page for: the memory policy calls and
 * /proc/PID/numa_maps leave it out as Linux leaves that page out. */
#define PTE_ZEROFILL      0x800u
/* Without PAE an entry has no bit that forbids instruction fetches: every
 * page an i686 maps is executable. */
#define PTE_NOEXEC        0u
/* Nor a protection key, which only 64-bit paging has. */
#define PTE_PKEY          0u
#define PTE_PKEY_SHIFT    0
#define PTE_FLAGS         0xFFFu
#define PTE_ADDR(e)       ((e) & ~(pte_t)PTE_FLAGS)

/* Top of the identity-mapped physical window (64 MiB): the kernel image,
 * the boot data, the page tables the boot carves and the DMA buffers that a
 * device is given a physical address of live below it, where the virtual
 * address equals the physical one. Nothing above it is reached through its
 * physical address; a frame there is mapped into the kernel's layout first,
 * and the modules and the page tables made later are reached that way. */
#define HARD_MEMORY_LIMIT 0x4000000

/* The identity window both ways (arch.h): a physical address below
 * HARD_MEMORY_LIMIT is its own kernel address, and so is the kernel image's,
 * which lies there too. */
#define phys_to_virt(p) ((void *)(uintptr_t)(p))
#define virt_to_phys(v) ((phys_addr_t)(uintptr_t)(v))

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

/*
 * The kernel's virtual layout above user space, in the gigabyte from
 * `USER_ADDR_MAX`. Every page table for it exists at boot and is shared by
 * every page directory, so a mapping made in it after the first fork is
 * seen by every process. The regions, of which the boot sizes the first
 * three (`mmu_layout`), so that the heap has what no other region needs:
 *
 *   0xC0000000  888 MiB  the heap (mm/kheap.c), grown a frame at a time, less
 *                        the two below; Linux's i386 kernel has 896 MiB for
 *                        its own (MAXMEM, asm/pgtable_32_areas.h), its image
 *                        and its page structures among them
 *   KVA_MODULES          the boot modules, mapped wherever the loader put
 *                        them, as large as they are and 64 MiB at the most:
 *                        up to the MMIO region, or to the window
 *   0xF3800000   64 MiB  the page-cache window (mm/pagecache.h), only under
 *                        `rach2.fswindow`, which reads a module through it
 *   0xF7800000  128 MiB  MMIO, a controller's BAR mapped wherever it is
 *   0xFF800000    4 MiB  temporary mappings, one page each, for the paths
 *                        that touch a user frame by its physical address
 *   0xFFC00000    4 MiB  never mapped, so that a small negative offset from
 *                        a NULL pointer faults
 */
#define KVA_BASE         0xC0000000u
#define KVA_HEAP         0xC0000000u
#define KVA_HEAP_SIZE    (kva_modules - KVA_HEAP)
#define KVA_PCWIN        0xF3800000u
#define KVA_PCWIN_SIZE   kva_pcwin_size
#define KVA_MMIO         0xF7800000u
#define KVA_MMIO_SIZE    0x08000000u
/* Whether a window of the MMIO region maps its aligned spans of a leaf
 * table's reach with one large page each (mm/paging.c): not here, since
 * the kernel turns no PSE on and each directory copies the kernel's
 * directory entries when it is made, so an entry changed later would not
 * reach the directories made before. */
#define KVA_MMIO_LARGE   0
/* Whether a user directory entry may map a huge page of anonymous memory:
 * not with 32-bit paging, as Linux has no transparent huge pages on i386
 * without PAE (HAVE_ARCH_TRANSPARENT_HUGEPAGE needs X86_64 or X86_PAE). */
#define MMU_HUGE         0
#define KVA_TEMP         0xFF800000u
/* Policy: the region's 4 MiB of temporary mappings, one page each: the
 * pools `kmap_temp` and `kmap_hold` give out, the second three slots of four,
 * and last a slot for each of NR_CPUS processors (`kmap_cpu`). */
#define KVA_TEMP_SLOTS   1024u
#define KVA_MODULES      kva_modules
#define KVA_MODULES_SIZE 0x04000000u
/* The module region's base, at which the heap's addresses end, and the
 * window's bytes, 64 MiB or 0: set once, by `mmu_layout` (mmu.c), before the
 * heap starts. */
extern uintptr_t kva_modules;
extern uintptr_t kva_pcwin_size;

/* The page fault's vector, and what its error code says (Intel SDM Vol.
 * 3A, 4.7): a write, and an access from user mode. */
#define PAGE_FAULT_VECTOR 14
#define FAULT_WRITE(p)    (((p)->error_code & 0x2u) != 0)
#define FAULT_USER(p)     (((p)->error_code & 0x4u) != 0)
/* No fetch is told apart without PAE's NX, and no page refuses one. */
#define FAULT_EXEC(p)     ((void)(p), 0)
/* Nor a refusal by a protection key. */
#define FAULT_PK(p)       ((void)(p), 0)

/* `rep movs` and `rep stos` move the words of k_memcpy and k_memset. */
#define ARCH_STRING_WORDS 1

/* User space: from 64 MiB, below which the kernel's identity window lies,
 * to 3 GiB, where the kernel's own layout begins. */
#define USER_ADDR_MIN 0x04000000UL
#define USER_ADDR_MAX 0xC0000000UL

/* A new image's layout: a position-independent program's base, the top
 * page of its stack, and the address below which a mapping without a hint
 * goes, above the heap, as Linux's mmap_base places it. */
#define ELF_ET_DYN_BASE 0x08000000UL
#define USER_STACK_BASE 0xBFFFF000UL
#define USER_MMAP_BASE  0xB0000000UL

/* The bounds of the offsets a new image's layout moves by when addresses
 * are randomized (`exec_layout`): 0, since i686's 3 GiB of user space is
 * kept whole for the heap and the mappings, and every image is at fixed
 * addresses. */
#define ASLR_STACK_PAGES 0UL
#define ASLR_MMAP_PAGES  0UL
#define ASLR_BRK_PAGES   0UL
#define ASLR_SP_BYTES    0UL

#define ELF_CLASS   1u          /* ELFCLASS32 */
#define ELF_MACHINE 3u          /* EM_386 */
#define AUDIT_ARCH  0x40000003u /* AUDIT_ARCH_I386 */
#define ARCH_NAME   "i686"

/* The calls seccomp's strict mode allows, by this ABI's numbers: read,
 * write, exit and sigreturn, as Linux's `mode1_syscalls` has them. */
#define SECCOMP_NR_READ      3u
#define SECCOMP_NR_WRITE     4u
#define SECCOMP_NR_EXIT      1u
#define SECCOMP_NR_SIGRETURN 119u

/* The words of i386's `user_regs_struct`, which ptrace(2)'s register
 * set and a core file's NT_PRSTATUS note have, and the type of the user
 * and group ids in the core file's NT_PRPSINFO note, Linux's
 * `__kernel_uid_t`. */
#define ARCH_GREGS 17
typedef unsigned short core_uid_t;

/* The system call table's size, one more than Linux i386's highest number,
 * 462; and clone's TLS argument and child tid address, which i386 orders
 * TLS first, as Linux's CLONE_BACKWARDS has them. */
#define SYSCALL_TABLE_SIZE 463
#define SC_CLONE_TLS       3
#define SC_CLONE_CTID      4

/* The 8259 pair's sixteen lines arrive on vectors 32 to 47, and a device's
 * messages on 48 to 239, but 128 (x86/vector.h). */
#define IRQ_VECTOR(line) (32 + (line))
#define ISR_DEVICE_FIRST 32
#define ISR_DEVICE_LAST  0xEF

/* The running processor's index in the per-processor table
 * (proc/percpu.h): the first word of the processor's own segment, which the
 * loader puts in %fs before the first C code and every entry to the kernel
 * loads again (gdt.h). A host test runs as processor 0, or, built with
 * RACH2_HOST_CPU, as the processor its own `host_cpu` names. */
#if defined(RACH2_HOSTTEST) && defined(RACH2_HOST_CPU)
extern unsigned int host_cpu;
#define arch_cpu_id() host_cpu
#elif defined(RACH2_HOSTTEST)
#define arch_cpu_id() 0u
#else
static __inline__ unsigned int arch_cpu_id(void)
{
    unsigned int id;

    __asm__ __volatile__("movl %%fs:0, %0" : "=r"(id));
    return id;
}
#endif

#endif /* _I686_CPU_H_ */
