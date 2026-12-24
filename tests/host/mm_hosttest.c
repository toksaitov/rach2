/**
 * Check the two counts of an address space: the users, whose last put frees
 * the memory, and the holds, which keep only the record; its resident
 * counts by kind, which the last put clears; the program's file it keeps;
 * the last put left to kmmput; and a thread's holds of its regions' lock,
 * which `--lock-only` runs alone.
 *
 * host-deps: tests/host/compat/vm_iter_host.c rach2/sys/mm/notify.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/atomic_host.c
 * host-deps: tests/host/compat/tasklist_none.c
 * host-deps: tests/host/compat/relax_none.c tests/host/compat/kirq_on.c
 *
 * `mm/mm.c` is included whole, over a model of the paging layer that counts
 * what is freed. A hold, which a /proc/PID/mem descriptor takes, must keep
 * the record and nothing else: the last user's put frees the pages, the
 * directory and the regions while the hold remains, a holder then takes no
 * user's count, and the last hold frees the record, which AddressSanitizer
 * judges by any use after.
 *
 * The file system's part of the program's file is a model that makes a
 * description with a count and, at each release, notes whether the holder
 * count still finds the file: an address space must be off the list before
 * its release, so a release sees only the others that keep the file. It
 * notes the same when the release's lock is taken, which must come while the
 * address space is still on the list, so that no count runs between its
 * leaving and the release.
 */
#include "mm/mm.c"
#include "arch/i686/mmu.h"
#include "fs/vfs.h"

extern void *calloc(unsigned long count, unsigned long size);
extern void free(void *ptr);
extern int printf(const char *format, ...);
extern void exit(int status);

page_dir_t *_kernel_dir;
struct percpu cpu_table[NR_CPUS];
static page_dir_t kernel_dir;
/* The directories made, the frees of each part, the reaps, and the rows run. */
static int dirs, pages_freed, dirs_freed, regions_freed, reaps, rows, failures;
/* The wakes of kmmput. */
static int wakes;
/* The mount and the nodes of the program's file rows, the descriptions made
 * and released, and whether the holder count found the file at each
 * release. */
static struct vfs_mount root;
static int program_node, other_node;
static int exe_opens, exe_closes, refuse_exe;
static int held_at_close[4];
static int exe_locks, held_at_lock[4];

/** The file system a bind mount shows, or the mount itself. */
const struct vfs_mount *vfs_mount_base(const struct vfs_mount *m)
{
    return m->bind_of ? m->bind_of : m;
}

/** The list the walk over the spaces reads. */
process_t *proc_list;

/** The model's records stay for its whole run, so none is counted. */
void proc_ref_get(process_t *p)
{
    (void)p;
}

/** Let go of a record that `proc_ref_get` did not count. */
void proc_ref_put(process_t *p)
{
    (void)p;
}

/** Count and print a failure when `c` is false. */
#define CHECK(c, detail)                           \
    do {                                           \
        if (!(c)) {                                \
            printf("mm-test: fail: %s\n", detail); \
            failures++;                            \
        }                                          \
    } while (0)

/** The resident count of the page tables, which this model has none of: 0
 * pages present, dirty or anonymous. */
void paging_user_count(struct mm *mm, uintptr_t start, uintptr_t end, unsigned long *present,
                       unsigned long *dirty, unsigned long *anon)
{
    (void)mm;
    (void)start;
    (void)end;
    *present = *dirty = *anon = 0;
}

/** 0: this model has no page tables, and so no page of a region's own. */
int paging_user_private(page_dir_t *dir, uintptr_t start, uintptr_t end, int file)
{
    (void)dir;
    (void)start;
    (void)end;
    (void)file;
    return 0;
}

/** The kernel's allocator, from the C library, zeroed. */
void *kmalloc(size_t size)
{
    return calloc(1, size);
}

/** The kernel's zeroed allocator, from the C library. */
void *kzalloc(size_t size)
{
    return calloc(1, size);
}

/** Free a block of the allocators above. */
void kfree(void *p)
{
    free(p);
}

/** A new directory, counted. */
page_dir_t *clone_page_directory(void)
{
    dirs++;
    return calloc(1, sizeof(page_dir_t));
}

