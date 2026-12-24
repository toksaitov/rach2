/**
 * Host test of the zap of a device object's pages through the object's own
 * list of the address spaces that may map it (`paging_zap_spaces`,
 * mm/paging.c), with i686's `cpu.h`.
 *
 * host-deps: rach2/sys/mm/vm.c rach2/sys/mm/frame.c rach2/sys/mm/notify.c
 * host-deps: rach2/sys/mm/pin.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/spinlock_host.c
 * host-deps: tests/host/compat/mmap_lock_host.c
 * host-deps: tests/host/compat/atomic_host.c
 * host-deps: tests/host/compat/commit_none.c
 * host-deps: tests/host/compat/swap_none.c
 * host-deps: tests/host/compat/space_walk_host.c
 * host-deps: tests/host/compat/relax_none.c tests/host/compat/kirq_on.c
 * host-cflags: -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast
 * host-cflags: -U__UINTPTR_TYPE__ -D__UINTPTR_TYPE__=unsigned
 * host-cflags: -U__INTPTR_TYPE__ -D__INTPTR_TYPE__=int
 * host-cflags: -U__SIZE_TYPE__ -D__SIZE_TYPE__=unsigned
 * host-cflags: -U__PTRDIFF_TYPE__ -D__PTRDIFF_TYPE__=int
 *
 * mm_model.h includes paging.c whole over a model of the page tables. The
 * object has two parts, as an i915 buffer has its four kinds of mapping,
 * which share one list. The rows: a fault adds its space to the list once,
 * and a fork adds the child the parent's entries went to, at a place after
 * the parent's even when one before it is free; a zap with no
 * part named unmaps every part's pages in each space on the list and moves
 * each one's count of zaps, and leaves a space off the list alone; a zap of
 * one part's range unmaps that alone; a space with no region of the object
 * left, and one whose last user has gone, leaves the list; a fault whose
 * call of the object comes while the object is zapped through its list
 * maps nothing from that call and asks again. The last row times one
 * purge of an object and one scan that purges every object, the four walks
 * of every space that `paging_zap_device` made for i915's four kinds of
 * mapping against the one walk of the list, over 64 spaces of 2,000
 * regions each with four threads apiece, as the IDEs' and Steam's spaces
 * on the Lenovo, and prints both.
 *
 * Returns 0 when every row passes, 1 otherwise.
 */

#include "mm_model.h"

#define NAME "zapspaces-test"
#define P    ((uintptr_t)PAGE_SIZE)
#define RW   (VM_PROT_READ | VM_PROT_WRITE)

/* The two parts' regions in A and B, in the model's window of tables. */
#define V0 (WIN_BASE + 16 * P)
#define V1 (WIN_BASE + 32 * P)

/* The object's frames, past the counted ones: eight a part. */
#define DEV_FRAME (FRAMES + 16u)

/* An object of two parts of four pages, with one list. `calls` counts the
 * calls of `page`, and `zap_at`, when not 0, is the call that zaps the
 * whole object through its list, as another thread's purge would during
 * the fault's call. */
struct twopart {
    int part[2];
    struct vm_spaces spaces;
    uint32_t calls, zap_at;
};

static struct twopart obj;

/** The object a part belongs to: `obj`, for either. */
static struct twopart *owner(void *data)
{
    (void)data;
    return &obj;
}

/** The part's frame for page `pgoff`, past the second call's frames after
 * a zap during a call. */
static int part_page(void *data, uint32_t pgoff, uintptr_t *phys)
{
    struct twopart *o = owner(data);
    uint32_t part = (uint32_t)((int *)data - o->part);

    if (pgoff >= 4) {
        return -1;
    }
    if (++o->calls == o->zap_at) {
        o->zap_at = 0;
        paging_zap_spaces(&o->spaces, NULL, 0, 0);
    }
    *phys = (uintptr_t)(DEV_FRAME + part * 8u + pgoff) * PAGE_SIZE;
    return 0;
}

/** Nothing: the object lives as long as the test. */
static void part_put(void *data)
{
    (void)data;
}

/** The object's list, for either part. */
static struct vm_spaces *part_spaces(void *data)
{
    return &owner(data)->spaces;
}

