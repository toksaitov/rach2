/* What filemap.c's reclaim and refault history reach (mm/lru.h, mm/rmap.h),
 * for a host test that runs no reclaim: nothing is remembered, no walk finds
 * an entry, and no page leaves a table. The weak ones are those that a test
 * with rows of reclaim gives models of its own (filemap_hosttest.c). */
#include "../../../rach2/sys/fs/writeback.h"
#include "../../../rach2/sys/mm/filecache.h"
#include "../../../rach2/sys/mm/lru.h"
#include "../../../rach2/sys/mm/paging.h"
#include "../../../rach2/sys/mm/pressure.h"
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
__attribute__((weak)) void lru_remember(uint32_t a, uint32_t b, uint32_t bits)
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

/** Nor does a page of a run. */
void lru_refault_run(uint32_t a, uint32_t first, uint32_t which, const uintptr_t *phys)
{
    (void)a;
    (void)first;
    (void)which;
    (void)phys;
}

/** No count of the frames that files hold is kept. */
__attribute__((weak)) void lru_file_hold(uintptr_t phys, uint32_t holder)
{
    (void)phys;
    (void)holder;
}

/** Nor of those they let go. */
__attribute__((weak)) void lru_file_drop(uintptr_t phys, uint32_t holder)
{
    (void)phys;
    (void)holder;
}

/** The cache keeps no frame. */
__attribute__((weak)) int filecache_holds(const struct vfs_mount *mnt, uint64_t ino, uint32_t pgoff,
                                          uintptr_t phys)
{
    (void)mnt;
    (void)ino;
    (void)pgoff;
    (void)phys;
    return 0;
}

/** Nor does it give one back. */
__attribute__((weak)) int filecache_give(const struct vfs_mount *mnt, uint64_t ino, uint32_t pgoff,
                                         uintptr_t phys)
{
    (void)mnt;
    (void)ino;
    (void)pgoff;
    (void)phys;
    return 0;
}

/** No eviction is remembered, so none is recent. */
int lru_refault_workingset(uint32_t a, uint32_t b)
{
    (void)a;
    (void)b;
    return 0;
}

/** Reclaim has pages left. */
int mem_reclaim_tiny(void)
{
    return 0;
}

/** Reclaim never finds a lock held, so that no pass rests for it. */
__attribute__((weak)) void mem_reclaim_turn(void)
{}

/** Nobody waits for the pages that reclaim passed over. */
__attribute__((weak)) void mem_reclaim_busy(void)
{}

/** 0: no group's limit refuses a page here. */
__attribute__((weak)) int mem_limit_room(void)
{
    return 0;
}

/** No thread reclaims for a memory group. */
__attribute__((weak)) int mem_reclaim_group(void)
{
    return 0;
}

/** No entry maps the frame. */
int rmap_unmap(uintptr_t phys, int *freed)
{
    (void)phys;
    if (freed) {
        *freed = 0;
    }
    return RMAP_UNMAPPED;
}

/** No entry maps the frame. */
__attribute__((weak)) int rmap_unmap_as(uintptr_t phys,
                                        int (*take)(struct mm *mm, uintptr_t va, uintptr_t phys,
                                                    uint32_t *left, void *arg),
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
__attribute__((weak)) uint32_t paging_frame_refs(uintptr_t phys)
{
    (void)phys;
    return 1;
}

/** No page leaves a table. */
__attribute__((weak)) int shmem_take(struct shmem *sh, uint32_t pgoff, uintptr_t phys,
                                     int (*may)(void *arg, uint32_t pgoff, uintptr_t phys),
                                     void *arg)
{
    (void)sh;
    (void)pgoff;
    (void)phys;
    (void)may;
    (void)arg;
    return 0;
}

/** A table's walk finds no page. */
__attribute__((weak)) uintptr_t shmem_next(struct shmem *sh, uint32_t *pgoff, uint32_t *looks)
{
    (void)sh;
    (void)pgoff;
    (void)looks;
    return 0;
}

/** No entry maps the frame. */
__attribute__((weak)) int rmap_mapped(uintptr_t phys)
{
    (void)phys;
    return 0;
}

/** No list has a page, and none lost its last entry. */
__attribute__((weak)) void lru_counts(struct lru_counts *c)
{
    c->unmapped = 0;
}

/** No group's memory is kept from reclaim. */
__attribute__((weak)) int mem_frame_protected(uintptr_t phys)
{
    (void)phys;
    return 0;
}

/** No region. */
__attribute__((weak)) vma_t *vm_find(vm_space_t *vm, uintptr_t addr)
{
    (void)vm;
    (void)addr;
    return NULL;
}

/** No flusher. */
void writeback_kick_mapped(const struct block_device *dev)
{
    (void)dev;
}

/** The frame keeps its other references. */
uint32_t frame_unref(uintptr_t phys)
{
    (void)phys;
    return 1;
}

/** The frame keeps its other references, no unmap batch holding any. */
__attribute__((weak)) uint32_t paging_unref_left(uintptr_t phys)
{
    (void)phys;
    return 1;
}