/** Every directory's physical address: 0x1000. */
uintptr_t get_page_dir_phys(page_dir_t *dir)
{
    (void)dir;
    return 0x1000u;
}

/** 0: the host has no interrupt flag. */
uint32_t kirq_save(void)
{
    return 0;
}

/** Nothing: the host has no interrupt flag. */
void kirq_restore(uint32_t flags)
{
    (void)flags;
}

/* The rwsem calls the regions' lock makes: a thread's first hold takes it
 * and its last gives it back, and the nested ones only count. */
static int rw_downs, rw_ups, rw_trylock_refuse;

/** Nothing: no test takes the lock of an LDT. */
void mutex_init_key(struct mutex *m, const char *name, const struct lockdep_key *key)
{
    (void)m;
    (void)name;
    (void)key;
}

/** Count the rwsem's making. */
void rwsem_init_key(struct rwsem *s, const char *name, const struct lockdep_key *key)
{
    (void)s;
    (void)name;
    (void)key;
}

/** Count a read take. */
void down_read(struct rwsem *s)
{
    (void)s;
    rw_downs++;
}

/** Count a read take, which no signal ends in the host test. */
int down_read_killable(struct rwsem *s)
{
    (void)s;
    rw_downs++;
    return 0;
}

/** Count a read take that needs no wait. */
int down_read_trylock(struct rwsem *s)
{
    (void)s;
    rw_downs++;
    return 1;
}

/** Count a write take. */
void down_write(struct rwsem *s)
{
    (void)s;
    rw_downs++;
}

/** Count the write take of a fork's copy, under its parent's. */
void down_write_nested(struct rwsem *s, unsigned int subclass)
{
    (void)s;
    (void)subclass;
    rw_downs++;
}

/** Count a write take, which no signal ends in the host test. */
int down_write_killable(struct rwsem *s)
{
    (void)s;
    rw_downs++;
    return 0;
}

/** Count a write take, or refuse it when the row says another holds it. */
int down_write_trylock(struct rwsem *s)
{
    (void)s;
    if (rw_trylock_refuse) {
        return 0;
    }
    rw_downs++;
    return 1;
}

/** Count a read release. */
void up_read(struct rwsem *s)
{
    (void)s;
    rw_ups++;
}

/** Count a write release. */
void up_write(struct rwsem *s)
{
    (void)s;
    rw_ups++;
}

/* Whether the row runs without the big lock, and the depth it is then held
 * to. */
static int bkl_free, bkl_deep;

/** The test is the one thread, under the big lock but in `reap_rows`. */
int bkl_held(void)
{
    return !bkl_free || bkl_deep > 0;
}

/** Count a take of the big lock. */
void bkl_enter(void)
{
    bkl_deep++;
}

/** Count the big lock's give. */
void bkl_exit(void)
{
    bkl_deep--;
}

/** 0: the test runs under the big lock throughout. */
int bkl_pause(void)
{
    return 0;
}

/** Nothing: `bkl_pause` lets nothing go. */
void bkl_resume(int depth)
{
    (void)depth;
}

/** Nothing: kmmput does not run here. */
void arch_irq_enable(void)
{}

/** No thread: a row makes the pass of kmmput itself. */
process_t *kthread_create(const char *name, void (*entry)(void))
{
    (void)name;
    (void)entry;
    return NULL;
}

/** Nothing to set up. */
void wait_queue_init_key(wait_queue_t *wq, const char *name, const struct lockdep_key *key)
{
    (void)wq;
    (void)name;
    (void)key;
}

/** No wait: kmmput does not run here. */
int wq_wait_event_idle(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    (void)cond;
    (void)arg;
    return 0;
}

/** No wait: no other thread releases a file here. */
int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    CHECK(cond(arg), "a reap waits for no release of another thread");
    return 0;
}

/** Count a wake, of kmmput. */
void wq_wake_all(wait_queue_t *wq)
{
    (void)wq;
    wakes++;
}

/* The files that wait for a release, for `reap_rows`, and whether one is
 * said to wait when none does, so that `mm_reap` looks for one, in every
 * row but `put_later`. */
static struct vm_file *dead_files;
static int dead_said = 1;

/** Whether a file may wait. */
int vm_file_dead(void)
{
    return dead_said || dead_files;
}

