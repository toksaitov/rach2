/**
 * coredump_hosttest.c: the core file's regions, the wait for a process's
 * other threads to park, a thread's parking, and extended numbering.
 *
 * host-deps: tests/host/compat/vm_iter_host.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: rach2/sys/tick.c
 * host-deps: tests/host/compat/mmap_lock_host.c
 * host-deps: tests/host/compat/tasklist_none.c
 * host-cflags: -Wno-int-to-pointer-cast -Wno-pointer-to-int-cast
 *
 * `proc/coredump.c` is included whole. The writer keeps the file in memory,
 * holes as zeros. On a chosen call it replaces the model's region nodes and
 * frees the old ones, as another thread sharing the address space can
 * remove and replace mappings while the writer sleeps: the program
 * headers must still describe the regions as they were taken, each once,
 * and nothing may be read from the freed nodes, which AddressSanitizer
 * judges.
 *
 * The wait for the other threads is a model that parks them. The notes must
 * be built after it, with a status for the parked thread, whose registers are
 * read only once it has parked, and the file written after must record the
 * regions as the parked thread left them. An execve waiting for the dumping
 * thread ends the wait at once. A thread that parks saves its floating-point
 * state, marks itself parked and wakes the dumping thread before it waits,
 * and the wait goes on until the core is written.
 *
 * A region marked VM_PROT_DONTDUMP has a program header and none of its bytes,
 * unless it is the vDSO's.
 *
 * A page of a mapped file the process never touched is read for the file,
 * where one of anonymous memory is a hole. A hole goes on past the page
 * tables the process lacks, in pieces of at most 1 GiB, and ends where a table
 * begins, so that a region of 2.5 GiB with two pages takes few writes, and the
 * dump gives way after each.
 *
 * A step refused memory, the notes, the regions' array, the page of the copy or
 * the read of a page, is asked again after a wait that begins with no lock held
 * and no mark on the thread, and the file is the one a dump with memory writes;
 * a wait that ends in vain ends the dump with ENOMEM. A page that cannot be
 * read, for which no wait helps, is a hole.
 *
 * A process of 65533 inaccessible regions has 65534 program headers, which
 * the header's 16-bit field holds; one of 65534 or 65535 regions has
 * PN_XNUM there and its count in the sh_info of the one section header, at
 * the file's end, as ELF's extended numbering has it.
 */
#include "proc/coredump.c"

extern void *calloc(unsigned long count, unsigned long size);
extern void *realloc(void *ptr, unsigned long size);
extern void free(void *ptr);
extern int printf(const char *format, ...);

static struct cred self_cred;
static process_t self = {.cred = &self_cred};
static process_t sibling = {.cred = &self_cred};
static struct tgroup group;
static struct mm space;
static vma_t *model_regions;

/** Link the model's current allocation in address order. */
static void regions_link(void)
{
    uint32_t i;

    space.vm.first = space.vm.count ? model_regions : NULL;
    for (i = 0; i < space.vm.count; i++) {
        model_regions[i].next = i + 1 < space.vm.count ? &model_regions[i + 1] : NULL;
    }
}
struct percpu cpu_table[NR_CPUS] = {{.current = &self}};
process_t *proc_list = &self;
/** The core file `put` has written, `file_len` bytes in `file_cap`. */
static uint8_t *file;
static uint32_t file_len, file_cap;
/* Calls of put, the call that grows the regions (0 for none), and counts. */
static int writes, grow_at, waits, wakes, fpu_saves, give_ways, failures;
/* A region of the sparse row: its pages are `sparse_page`'s two, and the
 * page tables those have are all the process has. 0 in the other rows. */
static uintptr_t sparse;
#define SPARSE_SIZE 0xA0000000u /* 2.5 GiB */
#define SPARSE_LAST (SPARSE_SIZE - 3u * PAGE_SIZE)

/** Count and print a failure when `c` is false. */
#define CHECK(c, detail)                                 \
    do {                                                 \
        if (!(c)) {                                      \
            printf("coredump-test: fail: %s\n", detail); \
            failures++;                                  \
        }                                                \
    } while (0)

/* What a row refuses: the heap's `heap_refused`-th request from here, 0 for
 * none, and the next `reads_refused` reads of a page, each of which marks the
 * call; how many waits find memory, and how many reads after a refusal began
 * with the marks still set. */
