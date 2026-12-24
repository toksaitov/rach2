/*
 * mm.c: address spaces, as mm.h describes them.
 */

#include "mm.h"

#include "kheap.h"
#include "notify.h"
#include "paging.h"
#include "pressure.h"
#include "../fs/fd.h"
#include "../arch/arch.h"
#include "../fs/vfs.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/refcount.h"
#include "../panic.h"
#include "../proc/process.h"
#include "../proc/sched.h"
#include "../proc/smp.h"
#include "../proc/tgroup.h"

/* The address spaces that keep a program's file, linked by `exe_next`, and
 * the lock of the list, of its members' `exe_file` and `interp_file`, and of
 * nothing else: a fork's copy joins it without the big lock. */
static struct mm *exe_list;
static struct spinlock exe_lock = SPINLOCK_INIT_NAMED("exe_lock");

/* The address spaces by their directory, in chains linked by `dir_next`,
 * for `mm_resident_add`, whose callers have the directory alone. `dir_lock`
 * covers the chains; it comes before a space's `rss_lock`. */
#define DIR_CHAINS 64u

static struct mm *dir_table[DIR_CHAINS];
static struct spinlock dir_lock = SPINLOCK_INIT_NAMED("mm_dir_lock");

/** The chain of `dir_table` for the directory `dir`, by its page's number. */
static struct mm **dir_chain(const struct page_dir *dir)
{
    return &dir_table[((uintptr_t)dir / PAGE_SIZE) % DIR_CHAINS];
}

/** Take `mm` off the chain of its directory, before the directory goes. */
static void dir_forget(struct mm *mm)
{
    uint32_t flags = spin_lock_irqsave(&dir_lock);
    struct mm **link = dir_chain(mm->dir);

    while (*link && *link != mm) {
        link = &(*link)->dir_next;
    }
    if (*link) {
        *link = mm->dir_next;
    }
    spin_unlock_irqrestore(&dir_lock, flags);
}

struct mm *mm_new(void)
{
    struct mm *mm = kzalloc(sizeof(*mm));
    uint32_t flags;

    if (!mm) {
        return NULL;
    }
    mm->dir = clone_page_directory();
    if (!mm->dir) {
        kfree(mm);
        return NULL;
    }
    mm->space_root = get_page_dir_phys(mm->dir);
    spin_lock_init(&mm->rss_lock, "mm_rss_lock");
    spin_lock_init(&mm->ptl, "mm_ptl");
    spin_lock_init(&mm->cow_lock, "mm_cow_lock");
    rwsem_init(&mm->mmap_lock, "mmap_lock");
    mutex_init(&mm->ldt_lock, "ldt_lock");
    mm->users = 1;
    mm->holds = 1;
    mm->dumpable = 1;
    mm->pkeys = 1;
    mm->pkey_exec = -1;
    flags = spin_lock_irqsave(&dir_lock);
    mm->dir_next = *dir_chain(mm->dir);
    *dir_chain(mm->dir) = mm;
    spin_unlock_irqrestore(&dir_lock, flags);
    return mm;
}

/** The calling thread's slot of holds of `mm`'s regions' lock, or NULL
 * when it holds none. */
static struct mmap_hold *hold_of(const struct mm *mm)
{
    uint32_t i;

    for (i = 0; i < sizeof(current_proc->mmap_holds) / sizeof(current_proc->mmap_holds[0]); i++) {
        if (current_proc->mmap_holds[i].mm == mm) {
            return &current_proc->mmap_holds[i];
        }
    }
    return NULL;
}

/** Record the calling thread's first hold of `mm`'s regions' lock, a
 * writer's when `write`. A third address space at once is a panic. */
static void hold_add(struct mm *mm, int write)
{
    struct mmap_hold *h = hold_of(NULL);

    if (!h) {
        k_panic("mmap_lock: a thread holds three address spaces' locks");
    }
    h->mm = mm;
    h->depth = 1;
    h->write = (uint32_t)write;
}

void mmap_read_lock(struct mm *mm)
{
    struct mmap_hold *h;

    if (!current_proc) {
        return;
    }
    h = hold_of(mm);
    if (h) {
        h->depth++;
        return;
    }
    down_read(&mm->mmap_lock);
    hold_add(mm, 0);
}