/** The next of `dead_files`; the look that finds none ends a reap, and is
 * counted as one. */
struct vm_file *vm_file_dead_take(struct vm_ending *e)
{
    struct vm_file *f = dead_files;

    (void)e;
    reaps += f == NULL;
    dead_files = f ? f->dead : NULL;
    return f;
}

/** End a release; no other thread waits for one here. */
int vm_ending_over(struct vm_ending *e)
{
    (void)e;
    return 0;
}

/** No other thread releases a file here. */
int vm_ending_mine(void)
{
    return 0;
}

/** Drop a reference, the last of which leaves the file waiting. */
void vm_file_put(struct vm_file *f)
{
    if (--f->refs == 0) {
        f->dead = dead_files;
        dead_files = f;
    }
}

/** `vm_file_put`, which nobody waits after here either. */
void vm_file_leave(struct vm_file *f)
{
    vm_file_put(f);
}

/** Stop the test: a panic is a failure of the row that made it. */
void k_panic(const char *str)
{
    printf("mm-test: panic: %s\n", str);
    exit(1);
}

/** Load `dir`. */
void switch_page_directory(page_dir_t *dir)
{
    _curr_dir = dir;
}

/** The other processors give `dir`, which must not be NULL, back at once. */
void smp_space_release(const page_dir_t *dir)
{
    CHECK(dir != NULL, "the other processors are asked to give the directory back");
}

/** The architecture keeps nothing with an address space here. */
void arch_mm_release(struct mm *mm)
{
    (void)mm;
}

/** Count a free of the pages. */
void free_user_pages(page_dir_t *dir)
{
    CHECK(dir != NULL, "the pages are freed through the directory");
    pages_freed++;
}

/** Count and free a directory, which must not be the one loaded. */
void free_page_directory(page_dir_t *dir)
{
    CHECK(dir != NULL && dir != _curr_dir, "the directory freed is not the one in use");
    dirs_freed++;
    free(dir);
}

/** Count a free of the regions. */
void vm_free(vm_space_t *vm)
{
    (void)vm;
    regions_freed++;
}

/** No space here is an out-of-memory victim's, so none is on its list. */
void mem_oom_freed(struct mm *mm)
{
    (void)mm;
    CHECK(0, "no victim's space reaches the killer's list");
}

/** A description of the program's file with one reference; NULL when the
 * row refuses it. */
struct open_file *fs_exe_open(const struct vfs_ref *ref)
{
    struct open_file *ofd;

    if (refuse_exe) {
        return NULL;
    }
    ofd = calloc(1, sizeof(*ofd));
    if (ofd) {
        ofd->refcount = 1;
        ofd->vmnt = ref->mnt;
        ofd->vnode = ref->node;
        exe_opens++;
    }
    return ofd;
}

/** Take the release's lock, noting whether the holder count finds the file
 * then; the mount locked. */
struct vfs_mount *fs_exe_lock(const struct open_file *ofd)
{
    held_at_lock[exe_locks++ & 3] = mm_exe_holds(ofd->vmnt, ofd->vnode);
    return &root;
}

/** Note whether the holder count finds the file still, and drop the
 * reference; the lock the release took comes with it. */
void fs_exe_close(struct open_file *ofd, struct vfs_mount *locked)
{
    CHECK(locked == &root && exe_locks == exe_closes + 1, "a release comes with its lock");
    held_at_close[exe_closes++ & 3] = mm_exe_holds(ofd->vmnt, ofd->vnode);
    if (--ofd->refcount == 0) {
        free(ofd);
    }
}

/** No row models writers; executable reservations always succeed. */
int fd_ofd_access(struct open_file *ofd, const struct vfs_ref *ref, int access)
{
    (void)ofd;
    (void)ref;
    (void)access;
    return 0;
}

/** Take a reference to the description `ofd`. */
void fd_ofd_ref(struct open_file *ofd)
{
    ofd->refcount++;
}

/** A /proc/PID/mem descriptor's hold keeps the record and none of the
 * memory: the last user's put frees the pages, the directory and the
 * regions at once, the holder then takes no user's count, and its unhold
 * frees the record. */
