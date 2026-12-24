/*
 * An address space: a page directory and the regions it holds. A process
 * points at one; fork makes a copy, and clone with CLONE_VM, which vfork and
 * posix_spawn use, shares it. execve builds a new one while the old one still
 * runs and puts the old one after, so a failed load returns to its caller,
 * and a child that shares its parent's address space leaves the parent's
 * pages in place.
 *
 * It has two counts, as Linux's mm_struct has mm_users and mm_count. `users`
 * counts what runs in it or works on its pages: each thread that has it, an
 * execve that builds it, and a call that reads or writes the pages of another
 * process for the length of the call. The last user's put frees the pages, the
 * page tables, the directory and the regions, and lets go of the program's
 * file. `holds` counts what keeps the record alone: the users, together as
 * one, and each /proc/PID/mem descriptor, whose reads take a user's count only
 * while a user remains, so a descriptor keeps none of the memory of a process
 * that has ended or executed another program. The last hold frees the record.
 *
 * The program's file is kept with it, as Linux keeps mm->exe_file: a
 * description of the file that opens nothing, as an O_PATH open makes one,
 * which /proc/PID/exe reaches wherever a rename or a relocation puts the file
 * and after its name is gone. On the KRFFS root the address space counts
 * among the holders of the file's node, so an unlink or a rename over it
 * leaves the file, without a name, until the last address space that keeps
 * it goes; a relocation moves the description's node with those of the
 * descriptors. The address spaces that keep a file are on one list, which the
 * holder count reads (`mm_exe_holds`), whoever has them: a process, an
 * execve's workspace, or a call that works on another process's pages.
 *
 * What /proc reports of the image is kept with it too: the path the exec found
 * the program at, which /proc/PID/exe reads where the file has no present path
 * to give; where on the stack its arguments and its environment are, which
 * /proc/PID/cmdline and environ read; and the auxiliary vector it was given,
 * which /proc/PID/auxv reads. So is the dumpable flag of prctl(2), as Linux
 * keeps it with the address space: every thread that shares the space has the
 * one flag. So is the image's ABI, an i386 program's on the x86-64 kernel,
 * which Linux keeps as the thread flag TIF_ADDR32 that every thread of the
 * image has.
 */
#ifndef _MM_H_
#define _MM_H_

#include "../lib/kint.h"
#include "../lib/spinlock.h"
#include "../proc/mutex.h"
#include "vm.h"

struct page_dir;
struct open_file;
struct vfs_mount;
struct vfs_ref;
struct cow_copy;

/* The words of an auxiliary vector an address space keeps: two for each of
 * the UIMAGE_AUXV entries an image is given (proc/uimage.h), which
 * syscall_proc.c checks. */
#define MM_AUXV_WORDS 48

/* The kinds of a resident page, Linux's MM_ANONPAGES, MM_FILEPAGES and
 * MM_SHMEMPAGES, which /proc/PID/status reports as RssAnon, RssFile and
 * RssShmem. A page is anonymous in a private region that maps no file, and
 * in one that does when its frame is a private copy; else it is the file's,
 * shared memory's when the file is in memory (a tmpfs file, a memfd, shared
 * anonymous memory) and a file page otherwise, device memory among them
 * (paging.c, `rss_kind`). */
#define MM_RSS_ANON  0
#define MM_RSS_FILE  1
#define MM_RSS_SHMEM 2
#define MM_RSS_KINDS 3

/* What `oom_victim` of a space says. */
#define MM_OOM_VICTIM 1u
#define MM_OOM_ENDED  2u

