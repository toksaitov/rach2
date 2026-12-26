/**
 * Host test of the regions of an address space, mm/vm.c, run under the
 * sanitizers.
 *
 * host-deps: rach2/sys/mm/vm.c
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/atomic_host.c
 *
 * The rows check an insert, which fails for an empty, unaligned or
 * overlapping range; the search by address and the test of overlap; the
 * four cases of munmap (full cover, left trim, right trim, middle split);
 * the growth of a stack; node allocation past what it starts with; the
 * merging of neighbours; mprotect's and mlock's splits and merges, with
 * the bytes of all the regions, of each type and of the locked ones kept
 * beside them and checked against a walk after each change; the charge
 * (VM_PROT_ACCOUNT) a private region takes when mprotect first makes it
 * writable and keeps after once a page of it was written (`anon`), with
 * the committed bytes of each space and the pages of all, or
 * loses when anonymous memory never written stops being writable, `anon`
 * through splits, merges and a fork's copy, and its failure for a gap and
 * for write to a region that may never be written and for execute to one
 * that may never be executed, each of which keeps its mark;
 * the search for a free range; the bytes a range covers; and the file a
 * region maps: its pages through splits and merges, its references, and its
 * release, which waits for vm_file_reap after the last one goes, with the
 * list of those waiting answering `vm_file_dead`; `--dead-only` runs that
 * row alone.
 *
 * Two rows put a change of the regions, made through mm/regions.c as
 * mmap's MAP_FIXED makes it, a removal of a mapped range and the insertion
 * of a new region there, against another thread that comes in while the
 * pages go: a fault at an address of the range, which must find a region
 * there, and a reader of /proc/PID/maps, which must find the regions'
 * bytes unchanged. The other thread takes the regions' lock to read
 * as the fault and the reader do, and a model of the lock makes it wait
 * for a writer, running it when the writer lets go. With no regions' lock
 * around a change, the other thread runs between the removal and the
 * insertion, finds the gap, and the row fails. `--regions-only` runs those
 * two rows alone.
 *
 * A row removes a mapped file's region through mm/regions.c and checks that
 * the region holds the file while the entries are cleared, and lets it go
 * for vm_file_reap only after; `--unmap-only` runs it alone.
 *
 * host-deps: rach2/sys/mm/regions.c
 */

#include "mm/vm.h"
#include "mm/mm.h"
#include "mm/paging.h"
#include "mm/regions.h"
#include "proc/process.h"

/* The host's allocator stands in for the kernel heap; declared here, since
 * the kernel's headers define the types the host's stdlib.h would define
 * again. */
void *malloc(unsigned long n);
void free(void *p);
static int fail_after = -1;

/** The interrupt flag of the spinlock around the dead files' list: the
 * test has none to save. */
uint32_t kirq_save(void)
{
    return 0;
}

/** Nothing, as `kirq_save`. */
void kirq_restore(uint32_t flags)
{
    (void)flags;
}

/** The host's malloc. */
void *kmalloc(size_t n)
{
    if (fail_after == 0) {
        return NULL;
    }
    if (fail_after > 0) {
        fail_after--;
    }
    return malloc(n);
}

/** `kmalloc`, zeroed. */
void *kzalloc(size_t n)
{
    uint8_t *p = kmalloc(n);
    size_t i;

    for (i = 0; p && i < n; i++) {
        p[i] = 0;
    }
    return p;
}

/** The host's free. */
void kfree(void *p)
{
    free(p);
}

/** Copy `n` bytes from `src` to `dest`; `dest`. */
void *k_memcpy(void *dest, const void *src, size_t n)
{
    unsigned char *d = dest;
    const unsigned char *s = src;

    while (n-- > 0) {
        *d++ = *s++;
    }
    return dest;
}

/** Copy `n` bytes from `src` to `dest`, which may overlap; `dest`. */
void *k_memmove(void *dest, const void *src, size_t n)
{
    unsigned char *d = dest;
    const unsigned char *s = src;

    if (d < s) {
        while (n-- > 0) {
            *d++ = *s++;
        }
    } else {
        while (n-- > 0) {
            d[n] = s[n];
        }
    }
    return dest;
}

static int fails;

/* A mapped file that counts its releases, for the cases below. */
static int released;

/** A fill that leaves the frame as it is; 0. */
static int no_fill(struct vm_file *f, uint32_t pgoff, uintptr_t phys)
{
    (void)f;
    (void)pgoff;
    (void)phys;
    return 0;
}

/** Count a release of the file. */
static void count_release(struct vm_file *f)
{
    (void)f;
    released++;
}

#define CHECK(cond)    \
    do {               \
        if (!(cond)) { \
            fails++;   \
        }              \
    } while (0)

/** Select an existing region by address order for a fixture assertion. */
static vma_t *region_at(const vm_space_t *vm, unsigned int i)
{
    vma_t *r = vm_first(vm);

    while (i-- && r) {
        r = vm_next(r);
    }
    return r;
}

#define PG 0x1000u

/** A region that may never be executed, a mapping of a file on a noexec
 * mount, keeps VM_PROT_NOEXEC through mprotect's splits and merges, and
 * mprotect for execute over a range that reaches it fails, changing
 * nothing, as Linux's mprotect answers EACCES without VM_MAYEXEC, while
 * read and write still change. */
static void noexec_rows(void)
{
    vm_space_t p = {0};
    uintptr_t stop;
    vma_t *r;
    int why;

    vm_init(&p);
    CHECK(vm_insert(&p, 0x60000, 0x62000, VM_PROT_READ, VM_ANON) == 0);
    CHECK(vm_insert(&p, 0x62000, 0x66000, VM_PROT_READ | VM_PROT_NOEXEC, VM_FILE) == 0);
    stop = vm_protect_stop(&p, 0x60000, 0x64000, VM_PROT_READ | VM_PROT_EXEC, &why);
    CHECK(stop == 0x62000 && why == -3);
    CHECK(vm_protect(&p, 0x60000, 0x64000, VM_PROT_READ | VM_PROT_EXEC) == -3);
    CHECK(vm_protect(&p, 0x63000, 0x64000, VM_PROT_EXEC) == -3);
    CHECK(p.count == 2 && region_at(&p, 0)->prot == VM_PROT_READ &&
          region_at(&p, 1)->prot == (VM_PROT_READ | VM_PROT_NOEXEC));
    CHECK(vm_protect(&p, 0x63000, 0x64000, VM_PROT_READ | VM_PROT_WRITE) == 0 && p.count == 4);
    r = vm_find(&p, 0x63000);
    CHECK(r != NULL && r->start == 0x63000 && r->end == 0x64000 &&
          (r->prot & ~(uint32_t)VM_PROT_ACCOUNT) ==
              (VM_PROT_READ | VM_PROT_WRITE | VM_PROT_NOEXEC));
    stop = vm_protect_stop(&p, 0x63000, 0x64000, VM_PROT_READ | VM_PROT_EXEC, &why);
    CHECK(stop == 0x63000 && why == -3);
    CHECK(vm_protect(&p, 0x60000, 0x62000, VM_PROT_READ | VM_PROT_EXEC) == 0);
    CHECK(region_at(&p, 0)->prot == (VM_PROT_READ | VM_PROT_EXEC));
    vm_free(&p);
}