static void hold_keeps_record(void)
{
    struct mm *mm = mm_new();

    CHECK(mm && mm->users == 1 && mm->holds == 1, "a new address space has a user and a hold");
    if (!mm) {
        return;
    }
    mm_set_exe(mm, "/bin/prog");
    mm_hold(mm);
    mm_put(mm);
    CHECK(pages_freed == 1 && dirs_freed == 1 && regions_freed == 1 && reaps == 1,
          "the last user's put frees the memory while a descriptor holds the record");
    CHECK(mm->dir == NULL && mm->holds == 1 && mm->exe != NULL,
          "and the record stays for the holder, its directory gone");
    CHECK(mm_get_live(mm) == 0 && mm->users == 0,
          "a holder takes no user's count once none is left");
    mm_unhold(mm);
    rows++;
}

/** A holder's user's count while a user remains frees nothing at its put,
 * and the last user's put then frees the memory. */
static void live_user(void)
{
    struct mm *mm = mm_new();

    if (!mm) {
        CHECK(0, "a new address space");
        return;
    }
    pages_freed = dirs_freed = regions_freed = 0;
    mm_hold(mm);
    CHECK(mm_get_live(mm) == 1 && mm->users == 2,
          "a holder takes a user's count while a user remains");
    mm_put(mm);
    CHECK(pages_freed == 0 && dirs_freed == 0 && regions_freed == 0 && mm->dir != NULL,
          "whose put, not the last, frees nothing");
    mm_put(mm);
    CHECK(pages_freed == 1 && dirs_freed == 1 && regions_freed != 0,
          "and the last user's put frees the memory");
    mm_unhold(mm);
    rows++;
}

/** The resident counts by kind: a change counts in the space its directory
 * names, which no running thread has here; a snapshot reads the three,
 * which sum to the total; a count that would go below zero stays at zero,
 * and the peak keeps the most there were; and the last user's put clears
 * every count but the peak, so that the teardown of the tables after it
 * counts nothing. */
static void resident_counts(void)
{
    struct mm *mm = mm_new();
    long more[MM_RSS_KINDS] = {5, 3, 2};
    long moved[MM_RSS_KINDS] = {1, -1, 0};
    long less[MM_RSS_KINDS] = {-2, -9, 0};
    unsigned long got[MM_RSS_KINDS];

    if (!mm) {
        CHECK(0, "a new address space");
        return;
    }
    mm_resident_add(mm->dir, more);
    mm_resident_add(mm->dir, moved);
    mm_rss_snapshot(mm, got);
    CHECK(got[MM_RSS_ANON] == 6 && got[MM_RSS_FILE] == 2 && got[MM_RSS_SHMEM] == 2 &&
              mm_resident(mm) == 10,
          "the counts by kind take each change, a page moved from one kind to another among them");
    mm_resident_add(mm->dir, less);
    mm_rss_snapshot(mm, got);
    CHECK(got[MM_RSS_ANON] == 4 && got[MM_RSS_FILE] == 0 && got[MM_RSS_SHMEM] == 2 &&
              mm_resident(mm) == 6 && mm_resident_peak(mm) == 10,
          "a count that would go below zero stays at zero, and the peak keeps ten");
    mm_hold(mm);
    mm_put(mm);
    mm_rss_snapshot(mm, got);
    CHECK(got[MM_RSS_ANON] == 0 && got[MM_RSS_FILE] == 0 && got[MM_RSS_SHMEM] == 0 &&
              mm_resident(mm) == 0 && mm_resident_peak(mm) == 10,
          "the last user's put clears every count but the peak");
    mm_unhold(mm);
    rows++;
}

/** A thread's end loads the kernel's directory first only when it is the
 * last user of the directory in use. */
static void drop_switches(void)
{
    process_t a, b;
    struct mm *mm = mm_new();

    if (!mm) {
        CHECK(0, "a new address space");
        return;
    }
    k_memset(&a, 0, sizeof(a));
    k_memset(&b, 0, sizeof(b));
    a.mm = b.mm = mm;
    mm_get(mm);
    mm_hold(mm);
    _curr_dir = mm->dir;
    mm_drop(&a);
    CHECK(a.mm == NULL && _curr_dir == mm->dir && mm->users == 1,
          "a thread that is not the last user leaves the directory in use");
    mm_drop(&b);
    CHECK(_curr_dir == _kernel_dir && mm->dir == NULL,
          "the last user's end switches to the kernel's directory before it frees");
    mm_unhold(mm);
    rows++;
}