int mmap_read_lock_killable(struct mm *mm)
{
    struct mmap_hold *h;

    if (!current_proc) {
        return 0;
    }
    h = hold_of(mm);
    if (h) {
        h->depth++;
        return 0;
    }
    if (down_read_killable(&mm->mmap_lock) != 0) {
        return -EINTR;
    }
    hold_add(mm, 0);
    return 0;
}

int mmap_read_trylock(struct mm *mm)
{
    struct mmap_hold *h;

    if (!current_proc) {
        return 1;
    }
    h = hold_of(mm);
    if (h) {
        h->depth++;
        return 1;
    }
    if (!down_read_trylock(&mm->mmap_lock)) {
        return 0;
    }
    hold_add(mm, 0);
    return 1;
}

/** Take `mm`'s regions' lock to write, one of the class's `nest` for the lock
 * checker, or count the calling thread's hold once more. */
static void write_hold(struct mm *mm, unsigned int nest)
{
    struct mmap_hold *h;

    if (!current_proc) {
        return;
    }
    h = hold_of(mm);
    if (h && !h->write) {
        k_panic("mmap_lock: a write hold wanted under a read hold");
    }
    if (h) {
        h->depth++;
        return;
    }
    if (nest) {
        down_write_nested(&mm->mmap_lock, nest);
    } else {
        down_write(&mm->mmap_lock);
    }
    hold_add(mm, 1);
}

void mmap_write_lock(struct mm *mm)
{
    write_hold(mm, 0);
}

void mmap_write_lock_child(struct mm *mm)
{
    write_hold(mm, 1);
}

int mmap_write_lock_killable(struct mm *mm)
{
    struct mmap_hold *h;

    if (!current_proc) {
        return 0;
    }
    h = hold_of(mm);
    if (h && !h->write) {
        k_panic("mmap_lock: a write hold wanted under a read hold");
    }
    if (h) {
        h->depth++;
        return 0;
    }
    if (down_write_killable(&mm->mmap_lock) != 0) {
        return -EINTR;
    }
    hold_add(mm, 1);
    return 0;
}

int mmap_write_trylock(struct mm *mm)
{
    struct mmap_hold *h;

    if (!current_proc) {
        return 1;
    }
    h = hold_of(mm);
    if (h) {
        if (!h->write) {
            return 0;
        }
        h->depth++;
        return 1;
    }
    if (!down_write_trylock(&mm->mmap_lock)) {
        return 0;
    }
    hold_add(mm, 1);
    return 1;
}

void mmap_unlock(struct mm *mm)
{
    struct mmap_hold *h;
    uint32_t write;

    if (!current_proc) {
        return;
    }
    h = hold_of(mm);
    if (!h) {
        k_panic("mmap_lock: a release by a thread that holds no lock");
    }
    if (--h->depth != 0) {
        return;
    }
    write = h->write;
    h->mm = NULL;
    h->write = 0;
    if (write) {
        up_write(&mm->mmap_lock);
    } else {
        up_read(&mm->mmap_lock);
    }
}

void mm_read_begin(struct mm *mm)
{
    mm_get(mm);
    mmap_read_lock(mm);
}

int mm_read_begin_killable(struct mm *mm)
{
    mm_get(mm);
    if (mmap_read_lock_killable(mm) != 0) {
        mm_put(mm);
        return -EINTR;
    }
    return 0;
}

void mm_read_end(struct mm *mm)
{
    mmap_unlock(mm);
    mm_put(mm);
}

int mmap_held(const struct mm *mm, int write)
{
    const struct mmap_hold *h;

    if (!current_proc) {
        return 1;
    }
    h = hold_of(mm);
    return h != NULL && (!write || h->write);
}

int mmap_hold_free(void)
{
    return !current_proc || hold_of(NULL) != NULL;
}

int mmap_may_drop(const struct mm *mm)
{
    const struct mmap_hold *h = current_proc ? hold_of(mm) : NULL;

    return h != NULL && h->depth == 1 && !h->write;
}

uint32_t mm_ptl_lock(struct mm *mm)
{
    return spin_lock_irqsave(&mm->ptl);
}

void mm_ptl_unlock(struct mm *mm, uint32_t flags)
{
    spin_unlock_irqrestore(&mm->ptl, flags);
}

