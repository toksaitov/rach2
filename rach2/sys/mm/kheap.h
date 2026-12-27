/*
 * kheap: the kernel heap, which allocates and frees objects of any size.
 *
 * The heap is the region `KVA_HEAP` of the kernel's layout, grown a page
 * at a time by taking a frame from anywhere the map offers and mapping it
 * there, so its pages are contiguous in virtual memory and scattered in
 * physical memory. The region is sized at boot from the memory the frame
 * allocator manages (`kheap_size_for`): an eighth of it, 256 MiB at the
 * least, and at most what the architecture's layout gives the heap,
 * KVA_HEAP_SIZE. On i686 that is up to 888 MiB, less what the boot modules
 * take; on x86-64 it is the 512 GiB of the heap's PML4 entry, and QEMU's
 * machine of 8 GiB has a region of 1020 MiB. The region is the share of memory
 * by which the caches and tables that live in the heap are sized, and no bound
 * of the heap: past it lies the spill, with a page for each frame of memory as
 * far as the layout reaches, which serves what the region has no run for. On
 * x86-64 a request so fails only for want of frames, as on Linux, whose kernel
 * maps all of memory. On i686 the heap's addresses can run out first where
 * the machine has more memory than they reach, as the low memory of Linux's
 * i386 kernel can (ZONE_NORMAL).
 *
 * An object of at most 2048 bytes comes from a page carved into blocks of
 * one size class, 16 to 2048 bytes by doubling, with a free list in each page
 * and a list of pages with room in each class; a larger object takes whole
 * pages. Each processor keeps
 * free blocks of its own, which it takes from the pages and gives back in
 * batches, so that most calls take no lock another processor wants. A
 * class page starts with a 32-byte header, and the first page of a large
 * object starts with a 16-byte header. `kfree` finds the header at the
 * page base of the pointer. Pages from
 * `kalloc_pages` have no header. `kalloc_contig` gives a run whose frames
 * are consecutive too, taken together from the frame allocator.
 * `kalloc_guarded` gives pages with a guard below them, a page of the
 * region that is marked taken and never mapped.
 *
 * The allocator never sleeps: it scans the frame table and the page bitmap
 * with interrupts masked, so it may be called from any context that may
 * allocate at all. A request the heap has no room or no frame for answers
 * NULL with a record, and the caller answers its own caller with ENOMEM or
 * the error its contract names. One it has no run of pages for marks the
 * thread as well (`mem_heap_refused`), whose page fault or system call then
 * waits for the heap with every lock let go and asks again.
 *
 * The top 16 MiB of the region is a reserve of sixteen runs of 256 pages
 * that allocations under 64 pages never enter. A run of 64 pages or more
 * that the rest of the region cannot give, because a cache that takes and
 * returns pages one at a time has scattered its free pages, comes from
 * there, so that a raw batch or a request of the largest size is had
 * beside a full cache. The reserve costs no frame until a run is taken.
 * Half of its runs may be opened to shorter requests, when a thread waits for
 * one that the scattered pages cannot give (`kheap_open_run`).
 */
#ifndef _KHEAP_H_
#define _KHEAP_H_

#include "../lib/kdef.h"
#include "../lib/kint.h"

/* The least region the heap is given, and the grain of its size and of the
 * spill's, a whole number of leaf page tables' spans on i686 and on x86-64. */
#define KHEAP_FLOOR 0x10000000u
#define KHEAP_GRAIN 0x400000u

/**
 * The bytes of the heap's region on a machine whose frame allocator
 * manages `managed` bytes: an eighth of them, rounded down to KHEAP_GRAIN,
 * never less than KHEAP_FLOOR and never more than `most`, the region the
 * architecture's layout has (KVA_HEAP_SIZE).
 */
size_t kheap_size_for(uint64_t managed, uint64_t most);

/**
 * Set up the heap in the first `bytes` of its region, a whole number of
 * KHEAP_GRAIN, making the region's page tables (`premap_kernel_window`),
 * and give it the spill, as many pages as the frame allocator manages
 * (`frame_total_count`) as far as KVA_HEAP_SIZE reaches, whose page tables
 * are made as it is used. The map of the pages is in the region's own first
 * pages, a frame for each 128 MiB of the two, taken now. `init_paging` calls
 * it once, after `mmu_heap_ready`; it panics when a table or a frame of the
 * map cannot be had.
 */
void kheap_init(size_t bytes);

/** The pages of the region `kheap_init` was given, the spill's not among
 * them. */
uint32_t kheap_region_pages(void);

/** The pages of addresses the heap has, the region's and the spill's. */
uint32_t kheap_most_pages(void);

/* The shares of the region the buffer cache, whose buffers are the heap's
 * pages, leaves to the rest: it makes no buffer while less than one page in
 * KHEAP_LOW_SHARE is free, and kswapd then takes buffers back until one in
 * KHEAP_ROOM_SHARE is. */
#define KHEAP_LOW_SHARE  16u
#define KHEAP_ROOM_SHARE 8u

/** The pages the region lacks of one in `share` free, the reserve's not
 * counted as free and the spill's not at all; 0 when it has them. A reading
 * without the heap's lock, from any context. */
uint32_t kheap_lacks(uint32_t share);

/** Whether the heap has refused a request for want of a run of free pages
 * since this was last asked with `clear`, which forgets it: the pages free may
 * be many and none beside another. A reading without the heap's lock, from any
 * context. */
int kheap_refused(int clear);

/**
 * Whether the heap has a run of `count` free pages, once what it keeps for
 * later requests is given back, for a caller that waits for the run it was
 * refused (`mem_heap_refused`): 1 when it has. `*room` is the count of the
 * heap's free pages, wherever they lie, the spill's among them and the
 * reserve's not. Reads the map, as far as the spill was ever used, with the
 * heap's lock held, any context.
 */