struct mm {
    /* Two counts (refcount.h), as Linux's mm_users and mm_count: the
     * threads and the readers that use the space's memory (`mm_get`), and
     * the holders of the record alone (`mm_hold`), of which the users
     * together are one. */
    volatile unsigned int users;
    volatile unsigned int holds;
    /* The regions' lock, as Linux's mmap_lock: held to read by a fault, a
     * copy, a pin and a walk of the regions, and to write by every change
     * of the regions (`mmap_read_lock`, `mmap_write_lock`). */
    struct rwsem mmap_lock;
    /* The page-table lock, as Linux's page_table_lock: held, with interrupts
     * off, by a holder of `mmap_lock` to read that changes an entry, over the
     * second phase of the change (`mm_ptl_lock`). */
    struct spinlock ptl;
    /* Pending COW copies, each held on its faulting thread's stack with
     * interrupts off. cow_lock covers the list; ptl covers their results. */
    struct spinlock cow_lock;
    struct cow_copy *cow_pending;
    /* Changed under the page-table lock (`paging_zap_note`) by a walk that
     * takes the pages of a device object or the end of a truncated file
     * away, or a file's write access for its write-back, before it changes
     * an entry: a fault that let the regions' lock go across a file's or a
     * device's operation maps nothing if it moved meanwhile, and a fault
     * that maps a device's page or makes a shared page writable reads it
     * again under the page-table lock. */
    uint32_t zaps;
    /* The present entries reclaim took whose flush it left to its batch
     * (`struct unmap_batch`, paging.h), and how many of them a flush of the
     * whole space has answered since, both under the page-table lock. While
     * the two differ, a processor may still read, and write, a page through
     * a translation whose entry is gone, and a change of the space's entries
     * flushes it whole (`batch_late`), as Linux's tlb_flush_batched has
     * flush_tlb_batched_pending do. */
    uint32_t late, late_flushed;
    /* What `late` was once it had counted the last take that left an entry
     * empty, a page of zeros': past `late_flushed`, a fault that fills an
     * empty entry flushes its page first (`fill_due`). */
    uint32_t late_empty;
    /* The changes of present pages under way and finished that holders of
     * `mmap_lock` to read make, a copy-on-write break and a truncation's
     * cut, each counted from before its notice to after its entry
     * (`mmn_change_begin`), as Linux's mmu_invalidate_in_progress and
     * mmu_invalidate_seq. A change made under the write lock, such as
     * munmap's, mprotect's or fork's, is not counted. A driver that reads
     * entries reads `changes` first, holds the lock to
     * read from its read of the entry to its map, which keeps those out,
     * and maps what it read only while `changing` is 0 and `changes` has
     * not moved (KVM's fault, tdp.c). */
    volatile uint32_t changing;
    volatile uint32_t changes;
    /* The walk of `paging_zap_where` that last changed the space, so that a
     * walk changes a space its threads share once (`struct space_walk`). */
    uint32_t zap_walk;
    /* The last count of a segment's attachments that visited this space. */
    uint32_t shm_walk;
    struct page_dir *dir; /* NULL once the last user has gone */
    uintptr_t space_root; /* the directory's physical address; 0 with `dir` */
    vm_space_t vm;
    struct open_file *exe_file;    /* the program's file; NULL for none */
    struct open_file *interp_file; /* the ELF interpreter; NULL for none */
    struct mm *exe_next;           /* the next on the list of those with one */
    struct mm *put_next;           /* the next that kmmput is to end (`mm_put_async`) */
    /* The path the exec found the program at, from the heap; NULL for none. */
    char *exe;
    /* The dynamic linker the program names, from the heap; NULL for none. */
    char *interp;
    uintptr_t arg_start;
    uintptr_t arg_end;
    uintptr_t env_start;
    uintptr_t env_end;
    /* The program's code and data bounds (elf.h's elf_image_t), its first
     * break and the entry stack pointer, as Linux's mm_struct keeps them
     * for /proc/PID/stat; 0 before an exec. */
    uintptr_t start_code, end_code, start_data, end_data;
    uintptr_t start_brk, start_stack;
    /* The auxiliary vector as the image's stack has it: in words of a
     * pointer's width, or for an i386 image (`compat`) in 4-byte words
     * packed from the start of the array, as Linux's saved_auxv keeps a
     * compat task's. */
    unsigned long auxv[MM_AUXV_WORDS];
    /* Whether the image is an i386 program the x86-64 kernel runs: its
     * address space ends at IA32_TASK_SIZE, its threads run 32-bit code,
     * and its core file is ELFCLASS32; 0 for a native image and on i686,
     * whose programs are native. A fork's copy takes it. */
    uint32_t compat;
    /* The address of the vDSO's image in the address space, AT_SYSINFO_EHDR,
     * or 0 for none, from which an i386 signal frame finds the vDSO's
     * sigreturn code (ia32.h). A fork's copy takes it. */
    uintptr_t vdso;
    /* Whether the process running this image may leave a core file, and be
     * traced or have its memory opened through /proc by a caller without
     * privilege: 1 for a new address space and for an image an exec builds,
     * 0 for an image that runs with ids or privilege its caller lacks or
     * that its caller may not read, and once any sharer's effective ids
     * move; PR_SET_DUMPABLE sets it, and fork's copy takes it. */
    uint32_t dumpable;
    /* The membarrier(2) commands the space registered for, as
     * MEMBARRIER_STATE_ bits (proc/membarrier.h); 0 for a new space and
     * for an image an exec builds, and a fork's copy takes them. Changed by
     * an atomic operation alone. */
    volatile unsigned int membarrier;
    /* Whether PR_SET_THP_DISABLE turned huge pages off in the space
     * (thp.h): 0 for a new space; a fork's copy and an exec's new image
     * take it, as Linux's MMF_DISABLE_THP is in MMF_INIT_MASK. */
    uint32_t thp_disable;
    /* khugepaged's place in the space (thp.c): the number of its last
     * pass that finished the space, and the address it goes on from. */
    uint32_t thp_pass;
    uintptr_t thp_next;
    /* The number of the last shrink of underused huge pages that visited
     * the space (paging.c, `huge_shrink_underused`), so that each visits it
     * once however many of its threads the process list holds. */
    uint32_t thp_shrink;
    /* The ranges drivers registered to hear of changes to the pages
     * (notify.h), among them those of the pins charged to the address
     * space (pin.h); a fork's copy has none. */
    struct mmn_range *notify;
    /* The pages pinned for devices and charged here, VmPin of
     * /proc/PID/status, which RLIMIT_MEMLOCK bounds apart from the locked
     * regions' VmLck, as Linux's pinned_vm; changed by one atomic step
     * (pin.c). */
    volatile uintptr_t pinned;
    /* The x86-64's local descriptor table, which modify_ldt makes and every
     * thread of the space loads (arch/x86_64/ldt.c), from the heap; NULL
     * for none, and always on i686. A fork's copy has a copy of it
     * (`arch_mm_copy`), and the last user's put frees it
     * (`arch_mm_release`). `ldt_lock` covers its making and its entries,
     * as Linux's ldt_usr_sem, and is taken after the regions' lock, with no
     * user copy under it. The pointer, set once, is read without it. */
    struct mutex ldt_lock;
    void *ldt;
    uint32_t ldt_entries; /* the entries up to the highest written */
    /* The present user pages of the page tables, VmRSS, by their kind
     * (MM_RSS_ANON and on), as Linux's rss_stat, which every change of an
     * entry's present bit or of its page's kind keeps (`mm_resident_add`);
     * their sum; and the most there were before any went, as Linux's
     * hiwater_rss. A fork's copy counts its own from none. `rss_lock`
     * covers their writers, which processors faulting in the space at once
     * are, and a reader of the kinds together (`mm_rss_snapshot`); a reader
     * of the sum or the peak reads each word once without it. */
    unsigned long rss[MM_RSS_KINDS];
    unsigned long resident;
    unsigned long resident_peak;
    /* The swap entries of the page tables (swap.h), VmSwap, as Linux's
     * MM_SWAPENTS, kept under `rss_lock` by `mm_swap_add`. */
    unsigned long swapents;
    struct spinlock rss_lock;
    /* The pass of swapoff that last brought this space's pages back
     * (`swap_area_drain`), so that each pass reads each space once. */
    uint32_t swap_pass;
    /* Whether process_mrelease or the choice of a victim has freed the
     * private pages of the space of a dying process (`mem_oom_reap`), as
     * Linux's MMF_OOM_SKIP and MMF_UNSTABLE: no fault backs a page in it
     * again, and a second call has nothing to do and answers 0. 0 in a new
     * space and in a fork's copy. */
    uint32_t reaped;
    /* MM_OOM_VICTIM once every process using this space has been sent SIGKILL
     * by the OOM path, MM_OOM_ENDED once its last user has freed its pages, and
     * 0 before both. */
    volatile unsigned int oom_victim;
    /* Of such a victim's space, on the list of those whose pages a choice
     * waits for (pressure.c), which holds the record (`mm_hold`) until the
     * last user has freed them or a reap has taken them: the next space on
     * it, the id of the memory group the victim was in (`group_of`), and the
     * tick at which a reap first found the regions' lock taken, or 0. */
    struct mm *oom_next;
    int oom_group;
    uint64_t oom_refused;
    /* The reserve's ranking of the spaces that ask for frames (pressure.c,
     * `rank_note`), in its seconds: the last in which a thread of the space
     * was given or refused a frame, the last whose ranking read the space,
     * and the one in which it ranks first, the only one the reserve itself
     * is kept from. Written without a lock; a lost write only shifts the
     * ranking a second. 0 in a new space and in a fork's copy. */
    uint32_t rank_asked;
    uint32_t rank_scored;
    uint32_t rank_first;
    /* The protection keys the space has allocated, bit k for key k, and the
     * key it gives an execute-only mapping, or -1 before it has one, as
     * Linux's pkey_allocation_map and execute_only_pkey (../fpu.h): key 0,
     * the default, alone and -1 in a new space and in an image an exec
     * builds, and a fork's copy takes both. They count only where the
     * keys are on (`fpu_pkeys`). */
    uint32_t pkeys;
    int32_t pkey_exec;
    struct mm *dir_next; /* the next in its chain of the table by directory */
};

