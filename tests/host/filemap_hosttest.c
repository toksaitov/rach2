/**
 * Host test of the mapped files of mm/filemap.c: shared anonymous memory,
 * `filemap_anon_shared`, against a mapping of an open file, `filemap_new`.
 *
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/kheap_host.c tests/host/compat/kirq_none.c
 * host-deps: tests/host/compat/spinlock_host.c
 * host-deps: tests/host/compat/reclaim_none.c tests/host/compat/rcu_none.c
 * host-deps: tests/host/compat/psi_none.c tests/host/compat/overlay_none.c
 * host-deps: rach2/sys/mm/kmap.c tests/host/compat/kmap_host.c
 * host-cflags: -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast
 *
 * filemap.c is included whole, so that a row reads the list of mappings.
 * The pages, the descriptors and the file systems are models; tmpfs gives
 * inode numbers from 41 on.
 *
 * The rows: shared anonymous memory is named "/dev/zero (deleted)", keeps
 * no descriptor, so that /proc/PID/maps finds no entry and no description
 * to name it by, has its own pages in memory and an inode number of the
 * mount of memfds, a new one for each; a mapping of a file has its
 * descriptor's copy and no such number; and the release of each takes it
 * off the list of mappings, frees shared anonymous memory's pages and gives
 * the file's descriptor back. A disk file's pages may hold stores only once
 * a shared mapping through a descriptor open for writing maps it: private
 * mappings and a shared one open only for reading leave it clear, a
 * writable one marks that file and not another of its bucket, and the
 * release of the last mapping of that file clears the mark.
 *
 * mincore(2) is told of the pages a file in memory's table has, and of those of
 * a disk file that its mappings share, that the file page cache has or that
 * the file's type counts, with no page lent or read.
 *
 * A fault finds a disk file's page in memory with no lock of the file, up to
 * the size a truncation under way has set. One that may not sleep reads a page
 * that is not there and adds it to the file's pages under the file's lock,
 * which it holds alone and gives back; one that may shares it with other faults
 * and never holds it alone but for a page that changes at each read. A hit in
 * the page cache supplies the page without reading the file or storing the
 * cached bytes again. A delayed write mark after truncation refuses both an
 * absent page and its replacement, so writeback leaves the regrown clean hole
 * unallocated.
 *
 * A fault that may sleep has the file cache read a page that is not in
 * memory, and waits for it with the file's lock let go, then finds the page
 * under the lock: a major fault when the cache lacked the page, a minor one
 * when another reader's read was under way. A page whose first wait was in
 * vain is read by the fault's own window, and one that window does not bring
 * is read by itself, whose error the fault gives. A truncation meanwhile
 * gives ENXIO; a writable shared mapping made meanwhile, a frame of the
 * file's own and not the cache's. The window is the page alone once the file
 * has missed often, and a thread that holds a file's lock already, which
 * whoever reads the page may wait for, reads it under the lock, as a fault that
 * may not sleep does.
 *
 * That read of a page by itself goes on with the file's lock let go, and leaves
 * a note on the file's record meanwhile. The model's read of the file runs
 * another party in its middle: a write, a truncation, one with growth after it
 * or a hole that reaches the page has it
 * read again, and one beside it does not; so does a store of another mapping
 * that is written back and whose page reclaim takes meanwhile. A page that
 * another fault brings first is used, and the frame read into goes back. A
 * second fault of the page waits for the first one's read, once, also when that
 * began since the second looked for it, and reads for itself when it brought
 * nothing. A page that changes at each read is read
 * under the lock at the third. No note and no frame is left over.
 *
 * The window a fault asks the cache for is the pages round its own up to those
 * in memory, with a mark, or what the region's advice or its text's protection
 * makes of it; and a fault that comes to a mark starts the next window without
 * a wait, but for a region read at random, a file stored into, a thread that
 * may not wait and where nothing is left to read.
 *
 * For a file stored into, or when the cache brings nothing, the fault reads a
 * run of pages round its own first, each into a frame of its own: 16 before it
 * at the most, up to the next page in memory or being read, as far as there are
 * frames, and the page alone once the file has missed often. A page of the run
 * that was written, cut off or brought by another meanwhile, or that the disk
 * could not give, is left out, and the others join the file's pages, with zeros
 * past the file's end; the fault's own is then read by itself. The model's file
 * of one page refuses such a run, so that its rows read the page by itself.
 * With --unlocked-only these rows and those before run alone.
 *
 * A record writes through a handle of its own, opened on the base mount at
 * its first writable shared mapping, and a dirty page keeps the record and
 * the handle until a write of it succeeds. A failed final write lets the
 * mapping and its descriptor go and leaves the page, its bit and the
 * handle, which sync(2), inside the mount, fsync, msync, the flusher and a
 * later release each write through, and which the record lets go with
 * itself once the page is clean; the failure is recorded in the file's
 * own error sequence, which each description of the file opened before its
 * first report reports once at its next fsync or MS_SYNC after any of those
 * retries. A release's or a
 * sync's success before a later release's failure keeps the later store,
 * in either order, and a truncation to zero takes the dirty page with the
 * rest. A descriptor write puts its bytes into a dirty page from its own
 * buffer, with no read of the file, so the page's write-back keeps the
 * write. A failed write on a mount whose device has gone drops the page;
 * the unmount of the base writes the page, drops it if the write fails and
 * lets the handle go, while the unmount of a bind the page was stored
 * through, or of any other mount, leaves both, so that a store whose write
 * failed with ENOSPC is written once space is freed. A handle that cannot
 * be opened fails the mapping. Two passes that fail on one file system
 * each record their failure, so a description that heard the one hears the
 * other.
 *
 * Reclaim takes a page out of the file's pages only when nothing but them
 * and the file cache holds its frame once every entry is gone. A page that a
 * fault found and has yet to map stays, so that a write of the file reaches
 * the mapping the fault then makes. A page no entry maps, which the page lists
 * do not have, leaves by a walk of its own, and never one that an entry maps, a
 * fault or a device holds, or a store made dirty until a pass has written it.
 * Reclaim takes no lock of the file, whoever has it, so other parties come in
 * its middle: a fault that finds the page and a store that marks it just before
 * it is taken, for both of which it stays, as it does while a write-back pass,
 * a write(2), a growth of the file or a read(2) is at its bytes, whose pass may
 * fail after. Its walk of a file's pages goes on where it ended. One pass of
 * the walk goes at a time, and another beside it ends no round. A memory
 * group's walk has a place of its own and leaves the machine's where it is.
 * With --idle-only the rows of these walks run alone.
 *
 * A pass cleans a page as Linux's write-back does, while a writable mapping
 * lives: it takes write access from the shared mapping's entry, and not a
 * private one's, under the file's lock, clears the bit and writes the page,
 * so a store after it faults and marks the page and the next pass writes
 * that store alone, and a pass with no store between writes nothing. A pass
 * between a fault's mark and its entry makes the store fault and mark
 * again; a failed write keeps the page for the next pass; and a page a
 * device holds keeps its bit, so each pass writes what the device stored,
 * until the pin goes.
 *
 * Returns 0 when every row passes, 1 otherwise.
 */

#include "mm/filemap.c"

extern int printf(const char *format, ...);

static int fails;

/** Count a failure and print `row` when `ok` is 0. */
static void check(int ok, const char *row)
{
    if (!ok) {
        printf("filemap-hosttest: fail: %s\n", row);
        fails++;
    }
}

struct percpu cpu_table[NR_CPUS];

/* The calls the release makes, which the rows count. */
static int shmem_frees, backing_releases, backing_holds;

/* The last inode number of the mount of memfds. */
static uint64_t memfd_ino = 40;
static struct vfs_mount memfd_mount;

/** The next inode number of the mount of memfds, which only it may take. */
uint64_t tmpfs_new_ino(struct vfs_mount *mnt)
{
    check(mnt == &memfd_mount, "an inode number is taken on the mount of memfds");
    return ++memfd_ino;
}

/** The mount of memfds. */
struct vfs_mount *vfs_memfd_mount(void)
{
    return &memfd_mount;
}

/** Count the release of shared anonymous memory's pages. */
void shmem_free(struct shmem *sh)
{
    (void)sh;
    shmem_frees++;
}

/** The service point between the words of a write-back pass: no other
 * thread waits here. */
void sched_service_point(void)
{}

/** Let go of a record's write-back list, which no fault of the rows fills,
 * as paging.c frees it. */
void paging_spaces_free(struct vm_spaces *s)
{
    kfree(s->mm);
    s->mm = NULL;
    s->count = 0;
    s->cap = 0;
}

/** Count the release of shared anonymous memory's pages that gives way. */
void shmem_free_yielding(struct shmem *sh)
{
    (void)sh;
    shmem_frees++;
}

/* The file whose mapping's description goes in `release_rows`, and
 * whether its record was gone from the buckets by then. */
static struct open_file *ends_ofd;
static int ends_mapped;

/** Count the release of a mapped file's descriptor. */
void fd_release_backing(fd_entry_t *e)
{
    fd_ofd_unref(e->ofd);
    backing_releases++;
    if (ends_ofd) {
        ends_mapped = filemap_disk_mapped(ends_ofd->vmnt, ends_ofd->ino);
    }
}

/** No mount is locked for a release. */
struct vfs_mount *fd_release_lock(const fd_entry_t *e)
{
    (void)e;
    return NULL;
}

/** No mapped file is a node of the KRFFS root. */
krffs_node_t *fd_root_node(const fd_entry_t *e)
{
    (void)e;
    return NULL;
}

/** Count a description reference, including sync's independent hold. */
void fd_ofd_ref(struct open_file *ofd)
{
    if (ofd) {
        backing_holds++;
    }
}

/** Drop a description reference without closing a mapping's descriptor. */
void fd_ofd_unref(struct open_file *ofd)
{
    if (ofd) {
        check(backing_holds > 0, "a description reference is owned before its put");
        backing_holds--;
    }
}

/* ---- a disk file's page, as the fault rows see it ---- */

/* Whether a fault may sleep, as one in a system call may. */
static int may_sleep;

/* The frame the allocator gives, the page that frame holds, the frame in
 * the file's pages (0 for none), and the depth of the file's lock as its holder
 * alone has it. */
#define MODEL_FRAME ((uintptr_t)0x5000u)
static uint8_t model_bytes[PAGE_SIZE];
static uintptr_t model_page;
static int file_locked;
/* Those who share the file's lock, and the askings for it, alone and to
 * share. */
static int file_shared, lock_takes, lock_shares;
static uint64_t model_size = 2 * PAGE_SIZE;
static int disk_writes, disk_error;
static uint8_t disk_bytes[PAGE_SIZE];
static struct vm_file *model_dead;
/* What another thread does once the file's lock is let go, run once: a
 * fault that waited for the lock, or a release that runs meanwhile. */
static void (*model_unlock_hook)(void);
/* What another thread does, once: before the next asking for the file's lock is
 * granted; as a fault takes a frame; just before the hold of the table's lock
 * in which reclaim takes a page; and as a processor maps a frame for its bytes.
 * */
static void (*model_ask_hook)(void);
static void (*model_alloc_hook)(void);
static void (*model_take_hook)(void);
static void (*model_map_hook)(void);
/* The lookups of the file's pages and those made under the file's lock, held or
 * shared; the additions, and those made under it; the references taken; and the
 * reads of the file, with those made under it. */
static int lookups, lookups_locked, adopts, adopts_file, refs, reads, reads_locked;
static int adopt_runs;
/* Whether the page cache has the page, its reads and stores, and those of the
 * stores that kept the fault's own frame. */
static int model_cached, cache_reads, cache_stores, cache_keeps;

/* The frame another fault reads the page into, and what it holds. */
#define MODEL_OTHER ((uintptr_t)0x6000u)
static uint8_t other_bytes[PAGE_SIZE];
/* The frames given out less those given back, the last given back, and the next
 * askings for a frame, and for a temporary mapping of one, to refuse. */
static int frames_out, frames_refused, maps_refused;
static uintptr_t frame_freed;

/* The references that a lookup of MODEL_FRAME and of MODEL_OTHER in the file's
 * pages took, less those given back. */
static uint32_t lent_refs[2];

/** Run what `*hook` names, once. */
static void model_runs(void (**hook)(void))
{
    void (*fn)(void) = *hook;

    *hook = NULL;
    if (fn) {
        fn();
    }
}

/** Whether anyone holds the file's lock or shares it. */
static int file_held(void)
{
    return file_locked > 0 || file_shared > 0;
}

/* The free frames, which the rows of a run move, and the marks above them. */
static size_t model_free = 1000;
#define MODEL_MIN  ((size_t)100)
#define MODEL_HIGH ((size_t)200)

/** The free frames of the model. */
size_t frame_free_count(void)
{
    return model_free;
}

/** The min mark. */
size_t mem_wmark_min(void)
{
    return MODEL_MIN;
}

/** The high mark. */
size_t mem_wmark_high(void)
{
    return MODEL_HIGH;
}

/* The file of the rows of a run, while `many` is set, which has a frame for
 * each page: the byte each page of the file is full of on the disk, the frame
 * in the file's pages, 0 for none, and the frames, with their bytes and the
 * references of each. */
#define MANY_PAGES  48u
#define MANY_FRAMES 64u
#define MANY_BASE   ((uintptr_t)0x100000u)
static int many;
static uint8_t many_file[MANY_PAGES];
static uintptr_t many_page[MANY_PAGES];
static uint8_t many_bytes[MANY_FRAMES][PAGE_SIZE];
static int many_refs[MANY_FRAMES];

/** The place of `phys` among the frames of that file. */
static uint32_t many_at(uintptr_t phys)
{
    uint32_t i = (uint32_t)((phys - MANY_BASE) / PAGE_SIZE);

    check(phys >= MANY_BASE && i < MANY_FRAMES, "a frame of the run's rows is one of theirs");
    return i < MANY_FRAMES ? i : 0;
}

/** A free frame of that file's, full of bytes that nobody wrote. */
static uintptr_t many_alloc(void)
{
    uint32_t i;

    for (i = 0; i < MANY_FRAMES && many_refs[i] != 0; i++) {
    }
    check(i < MANY_FRAMES, "the rows of a run have a frame left");
    if (i == MANY_FRAMES) {
        return 0;
    }
    many_refs[i] = 1;
    model_free--;
    k_memset(many_bytes[i], 0xEE, PAGE_SIZE);
    return MANY_BASE + (uintptr_t)i * PAGE_SIZE;
}

/** MODEL_FRAME, or 0 while `frames_refused` lasts. */
uintptr_t alloc_user_frame(void)
{
    model_runs(&model_alloc_hook);
    if (frames_refused > 0) {
        frames_refused--;
        return 0;
    }
    frames_out++;
    return many ? many_alloc() : MODEL_FRAME;
}

/** The bytes of a model frame, or NULL for no such frame. */
static uint8_t *frame_bytes(uintptr_t phys)
{
    if (many) {
        return many_bytes[many_at(phys)];
    }
    return phys == MODEL_FRAME ? model_bytes : phys == MODEL_OTHER ? other_bytes : NULL;
}

/* The type of the model's mounts. */
static const struct vfs_type model_type = {.name = "model"};

/** An empty mount of the model's type. */
static void model_mount(struct vfs_mount *mnt)
{
    k_memset(mnt, 0, sizeof(*mnt));
    mnt->type = &model_type;
}

/** Take the file's lock alone, which waits for those who share it. */
void vfs_node_lock(const struct vfs_ref *ref)
{
    (void)ref;
    model_runs(&model_ask_hook);
    check(file_shared == 0, "nobody takes the file's lock alone while it is shared");
    lock_takes++;
    file_locked++;
}

/** Share the file's lock, which waits for who has it alone. */
void vfs_node_share(const struct vfs_ref *ref)
{
    (void)ref;
    model_runs(&model_ask_hook);
    check(file_locked == 0, "nobody shares the file's lock while another has it alone");
    check(current_proc->file_locks == 0 && current_proc->ns_locks == 0,
          "nor with a lock of a file or a mount's namespace");
    lock_shares++;
    file_shared++;
}

/** Give a share of the file's lock back. */
void vfs_node_unshare(const struct vfs_ref *ref)
{
    (void)ref;
    check(file_shared > 0, "a share is given back once");
    file_shared--;
}

static int put_off; /* the holds that put a writer's write-back off */

/** Count such a hold: its end, which may write, comes with no file locked. */
void writeback_put_off(int by)
{
    put_off += by;
    check(put_off >= 0 && (by > 0 || put_off > 0 || !file_held()),
          "a write-back put off is made with the file's lock let go");
}

/* The mapping whose pages the row's walk of reclaim looks at, or NULL. */
static const struct filemap *walk_of;

/* The clock. */
static uint64_t model_ticks;

/** The model's tick. */
uint64_t tick_count(void)
{
    return model_ticks;
}

/* Reclaim's view of the model frame: the region of its first record, the
 * entries that map it, its references, those of the entries among them,
 * whether the file cache's is one, and the evictions remembered. */
static vma_t reclaim_region;
static uint32_t reclaim_entries, reclaim_refs;
static int reclaim_cached, reclaim_remembered;

/** The region of the frame's first record. */
vma_t *vm_find(vm_space_t *vm, uintptr_t addr)
{
    (void)vm;
    (void)addr;
    return &reclaim_region;
}

/** Reclaim's walks: the first asks what the frame's first record maps, and
 * the second takes every entry with its reference. */
int rmap_unmap_as(uintptr_t phys,
                  int (*take)(struct mm *mm, uintptr_t va, uintptr_t phys, uint32_t *left,
                              void *arg),
                  void *arg, int *freed)
{
    static struct mm mm;
    uint32_t left = 1;

    if (freed) {
        *freed = 0;
    }
    if (take != paging_take_disk) {
        return take(&mm, reclaim_region.start, phys, &left, arg);
    }
    check(!walk_of || (walk_of->holds == 2 && walk_of->vf.refs == 1),
          "a walk holds the mapping and takes no reference, which could be the last");
    reclaim_refs -= reclaim_entries;
    reclaim_entries = 0;
    return RMAP_UNMAPPED;
}

/** The references of the model frame. */
uint32_t paging_frame_refs(uintptr_t phys)
{
    (void)phys;
    return reclaim_refs;
}

/** Drop a reference of the model frame: those left. */
uint32_t paging_unref_left(uintptr_t phys)
{
    (void)phys;
    return --reclaim_refs;
}

/* Set to have the file cache let the model frame go, with its reference, as it
 * is asked whether it has it, as its own scan on another processor may. */
static int reclaim_uncaches;

/** Whether the file cache keeps the model frame: `reclaim_cached`. */
int filecache_holds(const struct vfs_mount *mnt, uint64_t ino, uint32_t pgoff, uintptr_t phys)
{
    (void)mnt;
    (void)ino;
    (void)pgoff;
    (void)phys;
    if (reclaim_uncaches && reclaim_cached) {
        reclaim_uncaches = reclaim_cached = 0;
        reclaim_refs--;
    }
    return reclaim_cached;
}

/** Drop the file cache's reference of the model frame, if it is one: whether it
 * was the last. */
int filecache_give(const struct vfs_mount *mnt, uint64_t ino, uint32_t pgoff, uintptr_t phys)
{
    if (!filecache_holds(mnt, ino, pgoff, phys)) {
        return 0;
    }
    reclaim_cached = 0;
    return --reclaim_refs == 0;
}

/** Take the model page out of the file's pages, which only reclaim does, when
 * `may` lets it in the hold that takes it. */
int shmem_take(struct shmem *sh, uint32_t pgoff, uintptr_t phys,
               int (*may)(void *arg, uint32_t pgoff, uintptr_t phys), void *arg)
{
    (void)sh;
    model_runs(&model_take_hook);
    if (model_page != phys || !may(arg, pgoff, phys)) {
        return 0;
    }
    model_page = 0;
    return 1;
}

/* The page of the table that the model frame is; those before it are holes. */
static uint32_t model_at;

/** The walk of a table, which has the model frame alone, as page `model_at`:
 * one look for each entry. */
uintptr_t shmem_next(struct shmem *sh, uint32_t *pgoff, uint32_t *looks)
{
    (void)sh;
    for (; *pgoff <= model_at && *looks != 0; ++*pgoff) {
        --*looks;
        if (*pgoff == model_at && model_page) {
            return model_page;
        }
    }
    return 0;
}

/* What another processor does while a pass of the walk is in the file, once. */
static void (*model_walk_hook)(void);

/** Whether an entry maps the model frame. */
int rmap_mapped(uintptr_t phys)
{
    (void)phys;
    model_runs(&model_walk_hook);
    return reclaim_entries != 0;
}

/* The frames whose last entry went. */
static uint64_t reclaim_unmapped;

/** The lists' events, of which the walk reads one. */
void lru_counts(struct lru_counts *c)
{
    c->unmapped = reclaim_unmapped;
}

/** Count an eviction remembered. */
void lru_remember(uint32_t a, uint32_t b, uint32_t bits)
{
    (void)a;
    (void)b;
    (void)bits;
    reclaim_remembered++;
}

/** Give the file's lock back, and once it is free run what waited for it
 * (`model_unlock_hook`). */
void vfs_node_unlock(const struct vfs_ref *ref)
{
    (void)ref;
    file_locked--;
    if (file_locked == 0) {
        model_runs(&model_unlock_hook);
    }
}

/* The model file's inode number, for the calls that ask it of the file. */
static uint64_t model_ino;

/** The current file size, which a truncation row changes. */
int vfs_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    (void)mnt;
    (void)node;
    k_memset(st, 0, sizeof(*st));
    st->size = model_size;
    st->ino = model_ino;
    return 0;
}

/** The frame in the file's pages, counted with the locks it was found under. */
uintptr_t shmem_resident(struct shmem *sh, uint32_t pgoff)
{
    (void)sh;
    lookups++;
    lookups_locked += file_held();
    if (many) {
        return pgoff < MANY_PAGES ? many_page[pgoff] : 0;
    }
    return model_page;
}

/** Which pages of a run the file's pages have, a bit each. */
uint32_t shmem_resident_run(struct shmem *sh, uint32_t first, uint32_t count)
{
    uint32_t i, have = 0;

    (void)sh;
    check(count <= 32u, "a run of at most 32 pages is asked for");
    for (i = 0; i < count; i++) {
        have |=
            (uint32_t)((many ? first + i < MANY_PAGES && many_page[first + i] : model_page) != 0)
            << i;
    }
    return have;
}

/** The size of the file's pages, by which they are lent with no lock of the
 * file. */
uint64_t shmem_size(const struct shmem *sh)
{
    return sh->size;
}

/** Set it. */
void shmem_size_set(struct shmem *sh, uint64_t size)
{
    check(file_held(), "the size of the file's pages follows the file's under the file's lock");
    sh->size = size;
}

/** Whether the file's pages have a frame. */
int shmem_incore(struct shmem *sh, uint32_t pgoff)
{
    (void)sh;
    (void)pgoff;
    return model_page != 0;
}

/** `shmem_resident` of each page, with a reference for the mapping, but of none
 * past the size of the file's pages when `sized`. */
uint32_t shmem_lend_run(struct shmem *sh, uint32_t first, uint32_t count, int sized,
                        uintptr_t *phys)
{
    uint32_t i, have = 0;

    for (i = 0; i < count; i++) {
        phys[i] = sized && (uint64_t)(first + i) * PAGE_SIZE >= sh->size
                      ? 0
                      : shmem_resident(sh, first + i);
        have |= (uint32_t)(phys[i] != 0) << i;
        if (phys[i] && !many) {
            lent_refs[phys[i] == MODEL_OTHER]++;
            reclaim_refs++;
        }
    }
    frame_ref_some(phys, have, 1);
    return have;
}

/** Nothing: one thread needs no lock of the table's. */
void shmem_init(struct shmem *sh)
{
    (void)sh;
}

/** Count a mapping that comes, or goes with `on` 0. */
void shmem_map_count(struct shmem *sh, int on)
{
    sh->maps += on ? 1u : 0u - 1u;
}

/** Take the count of a writable mapping back. */
void shmem_unmap_writable(struct shmem *sh)
{
    sh->writable--;
}

/** Fail the row: no file in memory is cut. */
void paging_cut_spaces(struct vm_spaces *s, uint32_t first)
{
    (void)s;
    (void)first;
    check(0, "unexpected cut of a file in memory");
}

static struct shmem *punched; /* the pages last punched, and the bytes */
static uint64_t punched_at, punched_len;

/** Note the bytes to be zeros in a file's pages. */
int shmem_punch(struct shmem *sh, uint64_t off, uint64_t len)
{
    punched = sh;
    punched_at = off;
    punched_len = len;
    return 0;
}

/** Add `phys` to the file's pages, counted with the locks held; its reference
 * becomes the file's. */
static uintptr_t model_adopt(uint32_t pgoff, uintptr_t phys)
{
    adopts++;
    adopts_file += file_held();
    if (many) {
        check(pgoff < MANY_PAGES && !many_page[pgoff], "a page joins the file's where none is");
        many_page[pgoff % MANY_PAGES] = phys;
        return phys;
    }
    model_page = phys;
    return phys;
}

/** `model_adopt` of a frame that keeps a mapping's reference beside the
 * file's. */
uintptr_t shmem_adopt(struct shmem *sh, uint32_t pgoff, uintptr_t phys)
{
    (void)sh;
    if (many) {
        many_refs[many_at(phys)]++;
    }
    return model_adopt(pgoff, phys);
}

/** `model_adopt` of each frame of `phys` that `which` names, in one run. */
uint32_t shmem_adopt_run(struct shmem *sh, uint32_t first, uint32_t which, uintptr_t *phys)
{
    uint32_t i;

    (void)sh;
    adopt_runs++;
    for (i = 0; i < 32u && which >> i != 0; i++) {
        if (which & (1u << i)) {
            phys[i] = model_adopt(first + i, phys[i]);
        }
    }
    return which;
}

/** Count a reference. */
void frame_ref(uintptr_t phys)
{
    refs++;
    if (many) {
        many_refs[many_at(phys)]++;
    }
}

/** `frame_ref` of each frame of `phys` that `which` names. */
void frame_ref_some(const uintptr_t *phys, uint32_t which, uint32_t refs_each)
{
    uint32_t i, n;

    for (i = 0; i < 32u; i++) {
        for (n = 0; (which & (1u << i)) && n < refs_each; n++) {
            frame_ref(phys[i]);
        }
    }
}

/** The page a model frame holds, or NULL while `maps_refused` lasts. */
void *kmap_temp(uintptr_t phys)
{
    if (maps_refused > 0) {
        maps_refused--;
        return NULL;
    }
    return frame_bytes(phys);
}

/** Nothing. */
void kunmap_temp(void *va)
{
    (void)va;
}

/* Whether a processor's own mapping (`kmap_cpu`) is held, which no write
 * of the file, a sleep in the kernel, may come under. */
static int cpu_mapped;

/** The page a model frame holds, as `kmap_temp` gives it; it never fails. */
void *kmap_cpu(uintptr_t phys, uint32_t *flags)
{
    *flags = 0;
    model_runs(&model_map_hook);
    check(frame_bytes(phys) && !cpu_mapped, "a processor maps one model frame at a time");
    cpu_mapped = 1;
    return frame_bytes(phys);
}