/** A region that may never be written keeps VM_PROT_NOWRITE through
 * mprotect's splits and merges, and mprotect for write over a range that
 * reaches it fails, changing nothing, as it does for a gap. */
static void nowrite_rows(void)
{
    vm_space_t p = {0};
    vma_t *r;

    vm_init(&p);
    CHECK(vm_insert(&p, 0x60000, 0x62000, VM_PROT_READ | VM_PROT_WRITE, VM_ANON) == 0);
    CHECK(vm_insert(&p, 0x62000, 0x66000, VM_PROT_READ | VM_PROT_NOWRITE, VM_SHARED) == 0);
    CHECK(vm_protect(&p, 0x60000, 0x64000, VM_PROT_READ | VM_PROT_WRITE) == -3);
    CHECK(p.count == 2 && region_at(&p, 0)->prot == (VM_PROT_READ | VM_PROT_WRITE) &&
          region_at(&p, 1)->start == 0x62000 &&
          region_at(&p, 1)->prot == (VM_PROT_READ | VM_PROT_NOWRITE));
    CHECK(vm_protect(&p, 0x63000, 0x64000, 0) == 0 && p.count == 4);
    r = vm_find(&p, 0x63000);
    CHECK(r != NULL && r->start == 0x63000 && r->end == 0x64000 && r->prot == VM_PROT_NOWRITE);
    CHECK(vm_protect(&p, 0x63000, 0x64000, VM_PROT_READ) == 0);
    CHECK(p.count == 2 && region_at(&p, 1)->start == 0x62000 && region_at(&p, 1)->end == 0x66000 &&
          region_at(&p, 1)->prot == (VM_PROT_READ | VM_PROT_NOWRITE));
    vm_free(&p);
}

/** The rows of regions that may never be given a right: write
 * (`nowrite_rows`) or execute (`noexec_rows`). */
static void never_rows(void)
{
    nowrite_rows();
    noexec_rows();
}

/**
 * A region that maps a file: a split gives the upper part the file's later
 * pages and a reference of its own; the pieces join again only where the
 * pages continue, and regions that meet in the address space with pages
 * that do not continue stay apart; a copy for fork takes references of its
 * own, and the file waits for vm_file_reap after its last reference goes.
 */
static void file_rows(void)
{
    vm_space_t m = {0};
    vm_space_t c = {0};
    struct vm_file file = {1, no_fill, NULL, count_release};
    const uint32_t ro = VM_PROT_READ | VM_PROT_ACCOUNT; /* a segment once writable */
    vma_t *lo, *hi;

    released = 0;
    CHECK(vm_insert_file(&m, 0x40000, 0x48000, ro, VM_DATA, &file, 3) == 0);
    CHECK(file.refs == 2);
    CHECK(vm_protect(&m, 0x42000, 0x44000, VM_PROT_READ | VM_PROT_WRITE) == 0);
    CHECK(m.count == 3 && file.refs == 4);
    lo = vm_find(&m, 0x42000);
    hi = vm_find(&m, 0x44000);
    CHECK(lo != NULL && lo->pgoff == 5 && hi != NULL && hi->pgoff == 7);
    CHECK(vm_protect(&m, 0x42000, 0x44000, VM_PROT_READ) == 0);
    CHECK(m.count == 1 && file.refs == 2 && region_at(&m, 0)->pgoff == 3);
    CHECK(vm_remove(&m, 0x41000, 0x42000) == 0);
    CHECK(m.count == 2 && file.refs == 3);
    hi = vm_find(&m, 0x42000);
    CHECK(hi != NULL && hi->start == 0x42000 && hi->pgoff == 5);
    CHECK(vm_remove(&m, 0x42000, 0x43000) == 0);
    hi = vm_find(&m, 0x43000);
    CHECK(hi != NULL && hi->pgoff == 6);
    /* Page 4 at 0x41000 does not join the region above, at page 6. */
    CHECK(vm_insert_file(&m, 0x41000, 0x42000, ro, VM_DATA, &file, 4) == 0);
    CHECK(m.count == 2 && region_at(&m, 0)->end == 0x42000);
    /* Page 9 at 0x42000 continues neither neighbour and stays apart. */
    CHECK(vm_insert_file(&m, 0x42000, 0x43000, ro, VM_DATA, &file, 9) == 0);
    CHECK(m.count == 3 && region_at(&m, 1)->start == 0x42000 && region_at(&m, 1)->end == 0x43000 &&
          region_at(&m, 1)->pgoff == 9 && file.refs == 4);
    CHECK(vm_remove(&m, 0x42000, 0x43000) == 0 && m.count == 2 && file.refs == 3);
    CHECK(vm_copy(&c, &m) == 0 && file.refs == 5);
    vm_free(&c);
    CHECK(file.refs == 3 && released == 0);
    vm_free(&m);
    CHECK(file.refs == 1 && released == 0);
    vm_file_put(&file);
    CHECK(file.refs == 0 && released == 0);
    vm_file_reap();
    CHECK(released == 1);
}

/** The last region to let go of a file leaves it for vm_file_reap, which
 * releases each file it finds once: a removal must not sleep in the
 * release while the regions are half changed. */
static void reap_rows(void)
{
    vm_space_t m = {0};
    struct vm_file one = {1, no_fill, NULL, count_release};
    struct vm_file two = {1, no_fill, NULL, count_release};

    released = 0;
    CHECK(vm_insert_file(&m, 0x40000, 0x42000, VM_PROT_READ, VM_FILE, &one, 0) == 0);
    CHECK(vm_insert_file(&m, 0x42000, 0x43000, VM_PROT_READ, VM_FILE, &two, 0) == 0);
    vm_file_put(&one);
    vm_file_put(&two);
    CHECK(vm_remove(&m, 0x40000, 0x43000) == 0 && m.count == 0 && released == 0);
    vm_file_reap();
    CHECK(released == 2 && one.refs == 0 && two.refs == 0);
    vm_file_reap();
    CHECK(released == 2);
    vm_free(&m);
}

/** The list of files waiting for vm_file_reap says when it holds one
 * (`vm_file_dead`), as a fault asks before it reaps, and a reference taken and
 * put back by the counts' atomic changes leaves the file live. */
static void dead_rows(void)
{
    vm_space_t m = {0};
    struct vm_file one = {1, no_fill, NULL, count_release};

    released = 0;
    vm_file_reap();
    CHECK(!vm_file_dead());
    CHECK(vm_insert_file(&m, 0x40000, 0x42000, VM_PROT_READ, VM_FILE, &one, 0) == 0);
    vm_file_put(&one);
    vm_file_get(&one);
    vm_file_put(&one);
    CHECK(one.refs == 1 && !vm_file_dead());
    CHECK(vm_remove(&m, 0x40000, 0x42000) == 0 && one.refs == 0 && vm_file_dead());
    vm_file_reap();
    CHECK(released == 1 && !vm_file_dead());
    vm_free(&m);
}

/** Check the tree's ordering, parent links, AVL heights and largest holes
 * recursively. */
