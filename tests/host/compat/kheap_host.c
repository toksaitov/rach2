/*
 * The kernel heap on the host, over the C library's allocator, for a host
 * test of a source that allocates. The allocator is declared here rather than
 * through stdlib.h, since the kernel's headers define the types that header
 * would define again.
 */

#include "mm/kheap.h"

void *malloc(unsigned long n);
void *calloc(unsigned long count, unsigned long size);
void free(void *p);

/* The largest allocation granted, in bytes, or 0 for no limit. A test that
 * sets it stands in for a kernel heap whose free pages lie in runs no longer
 * than that, which is how a heap looks after a boot has moved a gigabyte
 * through the cache: memory is free, but not in one long run. */
unsigned long kheap_host_largest;

/* The calls of `kalloc_pages` that may still succeed before every later one
 * fails, or -1 for no limit. A test that sets it stands in for a heap that
 * runs out part way through a series of allocations. */
long kheap_host_pages_left = -1;

/** Whether `n` bytes exceed `kheap_host_largest`, when it is set. */
static int too_large(unsigned long n)
{
    return kheap_host_largest != 0 && n > kheap_host_largest;
}

/* The call of `kmalloc` or `kzalloc` that fails: 1 for the next one, counted
 * down at each, or 0 for none. A test that raises it by one each time makes
 * every allocation of a series fail once. */
long kheap_host_fail_in;

/* Called at each allocation that fails, when a test sets it: a row that marks
 * the call as the kernel's heap does. */
void (*kheap_host_refusing)(void);

/** Whether an allocation of `n` bytes fails: too large, or its turn. */
static int refused(unsigned long n)
{
    int no = (kheap_host_fail_in > 0 && --kheap_host_fail_in == 0) || too_large(n);

    if (no && kheap_host_refusing) {
        kheap_host_refusing();
    }
    return no;
}

/* The blocks `kmalloc` and `kzalloc` have granted that `kfree` has not
 * taken back: a row that reads it before and after a series of calls sees
 * whether the code under test freed what it allocated. */
long kheap_host_blocks;

/** `malloc`, or NULL for 0 bytes or a size over the limit. */
void *kmalloc(size_t size)
{
    void *p = size && !refused(size) ? malloc(size) : NULL;

    kheap_host_blocks += p != NULL;
    return p;
}

/* Called at each `kzalloc`, before it allocates, when a test sets it: a row
 * that stands in for what another processor does while the code, with no lock
 * held, asks for a block. */
void (*kheap_host_allocating)(void);

/** `calloc`, after `kheap_host_allocating` when it is set, or NULL for 0 bytes
 * or a size over the limit. */
void *kzalloc(size_t size)
{
    void *p;

    if (kheap_host_allocating) {
        kheap_host_allocating();
    }
    p = size && !refused(size) ? calloc(1, size) : NULL;
    kheap_host_blocks += p != NULL;
    return p;
}

/* Called with each block `kfree` is given, before it is freed, when a test
 * sets it: a row that stands in for what another processor does while the
 * code frees a block. */
void (*kheap_host_freeing)(void *p);

/** `free`, after `kheap_host_freeing` when it is set. */
void kfree(void *p)
{
    if (p && kheap_host_freeing) {
        kheap_host_freeing(p);
    }
    kheap_host_blocks -= p != NULL;
    free(p);
}

/** `count` pages from `malloc`, aligned only as `malloc` aligns, with a
 * physical address of 0 stored through `phys` when it is not NULL; NULL for
 * 0 pages, a size over the limit, or a call past `kheap_host_pages_left`. */
void *kalloc_pages(uint32_t count, uintptr_t *phys)
{
    if (phys) {
        *phys = 0;
    }
    if (kheap_host_pages_left == 0) {
        return NULL;
    }
    if (kheap_host_pages_left > 0) {
        kheap_host_pages_left--;
    }
    return count && !too_large(4096ul * count) ? malloc(4096ul * count) : NULL;
}

/** `kalloc_pages`, which logs nothing on the host either. */
void *kalloc_pages_try(uint32_t count, uintptr_t *phys)
{
    return kalloc_pages(count, phys);
}

/** One page from `kalloc_pages`: the host keeps no separate cache region. */
void *kalloc_cache_page(void)
{
    return kalloc_pages(1, 0);
}

/* Called with each run `kfree_pages` is given, before it is freed, when a
 * test sets it, so that a row can check what was given back. */
void (*kheap_host_pages_freeing)(void *p, uint32_t count);

/** `free`, after `kheap_host_pages_freeing` when it is set. */
void kfree_pages(void *p, uint32_t count)
{
    if (p && kheap_host_pages_freeing) {
        kheap_host_pages_freeing(p, count);
    }
    free(p);
}

/* The pages of the heap's region: KHEAP_FLOOR's, unless a test sets another
 * to stand for a heap the boot sized from the memory. */
uint32_t kheap_host_region_pages = KHEAP_FLOOR / 4096u;

/** The pages of the heap's region: `kheap_host_region_pages`. */
uint32_t kheap_region_pages(void)
{
    return kheap_host_region_pages;
}

/** The pages the heap lacks of its share free, which a test sets to stand
 * for a heap that others have filled. */
uint32_t kheap_host_lacks;

uint32_t kheap_lacks(uint32_t share)
{
    (void)share;
    return kheap_host_lacks;
}