static int heap_refused, reads_refused, turns, marked_reads;
/* The reads of the page at `bad_page` fail without a mark, 0 for none. */
static uintptr_t bad_page;

/** The kernel's allocator, from the C library, zeroed; NULL for the request the
 * row refuses. */
void *kmalloc(size_t size)
{
    if (heap_refused > 0 && --heap_refused == 0) {
        self.call_refused = CALL_REFUSED;
        return NULL;
    }
    return calloc(1, size);
}

/** The dump's wait for memory: `turns` find some. It begins with the marks of
 * the refusal off and no lock of the regions held. */
int mem_core_wait(uint64_t *since)
{
    (void)since;
    CHECK(!self.call_refused && !self.heap_refused && !self.frame_refused,
          "a wait begins with the marks off");
    CHECK(!mmap_held(&space, 0), "and without the regions' lock");
    return turns > 0 && turns-- > 0;
}

/** No child of the model's process has ended. */
void proc_children_usage(const struct tgroup *tg, struct child_usage *u)
{
    (void)tg;
    k_memset(u, 0, sizeof(*u));
}

/** Free a block from `kmalloc`. */
void kfree(void *p)
{
    free(p);
}

/** Count a save of the floating-point state; nothing is saved. */
void fpu_save(void *area)
{
    (void)area;
    fpu_saves++;
}

/** Count a wake, which must be on the process's `gone` queue. */
void wq_wake_all(wait_queue_t *wq)
{
    CHECK(wq == &group.gone, "a wake of the core is on its process's queue");
    wakes++;
}

/** Zero the registers of `t`. The rows judge the regions, so the registers
 * are zeros and no floating-point note is written. Another thread's
 * registers are read only while it is parked, or waits in an execve for the
 * dumping thread, when its saved state does not change. */
void arch_regs_get(const struct process *t, unsigned long *r)
{
    CHECK(t != &sibling || sibling.core_parked || group.exec_task == &sibling,
          "another thread's registers are read only once it has parked");
    k_memset(r, 0, ARCH_GREGS * sizeof(unsigned long));
}

/** The size of the floating-point notes of a thread: none. */
uint32_t arch_core_fp_size(void)
{
    return 0;
}

/** Write no floating-point notes. */
void arch_core_fp_notes(uint8_t **p, const struct process *t)
{
    (void)p;
    (void)t;
}

/** No region of the model maps the vDSO, so none is its data page. */
int vdso_is_data(const struct vm_file *f)
{
    (void)f;
    return 0;
}

/* The file of the vDSO, which a row has a region map. */
static struct vm_file vdso_file;

/** The name of a region of the vDSO's file, NULL for any other. */
const char *vdso_region_name(const struct vm_file *f)
{
    return f == &vdso_file ? "[vdso]" : NULL;
}

/** Count a point where the dump gives way. */
void sched_give_way(void)
{
    give_ways++;
}

/** The end of the span around `va` whose page tables the process lacks, a
 * table at a time; `va` where it has one, as it has everywhere but in the
 * sparse region. */
uintptr_t mmu_user_skip(page_dir_t *dir, uintptr_t va, uintptr_t end)
{
    uintptr_t table = va & ~(MMU_TABLE_SPAN - 1);

    (void)dir;
    while (sparse && va < end && table != sparse &&
           table != ((sparse + SPARSE_LAST) & ~(MMU_TABLE_SPAN - 1))) {
        table += MMU_TABLE_SPAN;
        va = table;
    }
    return va;
}

/** Whether the process has the page at `addr`: 1 for every page of a region
 * but the second page of a longer one, and 0 for that page and outside every
 * region; in the sparse region, 1 for its first page and that at
 * SPARSE_LAST. */
int paging_user_backed(page_dir_t *dir, uintptr_t addr)
{
    uint32_t i;

    (void)dir;
    if (sparse) {
        return addr == sparse || addr == sparse + SPARSE_LAST;
    }
    for (i = 0; i < space.vm.count; i++) {
        if (addr >= model_regions[i].start && addr < model_regions[i].end) {
            return addr - model_regions[i].start != PAGE_SIZE;
        }
    }
    return 0;
}

/** A page's bytes are the low byte of its page number. A read the row refuses
 * is -ENOMEM and marks the call, and that of `bad_page` only fails. */