/** A new, empty, dumpable address space with one user and one hold; NULL
 * when no directory or record can be had. */
struct mm *mm_new(void);

/** Copy what `from` keeps beside its pages, for /proc and the dumpable flag,
 * into `to`, a copy of its address space that fork made: the program's file,
 * and its ELF interpreter, whose descriptions the two then share, the path
 * when there is room, and the protection keys allocated. */
void mm_copy_info(struct mm *to, const struct mm *from);

/** Keep the heap copy of the path `path` as the path the exec found `mm`'s
 * program at, in place of any it had; none when there is no room. A path
 * without its leading slash, as the debug shell names a program from the
 * root, is given one, since /proc/PID/exe is absolute. */
void mm_set_exe(struct mm *mm, const char *path);

/** Record `path` as the dynamic linker of `mm`'s program, which
 * /proc/PID/maps gives for the linker's segments. */
void mm_set_interp(struct mm *mm, const char *path);

/**
 * Keep the file at `ref` as the program of `mm`, or its ELF interpreter
 * when it already has a program: a
 * description of it that opens nothing (`fs_exe_open`), and `mm` on the list
 * `mm_exe_holds` reads. Nothing may sleep between the resolution that found
 * the node and this call unless the caller holds the node's namespace lock,
 * since until the list has `mm` the node may go. 0, -ETXTBSY for a writer,
 * or -ENOMEM.
 */