static const struct vm_device_ops part_ops = {part_page, part_put, NULL, 0, part_spaces, 0};

/** Map four pages of part `part` of the object at `va` in `mm`: 0 or -1. */
static int map_part(struct mm *mm, uintptr_t va, int *part)
{
    vma_t vma;
    int rc;

    k_memset(&vma, 0, sizeof(vma));
    vma.end = 4 * P;
    vma.prot = RW;
    vma.type = VM_SHARED;
    if (vm_device_map(&vma, &part_ops, part, VM_PROT_UC) != 0) {
        return -1;
    }
    rc = vm_insert_file(&mm->vm, va, va + 4 * P, vma.prot, vma.type, vma.file, vma.pgoff);
    vm_file_put(vma.file);
    return rc;
}

/** Whether the list holds `mm`. */
static int listed(const struct mm *mm)
{
    uint32_t i;

    for (i = 0; i < obj.spaces.count; i++) {
        if (obj.spaces.mm[i] == mm) {
            return 1;
        }
    }
    return 0;
}

/* A third space with no map of the object, whose process is on the list of
 * processes after B's. */
static struct mm mm_c;
static page_dir_t dir_c;
static process_t proc_c;

/** Fault in the first two pages of the first part and the first of the
 * second in `mm`; 1 if all three came in. */
static int fault3(struct mm *mm)
{
    return resolve_held(mm, V0, 1, ~(uintptr_t)0) == 1 &&
           resolve_held(mm, V0 + P, 1, ~(uintptr_t)0) == 1 &&
           resolve_held(mm, V1, 1, ~(uintptr_t)0) == 1;
}

/** Remove the region at `va` from `mm` and its entries, as munmap does. */
static void unmap_at(struct mm *mm, uintptr_t va)
{
    mmap_write_lock(mm);
    vm_remove(&mm->vm, va, va + 4 * P);
    unmap_user_range(mm, va, va + 4 * P);
    mmap_unlock(mm);
}

/** The place of a fork's child on the list: after its parent's, though a
 * place before that one is free, since a zap that waits for the parent has
 * passed it. Leaves the list and the three spaces empty. */
static void list_fork_row(void)
{
    mm_c.dir = &dir_c;
    mm_c.users = 1;
    check(map_part(&mm_c, V0, &obj.part[0]) == 0 && map_part(&mm_a, V0, &obj.part[0]) == 0 &&
              resolve_held(&mm_c, V0, 1, ~(uintptr_t)0) == 1 &&
              resolve_held(&mm_a, V0, 1, ~(uintptr_t)0) == 1,
          "C and then A map and fault the object");
    unmap_at(&mm_c, V0);
    vm_file_reap();
    paging_zap_spaces(&obj.spaces, NULL, 0, 0);
    check(obj.spaces.count == 2 && !obj.spaces.mm[0] && obj.spaces.mm[1] == &mm_a,
          "C leaves a free place before A's");
    mmap_write_lock(&mm_a);
    check(paging_fork_copy(&mm_a, &dir_b) == 0 && vm_copy(&mm_b.vm, &mm_a.vm) == 0 &&
              paging_spaces_fork(&mm_b, &mm_a) == 0,
          "a fork copies A into B");
    mmap_unlock(&mm_a);
    check(obj.spaces.count == 3 && !obj.spaces.mm[0] && obj.spaces.mm[2] == &mm_b,
          "B's place is after A's, where a zap that waited for A still comes");
    unmap_at(&mm_a, V0);
    unmap_at(&mm_b, V0);
    vm_file_reap();
    paging_zap_spaces(&obj.spaces, NULL, 0, 0);
    check(obj.spaces.count == 0, "both leave the list");
    vm_free(&mm_b.vm); /* the next fork copies into an empty space */
}