static unsigned int tree_height(const vma_t *r, const vma_t *parent)
{
    unsigned int l, h;
    uintptr_t gap;

    if (!r) {
        return 0;
    }
    gap = r->start - (r->prev ? r->prev->end : 0);
    gap = r->left && r->left->gap > gap ? r->left->gap : gap;
    gap = r->right && r->right->gap > gap ? r->right->gap : gap;
    CHECK(r->gap == gap);
    CHECK(r->parent == parent);
    CHECK(!r->left || r->left->end <= r->start);
    CHECK(!r->right || r->right->start >= r->end);
    l = tree_height(r->left, r);
    h = tree_height(r->right, r);
    CHECK(l <= h + 1 && h <= l + 1);
    CHECK(r->height == 1 + (l > h ? l : h));
    return 1 + (l > h ? l : h);
}

/** Check ordered links, the cached byte counts, the whole, of each type, of
 * the locked regions and of the charged ones, and a logarithmic tree
 * height. */
static void tree_check(vm_space_t *vm)
{
    const vma_t *r, *prev = NULL;
    uintptr_t total = 0, locked = 0, committed = 0, types[VM_TYPES] = {0};
    uint32_t count = 0, n = vm->count;
    unsigned int bound = 0;
    int type;

    for (r = vm_first(vm); r; r = vm_next(r)) {
        CHECK(r->prev == prev);
        CHECK(!prev || prev->end <= r->start);
        CHECK(vm_find(vm, r->start) == r);
        CHECK(vm_find(vm, r->end - 1) == r);
        total += r->end - r->start;
        types[r->type] += r->end - r->start;
        if (r->prot & VM_PROT_LOCKED) {
            locked += r->end - r->start;
        }
        if (r->prot & VM_PROT_ACCOUNT) {
            committed += r->end - r->start;
        }
        count++;
        prev = r;
    }
    for (type = 0; type < VM_TYPES; type++) {
        CHECK(types[type] == vm_type_total(vm, (vm_type_t)type));
    }
    while (n) {
        bound += 2;
        n >>= 1;
    }
    CHECK(tree_height(vm->root, NULL) <= bound);
    CHECK(count == vm->count && total == vm_total(vm) && prev == vm->last);
    CHECK(locked == vm_locked(vm));
    CHECK(committed == vm_committed(vm) && committed == vm_committed_in(vm, 0, ~(uintptr_t)0));
}

/** Insert in descending and permuted order, split and merge the middle,
 * then remove in a permutation that exercises all deletion shapes. Nodes
 * outside each change must keep their addresses through allocation and
 * rotations. The small page model checks every boundary and gap. The
 * regions are read-only anonymous memory with no commit mark, as Linux
 * gives a PROT_READ mapping no VM_ACCOUNT, so the middle, which mprotect
 * marks as it makes it writable and unmarks as it takes write from it
 * unwritten, matches its neighbours again. */
static void tree_rows(void)
{
    vm_space_t vm = {0};
    vma_t *saved[256];
    unsigned char present[256] = {0};
    uint32_t i, j, n;
    uintptr_t at;

    for (i = 256; i > 0; i--) {
        j = i - 1;
        at = 0x100000u + j * 4 * PG;
        CHECK(vm_insert(&vm, at, at + 3 * PG, VM_PROT_READ, VM_ANON) == 0);
        saved[j] = vm_find(&vm, at);
        present[j] = 1;
        tree_check(&vm);
    }
    for (i = 0; i < 256; i++) {
        j = (i * 157) % 256;
        at = 0x100000u + j * 4 * PG;
        CHECK(vm_protect(&vm, at + PG, at + 2 * PG, VM_PROT_WRITE) == 0);
        CHECK(vm.count == 258 && vm_total(&vm) == 256 * 3 * PG);
        tree_check(&vm);
        CHECK(vm_lock(&vm, at, at + 2 * PG, VM_PROT_LOCKED) == 0 && vm_locked(&vm) == 2 * PG);
        tree_check(&vm);
        CHECK(vm_lock(&vm, at, at + 2 * PG, 0) == 0 && vm_locked(&vm) == 0 && vm.count == 258);
        tree_check(&vm);
        CHECK(vm_protect(&vm, at + PG, at + 2 * PG, VM_PROT_READ) == 0);
        CHECK(vm.count == 256 && vm_find(&vm, at) == saved[j]);
        CHECK(vm_remove(&vm, at + PG, at + 2 * PG) == 0);
        CHECK(vm_find(&vm, at + PG) == NULL);
        tree_check(&vm);
        CHECK(vm_insert(&vm, at + PG, at + 2 * PG, VM_PROT_READ, VM_ANON) == 0);
        tree_check(&vm);
    }
    for (i = 0; i < 256; i++) {
        j = (i * 157) % 256;
        at = 0x100000u + j * 4 * PG;
        CHECK(vm_remove(&vm, at, at + 3 * PG) == 0);
        present[j] = 0;
        tree_check(&vm);
        for (n = 0; n < 256; n++) {
            at = 0x100000u + n * 4 * PG;
            CHECK(vm_find(&vm, at) == (present[n] ? saved[n] : NULL));
            CHECK(vm_find(&vm, at + 3 * PG - 1) == (present[n] ? saved[n] : NULL));
            CHECK(vm_find(&vm, at + 3 * PG) == NULL);
        }
    }
    for (i = 0; i < 256; i++) {
        j = (i * 157) % 256;
        at = 0x100000u + j * 2 * PG;
        CHECK(vm_insert(&vm, at, at + PG, VM_PROT_READ, VM_ANON) == 0);
        tree_check(&vm);
    }
    vm_free(&vm);
}

/** The highest free range of `len` bytes in [lo, hi), or 0, by a walk of
 * every region from the top, which `vm_find_free` must agree with. */
static uintptr_t free_by_walk(const vm_space_t *vm, uintptr_t len, uintptr_t lo, uintptr_t hi)
{
    const vma_t *r;
    uintptr_t top = hi;

    for (r = vm->last; r && top > lo; r = r->prev) {
        uintptr_t bottom = r->end > lo ? r->end : lo;

        if (top > bottom && top - bottom >= len) {
            return top - len;
        }
        top = r->start < top ? r->start : top;
    }
    return top > lo && top - lo >= len ? top - len : 0;
}

/** Random insertions, removals, changes of protection and a stack's growth
 * keep the largest holes, and each search for a free range, of any length
 * and between any bounds, finds what a walk of every region finds. */
static void hole_rows(void)
{
    vm_space_t vm = {0};
    uint32_t i, k, x = 1, found = 0;
    uintptr_t at, len, lo, hi, got;

    vm.stack_limit = 0x10000;
    CHECK(vm_insert(&vm, 0x700000, 0x701000, VM_PROT_READ | VM_PROT_WRITE, VM_STACK) == 0);
    for (i = 0; i < 20000; i++) {
        x = x * 1664525u + 1013904223u;
        at = 0x100000 + ((x >> 8) % 1024) * PG;
        len = (1 + (x >> 20) % 7) * PG;
        switch ((x >> 28) % 4) {
        case 0:
            CHECK(vm_remove(&vm, at, at + len) == 0);
            break;
        case 1:
            (void)vm_protect(&vm, at, at + len, x & 0x80 ? VM_PROT_READ : 0);
            break;
        default:
            (void)vm_insert(&vm, at, at + len, x & 0x80 ? VM_PROT_READ : 0, VM_ANON);
        }
        if (i % 500 == 0) {
            CHECK(vm_grow_stack(&vm, 0x700000 - (i / 500 + 1) * PG, ~(uintptr_t)0) == 1);
        }
        tree_height(vm.root, NULL);
        for (k = 0; k < 4; k++) {
            x = x * 1664525u + 1013904223u;
            lo = 0xF0000 + ((x >> 8) % 1100) * PG;
            hi = lo + ((x >> 20) % 1200) * PG;
            len = ((x >> 5) % (k == 3 ? 300 : 12)) * PG;
            got = vm_find_free(&vm, len, lo, hi);
            CHECK(got == (len ? free_by_walk(&vm, len, lo, hi) : 0));
            found += got != 0;
        }
    }
    CHECK(found > 10000 && found < 80000);
    tree_check(&vm);
    vm_free(&vm);
}