int mm_exe_open(struct mm *mm, const struct vfs_ref *ref);

/**
 * Let go of the program's file `mm` keeps, if any. The lock the release needs
 * (`fs_exe_lock`), the KRFFS root's namespace lock for a file of the root, is
 * taken while `mm` is still on the list, and `mm` leaves the list under it,
 * so that no count of the file's holders runs between its leaving and the
 * release, which frees a file that lost its name when no other holder is
 * left. The release, and the wait for the lock, may sleep.
 */
void mm_exe_close(struct mm *mm);

/** Whether an address space keeps the node `node` of `mnt` as its program's
 * file or ELF interpreter: the node the file is at now, which a relocation
 * moves in the description. The KRFFS root counts it as one more holder
 * of the node. */
int mm_exe_holds(const struct vfs_mount *mnt, const void *node);

/** Take a user's count of `mm`, for a caller that runs in it or that found
 * it as the address space of a process that runs in it, with no sleep
 * since. */
void mm_get(struct mm *mm);

/** Take a user's count of `mm` if a user remains, for a holder that is not
 * one: 1 when taken, 0 once the last user's put has freed the pages. */
int mm_get_live(struct mm *mm);

/**
 * Drop a user's count; the last tells the ranges drivers registered and
 * releases the pins charged to the space (`mmn_release`), frees the pages,
 * the page tables, the directory and the regions, lets go of the program's
 * file and releases the files its regions mapped, either of which may
 * sleep, and then drops the users' hold. A caller that still runs on the
 * directory, as a reader of another process's space may, goes to the
 * kernel's with the last count; a thread that gives up its own space goes
 * there before its put (`mm_drop`), since another holder's may be the last.
 * The directory leaves the space, its count and the table of spaces by
 * directory, with the regions' lock held to write, before its pages are
 * freed, so that the walks, which run without the big lock
 * (`free_user_pages`), work on tables nothing else reaches: a holder that is
 * not a user, as reclaim is, reads the directory under that lock and finds
 * none, as after the put. The end takes the big lock itself for a file
 * whose release needs it.
 * Linux's exit_mmap likewise frees the regions with preemption on and the
 * space unreachable (mm/mmap.c:1957-1969).
 */