int paging_access(struct mm *mm, uintptr_t addr, void *buf, uint32_t len, int write)
{
    (void)mm;
    (void)write;
    marked_reads += self.call_refused != 0 || self.frame_refused != 0;
    if (addr == bad_page && bad_page) {
        return -EIO;
    }
    if (reads_refused > 0) {
        reads_refused--;
        self.call_refused = CALL_PAGE;
        self.frame_refused = 1;
        return -ENOMEM;
    }
    k_memset(buf, (int)((addr >> 12) & 0xFFu), len);
    return 0;
}

/** Put `count` regions of a page each, readable and writable, from
 * 0x08048000 a page apart, the third of two pages and the fourth
 * inaccessible, in the model's node allocation. */
static void regions_set(uint32_t count)
{
    uint32_t i;
    uint32_t at = 0x08048000u;

    free(model_regions);
    model_regions = calloc(count + 1u, sizeof(vma_t));
    space.vm.cap = count + 1u;
    space.vm.count = count;
    for (i = 0; i < count; i++) {
        model_regions[i].start = at;
        model_regions[i].end = at + (i == 2 ? 2u : 1u) * PAGE_SIZE;
        model_regions[i].prot = i == 3 ? 0u : VM_PROT_READ | VM_PROT_WRITE;
        model_regions[i].type = VM_ANON;
        at = model_regions[i].end + PAGE_SIZE;
    }
    regions_link();
}

/** Replace the nodes with a larger allocation, freeing the old one. */
static void regions_grow(void)
{
    uint32_t count = space.vm.count;
    vma_t *more = calloc(count + 2u, sizeof(vma_t));

    k_memcpy(more, model_regions, count * sizeof(vma_t));
    more[count].start = 0x70000000u;
    more[count].end = 0x70001000u;
    more[count].prot = VM_PROT_READ;
    more[count].type = VM_ANON;
    free(model_regions);
    model_regions = more;
    space.vm.cap = count + 2u;
    space.vm.count = count + 1u;
    regions_link();
}

/** The writer: append `len` bytes of `buf` to `file`, or zeros for a hole
 * when `buf` is NULL, growing the regions on the call `grow_at`. Returns 0,
 * or -ENOMEM when the file cannot grow. */
static int32_t put(void *ctx, const void *buf, uint32_t len)
{
    uint8_t *more;

    (void)ctx;
    if (++writes == grow_at) {
        regions_grow();
    }
    if (file_len + len > file_cap) {
        uint32_t cap = file_cap ? file_cap : 4096u;

        while (cap < file_len + len) {
            cap *= 2u;
        }
        more = realloc(file, cap);
        if (!more) {
            return -ENOMEM;
        }
        file = more;
        file_cap = cap;
    }
    if (buf) {
        k_memcpy(file + file_len, buf, len);
    } else {
        k_memset(file + file_len, 0, len);
    }
    file_len += len;
    return 0;
}

/** The waits of the core: the dumping thread's for the other threads, which
 * the model parks, the one that finishes an mmap first; and a parked
 * thread's for the core, which the model writes. */
int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    CHECK(wq == &group.gone, "a wait of the core is on its process's queue");
    waits++;
    if (cond == core_parked_all) {
        if (!cond(arg)) {
            regions_grow();
            sibling.core_parked = 1;
        }
        CHECK(cond(arg), "the wait ends when the other threads have parked");
        return 0;
    }
    CHECK(cond == core_done && self.core_parked && fpu_saves == 1 && wakes == 1,
          "a parked thread has saved its state and woken the dumping thread");
    CHECK(!cond(arg), "its wait goes on while the core is being written");
    group.core_dumping = 0;
    CHECK(cond(arg), "its wait ends when the core is written");
    return 0;
}

/** The little-endian 16-bit field at `off` of the file. */
static uint32_t get16(uint32_t off)
{
    uint16_t v;

    k_memcpy(&v, file + off, sizeof(v));
    return v;
}

/** The little-endian 32-bit field at `off` of the file. */
static uint32_t get32(uint32_t off)
{
    uint32_t v;

    k_memcpy(&v, file + off, sizeof(v));
    return v;
}

/** Empty the file and grow the regions at write `grow`. */
static void file_reset(int grow)
{
    free(file);
    file = NULL;
    file_len = file_cap = 0;
    writes = 0;
    grow_at = grow;
}