/** The list's contract, its first half: who joins, and what a zap does. */
static void list_join_rows(void)
{
    uint32_t za, zb, zc;

    mm_c.dir = &dir_c;
    mm_c.users = 1;
    proc_c.mm = &mm_c;
    proc_b.next = &proc_c;

    check(map_part(&mm_a, V0, &obj.part[0]) == 0 && map_part(&mm_a, V1, &obj.part[1]) == 0,
          "both parts are mapped in A");
    check(obj.spaces.count == 0, "a map adds no space");
    check(fault3(&mm_a), "three pages of the two parts fault in");
    check(obj.spaces.count == 1 && listed(&mm_a), "A's faults add it to the list once");

    mmap_write_lock(&mm_a);
    check(paging_fork_copy(&mm_a, &dir_b) == 0 && vm_copy(&mm_b.vm, &mm_a.vm) == 0 &&
              paging_spaces_fork(&mm_b, &mm_a) == 0,
          "a fork copies A into B");
    mmap_unlock(&mm_a);
    check(obj.spaces.count == 2 && listed(&mm_b) && (pte_of(&dir_b, V0) & PTE_P),
          "the fork adds B, which has A's entries of the object");

    za = mm_a.zaps;
    zb = mm_b.zaps;
    zc = mm_c.zaps;
    paging_zap_spaces(&obj.spaces, NULL, 0, 0);
    check(!pte_of(&dir_a, V0) && !pte_of(&dir_a, V0 + P) && !pte_of(&dir_a, V1) &&
              !pte_of(&dir_b, V0) && !pte_of(&dir_b, V1),
          "a zap of the list unmaps both parts' pages in A and B");
    check(mm_a.zaps == za + 1u && mm_b.zaps == zb + 1u && mm_c.zaps == zc,
          "it moves the counts of A and B, and leaves C, which is off the list, alone");
    check(obj.spaces.count == 2, "A and B, which still map the object, stay on the list");

    check(fault3(&mm_a), "the pages fault in again");
    paging_zap_spaces(&obj.spaces, &obj.part[0], 1, 1);
    check((pte_of(&dir_a, V0) & PTE_P) && !pte_of(&dir_a, V0 + P) && (pte_of(&dir_a, V1) & PTE_P),
          "a zap of the first part's second page unmaps that page alone");
}

/** The list's contract, its second half: who leaves it, and when. */
static void list_leave_rows(void)
{
    uint32_t za;

    unmap_at(&mm_b, V0);
    unmap_at(&mm_b, V1);
    vm_file_reap();
    paging_zap_spaces(&obj.spaces, NULL, 0, 0);
    check(obj.spaces.count == 1 && listed(&mm_a) && !listed(&mm_b),
          "B, its maps gone, leaves the list at the next zap");

    check(map_part(&mm_c, V0, &obj.part[0]) == 0 &&
              resolve_held(&mm_c, V0, 1, ~(uintptr_t)0) == 1 && obj.spaces.count == 2,
          "C maps and faults the object and joins the list");
    unmap_at(&mm_c, V0);
    vm_file_reap();
    mm_c.dir = NULL; /* as the last user's put leaves it */
    check(resolve_held(&mm_a, V0 + P, 1, ~(uintptr_t)0) == 1 && obj.spaces.count == 1 &&
              listed(&mm_a),
          "C, its last user gone, leaves the list at the next add");
    mm_c.dir = &dir_c;
    check(map_part(&mm_c, V0, &obj.part[0]) == 0 &&
              resolve_held(&mm_c, V0, 1, ~(uintptr_t)0) == 1 && obj.spaces.count == 2,
          "C joins again");
    unmap_at(&mm_c, V0);
    vm_file_reap();
    mm_c.dir = NULL;
    paging_zap_spaces(&obj.spaces, NULL, 0, 0);
    check(obj.spaces.count == 1 && listed(&mm_a), "C, its last user gone, leaves at the next zap");
    mm_c.dir = &dir_c;

    paging_zap_spaces(&obj.spaces, NULL, 0, 0);
    za = mm_a.zaps;
    obj.calls = 0;
    obj.zap_at = 1;
    check(resolve_held(&mm_a, V1 + 2 * P, 1, ~(uintptr_t)0) == 1 && obj.calls == 2 &&
              mm_a.zaps == za + 1u &&
              PTE_ADDR(pte_of(&dir_a, V1 + 2 * P)) == (uintptr_t)(DEV_FRAME + 10u) * PAGE_SIZE,
          "a fault whose call comes while the object is zapped through its list asks again");
    check(!mmap_held(&mm_a, 0), "no hold of the regions' lock is left");

    unmap_at(&mm_a, V0);
    unmap_at(&mm_a, V1);
    vm_file_reap();
    paging_spaces_free(&obj.spaces);
    check(obj.spaces.count == 0 && !obj.spaces.mm, "the list goes with the object");
    proc_b.next = NULL;
}