/** Limit and allocator refusals leave ranges, file holds and totals intact.
 * Protecting a whole region needs no spare node, even at a lowered limit;
 * fork may copy the regions already held above that limit. */
static void limit_rows(void)
{
    vm_space_t vm = {0}, copy = {0};
    uint32_t i;
    int limit = vm_max_map_count;
    uintptr_t at;

    vm_max_map_count = VMA_FIRST;
    for (i = 0; i < VMA_FIRST; i++) {
        at = 0x100000u + i * 4 * PG;
        CHECK(vm_insert(&vm, at, at + 3 * PG, VM_PROT_READ, VM_ANON) == 0);
    }
    CHECK(vm_insert(&vm, 0x200000u, 0x201000u, VM_PROT_READ, VM_ANON) == -1);
    CHECK(vm_remove(&vm, 0x101000u, 0x102000u) == -1);
    CHECK(vm_protect(&vm, 0x101000u, 0x102000u, VM_PROT_WRITE) == -2);
    CHECK(vm.count == VMA_FIRST && vm_total(&vm) == VMA_FIRST * 3 * PG);
    CHECK(vm_protect(&vm, 0x100000u, 0x103000u, VM_PROT_WRITE) == 0);
    vm_max_map_count = VMA_FIRST - 1;
    CHECK(vm_copy(&copy, &vm) == 0 && copy.count == vm.count);
    tree_check(&copy);
    vm_free(&copy);
    vm_max_map_count = limit;
    fail_after = 0;
    CHECK(vm_remove(&vm, 0x101000u, 0x102000u) == -1);
    CHECK(vm_protect(&vm, 0x101000u, 0x102000u, VM_PROT_READ) == -2);
    CHECK(vm_copy(&copy, &vm) == -1 && !vm_first(&copy) && copy.cap == 0);
    CHECK(vm.count == VMA_FIRST && vm_total(&vm) == VMA_FIRST * 3 * PG);
    tree_check(&vm);
    fail_after = -1;
    CHECK(vm_remove(&vm, 0x101000u, 0x102000u) == 0);
    tree_check(&vm);
    vm_free(&vm);
}

/**
 * Check that mprotect without write drops the charge of anonymous memory no
 * page of which was written, as Linux's mprotect_fixup drops VM_ACCOUNT from
 * an anonymous region with no anon_vma, and that making it writable charges
 * it again; a split, a merge and a fork's copy keep `anon`, but not a copy of
 * a VM_PROT_WIPEONFORK region, whose charge an mprotect that leaves its
 * protection as it was keeps, as mprotect_fixup returns first then. The
 * pages committed in every space (`vm_commit_pages`) follow each change,
 * a fork's copy charges what `vm_fork_committed` names, and the spaces'
 * frees give every page back.
 */
static void run_account_drop(void)
{
    const uint32_t rw = VM_PROT_READ | VM_PROT_WRITE | VM_PROT_ACCOUNT;
    const uintptr_t base = vm_commit_pages();
    vm_space_t p = {0}, c = {0};
    vma_t *r;

    vm_init(&p);
    CHECK(vm_insert(&p, 0x70000, 0x74000, rw, VM_ANON) == 0);
    CHECK(vm_committed(&p) == 4 * PG && vm_commit_pages() == base + 4);
    CHECK(vm_protect(&p, 0x71000, 0x72000, VM_PROT_READ) == 0);
    r = vm_find(&p, 0x71000);
    CHECK(p.count == 3 && r != NULL && r->end == 0x72000 && r->prot == VM_PROT_READ);
    CHECK(vm_committed(&p) == 3 * PG && vm_commit_pages() == base + 3);
    CHECK(vm_protect_charges(r, VM_PROT_READ | VM_PROT_WRITE) &&
          !vm_protect_charges(r, VM_PROT_READ) && !vm_protect_charges(r->next, VM_PROT_WRITE));
    CHECK(vm_protect(&p, 0x71000, 0x72000, VM_PROT_READ | VM_PROT_WRITE) == 0);
    CHECK(p.count == 1 && region_at(&p, 0)->prot == rw);
    CHECK(vm_committed(&p) == 4 * PG && vm_commit_pages() == base + 4);
    CHECK(vm_protect(&p, 0x70000, 0x74000, VM_PROT_READ) == 0);
    CHECK(p.count == 1 && region_at(&p, 0)->prot == VM_PROT_READ);
    CHECK(vm_committed(&p) == 0 && vm_commit_pages() == base);
    CHECK(vm_protect(&p, 0x70000, 0x74000, VM_PROT_READ | VM_PROT_WRITE) == 0);
    region_at(&p, 0)->anon = 1;
    CHECK(vm_protect(&p, 0x71000, 0x72000, VM_PROT_READ) == 0);
    r = vm_find(&p, 0x71000);
    CHECK(p.count == 3 && r != NULL && r->anon && r->prot == (VM_PROT_READ | VM_PROT_ACCOUNT));
    CHECK(vm_find(&p, 0x73000)->anon);
    CHECK(vm_protect(&p, 0x71000, 0x72000, VM_PROT_READ | VM_PROT_WRITE) == 0);
    CHECK(p.count == 1 && region_at(&p, 0)->anon && region_at(&p, 0)->prot == rw);
    CHECK(vm_insert(&p, 0x74000, 0x75000, rw, VM_ANON) == 0);
    CHECK(p.count == 1 && region_at(&p, 0)->end == 0x75000 && region_at(&p, 0)->anon);
    CHECK(vm_insert(&p, 0x76000, 0x77000, rw, VM_HEAP) == 0);
    CHECK(vm_protect(&p, 0x76000, 0x77000, 0) == 0);
    CHECK(vm_find(&p, 0x76000)->prot == 0);
    CHECK(vm_insert(&p, 0x7A000, 0x7B000, rw | VM_PROT_WIPEONFORK, VM_ANON) == 0);
    vm_find(&p, 0x7A000)->anon = 1;
    CHECK(vm_protect(&p, 0x7A000, 0x7B000, VM_PROT_READ) == 0);
    CHECK(vm_find(&p, 0x7A000)->prot & VM_PROT_ACCOUNT);
    CHECK(vm_committed_in(&p, 0x73000, 0x7B000) == 3 * PG);
    CHECK(vm_copy(&c, &p) == 0 && c.count == p.count);
    CHECK(vm_committed(&c) == vm_fork_committed(&p) && vm_committed(&c) == vm_committed(&p));
    CHECK(vm_commit_pages() == base + (vm_committed(&p) + vm_committed(&c)) / PG);
    CHECK(vm_find(&c, 0x70000)->anon && !vm_find(&c, 0x7A000)->anon);
    CHECK(vm_protect(&c, 0x7A000, 0x7B000, VM_PROT_READ) == 0);
    CHECK(vm_find(&c, 0x7A000)->prot & VM_PROT_ACCOUNT);
    CHECK(vm_remove(&c, 0x70000, 0x72000) == 0);
    CHECK(vm_commit_pages() == base + (vm_committed(&p) + vm_committed(&c)) / PG);
    tree_check(&c);
    tree_check(&p);
    vm_free(&c);
    vm_free(&p);
    CHECK(vm_commit_pages() == base);
}