/* The threads that wait for another's release of a file they put. */
static wait_queue_t reap_wq;

/** The wait condition of `mm_reap`: no other thread releases a file whose last
 * put was the caller's. */
static int reap_over(void *arg)
{
    (void)arg;
    return !vm_ending_mine();
}

/** A thread holds no regions' lock while it reaps, since a release may
 * write a file back under the file's lock, which comes before them. The files
 * of every thread are on one list, so another may have taken the caller's off
 * it and still be writing back and closing them. The caller waits for that, as
 * Linux's thread closes the files it let go of before it returns to the program
 * (task_work_run, kernel/task_work.c): a program that has unmapped and closed a
 * file may then unmount its volume or run it. */
void mm_reap(void)
{
    int taken, mine = current_proc && current_proc->file_put;
    struct vm_ending e;
    struct vm_file *f;

    if (!mine && !vm_file_dead()) {
        return;
    }
    if (current_proc && (current_proc->mmap_holds[0].mm || current_proc->mmap_holds[1].mm)) {
        return;
    }
    while ((f = vm_file_dead_take(&e)) != NULL) {
        taken = !f->ends_unlocked && !bkl_held();
        if (taken) {
            bkl_enter();
        }
        f->release(f);
        if (taken) {
            bkl_exit();
        }
        if (vm_ending_over(&e)) {
            wq_wake_all(&reap_wq);
        }
    }
    if (mine) {
        current_proc->file_put = 0;
        wq_wait_event_nointr(&reap_wq, reap_over, NULL);
    }
}

/** Count no resident page in `mm`, whose last user lets its pages go, the
 * peak kept: the architecture's teardown of the tables that follows counts
 * nothing, as Linux's exit_mmap counts nothing after its unmap. */
static void rss_clear(struct mm *mm)
{
    uint32_t flags = spin_lock_irqsave(&mm->rss_lock);
    uint32_t k;

    if (mm->resident > mm->resident_peak) {
        mm->resident_peak = mm->resident;
    }
    for (k = 0; k < MM_RSS_KINDS; k++) {
        mm->rss[k] = 0;
    }
    mm->resident = 0;
    mm->swapents = 0;
    spin_unlock_irqrestore(&mm->rss_lock, flags);
}

void mm_get(struct mm *mm)
{
    ref_get(&mm->users);
}

int mm_get_live(struct mm *mm)
{
    return ref_get_live(&mm->users);
}

/* The spaces whose last count `mm_put_async` dropped, linked by `put_next`,
 * under `put_lock`, and what kmmput, which ends them, waits on. */
static struct mm *put_list;
static struct spinlock put_lock = SPINLOCK_INIT_NAMED("mm_put_lock");
static wait_queue_t put_wq;

/** Keep the description `ofd` of the ELF interpreter's file for `mm`, or none
 * for NULL. */
static void exe_interp_set(struct mm *mm, struct open_file *ofd)
{
    uint32_t flags = spin_lock_irqsave(&exe_lock);

    mm->interp_file = ofd;
    spin_unlock_irqrestore(&exe_lock, flags);
}

/** Let go of the files the dead space `mm` ran from, and of a victim's place
 * on the list that the choice of a victim waits for (`mem_oom_freed`). The word
 * goes to its last value in one step, as it goes to a victim's (`oom_kill`), so
 * that a space whose pages are back is never put on the list. */
static void mm_end_files(struct mm *mm)
{
    if (arch_atomic_xchg(&mm->oom_victim, MM_OOM_ENDED) == MM_OOM_VICTIM) {
        mem_oom_freed(mm);
    }
    if (mm->interp_file) {
        struct open_file *ofd = mm->interp_file;
        struct vfs_mount *locked = fs_exe_lock(ofd);

        exe_interp_set(mm, NULL);
        fs_exe_close(ofd, locked);
    }
    mm_exe_close(mm);
}