void mm_put(struct mm *mm);

/**
 * `mm_put` for a caller that cannot wait for the end of a space, since it
 * holds a lock of a file or of another space: the last count leaves that end
 * to the kernel thread kmmput. The end writes back what the space stored in
 * the files it mapped, each under that file's lock. Linux's mmput_async. Does
 * not sleep.
 */
void mm_put_async(struct mm *mm);

/** Drop a reference to the file `f` (`vm_file_put`) for a caller that cannot
 * wait for its release, as a reclaim that met it cannot: when the last ones
 * went meanwhile, kmmput releases it (`vm_file_leave`). Does not sleep. */
void mm_file_put_async(struct vm_file *f);

/** Start kmmput. */
void mm_start(void);

/** Keep the record of `mm`, and nothing of its memory. */
void mm_hold(struct mm *mm);

/** Let go of a hold `mm_hold` took; the last frees the record. */
void mm_unhold(struct mm *mm);

/*
 * The locks of an address space, in the order of rach2/sys/proc/Readme.md:
 * `mmap_lock` after the file locks and before the page-table lock.
 *
 * A thread counts its own holds (`struct process`'s `mmap_holds`), so a
 * hold taken again by a thread that has one, of either kind, only counts,
 * as a fault inside a copy that holds the lock does, and never waits
 * behind a writer that waits for the first hold. Only the first hold of a
 * thread takes the rwsem and only its last gives it back. A thread holds
 * at most two address spaces' locks at once. A write hold wanted by a
 * thread that holds the lock to read is a panic, since it would wait for
 * itself. With no current thread, at boot, the calls do nothing.
 *
 * The holder of the lock alone, to read at a depth of one, may let it go
 * and take it again around a sleep that may wait for a file (`mmap_may_drop`),
 * as Linux's fault drops it around a read of a file; it finds what it
 * looked up again after.
 *
 * Every change of the regions holds the lock to write and is made without
 * the big lock (regions.h), so every reader of the regions holds the lock,
 * to read or, for a walk that changes them, to write. So does every change
 * of entries that takes a present page away or a right from it
 * (`unmap_user_range`, `paging_protect_range`, `paging_move_range`,
 * `paging_fork_copy`), which the big lock does not keep out: no check that
 * a page is present holds once the regions' lock is let go, and the kernel
 * reaches user memory by copies alone that a missing page ends
 * (usercopy.h). Code that maps what it read elsewhere, as KVM's fault does,
 * holds the regions' lock to read and counts on `changing` and `changes` for
 * the page changes made by other holders of it to read (notify.h).
 */

/** Take `mm`'s regions' lock to read, sleeping while a writer holds it or
 * waits for it, unless the thread holds it already. */
void mmap_read_lock(struct mm *mm);