/**
 * Check the mark of a core file's left-out memory, VM_PROT_DONTDUMP, that
 * `vm_advise` sets and clears: it splits a region the range cuts, stays through
 * mprotect, a new mapping beside it that lacks it stays apart, a fork's copy
 * has it, and its removal joins the regions again.
 */
static void dump_mark_rows(void)
{
    const uint32_t rw = VM_PROT_READ | VM_PROT_WRITE | VM_PROT_ACCOUNT, mark = VM_PROT_DONTDUMP;
    vm_space_t p = {0}, c = {0};

    vm_init(&p);
    CHECK(vm_insert(&p, 0x70000, 0x73000, rw, VM_ANON) == 0);
    CHECK(vm_advise(&p, 0x71000, 0x73000, mark, mark) == 0);
    CHECK(p.count == 2 && region_at(&p, 0)->prot == rw && region_at(&p, 1)->prot == (rw | mark));
    CHECK(vm_protect(&p, 0x71000, 0x72000, VM_PROT_READ) == 0);
    CHECK(p.count == 3 && region_at(&p, 1)->prot == (VM_PROT_READ | mark));
    CHECK(vm_insert(&p, 0x73000, 0x74000, rw, VM_ANON) == 0);
    CHECK(p.count == 4 && region_at(&p, 3)->prot == rw);
    CHECK(vm_copy(&c, &p) == 0 && c.count == 4 && region_at(&c, 2)->prot == (rw | mark));
    CHECK(vm_protect(&p, 0x71000, 0x72000, VM_PROT_READ | VM_PROT_WRITE) == 0 && p.count == 3);
    CHECK(vm_advise(&p, 0x70000, 0x74000, 0, mark) == 0);
    CHECK(p.count == 1 && region_at(&p, 0)->prot == rw);
    tree_check(&c);
    tree_check(&p);
    vm_free(&c);
    vm_free(&p);
}

/**
 * Check the mark of memory that a core file leaves out, by `dump_mark_rows`,
 * the free range `vm_find_free` finds and a hole it uses again, the
 * fallback of `vm_find_mmap` to a gap across the top-down search's base, and
 * the gap a growing stack leaves above another mapping. The guard below the
 * stack's limit that `mmap_place` and `mmap_free` keep is checked in the
 * guest, by tests/vmprobe.c.
 */
static void run_mapping_edges(void)
{
    dump_mark_rows();
    hole_rows();

    /* The free range. */
    {
        vm_space_t f = {0};

        vm_init(&f);
        CHECK(vm_find_free(&f, 2 * PG, 0x10000, 0x20000) == 0x1E000);
        CHECK(vm_insert(&f, 0x1C000, 0x20000, VM_PROT_READ, VM_ANON) == 0);
        CHECK(vm_insert(&f, 0x14000, 0x18000, VM_PROT_READ, VM_HEAP) == 0);
        CHECK(vm_find_free(&f, 2 * PG, 0x10000, 0x20000) == 0x1A000);
        CHECK(vm_find_free(&f, 5 * PG, 0x10000, 0x20000) == 0);
        CHECK(vm_find_free(&f, 4 * PG, 0x10000, 0x20000) == 0x18000);
        CHECK(vm_insert(&f, 0x18000, 0x19000, VM_PROT_READ, VM_ANON) == 0);
        CHECK(vm_find_free(&f, 4 * PG, 0x10000, 0x20000) == 0x10000);
        CHECK(vm_remove(&f, 0x18000, 0x19000) == 0);
        CHECK(vm_remove(&f, 0x1D000, 0x1F000) == 0);
        CHECK(vm_find_free(&f, 2 * PG, 0x19000, 0x20000) == 0x1D000);
        CHECK(vm_covered(&f, 0x13000, 0x1E000) == 4 * PG + PG);
        vm_free(&f);
    }

    /* The fallback must find a gap crossing the top-down search's base. */
    {
        vm_space_t f = {0};

        vm_init(&f);
        CHECK(vm_insert(&f, 0x10000, 0x18000, VM_PROT_READ, VM_ANON) == 0);
        CHECK(vm_insert(&f, 0x20000, 0x28000, VM_PROT_READ, VM_ANON) == 0);
        CHECK(vm_find_mmap(&f, 8 * PG, 0x10000, 0x1C000, 0x28000) == 0x18000);
        CHECK(vm_find_mmap(&f, 9 * PG, 0x10000, 0x1C000, 0x28000) == 0);
        vm_free(&f);
    }

    /* Stack growth leaves Linux's 256-page gap above another mapping. */
    {
        vm_space_t s = {0};

        vm_init(&s);
        s.stack_limit = 0x10000;
        CHECK(vm_insert(&s, 0x10000, 0x20000, VM_PROT_READ, VM_ANON) == 0);
        CHECK(vm_insert(&s, 0x200000, 0x201000, VM_PROT_READ | VM_PROT_WRITE, VM_STACK) == 0);
        CHECK(vm_grow_stack(&s, 0x20000 + VM_STACK_GUARD_GAP - PG, 0xFFFFFFFFu) == 0);
        CHECK(vm_grow_stack(&s, 0x20000 + VM_STACK_GUARD_GAP, 0xFFFFFFFFu) == 1);
        tree_check(&s);
        vm_free(&s);
    }
}

/**
 * Run every row; the exit status is the count of failed checks, at most 100.
 *
 * A stack grows down to a page below it at or above its limit, and the
 * pages between come into the region, to fault in later. A page at or above
 * the stack's start is no growth, and a space with no stack has none to
 * grow. A stack does not grow onto or past another region below it, and its
 * growth counts against an address-space limit.
 *
 * mprotect cuts a region in three and merges it back, changes both regions
 * a range covers, and fails for a range with a gap, changing nothing. The
 * free range found is the highest that fits below hi and at or above lo; a
 * hole a removal left is used again, and 0 is returned when nothing fits.
 */
/* ---- a change of the regions against another thread (mm/regions.c) ---- */

struct percpu cpu_table[NR_CPUS];
static process_t changer, other;
static struct mm space;

/* The regions' lock of `space`: the thread that holds it to write, or
 * NULL, and the readers; what the other thread does once it may run; and
 * whether it waited, ran, and what it found. */
static process_t *writer;
static int readers;
static void (*pending)(void);
static int other_waited, other_ran, other_found;
static uintptr_t other_size;
static int reaps, unmaps, notices;
/* The file whose references `unmap_user_range` reads, and what it read. */
static struct vm_file *unmapped_file;
static uint32_t refs_at_unmap;