/**
 * End the space `mm`, whose last user has gone (`mm_put`), without the big
 * lock but for a file whose release needs it. The directory goes with
 * the regions' lock held to write, which waits for a take of reclaim
 * (`rmap_unmap_as`), the one that may still have found the space, by its
 * record in the reverse map; the counts of the pages are cleared after it,
 * since such a take counts its page. After that nothing reaches the tables,
 * and what they give back, frames, records of the reverse map, swap slots and
 * the counts of huge pages, each has its own lock, as have the counts of the
 * files and the policies the regions name. A victim of the choice for want of
 * memory stays on its list until its pages are back, since the walk gives way
 * and the thread that makes it may be any user's, of any memory group.
 */
static void mm_end(struct mm *mm)
{
    struct page_dir *dir = mm->dir;
    int depth;

    if (_curr_dir == dir) {
        switch_page_directory(_kernel_dir);
    }
    mmn_release(mm);
    arch_mm_release(mm);
    smp_space_release(dir);
    depth = bkl_pause();
    mmap_write_lock(mm);
    dir_forget(mm);
    rss_clear(mm);
    mm->dir = NULL;
    mm->space_root = 0;
    mmap_unlock(mm);
    free_user_pages(dir);
    free_page_directory(dir);
    vm_free(&mm->vm);
    mm_end_files(mm);
    mm_reap();
    mm_unhold(mm);
    bkl_resume(depth);
}

void mm_put(struct mm *mm)
{
    if (mm && ref_put(&mm->users)) {
        mm_end(mm);
    }
}

void mm_put_async(struct mm *mm)
{
    uint32_t flags;

    if (!mm || !ref_put(&mm->users)) {
        return;
    }
    flags = spin_lock_irqsave(&put_lock);
    mm->put_next = put_list;
    put_list = mm;
    spin_unlock_irqrestore(&put_lock, flags);
    wq_wake_all(&put_wq);
}

void mm_file_put_async(struct vm_file *f)
{
    vm_file_leave(f);
    if (vm_file_dead()) {
        wq_wake_all(&put_wq);
    }
}

/** Whether kmmput has a space to end or a file to release. */
static int put_due(void *arg)
{
    (void)arg;
    return put_list != NULL || vm_file_dead();
}

/** End the spaces left to kmmput so far, and release the files whose last
 * reference a caller that may not sleep dropped, each of which takes the big
 * lock where it needs it. The thread is marked inside a call meanwhile, so that
 * a disk sleeps it for an answer. */
static void put_pass(void)
{
    uint32_t flags = spin_lock_irqsave(&put_lock);
    struct mm *mm = put_list, *next;

    put_list = NULL;
    spin_unlock_irqrestore(&put_lock, flags);
    current_proc->in_syscall = 1;
    sched_mb();
    for (; mm; mm = next) {
        next = mm->put_next;
        mm_end(mm);
    }
    mm_reap();
    current_proc->in_syscall = 0;
    sched_mb();
}

/** kmmput: a pass whenever there is a space to end or a file to release. */
static void put_main(void)
{
    arch_irq_enable();
    for (;;) {
        (void)wq_wait_event_idle(&put_wq, put_due, NULL);
        put_pass();
    }
}

void mm_start(void)
{
    wait_queue_init_named(&reap_wq, "reap_wq");
    wait_queue_init_named(&put_wq, "kmmput_wq");
    if (!kthread_create("kmmput", put_main)) {
        k_panic("mm: no thread for kmmput");
    }
}

void mm_hold(struct mm *mm)
{
    ref_get(&mm->holds);
}

void mm_unhold(struct mm *mm)
{
    if (!mm || !ref_put(&mm->holds)) {
        return;
    }
    kfree(mm->exe);
    kfree(mm->interp);
    kfree(mm);
}

/** A copy of `path` from the heap, given a leading slash where it has none,
 * since /proc gives absolute paths; NULL when the heap has no room. */
static char *path_copy(const char *path)
{
    uint32_t len = (uint32_t)k_strlen(path);
    uint32_t slash = path[0] != '/' ? 1u : 0u;
    char *copy = kmalloc(len + slash + 1);

    if (copy) {
        copy[0] = '/';
        k_memcpy(copy + slash, path, len + 1);
    }
    return copy;
}

void mm_set_exe(struct mm *mm, const char *path)
{
    char *copy = path_copy(path);

    kfree(mm->exe);
    mm->exe = copy;
}

void mm_set_interp(struct mm *mm, const char *path)
{
    char *copy = path_copy(path);

    kfree(mm->interp);
    mm->interp = copy;
}