/** `mmap_read_lock` that SIGKILL ends, as Linux's `mmap_read_lock_killable`:
 * 0 once held, or -EINTR with no hold taken. */
int mmap_read_lock_killable(struct mm *mm);

/** Take `mm`'s regions' lock to read if that needs no wait: 1 when held
 * now, as a thread that holds it already always is, or 0. Any context but
 * an interrupt. */
int mmap_read_trylock(struct mm *mm);

/** Take `mm`'s regions' lock to write, sleeping until no other thread holds
 * it; a thread that holds it to write already only counts the hold. */
void mmap_write_lock(struct mm *mm);

/** `mmap_write_lock` of the copy a fork makes, under the lock of the space it
 * copies, as Linux's dup_mmap nests them (`mmap_write_lock_nested`). */
void mmap_write_lock_child(struct mm *mm);

/** `mmap_write_lock` that SIGKILL ends, as Linux's
 * `mmap_write_lock_killable`: 0 once held, or -EINTR with no hold taken. */
int mmap_write_lock_killable(struct mm *mm);

/** Take `mm`'s regions' lock to write if that needs no wait: 1 when held
 * now, as a thread that holds it to write already always is, or 0, as a
 * thread that holds it only to read always gets. */
int mmap_write_trylock(struct mm *mm);

/** Give back one hold of `mm`'s regions' lock, of either kind; the last
 * gives the rwsem back. The caller then lets go of the files a change left
 * (`mm_reap`), once it holds no regions' lock. */
void mmap_unlock(struct mm *mm);

/** Hold `mm`, another thread's address space or the caller's, and take its
 * regions' lock to read, for a walk of its regions from outside it: /proc,
 * a core dump, a pin. The reference keeps the record across the wait. */
void mm_read_begin(struct mm *mm);

/** `mm_read_begin` that SIGKILL ends, for a reader of another process's
 * address space in /proc, as Linux's take it with `mmap_read_lock_killable`:
 * 0 once held, or -EINTR with neither the count nor the lock kept. */
int mm_read_begin_killable(struct mm *mm);

/** End what `mm_read_begin` or `mm_read_begin_killable` began. */
void mm_read_end(struct mm *mm);

/** Whether the calling thread holds `mm`'s regions' lock, to write when
 * `write`, or of either kind. */
int mmap_held(const struct mm *mm, int write);

/** Whether the calling thread may take one more address space's regions'
 * lock: it holds fewer than two. 1 with no current thread. */
int mmap_hold_free(void);

/** Whether the calling thread holds `mm`'s regions' lock to read and once,
 * so that it may let it go around a sleep and take it again. */
int mmap_may_drop(const struct mm *mm);

/** Take `mm`'s page-table lock with interrupts off; the saved flags, for
 * `mm_ptl_unlock`. */
uint32_t mm_ptl_lock(struct mm *mm);

/** Give back the page-table lock `mm_ptl_lock` took. */
void mm_ptl_unlock(struct mm *mm, uint32_t flags);

/** Release the files whose last region went (`vm_file_reap`), each under the
 * big lock but one whose release runs without it (`ends_unlocked`), unless the
 * calling thread holds a regions' lock: a release may unmap a device object's
 * pages from every space (`paging_zap_device`), which takes their locks.
 * Returns once every file whose last put was the calling thread's is released,
 * by another thread that has taken it off the list too, except in a call made
 * inside a release. May sleep. */
void mm_reap(void);

struct process;