int kheap_finds(uint32_t count, uint32_t *room);

/**
 * Open a run of the reserve to requests of any length, for a caller refused a
 * few pages in a row while as many as the run has are free one by one, as a
 * program's end leaves them where the page tables of several were made in turn:
 * 1, or 0 when fewer are free or only half of the reserve is left. A single
 * page is taken there only once none is free below it, and the buffer cache's
 * never. The run is the reserve's again once none of its pages is in use. Any
 * context.
 */
int kheap_open_run(void);

/** Give back what `kmalloc` or `kzalloc` returned; NULL is accepted and
 * ignored. A pointer outside the region, in a page without the header or
 * into the middle of a block, and a block that is free already, is logged
 * and ignored. */
void kfree(void *p);

/* The allocator attribute is for the callers. Inside the allocator's own
   file it is left off: the analyser would take kzalloc's call of kmalloc
   for an allocation, follow kmalloc's body, and report the block it hands
   back as lost. */
#ifdef KHEAP_INSIDE
#define KHEAP_MALLOC
#else
#define KHEAP_MALLOC K_MALLOC(kfree)
#endif

/** `size` bytes aligned to 16, or NULL, which is also the answer to 0;
 * the memory is not zeroed. */
void *kmalloc(size_t size) KHEAP_MALLOC;

/** `size` bytes zeroed, or NULL. */
void *kzalloc(size_t size) KHEAP_MALLOC;

/**
 * `count` pages, virtually contiguous and page-aligned, or NULL. `phys`,
 * when given, receives the physical address of the first page, for a
 * page table the processor reads by that address. Freed with `kfree_pages`.
 */
void *kalloc_pages(uint32_t count, uintptr_t *phys);

/**
 * As `kalloc_pages`, but a refusal is not logged: for a caller that goes
 * on with a smaller size or a buffer of its own, so that a size the heap
 * cannot give at the moment is not an error in the log.
 */
void *kalloc_pages_try(uint32_t count, uintptr_t *phys);

/**
 * `count` pages, virtually contiguous and page-aligned, whose frames are
 * also consecutive, for a structure the processor or a device reads by its
 * physical address across pages, as SVM's permission maps and a legacy
 * virtio device's rings; `phys`, when given, receives the first frame's
 * address. The frames come from `alloc_frames`, so the run does not depend
 * on how scattered the free frames are. `count` is 1 to the region's
 * pages: a megabyte holds a legacy virtio queue of 32768 entries, and a
 * virtio-pci device's payload on i686 takes runs of any length; NULL, with
 * a record, for another count, or when the heap has no room or no run of
 * `count` frames is free. The reserve's runs never serve it. Freed with
 * `kfree_pages`.
 */
void *kalloc_contig(uint32_t count, uintptr_t *phys);

/**
 * One page for the buffer cache, as `kalloc_pages(1, 0)` gives it, or NULL
 * with a record. The cache's pages are taken from the top of the region
 * down and every other allocation from the bottom up, as Linux keeps
 * reclaimable pages apart from the rest: the cache, which holds up to half
 * the region a page at a time and gives its pages back in any order, then
 * leaves holes among its own pages and not among the runs the rest needs,
 * so a pipe's buffer or a socket's ring of 17 pages is still found after
 * the cache has filled. A full region leaves it a page of the spill. Freed
 * with `kfree_pages`.
 */
void *kalloc_cache_page(void);

/** Give back what `kalloc_pages` or `kalloc_cache_page` returned, with the
 * `count` it was given. A pointer outside the region or not on a page is
 * logged and ignored. */
void kfree_pages(void *p, uint32_t count);

/**
 * `count` pages as `kalloc_pages` gives them, with the page below them
 * marked taken and never mapped: a guard, which no other allocation is
 * given, so an access that runs off the low end of the pages faults. A
 * kernel stack comes this way. The guard takes no frame. `count` is 1 to
 * 63, and the pages never come from the reserve. A guarded run of `count`
 * pages given back and waiting to be unmapped is taken first, mapped and
 * holding what its last owner left there. NULL, with a record, for
 * another count, or when the heap has no free run of `count + 1` pages or
 * the frames run out. Freed with `kfree_guarded`.
 */
void *kalloc_guarded(uint32_t count);

/**
 * Give back what `kalloc_guarded` returned, and its guard page with it: the
 * run waits mapped with its guard, as `kfree_pages` leaves a run, for the
 * next guarded run of its length, and the guard comes free when the run is
 * unmapped. Pages with no guard below them are refused with a record and
 * kept, since clearing the page below would free another allocation's page,
 * and so is a run that waits already, a second free of it.
 */
void kfree_guarded(void *p, uint32_t count);

/** Pages the heap holds now, and bytes in use inside them; either pointer
 * may be NULL. */
void kheap_stats(uint32_t *pages, size_t *bytes);

/** The pages among those the heap holds that its shrinker gives back, the
 * kept runs and the runs that wait to be unmapped: Linux's
 * NR_KERNEL_MISC_RECLAIMABLE, which /proc/meminfo counts in KReclaimable
 * and MemAvailable. */
uint32_t kheap_reclaimable(void);

/** One size class of the heap, as /proc/slabinfo reports it. */
struct kheap_class {
    uint32_t size;     /* the bytes of a block */
    uint32_t per_page; /* the blocks a page holds after its header */
    uint32_t live;     /* the blocks in use */
    uint32_t pages;    /* the pages carved into blocks of the class */
};

/** Fill `out` with the counts of class `cls`, the smallest 0; 0, or -1 when
 * there is no such class. */
int kheap_class(uint32_t cls, struct kheap_class *out);

#endif /* _KHEAP_H_ */