/** End what `kmap_cpu` mapped. */
void kunmap_cpu(void *va, uint32_t flags)
{
    (void)va;
    (void)flags;
    cpu_mapped = 0;
}

/* The reads of the file still to fail with EIO. */
static int read_fails;

/* What each byte of the file is, and what another party does in the middle of
 * the next read of the file, when that has its bytes but not yet ended. */
static uint8_t read_byte = 0x5a;
static void (*model_read_hook)(void);

/** Read a page of the file: `count` bytes of `read_byte`, or EIO while
 * `read_fails` lasts. */
int32_t fs_read_at(fd_entry_t *e, void *buf, uint32_t count, uint64_t off)
{
    void (*hook)(void) = model_read_hook;
    int failed = read_fails > 0;

    (void)e;
    if (failed) {
        read_fails--;
    } else {
        reads++;
        reads_locked += file_held();
        k_memset(buf, many ? many_file[off / PAGE_SIZE] : read_byte, count);
    }
    if (hook) {
        model_read_hook = NULL;
        hook();
    }
    return failed ? -EIO : (int32_t)count;
}

/* The runs asked of the file system, the last one's first page and its pages;
 * the pages of it to start, the pages of the file whose read fails, a bit each,
 * and the error of the call; and the answers still to come when the reader
 * begins to wait, `run_late` set. */
static int runs, run_late;
static uint32_t run_first, run_count, run_starts;
static uint64_t run_fails;
static int32_t run_error;
static struct {
    struct block_frames_done done;
    const uintptr_t *frames;
    uint32_t first, count;
} run_owes;

/** Answer for the pages that `run_owes` names, one at a time. */
static void run_answer(void)
{
    uint32_t i, count = run_owes.count;

    run_owes.count = 0;
    for (i = 0; i < count; i++) {
        run_owes.done.fn(run_owes.done.arg, run_owes.done.index + i, run_owes.frames + i, 1,
                         run_fails >> (run_owes.first + i) & 1u ? -EIO : 0);
    }
}

/** Read a run of pages into the frames of the fault: the device's bytes, also
 * past the file's end, then what another party does meanwhile, and the answers,
 * now or at the reader's wait. The file of one page has no such read, so that
 * its rows read the page by itself. */
int32_t vfs_read_frames(struct vfs_mount *mnt, void *handle, uint32_t first, uint32_t count,
                        const uintptr_t *frames, const struct block_frames_done *done)
{
    void (*hook)(void) = model_read_hook;
    uint32_t i, started = count < run_starts ? count : run_starts;

    (void)mnt;
    (void)handle;
    check(!file_held(), "a run is read with the file's lock let go");
    if (!many) {
        return -ENOSYS;
    }
    runs++;
    run_first = first;
    run_count = count;
    if (run_error) {
        return run_error;
    }
    for (i = 0; i < started; i++) {
        k_memset(frame_bytes(frames[i]), many_file[first + i], PAGE_SIZE);
    }
    if (hook) {
        model_read_hook = NULL;
        hook();
    }
    run_owes.done = *done;
    run_owes.frames = frames;
    run_owes.first = first;
    run_owes.count = started;
    if (!run_late) {
        run_answer();
    }
    return (int32_t)started;
}

/* The page cache's count of the file's changes, and the count with which it was
 * last given a page. */
static uint32_t model_epoch, given_epoch;

/** The page cache's count of the file's changes. */
uint32_t filecache_epoch(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    (void)node;
    return model_epoch;
}

/** Count a cache read; copy bytes of 0xa5 on a hit, or return 0 on a miss. */
int filecache_read(const struct fd_entry *e, uint32_t pgoff, uintptr_t phys)
{
    (void)e;
    (void)pgoff;
    cache_reads++;
    if (!model_cached) {
        return 0;
    }
    check(phys == MODEL_FRAME, "the cache fills the fault's own frame");
    k_memset(model_bytes, 0xa5, sizeof(model_bytes));
    return 1;
}

/** No refault: no row reads an evicted page back. */
int filecache_refault(const struct fd_entry *e, uint32_t pgoff)
{
    (void)e;
    (void)pgoff;
    return 0;
}

/** Count a cache look; on a hit lend MODEL_FRAME, which then holds bytes of
 * 0xa5, for each page asked for that is 0 in `phys`. */
uint32_t filecache_lend(const struct fd_entry *e, uint32_t first, uint32_t count, uintptr_t *phys,
                        uint32_t refs_each)
{
    uint32_t i, lent = 0;

    (void)e;
    (void)first;
    cache_reads++;
    if (!model_cached) {
        return 0;
    }
    check(file_held(), "the cache lends its frame under the file's lock");
    k_memset(model_bytes, 0xa5, sizeof(model_bytes));
    for (i = 0; i < count; i++) {
        if (phys[i] == 0) {
            phys[i] = MODEL_FRAME;
            lent |= 1u << i;
        }
    }
    frame_ref_some(phys, lent, refs_each);
    return lent;
}

/* The pages of the first 32 that the file page cache has for `filemap_incore`
 * and those the file's type counts in memory, a bit each, and the questions
 * put to the type. */
static uint32_t cache_has, type_has;
static int type_asks;

/** The pages the row says the cache has. */
uint32_t filecache_has(const struct fd_entry *e, uint32_t first, uint32_t count)
{
    (void)e;
    return cache_has >> first & 0xFFFFFFFFu >> (32u - count);
}

/** Count the pages of the range that the row says the type has. */
void vfs_cachestat(struct vfs_mount *mnt, void *node, uint64_t first, uint64_t last,
                   struct vfs_cachestat *cs)
{
    (void)mnt;
    (void)node;
    type_asks++;
    k_memset(cs, 0, sizeof(*cs));
    for (; first <= last; first++) {
        cs->cache += type_has >> first & 1u;
    }
}

/** Count a page stored after a file read. */
void filecache_store(const struct fd_entry *e, uint32_t pgoff, uintptr_t phys, uint32_t epoch)
{
    (void)e;
    (void)pgoff;
    (void)phys;
    given_epoch = epoch;
    cache_stores++;
}

/** Count a frame kept after a file read, as a store. */
void filecache_keep(const struct fd_entry *e, uint32_t pgoff, uintptr_t phys, uint32_t epoch)
{
    filecache_store(e, pgoff, phys, epoch);
    cache_keeps++;
}

/* The page a fault reads by itself or in a run, the waits for another fault's
 * read of a page, the wakes at the end of one, and those with the page among
 * the file's. */
static uint32_t read_page;
static int read_waits, read_wakes, read_wakes_found;

/* The wakes, whatever they are for. */
static int model_wakes;

/* What the other fault does during a wait for its read, which ends it, or the
 * walk of reclaim during a release's wait for its end. */
static void (*model_wait_hook)(void);

/** Count a wait for another's read or for a walk of reclaim, which no lock of a
 * file may be held for, and run the other; or give a reader of a run the
 * answers it waits for. */
int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    void (*hook)(void) = model_wait_hook;

    (void)wq;
    if (cond == disk_run_ended) {
        check(!file_held(), "a fault waits for its run with the file's lock let go");
        check(run_owes.count == 0 || cond(arg) == 0, "as long as an answer is to come");
        run_answer();
        check(cond(arg) != 0, "and until each page was answered for");
        return 0;
    }
    read_waits++;
    check(!file_held(), "a thread waits for another with the file's lock let go");
    check(cond(arg) == 0, "while that one goes on");
    if (hook) {
        model_wait_hook = NULL;
        hook();
    }
    check(cond(arg) != 0, "and until it has ended");
    return 0;
}

/** Count a wake of who waits for a read, which its end makes under the file's
 * lock; a run's last answer wakes its reader without. */
void wq_wake_all(wait_queue_t *wq)
{
    (void)wq;
    model_wakes++;
    read_wakes += file_held();
    read_wakes_found += file_held() && (many ? many_page[read_page] : model_page) != 0;
}

/* Whether the cache keeps the model file, so that a fault has it read a
 * page; and the faults that did, the last's window, and what the read does, 1
 * when the cache lacked the page. */
static int model_keeps, cache_faults;
static struct filecache_window fault_was;
static int (*model_fault)(void);

/* The page of the file that has a window's mark in the cache, whether anyone
 * asked for one, and the windows started ahead, with the last of them. */
static uint32_t model_mark = FILECACHE_NO_MARK;
static int mark_asks, aheads;
static struct filecache_window ahead_was;

/** Whether the cache keeps the file: `model_keeps`. */
int filecache_keeps(const struct fd_entry *e)
{
    (void)e;
    return model_keeps;
}

/** Note the window, which no file's lock may be held for, and run what the
 * read does. */
int filecache_fault(const struct fd_entry *e, uint32_t pgoff, const struct filecache_window *w)
{
    (void)e;
    check(!file_held(), "a fault waits for the cache's read with no file's lock held");
    check(pgoff - w->start < w->count, "the window has the fault's page");
    cache_faults++;
    fault_was = *w;
    return model_fault ? model_fault() : 0;
}

/** Whether `pgoff` is the marked page, whose mark goes. */
int filecache_marked(const struct fd_entry *e, uint32_t pgoff)
{
    (void)e;
    mark_asks++;
    if (pgoff != model_mark) {
        return 0;
    }
    model_mark = FILECACHE_NO_MARK;
    return 1;
}

/* The pages of a window of the model file's disk. */
static uint32_t model_window = 32;

/** The window of the model file's disk: `model_window`. */
uint32_t filecache_window_pages(const struct fd_entry *e)
{
    (void)e;
    return model_window;
}

/** Add the pages the row says the cache has, and those it is reading, all
 * among the file's first 32. */
void filecache_present(const struct fd_entry *e, struct filecache_window *w)
{
    if (w->start < 32u && w->count != 0) {
        w->have[0] |= filecache_has(e, w->start, w->count < 32u ? w->count : 32u);
    }
}

/** Note the window started ahead, for which no file's lock may be held. */
void filecache_ahead(const struct fd_entry *e, const struct filecache_window *w)
{
    (void)e;
    check(!file_held(), "a window is started ahead with no file's lock held");
    aheads++;
    ahead_was = *w;
}

/** The cache keeps no type's files. */
int filecache_keeps_type(const struct vfs_mount *mnt)
{
    (void)mnt;
    return 0;
}

/* ---- what no row reaches ---- */

/** Not reached. */
void arch_irq_enable(void)
{}

/** Whether interrupts are on: `may_sleep`. */
int kirq_enabled(void)
{
    return may_sleep;
}

/** Not reached. */
uint32_t block_flags(block_device_t *device)
{
    (void)device;
    return 0;
}

/** Copy to a program, which leaves nothing. */
size_t copy_to_buffer(void *dst, const void *src, size_t n, int fault)
{
    (void)fault;
    check(!cpu_mapped && !file_held(), "a program's buffer is written with nothing held");
    k_memcpy(dst, src, n);
    return 0;
}

/** Take a frame back. */
void free_frame(uintptr_t phys)
{
    uint32_t i;

    if (many) {
        i = many_at(phys);
        check(many_refs[i] > 0, "a reference is there before it is dropped");
        if (--many_refs[i] != 0) {
            return;
        }
        model_free++;
    } else if (lent_refs[phys == MODEL_OTHER] > 0) {
        lent_refs[phys == MODEL_OTHER]--;
        reclaim_refs--;
        return;
    }
    frames_out--;
    frame_freed = phys;
}

/* The handle a record's writer is opened with (`vfs_open_node`), the
 * mount it was opened through, the opens and releases of such handles, the
 * holds of nodes less their puts, and the error the next open fails with. */
static int model_handle;
static struct vfs_mount *writer_mount;
static int writer_opens, writer_releases, node_holds, open_error;
/* Whether the writers of several mounts are open, of which `writer_mount` is
 * the last. */
static int writer_any;

/* What another pass does at the next write of the file, run once. */
static void (*model_write_hook)(void);

/* The writes of the file, whole pages or pieces; the bytes the next one takes
 * at most, once, 0 for all; and, while `many` is set, the writes of each page
 * and the page whose write fails, MANY_PAGES for none. */
static int disk_pieces;
static uint32_t disk_takes;
static int many_writes[MANY_PAGES];
static uint32_t many_bad = MANY_PAGES;

/**
 * Write the model file through a record's own handle, the one write-back
 * path: the bytes reach `disk_bytes`, or while `many` is set the page's count
 * in `many_writes`, unless `disk_error` or `many_bad` fails the write.
 * `disk_writes` counts the pages written, one at the first piece of each,
 * since a pass with no page of memory to write by writes a page in pieces.
 */
int32_t vfs_write(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                  uint64_t offset)
{
    void (*hook)(void) = model_write_hook;

    check((writer_any || mnt == writer_mount) && handle == &model_handle,
          "a pass writes through the record's own handle on its base mount");
    check(!cpu_mapped, "no write of the file holds a processor's own mapping");
    check(file_locked == 0 || put_off > 0,
          "a write under the file's lock puts off the write-back of the whole cache");
    if (hook) {
        model_write_hook = NULL;
        hook();
    }
    disk_pieces++;
    if (offset % PAGE_SIZE == 0) {
        disk_writes++;
    }
    if (disk_error) {
        return disk_error;
    }
    if (many) {
        uint32_t page = (uint32_t)(offset / PAGE_SIZE);

        check(offset + count <= (uint64_t)MANY_PAGES * PAGE_SIZE && count == PAGE_SIZE,
              "a page of the file of many is written whole");
        many_writes[page % MANY_PAGES]++;
        return page == many_bad ? -EIO : (int32_t)count;
    }
    if (disk_takes != 0) {
        count = disk_takes < count ? disk_takes : count;
        disk_takes = 0;
    }
    check(offset + count <= PAGE_SIZE, "writeback stays within the model file");
    if (offset + count <= PAGE_SIZE) {
        k_memcpy(disk_bytes + (uint32_t)offset, buf, count);
    }
    return (int32_t)count;
}

/** Open a record's writer on `mnt`, which must be no bind: `model_handle`,
 * or `open_error`. Counted. */
int vfs_open_node(struct vfs_mount *mnt, void *node, int flags, void **handle)
{
    (void)node;
    (void)flags;
    check(!mnt->bind_of, "a record's writer is opened on the base mount");
    if (open_error) {
        return open_error;
    }
    writer_mount = mnt;
    writer_opens++;
    *handle = &model_handle;
    return 0;
}

/* The mount of the model that is an overlay, and the base mount of its upper
 * layer's file system; or NULL. */
static struct vfs_mount *over_mount, *over_upper;

/** A mount's own base, or that of the upper layer for the overlay. */
struct vfs_mount *vfs_sync_base(struct vfs_mount *m)
{
    return m == over_mount ? over_upper : m;
}

/** Count the release of a record's writer. */
void vfs_release(struct vfs_mount *mnt, void *handle)
{
    check((writer_any || mnt == writer_mount) && handle == &model_handle,
          "the writer released is the one opened");
    writer_releases++;
}

/** Count a hold of a node. */
void vfs_ref_hold(const struct vfs_ref *r)
{
    (void)r;
    node_holds++;
}

/* Run by a put that leaves the record's hold alone, as ext2's put of a
 * removed file is then its record's to answer; or NULL. */
static void (*model_put_hook)(const struct vfs_ref *r);

/** Count the put of a node's hold. */
void vfs_ref_put(struct vfs_ref *r)
{
    void (*hook)(const struct vfs_ref *r) = model_put_hook;

    check(node_holds > 0, "a node's hold is put once");
    node_holds--;
    if (hook && node_holds == 1) {
        model_put_hook = NULL;
        hook(r);
    }
    r->mnt = 0;
    r->node = 0;
}

/* The operations in progress on mounts (`vfs_enter`), the mount last
 * entered, and the error the next enter fails with, as an unmounting
 * mount's would. */
static int mount_enters, enter_error;
static struct vfs_mount *entered_mount;

/** Enter `mnt`, or fail with `enter_error`. */
int vfs_enter(struct vfs_mount *mnt)
{
    if (enter_error) {
        return enter_error;
    }
    mount_enters++;
    entered_mount = mnt;
    return 0;
}

/** Leave `mnt`, which `vfs_enter_sync` entered. */
void vfs_leave_own(struct vfs_mount *mnt)
{
    vfs_leave(mnt);
}

/* The looks that an unmount refuses (`vfs_enter_sync`), and the waits for its
 * end. */
static int unmount_refuses, unmount_waits;

/** Enter `mnt`, or fail while `unmount_refuses`. */
int vfs_enter_sync(struct vfs_mount *mnt, struct vfs_ending *end)
{
    if (!unmount_refuses) {
        return vfs_enter(mnt);
    }
    end->mnt = mnt;
    end->slot = 1;
    return -EBUSY;
}

/** The wait, with nothing entered, for an unmount that leaves the mount. */
int vfs_ending_wait(struct vfs_ending *end)
{
    check(end->mnt && end->slot == 1 && mount_enters == 0, "an unmount is waited for on no mount");
    unmount_waits++;
    unmount_refuses--;
    return 0;
}

/** Leave a mount entered. */
void vfs_leave(struct vfs_mount *mnt)
{
    (void)mnt;
    check(mount_enters > 0, "a mount is left once for each enter");
    mount_enters--;
}

/** Whether a record's writer is open now: opens less releases. */
static int writers_open(void)
{
    return writer_opens - writer_releases;
}

/* A record whose `bits` no log may be made under, or NULL. */
static struct dshare *bits_watched;

/** Log nothing; a log made under the watched record's `bits` fails. */
void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)level;
    (void)subsystem;
    (void)format;
    check(!bits_watched || !bits_watched->bits.locked,
          "no log is made under a record's bitmap lock");
}

/* Whether the model's file backs a loop device. */
static int model_loop;

/** `model_loop`, which a mapping that may write the file asks under its
 * lock. */
int loop_backs(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    (void)node;
    check(file_locked > 0, "a loop device is looked for under the file's lock");
    return model_loop;
}

/* tmpfs's type, which no mount of the model has. */
const struct vfs_type vfs_tmpfs_type = {"tmpfs", 0, 0, 0};

/** Not reached. */
struct shmem *tmpfs_shmem(void *node)
{
    (void)node;
    return NULL;
}

/** Not reached. */
uint32_t tmpfs_seals(void *node)
{
    (void)node;
    return 0;
}

/* The model's entry of page 0 in the shared mapping that stores into it:
 * whether it is writable, so that a store takes no fault; the count of
 * zaps of its space; and the walks that took write access from it, and
 * the regions they matched. */
static int model_pte_w;
static uint32_t model_zaps;
static int wrprotects, wrprotect_maps;

/* The mappings of `clean_rows`, a shared one and a private one, for the walk
 * below; NULL in the other rows. */
static struct vm_file *walk_files[2];

/**
 * The walk of a record's write-back list, under the file's lock, as paging.c
 * makes it: each of `walk_files` whose file keeps the list `s` stands for
 * a region of four pages at 0x400000 that maps the file from page 0, and
 * each such region that maps one of the pages `first` to `end - 1` has its
 * entries made read-only and its space's count of zaps moved.
 */
void paging_wrprotect_spaces(struct vm_spaces *s, uint32_t first, uint32_t end)
{
    int i;

    check(file_locked > 0, "a write-back's walk runs under the file's lock");
    check(s != NULL && first < end, "a write-back walks its record's list over the pass's pages");
    wrprotects++;
    for (i = 0; i < 2; i++) {
        if (walk_files[i] && walk_files[i]->wb_spaces == s && first < 4u) {
            wrprotect_maps++;
            model_zaps++;
            model_pte_w = 0;
        }
    }
}

/* Whether a device holds the model frame. */
static int model_pinned;

/** Whether a device holds the frame: `model_pinned`. */
int frame_pinned(uintptr_t phys)
{
    (void)phys;
    return model_pinned;
}

/** Nothing: no address space here has an entry to take. */
void paging_zap_where(int (*match)(const struct vma *r, void *arg, uintptr_t *lo, uintptr_t *hi),
                      void *arg)
{
    (void)match;
    (void)arg;
}

/** Whether the thread is in a system call: `may_sleep`. */
int proc_in_syscall(void)
{
    return may_sleep;
}

/* What `shmem_get_page` answers, with no frame. */
static int memory_page = -ENOMEM;

/** No page, for the reason `memory_page` gives. */
int shmem_get_page(struct shmem *sh, uint32_t pgoff, int sized, uintptr_t *phys)
{
    (void)sh;
    (void)pgoff;
    (void)sized;
    *phys = 0;
    return memory_page;
}

/** Nothing: no row swaps. */
void shmem_set_swap(struct shmem *sh, int on)
{
    (void)sh;
    (void)on;
}

/* The mapping another thread lets go while a truncation's unmap sleeps, or
 * NULL. */
static struct vm_file *unmapped_in_cut;

/** A truncation removes the model page before returning, and writes the
 * table's size after its unmap, which may sleep. */
int shmem_truncate(struct shmem *sh, uint64_t size)
{
    uint32_t i;

    if (unmapped_in_cut) {
        unmapped_in_cut->release(unmapped_in_cut);
        unmapped_in_cut = NULL;
    }
    sh->size = size;
    model_size = size;
    model_page = 0;
    for (i = (uint32_t)((size + PAGE_SIZE - 1) / PAGE_SIZE); many && i < MANY_PAGES; i++) {
        if (many_page[i]) {
            free_frame(many_page[i]);
            many_page[i] = 0;
        }
    }
    return 0;
}

/* The fields of the model mount's write-back errors (`wb_err`), as vfs.c
 * keeps them: the errno, the bit set once a sync has reported it, and the
 * step of the count above them. */
#define MODEL_ERR_MASK 0xfffu
#define MODEL_ERR_SEEN 0x1000u
#define MODEL_ERR_STEP 0x2000u

/* The records `vfs_wb_err_set` and `vfs_ino_err_set` have made, which a row
 * clears. */
static int err_records, sb_records;

/** Record `rc` in the errors `*seq` keeps, as vfs.c's errseq_set does: the
 * errno replaced, and the count moved after a report. */
static void model_err_record(uint32_t *seq, int rc)
{
    uint32_t next = (*seq & ~(MODEL_ERR_MASK | MODEL_ERR_SEEN)) | ((uint32_t)-rc & MODEL_ERR_MASK);

    if (*seq & MODEL_ERR_SEEN) {
        next += MODEL_ERR_STEP;
    }
    *seq = next;
}

/** Record `rc` in the write-back errors of the file system `mnt` shows, for
 * fsync and for syncfs, as vfs.c does. */
void vfs_wb_err_set(struct vfs_mount *mnt, int rc)
{
    mnt = mnt->bind_of ? mnt->bind_of : mnt;
    model_err_record(&mnt->wb_err, rc);
    model_err_record(&mnt->sb_wb_err, rc);
    err_records++;
}

/** The errno `*seq` holds since the cursor `*seen` last looked, with the
 * cursor moved past it, else 0, as vfs.c's check and advance. */
static int model_err_check(uint32_t *seq, uint32_t *seen)
{
    if (*seq == *seen) {
        return 0;
    }
    *seq |= MODEL_ERR_SEEN;
    *seen = *seq;
    return -(int)(*seq & MODEL_ERR_MASK);
}

/** syncfs(2) of the description `ofd`, which writes nothing in the model:
 * the errors of its file system that its own cursor has not seen. */
static int model_syncfs(struct open_file *ofd)
{
    struct vfs_mount *mnt = ofd->vmnt->bind_of ? ofd->vmnt->bind_of : ofd->vmnt;

    return model_err_check(&mnt->sb_wb_err, &ofd->sb_seen);
}

/** The errno recorded on the file system `mnt` shows since the cursor
 * `*seen` last looked, with the cursor moved past it, else 0, as vfs.c's
 * check and advance. */
int vfs_fsync_error(struct vfs_mount *mnt, uint32_t *seen)
{
    mnt = mnt->bind_of ? mnt->bind_of : mnt;
    return model_err_check(&mnt->wb_err, seen);
}

/** The file system's fsync, which writes nothing in the model, and then the
 * description's report (`vfs_fsync_error`). */
int vfs_fsync(struct vfs_mount *mnt, void *handle, uint32_t *seen)
{
    (void)handle;
    return vfs_fsync_error(mnt, seen);
}

/* The files' own error sequences, as vfs.c keeps them on their base mount
 * (`vfs_ino_err_set`); `writeback_file` empties them for each row, since a
 * row's mount may lie where the last row's did. */
#define MODEL_INO_ERRS 8
static struct {
    const struct vfs_mount *base;
    uint64_t ino;
    uint32_t seq;
} model_ino_errs[MODEL_INO_ERRS];
static int model_nino_errs;

/** The sequence of the file `ino` of the file system `mnt` shows, made when
 * `make` and there is none, or NULL. */
static uint32_t *model_ino_seq(const struct vfs_mount *mnt, uint64_t ino, int make)
{
    int i;

    mnt = vfs_mount_base(mnt);
    for (i = 0; i < model_nino_errs; i++) {
        if (model_ino_errs[i].base == mnt && model_ino_errs[i].ino == ino) {
            return &model_ino_errs[i].seq;
        }
    }
    check(!make || model_nino_errs < MODEL_INO_ERRS, "the model has room for the row's files");
    if (!make || model_nino_errs == MODEL_INO_ERRS) {
        return NULL;
    }
    model_ino_errs[model_nino_errs].base = mnt;
    model_ino_errs[model_nino_errs].ino = ino;
    model_ino_errs[model_nino_errs].seq = 0;
    return &model_ino_errs[model_nino_errs++].seq;
}

/** The errno the file `ino` of `mnt` last recorded, 0 for none. */
static int model_ino_errno(const struct vfs_mount *mnt, uint64_t ino)
{
    uint32_t *seq = model_ino_seq(mnt, ino, 0);

    return seq ? (int)(*seq & MODEL_ERR_MASK) : 0;
}

/** Record `rc` in the sequence of the file `ino` of the file system `mnt`
 * shows and for syncfs, as vfs.c does for a failed pass. */
void vfs_ino_err_set(struct vfs_mount *mnt, uint64_t ino, int rc)
{
    uint32_t *seq = model_ino_seq(mnt, ino, 1);

    if (seq) {
        model_err_record(seq, rc);
    }
    if (mnt->bind_of)
        mnt = mnt->bind_of;
    model_err_record(&mnt->sb_wb_err, rc);
    sb_records++;
}

/** The cursor a new description of the file `ino` of `mnt` starts with, as
 * vfs.c samples it. */
uint32_t vfs_ino_err_sample(struct vfs_mount *mnt, uint64_t ino)
{
    uint32_t *seq = model_ino_seq(mnt, ino, 0);

    return seq && (*seq & MODEL_ERR_SEEN) ? *seq : 0u;
}

/** The errno the file `ino` of `mnt` recorded since the cursor `*seen` last
 * looked, with the cursor moved past it, else 0, as vfs.c's check. */
int vfs_ino_err_check(struct vfs_mount *mnt, uint64_t ino, uint32_t *seen)
{
    uint32_t *seq = model_ino_seq(mnt, ino, 0);

    return seq ? model_err_check(seq, seen) : 0;
}