/** Write a core file of the model with notes of 20 bytes, the regions
 * growing at write `grow`; its result. */
static int32_t dump(int grow)
{
    static const uint8_t notes[20] = {5};

    file_reset(grow);
    return core_write(put, NULL, notes, sizeof(notes), 0xFFFFFFFFu);
}

/** Whether program header `i` of the file is a load of the model's region
 * `r` as it was set, at file offset `off`, and the offset after it. */
static int load_is(uint32_t i, uint32_t r, uint32_t *off)
{
    uint32_t ph = 52u + 32u * i;
    uint32_t start = 0x08048000u + 2u * PAGE_SIZE * r + (r > 2 ? PAGE_SIZE : 0u);
    uint32_t mem = (r == 2 ? 2u : 1u) * PAGE_SIZE;
    uint32_t filesz = r == 3 ? 0u : mem;
    int ok = get32(ph) == PT_LOAD && get32(ph + 4) == *off && get32(ph + 8) == start &&
             get32(ph + 16) == filesz && get32(ph + 20) == mem &&
             get32(ph + 24) == (r == 3 ? 0u : (uint32_t)(PF_R | PF_W));

    *off += filesz;
    return ok;
}

/**
 * The regions are taken once: the array grows and is freed at the first
 * program header of a load, and the file still has four loads, with the
 * pages of the three readable regions, the missing page a hole, and none of
 * the inaccessible one.
 */
static void regions_taken_once(void)
{
    uint32_t off = 4096u;
    uint32_t i;

    regions_set(4);
    CHECK(dump(3) == 0, "the file is written while the regions grow");
    CHECK(get16(44) == 5, "the header counts the note and the four regions taken");
    for (i = 0; i < 4; i++) {
        CHECK(load_is(i + 1u, i, &off), "each load describes its region as it was taken");
    }
    CHECK(file_len == off, "the file ends with the last readable region's pages");
    CHECK(file[4096] == 0x48 && file[8192] == 0x4A && file[12288] == 0x4C,
          "a page the process has is written");
    CHECK(file[16384] == 0 && file[20479] == 0, "and a page it never touched is a hole");
}

/** A page of a mapped file the process never touched is read for the file,
 * where the same page of anonymous memory is a hole. */
static void file_pages_read(void)
{
    static struct vm_file mapped;

    regions_set(4);
    model_regions[2].file = &mapped;
    CHECK(dump(0) == 0, "the file of a region of a mapped file is written");
    CHECK(file[16384] == 0x4D && file[20479] == 0x4D,
          "a page of a mapped file the process never touched is read from the file");
}

/** A region marked VM_PROT_DONTDUMP keeps its header, its size among it, and
 * has none of its bytes in the file; the vDSO's region has them all the
 * same. */
static void marked_left_out(void)
{
    uint32_t second = 52u + 2u * 32u, third = 52u + 3u * 32u;

    regions_set(4);
    model_regions[1].prot |= VM_PROT_DONTDUMP;
    model_regions[2].prot |= VM_PROT_DONTDUMP;
    model_regions[2].file = &vdso_file;
    CHECK(dump(0) == 0 && get16(44) == 5, "the file of a marked region is written");
    CHECK(get32(second + 16) == 0 && get32(second + 20) == PAGE_SIZE,
          "a marked region has its size and no bytes");
    CHECK(get32(third + 4) == 8192 && get32(third + 16) == 2u * PAGE_SIZE,
          "the vDSO's has its bytes whatever its mark");
    CHECK(file_len == 16384 && file[4096] == 0x48 && file[8192] == 0x4C,
          "and the pages behind a marked region take its place");
}

/** Whether the file is the one `regions_set(4)` gives with memory. */
static int file_whole(void)
{
    return file_len == 20480u && get16(44) == 5 && file[4096] == 0x48 && file[8192] == 0x4A &&
           file[12288] == 0x4C && file[16384] == 0;
}

/** A dump refused memory once, at each request of the heap in turn and at the
 * read of a page, waits and writes the whole file; a wait that ends in vain is
 * ENOMEM, and never a hole where the process has a page. */