/** Take `mm`'s regions' lock to write: the changer is the only writer. */
void mmap_write_lock(struct mm *mm)
{
    CHECK(mm == &space && writer == NULL && readers == 0);
    writer = current_proc;
}

/** Take `mm`'s regions' lock to read without a wait: refused while another
 * thread holds it to write. */
int mmap_read_trylock(struct mm *mm)
{
    CHECK(mm == &space);
    if (writer != NULL && writer != current_proc) {
        return 0;
    }
    readers++;
    return 1;
}

/** Give back a hold of `mm`'s regions' lock. A writer's release lets the
 * thread that waited for it run, as that thread's wake would. */
void mmap_unlock(struct mm *mm)
{
    void (*run)(void) = pending;

    CHECK(mm == &space);
    if (writer == current_proc) {
        writer = NULL;
        pending = NULL;
        if (run) {
            run();
        }
        return;
    }
    CHECK(readers > 0);
    readers--;
}

/** Count a reap of the files a change let go: it must come once the change
 * holds no regions' lock. */
void mm_reap(void)
{
    CHECK(writer != current_proc);
    reaps++;
}

/** No shortage: the caches never have to give frames back here. */
int mem_balance_due(void)
{
    return 0;
}

/** The caches' balance, which nothing here needs. */
void mem_balance(void)
{}

/** The anonymous mark, which no page here has. */
void mm_note_anon(struct mm *mm, uintptr_t start, uintptr_t end)
{
    (void)mm;
    (void)start;
    (void)end;
}

/** Count a change notice: no range is registered here. */
void mmn_notify(struct mm *mm, int event, uintptr_t start, uintptr_t end)
{
    (void)mm;
    (void)event;
    (void)start;
    (void)end;
    notices++;
}

/** What the other thread does as a fault at 0x52000: a region must hold the
 * address, since the change replaces the mapping and never leaves it out. */
static void other_fault(void)
{
    other_found = vm_find(&space.vm, 0x52000) != NULL;
}

/** What the other thread does as a reader of /proc/PID/maps: the bytes of
 * the regions it walks, which a replacement of equal length keeps. */
static void other_maps(void)
{
    other_size = vm_total(&space.vm);
}

/* The other thread's work, run once while the pages go. */
static void (*other_work)(void);

/** Run the other thread's work under the regions' lock to read, now or,
 * when a writer holds the lock, once the writer lets go. */
static void other_runs(void)
{
    process_t *was = current_proc;

    cpu_table[0].current = &other;
    if (!mmap_read_trylock(&space)) {
        other_waited = 1;
        pending = other_runs;
        cpu_table[0].current = was;
        return;
    }
    other_work();
    other_ran = 1;
    mmap_unlock(&space);
    cpu_table[0].current = was;
}

/** Take the pages of [start, end) away, which the changer does after the
 * removal and before the insertion: the other thread comes in here, as it
 * would on another processor while the pages go. */
void unmap_user_range(struct mm *mm, uintptr_t start, uintptr_t end)
{
    void (*work)(void) = other_work;

    (void)mm;
    (void)start;
    (void)end;
    unmaps++;
    if (unmapped_file) {
        refs_at_unmap = unmapped_file->refs;
    }
    if (work) {
        other_runs();
        other_work = work; /* `other_runs` may still owe it */
    }
}

/** Replace [0x50000, 0x54000) of `space` as mmap's MAP_FIXED does, through
 * regions.c, with `work` the other thread's, and say what it found. */
static void replace_against(void (*work)(void))
{
    struct mm *mm;

    vm_init(&space.vm);
    CHECK(vm_insert(&space.vm, 0x50000, 0x54000, VM_PROT_READ | VM_PROT_WRITE, VM_ANON) == 0);
    CHECK(vm_insert(&space.vm, 0x60000, 0x61000, VM_PROT_READ, VM_ANON) == 0);
    changer.mm = &space;
    cpu_table[0].current = &changer;
    other_work = work;
    other_waited = other_ran = other_found = 0;
    other_size = 0;
    reaps = unmaps = notices = 0;

    mm = regions_begin();
    CHECK(mm == &space);
    CHECK(vm_reserve(&mm->vm, 2) == 0);
    CHECK(regions_unmap(mm, 0x50000, 0x54000) == 0);
    CHECK(vm_insert(&mm->vm, 0x50000, 0x54000, VM_PROT_READ, VM_ANON) == 0);
    regions_end(mm);
    other_work = NULL;

    CHECK(unmaps == 1 && notices == 1 && reaps == 1);
    CHECK(writer == NULL && readers == 0 && pending == NULL);
    CHECK(other_waited && other_ran); /* it waited for the change and then ran */
    cpu_table[0].current = NULL;
    vm_free(&space.vm);
}

/** A fault and a /proc reader that come in while a change takes pages away
 * wait for the change and find the regions whole. */
static void regions_rows(void)
{
    replace_against(other_fault);
    CHECK(other_found);
    replace_against(other_maps);
    CHECK(other_size == 0x5000);
}

/** A region that munmap removes through regions.c holds its file until the
 * range's entries are cleared: the file's last reference, which lets another
 * thread's reap release a device's memory, goes only after the clearing,
 * and the node comes back for a later insertion. */
static void unmap_rows(void)
{
    struct vm_file file = {1, no_fill, NULL, count_release};
    struct mm *mm;

    vm_init(&space.vm);
    vm_file_reap();
    released = 0;
    CHECK(vm_insert_file(&space.vm, 0x50000, 0x54000, VM_PROT_READ, VM_SHARED, &file, 0) == 0);
    vm_file_put(&file);
    CHECK(file.refs == 1);
    changer.mm = &space;
    cpu_table[0].current = &changer;
    other_work = NULL;
    reaps = unmaps = notices = 0;
    unmapped_file = &file;
    refs_at_unmap = 0;

    mm = regions_begin();
    CHECK(regions_unmap(mm, 0x50000, 0x54000) == 0);
    CHECK(unmaps == 1 && refs_at_unmap == 1);
    CHECK(file.refs == 0 && vm_file_dead() && released == 0);
    CHECK(mm->vm.count == 0 && mm->vm.held == 0 && mm->vm.detached == NULL);
    regions_end(mm);
    unmapped_file = NULL;
    vm_file_reap();
    CHECK(released == 1 && !vm_file_dead());
    cpu_table[0].current = NULL;
    vm_free(&space.vm);
}

/** Run the rows `option` names alone, `--dead-only`, `--regions-only` or
 * `--unmap-only`: the failures, at most 100, or 100 for another option. */
static int rows_alone(const char *option)
{
    if (__builtin_strcmp(option, "--dead-only") == 0) {
        dead_rows();
    } else if (__builtin_strcmp(option, "--regions-only") == 0) {
        regions_rows();
    } else if (__builtin_strcmp(option, "--unmap-only") == 0) {
        unmap_rows();
    } else {
        return 100;
    }
    return fails > 100 ? 100 : fails;
}