/* ---- the time of a purge and of a scan ---- */

/* The spaces, each with its threads on the process list, its regions, and
 * one region of one object's first part; the objects of four parts each,
 * as i915's four kinds of mapping, each mapped in one space. */
#define SPACES  64u
#define THREADS 4u
#define REGIONS 2000u
#define OBJECTS 64u
#define PARTS   4u
#define ANON    (WIN_BASE + 8 * SPAN) /* the regions, above the window */

/* An object of the timing rows: its parts, its list, and the frame its
 * page gives. */
struct tobj {
    int part[PARTS];
    struct vm_spaces spaces;
};

static struct tobj *tobjs;

/** The object of the timing rows a part of `data` belongs to. */
static struct tobj *towner(void *data)
{
    uint32_t i;

    for (i = 0; i < OBJECTS; i++) {
        if ((int *)data >= tobjs[i].part && (int *)data < tobjs[i].part + PARTS) {
            return &tobjs[i];
        }
    }
    return NULL;
}

/** One frame for every page of every object: the timing reads no data. */
static int tpage(void *data, uint32_t pgoff, uintptr_t *phys)
{
    (void)data;
    (void)pgoff;
    *phys = (uintptr_t)DEV_FRAME * PAGE_SIZE;
    return 0;
}

/** The list of the object a part belongs to. */
static struct vm_spaces *tspaces(void *data)
{
    return &towner(data)->spaces;
}

static const struct vm_device_ops t_ops = {tpage, part_put, NULL, 0, tspaces, 0};

struct host_timespec {
    long tv_sec;
    long tv_nsec;
};
extern int clock_gettime(int clock, struct host_timespec *ts);

/** The monotonic clock, in microseconds. */
static unsigned long long now_us(void)
{
    struct host_timespec ts;

    clock_gettime(1, &ts); /* CLOCK_MONOTONIC */
    return (unsigned long long)ts.tv_sec * 1000000ull + (unsigned long long)ts.tv_nsec / 1000u;
}

static struct mm *tmm;
static page_dir_t *tdirs;
static process_t *tprocs;

/** Map object `o`'s first part in space `s` and fault its first page:
 * 0, or -1. */
static int tmap(uint32_t s, uint32_t o)
{
    uintptr_t va = WIN_BASE + (uintptr_t)(o % 64u) * 8u * P;
    vma_t vma;
    int rc;

    k_memset(&vma, 0, sizeof(vma));
    vma.end = 4 * P;
    vma.prot = RW;
    vma.type = VM_SHARED;
    if (vm_device_map(&vma, &t_ops, &tobjs[o].part[0], VM_PROT_UC) != 0) {
        return -1;
    }
    rc = vm_insert_file(&tmm[s].vm, va, va + 4 * P, vma.prot, vma.type, vma.file, vma.pgoff);
    vm_file_put(vma.file);
    return rc != 0 || resolve_held(&tmm[s], va, 1, ~(uintptr_t)0) != 1 ? -1 : 0;
}

/** Fault every object in again, each in its space. */
static void tfault(void)
{
    uint32_t o;

    for (o = 0; o < OBJECTS; o++) {
        uintptr_t va = WIN_BASE + (uintptr_t)(o % 64u) * 8u * P;

        (void)resolve_held(&tmm[o % SPACES], va, 1, ~(uintptr_t)0);
    }
}

/** Zap object `o` as a purge did before, a walk of every space for each
 * part, or as it does now, one walk of its list. */
static void tpurge(uint32_t o, int listed_walk)
{
    uint32_t k;

    if (listed_walk) {
        paging_zap_spaces(&tobjs[o].spaces, NULL, 0, 0);
        return;
    }
    for (k = 0; k < PARTS; k++) {
        paging_zap_device(&tobjs[o].part[k], 0, 4);
    }
}