static void refused_waits(void)
{
    uint32_t size;
    uint8_t *notes;
    int n;

    for (n = 1; n < 16; n++) {
        regions_set(4);
        heap_refused = n;
        turns = 1;
        CHECK(dump(0) == 0 && file_whole(), "a dump the heap refuses once is whole");
        if (heap_refused > 0) {
            break;
        }
        CHECK(turns == 0, "once it has waited");
    }
    CHECK(n == 5, "the array of the regions and a page for each of three have been refused");
    heap_refused = 1;
    turns = 0;
    CHECK(dump(0) == -ENOMEM && file_len == 0, "one whose wait ends in vain is ENOMEM");
    heap_refused = turns = 1;
    notes = core_notes(SIGABRT, &size);
    CHECK(notes && turns == 0, "the notes wait for their room");
    kfree(notes);
    heap_refused = 1;
    CHECK(!core_notes(SIGABRT, &size), "and are NULL when the wait ends in vain");
    reads_refused = turns = 3;
    marked_reads = 0;
    CHECK(dump(0) == 0 && file_whole() && turns == 0, "a page refused three times is written");
    CHECK(marked_reads == 0, "and each read of it begins with the marks off");
    reads_refused = 3;
    turns = 2;
    CHECK(dump(0) == -ENOMEM && file_len == 4096, "one the wait finds no memory for ends the file");
    reads_refused = 0;
    bad_page = 0x08048000u;
    turns = 1;
    CHECK(dump(0) == 0 && file_len == 20480u && file[4096] == 0 && file[8192] == 0x4A && turns == 1,
          "a page that cannot be read is a hole, and nothing waits");
    bad_page = 0;
    turns = 0;
}

/* What `put_sparse` has seen: the bytes so far, the largest hole, the
 * places of the last pages written, and how many. */
static uint64_t sparse_len, sparse_at[8];
static uint32_t sparse_hole;
static int sparse_pages;

/** A writer that keeps no bytes: the place of each whole page written and
 * the largest hole. */
static int32_t put_sparse(void *ctx, const void *buf, uint32_t len)
{
    (void)ctx;
    writes++;
    if (!buf && len > sparse_hole) {
        sparse_hole = len;
    }
    if (buf && len == PAGE_SIZE) {
        sparse_at[sparse_pages++ & 7] = sparse_len;
    }
    sparse_len += len;
    return 0;
}

/**
 * A region of 2.5 GiB with a page at its start and one near its end is
 * written with a step for each page of those two pages' tables and one for each
 * 1 GiB of the rest, the pages at their places and the length whole, and
 * the dump gives way after each step.
 */
static void sparse_region_steps(void)
{
    static const uint8_t notes[20] = {5};
    uint32_t tables = 2u * (uint32_t)(MMU_TABLE_SPAN / PAGE_SIZE);

    regions_set(1);
    sparse = 0x10000000u;
    model_regions[0].start = sparse;
    model_regions[0].end = sparse + SPARSE_SIZE;
    writes = give_ways = 0;
    CHECK(core_write(put_sparse, NULL, notes, sizeof(notes), 0xFFFFFFFFu) == 0,
          "the file of a sparse region is written");
    CHECK(sparse_len == 4096u + (uint64_t)SPARSE_SIZE, "and has the region's whole length");
    CHECK(sparse_pages == 2 && sparse_at[0] == 4096u && sparse_at[1] == 4096u + SPARSE_LAST,
          "with the pages it has at their places");
    CHECK(writes < (int)tables + 16, "missing page tables are passed in few steps");
    CHECK(sparse_hole == CORE_HOLE_MAX, "a hole is written in pieces of at most 1 GiB");
    CHECK(give_ways >= writes - 5 && give_ways <= writes,
          "and the dump gives way after each page and each hole");
    sparse = 0;
}

/**
 * The notes are built after the other threads park: the wait comes first,
 * the notes have a status for the parked thread, and a region it mapped
 * before it parked is in the file written after. An execve waiting for the
 * dumping thread ends the wait at once.
 */