/** The same for a file whose number its driver changes, which no file here
 * has. */
int vfs_node_err_check(struct vfs_mount *mnt, void *node, uint64_t ino, uint32_t *seen)
{
    (void)node;
    return vfs_ino_err_check(mnt, ino, seen);
}

/** The record of an error for such a file. */
void vfs_node_err_set(struct vfs_mount *mnt, void *node, uint64_t ino, int rc)
{
    (void)node;
    vfs_ino_err_set(mnt, ino, rc);
}

/** Start the description `ofd`, whose mount and inode are set, at its
 * file's sequence, as an open does. */
static void model_open(struct open_file *ofd)
{
    ofd->ino_seen = vfs_ino_err_sample(ofd->vmnt, ofd->ino);
}

/** The cursors a description `ofd` of a file of `mnt` opened now starts
 * with, as `vfs_wb_err_sample` and `vfs_ino_err_sample` give them: before
 * an error nobody has reported. */
static void model_sample(struct open_file *ofd, const struct vfs_mount *mnt)
{
    mnt = vfs_mount_base(mnt);
    ofd->wb_seen = (mnt->wb_err & MODEL_ERR_SEEN) ? mnt->wb_err : 0u;
    ofd->sb_seen = (mnt->sb_wb_err & MODEL_ERR_SEEN) ? mnt->sb_wb_err : 0u;
    model_open(ofd);
}

/** fsync(2) of the description `ofd`, as syscall_fs.c's `sync_entry` makes
 * it: the file's shared pages written back, then the file system's fsync
 * through the description's cursor, then the file's own sequence through
 * its cursor, moved whatever the answer, and the write-back's own errno
 * first. */
static int model_fsync(struct open_file *ofd)
{
    int mapped = filemap_sync_file(ofd);
    int rc = vfs_fsync(ofd->vmnt, ofd->fhandle, &ofd->wb_seen);
    int kept = vfs_ino_err_check(ofd->vmnt, ofd->ino, &ofd->ino_seen);

    return mapped != 0 ? mapped : rc != 0 ? rc : kept;
}

/** The age of written stores, which no row reads. */
void vfs_writeback_aged(struct vfs_mount *mnt, uint64_t born)
{
    (void)mnt;
    (void)born;
}

/** Not reached. */
/* Whether the model mount's device has gone. */
static int mount_gone;

/** The model device's state. */
int vfs_mount_gone(const struct vfs_mount *mnt)
{
    (void)mnt;
    return mount_gone;
}

/** Return the mount options of the mapping's open description. */
uint32_t vfs_mount_flags(const struct vfs_mount *mnt)
{
    return mnt->flags;
}

/** The file system a bind shows, or the mount itself. */
const struct vfs_mount *vfs_mount_base(const struct vfs_mount *m)
{
    return m->bind_of ? m->bind_of : m;
}

/** Not reached. */
void vfs_ns_unlock(struct vfs_mount *mnt)
{
    (void)mnt;
}

/** Hold a mapped file or a failed release's own reference. */
void vm_file_get(struct vm_file *f)
{
    f->refs++;
}

/** Queue the last put for a release with no regions' lock held. */
void vm_file_put(struct vm_file *f)
{
    check(f->refs > 0, "the mapping has a reference to put");
    if (--f->refs == 0) {
        f->dead = model_dead;
        model_dead = f;
    }
}

/** Run queued releases, including those queued by another release. */
void vm_file_reap(void)
{
    struct vm_file *f;

    while ((f = model_dead) != NULL) {
        model_dead = f->dead;
        f->dead = NULL;
        f->release(f);
    }
}

/* ---- the rows ---- */

/** Whether the string `s` is `want`. */
static int same(const char *s, const char *want)
{
    while (s && *s && *s == *want) {
        s++;
        want++;
    }
    return s && *s == *want;
}

/**
 * Shared anonymous memory against a mapping of an open file: its name,
 * which Linux's shmem_zero_setup gives its file (mm/shmem.c:5383-5389); no
 * entry and no description, so /proc/PID/maps names it by its path alone;
 * its own pages in memory; and an inode number of the mount of memfds, a new
 * one for each, where a mapped file has none. The list of mappings has the
 * mapped file and never such memory, whose table counts its mapping. Each
 * release gives back what the mapping holds, the file's leaves the list, and
 * the memory's leaves the list as it is.
 */
static void anon_shared_rows(void)
{
    struct vm_file *a, *b, *file;
    struct open_file ofd;
    fd_entry_t e;

    k_memset(&ofd, 0, sizeof(ofd));
    k_memset(&e, 0, sizeof(e));
    e.type = FD_TYPE_FILE;
    e.ofd = &ofd;
    a = filemap_anon_shared();
    b = filemap_anon_shared();
    file = filemap_new(&e);
    check(a && b && file, "each mapping is made");
    if (!a || !b || !file) {
        return;
    }
    check(same(a->path, "/dev/zero (deleted)") && same(b->path, "/dev/zero (deleted)"),
          "shared anonymous memory is named /dev/zero (deleted)");
    check(filemap_entry(a) == NULL && filemap_ofd(a) == NULL,
          "and keeps no entry and no description");
    check(filemap_shmem(a) == &((struct filemap *)a)->own && filemap_in_memory(a),
          "and its pages are its own, in memory");
    check(filemap_anon_ino(a) == 41u && filemap_anon_ino(b) == 42u,
          "and each has a new inode number of the mount of memfds");
    check(file->path == NULL && filemap_entry(file) != NULL && filemap_entry(file)->ofd == &ofd &&
              filemap_ofd(file) == &ofd && filemap_anon_ino(file) == 0u,
          "a mapped file keeps its descriptor's copy and no such number");
    check(maps == (struct filemap *)file && maps->next == NULL &&
              ((struct filemap *)a)->pprev == NULL && ((struct filemap *)b)->pprev == NULL,
          "the mapped file alone is on the list of mappings");
    check(filemap_shmem(a)->maps == 1 && filemap_shmem(b)->maps == 1,
          "and the table of shared anonymous memory counts its mapping");
    b->release(b);
    check(shmem_frees == 1 && backing_releases == 0 && maps == (struct filemap *)file &&
              maps->next == NULL,
          "a release of shared anonymous memory frees its pages and not the list's");
    file->release(file);
    check(shmem_frees == 1 && backing_releases == 1 && maps == NULL,
          "a release of a mapped file gives its descriptor back and empties the list");
    a->release(a);
    check(shmem_frees == 2 && backing_releases == 1 && maps == NULL,
          "and the last release frees the other memory's pages");
}

/** A fault on a page of a file in memory that cannot be had waits for memory
 * only when memory is short; every other reason, a full mount, a page the
 * overcommit policy refuses, one past the file or its largest size and a failed
 * read of swap, ends in SIGBUS, for which the mapping answers ENXIO. */
static void memory_fault_rows(void)
{
    static const int sigbus[] = {-ENOSPC, -EFBIG, -ENXIO, -EIO};
    static struct shmem sh;
    struct vfs_mount disk;
    struct open_file ofd;
    fd_entry_t e;
    struct vm_file *mem;
    uintptr_t phys = 0;
    unsigned i;

    model_mount(&disk);
    k_memset(&ofd, 0, sizeof(ofd));
    k_memset(&e, 0, sizeof(e));
    ofd.vmnt = &disk;
    e.type = FD_TYPE_FILE;
    e.ofd = &ofd;
    mem = filemap_shared(&e, &sh, 0);
    check(mem != NULL, "a file in memory is mapped");
    if (!mem) {
        return;
    }
    memory_page = -ENOMEM;
    check(mem->share(mem, 0, &phys, 0) == -ENOMEM, "a store waits while memory is short");
    for (i = 0; i < sizeof(sigbus) / sizeof(sigbus[0]); i++) {
        memory_page = sigbus[i];
        check(mem->share(mem, 0, &phys, 0) == -ENXIO, "and gets SIGBUS for any other reason");
    }
    memory_page = -ENOMEM;
    mem->release(mem);
}

/**
 * What mincore(2) is told of a file's pages (`filemap_incore`): those of a
 * file in memory by its table alone, as Linux's mincore_page finds a shmem
 * folio, and those of a disk file that its mappings share, that the file page
 * cache has or that its type counts, which is asked for a whole run first and
 * for single pages only when it has some of them. Nothing is lent or read.
 */
static void incore_rows(void)
{
    static struct shmem sh;
    struct vfs_mount disk;
    struct open_file ofd;
    fd_entry_t e;
    struct vm_file *mem, *f;
    int looks, held;

    model_mount(&disk);
    k_memset(&ofd, 0, sizeof(ofd));
    k_memset(&e, 0, sizeof(e));
    ofd.vmnt = &disk;
    ofd.ino = 9;
    e.type = FD_TYPE_FILE;
    e.ofd = &ofd;
    mem = filemap_shared(&e, &sh, 0);
    f = filemap_private(&e, NULL, 1);
    check(mem && f, "each mapping is made");
    if (!mem || !f) {
        return;
    }
    looks = cache_reads;
    held = refs;
    cache_has = type_has = 0xFFu;
    model_page = 0;
    check(filemap_incore(mem, 0, 4) == 0 && type_asks == 0,
          "a page a file in memory lacks is in no cache either");
    model_page = MODEL_FRAME;
    check(filemap_incore(mem, 0, 4) == 0xFu, "and one its table has is in memory");
    check(filemap_incore(f, 0, 32) == 0xFFFFFFFFu && type_asks == 0,
          "a page a disk file's mappings share is in memory");
    model_page = 0;
    cache_has = 0x5u;
    type_has = 0;
    check(filemap_incore(f, 0, 4) == 0x5u && type_asks == 1,
          "so is one the file page cache has, and the type is asked once for the others");
    check(filemap_incore(f, 2, 2) == 0x1u, "by the page's number and not its place in the answer");
    type_has = 0x6u;
    type_asks = 0;
    check(filemap_incore(f, 0, 4) == 0x7u && type_asks == 3,
          "one the type alone counts is in memory, asked for page by page");
    type_has = 0xFu;
    type_asks = 0;
    check(filemap_incore(f, 0, 4) == 0xFu && type_asks == 1, "and a run it has whole at once");
    check(cache_reads == looks && refs == held, "no page is lent or read");
    cache_has = type_has = 0;
    type_asks = 0;
    mem->release(mem);
    f->release(f);
}

/**
 * What a read of a disk file judges by (`filemap_disk_stores`): whether a
 * shared mapping through a descriptor open for writing has mapped that file,
 * whose pages may then hold stores the file lacks. Private mappings leave it
 * clear, as Linux's filemap_read reads the file's own folios with no lock
 * (mm/filemap.c:2614-2720), and so does a shared mapping through a descriptor
 * open only for reading, which can never be made writable; a writable one sets
 * it for its file alone, not for 7, which shares a bucket of the 256 with 263;
 * and the release of the shared file's last mapping clears it.
 */
static void disk_stores_rows(void)
{
    struct vm_file *a, *b, *shared, *reader;
    struct open_file ofd7, ofd263;
    struct vfs_mount disk;
    fd_entry_t e7, e263, e263_read;

    model_mount(&disk);
    k_memset(&ofd7, 0, sizeof(ofd7));
    k_memset(&ofd263, 0, sizeof(ofd263));
    k_memset(&e7, 0, sizeof(e7));
    k_memset(&e263, 0, sizeof(e263));
    ofd7.vmnt = &disk;
    ofd7.ino = 7;
    ofd263.vmnt = &disk;
    ofd263.ino = 263;
    e7.type = FD_TYPE_FILE;
    e7.ofd = &ofd7;
    e263.type = FD_TYPE_FILE;
    e263.flags = FD_FLAG_READ | FD_FLAG_WRITE;
    e263.ofd = &ofd263;
    e263_read = e263;
    e263_read.flags = FD_FLAG_READ;
    shmem_frees = 0;
    a = filemap_private(&e7, NULL, 1);
    b = filemap_private(&e7, NULL, 1);
    check(a && b && filemap_shmem(a) == filemap_shmem(b) && !filemap_disk_pages(a),
          "two private mappings of a disk file share its pages and are not shared");
    check(!filemap_disk_stores(&disk, 7) && !filemap_disk_stores(&disk, 263),
          "and leave the file with no stores");
    reader = filemap_disk_shared(&e263_read);
    check(reader && filemap_disk_pages(reader) && !filemap_disk_stores(&disk, 263),
          "a shared mapping through a descriptor open only for reading leaves no stores");
    shared = filemap_disk_shared(&e263);
    check(shared && filemap_disk_pages(shared), "a shared mapping of a disk file is made");
    check(filemap_disk_stores(&disk, 263) && !filemap_disk_stores(&disk, 7) &&
              !filemap_disk_stores(&disk, 8),
          "and through a descriptor open for writing marks its file, and that file alone, as "
          "one that may hold stores");
    if (shared) {
        shared->release(shared);
    }
    check(filemap_disk_stores(&disk, 263) && shmem_frees == 0,
          "the mark stays while a mapping of the file is left");
    if (reader) {
        reader->release(reader);
    }
    check(!filemap_disk_stores(&disk, 7) && !filemap_disk_stores(&disk, 263) && shmem_frees == 1,
          "the release of its last mapping frees its pages and clears the mark");
    if (a) {
        a->release(a);
    }
    if (b) {
        b->release(b);
    }
    check(shmem_frees == 2 && maps == NULL && dshare_count == 0,
          "the private mappings' releases free their file's pages");
}

/** After two cache misses, give a private mapping's page the cache's frame
 * under the file's lock alone, without another file read or cache store. */
static void cached_fault_row(struct vm_file *f)
{
    uintptr_t phys = 0;

    model_page = 0;
    model_cached = 1;
    k_memset(model_bytes, 0, sizeof(model_bytes));
    check(f->share(f, 1, &phys, 0) == 0 && phys == MODEL_FRAME && reads == 2 && cache_reads == 3 &&
              cache_stores == 2 && model_bytes[0] == 0xa5 && model_bytes[PAGE_SIZE - 1] == 0xa5,
          "a cache hit supplies the page without a file read or another cache store");
    check(model_page == MODEL_FRAME && adopts == 3 && adopts_file == 3 && file_locked == 0,
          "and adds it under the file's lock");
    model_cached = 0;
}

/** The pages around a fault's that only the cache has join the file's pages
 * in one run, under the file's lock. */
static void around_rows(struct vm_file *f)
{
    uintptr_t phys[4];

    model_page = 0;
    model_cached = 1;
    adopts = adopts_file = adopt_runs = refs = 0;
    check(f->around(f, 0, 4, phys, 0) == 4 && phys[0] == MODEL_FRAME && phys[3] == MODEL_FRAME,
          "a fault finds the pages around its own in the cache");
    check(refs == 8, "each with a reference for the file's pages and one for the mapping");
    check(adopt_runs == 1 && adopts == 4 && adopts_file == 4 && file_locked == 0,
          "and adds them in one run under the file's lock");
    model_page = 0;
    model_cached = 0;
    adopts = 0;
    check(f->around(f, 0, 4, phys, 0) == 0 && phys[0] == 0 && phys[3] == 0 && adopts == 0,
          "pages that nothing has in memory are left to their own faults");
    model_page = MODEL_FRAME;
    lock_takes = lock_shares = 0;
    check(f->around(f, 0, 2, phys, 0) == 2 && phys[0] == MODEL_FRAME && lock_takes == 0 &&
              lock_shares == 0,
          "pages that are all the file's in memory are lent with no lock of the file");
}

/** A delayed mark cannot dirty a removed frame or a regrown hole's page. */
static void late_mark_rows(struct vm_file *f)
{
    struct dshare *ds = ((struct filemap *)f)->ds;
    uintptr_t old = MODEL_FRAME;
    uint32_t next;

    model_page = old;
    check(f->mkwrite(f, 1, old) == 0 && dshare_stored(ds, 1),
          "a resident frame is marked before stores may reach it");
    dshare_unmark_from(ds, 0);
    model_size = PAGE_SIZE;
    check(f->mkwrite(f, 1, old) == -EAGAIN && !dshare_stored(ds, 1),
          "a frame still resident past the current EOF cannot be marked");
    model_size = 2 * PAGE_SIZE;
    filemap_file_truncated(ds->mnt, ds->ino, PAGE_SIZE);
    check(!model_page && !dshare_stored(ds, 1),
          "truncation removes the page and its writeback mark");
    check(f->mkwrite(f, 1, old) == -EAGAIN && !dshare_stored(ds, 1),
          "a delayed fault cannot restore the removed frame's mark");
    model_size = 2 * PAGE_SIZE;
    model_page = old + PAGE_SIZE;
    check(f->mkwrite(f, 1, old) == -EAGAIN && !dshare_stored(ds, 1),
          "a delayed mark also refuses a replacement at the same file offset");
    disk_writes = 0;
    dshare_owe(ds, 1, 2);
    check(dshare_write_word(ds, 1, 2, &next, NULL) == 0 && next == 2 && disk_writes == 0,
          "writeback leaves a regrown clean hole unallocated");
    check(f->mkwrite(f, 1, model_page) == 0 && dshare_stored(ds, 1),
          "a new fault may mark the replacement frame itself");
    dshare_unmark_from(ds, 0);
    model_page = 0;
}

/** A range zeroed in a file is zeroed in the pages that a mapping of it shows,
 * and in no other file's. */
static void zeroed_rows(const struct vm_file *f)
{
    struct dshare *ds = ((const struct filemap *)f)->ds;

    punched = 0;
    filemap_file_zeroed(ds->mnt, ds->ino + 1000, 5000, 100);
    check(!punched, "a file that nobody maps has no pages to zero");
    filemap_file_zeroed(ds->mnt, ds->ino, 5000, 100);
    check(punched == &ds->sh && punched_at == 5000 && punched_len == 100,
          "the bytes zeroed in a file are zeroed in its pages");
}

/** The faults of `disk_fault_rows` through `f`, a private mapping, and
 * `shared`, a shared one, of one disk file. */
static void fault_rows(struct vm_file *f, struct vm_file *shared)
{
    uintptr_t phys = 0;

    check(f->share(f, 1, &phys, 0) == 1 && phys == MODEL_FRAME && reads == 1 &&
              model_bytes[0] == 0x5a,
          "a fault reads a page that is not in memory");
    check(adopts == 1 && adopts_file == 1 && file_locked == 0,
          "and adds it to the file's pages under the file's lock, given back");
    model_page = 0;
    check(f->share(f, 0, &phys, 0) == 1 && phys == MODEL_FRAME && reads == 2,
          "a fault reads another page that is not in memory");
    check(adopts == 2 && adopts_file == 2 && file_locked == 0, "and adds it in the same way");
    lookups = refs = 0;
    lock_takes = lock_shares = 0;
    check(shared->share(shared, 1, &phys, 0) == 0 && phys == MODEL_FRAME && refs == 1 && reads == 2,
          "a page in memory is lent with a reference and no read");
    check(lookups == 1 && lock_takes == 0 && lock_shares == 0,
          "by one look at the file's pages and with no lock of the file");
    cached_fault_row(f);
    around_rows(f);
    late_mark_rows(shared);
    zeroed_rows(shared);
}

/**
 * How a fault of a mapping reaches a disk file's pages
 * (`filemap_disk_page`), here one that may not sleep: a page not in memory is
 * read under the file's lock and joins the file's pages under it, as Linux's
 * __filemap_add_folio takes only the mapping's own lock
 * (mm/filemap.c:842-950); a page in memory is lent with no lock of the file, as
 * Linux's filemap_fault finds a folio (mm/filemap.c:3326-3370).
 */
static void disk_fault_rows(void)
{
    static struct shmem sh;
    struct vfs_mount disk;
    struct open_file ofd;
    fd_entry_t e;
    struct vm_file *f, *shared, *mem;

    model_mount(&disk);
    k_memset(&ofd, 0, sizeof(ofd));
    k_memset(&e, 0, sizeof(e));
    ofd.vmnt = &disk;
    ofd.ino = 9;
    e.type = FD_TYPE_FILE;
    e.ofd = &ofd;
    f = filemap_private(&e, NULL, 1);
    shared = filemap_disk_shared(&e);
    mem = filemap_shared(&e, &sh, 0);
    check(f && shared && mem, "each mapping is made");
    if (!f || !shared || !mem) {
        return;
    }
    check(sh.maps == 1, "a mapping of a file in memory is counted in the file");

    fault_rows(f, shared);

    mem->release(mem);
    model_page = 0;
    f->release(f);
    shared->release(shared);
    check(maps == NULL && dshare_count == 0, "the release leaves no mapping");
}

/** The cache lacked the page, and has it now. */
static int fault_reads(void)
{
    model_cached = 1;
    return 1;
}

/** Another reader's read of the page ended well. */
static int fault_finds(void)
{
    model_cached = 1;
    return 0;
}

/** Another reader's read of the page failed; the fault's own does not. */
static int fault_retries(void)
{
    model_fault = fault_reads;
    return 0;
}

/** The fault's read failed. */
static int fault_fails(void)
{
    return 1;
}

/** The file is cut to nothing while its page is read. */
static int fault_cut(void)
{
    model_size = 0;
    return fault_reads();
}

/* The mapping whose file `fault_stored` marks. */
static struct vm_file *fault_file;

/** A writable shared mapping is made of the file while its page is read. */
static int fault_stored(void)
{
    ((struct filemap *)fault_file)->ds->stores = 1;
    return fault_reads();
}

/** Fault page 1 of `f` with nothing in memory, the cache's read doing
 * `does`; the share's answer, with the frame in `*phys`. */
static int fault_once(struct vm_file *f, int (*does)(void), uintptr_t *phys)
{
    model_page = 0;
    model_cached = 0;
    model_size = 2 * PAGE_SIZE;
    model_fault = does;
    cache_faults = reads = reads_locked = adopts = 0;
    lock_takes = lock_shares = 0;
    lent_refs[0] = lent_refs[1] = 0;
    *phys = 0;
    return f->share(f, 1, phys, 0);
}

/** The faults that sleep in the cache's read and find their page after it,
 * through the private mapping `f` of the file of `ds`. */
static void fault_wait_rows(struct vm_file *f, struct dshare *ds)
{
    uint32_t misses = ds->misses;
    uintptr_t phys;

    check(fault_once(f, fault_reads, &phys) == 1 && phys == MODEL_FRAME && cache_faults == 1,
          "a fault whose page the cache lacked is major, and waits once");
    check(reads == 0 && adopts == 1 && !file_held() && ds->misses == misses + 1,
          "reads nothing itself, puts the cache's frame in the file's pages and counts a miss");
    check(lock_takes == 0 && lock_shares == 2,
          "and shares the file's lock before the wait and after it, never alone with it");
    check(fault_was.start == 0 && fault_was.count == 2 && fault_was.have[0] == 0 &&
              fault_was.mark == FILECACHE_NO_MARK,
          "its window is the pages around, cut at the file's end, past which no mark leads");
    check(f->share(f, 1, &phys, 0) == 0 && cache_faults == 1 && ds->misses == misses,
          "the next fault finds the page, waits for nothing and takes a miss back");
    check(fault_once(f, fault_finds, &phys) == 0 && cache_faults == 1 && ds->misses == misses,
          "one that found another reader's read under way is minor and counts no miss");
    check(fault_once(f, fault_retries, &phys) == 1 && cache_faults == 2 && reads == 0,
          "and reads the page through the cache when that read failed");
    ds->misses = DISK_LOTS_MISSED;
    check(fault_once(f, fault_reads, &phys) == 1 && fault_was.start == 1 && fault_was.count == 1,
          "a file that has missed often is read a page at a time");
    ds->misses = 0;
    cpu_table[0].current->reads_alone = 1;
    check(fault_once(f, fault_reads, &phys) == 1 && fault_was.start == 1 && fault_was.count == 1,
          "and so is any while a fault that a group's limit refused waits for its frame");
    cpu_table[0].current->reads_alone = 0;
}

/** The faults that the cache's read does not serve, or may not: the page is
 * read by itself, or is no longer the file's. */
static void fault_read_rows(struct vm_file *f, struct dshare *ds)
{
    uintptr_t phys;

    check(fault_once(f, fault_fails, &phys) == 1 && cache_faults == 1 && reads == 1 &&
              reads_locked == 0 && phys == MODEL_FRAME && !file_held() && lock_takes == 0,
          "a page the fault's own window did not bring is read by itself, the file's lock let go");
    model_page = 0;
    read_fails = 1;
    check(f->share(f, 1, &phys, 0) == -EIO && phys == 0 && !file_held(),
          "whose error is the fault's");
    refs = 0;
    check(fault_once(f, fault_cut, &phys) == -ENXIO && refs == 0 && adopts == 0,
          "a truncation while the page is read leaves the fault past the end, with no frame");
    cpu_table[0].current->file_locks = 1;
    check(fault_once(f, fault_reads, &phys) == 1 && cache_faults == 0 && reads == 1 &&
              reads_locked == 1,
          "a thread with a file's lock waits for no reader and reads the page under the lock");
    cpu_table[0].current->file_locks = 0;
    may_sleep = 0;
    check(fault_once(f, fault_reads, &phys) == 1 && cache_faults == 0 && reads == 1 &&
              reads_locked == 1,
          "and so does a fault that may not sleep");
    may_sleep = 1;
    fault_file = f;
    check(fault_once(f, fault_stored, &phys) == 1 && reads == 0 && phys == MODEL_FRAME,
          "a file that got a writable shared mapping meanwhile has the cache's frame all the same");
    ds->stores = 0;
}

/** `fault_wait_rows` and `fault_read_rows` on a mapping of a file the cache
 * keeps, by a thread in a system call. */
static void wait_rows(void)
{
    static struct process faulting;
    struct vfs_mount disk;
    struct open_file ofd;
    struct vm_file *f;
    fd_entry_t e;

    model_mount(&disk);
    k_memset(&ofd, 0, sizeof(ofd));
    k_memset(&e, 0, sizeof(e));
    ofd.vmnt = &disk;
    ofd.ino = 10;
    e.type = FD_TYPE_FILE;
    e.ofd = &ofd;
    f = filemap_private(&e, NULL, 1);
    check(f != NULL, "a private mapping is made");
    if (!f) {
        return;
    }
    faulting.in_syscall = 1;
    cpu_table[0].current = &faulting;
    may_sleep = model_keeps = 1;
    fault_wait_rows(f, ((struct filemap *)f)->ds);
    fault_read_rows(f, ((struct filemap *)f)->ds);
    may_sleep = model_keeps = model_cached = 0;
    model_fault = NULL;
    model_page = 0;
    model_size = 2 * PAGE_SIZE;
    cpu_table[0].current = NULL;
    f->release(f);
    check(maps == NULL && dshare_count == 0, "the release leaves no mapping");
}

/* ---- a fault's own read, with the file's lock let go, and who comes ---- */

/* The mapping whose file the other parties change. */
static struct filemap *read_map;
/* Another fault's read of the page. */
static struct disk_read other_read;
/* Whether a party that comes in the middle of a read found its note. */
static int met_notes;

/** Fault page `pgoff` of `read_map` while the page cache gets no frame, with
 * `hook` run in the middle of the fault's first read; the share's answer, with
 * the frame in `*phys`. */