/**
 * An address space keeps its program's file on the list the holder count
 * reads; a fork's copy shares the description and is on it too; the last
 * user's put of each takes the release's lock while it is still on the list,
 * then leaves the list before the release, so the first release finds the
 * file still held by the other and the last finds it held no more, and a
 * hold on the record, as a `/proc/PID/mem` descriptor has, keeps no file past
 * that put; and one whose description the heap has no room for keeps none.
 */
static void program_file(void)
{
    struct vfs_ref ref;
    struct mm *parent = mm_new();
    struct mm *child = mm_new();

    if (!parent || !child) {
        CHECK(0, "two new address spaces");
        return;
    }
    ref.mnt = &root;
    ref.node = &program_node;
    CHECK(mm_exe_open(parent, &ref) == 0 && exe_opens == 1,
          "an address space keeps its program's file");
    CHECK(mm_exe_holds(&root, &program_node) && !mm_exe_holds(&root, &other_node) &&
              !mm_exe_holds(NULL, &program_node),
          "the holder count finds the file's node on its mount");
    mm_copy_info(child, parent);
    CHECK(child->exe_file == parent->exe_file && parent->exe_file->refcount == 2,
          "a fork's copy shares the description");
    mm_hold(parent);
    mm_put(parent);
    CHECK(exe_closes == 1 && held_at_close[0] == 1 && mm_exe_holds(&root, &program_node),
          "the first end leaves the file held by the copy, with a hold on its record left");
    mm_unhold(parent);
    mm_put(child);
    CHECK(exe_locks == 2 && held_at_lock[1] == 1,
          "the last end takes the release's lock while it still holds the file");
    CHECK(exe_closes == 2 && held_at_close[1] == 0 && !mm_exe_holds(&root, &program_node),
          "the last end releases the file off the list");
    refuse_exe = 1;
    parent = mm_new();
    CHECK(parent && mm_exe_open(parent, &ref) == -ENOMEM && parent->exe_file == NULL &&
              !mm_exe_holds(&root, &program_node),
          "a description the heap has no room for keeps no file");
    refuse_exe = 0;
    mm_put(parent);
    rows++;
}

/* The thread whose holds of the regions' locks `lock_holds` counts, and which
 * makes the pass of kmmput. */
static process_t lock_thread;

/** `mm_put_async` drops a count as `mm_put` does, but the last one frees
 * nothing and takes no lock of the file: it leaves the space to kmmput, whose
 * next pass ends every space left so far. */
static void put_later(void)
{
    struct mm *a = mm_new();
    struct mm *b = mm_new();
    int locks = exe_locks;
    struct vfs_ref ref;

    if (!a || !b) {
        CHECK(0, "two address spaces");
        return;
    }
    ref.mnt = &root;
    ref.node = &program_node;
    CHECK(mm_exe_open(a, &ref) == 0, "the space keeps its program's file");
    pages_freed = dirs_freed = regions_freed = wakes = 0;
    dead_said = 0;
    mm_get(a);
    mm_put_async(a);
    CHECK(a->users == 1 && wakes == 0 && !put_due(NULL),
          "a put that is not the last leaves kmmput nothing");
    mm_hold(a);
    mm_put_async(a);
    mm_put_async(b);
    mm_put_async(NULL);
    CHECK(wakes == 2 && put_due(NULL) && pages_freed == 0 && regions_freed == 0 &&
              exe_locks == locks && mm_get_live(a) == 0,
          "the last put frees nothing and takes no lock of the file, and no user comes back");
    cpu_table[0].current = &lock_thread;
    put_pass();
    cpu_table[0].current = NULL;
    CHECK(pages_freed == 2 && dirs_freed == 2 && regions_freed == 2 && exe_locks == locks + 1 &&
              !put_due(NULL) && a->dir == NULL && a->holds == 1,
          "kmmput's pass ends both, and the record of one stays for its holder");
    dead_said = 1;
    mm_unhold(a);
    rows++;
}