/** Put `mm`, which keeps the description `ofd` of its program's file from
 * now on, on the list `mm_exe_holds` reads. */
static void exe_list_add(struct mm *mm, struct open_file *ofd)
{
    uint32_t flags = spin_lock_irqsave(&exe_lock);

    mm->exe_file = ofd;
    mm->exe_next = exe_list;
    exe_list = mm;
    spin_unlock_irqrestore(&exe_lock, flags);
}

int mm_exe_open(struct mm *mm, const struct vfs_ref *ref)
{
    struct open_file *ofd = fs_exe_open(ref);

    if (!ofd) {
        return -ENOMEM;
    }
    {
        int rc = fd_ofd_access(ofd, ref, 2);

        if (rc != 0) {
            fs_exe_close(ofd, fs_exe_lock(ofd));
            return rc;
        }
    }
    if (mm->exe_file) {
        exe_interp_set(mm, ofd);
    } else {
        exe_list_add(mm, ofd);
    }
    return 0;
}

void mm_exe_close(struct mm *mm)
{
    struct open_file *ofd = mm->exe_file;
    struct mm **link = &exe_list;
    struct vfs_mount *locked;
    uint32_t flags;

    if (!ofd) {
        return;
    }
    locked = fs_exe_lock(ofd);
    flags = spin_lock_irqsave(&exe_lock);
    while (*link && *link != mm) {
        link = &(*link)->exe_next;
    }
    if (*link) {
        *link = mm->exe_next;
    }
    mm->exe_file = NULL;
    mm->exe_next = NULL;
    spin_unlock_irqrestore(&exe_lock, flags);
    fs_exe_close(ofd, locked);
}

int mm_exe_holds(const struct vfs_mount *mnt, const void *node)
{
    const struct mm *m;
    uint32_t flags;
    int held = 0;

    if (!mnt || !node) {
        return 0;
    }
    flags = spin_lock_irqsave(&exe_lock);
    for (m = exe_list; m && !held; m = m->exe_next) {
        held = (vfs_mount_base(m->exe_file->vmnt) == vfs_mount_base(mnt) &&
                m->exe_file->vnode == node) ||
               (m->interp_file && vfs_mount_base(m->interp_file->vmnt) == vfs_mount_base(mnt) &&
                m->interp_file->vnode == node);
    }
    spin_unlock_irqrestore(&exe_lock, flags);
    return held;
}

void mm_copy_info(struct mm *to, const struct mm *from)
{
    if (from->exe) {
        mm_set_exe(to, from->exe);
    }
    if (from->interp) {
        mm_set_interp(to, from->interp);
    }
    if (from->interp_file) {
        fd_ofd_ref(from->interp_file);
        to->interp_file = from->interp_file;
    }
    if (from->exe_file) {
        fd_ofd_ref(from->exe_file);
        exe_list_add(to, from->exe_file);
    }
    to->arg_start = from->arg_start;
    to->arg_end = from->arg_end;
    to->env_start = from->env_start;
    to->env_end = from->env_end;
    to->start_code = from->start_code;
    to->end_code = from->end_code;
    to->start_data = from->start_data;
    to->end_data = from->end_data;
    to->start_brk = from->start_brk;
    to->start_stack = from->start_stack;
    k_memcpy(to->auxv, from->auxv, sizeof(to->auxv));
    to->dumpable = from->dumpable;
    to->membarrier = from->membarrier;
    to->thp_disable = from->thp_disable;
    to->compat = from->compat;
    to->vdso = from->vdso;
    to->pkeys = from->pkeys;
    to->pkey_exec = from->pkey_exec;
}

unsigned long mm_resident(const struct mm *mm)
{
    return mm->resident;
}

/** Each word is read once, without the lock, as Linux's
 * get_mm_hiwater_rss reads its counts: the peak never falls, so the larger
 * of the two is one the space has had. */
unsigned long mm_resident_peak(const struct mm *mm)
{
    unsigned long now = mm->resident;
    unsigned long peak = mm->resident_peak;

    return now > peak ? now : peak;
}

/** Apply `change`, the pages more or fewer of each kind, to `mm`, whose
 * `rss_lock` is held. The peak is kept when pages go, as Linux's
 * update_hiwater_rss. A count that would go below zero stays at zero. */