static int read_once(uint32_t pgoff, void (*hook)(void), uintptr_t *phys)
{
    read_byte = 0x5a;
    frames_out = 0;
    frame_freed = 0;
    read_waits = read_wakes = read_wakes_found = cache_stores = cache_keeps = 0;
    lock_takes = lock_shares = 0;
    lent_refs[0] = lent_refs[1] = 0;
    read_page = pgoff;
    model_read_hook = hook;
    model_page = 0;
    model_cached = 0;
    model_size = 2 * PAGE_SIZE;
    model_fault = fault_fails;
    cache_faults = reads = reads_locked = adopts = 0;
    *phys = 0;
    return read_map->vf.share(&read_map->vf, pgoff, phys, 0);
}

/** Whether the last fault of `read_once` left no note, no lock and no frame but
 * the one it gave the file's pages. */
static int read_left_nothing(void)
{
    return !read_map->ds->reads && !file_held() && !model_read_hook && !model_wait_hook &&
           !model_ask_hook && !model_alloc_hook && frames_out == (adopts != 0);
}

/** Whether the fault's page was read `times`, the file's lock let go each time
 * and never held alone, and the last read's bytes, `byte` each, are in the
 * file's pages. */
static int read_again(int times, uint8_t byte)
{
    return reads == times && reads_locked == 0 && lock_takes == 0 && adopts == 1 &&
           model_page == MODEL_FRAME && model_bytes[0] == byte &&
           model_bytes[PAGE_SIZE - 1] == byte && read_left_nothing();
}

/** Another thread finds the file's lock free, and takes it. */
static void other_locks(void)
{
    check(!file_held(), "another party finds the file's lock free during the read");
    vfs_node_lock(&read_map->file);
    lock_takes--; /* which counts the fault's */
}

/** Look at the record and at the file's lock. */
static void look_on(void)
{
    const struct disk_read *r = read_map->ds->reads;

    met_notes = r && !r->next && r->pgoff == read_page && !file_held();
}

/** A write(2) of `len` bytes at `off`: the file, which the cache counts, and
 * then its pages, in one hold of the file's lock. */
static void other_writes(uint64_t off, uint32_t len)
{
    static uint8_t bytes[PAGE_SIZE];

    other_locks();
    read_byte = 0x77;
    model_epoch++;
    k_memset(bytes, 0x77, len);
    filemap_disk_written(read_map->ds->mnt, read_map->ds->ino, off, bytes, len);
    vfs_node_unlock(&read_map->file);
}

/** A write of some bytes of page 1. */
static void write_in(void)
{
    other_writes(PAGE_SIZE + 100u, 50u);
}

/** A write of the last byte of page 0 and the first of page 1. */
static void write_across(void)
{
    other_writes(PAGE_SIZE - 1u, 2u);
}

/** A write of the whole page before page 1. */
static void write_before(void)
{
    other_writes(0, PAGE_SIZE);
}

/** A write of page 1 at each read of it that lets the lock go. */
static void write_always(void)
{
    if (!file_held()) {
        write_in();
        model_read_hook = write_always;
    }
}

/** A truncation to `size`, with growth back to two pages when `grows`. */
static void other_cuts(uint64_t size, int grows)
{
    other_locks();
    read_byte = 0;
    model_epoch++;
    filemap_file_truncated(read_map->ds->mnt, read_map->ds->ino, size);
    if (grows) {
        model_size = 2 * PAGE_SIZE;
    }
    vfs_node_unlock(&read_map->file);
}

/** A truncation in front of page 1. */
static void cut_off(void)
{
    other_cuts(PAGE_SIZE, 0);
}

/** One in front of page 1, after which the file grows over it again. */
static void cut_and_grow(void)
{
    other_cuts(PAGE_SIZE, 1);
}

/** One inside page 1. */
static void cut_in(void)
{
    other_cuts(PAGE_SIZE + 100u, 0);
}

/** One at the end of page 1, which has all its bytes still. */
static void cut_behind(void)
{
    other_cuts(2 * PAGE_SIZE, 0);
}

/** A hole of `len` bytes at `off`. */
static void other_punches(uint64_t off, uint64_t len)
{
    other_locks();
    read_byte = 0;
    model_epoch++;
    filemap_file_zeroed(read_map->ds->mnt, read_map->ds->ino, off, len);
    vfs_node_unlock(&read_map->file);
}

/** A hole in page 1. */
static void punch_in(void)
{
    other_punches(PAGE_SIZE + 10u, 20u);
}

/** A hole over a file's whole length and far past it. */
static void punch_all(void)
{
    other_punches(0, (uint64_t)1 << 50);
}

/** A hole of the page before page 1. */
static void punch_before(void)
{
    other_punches(0, PAGE_SIZE);
}

/** A fault that may not let the lock go brings the page. */
static void other_brings(void)
{
    other_locks();
    model_page = MODEL_OTHER;
    vfs_node_unlock(&read_map->file);
}

/** Another fault brings page 0, its program stores into it, a pass writes the
 * page to the file, and reclaim takes it. */
static void stored_and_gone(void)
{
    struct dshare *ds = read_map->ds;
    uint32_t next;

    other_brings();
    check(read_map->vf.mkwrite(&read_map->vf, 0, MODEL_OTHER) == 0,
          "the other mapping marks its page");
    k_memset(other_bytes, 0x77, sizeof(other_bytes));
    dshare_owe(ds, 0, 1);
    writeback_put_off(1);
    check(dshare_write_word(ds, 0, 1, &next, NULL) == 1 && disk_bytes[0] == 0x77,
          "a pass writes the store to the file");
    lock_takes--; /* which counts the fault's */
    writeback_put_off(-1);
    read_byte = 0x77;
    other_locks();
    model_page = 0;
    vfs_node_unlock(&read_map->file);
}

/** A writable shared mapping is made of the file. */
static void other_maps(void)
{
    other_locks();
    read_map->ds->stores = 1;
    vfs_node_unlock(&read_map->file);
}

/** The other fault's read ends, with its page brought. */
static void other_ends(void)
{
    other_locks();
    model_page = MODEL_OTHER;
    disk_read_end(read_map->ds, &other_read);
    vfs_node_unlock(&read_map->file);
}

/** The other fault's read ends with an error. */
static void other_fails(void)
{
    other_locks();
    disk_read_end(read_map->ds, &other_read);
    vfs_node_unlock(&read_map->file);
}

/** It ends so, and one more fault has begun a read of the page before the first
 * comes to look. */
static void other_follows(void)
{
    other_fails();
    disk_read_init(read_map, &other_read, read_page);
    (void)disk_read_begin(read_map->ds, &other_read, read_page, 1);
}

/** Begin another fault's read of page `pgoff`, which `does` ends when it is
 * waited for. */
static void other_reads(uint32_t pgoff, void (*does)(void))
{
    disk_read_init(read_map, &other_read, pgoff);
    (void)disk_read_begin(read_map->ds, &other_read, pgoff, 1);
    model_wait_hook = does;
}

/** Another fault begins to read the page, and brings it once it is waited
 * for. */
static void other_comes_first(void)
{
    other_reads(read_page, other_ends);
}

/** Another begins to, and its read fails. */
static void other_comes_in_vain(void)
{
    other_reads(read_page, other_fails);
}

/** A truncation in front of page 1 that is under way: it has the file's lock,
 * and has set the size of the file's pages, but its page is there still. */
static void cut_begins(void)
{
    file_locked++;
    model_size = PAGE_SIZE;
    model_epoch++;
    shmem_size_set(&read_map->ds->sh, PAGE_SIZE);
}

/** It ends. */
static void cut_ends(void)
{
    model_page = 0;
    file_locked--;
}

/** What a fault's read lets by, and the changes that void it or do not. */
static void unlocked_change_rows(void)
{
    uintptr_t phys;

    check(read_once(1, look_on, &phys) == 1 && phys == MODEL_FRAME && read_again(1, 0x5a),
          "a page the cache cannot bring is read once with the file's lock let go");
    check(met_notes, "with a note of the read on the file's record");
    check(read_wakes == 2, "the end of each read wakes who waits, that of a run refused too");
    check(read_wakes_found == 1, "and who is woken finds the page that was read among the file's");
    check(read_once(1, write_in, &phys) == 1 && read_again(2, 0x77),
          "a page written during its read is read again");
    check(given_epoch == model_epoch, "and the cache given it with the count after the write");
    check(read_once(1, write_across, &phys) == 1 && read_again(2, 0x77),
          "so is one of which a write reaches the first byte");
    check(read_once(1, write_before, &phys) == 1 && read_again(1, 0x5a),
          "a write that ends in front of the page leaves its read alone");
    check(given_epoch == model_epoch - 1u,
          "and the cache is given the count from before the read, by which it takes none");
    check(read_once(1, cut_off, &phys) == -ENXIO && phys == 0 && reads == 1 && adopts == 0 &&
              read_left_nothing(),
          "a page cut off during its read is past the end, and its frame goes back");
    check(read_once(1, cut_and_grow, &phys) == 1 && read_again(2, 0),
          "one cut off that the file then grows over is read again");
    check(read_once(1, cut_in, &phys) == 1 && read_again(2, 0),
          "and so is the page with the new end");
    check(read_once(1, cut_behind, &phys) == 1 && read_again(1, 0x5a),
          "a truncation at the page's end leaves its read alone");
    check(read_once(1, punch_in, &phys) == 1 && read_again(2, 0),
          "a page with a hole made in it during its read is read again");
    check(read_once(1, punch_all, &phys) == 1 && read_again(2, 0),
          "also when the hole goes far past the file's end");
    check(read_once(1, punch_before, &phys) == 1 && read_again(1, 0x5a),
          "a hole in front of the page leaves its read alone");
    check(read_once(1, write_always, &phys) == 1 && reads == 3 && reads_locked == 1 &&
              adopts == 1 && model_bytes[0] == 0x77,
          "a page that changes at each read is read under the lock at the third");
    check(lock_takes == 1, "which the fault then holds alone, once");
    model_read_hook = NULL;
    check(read_left_nothing(), "and the first two frames have gone back");
}

/** A fault that looks for its page with no lock of the file beside a
 * truncation. */
static void unlocked_cut_rows(void)
{
    uintptr_t phys = 0;

    (void)read_once(1, NULL, &phys);
    check(model_page == MODEL_FRAME && read_map->ds->sh.size == model_size,
          "a page is in memory, and the size of the file's pages is the file's");
    lent_refs[0] = 0;
    refs = reads = 0;
    phys = 0;
    cut_begins();
    model_ask_hook = cut_ends;
    check(read_map->vf.share(&read_map->vf, 1, &phys, 0) == -ENXIO && phys == 0 && refs == 0 &&
              reads == 0 && !file_held(),
          "a page past the end that a truncation has set is not lent, though it is there still");
    model_size = 2 * PAGE_SIZE;
    model_page = MODEL_FRAME;
    check(read_map->vf.share(&read_map->vf, 1, &phys, 0) == 0 && phys == MODEL_FRAME &&
              read_map->ds->sh.size == model_size,
          "one of a file that has grown since is lent, and the file's pages get its size");
    lent_refs[0] = 0;
    model_page = 0;
}

/** The faults that meet another of the same page. */
static void unlocked_other_rows(void)
{
    struct dshare *ds = read_map->ds;
    uint32_t misses;
    uintptr_t phys;

    check(read_once(1, other_brings, &phys) == 1 && phys == MODEL_OTHER && reads == 1 &&
              adopts == 0 && frame_freed == MODEL_FRAME && read_left_nothing(),
          "a page another fault brought during the read is used, and the read's frame goes back");
    misses = ds->misses;
    other_reads(1, other_ends);
    check(read_once(1, NULL, &phys) == 0 && phys == MODEL_OTHER && read_waits == 1 && reads == 0 &&
              ds->misses == misses && read_left_nothing(),
          "a fault of a page that another reads waits for it, is minor and counts no miss");
    other_reads(1, other_fails);
    check(read_once(1, NULL, &phys) == 1 && read_waits == 1 && read_again(1, 0x5a),
          "and reads the page itself when that read failed");
    other_reads(1, other_follows);
    check(read_once(1, NULL, &phys) == 1 && read_waits == 1 && reads == 1 && adopts == 1,
          "also when one more read of it is under way by then, since it waits once");
    check(ds->reads == &other_read && !other_read.next, "whose note stays");
    disk_read_end(ds, &other_read);
    model_ask_hook = other_brings;
    check(read_once(1, NULL, &phys) == 0 && phys == MODEL_OTHER && reads == 0 && read_waits == 0 &&
              read_left_nothing(),
          "a page another fault brought before this one had the lock is found, and not read");
    other_reads(0, NULL);
    check(read_once(1, NULL, &phys) == 1 && read_waits == 0 && reads == 1,
          "a read of another page is not waited for");
    disk_read_end(ds, &other_read);
    check(read_left_nothing(), "no note is left");
}

/** The faults that may neither wait for another's read of their page nor let
 * the file's lock go. */
static void unlocked_not_rows(void)
{
    uintptr_t phys;

    other_reads(1, NULL);
    current_proc->file_locks = 1;
    check(read_once(1, NULL, &phys) == 1 && read_waits == 0 && reads == 1 && reads_locked == 1,
          "a thread with a file's lock waits for no other's read and reads under the lock");
    current_proc->file_locks = 0;
    current_proc->ns_locks = 1;
    check(read_once(1, NULL, &phys) == 1 && read_waits == 0 && reads == 1 && reads_locked == 1,
          "and so does one with a mount's namespace lock");
    current_proc->ns_locks = 0;
    may_sleep = 0;
    check(read_once(1, NULL, &phys) == 1 && read_waits == 0 && reads == 1 && reads_locked == 1,
          "and a fault that may not sleep");
    may_sleep = 1;
    disk_read_end(read_map->ds, &other_read);
    check(read_left_nothing(), "no note is left by those either");
}

/** The reads that fail. */
static void unlocked_failure_rows(void)
{
    uintptr_t phys;

    read_fails = 1;
    check(read_once(1, NULL, &phys) == -EIO && phys == 0 && reads == 0 && read_wakes == 2 &&
              frame_freed == MODEL_FRAME && adopts == 0 && read_left_nothing(),
          "a read that fails gives its error, wakes who waits and leaves nothing");
    read_fails = 1;
    check(read_once(1, write_in, &phys) == 1 && read_again(1, 0x77),
          "one that fails while the page changes is made again");
    read_fails = 1;
    check(read_once(1, other_brings, &phys) == 0 && phys == MODEL_OTHER && read_left_nothing(),
          "and one that fails while another fault brings the page does no harm");
    frames_refused = 1;
    check(read_once(1, NULL, &phys) == -ENOMEM && phys == 0 && reads == 0 && frame_freed == 0 &&
              read_left_nothing(),
          "a fault that gets no frame says so, for its handler to make room");
    maps_refused = 1;
    check(read_once(1, NULL, &phys) == 1 && reads == PAGE_SIZE / KMAP_PIECE && reads_locked == 0 &&
              adopts == 1 && read_left_nothing(),
          "one that gets a frame and no mapping of it reads the page in pieces, without the lock");
}

/** The reads of a file that a writable shared mapping, `read_map`, stores
 * into. */
static void unlocked_store_rows(void)
{
    uintptr_t phys;

    check(read_once(0, stored_and_gone, &phys) == 1 && read_again(2, 0x77),
          "a page stored into, written back and reclaimed during a read of it is read again");
    check(read_once(1, look_on, &phys) == 1 && read_again(1, 0x5a) && met_notes &&
              cache_keeps == 1 && cache_faults == 1,
          "a page of such a file is read with the lock let go, and the cache keeps its frame");
    model_page = MODEL_OTHER;
    model_cached = 1;
    check(read_map->vf.share(&read_map->vf, 0, &phys, 0) == 0 && phys == MODEL_OTHER,
          "a page in memory, which may hold stores, goes before the cache's frame of it");
    model_cached = 0;
    lock_takes = lock_shares = 0;
    check(read_map->vf.mkwrite(&read_map->vf, 0, MODEL_OTHER) == 0 &&
              dshare_stored(read_map->ds, 0) && lock_takes == 0 && lock_shares == 1 && !file_held(),
          "a store's fault marks its page with the lock shared");
    (void)dshare_unmark_from(read_map->ds, 0);
}

/* ---- a fault's read of a run of pages into frames of its own ---- */

/* The bytes the last page of the run's file has. */
#define MANY_TAIL 100u
/* The page the rows of a run fault. */
#define RUN_PAGE  20u

/** Set up the file of `pages` pages with those from `from` to `to - 1` in
 * memory, memory short, and nothing that goes wrong. */
static void run_file(uint32_t pages, uint32_t from, uint32_t to)
{
    uint32_t i;

    k_memset(many_page, 0, sizeof(many_page));
    k_memset(many_refs, 0, sizeof(many_refs));
    for (i = 0; i < MANY_PAGES; i++) {
        many_file[i] = (uint8_t)(i + 1u);
    }
    model_free = MODEL_HIGH - 1u;
    for (i = from; i < to; i++) {
        many_page[i] = many_alloc();
        k_memset(many_bytes[many_at(many_page[i])], many_file[i],
                 i == pages - 1u ? MANY_TAIL : PAGE_SIZE);
        k_memset(many_bytes[many_at(many_page[i])] + MANY_TAIL, i == pages - 1u ? 0 : many_file[i],
                 PAGE_SIZE - MANY_TAIL);
    }
    model_size = (uint64_t)(pages - 1u) * PAGE_SIZE + MANY_TAIL;
    model_free = MODEL_HIGH - 1u;
    run_starts = MANY_PAGES;
    run_fails = 0;
    run_error = 0;
    run_late = 0;
    cache_has = 0;
    read_map->ds->misses = 0;
}

/* The protection of the region those faults are of. */
static uint32_t region_prot;

/** Fault page `pgoff` of that file with `hook` run in the middle of the
 * fault's first read, a run's or a page's; the share's answer, with the frame
 * in `*phys`. */
static int run_once(uint32_t pgoff, void (*hook)(void), uintptr_t *phys)
{
    runs = 0;
    run_first = run_count = 0;
    frame_freed = 0;
    read_waits = read_wakes = read_wakes_found = cache_stores = cache_keeps = 0;
    lock_takes = lock_shares = 0;
    read_page = pgoff;
    model_read_hook = hook;
    model_cached = 0;
    model_fault = fault_fails;
    cache_faults = reads = reads_locked = adopts = adopts_file = 0;
    *phys = 0;
    return read_map->vf.share(&read_map->vf, pgoff, phys, region_prot);
}

/** Whether the file has exactly the pages `from` to `to - 1` in memory, less
 * `without` when that is one of them, each with its own bytes, zeros past the
 * file's end and one reference, and the page in `phys`, if any, one more; no
 * other frame is held, and no note or lock is left. */
static int run_has(uint32_t from, uint32_t to, uint32_t without, uintptr_t phys)
{
    uint32_t i, at, held = 0, pages = 0, last = (uint32_t)(model_size / PAGE_SIZE);
    int ok = !read_map->ds->reads && !file_held() && !model_read_hook && !model_wait_hook &&
             !model_alloc_hook && lock_takes == 0;
    const uint8_t *b;

    for (i = 0; i < MANY_PAGES; i++) {
        if ((many_page[i] != 0) != (i >= from && i < to && i != without)) {
            ok = 0;
        }
        if (!many_page[i]) {
            continue;
        }
        pages++;
        at = many_at(many_page[i]);
        b = many_bytes[at];
        ok = ok && many_refs[at] == 1 + (many_page[i] == phys) && b[0] == many_file[i] &&
             b[MANY_TAIL - 1u] == many_file[i] &&
             b[PAGE_SIZE - 1] == (i == last ? 0 : many_file[i]) &&
             b[MANY_TAIL] == (i == last ? 0 : many_file[i]);
    }
    for (i = 0; i < MANY_FRAMES; i++) {
        held += many_refs[i] != 0;
    }
    return ok && held == pages;
}

/** Whether the fault read one run, of the pages `from` to `to - 1`. */
static int run_was(uint32_t from, uint32_t to)
{
    return runs == 1 && run_first == from && run_count == to - from;
}

/** The pages of a run. */
static void run_window_rows(void)
{
    uintptr_t phys;

    run_file(MANY_PAGES, 0, 0);
    check(run_once(RUN_PAGE, look_on, &phys) == 1 && phys == many_page[RUN_PAGE] && phys != 0,
          "a page the cache's read did not bring is read into a frame of the fault's own");
    check(run_was(4, 36) && cache_faults == 1 && reads == 0,
          "with those round it, 16 before it and 32 in all, in one read past the cache");
    check(run_has(4, 36, MANY_PAGES, phys) && adopts_file == 32,
          "each of which joins the file's pages under its lock");
    check(cache_stores == 32 && cache_keeps == 32, "and the cache's");
    check(read_wakes == 1 && read_wakes_found == 1,
          "before the end of the read wakes who waits for the page");
    run_file(MANY_PAGES, 0, RUN_PAGE);
    check(run_once(RUN_PAGE, NULL, &phys) == 1 && run_was(RUN_PAGE, MANY_PAGES) &&
              run_has(0, MANY_PAGES, MANY_PAGES, phys),
          "a stream, whose last pages are in memory, reads ahead, and zeros past the end");
    run_file(MANY_PAGES, 26, 27);
    check(run_once(RUN_PAGE, NULL, &phys) == 1 && run_was(4, 26) &&
              run_has(4, 27, MANY_PAGES, phys),
          "a run ends in front of a page in memory");
    run_file(MANY_PAGES, 0, 0);
    other_reads(26, NULL);
    check(run_once(RUN_PAGE, NULL, &phys) == 1 && run_was(4, 26) && read_waits == 0,
          "and in front of one that another fault reads");
    disk_read_end(read_map->ds, &other_read);
    run_file(MANY_PAGES, 0, 0);
    read_map->ds->misses = DISK_LOTS_MISSED;
    check(run_once(RUN_PAGE, NULL, &phys) == 1 && run_was(RUN_PAGE, RUN_PAGE + 1u) &&
              run_has(RUN_PAGE, RUN_PAGE + 1u, MANY_PAGES, phys),
          "a file that has missed often is read a page at a time");
    run_file(MANY_PAGES, 0, 0);
    cpu_table[0].current->reads_alone = 1;
    check(run_once(RUN_PAGE, NULL, &phys) == 1 && run_was(RUN_PAGE, RUN_PAGE + 1u),
          "and so is any while a fault that a group's limit refused waits for its frame");
    cpu_table[0].current->reads_alone = 0;
}

/** The runs that get too few frames, or none. */
static void run_frame_rows(void)
{
    uintptr_t phys;

    run_file(MANY_PAGES, 0, 0);
    model_free = MODEL_MIN - DISK_AROUND + 5u;
    check(run_once(RUN_PAGE, NULL, &phys) == 1 && run_was(RUN_PAGE, RUN_PAGE + 5u) &&
              run_has(RUN_PAGE, RUN_PAGE + 5u, MANY_PAGES, phys),
          "a run takes the free frames to a batch below the min mark, first for the pages behind");
    run_file(MANY_PAGES, RUN_PAGE + 2u, MANY_PAGES);
    model_free = MODEL_MIN - DISK_AROUND + 5u;
    check(run_once(RUN_PAGE, NULL, &phys) == 1 && run_was(RUN_PAGE - 3u, RUN_PAGE + 2u) &&
              run_has(RUN_PAGE - 3u, MANY_PAGES, MANY_PAGES, phys),
          "and then for those before");
    run_file(MANY_PAGES, 0, 0);
    model_free = 1;
    check(run_once(RUN_PAGE, NULL, &phys) == 1 && run_was(RUN_PAGE, RUN_PAGE + 1u),
          "the last frame of all goes to the fault's page");
    run_file(MANY_PAGES, 0, 0);
    frames_refused = 1;
    check(run_once(RUN_PAGE, NULL, &phys) == -ENOMEM && phys == 0 && runs == 0 &&
              run_has(0, 0, 0, 0),
          "and without one the fault says so, for its handler to make room");
}

/** A write of page 22 of the run's file, or of the fault's. */
static void run_writes(uint32_t page)
{
    many_file[page] = 0x77;
    other_writes((uint64_t)page * PAGE_SIZE, PAGE_SIZE);
}

/** A write of a page of the run beside the fault's. */
static void run_write_beside(void)
{
    run_writes(22);
}

/** A write of the fault's own page. */
static void run_write_own(void)
{
    run_writes(RUN_PAGE);
}

/** A truncation at page 22. */
static void run_cut_beside(void)
{
    other_cuts(22u * PAGE_SIZE, 0);
}

/** A truncation in front of the fault's page. */
static void run_cut_own(void)
{
    other_cuts((uint64_t)RUN_PAGE * PAGE_SIZE, 0);
}

/** A fault that may not let the lock go brings a page of the run. */
static void run_bring_beside(void)
{
    other_locks();
    many_page[22] = many_alloc();
    k_memset(many_bytes[many_at(many_page[22])], many_file[22], PAGE_SIZE);
    vfs_node_unlock(&read_map->file);
}

/** One brings the fault's own page. */
static void run_bring_own(void)
{
    other_locks();
    many_page[RUN_PAGE] = many_alloc();
    k_memset(many_bytes[many_at(many_page[RUN_PAGE])], many_file[RUN_PAGE], PAGE_SIZE);
    vfs_node_unlock(&read_map->file);
}

/** The fault that this one waits for brings the page it reads. */
static void run_other_ends(void)
{
    run_bring_own();
    disk_read_end(read_map->ds, &other_read);
}

/** Another fault begins to read the page while this one takes its frames. */
static void run_other_begins(void)
{
    other_reads(RUN_PAGE, run_other_ends);
}

/** Another does, and its read fails. */
static void run_other_in_vain(void)
{
    other_reads(RUN_PAGE, other_fails);
}

/** A writable shared mapping is made of the file. */
static void run_maps(void)
{
    other_maps();
}

/** The changes of the file in the middle of a run. */
static void run_change_rows(void)
{
    uintptr_t phys;

    run_file(MANY_PAGES, 0, 0);
    check(run_once(RUN_PAGE, run_write_beside, &phys) == 1 && run_was(4, 36) && reads == 0 &&
              run_has(4, 36, 22, phys),
          "a page of the run written meanwhile is left out, and the others are used");
    free_frame(phys);
    check(run_once(22, NULL, &phys) == 1 && run_was(22, 23) && run_has(4, 36, MANY_PAGES, phys),
          "and the next fault of it reads what was written");
    run_file(MANY_PAGES, 0, 0);
    check(run_once(RUN_PAGE, run_write_own, &phys) == 1 && runs == 1 && reads == 1 &&
              reads_locked == 0 && run_has(4, 36, MANY_PAGES, phys),
          "the fault's own page is then read again by itself, with the lock let go");
    run_file(MANY_PAGES, 0, 0);
    check(run_once(RUN_PAGE, run_cut_beside, &phys) == 1 && reads == 0 &&
              run_has(4, 22, MANY_PAGES, phys),
          "a cut inside the run leaves out the pages behind it");
    run_file(MANY_PAGES, 0, 0);
    check(run_once(RUN_PAGE, run_cut_own, &phys) == -ENXIO && phys == 0 && reads == 0 &&
              run_has(4, RUN_PAGE, MANY_PAGES, 0),
          "and one in front of the fault's page gives the end of the file");
}

