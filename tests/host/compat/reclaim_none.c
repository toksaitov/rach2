/* What filemap.c's reclaim and refault history reach (mm/lru.h, mm/rmap.h),
 * for a host test that runs no reclaim: nothing is remembered, no walk finds
 * an entry, and no page leaves a table. */
#include "../../../rach2/sys/fs/writeback.h"
#include "../../../rach2/sys/mm/lru.h"
#include "../../../rach2/sys/mm/paging.h"
#include "../../../rach2/sys/mm/rmap.h"
#include "../../../rach2/sys/mm/shmem.h"
#include "../../../rach2/sys/mm/vm.h"

/** No frame is on a list: no kind, no mark. */
uint32_t lru_shadow_bits(uintptr_t phys)
{
    (void)phys;
    return 0;
}

/** A name for the file, which nothing reads. */
uint32_t lru_file_key(const void *mnt, uint64_t ino)
{
    (void)mnt;
    return (uint32_t)ino;
}

/** Nothing is remembered. */
void lru_remember(uint32_t a, uint32_t b, uint32_t bits)
{
    (void)a;
    (void)b;
    (void)bits;
}

/** No eviction is remembered, so no page refaults. */
int lru_refault(uint32_t a, uint32_t b, uintptr_t phys)
{
    (void)a;
    (void)b;
    (void)phys;
    return 0;
}

/** No entry maps the frame. */
int rmap_unmap_as(uintptr_t phys,
                  int (*take)(struct mm *mm, uintptr_t va, uintptr_t phys, uint32_t *left,
                              void *arg),
                  void *arg, int *freed)
{
    (void)phys;
    (void)take;
    (void)arg;
    if (freed) {
        *freed = 0;
    }
    return RMAP_UNMAPPED;
}

/** Not reached: no walk calls it. */
int paging_take_disk(struct mm *mm, uintptr_t va, uintptr_t phys, uint32_t *left, void *arg)
{
    (void)mm;
    (void)va;
    (void)phys;
    (void)left;
    (void)arg;
    return RMAP_KEEP;
}

/** One reference, the table's. */
uint32_t paging_frame_refs(uintptr_t phys)
{
    (void)phys;
    return 1;
}

/** No page leaves a table. */
int shmem_take(struct shmem *sh, uint32_t pgoff, uintptr_t phys)
{
    (void)sh;
    (void)pgoff;
    (void)phys;
    return 0;
}

/** No region. */
vma_t *vm_find(vm_space_t *vm, uintptr_t addr)
{
    (void)vm;
    (void)addr;
    return NULL;
}

/** No flusher. */
void writeback_kick_mapped(void)
{}

/** The frame keeps its other references. */
uint32_t frame_unref(uintptr_t phys)
{
    (void)phys;
    return 1;
}

/** The frame keeps its other references, no unmap batch holding any. */
uint32_t paging_unref_left(uintptr_t phys)
{
    (void)phys;
    return 1;
}