static void rss_add(struct mm *mm, const long change[MM_RSS_KINDS])
{
    unsigned long sum = 0;
    uint32_t k;

    for (k = 0; k < MM_RSS_KINDS; k++) {
        unsigned long less = change[k] < 0 ? (unsigned long)-change[k] : 0;

        if (change[k] < 0 && mm->resident > mm->resident_peak) {
            mm->resident_peak = mm->resident;
        }
#ifdef RACH2_RSS_CHECK
        if (less > mm->rss[k]) {
            k_panic("mm: rss: a resident count goes below zero");
        }
#endif
        if (change[k] >= 0) {
            mm->rss[k] += (unsigned long)change[k];
        } else {
            mm->rss[k] -= less < mm->rss[k] ? less : mm->rss[k];
        }
        sum += mm->rss[k];
    }
    mm->resident = sum;
}

/**
 * The running thread's space is found without the table, since it cannot go
 * while the thread runs; another is found under `dir_lock`, which is held
 * across the count so that the space found is not freed meanwhile.
 */
void mm_resident_add(const struct page_dir *dir, const long change[MM_RSS_KINDS])
{
    struct mm *mm = current_proc ? current_proc->mm : NULL;
    uint32_t flags;

    if (change[MM_RSS_ANON] == 0 && change[MM_RSS_FILE] == 0 && change[MM_RSS_SHMEM] == 0) {
        return;
    }
    if (mm && mm->dir == dir) {
        flags = spin_lock_irqsave(&mm->rss_lock);
        rss_add(mm, change);
        spin_unlock_irqrestore(&mm->rss_lock, flags);
        return;
    }
    flags = spin_lock_irqsave(&dir_lock);
    mm = *dir_chain(dir);
    while (mm && mm->dir != dir) {
        mm = mm->dir_next;
    }
    if (mm) {
        spin_lock(&mm->rss_lock);
        rss_add(mm, change);
        spin_unlock(&mm->rss_lock);
    }
    spin_unlock_irqrestore(&dir_lock, flags);
}

/** Add `change` to the swap entries of `mm`, whose `rss_lock` is held; a
 * count that would go below zero stays at zero. */
static void swap_add(struct mm *mm, long change)
{
    unsigned long less = change < 0 ? (unsigned long)-change : 0;

    if (change >= 0) {
        mm->swapents += (unsigned long)change;
    } else {
        mm->swapents -= less < mm->swapents ? less : mm->swapents;
    }
}

/** As `mm_resident_add` finds the space. */
void mm_swap_add(const struct page_dir *dir, long change)
{
    struct mm *mm = current_proc ? current_proc->mm : NULL;
    uint32_t flags;

    if (change == 0) {
        return;
    }
    if (mm && mm->dir == dir) {
        flags = spin_lock_irqsave(&mm->rss_lock);
        swap_add(mm, change);
        spin_unlock_irqrestore(&mm->rss_lock, flags);
        return;
    }
    flags = spin_lock_irqsave(&dir_lock);
    mm = *dir_chain(dir);
    while (mm && mm->dir != dir) {
        mm = mm->dir_next;
    }
    if (mm) {
        spin_lock(&mm->rss_lock);
        swap_add(mm, change);
        spin_unlock(&mm->rss_lock);
    }
    spin_unlock_irqrestore(&dir_lock, flags);
}

unsigned long mm_swapents(const struct mm *mm)
{
    return *(const volatile unsigned long *)&mm->swapents;
}

int mm_dir_call(const struct page_dir *dir, int (*fn)(struct mm *mm, void *arg), void *arg)
{
    uint32_t flags = spin_lock_irqsave(&dir_lock);
    struct mm *mm = *dir_chain(dir);
    int rc = 0;

    while (mm && mm->dir != dir) {
        mm = mm->dir_next;
    }
    if (mm) {
        rc = fn(mm, arg);
    }
    spin_unlock_irqrestore(&dir_lock, flags);
    return rc;
}

void mm_rss_snapshot(struct mm *mm, unsigned long pages[MM_RSS_KINDS])
{
    uint32_t flags = spin_lock_irqsave(&mm->rss_lock);
    uint32_t k;

    for (k = 0; k < MM_RSS_KINDS; k++) {
        pages[k] = mm->rss[k];
    }
    spin_unlock_irqrestore(&mm->rss_lock, flags);
}