/** The other faults that a run meets. */
static void run_other_rows(void)
{
    uintptr_t phys;

    run_file(MANY_PAGES, 0, 0);
    check(run_once(RUN_PAGE, run_bring_beside, &phys) == 1 && reads == 0 && adopts == 31 &&
              run_has(4, 36, MANY_PAGES, phys),
          "a page another fault brought meanwhile stays, and the run's frame of it goes back");
    run_file(MANY_PAGES, 0, 0);
    check(run_once(RUN_PAGE, run_bring_own, &phys) == 0 && reads == 0 && adopts == 31 &&
              run_has(4, 36, MANY_PAGES, phys),
          "and so does the fault's own, which is then a minor one");
    run_file(MANY_PAGES, 0, 0);
    other_reads(RUN_PAGE - 2u, other_fails);
    other_read.count = 8;
    check(run_once(RUN_PAGE, NULL, &phys) == 1 && read_waits == 1 && run_was(4, 36),
          "a fault of a page inside another's run waits for that run");
    run_file(MANY_PAGES, 0, 0);
    model_alloc_hook = run_other_begins;
    check(run_once(RUN_PAGE, NULL, &phys) == 0 && read_waits == 1 && runs == 0 && reads == 0 &&
              run_has(RUN_PAGE, RUN_PAGE + 1u, MANY_PAGES, phys),
          "one whose page another begins to read meanwhile gives its frames back and waits");
    run_file(MANY_PAGES, 0, 0);
    model_alloc_hook = run_other_in_vain;
    check(run_once(RUN_PAGE, NULL, &phys) == 1 && read_waits == 1 && run_was(4, 36) &&
              run_has(4, 36, MANY_PAGES, phys),
          "and reads its run itself when that read brought nothing");
}

/** The runs whose reads fail, and the answers that come late. */
static void run_failure_rows(void)
{
    uintptr_t phys;

    run_file(MANY_PAGES, 0, 0);
    run_fails = (uint64_t)1 << 22;
    check(run_once(RUN_PAGE, NULL, &phys) == 1 && reads == 0 && run_has(4, 36, 22, phys),
          "a page of the run that cannot be read is left out, and the others are used");
    run_file(MANY_PAGES, 0, 0);
    run_fails = (uint64_t)1 << RUN_PAGE;
    check(run_once(RUN_PAGE, NULL, &phys) == 1 && reads == 1 && run_has(4, 36, MANY_PAGES, phys),
          "the fault's own is read once more by itself");
    run_file(MANY_PAGES, 0, 0);
    run_fails = (uint64_t)1 << RUN_PAGE;
    read_fails = 1;
    check(run_once(RUN_PAGE, NULL, &phys) == -EIO && phys == 0 && run_has(4, 36, RUN_PAGE, 0),
          "whose error is the fault's");
    run_file(MANY_PAGES, 0, 0);
    run_starts = 18;
    check(run_once(RUN_PAGE, NULL, &phys) == 1 && reads == 0 && run_has(4, 22, MANY_PAGES, phys),
          "a run the disk took only the first pages of gives those");
    run_file(MANY_PAGES, 0, 0);
    run_error = -EIO;
    check(run_once(RUN_PAGE, NULL, &phys) == 1 && runs == 1 && reads == 1 &&
              run_has(RUN_PAGE, RUN_PAGE + 1u, MANY_PAGES, phys),
          "one it took nothing of leaves the page to be read by itself");
    run_file(MANY_PAGES, 0, 0);
    run_late = 1;
    check(run_once(RUN_PAGE, NULL, &phys) == 1 && reads == 0 && run_has(4, 36, MANY_PAGES, phys),
          "a fault waits for the answers that come after the call");
}

/** Whether the window `*w` is the `count` pages from `start`, at most 64,
 * without those of `have`, with `mark` marked. */
static int window_is(const struct filecache_window *w, uint32_t start, uint32_t count,
                     uint64_t have, uint32_t mark)
{
    return w->start == start && w->count == count && w->have[0] == (uint32_t)have &&
           w->have[1] == (uint32_t)(have >> 32) && w->mark == mark;
}

/** Fault page RUN_PAGE of the run's file in a region of protection `prot`, the
 * cache's read giving it nothing: whether the window it asked for was
 * `window_is`'s. */
static int window_was(uint32_t prot, uint32_t start, uint32_t count, uint64_t have, uint32_t mark)
{
    uintptr_t phys;

    region_prot = prot;
    (void)run_once(RUN_PAGE, NULL, &phys);
    region_prot = 0;
    return cache_faults == 1 && window_is(&fault_was, start, count, have, mark);
}

/** The runs of a file that a writable shared mapping stores into. */
static void run_store_rows(void)
{
    uintptr_t phys;

    run_file(MANY_PAGES, 0, 0);
    check(run_once(RUN_PAGE, run_maps, &phys) == 1 && run_has(4, 36, MANY_PAGES, phys) &&
              cache_keeps == 32,
          "a run that a writable shared mapping came upon gives the cache its frames");
    run_file(MANY_PAGES, 0, 0);
    check(run_once(RUN_PAGE, NULL, &phys) == 1 && run_was(4, 36) && cache_faults == 1 &&
              cache_keeps == 32 && run_has(4, 36, MANY_PAGES, phys),
          "and so does one of a file stored into, which the cache was asked for first");
    run_file(MANY_PAGES, 0, 0);
    check(window_was(0, 4, 32, 0, 28), "with the window and the mark of any other");
    read_map->ds->stores = 0;
}

/** The window a fault that finds its page absent has the cache read, by what is
 * in memory round it and by the region's protection. */
static void window_rows(void)
{
    run_file(MANY_PAGES, 0, 0);
    check(window_was(0, 4, 32, 0, 28),
          "a fault's window is 32 pages from 16 before it, its last quarter's first page marked");
    run_file(MANY_PAGES, 0, RUN_PAGE);
    check(window_was(0, RUN_PAGE, 28, 0, 41), "a stream's is the pages to come");
    run_file(MANY_PAGES, 26, 27);
    check(window_was(0, 4, 22, 0, 21), "it ends in front of a page in memory, marked past its own");
    run_file(MANY_PAGES, RUN_PAGE + 1u, MANY_PAGES);
    check(window_was(0, 4, 17, 0, FILECACHE_NO_MARK), "and has no mark when its own is the last");
    run_file(MANY_PAGES, 0, 0);
    check(window_was(VM_PROT_EXEC, 4, 32, 0, FILECACHE_NO_MARK) && read_map->ds->misses == 1,
          "a program's text has the window and no mark");
    run_file(MANY_PAGES, 0, 0);
    check(window_was(VM_PROT_RANDREAD, RUN_PAGE, 1, 0, FILECACHE_NO_MARK) &&
              read_map->ds->misses == 0,
          "a region read at random has its page alone, and says nothing of the misses");
    run_file(MANY_PAGES, 0, 0);
    check(window_was(VM_PROT_RANDREAD | VM_PROT_EXEC, 4, 32, 0, FILECACHE_NO_MARK),
          "but a program's text has its window also then");
    run_file(MANY_PAGES, 34, 38);
    read_map->ds->misses = DISK_LOTS_MISSED;
    check(window_was(VM_PROT_SEQREAD, RUN_PAGE, 28, 0xfu << 14, 38),
          "one read in order has the pages to come, over those in memory, also after misses");
    run_file(MANY_PAGES, 0, 0);
    cpu_table[0].current->reads_alone = 1;
    check(window_was(VM_PROT_SEQREAD, RUN_PAGE, 1, 0, FILECACHE_NO_MARK),
          "but its page alone while a refused fault of the thread's waits for its frame");
    cpu_table[0].current->reads_alone = 0;
}

/** Fault page `pgoff`, marked, of the run's file in a region of protection
 * `prot`: how many windows were started ahead. */
static int ahead_once(uint32_t pgoff, uint32_t prot)
{
    uintptr_t phys;

    model_mark = pgoff;
    aheads = mark_asks = 0;
    region_prot = prot;
    (void)run_once(pgoff, NULL, &phys);
    region_prot = 0;
    return aheads;
}

/** A fault that comes to a window's mark has the next window read. */
static void ahead_rows(void)
{
    run_file(MANY_PAGES, 0, 12);
    check(ahead_once(8, 0) == 1 && window_is(&ahead_was, 12, 32, 0, 12) && cache_faults == 0 &&
              model_mark == FILECACHE_NO_MARK,
          "a fault of a marked page in memory starts the pages past those there, and no wait");
    check(ahead_once(8, 0) == 1 && ahead_once(9, 0) == 1, "each mark starts one");
    model_mark = FILECACHE_NO_MARK;
    aheads = 0;
    run_file(MANY_PAGES, 0, 10);
    cache_has = 0x3fu << 10;
    check(ahead_once(8, 0) == 1 && window_is(&ahead_was, 16, 32, 0, 16),
          "the pages the cache is reading are past already");
    run_file(MANY_PAGES, 0, 0);
    check(ahead_once(RUN_PAGE, 0) == 1 && cache_faults == 1 && ahead_was.start == RUN_PAGE + 1u,
          "a page still being read has the next window started before it is waited for");
    run_file(MANY_PAGES, 0, 24);
    many_page[26] = many_page[23];
    check(ahead_once(8, 0) == 1 && window_is(&ahead_was, 24, 24, 1u << 2, 24),
          "a window goes over a page in memory and ends with the file");
    many_page[26] = 0;
    run_file(MANY_PAGES, 0, MANY_PAGES);
    check(ahead_once(8, 0) == 0 && ahead_once(MANY_PAGES - 1u, 0) == 0,
          "none is started with every page in memory, or at the file's end");
    run_file(MANY_PAGES, 0, 12);
    check(ahead_once(8, VM_PROT_RANDREAD) == 0 && model_mark == 8 && mark_asks == 0,
          "nor in a region read at random, which leaves the mark");
    cpu_table[0].current->reads_alone = 1;
    check(ahead_once(8, 0) == 0 && model_mark == 8 && mark_asks == 0,
          "nor while a refused fault of the thread's waits for its frame");
    cpu_table[0].current->reads_alone = 0;
    cpu_table[0].current->file_locks = 1;
    check(ahead_once(8, 0) == 0 && model_mark == 8, "nor by a thread that may not wait");
    cpu_table[0].current->file_locks = 0;
    read_map->ds->stores = 1;
    check(ahead_once(8, 0) == 1 && window_is(&ahead_was, 12, 32, 0, 12),
          "a file stored into has its next window started too");
    read_map->ds->stores = 0;
    model_mark = FILECACHE_NO_MARK;
}

/** The windows of a disk that asks for 40 pages. */
static void long_window_rows(void)
{
    model_window = 40;
    run_file(MANY_PAGES, 0, 0);
    check(window_was(0, 0, 40, 0, 30),
          "a longer window is round the fault's page too, its last quarter's first page marked");
    run_file(MANY_PAGES, 42, 43);
    many_page[34] = many_page[42];
    check(window_was(0, 0, 34, 0, 25), "and ends in front of a page in memory past the 32nd");
    many_page[34] = 0;
    run_file(MANY_PAGES, 42, 43);
    check(ahead_once(6, 0) == 1 && window_is(&ahead_was, 7, 40, (uint64_t)1 << 35, 7),
          "the next is as long, and goes over a page in memory past its 32nd");
    run_file(MANY_PAGES, 0, 43);
    check(ahead_once(4, 0) == 1 && window_is(&ahead_was, 43, 5, 0, 43),
          "and begins past as many in memory");
    run_file(MANY_PAGES, 0, 0);
    check(window_was(VM_PROT_SEQREAD, RUN_PAGE, 28, 0, RUN_PAGE + 20u),
          "a region read in order has its second half marked");
    model_window = 32;
}

/** A fault reads the pages round its own into frames of its own when the cache
 * brings none (`disk_run_fetch`), through the mapping `read_map`. */
static void run_rows(void)
{
    many = 1;
    window_rows();
    ahead_rows();
    long_window_rows();
    run_window_rows();
    run_frame_rows();
    run_change_rows();
    run_other_rows();
    run_failure_rows();
    run_store_rows();
    run_file(MANY_PAGES, 0, 0);
    many = 0;
    model_free = 1000;
    model_size = 2 * PAGE_SIZE;
    frames_out = 0;
}

/** A fault that has to read its page by itself does so with the file's lock let
 * go (`disk_page_fetch`), and meets every change of the page that may come
 * between; and one that reads the pages round it too. */
static void unlocked_rows(void)
{
    static struct process faulting;
    struct vfs_mount disk;
    struct open_file ofd;
    struct vm_file *f, *s;
    uintptr_t phys;
    fd_entry_t e;

    model_mount(&disk);
    k_memset(&ofd, 0, sizeof(ofd));
    k_memset(&e, 0, sizeof(e));
    ofd.vmnt = &disk;
    ofd.ino = 12;
    e.type = FD_TYPE_FILE;
    e.flags = FD_FLAG_READ | FD_FLAG_WRITE;
    e.ofd = &ofd;
    f = filemap_private(&e, NULL, 1);
    check(f != NULL, "a private mapping is made");
    if (!f) {
        return;
    }
    faulting.in_syscall = 1;
    cpu_table[0].current = &faulting;
    may_sleep = model_keeps = 1;
    read_map = (struct filemap *)f;
    unlocked_change_rows();
    unlocked_cut_rows();
    unlocked_other_rows();
    unlocked_not_rows();
    unlocked_failure_rows();
    check(
        read_once(1, other_maps, &phys) == 1 && read_again(1, 0x5a) && cache_keeps == 1 &&
            given_epoch == model_epoch,
        "a page read while a writable shared mapping is made is the cache's frame like any other");
    read_map->ds->stores = 0;
    run_rows();
    s = filemap_disk_shared(&e);
    check(s != NULL, "a writable shared mapping is made");
    if (s) {
        read_map = (struct filemap *)s;
        unlocked_store_rows();
    }
    may_sleep = model_keeps = model_cached = 0;
    model_fault = NULL;
    model_page = 0;
    model_size = 2 * PAGE_SIZE;
    model_epoch = 0;
    read_byte = 0x5a;
    cpu_table[0].current = NULL;
    if (s) {
        s->release(s);
    }
    f->release(f);
    check(maps == NULL && dshare_count == 0, "the release leaves no mapping");
}

/** Reclaim the model frame, which `entries` entries map and `held` holders
 * without one, with the file cache's reference when `cached`: whether the
 * page left the file's pages, with whether the frame went back in `*freed`. */
static int reclaim_leaves(uint32_t entries, uint32_t held, int cached, int *freed)
{
    model_page = MODEL_FRAME;
    lent_refs[0] = 0;
    lock_takes = lock_shares = 0;
    reclaim_entries = entries;
    reclaim_cached = cached;
    reclaim_refs = 1u + entries + held + (cached ? 1u : 0u);
    reclaim_remembered = 0;
    check(filemap_reclaim(MODEL_FRAME, freed) == RMAP_UNMAPPED && reclaim_entries == 0 &&
              lock_takes == 0 && lock_shares == 0 && lent_refs[0] == 0,
          "reclaim takes every entry with no lock of the file, and gives its reference back");
    return model_page == 0;
}

/* The mapping `walk_hold_rows` releases, and what is left of it at the end of
 * the walk that the release waits for. */
static struct filemap *walked;
static uint32_t walked_users;

/** The walk's end, for the release that waits. */
static void walk_ends(void)
{
    walked_users = walked->ds->users;
    walk_put(walked);
}

/** The release of `f`, the mapping of a disk file, while a walk of reclaim
 * looks at the file's pages through it waits for the walk's end, and only then
 * lets the record and the file go. */
static void walk_hold_rows(struct vm_file *f)
{
    int waits = read_waits, wakes = model_wakes;

    walked = (struct filemap *)f;
    ref_get(&walked->holds);
    walked_users = 0;
    model_wait_hook = walk_ends;
    f->release(f);
    check(read_waits == waits + 1 && model_wakes == wakes + 1 && walked_users == 1,
          "a release waits for the walk that uses the mapping, whose end wakes it");
}

/**
 * What reclaim leaves in the file's pages (`disk_may_take`). A fault of the
 * read-only mapping `f` finds the page and holds a reference on it alone;
 * reclaim then takes the entry another mapping has of it, and a write(2) of
 * the file follows, before the fault maps the frame it holds. The page must
 * still be the file's, so that the write is in that frame.
 */
static void reclaim_rows(void)
{
    struct vfs_mount disk;
    struct open_file ofd;
    struct vm_file *f;
    fd_entry_t e;
    uintptr_t phys = 0;
    uint8_t buf[16];
    int freed;

    model_mount(&disk);
    k_memset(&ofd, 0, sizeof(ofd));
    k_memset(&e, 0, sizeof(e));
    ofd.vmnt = &disk;
    ofd.ino = 11;
    e.type = FD_TYPE_FILE;
    e.flags = FD_FLAG_READ;
    e.ofd = &ofd;
    f = filemap_disk_shared(&e);
    check(f && !filemap_disk_stores(&disk, 11), "a read-only shared mapping is made");
    if (!f) {
        return;
    }
    k_memset(&reclaim_region, 0, sizeof(reclaim_region));
    reclaim_region.start = 0x400000u;
    reclaim_region.end = 0x401000u;
    reclaim_region.file = f;
    model_size = 2 * PAGE_SIZE;
    model_page = MODEL_FRAME;
    k_memset(model_bytes, 0x11, sizeof(model_bytes));
    check(f->share(f, 0, &phys, 0) == 0 && phys == MODEL_FRAME, "a fault finds the page in memory");
    walk_of = (struct filemap *)f;
    check(!reclaim_leaves(1, 1, 0, &freed) && !freed && reclaim_remembered == 0,
          "a page a fault holds and has yet to map stays the file's");
    k_memset(buf, 0x22, sizeof(buf));
    filemap_disk_written(&disk, 11, 0, buf, sizeof(buf));
    check(model_bytes[0] == 0x22 && model_bytes[15] == 0x22 && model_bytes[16] == 0x11,
          "so that a write before the fault maps it is in the frame it maps");
    check(!reclaim_leaves(1, 1, 1, &freed) && !freed && reclaim_cached,
          "and stays when the file cache holds the frame as well");
    check(reclaim_leaves(2, 0, 0, &freed) && freed && reclaim_remembered == 1,
          "a page that its entries alone held leaves, its frame goes back and its eviction is "
          "remembered");
    check(reclaim_leaves(2, 0, 1, &freed) && freed && reclaim_remembered == 1 && !reclaim_cached,
          "and one the file cache holds too leaves both, and its frame goes back at once");
    reclaim_uncaches = 1;
    check(reclaim_leaves(2, 0, 1, &freed) && freed && reclaim_remembered == 1 && !reclaim_uncaches,
          "as does one that the cache lets go while reclaim counts who holds it");
    check(walk_of->holds == 1, "each walk gave its hold back");
    walk_of = NULL;
    model_page = 0;
    walk_hold_rows(f);
    check(maps == NULL && dshare_count == 0, "the release leaves no mapping");
}

static struct vm_file *writeback_file(struct vfs_mount *mnt, struct open_file *ofd);

/* Whether `idle_gives`' pass ended a round over the files. */
static int idle_ended;

/** Have reclaim look for pages no entry maps, `scan` entries at most, with
 * the model frame in the file's pages and `held` holders of it besides them:
 * the frames that came back. */
static uint32_t idle_gives(uint32_t scan, uint32_t held, int cached, int *same)
{
    int asked = lock_takes + lock_shares;
    uint32_t freed, scanned;

    model_page = MODEL_FRAME;
    reclaim_cached = cached;
    reclaim_refs = 1u + reclaim_entries + held + (cached ? 1u : 0u) + lent_refs[0];
    reclaim_remembered = 0;
    freed = filemap_scan(32, scan, &scanned, &idle_ended, same);
    check(lock_takes + lock_shares == asked, "a pass takes no lock of a file");
    check(scanned <= scan, "a pass looks at no more than it was let");
    check(idle_ended || !*same, "only one that ends a round says that the next would find nothing");
    return freed;
}

/**
 * The pages no entry maps, in the pages of a file that `f`, a writable shared
 * mapping of it, still maps elsewhere, as after the unmap of a window over it:
 * they go back, and each kind that must stay does.
 */
static void idle_page_rows(struct vm_file *f)
{
    struct dshare *ds = ((struct filemap *)f)->ds;
    int same;

    ds->sh.held = 1;
    reclaim_entries = 0;
    check(idle_gives(16, 0, 0, &same) == 1 && model_page == 0 && reclaim_remembered == 1 && !same &&
              f->refs == 1,
          "a page no entry maps goes back while another mapping of its file lives");
    check(idle_gives(16, 0, 1, &same) == 1 && model_page == 0 && reclaim_refs == 0,
          "and so does one the file cache holds too");
    reclaim_entries = 1;
    check(idle_gives(16, 0, 0, &same) == 0 && model_page != 0 && same,
          "one an entry maps is left to the page lists, and nothing is left to look at");
    reclaim_entries = 0;
    check(idle_gives(16, 1, 0, &same) == 0 && model_page != 0 && !same,
          "one a fault found and has yet to map stays and is looked at again");
    model_pinned = 1;
    check(idle_gives(16, 0, 0, &same) == 0 && model_page != 0 && !same,
          "one a device holds stays and is looked at again");
    model_pinned = 0;
    file_locked = 1;
    check(idle_gives(16, 0, 0, &same) == 1 && model_page == 0 && file_locked == 1,
          "a file whose lock another holds gives its page all the same");
    file_locked = 0;
}

/** Nor does a dirty page go before a pass has written it. A page may go through
 * a mapping of the file, `f`, that waits for its release. */
static void idle_dirty_rows(struct vm_file *f)
{
    struct dshare *ds = ((struct filemap *)f)->ds;
    int same;

    model_page = MODEL_FRAME;
    check(f->mkwrite(f, 0, MODEL_FRAME) == 0 && dshare_dirty(ds) == 1, "a store marks the page");
    check(idle_gives(16, 0, 0, &same) == 0 && model_page != 0 && !same && dshare_dirty(ds) == 1,
          "a dirty page stays until it is written");
    check(filemap_msync(f, 0) == 0 && dshare_dirty(ds) == 0 && idle_gives(16, 0, 0, &same) == 1 &&
              model_page == 0,
          "and goes back once a pass has written it");
    f->refs = 0;
    check(idle_gives(16, 0, 0, &same) == 1 && model_page == 0 && f->refs == 0 &&
              ((struct filemap *)f)->holds == 1,
          "a mapping whose last reference has gone gets no new one, and its release waits");
    f->refs = 1;
}

/** Another thread's pass while one is in the file. */
static void idle_beside(void)
{
    uint32_t scanned = 0;
    int ended, same;

    check(filemap_scan(32, 16, &scanned, &ended, &same) == 0 && scanned == 1 && !same,
          "a pass beside another takes nothing");
    check(!ended, "and does not end the round that the other is in");
}

/** A walk that stops for its budget goes on from there, and a round is said to
 * leave nothing to look at only when no page lost its last entry in it. A round
 * is ended by the pass that came through it, and by no other. */
static void idle_walk_rows(void)
{
    int same;

    reclaim_entries = 1;
    (void)idle_gives(16, 0, 0, &same);
    check(idle_gives(1, 0, 0, &same) == 0 && !same && !idle_ended &&
              idle_gives(16, 0, 0, &same) == 0 && same && idle_ended,
          "a round over two passes ends once every record was looked at");
    (void)idle_gives(1, 0, 0, &same);
    reclaim_unmapped++;
    check(idle_gives(16, 0, 0, &same) == 0 && !same,
          "one during which a page lost its last entry asks for another");
    check(idle_gives(16, 0, 0, &same) == 0 && same, "which finds nothing");
    model_walk_hook = idle_beside;
    check(idle_gives(16, 0, 0, &same) == 0 && same && idle_ended && !model_walk_hook,
          "a pass beside which another came ends its round itself");
    reclaim_entries = 0;
}

/** The walk keeps its place in the pages of the file of `f`: it goes on behind
 * the 40 holes before the one page there, 16 looks at a time. */
static void idle_place_row(struct vm_file *f)
{
    struct dshare *ds = ((struct filemap *)f)->ds;
    uint32_t i, freed = 0;
    int same;

    model_at = 40;
    ds->sh.npages = 41;
    for (i = 0; i < 3; i++) {
        freed += idle_gives(16, 0, 0, &same);
        check(!same, "a walk under way asks for another pass");
    }
    check(freed == 1, "a walk of a file's pages goes on where the last pass ended");
    model_at = 0;
    ds->sh.npages = 1;
}

/* The pages reclaim passed over that a short wait gives. */
static int busy_pages;

/** Count a page that a short wait gives. */
void mem_reclaim_busy(void)
{
    busy_pages++;
}

/* The mapping whose file the parties in the middle of a reclaim use. */
static struct vm_file *idle_file;

/** A fault finds the page that reclaim is about to take. */
static void idle_found(void)
{
    uintptr_t phys = 0;

    check(idle_file->share(idle_file, 0, &phys, 0) == 0 && phys == MODEL_FRAME,
          "a fault finds the page until reclaim has taken it");
}

/** A store's fault marks it. */
static void idle_marked(void)
{
    check(idle_file->mkwrite(idle_file, 0, MODEL_FRAME) == 0, "a store's fault marks it");
    lock_takes--; /* which counts reclaim's */
}

/** A truncation takes it out of the file. */
static void idle_cut(void)
{
    model_page = 0;
}

/** Reclaim comes while another party is at the page's bytes. */
static void idle_meets(void)
{
    int same;

    check(idle_gives(16, 0, 0, &same) == 0 && model_page == MODEL_FRAME && !same,
          "a page whose bytes a thread is at stays");
}

/** What comes just before the hold in which reclaim takes a page. */
static void idle_race_rows(struct vm_file *f)
{
    struct dshare *ds = ((struct filemap *)f)->ds;
    uint8_t buf[16];
    int same;

    ds->sh.size = model_size;
    model_take_hook = idle_found;
    check(idle_gives(16, 0, 0, &same) == 0 && model_page == MODEL_FRAME && lent_refs[0] == 1 &&
              !same,
          "a page that a fault finds just before reclaim takes it stays the file's");
    lent_refs[0] = 0;
    k_memset(buf, 0x33, sizeof(buf));
    filemap_disk_written(ds->mnt, ds->ino, 0, buf, sizeof(buf));
    check(model_bytes[0] == 0x33, "so that a write reaches the frame which the fault then maps");
    model_take_hook = idle_marked;
    check(idle_gives(16, 0, 0, &same) == 0 && model_page == MODEL_FRAME && dshare_dirty(ds) == 1 &&
              !same,
          "one that a store marks just before stays, with its mark");
    check(filemap_msync(f, 0) == 0 && dshare_dirty(ds) == 0, "and is written by the next pass");
    model_take_hook = idle_cut;
    check(idle_gives(16, 0, 0, &same) == 0 && model_page == 0 && reclaim_remembered == 0,
          "one that a truncation takes first is no eviction, and its frame is not reclaim's");
}