int main(int argc, char **argv)
{
    vm_space_t vm = {0};
    vma_t *r;

    if (argc == 2) {
        return rows_alone(argv[1]);
    }
    vm_init(&vm);
    CHECK(vm.count == 0);
    CHECK(vm_find(&vm, 0x10000) == NULL);

    /* Basic insert + find. */
    CHECK(vm_insert(&vm, 0x10000, 0x14000, VM_PROT_READ | VM_PROT_WRITE, VM_DATA) == 0);
    CHECK(vm.count == 1);
    r = vm_find(&vm, 0x10000);
    CHECK(r != NULL && r->start == 0x10000 && r->end == 0x14000);
    CHECK(vm_find(&vm, 0x13fff) == r);
    CHECK(vm_find(&vm, 0x14000) == NULL); /* end is exclusive */
    CHECK(vm_find(&vm, 0x0ffff) == NULL);

    /* Reject empty/inverted, unaligned, and overlapping inserts. */
    CHECK(vm_insert(&vm, 0x20000, 0x20000, 0, VM_ANON) == -1); /* empty */
    CHECK(vm_insert(&vm, 0x21000, 0x20000, 0, VM_ANON) == -1); /* inverted */
    CHECK(vm_insert(&vm, 0x20100, 0x21000, 0, VM_ANON) == -1); /* unaligned start */
    CHECK(vm_insert(&vm, 0x20000, 0x21100, 0, VM_ANON) == -1); /* unaligned end */
    CHECK(vm_insert(&vm, 0x13000, 0x15000, 0, VM_ANON) == -1); /* overlaps */
    CHECK(vm.count == 1);

    /* Overlap predicate. */
    CHECK(vm_overlaps(&vm, 0x0f000, 0x11000) == 1);
    CHECK(vm_overlaps(&vm, 0x14000, 0x16000) == 0); /* abuts, no overlap */
    CHECK(vm_overlaps(&vm, 0x12000, 0x13000) == 1);

    /* A second region, then munmap full cover. */
    CHECK(vm_insert(&vm, 0x20000, 0x24000, VM_PROT_READ, VM_ANON) == 0);
    CHECK(vm.count == 2);
    CHECK(vm_remove(&vm, 0x20000, 0x24000) == 0); /* full cover -> drop */
    CHECK(vm.count == 1);
    CHECK(vm_find(&vm, 0x21000) == NULL);
    CHECK(vm_find(&vm, 0x11000) != NULL); /* the other survived */

    /* Left trim: remove the low part of [0x10000,0x14000). */
    CHECK(vm_remove(&vm, 0x0f000, 0x11000) == 0);
    r = vm_find(&vm, 0x11000);
    CHECK(r != NULL && r->start == 0x11000 && r->end == 0x14000);
    CHECK(vm_find(&vm, 0x10000) == NULL);

    /* Right trim: remove the high part. */
    CHECK(vm_remove(&vm, 0x13000, 0x20000) == 0);
    r = vm_find(&vm, 0x11000);
    CHECK(r != NULL && r->start == 0x11000 && r->end == 0x13000);
    CHECK(vm_find(&vm, 0x13000) == NULL);

    /* Middle split: a hole in a region of four pages leaves two regions. */
    CHECK(vm.count == 1); /* [0x11000,0x13000) */
    CHECK(vm_insert(&vm, 0x40000, 0x44000, VM_PROT_READ | VM_PROT_WRITE, VM_ANON) == 0);
    CHECK(vm.count == 2);
    CHECK(vm_remove(&vm, 0x41000, 0x43000) == 0);
    CHECK(vm.count == 3);
    {
        vma_t *lo = vm_find(&vm, 0x40000);
        vma_t *hi = vm_find(&vm, 0x43000);
        CHECK(lo != NULL && lo->start == 0x40000 && lo->end == 0x41000);
        CHECK(hi != NULL && hi->start == 0x43000 && hi->end == 0x44000);
        CHECK(vm_find(&vm, 0x42000) == NULL); /* the punched-out middle */
    }

    /* Removing a non-overlapping range is a no-op. */
    CHECK(vm_remove(&vm, 0x80000, 0x81000) == 0);
    CHECK(vm.count == 3);

    /* Stack growth: a stack of one page at the top, its limit below. */
    {
        vm_space_t s = {0};
        vma_t *st;

        vm_init(&s);
        s.stack_limit = 0xBF7FF000u;
        CHECK(vm_insert(&s, 0xBFFFF000u, 0xC0000000u, VM_PROT_READ | VM_PROT_WRITE, VM_STACK) == 0);

        /* A page just below the stack grows it down by one page. */
        CHECK(vm_grow_stack(&s, 0xBFFFE000u, 0xFFFFFFFFu) == 1);
        st = vm_find(&s, 0xBFFFE000u);
        CHECK(st != NULL && st->start == 0xBFFFE000u && st->end == 0xC0000000u);
        CHECK(s.count == 1); /* grown in place, not a new region */

        /* A page far below, above the limit, takes the start down to it. */
        CHECK(vm_grow_stack(&s, 0xBF800000u, 0xFFFFFFFFu) == 1);
        CHECK(vm_find(&s, 0xBF800000u) != NULL);
        CHECK(vm_find(&s, 0xBFF00000u) != NULL); /* a page of the gap, in the region */

        /* Growth to the limit succeeds, and below it fails. */
        CHECK(vm_grow_stack(&s, 0xBF7FF000u, 0xFFFFFFFFu) == 1);
        CHECK(vm_grow_stack(&s, 0xBF7FE000u, 0xFFFFFFFFu) == 0);
        CHECK(vm_find(&s, 0xBF7FF000u) != NULL);
        CHECK(vm_find(&s, 0xBF7FE000u) == NULL);

        /* A page at or above the stack's start is no growth. */
        CHECK(vm_grow_stack(&s, 0xBF7FF000u, 0xFFFFFFFFu) == 0); /* the stack's start */

        /* With no stack region, growth always fails. */
        vm_init(&s);
        CHECK(vm_grow_stack(&s, 0xBFFFE000u, 0xFFFFFFFFu) == 0);

        /* Another region below the stack stops its growth. */
        vm_init(&s);
        s.stack_limit = 0xBF7FF000u;
        CHECK(vm_insert(&s, 0xBFFFF000u, 0xC0000000u, VM_PROT_READ | VM_PROT_WRITE, VM_STACK) == 0);
        CHECK(vm_insert(&s, 0xBF900000u, 0xBF901000u, VM_PROT_READ, VM_DATA) == 0);
        /* One page down is still clear: allowed. */
        CHECK(vm_grow_stack(&s, 0xBFFFE000u, 0xFFFFFFFFu) == 1);
        /* Growth onto or past that region fails, and the stack stays. */
        CHECK(vm_grow_stack(&s, 0xBF900000u, 0xFFFFFFFFu) == 0);
        CHECK(vm_grow_stack(&s, 0xBF8FF000u, 0xFFFFFFFFu) == 0);
        CHECK(vm_find(&s, 0xBFFFE000u) != NULL && vm_find(&s, 0xBF900000u) != NULL);
        CHECK(vm_find(&s, 0xBF8FF000u) == NULL); /* stack did not jump the region */
        /* With three pages mapped, a limit of four allows one page more. */
        CHECK(vm_total(&s) == 3 * PG);
        CHECK(vm_grow_stack(&s, 0xBFFFD000u, 4 * PG) == 1);
        CHECK(vm_grow_stack(&s, 0xBFFFC000u, 4 * PG) == 0);
        vm_free(&s);
    }

    /* The node pool grows to three times its first size; a copy has its own. */
    {
        vm_space_t g = {0};
        vm_space_t c = {0};
        uint32_t i;

        vm_init(&g);
        for (i = 0; i < 3 * VMA_FIRST; i++) {
            CHECK(vm_insert(&g, 0x10000000u + i * 2 * PG, 0x10000000u + i * 2 * PG + PG,
                            VM_PROT_READ, VM_ANON) == 0);
        }
        CHECK(g.count == 3 * VMA_FIRST && g.cap >= 3 * VMA_FIRST);
        for (i = 0; i < 3 * VMA_FIRST; i++) {
            CHECK(vm_find(&g, 0x10000000u + i * 2 * PG) != NULL);
            CHECK(vm_find(&g, 0x10000000u + i * 2 * PG + PG) == NULL);
        }
        CHECK(vm_copy(&c, &g) == 0);
        CHECK(c.count == g.count && vm_first(&c) != vm_first(&g));
        CHECK(vm_find(&c, 0x10000000u + 40 * 2 * PG) != NULL);
        /* A removal from the copy leaves the original. */
        CHECK(vm_remove(&c, 0x10000000u, 0x10000000u + PG) == 0);
        CHECK(c.count == g.count - 1 && vm_find(&g, 0x10000000u) != NULL);
        vm_free(&c);
        vm_free(&g);
    }
    vm_free(&vm);

    /* Neighbours of one kind and protection merge; iteration stays sorted. */
    {
        vm_space_t m = {0};

        vm_init(&m);
        CHECK(vm_insert(&m, 0x30000, 0x31000, VM_PROT_READ, VM_ANON) == 0);
        CHECK(vm_insert(&m, 0x32000, 0x33000, VM_PROT_READ, VM_ANON) == 0);
        CHECK(vm_insert(&m, 0x31000, 0x32000, VM_PROT_READ, VM_ANON) == 0);
        CHECK(m.count == 1 && region_at(&m, 0)->start == 0x30000 &&
              region_at(&m, 0)->end == 0x33000);
        CHECK(vm_insert(&m, 0x33000, 0x34000, VM_PROT_READ | VM_PROT_WRITE, VM_ANON) == 0);
        CHECK(vm_insert(&m, 0x20000, 0x21000, VM_PROT_READ, VM_HEAP) == 0);
        CHECK(m.count == 3 && region_at(&m, 0)->start == 0x20000 &&
              region_at(&m, 2)->start == 0x33000);
        vm_free(&m);
    }

    /* mprotect: a private region with a page written (`anon`) keeps its
     * charge (VM_PROT_ACCOUNT) as it stops and starts being writable, so its
     * pieces join again; one first made writable by mprotect takes it. */
    {
        vm_space_t p = {0};
        const uint32_t ro = VM_PROT_READ | VM_PROT_ACCOUNT;
        vma_t *r;

        vm_init(&p);
        CHECK(vm_insert(&p, 0x50000, 0x58000, ro | VM_PROT_WRITE, VM_ANON) == 0);
        vm_find(&p, 0x50000)->anon = 1;
        CHECK(vm_protect(&p, 0x52000, 0x54000, VM_PROT_READ) == 0);
        CHECK(p.count == 3);
        r = vm_find(&p, 0x52000);
        CHECK(r != NULL && r->start == 0x52000 && r->end == 0x54000 && r->prot == ro);
        r = vm_find(&p, 0x54000);
        CHECK(r != NULL && r->start == 0x54000 && r->prot == (ro | VM_PROT_WRITE));
        CHECK(vm_protect(&p, 0x52000, 0x54000, VM_PROT_READ | VM_PROT_WRITE) == 0);
        CHECK(p.count == 1 && region_at(&p, 0)->start == 0x50000 &&
              region_at(&p, 0)->end == 0x58000);
        CHECK(vm_protect(&p, 0x57000, 0x58000, 0) == 0);
        CHECK(vm_insert(&p, 0x58000, 0x5A000, ro, VM_ANON) == 0);
        vm_find(&p, 0x58000)->anon = 1;
        CHECK(vm_protect(&p, 0x56000, 0x59000, VM_PROT_READ) == 0);
        r = vm_find(&p, 0x56000);
        CHECK(r != NULL && r->start == 0x56000 && r->end == 0x5A000 && r->prot == ro);
        CHECK(vm_insert(&p, 0x5B000, 0x5C000, VM_PROT_READ, VM_ANON) == 0);
        CHECK(vm_protect(&p, 0x59000, 0x5C000, 0) == -1); /* 0x5A000 is a gap */
        r = vm_find(&p, 0x59000);
        CHECK(r != NULL && r->prot == ro);
        CHECK(vm_protect(&p, 0x40000, 0x41000, 0) == -1); /* nothing mapped */
        CHECK(vm_protect(&p, 0x5B000, 0x5C000, VM_PROT_WRITE) == 0);
        r = vm_find(&p, 0x5B000);
        CHECK(r != NULL && r->prot == (VM_PROT_WRITE | VM_PROT_ACCOUNT));
        CHECK(vm_insert(&p, 0x60000, 0x61000, VM_PROT_NORESERVE, VM_ANON) == 0);
        CHECK(vm_insert(&p, 0x62000, 0x63000, VM_PROT_READ, VM_SHARED) == 0);
        CHECK(vm_protect(&p, 0x60000, 0x61000, VM_PROT_WRITE) == 0);
        CHECK(vm_protect(&p, 0x62000, 0x63000, VM_PROT_WRITE) == 0);
        r = vm_find(&p, 0x60000);
        CHECK(r != NULL && r->prot == (VM_PROT_WRITE | VM_PROT_NORESERVE));
        r = vm_find(&p, 0x62000);
        CHECK(r != NULL && r->prot == VM_PROT_WRITE);
        vm_free(&p);
    }

    run_account_drop();
    run_mapping_edges();

    {
        vm_space_t f = {0};
        uint32_t i, before = vm_gap_steps();
        uintptr_t at;

        for (i = 0; i < 64; i++) {
            at = vm_find_free(&f, 2 * PG, 0x10000, 0x100000);
            CHECK(at != 0);
            CHECK(vm_insert(&f, at, at + PG, VM_PROT_READ, VM_ANON) == 0);
            CHECK(vm_insert(&f, at + PG, at + 2 * PG, 0, VM_ANON) == 0);
        }
        CHECK((uint32_t)(vm_gap_steps() - before) <= 16 * 64);
        CHECK(vm_remove(&f, 0xFC000, 0x100000) == 0);
        CHECK(vm_find_free(&f, 2 * PG, 0x10000, 0x100000) == 0xFE000);
        CHECK(vm_insert(&f, 0xFD000, 0xFF000, 0, VM_ANON) == 0);
        CHECK(vm_find_free(&f, 2 * PG, 0x10000, 0x100000) < 0xFC000);
        CHECK(vm_find_free(&f, PG, 0x10000, 0x100000) == 0xFF000);
        CHECK(vm_find_free(&f, PG, 0x10000, 0xFD000) == 0xFC000);
        vm_free(&f);
    }

    never_rows();
    file_rows();
    reap_rows();
    dead_rows();
    tree_rows();
    limit_rows();
    regions_rows();
    unmap_rows();
    return (fails > 100) ? 100 : fails;
}