void mm_note_anon(struct mm *mm, uintptr_t start, uintptr_t end)
{
    uintptr_t lo = start >= PAGE_SIZE ? start - PAGE_SIZE : 0;
    uintptr_t hi = end <= ~(uintptr_t)0 - PAGE_SIZE ? end + PAGE_SIZE : end;
    vma_t *r;

    for (r = vm_lower(&mm->vm, lo); r && r->start < hi; r = vm_next(r)) {
        if (r->anon || r->vacant || r->type == VM_SHARED || (r->prot & VM_PROT_IO)) {
            continue;
        }
        if (paging_user_private(mm->dir, r->start, r->end, r->file != NULL)) {
            vm_anon_prepare(&mm->vm, r);
        } else if (!(r->prot & (VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC)) && mmap_held(mm, 1)) {
            r->vacant = 1;
        }
    }
}

struct mm *proc_get_mm(const struct process *p)
{
    uint32_t flags = task_lock(p);
    struct mm *mm = p->mm;

    if (mm) {
        mm_get(mm);
    }
    task_unlock(p, flags);
    return mm;
}

void space_walk_begin(struct space_walk *w, size_t member, uint32_t mark,
                      void (*put)(struct mm *mm))
{
    w->at = NULL;
    w->mm = NULL;
    w->member = member;
    w->mark = mark;
    w->put = put;
}

struct mm *space_walk_next(struct space_walk *w)
{
    process_t *p, *was = w->at;
    struct mm *mm = w->mm;
    uint32_t list, flags, *mark;

    w->mm = NULL;
    w->put(mm);
    list = tasklist_read_lock();
    p = was && was->state != PROC_UNUSED ? was->next : proc_list;
    for (mm = NULL; p; p = p->next) {
        flags = task_lock(p);
        mm = p->mm;
        mark = mm ? (uint32_t *)(void *)((char *)mm + w->member) : NULL;
        if (mm && mm->dir && *mark != w->mark) {
            *mark = w->mark;
            mm_get(mm);
        } else {
            mm = NULL;
        }
        task_unlock(p, flags);
        if (mm) {
            proc_ref_get(p);
            break;
        }
    }
    tasklist_read_unlock(list);
    if (was) {
        proc_ref_put(was);
    }
    w->at = p;
    w->mm = mm;
    return mm;
}

void space_walk_end(struct space_walk *w)
{
    struct mm *mm = w->mm;

    w->mm = NULL;
    w->put(mm);
    if (w->at) {
        proc_ref_put(w->at);
    }
    w->at = NULL;
}

struct mm *proc_hold_mm(const struct process *p)
{
    uint32_t flags = task_lock(p);
    struct mm *mm = p->mm;

    if (mm) {
        mm_hold(mm);
    }
    task_unlock(p, flags);
    return mm;
}

int proc_dumpable(const struct process *p)
{
    uint32_t flags = task_lock(p);
    int yes = !p->mm || p->mm->dumpable == 1u;

    task_unlock(p, flags);
    return yes;
}

struct mm *proc_set_mm(struct process *p, struct mm *mm)
{
    uint32_t flags = task_lock(p);
    struct mm *old = p->mm;

    p->mm = mm;
    p->space_root = mm ? mm->space_root : 0;
    p->page_dir = mm ? mm->dir : NULL;
    task_unlock(p, flags);
    return old;
}

void mm_drop(struct process *p)
{
    struct mm *mm = p->mm;
    struct vm_policy *policy;
    uint32_t flags = task_lock(p);

    policy = p->mempolicy;
    p->mempolicy = NULL;
    task_unlock(p, flags);
    vm_policy_put(policy);
    if (!mm) {
        return;
    }
    if (p->tg) {
        unsigned long kb = mm_resident_peak(mm) * (PAGE_SIZE / 1024u);

        if (kb > p->tg->maxrss_kb) {
            p->tg->maxrss_kb = kb;
        }
    }
    (void)proc_set_mm(p, NULL);
    if (p == current_proc) {
        switch_page_directory(_kernel_dir);
    }
    mm_put(mm);
}