/** Reclaim beside those who are at a page's bytes: a write-back pass, whose
 * page is clean by its mark from before the write, a write(2), a growth of the
 * file and a read(2). */
static void idle_bytes_rows(struct vm_file *f, struct open_file *ofd)
{
    struct dshare *ds = ((struct filemap *)f)->ds;
    uint8_t buf[16];
    int same;

    model_page = MODEL_FRAME;
    check(f->mkwrite(f, 0, MODEL_FRAME) == 0, "a store marks the page once more");
    k_memset(model_bytes, 0x44, sizeof(model_bytes));
    model_write_hook = idle_meets;
    check(filemap_msync(f, 0) == 0 && !model_write_hook && disk_bytes[0] == 0x44 &&
              dshare_dirty(ds) == 0 && lent_refs[0] == 0,
          "a pass writes a page that reclaim met");
    check(f->mkwrite(f, 0, MODEL_FRAME) == 0, "a store marks it again");
    model_write_hook = idle_meets;
    disk_error = -EIO;
    check(filemap_msync(f, 0) == -EIO && !model_write_hook && model_page == MODEL_FRAME &&
              dshare_dirty(ds) == 1,
          "one whose write fails has the page still, and its mark");
    disk_error = 0;
    check(filemap_msync(f, 0) == 0 && dshare_dirty(ds) == 0, "and the next pass writes it");
    k_memset(buf, 0x55, sizeof(buf));
    model_map_hook = idle_meets;
    filemap_disk_written(ds->mnt, ds->ino, 0, buf, sizeof(buf));
    check(!model_map_hook && model_bytes[0] == 0x55 && lent_refs[0] == 0,
          "a write(2) puts its bytes into a page that reclaim met");
    model_map_hook = idle_meets;
    k_memset(buf, 0, sizeof(buf));
    check(filemap_read_resident(ofd, 0, (char *)buf, sizeof(buf)) == (int32_t)sizeof(buf) &&
              !model_map_hook && buf[0] == 0x55 && buf[15] == 0x55 && lent_refs[0] == 0,
          "a read(2) copies one");
    model_size = 100;
    model_ino = ds->ino;
    model_map_hook = idle_meets;
    file_locked = 1;
    filemap_file_grows(ds->mnt, ((struct filemap *)f)->file.node, 2 * PAGE_SIZE);
    file_locked = 0;
    check(!model_map_hook && model_bytes[99] == 0x44 && model_bytes[100] == 0 && lent_refs[0] == 0,
          "a growth of the file zeroes the tail of one");
    model_ino = 0;
    model_size = 2 * PAGE_SIZE;
    check(idle_gives(16, 0, 0, &same) == 1 && model_page == 0,
          "and each lets the page go, which reclaim then takes");
}

/** Have reclaim for a memory group look for pages no entry maps, as
 * `idle_gives` does for the machine, from the group's place `hand`. */
static uint32_t group_gives(struct filemap_hand *hand, uint32_t scan, int *ended)
{
    uint32_t freed, scanned;

    model_page = MODEL_FRAME;
    reclaim_cached = 0;
    reclaim_refs = 1u;
    freed = filemap_scan_group(hand, 32, scan, &scanned, ended);
    check(scanned <= scan, "a group's pass looks at no more than it was let");
    return freed;
}

/** A group's walk over the 40 holes before the one page of the file of `f`, 16
 * looks at a time, beside the machine's, which stays at its own place. */
static void group_walk_rows(struct vm_file *f)
{
    struct dshare *ds = ((struct filemap *)f)->ds;
    struct filemap_hand hand;
    uint32_t place;
    int same, ended;

    k_memset(&hand, 0, sizeof(hand));
    model_at = 40;
    ds->sh.npages = 41;
    (void)idle_gives(16, 0, 0, &same);
    place = ds->idle.page;
    check(place != 0 && group_gives(&hand, 16, &ended) == 0 && !ended &&
              group_gives(&hand, 16, &ended) == 0 && !ended,
          "a group's walk that stops for its budget has not ended");
    check(group_gives(&hand, 16, &ended) == 1 && model_page == 0,
          "and comes to the page from its own place");
    check(ds->idle.page == place, "which leaves the machine's walk where it was");
    k_memset(&hand, 0, sizeof(hand));
    hand.bucket = DSHARE_BUCKETS - 1u;
    hand.below = 1;
    check(group_gives(&hand, 64, &ended) == 0 && ended && group_gives(&hand, 64, &ended) == 1,
          "a walk that begins behind the last file ends, and the next one takes the page");
    k_memset(&hand, 0, sizeof(hand));
    file_locked = 1;
    lock_takes = lock_shares = 0;
    check(group_gives(&hand, 64, &ended) == 1 && file_locked == 1 && lock_takes == 0 &&
              lock_shares == 0,
          "it waits for no lock of a file");
    file_locked = 0;
    ds->idle.page = 0;
    model_at = 0;
    ds->sh.npages = 1;
}

/** The rows of the walks for the pages that no entry maps. */
static void idle_rows(void)
{
    struct vfs_mount disk;
    struct open_file ofd;
    struct vm_file *f;

    k_memset(&ofd, 0, sizeof(ofd));
    model_mount(&disk);
    f = writeback_file(&disk, &ofd);
    if (!f) {
        return;
    }
    check(filemap_msync(f, 0) == 0, "the mapping's first store is written");
    lent_refs[0] = lent_refs[1] = 0;
    idle_file = f;
    idle_page_rows(f);
    idle_dirty_rows(f);
    idle_walk_rows();
    idle_place_row(f);
    idle_race_rows(f);
    idle_bytes_rows(f, &ofd);
    group_walk_rows(f);
    model_page = 0;
    f->release(f);
    check(dshare_count == 0, "the release leaves no record");
}

/** The last mapping of a file goes while a truncation of it sleeps in its
 * unmap: the record stays until the truncation has
 * done with it, which the address sanitizer judges, and goes with it. */
static void truncated_record_row(void)
{
    struct vfs_mount disk;
    struct open_file ofd;
    fd_entry_t e;

    model_mount(&disk);
    k_memset(&ofd, 0, sizeof(ofd));
    k_memset(&e, 0, sizeof(e));
    ofd.vmnt = &disk;
    ofd.ino = 12;
    e.type = FD_TYPE_FILE;
    e.flags = FD_FLAG_READ;
    e.ofd = &ofd;
    unmapped_in_cut = filemap_disk_shared(&e);
    check(unmapped_in_cut && dshare_count == 1, "a mapping of a file is made");
    filemap_file_truncated(&disk, 12, 0);
    check(!unmapped_in_cut && maps == NULL && dshare_count == 0,
          "a truncation outlives the last mapping of its file and frees the record");
}

/** The record of the file `f` maps, a disk file's. */
static struct dshare *record_of(struct vm_file *f)
{
    return ((struct filemap *)f)->ds;
}

/** Make one dirty shared page for release, retry and EOF-tail rows. */
static struct vm_file *writeback_file(struct vfs_mount *mnt, struct open_file *ofd)
{
    fd_entry_t e;
    struct vm_file *f;
    struct filemap *m;

    k_memset(&e, 0, sizeof(e));
    e.type = FD_TYPE_FILE;
    e.flags = FD_FLAG_READ | FD_FLAG_WRITE;
    e.ofd = ofd;
    ofd->vmnt = mnt;
    ofd->ino = 93;
    model_nino_errs = 0;
    model_open(ofd);
    f = filemap_disk_shared(&e);
    check(f != NULL, "a shared writeback mapping is made");
    if (!f) {
        return NULL;
    }
    m = (struct filemap *)f;
    m->ds->sh.npages = 1;
    model_page = MODEL_FRAME;
    model_size = PAGE_SIZE;
    k_memset(model_bytes, 0x65, sizeof(model_bytes));
    k_memset(disk_bytes, 0, sizeof(disk_bytes));
    disk_writes = disk_error = 0;
    err_records = sb_records = 0;
    check(f->mkwrite(f, 0, model_page) == 0, "the page is marked for a shared store");
    return f;
}

/** A failed final write lets the mapping and its descriptor go and keeps
 * the dirty page, its bit and the record's own writer, opened at the
 * mapping, and records its failure for syncfs and in the file's sequence;
 * fsync writes the page, lets the writer and the record go, and reports the
 * release's failure, which its own pass repaired, once, as Linux's fsync
 * reports the inode's error through the file's cursor (j168's finding 1). */
static void writeback_retry_rows(void)
{
    struct vfs_mount mnt;
    struct open_file ofd;
    struct vm_file *f;
    struct dshare *ds;
    int freed, released;

    model_mount(&mnt);
    k_memset(&ofd, 0, sizeof(ofd));
    f = writeback_file(&mnt, &ofd);
    if (!f) {
        return;
    }
    ds = record_of(f);
    freed = shmem_frees;
    released = backing_releases;
    disk_error = -EIO;
    vm_file_put(f);
    vm_file_reap();
    check(!maps && dshare_count == 1 && ds->ndirty == 1 && ds->writers == 0 && ds->wr_handle &&
              ds->users == 1 && shmem_frees == freed && backing_releases == released + 1 &&
              writers_open() == 1 && writer_mount == &mnt,
          "a failed final write frees the mapping and its descriptor and keeps its page, bit "
          "and the record's writer");
    check(err_records == 0 && sb_records == 1 && model_ino_errno(&mnt, ofd.ino) == EIO,
          "and records its failure once for syncfs and in the file's own sequence");
    disk_error = 0;
    check(model_fsync(&ofd) == -EIO && disk_bytes[0] == 0x65 && disk_bytes[PAGE_SIZE - 1] == 0x65,
          "fsync retries the stored bytes and reports the release's failure");
    check(dshare_count == 0 && shmem_frees == freed + 1 && backing_releases == released + 1 &&
              writers_open() == 0 && node_holds == 0 && model_fsync(&ofd) == 0,
          "the successful retry frees the record and its writer, and the next fsync answers 0");
}

/** Final release allocates no buffer, and fsync writes the stores of a
 * writer whose last reference went before its release runs. */
static void writeback_release_rows(void)
{
    struct vfs_mount mnt;
    struct open_file ofd;
    struct vm_file *f;
    extern unsigned long kheap_host_largest;

    model_mount(&mnt);
    k_memset(&ofd, 0, sizeof(ofd));
    f = writeback_file(&mnt, &ofd);
    if (!f) {
        return;
    }
    kheap_host_largest = 1;
    vm_file_put(f);
    vm_file_reap();
    kheap_host_largest = 0;
    check(!maps && disk_writes > 0 && disk_bytes[PAGE_SIZE - 1] == 0x65,
          "final unmap needs no heap allocation to write its dirty page");

    f = writeback_file(&mnt, &ofd);
    if (!f) {
        return;
    }
    vm_file_put(f);
    check(filemap_sync_file(&ofd) == 0 && disk_writes == 1 && disk_bytes[0] == 0x65,
          "fsync writes a queued writer's stores without waiting for its release");
    check(model_dead == f && !f->dead && record_of(f)->ndirty == 0,
          "and leaves the release queued and the page clean while the writer lives");
    vm_file_reap();
    check(!maps && !model_dead && dshare_count == 0 && disk_writes == 1,
          "the queued writer's release finds the page clean and lets the record go");
}

/* The mapping whose last put the late-put row makes while a sync writes. */
static struct vm_file *late_put;

/** Drop the last reference of `late_put`, as another processor's unmap may
 * while a sync writes. */
static void late_put_now(void)
{
    vm_file_put(late_put);
}

/** A last put while a sync writes cannot hide the mapping's stored bytes. */
static void writeback_late_put_rows(void)
{
    struct vfs_mount mnt;
    struct open_file ofd;
    struct vm_file *f;

    model_mount(&mnt);
    k_memset(&ofd, 0, sizeof(ofd));
    f = writeback_file(&mnt, &ofd);
    if (!f) {
        return;
    }
    late_put = f;
    model_unlock_hook = late_put_now;
    check(filemap_sync_file(&ofd) == 0 && disk_writes > 0 && disk_bytes[0] == 0x65 &&
              disk_bytes[PAGE_SIZE - 1] == 0x65,
          "a writer whose last put lands while the sync writes is written back");
    check(model_dead == f && f->refs == 0 && record_of(f)->ndirty == 0,
          "and its release stays queued with the page clean");
    vm_file_reap();
    check(!model_dead && !maps && dshare_count == 0,
          "a later reap frees the writer after its stores reached the file");
}

/* The description the producer maps. */
static struct open_file *producer_ofd;

/** While a sync writes page 0: map the file writable, store into page 0,
 * grow the file's pages to two with page 1 dirty, and drop the mapping. */
static void writeback_produce(void)
{
    fd_entry_t e;
    struct vm_file *f;

    k_memset(&e, 0, sizeof(e));
    e.type = FD_TYPE_FILE;
    e.flags = FD_FLAG_READ | FD_FLAG_WRITE;
    e.ofd = producer_ofd;
    f = filemap_disk_shared(&e);
    check(f != NULL, "the producer makes a writable mapping");
    if (f) {
        check(f->mkwrite(f, 0, model_page) == 0, "the producer marks its store");
        model_bytes[0] = 0x66;
        record_of(f)->sh.npages = 2;
        check(dshare_mark(record_of(f), 1) == 0, "the producer dirties a later page");
        vm_file_put(f);
    }
}

/** A producer while a sync writes cannot extend the sync past the pages
 * the file had when it began, nor leak a hold on a description. */
static void writeback_bounded_rows(void)
{
    struct vfs_mount mnt;
    struct open_file ofd;
    struct vm_file *f;
    int holds = backing_holds;

    model_mount(&mnt);
    k_memset(&ofd, 0, sizeof(ofd));
    f = writeback_file(&mnt, &ofd);
    if (!f) {
        return;
    }
    vm_file_put(f);
    producer_ofd = &ofd;
    model_unlock_hook = writeback_produce;
    check(filemap_sync_file(&ofd) == 0 && disk_writes == 1 && disk_bytes[0] == 0x65,
          "fsync writes the pages the file had as it began and returns");
    check(model_dead && !model_dead->refs && backing_holds == holds + 2,
          "the producer's mapping and the first one wait for a reap, with no leaked sync hold");
    producer_ofd = NULL;
    vm_file_reap();
    check(!model_dead && !maps && !dshare_count && backing_holds == holds && disk_bytes[0] == 0x66,
          "the last release writes the producer's store, and a bit past the end writes nothing");
}

/** A retry by sync(2) alone frees what a failed release kept, the file's
 * record with it, and leaves the error in the file's own sequence, which
 * the next fsync of the description reports once: the case of j168's
 * finding 1. A description opened after the failure and before anyone
 * reported it reports it once too, and one opened after the report does
 * not: the case of j169's finding 1. */
static void writeback_sync_retry_rows(void)
{
    struct vfs_mount mnt;
    struct open_file ofd, between, after;
    struct vm_file *f;
    int released;

    model_mount(&mnt);
    k_memset(&ofd, 0, sizeof(ofd));
    k_memset(&between, 0, sizeof(between));
    k_memset(&after, 0, sizeof(after));
    f = writeback_file(&mnt, &ofd);
    if (!f) {
        return;
    }
    released = backing_releases;
    disk_error = -EIO;
    vm_file_put(f);
    vm_file_reap();
    check(!maps && dshare_count == 1, "the failed final write keeps the file's record");
    between.vmnt = &mnt;
    between.ino = ofd.ino;
    model_sample(&between, &mnt);
    disk_error = 0;
    (void)filemap_sync_all(NULL);
    check(!maps && !model_dead && backing_releases == released + 1 && disk_bytes[0] == 0x65 &&
              dshare_count == 0 && !filemap_disk_mapped(&mnt, ofd.ino) && writers_open() == 0 &&
              mount_enters == 0 && entered_mount == &mnt,
          "a successful sync(2) frees the kept pages, the writer and the file's record, inside "
          "the mount");
    check(model_fsync(&ofd) == -EIO, "the next fsync reports the release's failure");
    check(model_fsync(&ofd) == 0, "and reports it once");
    after.vmnt = &mnt;
    after.ino = ofd.ino;
    model_sample(&after, &mnt);
    check(model_fsync(&between) == -EIO,
          "a description opened after the failure, before its report, reports it");
    check(model_fsync(&between) == 0, "once");
    check(model_fsync(&after) == 0, "and one opened after the report does not");
}

/** A shared mapping of the file of `ofd` through the description `own`,
 * which `writeback_file` gave `ofd`'s mount and inode, open for writing
 * when `write`. */
static struct vm_file *second_mapping(struct open_file *ofd, struct open_file *own, int write)
{
    fd_entry_t e;

    own->vmnt = ofd->vmnt;
    own->ino = ofd->ino;
    model_open(own);
    k_memset(&e, 0, sizeof(e));
    e.type = FD_TYPE_FILE;
    e.flags = FD_FLAG_READ | (write ? FD_FLAG_WRITE : 0u);
    e.ofd = own;
    return filemap_disk_shared(&e);
}

/**
 * A failed release records its failure for syncfs and in the file's own
 * sequence, and MS_SYNC after it, whose retry writes every
 * store, reports it through the region's description, as Linux's msync
 * checks the file's cursor into the inode's error; the fsync of that
 * description and of a descriptor dup(2) or fork(2) made of it answer 0
 * after, and so does a description opened after the report. A description
 * open before the failure reports it once at fsync and once at syncfs,
 * though the retry wrote the page (j168's finding 1). A failed write is
 * MS_ASYNC's answer, which the region's description is not told again, and
 * is told once to the fsync and once to the syncfs of another description.
 * The region here maps through a description open only for reading, so the
 * failed release is the file's last writer; the retry writes through the
 * record's own writer, and the later failure through a new writable
 * mapping.
 */
static void msync_retry_rows(void)
{
    struct vfs_mount mnt;
    struct open_file ofd, ofd2, ofd3, early, late;
    fd_entry_t dup;
    struct vm_file *f, *g, *h;
    struct dshare *ds;
    int rc;

    model_mount(&mnt);
    k_memset(&ofd, 0, sizeof(ofd));
    k_memset(&ofd2, 0, sizeof(ofd2));
    k_memset(&ofd3, 0, sizeof(ofd3));
    k_memset(&early, 0, sizeof(early));
    k_memset(&late, 0, sizeof(late));
    f = writeback_file(&mnt, &ofd);
    if (!f) {
        return;
    }
    ds = record_of(f);
    g = second_mapping(&ofd, &ofd2, 0);
    check(g != NULL, "a second shared mapping, through its own description, is made");
    if (!g) {
        return;
    }
    early.vmnt = &mnt;
    early.ino = ofd.ino;
    model_sample(&early, &mnt);
    disk_error = -EIO;
    vm_file_put(f);
    vm_file_reap();
    check(ds->wr_handle && ds->ndirty == 1, "the failed final write keeps its writer");
    disk_error = 0;
    k_memset(disk_bytes, 0, sizeof(disk_bytes));
    rc = filemap_msync(g, 1);
    check(rc == -EIO && disk_bytes[0] == 0x65 && disk_bytes[PAGE_SIZE - 1] == 0x65,
          "MS_SYNC retries the stored bytes and reports the release's failure");
    check(model_fsync(&ofd2) == 0, "fsync of the msync's description does not report it again");
    dup.ofd = &ofd2;
    check(model_fsync(dup.ofd) == 0, "nor does fsync of a dup'd or forked descriptor");
    late.vmnt = &mnt;
    late.ino = ofd.ino;
    model_sample(&late, &mnt);
    check(model_fsync(&late) == 0, "nor of a description opened after the failure");
    check(model_fsync(&early) == -EIO,
          "fsync of a description open before the failure reports it, though the retry wrote it");
    check(model_fsync(&early) == 0, "once");
    check(model_syncfs(&early) == -EIO, "and its syncfs is told");
    check(model_syncfs(&early) == 0, "once");
    check(ds->users == 1 && !ds->wr_handle && ds->ndirty == 0 && writers_open() == 0,
          "the retry cleaned the page and let the record's writer go");
    h = second_mapping(&ofd, &ofd3, 1);
    check(h && h->mkwrite(h, 0, model_page) == 0, "a new writable mapping stores again");
    disk_error = -EIO;
    check(filemap_msync(g, 0) == -EIO, "MS_ASYNC answers a failed write");
    disk_error = 0;
    check(model_fsync(&ofd2) == 0, "which fsync of the same description does not report again");
    check(model_fsync(&early) == -EIO && model_fsync(&early) == 0 && model_syncfs(&early) == -EIO &&
              model_syncfs(&early) == 0,
          "while another description's fsync and its syncfs are each told once");
    if (h) {
        vm_file_put(h);
    }
    vm_file_put(g);
    vm_file_reap();
    check(!maps && dshare_count == 0 && !model_dead && writers_open() == 0,
          "the msync rows leave no mapping and no writer");
}

/* The description the mapping of the order rows maps through. */
static struct open_file *order_ofd;

/** What another thread does once a write of page 0 has let the file's lock
 * go: map the file writable, store 0x77 into page 0, which `mkwrite` marks
 * dirty again, unmap it, and see its release's write fail. */
static void order_store_after(void)
{
    fd_entry_t e;
    struct vm_file *c;

    k_memset(&e, 0, sizeof(e));
    e.type = FD_TYPE_FILE;
    e.flags = FD_FLAG_READ | FD_FLAG_WRITE;
    e.ofd = order_ofd;
    c = filemap_disk_shared(&e);
    check(c && c->mkwrite(c, 0, model_page) == 0, "a later mapping marks its store");
    model_bytes[0] = 0x77;
    disk_error = -EIO;
    if (c) {
        vm_file_put(c);
    }
}

/**
 * A release whose write-back succeeds cannot let go of stores another
 * mapping made after the release wrote their page, whose own release then
 * failed: the release reads no pass's answer to decide what goes, and the
 * later store's bit keeps the page and the record, with the record's own
 * writer (the order j134's finding names at filemap.c:1069 of fe3fcb500).
 */
static void release_order_rows(void)
{
    struct vfs_mount mnt;
    struct open_file ofd;
    struct vm_file *f;
    struct dshare *ds;
    int freed, released;

    model_mount(&mnt);
    k_memset(&ofd, 0, sizeof(ofd));
    f = writeback_file(&mnt, &ofd);
    if (!f) {
        return;
    }
    ds = record_of(f);
    freed = shmem_frees;
    released = backing_releases;
    order_ofd = &ofd;
    model_unlock_hook = order_store_after;
    vm_file_put(f);
    vm_file_reap();
    check(disk_bytes[0] == 0x65 && !maps && dshare_count == 1 && ds->ndirty == 1 && ds->wr_handle &&
              shmem_frees == freed && backing_releases == released + 2,
          "a release's success keeps a later failed release's store dirty, with the writer");
    disk_error = 0;
    (void)filemap_sync_all(NULL);
    check(disk_bytes[0] == 0x77 && dshare_count == 0 && shmem_frees == freed + 1 &&
              backing_releases == released + 2 && writers_open() == 0,
          "and sync writes the later store before the record and its writer go");
    (void)model_fsync(&ofd);
}

/** The later mapping's store and its release, run while a sync writes:
 * `order_store_after`, then the release, which fails. */
static void sync_order_after(void)
{
    order_store_after();
    vm_file_reap();
}

/**
 * A sync whose write of every page succeeds, after a release failed, cannot
 * let go of stores a mapping made after the sync wrote their page and whose
 * own release then failed (j134's finding, at filemap.c:618-620 of
 * fe3fcb500): the page keeps its bit, and the record its writer, until a
 * write that succeeds.
 */
static void sync_order_rows(void)
{
    struct vfs_mount mnt;
    struct open_file ofd;
    struct vm_file *f;
    struct dshare *ds;
    int freed, released;

    model_mount(&mnt);
    k_memset(&ofd, 0, sizeof(ofd));
    f = writeback_file(&mnt, &ofd);
    if (!f) {
        return;
    }
    ds = record_of(f);
    freed = shmem_frees;
    released = backing_releases;
    disk_error = -EIO;
    vm_file_put(f);
    vm_file_reap();
    check(ds->wr_handle && ds->ndirty == 1, "a failed final write keeps the record's writer");
    disk_error = 0;
    order_ofd = &ofd;
    model_unlock_hook = sync_order_after;
    check(filemap_sync_file(&ofd) == 0 && disk_bytes[0] == 0x65,
          "a sync writes the failed release's page before the later store");
    check(ds->writers == 0 && ds->ndirty == 1 && ds->wr_handle && dshare_count == 1 &&
              shmem_frees == freed && backing_releases == released + 2,
          "and its success keeps the later failed release's store dirty, with the writer");
    disk_error = 0;
    (void)filemap_sync_all(NULL);
    check(disk_bytes[0] == 0x77 && dshare_count == 0 && shmem_frees == freed + 1 &&
              backing_releases == released + 2 && writers_open() == 0,
          "and sync writes the later store before the record and its writer go");
    (void)model_fsync(&ofd);
}

/* The retries of `retry_rows`, each a pass that may write the page a failed
 * release left dirty. */
enum retry_kind { RETRY_SYNC, RETRY_FSYNC, RETRY_MSYNC, RETRY_FLUSHER, RETRY_RELEASE, RETRIES };

/**
 * A page a failed final release left dirty is written, and the record and
 * its writer go, after a retry by any of the passes: sync(2), fsync, msync
 * of another mapping, the flusher (`filemap_writeback_by`), and the release
 * of a writable mapping made after the failure, which is the file's last
 * writer. An unmount is in the way of the first two: sync(2) waits for it and
 * looks at the record again, and the flusher passes over the record, says so,
 * and writes it at its next pass.
 * After each, the description open at the failure reports it once at its
 * fsync (j168's finding 1).
 */