/** The microseconds of one purge of object 0 and of a scan that purges
 * every object, the old way and the new; the new walks fewer regions by
 * the number of spaces times the parts, and must take a tenth of the old's
 * time at most. Each zap must unmap its object's page. */
static void time_rows(void)
{
    unsigned long long t0, purge_old, purge_new, scan_old, scan_new;
    uint32_t s, t, r, o, mapped = 0;
    int ok = 1;

    tmm = calloc(SPACES, sizeof(*tmm));
    tdirs = calloc(SPACES, sizeof(*tdirs));
    tprocs = calloc(SPACES * THREADS, sizeof(*tprocs));
    tobjs = calloc(OBJECTS, sizeof(*tobjs));
    for (s = 0; s < SPACES; s++) {
        tmm[s].dir = &tdirs[s];
        tmm[s].users = THREADS;
        for (t = 0; t < THREADS; t++) {
            process_t *p = &tprocs[s * THREADS + t];

            p->mm = &tmm[s];
            p->next = proc_list;
            proc_list = p;
        }
        for (r = 0; r < REGIONS && ok; r++) {
            ok = vm_insert(&tmm[s].vm, ANON + (uintptr_t)r * 2u * P,
                           ANON + (uintptr_t)r * 2u * P + P, RW, VM_ANON) == 0;
        }
    }
    check(ok, "64 spaces of 2,000 regions each, with four threads apiece");
    for (o = 0; o < OBJECTS; o++) {
        mapped += tmap(o % SPACES, o) == 0;
    }
    check(mapped == OBJECTS, "64 objects, each mapped and faulted in one space");

    t0 = now_us();
    tpurge(0, 0);
    purge_old = now_us() - t0;
    ok = !pte_of(&tdirs[0], WIN_BASE);
    tfault();
    t0 = now_us();
    tpurge(0, 1);
    purge_new = now_us() - t0;
    ok = ok && !pte_of(&tdirs[0], WIN_BASE);
    tfault();
    t0 = now_us();
    for (o = 0; o < OBJECTS; o++) {
        tpurge(o, 0);
    }
    scan_old = now_us() - t0;
    for (o = 0; o < OBJECTS; o++) {
        ok = ok && !pte_of(&tdirs[o % SPACES], WIN_BASE + (uintptr_t)(o % 64u) * 8u * P);
    }
    tfault();
    t0 = now_us();
    for (o = 0; o < OBJECTS; o++) {
        tpurge(o, 1);
    }
    scan_new = now_us() - t0;
    for (o = 0; o < OBJECTS; o++) {
        ok = ok && !pte_of(&tdirs[o % SPACES], WIN_BASE + (uintptr_t)(o % 64u) * 8u * P);
    }
    printf("%s: purge of one object: %llu us in four walks of every space, %llu us in one walk "
           "of its list\n",
           NAME, purge_old, purge_new);
    printf("%s: scan of %u objects: %llu us in four walks of every space each, %llu us in one "
           "walk of each one's list\n",
           NAME, OBJECTS, scan_old, scan_new);
    check(ok, "each zap unmaps its object's page");
    check(scan_new * 10u <= scan_old, "a scan takes a tenth of the old time at most");

    proc_list = &proc_a;
    for (s = 0; s < SPACES; s++) {
        dir_free(&tdirs[s]);
        vm_free(&tmm[s].vm);
    }
    vm_file_reap();
    for (o = 0; o < OBJECTS; o++) {
        paging_spaces_free(&tobjs[o].spaces);
    }
    free(tobjs);
    free(tprocs);
    free(tdirs);
    free(tmm);
}

/** The protection keys are off. */
int fpu_pkeys(void)
{
    return 0;
}

/** PKRU with the keys off. */
uint32_t fpu_pkru(void)
{
    return 0;
}

/** No region here maps a disk file, whose mapping a pin would hold. */
int filemap_disk_pages(const struct vm_file *f)
{
    (void)f;
    return 0;
}

int main(void)
{
    model_start(NAME);
    list_fork_row();
    list_join_rows();
    list_leave_rows();
    time_rows();
    dir_free(&dir_c);
    vm_free(&mm_c.vm);
    return model_end();
}