/** A thread's holds of the regions' locks: a hold taken again of either
 * kind only counts, and the rwsem is taken by the first and given back by
 * the last; one read hold alone may be let go around a sleep; a write
 * wanted by a reader is refused, since it would wait for itself; a second
 * address space has a record of its own; and the files are reaped only
 * once the thread holds no regions' lock. */
static void lock_holds(void)
{
    struct mm *a = mm_new();
    struct mm *b = mm_new();
    int before;

    if (!a || !b) {
        CHECK(0, "two address spaces");
        return;
    }
    cpu_table[0].current = &lock_thread;
    rw_downs = rw_ups = 0;
    mmap_read_lock(a);
    mmap_read_lock(a);
    CHECK(rw_downs == 1 && mmap_held(a, 0) && !mmap_held(a, 1) && !mmap_may_drop(a),
          "a read hold taken again only counts, and may not be let go");
    mmap_unlock(a);
    CHECK(rw_ups == 0 && mmap_may_drop(a),
          "the inner release gives nothing back, and the one hold left may be let go");
    CHECK(mmap_write_trylock(a) == 0 && rw_downs == 1 && !mmap_held(a, 1),
          "a write hold is refused to a reader of the same space");
    mmap_write_lock(b);
    mmap_read_lock(b);
    CHECK(rw_downs == 2 && mmap_held(b, 1) && !mmap_may_drop(b),
          "a writer's read takes nothing more, in a record of the second space's own");
    before = reaps;
    mm_reap();
    CHECK(reaps == before, "no file is reaped while the thread holds a regions' lock");
    mmap_unlock(b);
    mmap_unlock(b);
    mmap_unlock(a);
    CHECK(rw_ups == 2 && !mmap_held(a, 0) && !mmap_held(b, 0),
          "the last release of each space gives its rwsem back");
    mm_reap();
    CHECK(reaps == before + 1, "with no hold left the files are reaped");
    rw_trylock_refuse = 1;
    CHECK(mmap_write_trylock(a) == 0 && !mmap_held(a, 0),
          "a write trylock that finds the lock taken holds nothing");
    rw_trylock_refuse = 0;
    cpu_table[0].current = NULL;
    mm_put(a);
    mm_put(b);
    rows++;
}

/* The files `reap_rows` released, and those released with the big lock
 * held. */
static int released, released_big;

/** Count the release of a file and the big lock at it. */
static void count_release(struct vm_file *f)
{
    (void)f;
    released++;
    released_big += bkl_held() != 0;
}

/** A file is released under the big lock unless its release needs none
 * (`ends_unlocked`), and one whose last reference a caller that may not
 * sleep dropped is left to kmmput. */
static void reap_rows(void)
{
    struct vm_file with, without;
    int before = wakes;

    k_memset(&with, 0, sizeof(with));
    k_memset(&without, 0, sizeof(without));
    with.refs = without.refs = 1;
    with.release = without.release = count_release;
    without.ends_unlocked = 1;
    bkl_free = 1;
    vm_file_put(&without);
    mm_reap();
    CHECK(released == 1 && released_big == 0,
          "a file whose release needs no big lock is released without it");
    mm_file_put_async(&with);
    CHECK(released == 1 && wakes == before + 1, "a last put that may not sleep wakes kmmput");
    mm_reap();
    CHECK(released == 2 && released_big == 1 && !bkl_held(),
          "and any other file is released under the big lock, given back after");
    bkl_free = 0;
    rows++;
}

/** Run the rows, or with `--lock-only` the holds of the regions' locks
 * alone; 0 when every check passed, 1 otherwise. */
int main(int argc, char **argv)
{
    _kernel_dir = &kernel_dir;
    _curr_dir = _kernel_dir;
    if (argc == 2 && __builtin_strcmp(argv[1], "--lock-only") == 0) {
        lock_holds();
        return failures ? 1 : 0;
    }
    hold_keeps_record();
    live_user();
    drop_switches();
    resident_counts();
    program_file();
    put_later();
    lock_holds();
    reap_rows();
    CHECK(rows == 8 && dirs == 11, "every row ran");
    if (failures) {
        return 1;
    }
    printf("mm-test: pass: a hold keeps the record, a user the memory and the program's file, "
           "the resident counts keep their kinds, kmmput ends the spaces left to it, a "
           "thread's lock holds count, and a file is released with the locks it needs\n");
    return 0;
}