/**
 * Give an anonymous identity (`anon` in vm.h, `vm_anon_prepare`) to each
 * private region that meets [start, end) or borders it and has pages of its
 * own: of anonymous memory, a page written anywhere in it; of a file, a
 * private copy of a page (a frame `frame_make_anon` marked); of either, a
 * page in swap, which was written. A call that
 * splits, merges, moves or copies a region, drops pages of the range or
 * takes write from it calls it first, so that `vm_merge` can refuse two
 * regions with pages of their own and a fork tell the regions of files
 * whose pages the child must be given (`paging_fork_copy`), and so does the
 * truncation of a file before it unmaps the private copies
 * (`paging_zap_where`). A call that adds
 * a region passes the range the region will take, so that its neighbours
 * are marked. Linux gives a region its anon_vma at its first private page
 * and keeps it after the page goes, and a split gives both parts the one it
 * has; the store that writes a page here sets its entry's dirty bit with no
 * fault, so the mark is taken while the pages that show it are still mapped
 * and before a split copies it. A page a read brought in zeroed and nothing
 * stored into does not count, as Linux's base-page anonymous fault maps its
 * zero page there. Rach2 has no transparent huge pages; Linux's huge zero
 * page prepares anon_vma on a read too, so its ac can differ for such a
 * region. A region that allows no access, such as the rest of a large
 * reservation whose parts an allocator opens one by one, is looked through
 * once and marked `vacant` when it has none; page tables stay after an
 * unmap, so that such a look may read millions of empty entries. The caller
 * holds the regions' lock as `vm_anon_prepare` asks; one that holds it to
 * read marks no region vacant, since a store by force could come meanwhile.
 */
void mm_note_anon(struct mm *mm, uintptr_t start, uintptr_t end);

/** The address space of `p`, with a user's count that the caller drops
 * (`mm_put`, which may sleep), or NULL when it has none, as a kernel thread
 * and a thread that has ended have none: Linux's get_task_mm. */
struct mm *proc_get_mm(const struct process *p);

/* A walk over the address spaces the processes run in, each once however many
 * threads share it, for a walk that may sleep at one: Linux keeps the spaces
 * themselves on a list for this (`mmlist`, the list of khugepaged's slots).
 * The walk holds the record it stands on and counts as a user of the space it
 * gave last, a count it drops by the walker's choice of `mm_put`, which may
 * sleep, and `mm_put_async`. Every space it has given bears the walk's number
 * in a member of `struct mm`, so that when the record has left the list
 * meanwhile the walk begins at the list's head again and passes over what it
 * has given. */
struct space_walk {
    struct process *at;         /* the record it stands on, or NULL before the first */
    struct mm *mm;              /* the space given last, or NULL */
    size_t member;              /* the offset in `struct mm` of the walk's mark, a uint32_t */
    uint32_t mark;              /* this walk's number, which no space bears yet */
    void (*put)(struct mm *mm); /* drops the count of a space */
};

/** The number after `last` for a walk's mark: never 0, which is a new
 * space's. */
#define SPACE_MARK_NEXT(last) ((last) % 0xFFFFFFFFu + 1u)

/** Begin the walk `w`, whose spaces take the mark `mark` in the member of
 * `struct mm` at the offset `member`, and lets go of each by `put`. */
void space_walk_begin(struct space_walk *w, size_t member, uint32_t mark,
                      void (*put)(struct mm *mm));

/** The next space of the walk, which has a page directory and bears the
 * walk's mark from now on, or NULL at the end. The space given before is let
 * go first. A walk left before its end calls `space_walk_end`. */
struct mm *space_walk_next(struct space_walk *w);

/** Let go of what the walk `w` holds. */
void space_walk_end(struct space_walk *w);

/** The same with a hold of the record alone (`mm_hold`), dropped by
 * `mm_unhold`, for a descriptor that must not keep the memory. */
struct mm *proc_hold_mm(const struct process *p);

/** Whether `p` lets a caller with its ids look into it: 1 when its address
 * space is dumpable (PR_SET_DUMPABLE) or it has none, or 0. */
int proc_dumpable(const struct process *p);

/** Make `mm`, whose user's count is the caller's to give, or NULL the
 * address space of `p`, and return the one it had with its count, which the
 * caller drops. The change is made under the record's lock (`task_lock`);
 * the directory `p` runs on is the caller's to change. */
struct mm *proc_set_mm(struct process *p, struct mm *mm);

/** Take `p`'s address space from it and drop its user's count, once the
 * calling thread, when it is `p`, runs on the kernel's directory. `p` is
 * left with none, as a kernel thread has none, and without the memory policy
 * set_mempolicy gave it. The space's peak resident size becomes the thread
 * group's `maxrss_kb` when it is the largest yet, for `ru_maxrss`: noted by
 * each thread, where Linux's do_exit notes it at the last one's end. */