static void threads_park_first(void)
{
    uint32_t one = core_note_bytes(sizeof(struct core_prstatus));
    uint32_t rest =
        core_note_bytes(sizeof(struct core_prpsinfo)) + core_note_bytes(sizeof(space.auxv));
    uint8_t *notes;
    uint32_t size = 0;

    regions_set(4);
    self.next = self.group_link.next = &sibling;
    sibling.state = PROC_BLOCKED;
    sibling.kernel_stack = 0x1000u;
    sibling.core_parked = 0;
    group.exec_task = NULL;
    waits = 0;
    notes = core_notes(SIGABRT, &size);
    CHECK(notes && waits == 1 && sibling.core_parked,
          "the dumping thread waits for the other threads to park");
    CHECK(size == 2u * one + rest, "and the notes have a status for each thread");
    file_reset(0);
    CHECK(notes && core_write(put, NULL, notes, size, 0xFFFFFFFFu) == 0 && get16(44) == 6,
          "the file has the region a thread mapped before it parked");
    kfree(notes);
    regions_set(4);
    sibling.core_parked = 0;
    group.exec_task = &sibling;
    waits = 0;
    notes = core_notes(SIGABRT, &size);
    CHECK(notes && waits == 1 && !sibling.core_parked && space.vm.count == 4,
          "an execve waiting for the dumping thread ends the wait at once");
    kfree(notes);
    self.next = self.group_link.next = NULL;
    group.exec_task = NULL;
}

/** A thread parks for the core and goes on once it is written, and a release
 * lets the parked threads go. */
static void thread_parks(void)
{
    group.core_dumping = 1;
    fpu_saves = wakes = waits = 0;
    core_park();
    CHECK(waits == 1 && !self.core_parked && !group.core_dumping,
          "a parked thread is no longer parked once the core is written");
    group.core_dumping = 1;
    wakes = 0;
    core_release();
    CHECK(!group.core_dumping && wakes == 1, "a release clears the dump and wakes the threads");
}

/** Put `count` inaccessible regions of a page each, a page apart, in the
 * address space's array; the file has no bytes of them. */
static void regions_none(uint32_t count)
{
    uint32_t i;

    free(model_regions);
    model_regions = calloc(count, sizeof(vma_t));
    space.vm.cap = count;
    space.vm.count = count;
    for (i = 0; i < count; i++) {
        model_regions[i].start = 0x08048000u + 2u * PAGE_SIZE * i;
        model_regions[i].end = model_regions[i].start + PAGE_SIZE;
        model_regions[i].type = VM_ANON;
    }
    regions_link();
}

/**
 * The ELF header's count of program headers, its section headers, and the
 * size of the file, of a process of `count` inaccessible regions: the note's
 * header and a load's each, the section header at the file's end with the
 * whole count when there are PN_XNUM or more, and nothing more.
 */
static void numbering(uint32_t count)
{
    uint32_t phnum = count + 1u;
    uint32_t data = (52u + 32u * phnum + 20u + 4095u) & ~4095u;
    int ext = phnum >= 0xFFFFu;

    regions_none(count);
    CHECK(dump(0) == 0, "a process of many regions leaves its file");
    CHECK(get16(44) == (ext ? 0xFFFFu : phnum), "the header's count of program headers");
    CHECK(get32(32) == (ext ? data : 0u) && get16(46) == (ext ? 40u : 0u) &&
              get16(48) == (ext ? 1u : 0u),
          "the header has a section header exactly when the count does not fit");
    CHECK(file_len == data + (ext ? 40u : 0u), "the file ends after the section header it has");
    if (ext && file_len == data + 40u) {
        CHECK(get32(data + 4) == 0 && get32(data + 20) == 1 && get32(data + 28) == phnum,
              "the section header is a null one with the count in sh_info");
    }
}

/** Set up the dumping thread and its process and run the rows; 0 when every
 * check passed, 1 otherwise. */
int main(void)
{
    self.pid = self.tgid = 3;
    self.tg = &group;
    self.mm = &space;
    self.state = PROC_RUNNING;
    self.kernel_stack = 0x2000u;
    group.leader = group.threads = &self;
    sibling.tg = &group;
    regions_taken_once();
    file_pages_read();
    marked_left_out();
    refused_waits();
    sparse_region_steps();
    threads_park_first();
    thread_parks();
    numbering(65533);
    numbering(65534);
    numbering(65535);
    free(file);
    free(model_regions);
    if (failures) {
        return 1;
    }
    printf("coredump-test: pass: the regions taken once, the pages of a mapped file, "
           "a marked region left out, the waits for memory, the steps over a sparse region, the "
           "wait for the threads to park, a thread's parking and the extended numbering\n");
    return 0;
}