static void retry_rows(void)
{
    static const char *const names[RETRIES] = {"sync(2)", "fsync", "msync", "the flusher",
                                               "a later release"};
    struct vfs_mount mnt;
    struct open_file ofd, own;
    struct vm_file *f, *g;
    struct dshare *ds;
    int kind, freed, released;

    for (kind = 0; kind < RETRIES; kind++) {
        model_mount(&mnt);
        k_memset(&ofd, 0, sizeof(ofd));
        k_memset(&own, 0, sizeof(own));
        f = writeback_file(&mnt, &ofd);
        if (!f) {
            return;
        }
        ds = record_of(f);
        freed = shmem_frees;
        released = backing_releases;
        disk_error = -EIO;
        vm_file_put(f);
        vm_file_reap();
        g = kind == RETRY_MSYNC || kind == RETRY_RELEASE
                ? second_mapping(&ofd, &own, kind == RETRY_RELEASE)
                : NULL;
        check(dshare_count == 1 && ds->ndirty == 1 && ds->wr_handle,
              "a failed final write leaves the page dirty and the record its writer");
        disk_error = 0;
        k_memset(disk_bytes, 0, sizeof(disk_bytes));
        switch (kind) {
        case RETRY_SYNC:
            unmount_refuses = 2;
            unmount_waits = 0;
            (void)filemap_sync_all(NULL);
            check(unmount_waits == 2 && unmount_refuses == 0,
                  "sync(2) waits for each unmount in its way");
            break;
        case RETRY_FLUSHER:
            unmount_refuses = 1;
            unmount_waits = 0;
            check(filemap_writeback_by(NULL) == 1 && unmount_waits == 0 && ds->ndirty == 1 &&
                      dshare_count == 1,
                  "the flusher waits for no unmount and says that it passed over a file");
            unmount_refuses = 0;
            check(filemap_writeback_by((const struct writeback_own *)&file_locked) == 0 &&
                      ds->ndirty == 1,
                  "another device's flusher leaves the file's pages");
            check(filemap_writeback_by(NULL) == 0, "and passes over none after it");
            break;
        case RETRY_FSYNC:
            (void)filemap_sync_file(&ofd);
            break;
        case RETRY_MSYNC:
            check(g && filemap_msync(g, 0) == 0, "msync of another mapping writes the page");
            break;
        case RETRY_RELEASE:
        default:
            break;
        }
        if (g) {
            vm_file_put(g);
            vm_file_reap();
        }
        check(disk_bytes[0] == 0x65 && disk_bytes[PAGE_SIZE - 1] == 0x65 && dshare_count == 0 &&
                  !maps && shmem_frees == freed + 1 &&
                  backing_releases == released + 1 + (g != NULL) && writers_open() == 0,
              names[kind]);
        check(model_fsync(&ofd) == -EIO && model_fsync(&ofd) == 0,
              "and the description open at the failure reports it once after the retry");
    }
}

/** A refused write-back keeps the page dirty without recording an error
 * for later fsync and syncfs. A sync that cannot write it still fails, and
 * the next fsync writes the whole page and succeeds. */
static void refusal_retry(void)
{
    struct vfs_mount mnt;
    struct open_file ofd;
    struct vm_file *f;
    struct dshare *ds;
    uint32_t i;

    model_mount(&mnt);
    k_memset(&ofd, 0, sizeof(ofd));
    f = writeback_file(&mnt, &ofd);
    if (!f) {
        return;
    }
    ds = record_of(f);
    disk_error = -ENOMEM;
    vm_file_put(f);
    vm_file_reap();
    check(!maps && ds->ndirty == 1 && ds->wr_handle,
          "a refused release keeps the dirty page and its writer");
    check(model_fsync(&ofd) == -ENOMEM && ds->ndirty == 1,
          "fsync fails while memory is still refused");
    check(model_ino_errno(&mnt, ofd.ino) == 0 && sb_records == 0 && err_records == 0,
          "the refused writes record no write-back error");
    disk_error = 0;
    check(model_fsync(&ofd) == 0 && model_syncfs(&ofd) == 0,
          "fsync and syncfs succeed after the refusal ends");
    for (i = 0; i < PAGE_SIZE; i++) {
        if (disk_bytes[i] != 0x65) {
            break;
        }
    }
    check(i == PAGE_SIZE && dshare_count == 0 && writers_open() == 0,
          "fsync wrote the whole page and released the writer");
}

/** A truncation to zero takes a failed release's dirty page with the rest,
 * and the next pass lets the record and its writer go, writing nothing. */
static void truncate_rows(void)
{
    struct vfs_mount mnt;
    struct open_file ofd;
    struct vm_file *f;
    struct dshare *ds;
    int released;

    model_mount(&mnt);
    k_memset(&ofd, 0, sizeof(ofd));
    f = writeback_file(&mnt, &ofd);
    if (!f) {
        return;
    }
    ds = record_of(f);
    released = backing_releases;
    disk_error = -EIO;
    vm_file_put(f);
    vm_file_reap();
    disk_error = 0;
    disk_writes = 0;
    filemap_file_truncated(&mnt, ofd.ino, 0);
    check(ds->ndirty == 0 && !dshare_stored(ds, 0) && dshare_count == 1,
          "a truncation to zero clears the dirty page's bit");
    (void)filemap_sync_all(NULL);
    check(disk_writes == 0 && dshare_count == 0 && backing_releases == released + 1 &&
              writers_open() == 0,
          "and the next pass lets the record and its writer go, writing nothing");
    (void)model_fsync(&ofd);
}

/** `filemap_disk_written` copies the bytes it is given into the file's
 * dirty page in memory, with no read of the file, and the page's write-back
 * keeps them. That the descriptor write gives it the bytes the file system
 * accepted, from one kernel copy of the caller's buffer, is the open model's
 * row (`tests/host/open_hosttest.c`, j153's finding 2). */
static void written_copy_rows(void)
{
    struct vfs_mount mnt;
    struct open_file ofd;
    struct vm_file *f;
    uint8_t buf[16];
    int before;

    model_mount(&mnt);
    k_memset(&ofd, 0, sizeof(ofd));
    f = writeback_file(&mnt, &ofd);
    if (!f) {
        return;
    }
    k_memset(buf, 0x5a, sizeof(buf));
    read_fails = 100;
    before = reads;
    filemap_disk_written(&mnt, ofd.ino, 0, buf, sizeof(buf));
    check(read_fails == 100 && reads == before && model_bytes[0] == 0x5a &&
              model_bytes[15] == 0x5a && model_bytes[16] == 0x65 && !cpu_mapped &&
              record_of(f)->ndirty == 1,
          "filemap_disk_written copies its bytes into the dirty page, with no read");
    read_fails = 0;
    vm_file_put(f);
    vm_file_reap();
    check(disk_bytes[0] == 0x5a && disk_bytes[16] == 0x65 && dshare_count == 0,
          "and the page's write-back keeps the bytes it copied");
}

/** A failed final write on a mount whose device has gone drops the dirty
 * page, so that the record and its writer go; the pass's failure is
 * recorded once for syncfs, and the lost stores once for every
 * description's fsync (`dshare_drop`), since no later pass answers them. */
static void gone_rows(void)
{
    struct vfs_mount mnt;
    struct open_file ofd;
    struct vm_file *f;
    int released;

    model_mount(&mnt);
    k_memset(&ofd, 0, sizeof(ofd));
    f = writeback_file(&mnt, &ofd);
    if (!f) {
        return;
    }
    released = backing_releases;
    disk_error = -EIO;
    mount_gone = 1;
    vm_file_put(f);
    vm_file_reap();
    check(!maps && dshare_count == 0 && backing_releases == released + 1 && err_records == 1 &&
              sb_records == 1 && writers_open() == 0 && node_holds == 0 &&
              model_fsync(&ofd) == -EIO,
          "a failed final write on a gone device drops the page, lets the writer go and tells "
          "fsync of the lost stores");
    mount_gone = 0;
    disk_error = 0;
}

/** The unmount of the base mount of a file whose failed release left its
 * page dirty, which comes once nothing holds the mount, writes the page,
 * drops it if the write fails, lets the writer go and frees the record, as
 * Linux's last unmount writes and evicts; the unmount of another mount
 * leaves them. */
static void unmount_rows(void)
{
    struct vfs_mount mnt, other;
    struct open_file ofd;
    struct vm_file *f;
    struct dshare *ds;
    int fail;

    for (fail = 0; fail < 2; fail++) {
        model_mount(&mnt);
        model_mount(&other);
        k_memset(&ofd, 0, sizeof(ofd));
        f = writeback_file(&mnt, &ofd);
        if (!f) {
            return;
        }
        ds = record_of(f);
        disk_error = -EIO;
        vm_file_put(f);
        vm_file_reap();
        disk_writes = 0;
        filemap_unmount(&other);
        check(disk_writes == 0 && dshare_count == 1 && ds->ndirty == 1 && ds->wr_handle,
              "an unmount of another mount leaves the dirty page and the writer");
        disk_error = fail ? -ENOSPC : 0;
        err_records = 0;
        filemap_unmount(&mnt);
        check(dshare_count == 0 && writers_open() == 0 && node_holds == 0 && err_records == fail &&
                  (fail || disk_bytes[0] == 0x65),
              fail ? "the base's unmount drops a page it cannot write and lets the writer go"
                   : "the base's unmount writes the page and lets the writer go");
        disk_error = 0;
        (void)model_fsync(&ofd);
    }
}

/**
 * A remount read-only writes the dirty pages of the files of its base mount
 * first (`filemap_sync_mount`), and none of another mount's, as Linux syncs
 * the file system before the change; a failed write is the remount's
 * answer, with the page still dirty and the writer kept, so that the
 * remount is refused and no store is lost, and one that succeeds lets the
 * writer and the record go.
 */
static void remount_rows(void)
{
    struct vfs_mount mnt, other;
    struct open_file ofd;
    struct vm_file *f;
    struct dshare *ds;

    model_mount(&mnt);
    model_mount(&other);
    k_memset(&ofd, 0, sizeof(ofd));
    f = writeback_file(&mnt, &ofd);
    if (!f) {
        return;
    }
    ds = record_of(f);
    disk_error = -EIO;
    vm_file_put(f);
    vm_file_reap();
    disk_error = 0;
    disk_writes = 0;
    check(filemap_sync_mount(&other) == 0 && disk_writes == 0 && dshare_count == 1 &&
              ds->ndirty == 1,
          "a remount of another mount writes nothing of the file");
    disk_error = -ENOSPC;
    check(filemap_sync_mount(&mnt) == -ENOSPC && dshare_count == 1 && ds->ndirty == 1 &&
              ds->wr_handle,
          "a write that fails is the remount's answer and keeps the page dirty");
    disk_error = 0;
    check(filemap_sync_mount(&mnt) == 0 && disk_bytes[0] == 0x65 && dshare_count == 0 &&
              writers_open() == 0 && node_holds == 0,
          "a remount that can write the page writes it, and the record goes");
}

/**
 * The put of a file with no name left that leaves only its record's
 * writer's holds drops its dirty page unwritten and lets the writer and the
 * record go (`filemap_evict_unlinked`), as Linux's evict drops an unlinked
 * inode's pages, since nothing can read them; while a mapping of the file
 * lives, and for another node, it does nothing.
 */
static void evict_rows(void)
{
    struct vfs_mount mnt;
    struct open_file ofd;
    struct vm_file *f;
    struct dshare *ds;
    void *node;
    int other;

    model_mount(&mnt);
    k_memset(&ofd, 0, sizeof(ofd));
    f = writeback_file(&mnt, &ofd);
    if (!f) {
        return;
    }
    ds = record_of(f);
    node = ds->wr_node;
    filemap_evict_unlinked(&mnt, ofd.ino, node);
    check(dshare_count == 1 && ds->ndirty == 1 && ds->wr_handle,
          "nothing is dropped while a mapping lives");
    disk_error = -EIO;
    vm_file_put(f);
    vm_file_reap();
    disk_error = 0;
    disk_writes = 0;
    filemap_evict_unlinked(&mnt, ofd.ino, &other);
    check(dshare_count == 1 && ds->ndirty == 1 && ds->wr_handle, "nor for another node");
    filemap_evict_unlinked(&mnt, ofd.ino, node);
    check(dshare_count == 0 && writers_open() == 0 && node_holds == 0 && disk_writes == 0 &&
              err_records == 0,
          "the last put drops the page unwritten, records no error, and lets the writer and "
          "the record go");
}

/* The file of `evict_in_pass_row`. */
static struct vfs_mount *late_mount;
static void *late_node;
static uint64_t model_ino;

/** The put of a removed file that leaves only its record's holds, as
 * `ext2_put` makes it. */
static void put_leaves_record(const struct vfs_ref *r)
{
    filemap_evict_unlinked(r->mnt, model_ino, r->node);
}

/** Another holder's last put of the file, inside a pass: the pass's hold
 * stays, so the put is not the one that leaves the record's alone. */
static void put_in_pass(void)
{
    struct vfs_ref file;

    file.mnt = late_mount;
    file.node = late_node;
    vfs_ref_put(&file);
    check(dshare_count == 1 && node_holds == 2, "a put inside a pass leaves the pass's hold");
}

/**
 * The last put of a removed file inside a pass whose write fails: the put
 * leaves the pages to the pass, whose own put after it is then the last and
 * drops them with the record, as Linux's evict waits for the write-back of
 * an inode (fs/inode.c:800). Without the pass's hold nothing would ask
 * again, and the file would keep its inode until a later pass could write.
 */
static void evict_in_pass_row(void)
{
    struct vfs_mount mnt;
    struct open_file ofd;
    struct vfs_ref other;
    struct vm_file *f;

    model_mount(&mnt);
    k_memset(&ofd, 0, sizeof(ofd));
    f = writeback_file(&mnt, &ofd);
    if (!f) {
        return;
    }
    late_mount = other.mnt = &mnt;
    late_node = other.node = record_of(f)->wr_node;
    model_ino = ofd.ino;
    disk_error = -EIO;
    vm_file_put(f);
    vm_file_reap();
    vfs_ref_hold(&other);
    model_write_hook = put_in_pass;
    model_put_hook = put_leaves_record;
    check(filemap_sync_mount(&mnt) != 0, "a pass over a removed file fails");
    disk_error = 0;
    check(!model_write_hook && !model_put_hook && dshare_count == 0 && writers_open() == 0 &&
              node_holds == 0,
          "and its own put, the last, lets the page and the record go");
    model_write_hook = NULL;
    model_put_hook = NULL;
}

/**
 * A page stored to through a bind mount, whose last write failed with
 * ENOSPC, survives the bind: the record's writer is opened on the base, the
 * mapping's description, the bind's last hold, goes with the mapping, and
 * an unmount of the bind reaches no record, so that sync(2), once space is
 * freed, writes the store (j153's finding 1). A writer that cannot be
 * opened fails the mapping and leaves no record.
 */
static void bind_rows(void)
{
    struct vfs_mount base, bind;
    struct open_file ofd;
    struct vm_file *f;
    struct dshare *ds;
    fd_entry_t e;
    int released;

    model_mount(&base);
    model_mount(&bind);
    k_memset(&ofd, 0, sizeof(ofd));
    bind.bind_of = &base;
    f = writeback_file(&bind, &ofd);
    if (!f) {
        return;
    }
    ds = record_of(f);
    check(ds->mnt == &base && writer_mount == &base && writers_open() == 1,
          "a mapping through a bind gives its record the base and a writer opened there");
    released = backing_releases;
    disk_error = -ENOSPC;
    vm_file_put(f);
    vm_file_reap();
    check(!maps && backing_releases == released + 1 && ds->ndirty == 1 && ds->wr_handle &&
              err_records == 0 && sb_records == 1,
          "a final write that fails with ENOSPC lets the mapping and its description go and "
          "keeps the page dirty");
    filemap_unmount(&bind);
    check(dshare_count == 1 && ds->ndirty == 1 && ds->wr_handle,
          "the bind's unmount reaches no record");
    disk_error = 0;
    (void)filemap_sync_all(NULL);
    check(disk_bytes[0] == 0x65 && dshare_count == 0 && writers_open() == 0 && node_holds == 0 &&
              entered_mount == &base && mount_enters == 0,
          "once space is freed, sync(2), inside the base, writes the store and the record goes");
    (void)model_fsync(&ofd);
    k_memset(&e, 0, sizeof(e));
    e.type = FD_TYPE_FILE;
    e.flags = FD_FLAG_READ | FD_FLAG_WRITE;
    e.ofd = &ofd;
    open_error = -ENOMEM;
    f = filemap_disk_shared(&e);
    open_error = 0;
    check(!f && !maps && dshare_count == 0 && writers_open() == 0 && node_holds == 0,
          "a writer that cannot be opened fails the mapping and leaves no record");
}

/* The other file, the watching description and what its fsync said, of
 * `two_pass_rows`. */
static struct open_file *other_ofd, *watch_ofd;
static int watch_said;

/** While the first pass writes: a pass over another file of the same file
 * system fails and records, and a description's syncfs reports that. */
static void other_pass_fails(void)
{
    check(filemap_sync_file(other_ofd) == -ENOSPC, "the other file's pass fails");
    watch_said = model_syncfs(watch_ofd);
}

/**
 * Two passes over two files of one file system that each fail record each
 * failure for syncfs: a record the second made while the first slept, and a
 * syncfs that reported it, do not keep the first from recording its own, so
 * the description hears it at its next syncfs (j153's finding 3), as Linux's
 * write-back records at each failing site. The fsync of a third file hears
 * neither, as Linux reports a write-back's error only to its inode's files.
 */
static void two_pass_rows(void)
{
    struct vfs_mount mnt;
    struct open_file ofd, other, watch;
    struct vm_file *f, *g;
    fd_entry_t e;

    model_mount(&mnt);
    k_memset(&ofd, 0, sizeof(ofd));
    k_memset(&other, 0, sizeof(other));
    k_memset(&watch, 0, sizeof(watch));
    f = writeback_file(&mnt, &ofd);
    if (!f) {
        return;
    }
    other.vmnt = &mnt;
    other.ino = 94;
    model_open(&other);
    k_memset(&e, 0, sizeof(e));
    e.type = FD_TYPE_FILE;
    e.flags = FD_FLAG_READ | FD_FLAG_WRITE;
    e.ofd = &other;
    g = filemap_disk_shared(&e);
    if (g) {
        record_of(g)->sh.npages = 1;
    }
    check(g && g->mkwrite(g, 0, model_page) == 0, "a second file of the mount is stored to");
    watch.vmnt = &mnt;
    watch.ino = 95;
    model_sample(&watch, &mnt);
    other_ofd = &other;
    watch_ofd = &watch;
    watch_said = 0;
    disk_error = -ENOSPC;
    model_write_hook = other_pass_fails;
    check(filemap_sync_file(&ofd) == -ENOSPC && watch_said == -ENOSPC && sb_records == 2 &&
              err_records == 0,
          "a pass that fails after another pass recorded and was reported records its own");
    check(model_syncfs(&watch) == -ENOSPC, "so a description that heard the other's hears it");
    check(model_syncfs(&watch) == 0, "once");
    check(model_fsync(&watch) == 0, "and fsync of a third file hears neither");
    disk_error = 0;
    if (g) {
        vm_file_put(g);
    }
    vm_file_put(f);
    vm_file_reap();
    check(!maps && dshare_count == 0 && writers_open() == 0,
          "the two files' releases write their pages and leave no writer");
}

/** A shared mapping of the file `ino` of `mnt` through `ofd`, open for
 * writing, with its page 0 stored to; NULL when it cannot be made. */
static struct vm_file *stored_file(struct vfs_mount *mnt, struct open_file *ofd, uint64_t ino)
{
    struct vm_file *f = writeback_file(mnt, ofd);

    if (f) { /* the file's number is `writeback_file`'s: map the one asked for */
        fd_entry_t e = ((struct filemap *)f)->entry;

        vm_file_put(f);
        vm_file_reap();
        ofd->ino = ino;
        f = filemap_disk_shared(&e);
    }
    if (f) {
        record_of(f)->sh.npages = 1;
        check(f->mkwrite(f, 0, model_page) == 0, "the file's page is stored to");
    }
    return f;
}

/**
 * The release of a disk file's mapping writes its stored pages back. The
 * record leaves its bucket before the mapping lets its description go, after
 * which a new file may have the inode number: were it found then, the new
 * file would map the old one's pages.
 */
static void release_rows(void)
{
    struct vfs_mount mnt;
    struct open_file ofd;
    struct vm_file *f;

    model_mount(&mnt);
    k_memset(&ofd, 0, sizeof(ofd));
    f = writeback_file(&mnt, &ofd);
    if (!f) {
        return;
    }
    ends_ofd = &ofd;
    ends_mapped = -1;
    vm_file_put(f);
    vm_file_reap();
    check(disk_bytes[0] == 0x65 && file_locked == 0,
          "the release writes the pages back and lets the file's lock go");
    check(ends_mapped == 0, "the record is not found once the description goes");
    ends_ofd = NULL;
}

/** A file that backs a loop device is not mapped for writing, asked under
 * the file's lock, and the refusal leaves no record; a mapping counts as one
 * the attach of a device finds, a shared one alone. */
static void loop_rows(void)
{
    struct vfs_mount mnt;
    struct open_file ofd;
    struct vm_file *f;
    fd_entry_t e;

    model_mount(&mnt);
    k_memset(&ofd, 0, sizeof(ofd));
    k_memset(&e, 0, sizeof(e));
    ofd.vmnt = &mnt;
    ofd.ino = 21;
    e.type = FD_TYPE_FILE;
    e.flags = FD_FLAG_READ | FD_FLAG_WRITE;
    e.ofd = &ofd;
    model_loop = 1;
    f = filemap_disk_shared(&e);
    check(!f && dshare_count == 0 && writers_open() == 0 && node_holds == 0 &&
              !filemap_disk_stores(&mnt, 21),
          "a loop device's file is not mapped for writing, and no record is left");
    model_loop = 0;
    f = filemap_private(&e, NULL, 1);
    check(f && filemap_disk_mapped(&mnt, 21) && !filemap_disk_shared_mapped(&mnt, 21),
          "a private mapping keeps no device off its file");
    if (f) {
        vm_file_put(f);
    }
    e.flags = FD_FLAG_READ;
    f = filemap_disk_shared(&e);
    check(f && filemap_disk_shared_mapped(&mnt, 21), "a shared one does");
    if (f) {
        vm_file_put(f);
    }
    vm_file_reap();
    check(dshare_count == 0 && !filemap_disk_shared_mapped(&mnt, 21), "until it goes");
}

/** Store into page 0 of `ds` and sync the file, whose bytes then are the
 * page's: the writes that took, or the sync's error. */
static int piece_sync(struct vm_file *f, struct open_file *ofd, uint8_t byte)
{
    int rc;

    k_memset(model_bytes, byte, sizeof(model_bytes));
    model_bytes[PAGE_SIZE - 1] = (uint8_t)(byte + 1u);
    check(f->mkwrite(f, 0, model_page) == 0, "the page is stored to");
    disk_pieces = 0;
    rc = filemap_sync_file(ofd);
    check(rc != 0 || (disk_bytes[0] == byte && disk_bytes[PAGE_SIZE - 2] == byte &&
                      disk_bytes[PAGE_SIZE - 1] == (uint8_t)(byte + 1u)),
          "a sync that succeeds wrote every byte of the page");
    return rc != 0 ? rc : disk_pieces;
}

/** A page goes to the file in one write, since a file system reads a block
 * from the disk before it changes a part of it, and in pieces when there is no
 * page of memory to write it by. A write that ends short goes on. */
static void piece_rows(void)
{
    extern long kheap_host_pages_left;
    struct vfs_mount mnt;
    struct open_file ofd;
    struct vm_file *f;

    model_mount(&mnt);
    k_memset(&ofd, 0, sizeof(ofd));
    f = writeback_file(&mnt, &ofd);
    if (!f) {
        return;
    }
    check(piece_sync(f, &ofd, 0x31) == 1, "a page is written whole");
    kheap_host_pages_left = 0;
    check(piece_sync(f, &ofd, 0x32) == (int)(PAGE_SIZE / 1024u),
          "and in pieces when no page of memory is to be had");
    kheap_host_pages_left = -1;
    disk_takes = 1500;
    check(piece_sync(f, &ofd, 0x33) == 2, "a write that takes a part goes on with the rest");
    disk_error = -ENOSPC;
    check(piece_sync(f, &ofd, 0x34) == -ENOSPC && record_of(f)->ndirty == 1,
          "and a write that fails is told, with the page still dirty");
    disk_error = 0;
    check(model_fsync(&ofd) != 0 && model_fsync(&ofd) == 0 && disk_bytes[0] == 0x34,
          "which the next sync writes");
    vm_file_put(f);
    vm_file_reap();
    check(dshare_count == 0, "the rows of the pieces leave no record");
}

/* The mapping of `owed_rows` and its description, for what others do between
 * two words of its pass, and what the pass beside it answered. */
static struct vm_file *owed_file;
static struct open_file *owed_ofd;
static int owed_beside;

/** A store into page `i` of that file. */
static void owed_store(uint32_t i)
{
    check(owed_file->mkwrite(owed_file, i, many_page[i]) == 0, "a page is stored to");
}

/** Stores in front of the pass, behind it, and into a page it still has to
 * write. */
static void owed_stores(void)
{
    owed_store(1);
    owed_store(33);
    owed_store(34);
}

/** A second sync of the file from start to end. */
static void owed_sync(void)
{
    owed_beside = filemap_sync_file(owed_ofd);
}

/** A second sync, after which page 40 is stored to again. */
static void owed_sync_store(void)
{
    owed_sync();
    owed_store(40);
}

/** A second sync that cannot write page 33, which can be written afterwards. */
static void owed_sync_fails(void)
{
    many_bad = 33;
    owed_sync();
    many_bad = MANY_PAGES;
}

/** Sync the file with pages 0, 33 and 40 dirty and `beside` run between the
 * first word, which has page 0, and the second: the sync's answer. */
static int owed_run(void (*beside)(void))
{
    check(filemap_sync_file(owed_ofd) == 0 && record_of(owed_file)->ndirty == 0,
          "the file is clean before the row");
    owed_store(0);
    owed_store(33);
    owed_store(40);
    k_memset(many_writes, 0, sizeof(many_writes));
    owed_beside = 1;
    model_unlock_hook = beside;
    return filemap_sync_file(owed_ofd);
}

/** A sync writes the pages that were dirty when it began and none that a store
 * reaches later, so that it ends however fast others store. Two at one time
 * write each page once, and neither passes over one the other could not
 * write. */
static void owed_rows(void)
{
    struct vfs_mount mnt;
    struct open_file ofd;
    struct dshare *ds;
    uint32_t i;

    model_mount(&mnt);
    k_memset(&ofd, 0, sizeof(ofd));
    owed_ofd = &ofd;
    owed_file = writeback_file(&mnt, &ofd);
    if (!owed_file) {
        return;
    }
    check(filemap_sync_file(&ofd) == 0, "the file's first page is written");
    ds = record_of(owed_file);
    many = 1;
    k_memset(many_page, 0, sizeof(many_page));
    k_memset(many_refs, 0, sizeof(many_refs));
    for (i = 0; i < MANY_PAGES; i++) {
        many_page[i] = many_alloc();
    }
    ds->sh.npages = MANY_PAGES;
    model_size = (uint64_t)MANY_PAGES * PAGE_SIZE;

    check(owed_run(owed_stores) == 0 && many_writes[0] == 1 && many_writes[33] == 1 &&
              many_writes[40] == 1,
          "a sync writes each page that was dirty when it began");
    check(many_writes[1] == 0 && many_writes[34] == 0 && ds->ndirty == 2 && dshare_stored(ds, 1) &&
              dshare_stored(ds, 34),
          "and leaves those stored to since, behind it and in front of it, dirty");
    check(filemap_sync_file(&ofd) == 0 && many_writes[1] == 1 && many_writes[34] == 1 &&
              many_writes[33] == 1 && ds->ndirty == 0,
          "which the next sync writes");
    check(owed_run(owed_sync_store) == 0 && owed_beside == 0 && many_writes[0] == 1 &&
              many_writes[33] == 1 && many_writes[40] == 1,
          "a page that a second sync has written is not written again by the first");
    check(ds->ndirty == 1 && dshare_stored(ds, 40), "and one stored to since then stays dirty");
    check(owed_run(owed_sync_fails) == 0 && owed_beside == -EIO && many_writes[33] == 2 &&
              many_writes[40] == 1 && ds->ndirty == 0,
          "but the first writes the page that the second could not");
    (void)model_fsync(&ofd);

    for (i = 0; i < MANY_PAGES; i++) {
        free_frame(many_page[i]);
        many_page[i] = 0;
    }
    many = 0;
    ds->sh.npages = 1;
    model_size = PAGE_SIZE;
    vm_file_put(owed_file);
    vm_file_reap();
    check(dshare_count == 0, "the rows of the pages owed leave no record");
}