void mm_drop(struct process *p);

/** The pages of `mm` in memory: the present user pages of its page tables,
 * as `mm_resident_add` has counted them, at no cost of a walk. */
unsigned long mm_resident(const struct mm *mm);

/** Copy the resident pages of `mm` by kind into `pages`, indexed by
 * MM_RSS_ANON and on, which sum to `mm_resident`, as Linux's
 * get_mm_counter reads them: no walk, and no lock but the space's count
 * lock, so that any context may ask while faults run. */
void mm_rss_snapshot(struct mm *mm, unsigned long pages[MM_RSS_KINDS]);

/** The most pages `mm` has had in memory at once, VmHWM and what
 * `ru_maxrss` reports of it. Needs no lock. */
unsigned long mm_resident_peak(const struct mm *mm);

/**
 * Count `change[k]` more present user pages of the kind k, or fewer for a
 * negative count, in the address space whose directory is `dir`. Each
 * writer of a user entry calls it for the present bits it set or cleared
 * and for each page whose kind it changed, once its change has succeeded,
 * so that `getrusage` and /proc read the sizes without walking the tables.
 * Takes the lock of the table of spaces by directory, when `dir` is not
 * the running thread's, and then the space's count lock; both are below
 * every other lock. Any context. Nothing for a directory no address space
 * has. A count that would go below zero stays at zero, and stops the debug
 * kernel (RACH2_RSS_CHECK).
 */
void mm_resident_add(const struct page_dir *dir, const long change[MM_RSS_KINDS]);

/** Count `change` more swap entries, or fewer, in the address space whose
 * directory is `dir`, as `mm_resident_add` counts resident pages: any
 * context, and nothing for a directory no space has. */
void mm_swap_add(const struct page_dir *dir, long change);

/** The swap entries of `mm`, VmSwap. Needs no lock. */
unsigned long mm_swapents(const struct mm *mm);

/**
 * Call `fn` with the address space whose directory is `dir`, under the lock
 * of the table of spaces by directory, which the last user's put takes to
 * take the directory out before it frees the pages and the tables: while
 * `fn` runs, the space, its directory and its tables stay. `fn` runs with
 * interrupts off, must not sleep, and must not count resident pages
 * (`mm_resident_add`), which takes the lock. Returns what `fn` returned, or
 * 0 when no space has `dir`, as during its last put. For the reverse map
 * (rmap.h), whose records name a directory.
 */
int mm_dir_call(const struct page_dir *dir, int (*fn)(struct mm *mm, void *arg), void *arg);

/**
 * A description of the file at `ref` for an address space to keep its
 * program by, one that opens nothing, as an O_PATH open makes: it has a hold
 * of its own on the node and a reference on the mount, so that a volume is
 * not unmounted while a program on it runs, and on a type that keeps a node
 * only while it is open, mounted KRFFS, a pin, so that a rename or an unlink
 * leaves the file to it. NULL when the heap has no room or the pin fails.
 * The file system's part, in syscall_fs.c.
 */
struct open_file *fs_exe_open(const struct vfs_ref *ref);

/**
 * Take the lock the release of `ofd`, an address space's description of its
 * program's file, needs, before the address space leaves the list
 * `mm_exe_holds` reads, and return the mount locked: for a file of the KRFFS
 * root, the root's namespace lock; for a file of another type, no lock, and
 * NULL. May sleep, so the caller holds no namespace lock. In syscall_fs.c.
 */
struct vfs_mount *fs_exe_lock(const struct open_file *ofd);

/**
 * Let go of `ofd` once its address space is off the list `mm_exe_holds`
 * reads, with `locked` held as `fs_exe_lock` returned it: a file of the
 * KRFFS root that lost its name is freed when nothing else holds it, the
 * lock is given back, and the description's last reference closes it. May
 * sleep. In syscall_fs.c.
 */
void fs_exe_close(struct open_file *ofd, struct vfs_mount *locked);

#endif /* _MM_H_ */