/** sync(2) reaches every record of a bucket, those after one that leaves the
 * bucket as its pass ends among them. */
static void walk_rows(void)
{
    struct vfs_mount mnt;
    struct open_file ofd[3];
    struct vm_file *f;
    int i;

    model_mount(&mnt);
    k_memset(ofd, 0, sizeof(ofd));
    for (i = 0; i < 3; i++) {
        disk_error = 0;
        f = stored_file(&mnt, &ofd[i], 7 + (uint64_t)i * DSHARE_BUCKETS);
        disk_error = -EIO;
        if (f) {
            vm_file_put(f);
        }
        vm_file_reap();
    }
    disk_error = 0;
    disk_writes = 0;
    check(dshare_count == 3 && writers_open() == 3, "three files' last write-backs fail");
    (void)filemap_sync_all(NULL);
    check(disk_writes == 3 && dshare_count == 0 && writers_open() == 0 && node_holds == 0,
          "the next sync writes all three and lets their records go");
    for (i = 0; i < 3; i++) {
        (void)model_fsync(&ofd[i]);
    }
}

/** syncfs(2) writes the mapped files of its own file system and leaves those
 * of another dirty; the files that an overlay with its upper layer there maps
 * are its own, whichever of the two it is asked through; and it answers what
 * it could not write. */
static void syncfs_rows(void)
{
    struct vfs_mount mnt, upper, over;
    struct open_file ofd[3];
    struct vm_file *f[3];
    struct dshare *ds[3];
    int i;

    model_mount(&mnt);
    model_mount(&upper);
    model_mount(&over);
    over_mount = &over;
    over_upper = &upper;
    k_memset(ofd, 0, sizeof(ofd));
    f[0] = stored_file(&mnt, &ofd[0], 7);
    f[1] = stored_file(&upper, &ofd[1], 8);
    f[2] = stored_file(&over, &ofd[2], 9);
    if (!f[0] || !f[1] || !f[2]) {
        return;
    }
    for (i = 0; i < 3; i++) {
        ds[i] = record_of(f[i]);
    }
    writer_any = 1;
    check(filemap_sync_all(&mnt) == 0 && ds[0]->ndirty == 0 && ds[1]->ndirty == 1 &&
              ds[2]->ndirty == 1,
          "a syncfs writes the pages of its own file system alone");
    check(filemap_sync_all(&over) == 0 && ds[1]->ndirty == 0 && ds[2]->ndirty == 0,
          "one of a file on an overlay writes those of the upper layer's file system");
    check(f[0]->mkwrite(f[0], 0, model_page) == 0 && f[2]->mkwrite(f[2], 0, model_page) == 0 &&
              filemap_sync_all(&upper) == 0 && ds[0]->ndirty == 1 && ds[2]->ndirty == 0,
          "and one of a file of that system those of the overlay");
    disk_error = -ENOMEM;
    check(filemap_sync_all(&upper) == 0 && filemap_sync_all(&mnt) == -ENOMEM && ds[0]->ndirty == 1,
          "a page left for want of memory is the answer, and stays dirty");
    disk_error = 0;
    check(filemap_sync_all(NULL) == 0 && ds[0]->ndirty == 0, "a sync writes every file's");
    for (i = 0; i < 3; i++) {
        vm_file_put(f[i]);
    }
    vm_file_reap();
    writer_any = 0;
    over_mount = over_upper = NULL;
    check(dshare_count == 0, "the rows of syncfs leave no record");
}

/** Stores beyond EOF are zeroed before a later growth can expose them. */
static void writeback_tail_rows(void)
{
    struct vfs_mount mnt;
    struct open_file ofd;
    struct vm_file *f;

    model_mount(&mnt);
    k_memset(&ofd, 0, sizeof(ofd));
    f = writeback_file(&mnt, &ofd);
    if (!f) {
        return;
    }
    model_size = 17;
    check(filemap_sync_file(&ofd) == 0 && model_bytes[16] == 0x65 && model_bytes[17] == 0 &&
              model_bytes[PAGE_SIZE - 1] == 0,
          "writeback zeros stores past EOF before a later growth can make them file data");
    model_size = PAGE_SIZE;
    check(f->mkwrite(f, 0, model_page) == 0 && filemap_sync_file(&ofd) == 0 && disk_writes == 2 &&
              disk_bytes[16] == 0x65 && disk_bytes[17] == 0 && disk_bytes[PAGE_SIZE - 1] == 0,
          "regrowth writes only zeros from the old page's tail");
    vm_file_put(f);
    vm_file_reap();
    check(!maps && dshare_count == 0 && !model_dead, "writeback rows leave no retained file");
}

/* The mapping and description of `clean_rows`, for the sync that runs
 * between a fault's mark and its entry. */
static struct open_file *clean_ofd;

/** fsync of `clean_ofd`'s file, as another thread may run it while a fault
 * waits between its file's `mkwrite` and its entry. */
static void clean_sync_now(void)
{
    check(filemap_sync_file(clean_ofd) == 0, "a sync between the mark and the entry writes");
}

/**
 * A store of `byte` into page 0 through the shared mapping `f`, as the
 * processor and a fault make it: through a writable entry with no fault;
 * else the fault has the file's `mkwrite` mark the page and makes the entry
 * writable only while its space's count of zaps has not moved since it
 * began (`shared_mkwrite`), and otherwise the store faults again. Returns
 * the faults taken.
 */
static int model_store(struct vm_file *f, uint8_t byte)
{
    int faults = 0;

    while (!model_pte_w && faults < 4) {
        uint32_t seq = model_zaps;

        faults++;
        check(f->mkwrite(f, 0, model_page) == 0, "a store's fault marks the page");
        model_pte_w = model_zaps == seq;
    }
    model_bytes[0] = byte;
    return faults;
}

/** The failed write and the pinned page of `clean_rows`, through the
 * shared mapping `f` of the file of `ofd`, whose record is `ds`. */
static void clean_keep_rows(struct vm_file *f, struct open_file *ofd, struct dshare *ds)
{
    check(model_store(f, 0x73) == 1, "a store marks the page once more");
    disk_error = -EIO;
    check(filemap_sync_file(ofd) == -EIO && ds->ndirty == 1 && dshare_stored(ds, 0),
          "a failed write keeps the page for the next pass");
    disk_error = 0;
    check(filemap_sync_file(ofd) == 0 && disk_bytes[0] == 0x73 && ds->ndirty == 0,
          "which writes it");
    (void)model_fsync(ofd);
    check(model_store(f, 0x74) == 1, "a store marks the page before a device holds it");
    model_pinned = 1;
    check(filemap_sync_file(ofd) == 0 && disk_bytes[0] == 0x74 && ds->ndirty == 1,
          "a pass writes a page a device holds and keeps its bit");
    model_bytes[0] = 0x75;
    check(filemap_sync_file(ofd) == 0 && disk_bytes[0] == 0x75 && ds->ndirty == 1,
          "so the next pass writes what the device stored with no fault");
    model_pinned = 0;
    check(filemap_sync_file(ofd) == 0 && ds->ndirty == 0,
          "and the pass after the pin goes clears it");
}

/** The stores of `clean_rows` after a pass, through the shared mapping `f`
 * of the file of `ofd`, whose record is `ds`. */
static void clean_store_rows(struct vm_file *f, struct open_file *ofd, struct dshare *ds)
{
    check(filemap_sync_file(ofd) == 0 && disk_writes == 1 && wrprotects == 1,
          "a pass with no store since writes nothing and walks nothing");
    check(model_store(f, 0x71) == 1 && ds->ndirty == 1 && model_pte_w,
          "a store after the pass faults and marks the page");
    check(model_store(f, 0x71) == 0, "and the next store takes no fault until the next pass");
    check(filemap_sync_file(ofd) == 0 && disk_writes == 2 && disk_bytes[0] == 0x71 &&
              ds->ndirty == 0 && !model_pte_w,
          "the next pass writes that store alone");
    clean_ofd = ofd;
    model_unlock_hook = clean_sync_now;
    check(model_store(f, 0x72) == 2 && ds->ndirty == 1 && disk_writes == 3 && disk_bytes[0] == 0x71,
          "a pass between a fault's mark and its entry makes the store fault and mark again");
    check(filemap_sync_file(ofd) == 0 && disk_writes == 4 && disk_bytes[0] == 0x72,
          "and the next pass writes it");
}

/* The mapping whose pin goes during a write (`pin_gone`), and whether its
 * release marks the page dirty, as i915's userptr does. */
static struct vm_file *pin_file;
static int pin_marks;

/** A device's last store into the page, then its pin's release, during
 * the write of the page's first piece. */
static void pin_gone(void)
{
    model_bytes[0] = 0x77;
    if (pin_marks) {
        filemap_pin_dirty(pin_file, 0);
    }
    model_pinned = 0;
}

/** A device's pin that goes while a pass writes the page, through the
 * shared mapping `f` of the file of `ofd`, whose record is `ds`, and the
 * release of a write pin that marks its page (`filemap_pin_dirty`). */
static void pin_rows(struct vm_file *f, struct open_file *ofd, struct dshare *ds)
{
    check(model_store(f, 0x76) == 1, "a store marks the page before a device pins it");
    pin_file = f;
    pin_marks = 0;
    model_pinned = 1;
    model_write_hook = pin_gone;
    check(filemap_sync_file(ofd) == 0 && disk_bytes[0] == 0x76 && ds->ndirty == 1 &&
              dshare_stored(ds, 0) && !model_pinned,
          "a pin that goes during the write, after the device's last store, leaves the page "
          "dirty, since the pass saw it before the copy");
    check(filemap_sync_file(ofd) == 0 && disk_bytes[0] == 0x77 && ds->ndirty == 0,
          "and the next pass writes the device's last store");
    check(model_store(f, 0x78) == 1, "a store marks the page once more");
    pin_marks = 1;
    model_pinned = 1;
    model_write_hook = pin_gone;
    check(filemap_sync_file(ofd) == 0 && disk_bytes[0] == 0x78 && ds->ndirty == 1 &&
              dshare_stored(ds, 0),
          "a release that marks the page during the write leaves it dirty, counted once");
    check(filemap_sync_file(ofd) == 0 && disk_bytes[0] == 0x77 && ds->ndirty == 0,
          "and the next pass writes the device's last store");
    model_bytes[0] = 0x79;
    filemap_pin_dirty(f, 0);
    check(ds->ndirty == 1 && dshare_stored(ds, 0) && filemap_sync_file(ofd) == 0 &&
              disk_bytes[0] == 0x79 && ds->ndirty == 0,
          "a release after the last pass marks the page, and the next pass writes it");
}

/* The mapping whose pin is released, and the page it held, while a mark asks
 * for a block (`grow_beside`), and the releases made so. */
static struct vm_file *grow_file;
static uint32_t grow_page;
static int grow_releases;

/** At the first block a mark asks for, with no lock held, release a write pin
 * of `grow_page`, as a device's release on another processor may at that moment
 * (`filemap_pin_dirty`). */
static void grow_beside(void)
{
    extern void (*kheap_host_allocating)(void);

    check(!bits_watched->bits.locked, "no block is asked for under a record's bitmap lock");
    kheap_host_allocating = NULL;
    grow_releases++;
    filemap_pin_dirty(grow_file, grow_page);
}

/**
 * The release of a write pin that comes while a write fault's mark makes the
 * way to its leaf: both pages are marked and counted, whether the release goes
 * to a page of the same leaf, to another below the same nodes or to one that
 * the tree has yet to reach, and no block is lost. The mapping `f` holds page 0
 * and the record `ds` has its writer and no dirty page.
 */
static void pin_grow_rows(struct vm_file *f, struct dshare *ds)
{
    static const uint32_t beside[] = {1, DSHARE_LEAF, DSHARE_LEAF * DSHARE_NODE, 0xFFFFFFFFu};
    extern void (*kheap_host_allocating)(void);
    uint32_t i;

    grow_file = f;
    for (i = 0; i < sizeof(beside) / sizeof(beside[0]); i++) {
        dshare_marks_free(ds->stored, ds->levels);
        ds->stored = NULL;
        ds->levels = 0;
        grow_releases = 0;
        grow_page = beside[i];
        kheap_host_allocating = grow_beside;
        check(dshare_mark(ds, 0) == 0 && grow_releases == 1 && dshare_stored(ds, 0) &&
                  dshare_stored(ds, beside[i]) && ds->ndirty == 2,
              "a pin released while a fault marks page 0 marks its own page beside it");
        grow_page = 0;
        check(dshare_unmark_from(ds, 0) == 2 && ds->ndirty == 0, "and both bits clear together");
        kheap_host_allocating = grow_beside;
        check(dshare_mark(ds, beside[i]) == 0 && grow_releases == 2 && dshare_stored(ds, 0) &&
                  dshare_stored(ds, beside[i]) && ds->ndirty == 2,
              "and so does one of page 0 while a fault marks the other");
        check(dshare_unmark_from(ds, 0) == 2 && ds->ndirty == 0, "and both bits clear again");
    }
}

/** The next number of a fixed random sequence. */
static uint32_t mark_random(void)
{
    static uint32_t x = 7192;

    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return x;
}

#define MARK_PAGES 48u /* the pages `marks_random_rows` marks, in rising order */

/** Set `pages` to pages at the ends of words, leaves and nodes and at random
 * places of the whole range, in rising order and each once. */
static void marks_places(uint32_t pages[MARK_PAGES])
{
    static const uint32_t ends[] = {0,
                                    1,
                                    31,
                                    32,
                                    DSHARE_LEAF - 1u,
                                    DSHARE_LEAF,
                                    DSHARE_LEAF * DSHARE_NODE - 1u,
                                    DSHARE_LEAF * DSHARE_NODE,
                                    DSHARE_LEAF * DSHARE_NODE * DSHARE_NODE - 1u,
                                    DSHARE_LEAF * DSHARE_NODE * DSHARE_NODE,
                                    0x80000000u,
                                    0xFFFFFFFEu,
                                    0xFFFFFFFFu};
    uint32_t n, at, page;

    for (n = 0; n < MARK_PAGES; n++) {
        page = n < sizeof(ends) / sizeof(ends[0]) ? ends[n]
                                                  : 100u + mark_random() % (0xFFFFFF00u >> n % 24u);
        for (at = n; at > 0 && pages[at - 1] > page; at--) {
            pages[at] = pages[at - 1];
        }
        pages[at] = page;
        check(at == 0 || pages[at - 1] != page, "the random places differ");
    }
}

/** Marks, clears, truncations, passes that begin and searches at random,
 * against a list of the pages that should be marked and of those that should be
 * owed to a pass, with a heap that has no block larger than a node. */
static void marks_random_rows(void)
{
    extern unsigned long kheap_host_largest;
    extern long kheap_host_blocks;
    uint32_t pages[MARK_PAGES], marked[MARK_PAGES], owed[MARK_PAGES], turn, k, n, from, want, end;
    uint32_t count = 0, wrong = 0;
    long blocks = kheap_host_blocks;
    struct dshare ds;

    k_memset(&ds, 0, sizeof(ds));
    k_memset(marked, 0, sizeof(marked));
    k_memset(owed, 0, sizeof(owed));
    marks_places(pages);
    kheap_host_largest = DSHARE_NODE_BYTES;
    for (turn = 0; turn < 40000u; turn++) {
        k = mark_random() % MARK_PAGES;
        switch (mark_random() % 16u) {
        case 0: /* a truncation at the page or just past it */
            from = pages[k] + (pages[k] != 0xFFFFFFFFu && (turn & 1u));
            for (n = want = 0; n < MARK_PAGES; n++) {
                want += marked[n] && pages[n] >= from;
                marked[n] = marked[n] && pages[n] < from;
                owed[n] = owed[n] && marked[n];
            }
            wrong += dshare_unmark_from(&ds, from) != want;
            count -= want;
            break;
        case 1:
        case 2:
        case 3:
            dshare_clear(&ds, pages[k]);
            count -= marked[k];
            marked[k] = owed[k] = 0;
            break;
        case 4: /* a pass over the words from the page's to that of `end - 1` */
            end = turn & 2u ? 0xFFFFFFFFu : pages[mark_random() % MARK_PAGES];
            dshare_owe(&ds, pages[k], end);
            for (n = 0; pages[k] < end && n < MARK_PAGES; n++) {
                owed[n] |= marked[n] && pages[n] / 32u >= pages[k] / 32u &&
                           pages[n] / 32u <= (end - 1u) / 32u;
            }
            break;
        case 5: /* a failed write of a marked page, or a pin of one */
            if (marked[k]) {
                dshare_set(&ds, pages[k], (int)(turn & 1u));
                owed[k] |= turn & 1u;
            }
            break;
        default:
            wrong += dshare_mark(&ds, pages[k]) != 0;
            count += !marked[k];
            marked[k] = 1;
            break;
        }
        k = mark_random() % MARK_PAGES;
        end = turn & 2u ? 0xFFFFFFFFu : pages[mark_random() % MARK_PAGES];
        for (n = k; n < MARK_PAGES && !owed[n]; n++) {
        }
        wrong += dshare_stored(&ds, pages[k]) != (int)marked[k] || dshare_dirty(&ds) != count;
        wrong +=
            dshare_next(&ds, pages[k], end) != (n < MARK_PAGES && pages[n] < end ? pages[n] : end);
    }
    check(wrong == 0, "marks at random over the whole range are those of a plain list");
    dshare_marks_free(ds.stored, ds.levels);
    kheap_host_largest = 0;
    check(kheap_host_blocks == blocks, "and every block of the tree goes back");
}

/** The first dirty page of `ds` from `i` on, as a pass that begins now finds
 * it. */
static uint32_t marks_next(struct dshare *ds, uint32_t i)
{
    dshare_owe(ds, i, 0xFFFFFFFFu);
    return dshare_next(ds, i, 0xFFFFFFFFu);
}

/** A mark far out in the file that gets no block at its first, second or any
 * later step marks nothing, and is made once there is memory. */
static void marks_failure_rows(void)
{
    extern long kheap_host_fail_in, kheap_host_blocks;
    long blocks = kheap_host_blocks, step;
    struct dshare ds;
    int rc = -ENOMEM;

    for (step = 1; rc != 0 && step < 32; step++) {
        k_memset(&ds, 0, sizeof(ds));
        check(dshare_mark(&ds, 3) == 0, "a page near the start is marked");
        kheap_host_fail_in = step;
        rc = dshare_mark(&ds, 0xFFFFFFF0u);
        check(rc == 0 || (rc == -ENOMEM && ds.ndirty == 1 && !dshare_stored(&ds, 0xFFFFFFF0u)),
              "a mark that gets no block marks nothing");
        kheap_host_fail_in = 0;
        check(dshare_mark(&ds, 0xFFFFFFF0u) == 0 && ds.ndirty == 2 && dshare_stored(&ds, 3) &&
                  marks_next(&ds, 4) == 0xFFFFFFF0u,
              "and is made at the next try, beside the one before");
        dshare_marks_free(ds.stored, ds.levels);
    }
    check(step > 4 && step < 32, "each block of the way failed once");
    check(kheap_host_blocks == blocks, "and no block is lost");
}

/**
 * A pass writes only the pages stored since the last write of each, while a
 * writable mapping lives, as Linux's clear_page_dirty_for_io and
 * folio_mkclean give (mm/page-writeback.c:2987-3040, mm/rmap.c:1014-1118):
 * the pass takes write access from the page's entries under the file's lock
 * and clears its bit before the write, so the next store faults and marks
 * it again; a pass with no store between writes nothing; a sync between a
 * fault's mark and its entry makes the store fault again; a failed write
 * keeps the page for the next pass; a page a device holds keeps its bit
 * while the pin lasts, and when the pin goes during the write; the release
 * of a write pin marks the page it held; and a private mapping of the file
 * is not walked or marked.
 */
static void clean_rows(void)
{
    struct vfs_mount mnt;
    struct open_file ofd, own;
    struct vm_file *f, *p;
    struct dshare *ds;
    fd_entry_t e;

    model_mount(&mnt);
    k_memset(&ofd, 0, sizeof(ofd));
    k_memset(&own, 0, sizeof(own));
    f = writeback_file(&mnt, &ofd);
    if (!f) {
        return;
    }
    ds = record_of(f);
    bits_watched = ds;
    own.vmnt = &mnt;
    own.ino = ofd.ino;
    k_memset(&e, 0, sizeof(e));
    e.type = FD_TYPE_FILE;
    e.flags = FD_FLAG_READ | FD_FLAG_WRITE;
    e.ofd = &own;
    p = filemap_private(&e, NULL, 1);
    check(p != NULL && ds->writers == 1, "a private mapping of the same file is made");
    walk_files[0] = f;
    walk_files[1] = p;
    model_pte_w = 1;
    wrprotects = wrprotect_maps = 0;
    check(filemap_sync_file(&ofd) == 0 && disk_writes == 1 && disk_bytes[0] == 0x65,
          "a sync writes the stored page while its writable mapping lives");
    check(ds->ndirty == 0 && !dshare_stored(ds, 0) && !model_pte_w && wrprotects == 1 &&
              wrprotect_maps == 1,
          "after taking write access from the shared mapping's entry alone and clearing the bit");
    clean_store_rows(f, &ofd, ds);
    clean_keep_rows(f, &ofd, ds);
    pin_rows(f, &ofd, ds);
    pin_grow_rows(f, ds);
    marks_random_rows();
    marks_failure_rows();
    if (p) {
        filemap_pin_dirty(p, 0);
        check(ds->ndirty == 0, "a release through a private mapping marks nothing");
        vm_file_put(p);
    }
    bits_watched = NULL;
    walk_files[0] = walk_files[1] = NULL;
    vm_file_put(f);
    vm_file_reap();
    check(!maps && dshare_count == 0 && !model_dead, "the clean rows leave no mapping");
}

/** Access and execute checks precede a file's absent mmap operation. */
static void mapping_permission(void)
{
    static const struct file_ops ops = {0};
    struct vfs_mount mnt = {0};
    struct open_file ofd = {.vmnt = &mnt};
    fd_entry_t file = {.ofd = &ofd, .type = FD_TYPE_FILE, .ops = &ops};

    check(filemap_check(&file, 0, VM_PROT_READ) == -EACCES, "mapping needs a readable file");
    file.flags = FD_FLAG_READ;
    check(filemap_check(&file, 1, VM_PROT_WRITE) == -EACCES, "a shared writer needs write access");
    mnt.sb_noexec = 1;
    check(filemap_check(&file, 0, VM_PROT_EXEC) == -EPERM, "the superblock forbids execution");
    mnt.sb_noexec = 0;
    mnt.flags = VFS_MS_NOEXEC;
    check(filemap_check(&file, 0, VM_PROT_EXEC) == -EPERM, "the mount forbids execution");
    check(filemap_check(&file, 0, VM_PROT_READ) == -ENODEV, "file operations have no mmap");
    file.ops = NULL;
    check(filemap_check(&file, 0, VM_PROT_READ) == 0, "an ordinary file uses its backing");
    file.flags = FD_FLAG_PATH;
    check(filemap_check(&file, 0, VM_PROT_READ) == -EBADF, "a path descriptor cannot map");
}

/** A device's description judges noexec by the mount it was opened
 * through: a device node's (`dev_mnt`) or a synthetic node's (`synth_mnt`),
 * such as /dev/zero opened through a bind of /dev, as Linux's path_noexec
 * judges the open's f_path. */
static void device_noexec(void)
{
    struct vfs_mount mnt = {0};
    struct open_file ofd = {0};
    fd_entry_t dev = {.ofd = &ofd, .type = FD_TYPE_DEVICE, .flags = FD_FLAG_READ};

    check(filemap_access(&dev, 1, VM_PROT_READ | VM_PROT_EXEC) == 0 && !filemap_noexec(&dev),
          "a device with no mount may execute");
    mnt.flags = VFS_MS_NOEXEC;
    ofd.synth_mnt = &mnt;
    check(filemap_access(&dev, 0, VM_PROT_READ | VM_PROT_EXEC) == -EPERM && filemap_noexec(&dev),
          "a device opened through a noexec synthetic mount may not execute");
    ofd.synth_mnt = NULL;
    ofd.dev_mnt = &mnt;
    check(filemap_access(&dev, 1, VM_PROT_READ | VM_PROT_EXEC) == -EPERM && filemap_noexec(&dev),
          "a device opened through a node on a noexec mount may not execute");
    mnt.flags = 0;
    check(filemap_access(&dev, 1, VM_PROT_READ) == 0 && !filemap_noexec(&dev),
          "a device on an executable mount may execute");
    dev.flags = 0;
    check(filemap_access(&dev, 0, VM_PROT_READ) == -EACCES,
          "a device mapping needs a readable descriptor");
}

int main(int argc, char **argv)
{
    if (argc == 2 && __builtin_strcmp(argv[1], "--idle-only") == 0) {
        idle_rows();
        printf("filemap-hosttest: idle pages: %s\n", fails ? "fail" : "pass");
        return fails != 0;
    }
    if (argc == 2 && __builtin_strcmp(argv[1], "--unlocked-only") == 0) {
        unlocked_rows();
        printf("filemap-hosttest: reads without the lock: %s\n", fails ? "fail" : "pass");
        return fails != 0;
    }
    if (argc == 2 && __builtin_strcmp(argv[1], "--refusal-only") == 0) {
        refusal_retry();
        printf("filemap-hosttest: refusal retry: %s\n", fails ? "fail" : "pass");
        return fails != 0;
    }
    mapping_permission();
    device_noexec();
    anon_shared_rows();
    memory_fault_rows();
    incore_rows();
    disk_stores_rows();
    disk_fault_rows();
    wait_rows();
    unlocked_rows();
    reclaim_rows();
    idle_rows();
    truncated_record_row();
    writeback_retry_rows();
    writeback_release_rows();
    writeback_late_put_rows();
    writeback_bounded_rows();
    writeback_sync_retry_rows();
    msync_retry_rows();
    release_order_rows();
    sync_order_rows();
    retry_rows();
    refusal_retry();
    truncate_rows();
    written_copy_rows();
    gone_rows();
    unmount_rows();
    remount_rows();
    evict_rows();
    evict_in_pass_row();
    bind_rows();
    two_pass_rows();
    release_rows();
    loop_rows();
    walk_rows();
    syncfs_rows();
    piece_rows();
    owed_rows();
    writeback_tail_rows();
    clean_rows();
    check(writers_open() == 0 && node_holds == 0 && mount_enters == 0,
          "the rows leave no writer, no node's hold and no mount entered");
    if (fails) {
        printf("filemap-hosttest: %d failed\n", fails);
        return 1;
    }
    printf("filemap-hosttest: ok\n");
    return 0;
}
