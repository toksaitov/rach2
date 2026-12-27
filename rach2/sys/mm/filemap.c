/*
 * filemap.c: the files mmap maps, as filemap.h describes them.
 */

#include "filemap.h"
#include "../fs/file.h"

#include "kheap.h"
#include "kmap.h"
#include "mm.h"
#include "notify.h"
#include "paging.h"
#include "pressure.h"
#include "psi.h"
#include "shmem.h"
#include "usercopy.h"
#include "../irq.h"
#include "../fs/krffs.h"
#include "../fs/overlay/overlay.h"
#include "../fs/tmpfs.h"
#include "../fs/vfs.h"
#include "../block/block.h"
#include "../block/loop.h"
#include "../klog.h"
#include "../proc/process.h"
#include "../proc/sched.h"
#include "../timer.h"
#include "../lib/kerrno.h"
#include "../lib/kirq.h"
#include "../lib/kstring.h"
#include "../lib/kuser.h"
#include "../lib/rcu.h"
#include "../lib/refcount.h"
#include "../lib/spinlock.h"
#include "filecache.h"
#include "lru.h"
#include "rmap.h"
#include "../fs/writeback.h"
#include "../network/socket/socket.h"
#include "../syscall_internal.h"

int filemap_noexec(const fd_entry_t *e)
{
    const struct open_file *ofd = e->ofd;
    struct vfs_mount *mnt = !ofd           ? NULL
                            : ofd->vmnt    ? ofd->vmnt
                            : ofd->dev_mnt ? ofd->dev_mnt
                                           : ofd->synth_mnt;

    return mnt && ((vfs_mount_flags(mnt) & VFS_MS_NOEXEC) || vfs_mount_base(mnt)->sb_noexec);
}

int32_t filemap_access(const fd_entry_t *e, int shared, uint32_t prot)
{
    if (e->flags & FD_FLAG_PATH)
        return -EBADF;
    if (!(e->flags & FD_FLAG_READ) ||
        (shared && (prot & VM_PROT_WRITE) && !(e->flags & FD_FLAG_WRITE)))
        return -EACCES;
    if ((prot & VM_PROT_EXEC) && filemap_noexec(e))
        return -EPERM;
    return 0;
}

int32_t filemap_check(const fd_entry_t *e, int shared, uint32_t prot)
{
    struct vfs_mount *mnt = e->ofd ? e->ofd->vmnt : NULL;
    int32_t rc = filemap_access(e, shared, prot);

    if (rc != 0)
        return rc;
    if (e->ops)
        return e->ops->mmap ? 0 : -ENODEV;
    return e->type == FD_TYPE_FILE && mnt ? 0 : -ENODEV;
}

/*
 * A disk file's resident pages belong to its private and shared mappings.
 * A shared store reaches every clean mapping; a private store copies first.
 * A page is read on first touch and written back whole, up to the file's
 * size, which a mapping does not change. A shared writer writes back only
 * the pages a store has reached since their last write (`stored`), which a
 * shared mapping maps read-only until its first write fault (`mkwrite`),
 * and again from each write-back of the page on, as Linux's write-back
 * makes a folio's entries read-only before it writes the folio. The mount
 * and inode number identify the file to descriptor operations.
 *
 * The pages are in the table of `sh`, under the table's own spinlock (shmem.h),
 * as Linux keeps a file's folios under the lock of the mapping's xarray
 * (__filemap_add_folio, mm/filemap.c:842-950). The end of the record, which
 * nothing can find any more, frees the table with no lock. No page waits for a
 * lock of the whole file but for a change of the file:
 *
 * A fault that finds its page in the table takes a reference on the frame in
 * the hold that finds it, and no other lock (`shmem_lend_run`), as Linux's
 * filemap_map_pages and filemap_fault look a folio up under RCU
 * (mm/filemap.c:3326-3370). A truncation sets the table's size first, takes the
 * mappings' entries away next, for which each space's count of zaps moves, and
 * then the pages out of the table: a fault that comes before finds its entry
 * taken away or the count moved, and one that comes after finds no page.
 *
 * A fault that does not find it brings the page into the table with the file's
 * lock shared (`vfs_node_share`), so that any number of faults do so at once. A
 * change of the file, which is a write, a truncation, a hole and a page's
 * write-back, holds the lock alone: no page joins the table between the change
 * of the file and that of the table, as Linux's mapping->invalidate_lock has
 * it.
 *
 * Reclaim takes no lock of the file. It takes a page out in one hold of the
 * table's lock, in which it has found the page clean and nobody but the table,
 * the file cache and itself with a reference on the frame (`disk_may_take`), as
 * Linux's __remove_mapping does (mm/vmscan.c). So a reference taken in the
 * table's lock keeps the page where it is, and a fault holds one until its
 * entry has it, and a change of a page's bytes or of its dirty bit for as long
 * as it is at the page.
 *
 * A fault that reads pages into frames of its own, a run of them
 * (`disk_run_fetch`) or its page alone, lets the file's lock go for the read,
 * so that a change of the file need not wait for the disk, as Linux reads a
 * folio under the folio's own lock (filemap_read_folio, mm/filemap.c). A page
 * being read is in no table, where a change of the file would look for it, so
 * the fault notes the read on the record (`reads`), and a change marks the
 * notes of the pages it changes (`disk_reads_void`). A read begins in one share
 * of the file's lock and ends in another, and a change lies within one hold: it
 * comes before the read, finds the page in the table after it, or finds the
 * note.
 *
 * The record's counts, its writer and its place in its bucket are under
 * `dshare_lock`, a spin lock, which a change holds for one step and never
 * across a sleep: who maps the file (`users`, `shared`, `writers`), who
 * writes through the writer now (`passes`), and who only keeps the record
 * in memory (`refs`). A step that decides something from them, that the
 * record goes or that its writer does, makes the change in the same hold.
 *
 * A failed write of a record's pages keeps the page's dirty bit for the
 * next pass, and, except for a refusal of memory, the pass records its
 * failure in the file's own error sequence and for syncfs
 * (`vfs_ino_err_set`), which each description of
 * the file, whenever it was opened, reports once through its next fsync,
 * fdatasync or MS_SYNC even when a later pass has written the page, as
 * Linux keeps a write-back's error in the mapping's `wb_err` and reports it
 * once to each of the inode's files (mapping_set_error,
 * include/linux/pagemap.h; mm/filemap.c:726); the fsync of another file of
 * the file system hears nothing of it. Stores that are
 * dropped unwritten (`dshare_drop`) are recorded for every description of
 * the file system as well (`vfs_wb_err_set`), since no later pass will
 * answer them. The record goes only once it has no mapping and no dirty
 * page, as Linux frees no dirty folio, and the file's error sequence,
 * which is the mount's, outlives it.
 *
 * The record writes its pages through a handle of its own on the file
 * system that holds the file (`wr_handle`), opened on its base mount at its
 * first writable shared mapping, and holds no mount and no description, as
 * Linux's dirty folio belongs to the superblock and not to a file or a
 * mount (fs/fs-writeback.c, fs/super.c:466-471). A bind of the file system
 * may therefore go while pages are dirty, and the record never reads a
 * bind. A device that has gone and the unmount of the base itself, which
 * comes only once nothing holds the base, drop the pages that cannot be
 * written (`dshare_drop`, `filemap_unmount`); so a record never outlives its
 * base mount.
 */
struct dshare {
    struct dshare *next;
    struct vfs_mount *mnt; /* the base mount, never a bind */
    /* That of the file system that has the file's bytes, another than `mnt`
     * for an overlay's (`vfs_sync_base`): compared, never followed. */
    const struct vfs_mount *volume;
    uint64_t ino;
    /* The record's number, one more than that of the last one made, by which
     * a walk of the buckets goes on from a record that has left its own
     * (`dshare_walk`). */
    uint64_t made;
    /* What keeps the record in memory: its place in its bucket, and each
     * call that uses it with no mapping of its own (`dshare_get`). Under
     * `dshare_lock`, as `users`, `shared` and `writers` are. */
    uint32_t refs;
    /* The mappings of it, and its writer (`wr_handle`). Each holds the
     * file's node, so the inode number names this file while one is left;
     * with the last the record leaves its bucket, before the node may go
     * and a new file take the number. */
    uint32_t users;
    uint32_t shared; /* of the mappings, the shared ones */
    int stores;      /* a shared mapping through a descriptor open for
                        writing has mapped it, so its pages may hold stores
                        the file lacks; kept while the record lives. Set
                        under the file's lock and `dshare_lock` */
    /* The faults that read the file less the faults that found their page
     * in memory and the pages a fault mapped from memory before any read,
     * as Linux keeps a file's mmap_miss (mm/filemap.c:3187-3189,
     * 3712-3716, and do_async_mmap_readahead), at most
     * `DISK_MISSES_MOST`; read-around stops above `DISK_LOTS_MISSED`.
     * Read and written once each by a fault and with no lock, so that a count
     * of two at one moment may be lost (`disk_count`). */
    volatile uint32_t misses;
    /* The tick before which every store of its mappings has reached the
     * file: its first mapping's, then the start of each write-back of every
     * page that succeeded. What a write-back puts in the file may have been
     * dirty since then, which it tells the flusher (`vfs_writeback_aged`),
     * since the pages keep no age of their own. Under `dshare_lock`. */
    uint64_t clean;
    struct shmem sh;
    /* The pages a shared mapping may have stored into and the file may
     * lack, a dirty bit each, in leaves of DSHARE_LEAF bits made at a page's
     * first write fault (`filemap_mkwrite_disk`), as Linux marks a folio
     * dirty at page_mkwrite: only these are written back, so that a page
     * read from a hole and never stored to leaves the hole a hole. A
     * write-back clears a page's bit after it has taken write access from
     * every entry that maps the page and before it writes the page
     * (`dshare_write_word`), and sets it again when the write fails or a
     * device holds the frame; a truncation clears the bits of the pages it
     * frees; and the release of a device's write pin sets the bit of each
     * page it held (`filemap_pin_dirty`). The file's lock orders the write
     * faults, which share it, and the others, but a pin's release, which may
     * not sleep, does not take it, nor does reclaim, which reads the bits. So
     * every read and write of `stored`, `levels`, a node, a leaf and `ndirty`
     * is made under `bits`, as Linux marks a folio dirty under the mapping's
     * own spin lock (mm/page-writeback.c:2789-2802).
     *
     * The leaves are those of a tree of nodes of DSHARE_NODE entries, as the
     * pages of `sh` are and as Linux keeps the mark in the tree of the file's
     * folios (PAGECACHE_TAG_DIRTY): a level comes on top when a page lies past
     * the leaves the tree reaches, so that a store far out in a large file
     * needs a few small blocks of the heap and no run of its pages. A node
     * stays until the record goes.
     *
     * The second half of a leaf has another bit for each page, set only beside
     * the first: the page is owed to a pass, which found it dirty when it began
     * (`dshare_owe`), as Linux tags such folios (PAGECACHE_TAG_TOWRITE,
     * tag_pages_for_writeback, mm/page-writeback.c). A pass writes these alone,
     * so that it ends however fast others store into the file. Passes at one
     * time share the bits: a page that one of them has written since it was
     * marked is in the file for the others too, and one whose write failed
     * keeps both bits. */
    void *stored;    /* the top node, which with no level is a leaf; NULL for none */
    uint32_t levels; /* the nodes from the top one to a leaf, the leaf not counted */
    uint32_t ndirty; /* the bits set in `stored`, as `stored` is changed */
    /* The lock over `stored`, `levels`, `ndirty` and the list `reads`, taken
     * with interrupts off after the file's lock, `dshare_lock` and the table's
     * lock, and innermost: nothing is called under it, no allocation, free,
     * log, walk or other lock. A reader uses a leaf or the directory within one
     * hold of it. */
    struct spinlock bits;
    /* The pages that faults now read with the file's lock let go
     * (`disk_page_fetch`), newest first, and the number of the last such read.
     * They change with the file's lock shared and `bits` held, so a change of
     * the file, which has the first alone, reads them without the second, and
     * a fault under `bits`. */
    struct disk_read *reads;
    uint64_t read_made;
    /* The shared mappings through a description open for writing whose
     * release has not begun: the last to go writes the pages back
     * (`filemap_release`). */
    uint32_t writers;
    /* The file's node, held, and a handle open on it through `mnt`, from
     * the first writable shared mapping until no page is dirty, no writer
     * lives and no pass runs (`dshare_settle`): every pass writes through
     * them (`dshare_pass`). With them the record keeps a hold of `users`.
     * NULL for none. Under `dshare_lock`; a pass, and a mapping counted in
     * `writers` once it has its writer, reads them without. */
    void *wr_node;
    void *wr_handle;
    uint32_t passes; /* the passes using `wr_handle` now, under `dshare_lock` */
    /* Where the machine's walk of its pages goes on (`idle_pages`), of which
     * one pass goes at a time (`idle_walking`). It stands here, and not with
     * the walk of the records, so that a record passed over keeps its place. */
    struct filemap_place idle;
    /* Its mappings, by their `next`, through one of which reclaim reaches the
     * file (`idle_record`). Under `dshare_lock`. */
    struct filemap *first;
    /* The address spaces that may hold writable entries of its pages, the
     * write-back list (`wb_spaces`) of each shared mapping of it through a
     * description open for writing, which a store's fault joins before its
     * mark and a pass's walk alone visits (`paging_wrprotect_spaces`), as
     * Linux reaches a folio's mappings through its file's tree of regions.
     * Freed with the record; it has a lock of its own. */
    struct vm_spaces spaces;
};

/* The read of a run of pages of a disk file for a fault, a page alone as a rule
 * (`disk_run` has the longer ones): on the fault's stack, and on its record's
 * list while it goes on with the file's lock let go. */
struct disk_read {
    struct disk_read *next;
    uint64_t number;  /* its own among its record's reads, for who waits */
    uint32_t pgoff;   /* the run's first page */
    uint32_t count;   /* its pages, at most 32 */
    uint32_t epoch;   /* the file cache's count of changes before the read */
    uint32_t changed; /* bit i: page `pgoff + i` has changed since the read
                         began, so that what is read of it is void. Set with
                         the file's lock held alone, read with it shared */
    uintptr_t phys;   /* the frame a page alone is read into, the fault's own; 0
                         for none */
    int32_t got;      /* the bytes read, or a negative errno */
};

/* The entries of a node of `stored`; the bytes of a node and of a leaf, one
 * block of the heap for either; the pages a leaf has its two bits for, 2048 on
 * x86-64 and 1024 on i686; and the words of either half of a leaf. */
#define DSHARE_NODE_BITS  6u
#define DSHARE_NODE       (1u << DSHARE_NODE_BITS)
#define DSHARE_NODE_BYTES (DSHARE_NODE * (uint32_t)sizeof(void *))
#define DSHARE_LEAF       (DSHARE_NODE_BYTES * 4u)
#define DSHARE_WORDS      (DSHARE_LEAF / 32u)

/* The record: the region map's part first, so the one is found from the
 * other, and the copy of the descriptor; for a shared mapping, the pages it
 * maps, and for shared anonymous memory those pages are its own; for a
 * shared mapping of a disk file, the file's pages in memory. */
struct filemap {
    struct vm_file vf;
    fd_entry_t entry;
    /* The open file the pages are read from, by which the file page cache
     * knows them: `entry`, or the one behind an overlay's file
     * (`overlay_behind`), which the description of `entry` keeps. */
    fd_entry_t *real;
    struct filemap *next;   /* the next on `maps`, or of the record's (`first`) */
    struct filemap **pprev; /* the link there that points here; NULL off both */
    struct shmem *sh;
    struct shmem own;
    struct rcu_head rcu; /* frees a record with pages of its own (shmem.h) */
    int writable;        /* it counts in `sh`'s `writable` */
    struct dshare *ds;
    struct vfs_ref file; /* with `ds`: the file mapped (`filemap_mapped`), whose lock a
                          * change of the pages holds and a fault shares */
    int shared;          /* stores may change the file, and may be written back */
    /* Shared anonymous memory's inode number on the mount
     * `vfs_memfd_mount` has; 0 for any other. */
    uint64_t anon_ino;
    /* With `ds`: the mapping's own hold, until its release, and one for each
     * walk of reclaim that looks at the file's pages through it, for which the
     * release waits (`walks_end`). */
    volatile unsigned int holds;
};

/* Every mapping of a file that is neither on a disk, whose record counts its
 * own, nor in memory, whose table does, newest first, which a system call
 * walks to ask whether a file is mapped (`maps_cut`). A mapping leaves it
 * through its own link (`pprev`) without a walk, as Linux takes a region off
 * its file's i_mmap tree without a search. Under `maps_lock`, a spinlock
 * under which nothing is taken. */
static struct filemap *maps;
static struct spinlock maps_lock = SPINLOCK_INIT_NAMED("filemap.maps");

/** Put `m` at the head of the list `*head`, under the list's lock. */
static void link_add(struct filemap **head, struct filemap *m)
{
    m->next = *head;
    if (m->next) {
        m->next->pprev = &m->next;
    }
    *head = m;
    m->pprev = head;
}

/** Take `m` off the list it is on, if any, under the list's lock. */
static void link_del(struct filemap *m)
{
    if (m->pprev) {
        *m->pprev = m->next;
        if (m->next) {
            m->next->pprev = m->pprev;
        }
        m->next = NULL;
        m->pprev = NULL;
    }
}

/** Put `m` at the head of `maps`. */
static void maps_add(struct filemap *m)
{
    uint32_t flags = spin_lock_irqsave(&maps_lock);

    link_add(&maps, m);
    spin_unlock_irqrestore(&maps_lock, flags);
}

/** Take `m` off `maps`, if it is on it. */
static void maps_del(struct filemap *m)
{
    uint32_t flags = spin_lock_irqsave(&maps_lock);

    link_del(m);
    spin_unlock_irqrestore(&maps_lock, flags);
}

/* The disk files shared mappings hold pages of, in buckets by inode
 * number, since every read and write of a disk file asks whether its file
 * is among them: Linux reaches a file's pages from its inode
 * (`inode->i_mapping`) without a search. A bucket has its newest record
 * first. Under `dshare_lock`, taken with interrupts off after the file's
 * lock, under which only a record's `bits` is taken. */
#define DSHARE_BUCKETS 256u
static struct dshare *dshares[DSHARE_BUCKETS];
static uint64_t dshare_made; /* the number of the last record made */
/* How many are in the buckets, read as one word without the lock first, so
 * that a file is not looked for when none is mapped. */
static volatile uint32_t dshare_count;
/* How many in each bucket have `stores` set, read as one word first, so
 * that a read of a file in a bucket with none takes no lock. */
static volatile uint32_t dshare_stores_in[DSHARE_BUCKETS];
static struct spinlock dshare_lock = SPINLOCK_INIT_NAMED("dshare");

/**
 * Whether a page of a file on `mnt` can be read with interrupts off, for a
 * thread inside a call that cannot sleep. A file in memory or on the KRFFS
 * root can, and so can one on a disk the block layer polls there. A loop
 * device, which reads through the file system that holds its file and sleeps
 * its caller, and a USB stick, which answers only through its interrupts,
 * cannot.
 */
static int filemap_fault_readable(const struct vfs_mount *mnt)
{
    uint32_t flags;

    if (!mnt || !mnt->dev) {
        return 1;
    }
    flags = block_flags(mnt->dev);
    return (flags & BLOCK_FAULT_SAFE) || ((flags & BLOCK_POLLABLE) && !(flags & BLOCK_CALLER_SYNC));
}

/* The page `pgoff` of the file `m` maps, which `filemap_read` reads. */
struct filemap_page {
    const struct filemap *m;
    uint32_t pgoff;
};

/**
 * Read `n` bytes from byte `done` of a `struct filemap_page` to `to`, a
 * `kmap_read_fn`: the count read, or a negative errno. A file on a device is
 * read as a system call reads it, since a polled read would stop the whole
 * kernel for as long as the disk takes. A thread outside every call, faulting
 * from user mode or writing a signal's frame on its way back there, is marked
 * in a call and runs with interrupts on for the read, as
 * `terminate_current_process` runs a process's end, so the device may sleep it
 * and the timer does not switch away in the middle; the fault holds the file
 * across the read and looks its region up again after (`file_fault`). A thread
 * inside a call with interrupts off cannot sleep: it reads a device in place
 * where `filemap_fault_readable` allows, and its read fails with EIO
 * elsewhere.
 */
static int32_t filemap_read(void *ctx, uint8_t *to, uint32_t n, uint32_t done)
{
    const struct filemap_page *p = (const struct filemap_page *)ctx;
    const struct filemap *m = p->m;
    const struct vfs_mount *mnt = m->real->ofd ? m->real->ofd->vmnt : NULL;
    uint32_t flags = 0;
    int entered = 0;
    int32_t got;

    if (!(kirq_enabled() && proc_in_syscall())) {
        if (mnt && mnt->dev && current_proc && !current_proc->in_syscall) {
            current_proc->in_syscall = 1;
            flags = kirq_save();
            arch_irq_enable();
            entered = 1;
        } else if (!filemap_fault_readable(mnt)) {
            return -EIO;
        }
    }
    got = fs_read_at(m->real, to, n, (uint64_t)p->pgoff * PAGE_SIZE + done);
    if (entered) {
        kirq_restore(flags);
        current_proc->in_syscall = 0;
    }
    return got;
}

/** Read page `pgoff` of the file `m` maps into the frame `phys`, the bytes
 * past the file's end cleared; the count read, or a negative errno. */
static int32_t filemap_read_page(const struct filemap *m, uint32_t pgoff, uintptr_t phys)
{
    struct filemap_page p;
    int32_t got;

    p.m = m;
    p.pgoff = pgoff;
    got = kmap_read(phys, PAGE_SIZE, filemap_read, &p);
    if (got >= 0 && got < (int32_t)PAGE_SIZE) {
        kmap_zero(phys + (uint32_t)got, PAGE_SIZE - (uint32_t)got);
    }
    return got;
}

/** Whether no cache keeps the pages of the private mapping `m`'s file: a
 * page the mapping lost to reclaim is read from the file again, and this
 * file, not the file cache, tells the refault history of both. `*key` is
 * then the first word of its pages' names there (`lru_remember`): the mount
 * and inode number. */
static int fill_uncached(const struct filemap *m, uint32_t *key)
{
    const struct open_file *ofd = m->real->ofd;

    if (!ofd || !ofd->vmnt || filecache_keeps_type(ofd->vmnt)) {
        return 0;
    }
    *key = lru_file_key(vfs_mount_base(ofd->vmnt), ofd->ino);
    return 1;
}

/** A page of a private mapping: the copy the file cache has of it, 0, or
 * the page read from the file (`filemap_read_page`), which the cache then keeps
 * a copy of, 1; -1 when the read fails. While reclaim has only a few pages
 * left (`mem_reclaim_tiny`), a page of a file no cache keeps tells the
 * refault history it is back (`lru_refault`), as Linux's `filemap_add_folio`
 * does for every file system's at any time. */
static int filemap_fill(struct vm_file *f, uint32_t pgoff, uintptr_t phys)
{
    struct filemap *m = (struct filemap *)f;
    const struct open_file *ofd = m->real->ofd;
    uint32_t epoch = ofd ? filecache_epoch(ofd->vmnt, ofd->vnode) : 0;
    uint32_t key = 0;
    int32_t got;
    int stall, uncached;
    unsigned long pflags;

    if (filecache_read(m->real, pgoff, phys)) {
        return 0;
    }
    uncached = mem_reclaim_tiny() && fill_uncached(m, &key);
    stall = uncached ? lru_refault_workingset(key, pgoff) : filecache_refault(m->real, pgoff);
    if (stall) {
        psi_memstall_enter(&pflags);
    }
    got = filemap_read_page(m, pgoff, phys);
    if (stall) {
        psi_memstall_leave(&pflags);
    }
    if (got < 0) {
        return -1;
    }
    if (uncached) {
        (void)lru_refault(key, pgoff, phys);
    }
    filecache_store(m->real, pgoff, phys, epoch);
    return 1;
}

/** A page of a shared mapping of memory: shared anonymous memory has every
 * page, and a file in memory those its size reaches, as on Linux, where a
 * touch past a file's end, one its quota has no room for or the overcommit
 * policy refuses, or one whose page could not be read back from swap, is
 * SIGBUS: every error but ENOMEM, as vmf_error turns them (linux/mm.h). Returns
 * 0 with a reference in `phys`, 1 the same when the page was read from swap,
 * which counts the fault as major, ENXIO for a SIGBUS, or ENOMEM when no
 * memory can be had, for which the fault waits. The read from swap sleeps. It
 * takes no lock but the table's, which keeps out a truncation
 * (`shmem_get_page`). */
static int filemap_share(struct vm_file *f, uint32_t pgoff, uintptr_t *phys, uint32_t prot)
{
    struct filemap *m = (struct filemap *)f;
    int rc;

    (void)prot; /* how a file in memory is read changes nothing */
    rc = shmem_get_page(m->sh, pgoff, m->sh != &m->own, phys);
    if (rc >= 0) {
        return rc;
    }
    return rc == -ENOMEM ? -ENOMEM : -ENXIO;
}

/**
 * Lend the pages `first` to `first + count - 1` of a file in memory, or of
 * shared anonymous memory, that have a frame, as `filemap_around_disk` lends
 * a disk file's, so that a read maps up to sixteen a fault: Linux's
 * shmem_vm_ops has filemap_map_pages for its map_pages (mm/shmem.c). A page
 * past the file's end, in swap or never written is left to its own fault.
 * `hits` says nothing here. Returns the pages lent.
 */
static uint32_t filemap_around(struct vm_file *f, uint32_t first, uint32_t count, uintptr_t *phys,
                               int hits)
{
    const struct filemap *m = (const struct filemap *)f;
    uint32_t have = shmem_lend_run(m->sh, first, count, m->sh != &m->own, phys);
    uint32_t lent = 0;

    (void)hits;
    for (; have; have &= have - 1u) {
        lent++;
    }
    return lent;
}

/** The index in `dshares` of the bucket of inode number `ino`. */
static uint32_t dshare_index(uint64_t ino)
{
    return (uint32_t)(ino ^ (ino >> 32)) % DSHARE_BUCKETS;
}

/** The first word of the name of a page of the disk file of `m` in the refault
 * history (`lru_remember`), the page's number being the second: the file
 * system and the inode number by which the file page cache knows it
 * (`filecache_refault`), so that it outlives the record, as Linux's
 * shadow entries live in the file's own pages. */
static uint32_t dshare_key(const struct filemap *m)
{
    const struct open_file *real = m->real->ofd;

    return lru_file_key(vfs_mount_base(real->vmnt), real->ino);
}

/** The bucket of `dshares` that holds the file of inode number `ino`. */
static struct dshare **dshare_bucket(uint64_t ino)
{
    return &dshares[dshare_index(ino)];
}

/** The record of the file `ino` of the base mount `base`, or NULL when it has
 * none. Under `dshare_lock`. */
static struct dshare *dshare_find(const struct vfs_mount *base, uint64_t ino)
{
    struct dshare *ds;

    for (ds = *dshare_bucket(ino); ds && !(ds->mnt == base && ds->ino == ino); ds = ds->next) {
    }
    return ds;
}

/** The record of the file `ino` of `mnt`, kept in memory until the caller's
 * `dshare_unref`, or NULL when nothing has mapped the file. The record may
 * leave its bucket meanwhile, and its pages are then the file's no longer:
 * a caller that reads or changes them holds the file's lock from before this
 * call, which keeps a write of the file out. */
static struct dshare *dshare_get(const struct vfs_mount *mnt, uint64_t ino)
{
    struct dshare *ds;
    uint32_t flags;

    if (dshare_count == 0) {
        return NULL;
    }
    mnt = vfs_mount_base(mnt);
    flags = spin_lock_irqsave(&dshare_lock);
    ds = dshare_find(mnt, ino);
    if (ds) {
        ds->refs++;
    }
    spin_unlock_irqrestore(&dshare_lock, flags);
    return ds;
}

/** Take `ds`, which is in its bucket, out of it. Under `dshare_lock`. */
static void dshare_unlink(struct dshare *ds)
{
    struct dshare **link = dshare_bucket(ds->ino);

    while (*link && *link != ds) {
        link = &(*link)->next;
    }
    if (*link) {
        *link = ds->next;
        dshare_count--;
        if (ds->stores) {
            dshare_stores_in[dshare_index(ds->ino)]--;
        }
    }
}

/** Whether `m` is a shared mapping of a disk file through a description
 * open for writing, one of its record's `writers` until its release. */
static int filemap_writes(const struct filemap *m)
{
    return m->ds && m->shared && (m->entry.flags & FD_FLAG_WRITE);
}

/** The place in the tree of the leaf with the first page from `*i` on that a
 * leaf of `ds` has a bit for, to which `*i` moves, or NULL for none. What no
 * node covers is passed whole. Under `bits`. */
static void **dshare_leaf_from(struct dshare *ds, uint32_t *i)
{
    uint32_t leaf = *i / DSHARE_LEAF, level;
    void **at;

    while (leaf >> (ds->levels * DSHARE_NODE_BITS) == 0) {
        at = &ds->stored;
        level = ds->levels;
        while (*at && level != 0) {
            level--;
            at = &((void **)*at)[(leaf >> (level * DSHARE_NODE_BITS)) % DSHARE_NODE];
        }
        if (*at) {
            if (leaf != *i / DSHARE_LEAF) {
                *i = leaf * DSHARE_LEAF;
            }
            return at;
        }
        leaf = ((leaf >> (level * DSHARE_NODE_BITS)) + 1u) << (level * DSHARE_NODE_BITS);
    }
    return NULL;
}

/** The leaf of `ds` with the bit of page `i`, or NULL for none. Under
 * `bits`. */
static uint32_t *dshare_leaf(struct dshare *ds, uint32_t i)
{
    uint32_t at = i;
    void **leaf = dshare_leaf_from(ds, &at);

    return leaf && at == i ? *leaf : NULL;
}

/** The bit of page `i` of `ds` in the half of its leaf that begins with word
 * `half`, 0 or DSHARE_WORDS (`stored`). Takes `bits`; the caller holds the
 * file's lock for an answer that lasts. */
static int dshare_bit(struct dshare *ds, uint32_t i, uint32_t half)
{
    const uint32_t *words;
    uint32_t flags;
    int set;

    flags = spin_lock_irqsave(&ds->bits);
    words = dshare_leaf(ds, i);
    set = words && (words[half + i % DSHARE_LEAF / 32u] >> (i % 32u) & 1u);
    spin_unlock_irqrestore(&ds->bits, flags);
    return set;
}

/** Whether page `i` of `ds` may hold a store of a shared mapping, as
 * `dshare_bit` says. */
static int dshare_stored(struct dshare *ds, uint32_t i)
{
    return dshare_bit(ds, i, 0);
}

/** The dirty pages of `ds` (`ndirty`) now. Takes `bits`. */
static uint32_t dshare_dirty(struct dshare *ds)
{
    uint32_t n, flags;

    flags = spin_lock_irqsave(&ds->bits);
    n = ds->ndirty;
    spin_unlock_irqrestore(&ds->bits, flags);
    return n;
}

/** Set the dirty bit of page `i` of `ds` in `words`, its leaf, and count it
 * when it was clear. Under `bits`. */
static void dshare_set_locked(struct dshare *ds, uint32_t *words, uint32_t i)
{
    uint32_t *w = &words[i % DSHARE_LEAF / 32u];

    if (!(*w & (1u << (i % 32u)))) {
        *w |= 1u << (i % 32u);
        ds->ndirty++;
    }
}

/** Put the zeroed block `*spare` at `*at`, an empty place of the tree, and take
 * it from the caller: 1, or 0 when there is none. Under `bits`. */
static int dshare_plant(void **at, void **spare)
{
    *at = *spare;
    *spare = NULL;
    return *at != NULL;
}

/** The leaf of `ds` with the bit of page `i`, made with the nodes on the way
 * to it, or NULL when one of them needs a block and `*spare`, which the first
 * takes, is NULL or gone. What was made until then stays. Under `bits`. */
static uint32_t *dshare_grow(struct dshare *ds, uint32_t i, void **spare)
{
    uint32_t leaf = i / DSHARE_LEAF, level;
    void **at, *top;

    while (leaf >> (ds->levels * DSHARE_NODE_BITS) != 0) {
        if (ds->stored) {
            if (!dshare_plant(&top, spare)) {
                return NULL;
            }
            ((void **)top)[0] = ds->stored;
            ds->stored = top;
        }
        ds->levels++;
    }
    at = &ds->stored;
    level = ds->levels;
    while ((*at || dshare_plant(at, spare)) && level != 0) {
        level--;
        at = &((void **)*at)[(leaf >> (level * DSHARE_NODE_BITS)) % DSHARE_NODE];
    }
    return *at;
}

/**
 * Mark page `i` of `ds` as one a shared mapping may store into, making the
 * leaf and the nodes over it as needed. 0, or -ENOMEM with no page marked.
 *
 * Any number of callers run at once: write faults share the file's lock and a
 * pin's release takes none (`filemap_pin_dirty`). So each block is allocated
 * with no lock held, and the way to the leaf is walked again with it: another
 * mark may have made that part meanwhile. This does not sleep, since the heap
 * does not.
 */
static int dshare_mark(struct dshare *ds, uint32_t i)
{
    uint32_t *words, flags;
    void *spare = NULL;

    for (;;) {
        flags = spin_lock_irqsave(&ds->bits);
        words = dshare_grow(ds, i, &spare);
        if (words) {
            dshare_set_locked(ds, words, i);
        }
        spin_unlock_irqrestore(&ds->bits, flags);
        if (words) {
            kfree(spare);
            return 0;
        }
        spare = kzalloc(DSHARE_NODE_BYTES);
        if (!spare) {
            return -ENOMEM;
        }
    }
}

/** The bits set in `w`. */
static uint32_t dshare_bits(uint32_t w)
{
    uint32_t n = 0;

    for (; w != 0; w &= w - 1u) {
        n++;
    }
    return n;
}

/** Clear the dirty bit of page `i` of `ds`, if it is set, and that of a page
 * owed to a pass with it, before a write of the page. Takes `bits`, under the
 * file's lock. */
static void dshare_clear(struct dshare *ds, uint32_t i)
{
    uint32_t *words, *w, flags;

    flags = spin_lock_irqsave(&ds->bits);
    words = dshare_leaf(ds, i);
    w = words ? &words[i % DSHARE_LEAF / 32u] : NULL;
    if (w && (*w & (1u << (i % 32u)))) {
        *w &= ~(1u << (i % 32u));
        w[DSHARE_WORDS] &= ~(1u << (i % 32u));
        ds->ndirty--;
    }
    spin_unlock_irqrestore(&ds->bits, flags);
}

/** Clear the bits of the leaf at `*at` from that of page `first` on, and take
 * them off `ndirty`: their count. A leaf whose first page `first` is leaves
 * the tree, in `*gone`, for the caller to free once `bits` is let go. Under
 * `bits`. */
static uint32_t dshare_cut_locked(struct dshare *ds, void **at, uint32_t first, uint32_t **gone)
{
    uint32_t *words = *at, w = first % DSHARE_LEAF / 32u, keep, n = 0;

    keep = (1u << (first % 32u)) - 1u;
    for (; w < DSHARE_WORDS; w++) {
        n += dshare_bits(words[w] & ~keep);
        words[w] &= keep;
        words[DSHARE_WORDS + w] &= keep;
        keep = 0;
    }
    ds->ndirty -= n;
    if (first % DSHARE_LEAF == 0) {
        *gone = words;
        *at = NULL;
    }
    return n;
}

/** Clear the marks of `ds` (`stored`) from page `first` on, the pages a
 * truncation freed, so that a page read again after the file grows back is
 * clean, and take them off `ndirty`. Takes `bits` for one leaf at a time
 * and frees a leaf it empties whole after letting it go. Returns the bits
 * cleared. Under the file's lock, or with no name, mapping or pass of the
 * file left (`filemap_evict_unlinked`). */
static uint32_t dshare_unmark_from(struct dshare *ds, uint32_t first)
{
    uint32_t i = first, cleared = 0, flags, *gone;
    void **at;

    do {
        gone = NULL;
        flags = spin_lock_irqsave(&ds->bits);
        at = dshare_leaf_from(ds, &i);
        if (at) {
            cleared += dshare_cut_locked(ds, at, i, &gone);
        }
        spin_unlock_irqrestore(&ds->bits, flags);
        kfree(gone);
        i = (i / DSHARE_LEAF + 1u) * DSHARE_LEAF; /* 0 past the last leaf of all */
    } while (at && i != 0);
    return cleared;
}

/** Free the node or, at `level` 0, the leaf `node` of the marks of a record
 * that nothing reaches any more, with all below it; NULL is none. It calls
 * itself once for each level, of which there are at most five. */
static void dshare_marks_free(void *node, uint32_t level)
{
    uint32_t k;

    for (k = 0; node && level != 0 && k < DSHARE_NODE; k++) {
        dshare_marks_free(((void **)node)[k], level - 1u);
    }
    kfree(node);
}

/** Let go of a hold of `ds` in memory (`refs`), and with the last free the
 * record, its pages, its marks and its write-back list of spaces. Does not
 * sleep. */
static void dshare_unref(struct dshare *ds)
{
    uint32_t flags, left;

    flags = spin_lock_irqsave(&dshare_lock);
    left = --ds->refs;
    spin_unlock_irqrestore(&dshare_lock, flags);
    if (left != 0) {
        return;
    }
    paging_spaces_free(&ds->spaces);
    shmem_free(&ds->sh);
    dshare_marks_free(ds->stored, ds->levels);
    kfree(ds);
}

/** Let go of a hold of `ds` in `users`, a mapping's or its writer's
 * (`wr_handle`), and with the last take the record out of its bucket. A page
 * is dirty only while a writable mapping or the writer lives, so none is
 * then, as Linux frees no dirty folio (mm/vmscan.c:761, mm/truncate.c:293).
 * The caller lets go of the file's node only after. Does not sleep. */
static void dshare_put(struct dshare *ds)
{
    uint32_t flags = spin_lock_irqsave(&dshare_lock);
    int gone = --ds->users == 0;

    if (gone) {
        dshare_unlink(ds);
    }
    spin_unlock_irqrestore(&dshare_lock, flags);
    if (gone) {
        dshare_unref(ds);
    }
}

/**
 * Give `ds` a writer of its own (`wr_handle`) when it has none: the node of
 * the file `e` is open on, held, and a handle opened on it through the base
 * mount, with a hold of `users` that the writer keeps. The caller's mapping
 * counts in `writers`, so the writer stays from here on. 0, or the open's
 * error, with nothing changed. This may sleep.
 */
static int dshare_take_writer(struct dshare *ds, const fd_entry_t *e)
{
    struct vfs_ref file;
    void *handle;
    uint32_t flags;
    int rc, had;

    flags = spin_lock_irqsave(&dshare_lock);
    had = ds->wr_handle != NULL;
    spin_unlock_irqrestore(&dshare_lock, flags);
    if (had) {
        return 0;
    }
    file.mnt = ds->mnt;
    file.node = e->ofd->vnode;
    vfs_ref_hold(&file);
    rc = vfs_open_node(ds->mnt, file.node, 2 /* O_RDWR */, &handle);
    if (rc != 0) {
        vfs_ref_put(&file);
        return rc;
    }
    flags = spin_lock_irqsave(&dshare_lock);
    had = ds->wr_handle != NULL; /* another may have given it one meanwhile */
    if (!had) {
        ds->wr_node = file.node;
        ds->wr_handle = handle;
        ds->users++;
    }
    spin_unlock_irqrestore(&dshare_lock, flags);
    if (had) {
        vfs_release(ds->mnt, handle);
        vfs_ref_put(&file);
    }
    return 0;
}

/** Take the writer of `ds`, which it has, off the record into `*file`, for
 * `dshare_let_writer`: the handle is the answer. No pass can begin through
 * it from here on. Under `dshare_lock`. */
static void *dshare_take_off(struct dshare *ds, struct vfs_ref *file)
{
    void *handle = ds->wr_handle;

    file->mnt = ds->mnt;
    file->node = ds->wr_node;
    ds->wr_handle = NULL;
    ds->wr_node = NULL;
    return handle;
}

/** Let go of the writer `dshare_take_off` took off `ds`, and of its hold of
 * the record: the handle released and the node put, as a description's
 * close does without the mount's put (`vfs_desc_close`). The caller keeps
 * `ds` in memory, and its base mount. This may sleep, in the handle's
 * release. */
static void dshare_let_writer(struct dshare *ds, void *handle, struct vfs_ref *file)
{
    vfs_release(file->mnt, handle);
    dshare_put(ds);
    vfs_ref_put(file);
}

/** Let `ds` go of its writer (`wr_handle`) once no page is dirty, no
 * writable mapping lives and no pass writes through it, when it has one
 * (`dshare_let_writer`). */
static void dshare_settle(struct dshare *ds)
{
    struct vfs_ref file;
    void *handle = NULL;
    uint32_t flags;

    flags = spin_lock_irqsave(&dshare_lock);
    if (ds->wr_handle && ds->writers == 0 && ds->passes == 0 && dshare_dirty(ds) == 0) {
        handle = dshare_take_off(ds, &file);
    }
    spin_unlock_irqrestore(&dshare_lock, flags);
    if (handle) {
        dshare_let_writer(ds, handle, &file);
    }
}

/** Clear every dirty bit of `ds`, whose pages cannot be written any more:
 * its device has gone, or its base mount is being unmounted. Lost stores are
 * recorded as EIO for each description's fsync and syncfs (`vfs_wb_err_set`).
 * As Linux leaves a page clean after its write-back fails
 * (fs/buffer.c:1959-1996) and evicts a file system's pages at its last
 * unmount (fs/super.c:466-471), the stores are then lost, and the record can
 * go with its last mapping. The record has its writer, whose node names the
 * file, and keeps it for the call: a pass runs, or its pages are dirty and
 * nothing else can clean them. */
static void dshare_drop(struct dshare *ds)
{
    struct vfs_ref file;
    uint32_t lost;

    file.mnt = ds->mnt;
    file.node = ds->wr_node;
    vfs_node_lock(&file);
    lost = dshare_unmark_from(ds, 0);
    vfs_node_unlock(&file);
    if (lost != 0) {
        vfs_wb_err_set(ds->mnt, -EIO);
        klog(KLOG_WARN, "mm", "shared mapping: inode %u on %s: %u dirty pages lost",
             (unsigned)ds->ino, ds->mnt->covered_path, (unsigned)lost);
    }
}

/**
 * Write `len` bytes of frame `phys` at `at` through the writer of `ds`
 * (`wr_handle`), under the file's lock, which the type's write takes again,
 * as its holder may. They go by way of `whole`, a page of the caller's: a block
 * that is written whole is not read first, and one written in parts is, once
 * the buffer cache lacks it, which cost a read for each page. Without that
 * page (NULL) a small stack buffer does, so that no write-back fails for want
 * of one. Neither keeps a mapping of the frame across a sleep, which `kmap_cpu`
 * could not keep, or takes a slot of `kmap_temp`'s pools, none of which may be
 * free. A write that ends short goes on from there, for the error that ended
 * it. 0 or the first write error.
 */
static int dshare_write_bytes(struct dshare *ds, uintptr_t phys, uint32_t len, uint64_t at,
                              uint8_t *whole)
{
    uint8_t small[1024];
    uint8_t *buf = whole ? whole : small;
    uint32_t room = whole ? PAGE_SIZE : (uint32_t)sizeof(small), done = 0, flags;

    while (done < len) {
        uint32_t take = len - done < room ? len - done : room;
        uint8_t *page = kmap_cpu(phys, &flags);
        int32_t n;

        k_memcpy(buf, page + done, take);
        kunmap_cpu(page, flags);
        n = vfs_write(ds->mnt, ds->wr_handle, buf, take, at + done);
        if (n <= 0) {
            return n < 0 ? n : -EIO;
        }
        done += (uint32_t)n;
    }
    return 0;
}

/** Set the dirty bit of page `i` of `ds` again, after a failed write of
 * the page or one a device may have stored into, in the leaf that held it,
 * which the file's lock has kept; a pin's release may have set it
 * meanwhile. With `owed`, after the failure, the page is owed again as well,
 * since a pass that runs beside the caller's may have marked it and must not
 * pass over it. Takes `bits`, under the file's lock. */
static void dshare_set(struct dshare *ds, uint32_t i, int owed)
{
    uint32_t *words, flags;

    flags = spin_lock_irqsave(&ds->bits);
    words = dshare_leaf(ds, i);
    if (words) {
        dshare_set_locked(ds, words, i);
        words[DSHARE_WORDS + i % DSHARE_LEAF / 32u] |= (owed ? 1u : 0u) << (i % 32u);
    }
    spin_unlock_irqrestore(&ds->bits, flags);
}

/** Mark the pages of `ds` from `first` up to `end`, or to the end of its word,
 * that are dirty now as owed to the pass that begins (`stored`). A store before
 * the call has set its page's dirty bit by now. Takes `bits` for one leaf at a
 * time. */
static void dshare_owe(struct dshare *ds, uint32_t first, uint32_t end)
{
    uint32_t i = first, w, flags, *words;
    void **at;

    do {
        flags = spin_lock_irqsave(&ds->bits);
        at = dshare_leaf_from(ds, &i);
        words = at ? *at : NULL;
        for (w = i % DSHARE_LEAF / 32u; words && w < DSHARE_WORDS && i < end; w++) {
            words[DSHARE_WORDS + w] |= words[w];
            /* No page comes after the word of the last a 32-bit index names. */
            i = (i | 31u) == 0xFFFFFFFFu ? end : (i | 31u) + 1u;
        }
        spin_unlock_irqrestore(&ds->bits, flags);
    } while (words && i < end);
}

/** Mark each read of a page of `ds` with a byte from `from` up to `end` that a
 * fault makes now with the file's lock let go (`reads`) as void, before or
 * after a change of those bytes and in the same hold of the file's lock, which
 * the caller has alone: the page is in no table where the change could reach
 * it, so the fault reads it again (`disk_page_fetch`). A write-back's writes
 * are such changes too. While the first read goes on, another fault that reads
 * the same page may bring it, its program store into it, and reclaim take it
 * once it is written. The first read's bytes, older than the store, would then
 * join the table, and the next write-back would put them over it.
 */
static void disk_reads_void(struct dshare *ds, uint64_t from, uint64_t end)
{
    struct disk_read *r;
    uint64_t at;
    uint32_t i;

    for (r = ds->reads; r; r = r->next) {
        for (i = 0; i < r->count; i++) {
            at = ((uint64_t)r->pgoff + i) * PAGE_SIZE;
            if (at < end && from < at + PAGE_SIZE) {
                r->changed |= 1u << i;
            }
        }
    }
}

/** The first page of `ds` from `i` up to `end` that is owed to a pass
 * (`stored`), or `end` for none, passing what has no leaf and a clear word
 * whole. Takes `bits` for each word it reads, under the file's lock. */
static uint32_t dshare_next(struct dshare *ds, uint32_t i, uint32_t end)
{
    uint32_t w, skip, flags;
    void **at;

    while (i < end) {
        flags = spin_lock_irqsave(&ds->bits);
        at = dshare_leaf_from(ds, &i);
        w = at ? ((const uint32_t *)*at)[DSHARE_WORDS + i % DSHARE_LEAF / 32u] >> (i % 32u) : 0u;
        spin_unlock_irqrestore(&ds->bits, flags);
        if (w != 0) {
            for (; !(w & 1u); w >>= 1) {
                i++;
            }
            return i < end ? i : end;
        }
        skip = (i | 31u) + 1u;
        if (!at || skip <= i) {
            return end; /* past the last page a 32-bit index names */
        }
        i = skip;
    }
    return end;
}

static int filemap_share_disk(struct vm_file *f, uint32_t pgoff, uintptr_t *phys, uint32_t prot);

/** The frame of page `pgoff` of `sh`, a disk file's pages, with a reference for
 * the caller, which keeps reclaim from the page (`disk_may_take`), or 0 when it
 * is not in memory. */
static uintptr_t disk_page_get(struct shmem *sh, uint32_t pgoff)
{
    uintptr_t phys;

    (void)shmem_lend_run(sh, pgoff, 1, 0, &phys);
    return phys;
}

/** Write page `i` of `ds` back, up to the file's `size`, for
 * `dshare_write_word`, which has taken write access from its entries and holds
 * the file's lock: 1 when it was written, 0 when it had nothing to write, or
 * the write's error.
 *
 * The page's bit is cleared before its bytes are copied, and the reference on
 * its frame is taken before that. Reclaim would else find a page that is clean
 * by its bit while the file still lacks its stores, and the next fault, or this
 * write once it has failed, would look for them in vain; a fault that comes
 * meanwhile finds the page, or waits for the file's lock.
 *
 * A page whose write fails has its bit set again, for a later pass. A page a
 * device holds (`frame_pinned`) when its copy begins or after its write keeps
 * its bit, so that every pass writes it again until the pin goes, since the
 * device stores into the frame with no fault; a pin that goes while the page is
 * written sets the bit as it goes (`filemap_pin_dirty`), as Linux cleans such a
 * folio and has the pin's holder dirty it once more as it lets go
 * (unpin_user_pages_dirty_lock, mm/gup.c:285-325), so the device's last stores
 * reach a later pass. No new write pin can come during the write: the walk left
 * the page read-only, and the pin's fault waits in `mkwrite` for the file's
 * lock. Linux refuses a long-term write pin of such a mapping outright
 * (writable_file_mapping_allowed, mm/gup.c:1225-1260), as `pin_user` does.
 *
 * A bit on a page past the end or not in memory has nothing to write and is
 * cleared. A partial page's tail is zeroed before writing, as Linux's
 * mpage_writepage zeros bytes beyond EOF, and the page goes by way of `whole`,
 * the pass's page of memory, or NULL (`dshare_write_bytes`).
 */
static int dshare_write_page(struct dshare *ds, uint32_t i, uint64_t size, uint8_t *whole)
{
    uintptr_t phys = disk_page_get(&ds->sh, i);
    uint64_t at = (uint64_t)i * PAGE_SIZE;
    uint32_t len, flags;
    uint8_t *page;
    int rc, pinned;

    dshare_clear(ds, i);
    if (!phys) {
        return 0;
    }
    if (at >= size) {
        free_frame(phys);
        return 0;
    }
    len = size - at < PAGE_SIZE ? (uint32_t)(size - at) : PAGE_SIZE;
    page = kmap_cpu(phys, &flags);
    k_memset(page + len, 0, PAGE_SIZE - len);
    kunmap_cpu(page, flags);
    pinned = frame_pinned(phys);
    disk_reads_void(ds, at, at + len);
    rc = dshare_write_bytes(ds, phys, len, at, whole);
    if (rc != 0 || pinned || frame_pinned(phys)) {
        dshare_set(ds, i, rc != 0);
    }
    free_frame(phys);
    return rc != 0 ? rc : 1;
}

/** Write back through the writer of `ds` (`wr_handle`) the pages of `ds` owed
 * to a pass in the word of `stored` that holds the first of them from `from` up
 * to `end` (`dshare_next`), cleaning them for the write as Linux's
 * folio_clear_dirty_for_io does (mm/page-writeback.c:2987-3040). Under the
 * file's lock (`vfs_node_lock`), which `mkwrite` shares to mark a page, every
 * entry that maps one of the pages in a space on the record's write-back list
 * loses its write access first (`paging_wrprotect_spaces`), as folio_mkclean
 * takes it through the file's tree of regions (mm/rmap.c:1014-1118), and then
 * each page's bit is cleared and the page written (`dshare_write_page`): a
 * store after the walk faults, waits for the lock and marks the page again, for
 * the next pass, so that no store reaches a page after its bit is cleared
 * without setting it again. Only a space on the list can hold a writable entry
 * of the file, since a store's fault joins it before its mark. A walk per word
 * and not per page keeps a pass over a large file to one walk of those spaces
 * for each 32 pages.
 *
 * The lock is held from before the file's size is read to the end of the
 * last write, so a truncation, which takes it too, runs wholly before or
 * after: no write reaches past the size it leaves, and no page written is one
 * that a truncation has freed. A page whose bit is clear is not written,
 * as Linux's write-back passes a clean folio by (`write_cache_pages`,
 * mm/page-writeback.c): it equals the file, and writing a page read from a
 * hole would allocate the hole's blocks. A file a loop device stands on is not
 * written, as write(2) does not write it. `*next` is set to the page
 * after that word, or to `end` when no page is owed. Returns the pages
 * written, or the first failure,
 * -EBUSY for a loop device's file or the write's error, with the pages
 * after it still written. A failure other than -ENOMEM takes precedence
 * over -ENOMEM, so a refusal of memory cannot hide a failed write.
 */
static int dshare_write_word(struct dshare *ds, uint32_t from, uint32_t end, uint32_t *next,
                             uint8_t *whole)
{
    struct vfs_mount *mnt = ds->mnt;
    struct vfs_ref file;
    struct vfs_stat st;
    uint32_t word = 0, lo, hi, i;
    int rc = 0, wrote = 0, got;

    file.mnt = mnt;
    file.node = ds->wr_node;
    vfs_node_lock(&file);
    lo = dshare_next(ds, from, end);
    hi = (lo | 31u) + 1u;
    if (hi > end || hi <= lo) {
        hi = end;
    }
    *next = hi;
    for (i = lo; i < hi; i++) {
        word |= (uint32_t)dshare_bit(ds, i, DSHARE_WORDS) << (i - lo);
    }
    if (word == 0) {
        rc = 0;
    } else if (loop_backs(mnt, ds->wr_node)) {
        rc = -EBUSY;
    } else if (vfs_getattr(mnt, ds->wr_node, &st) != 0) {
        rc = -EIO;
    } else {
        paging_wrprotect_spaces(&ds->spaces, lo, hi);
        for (i = lo; i < hi; i++) {
            got = word >> (i - lo) & 1u ? dshare_write_page(ds, i, st.size, whole) : 0;
            if (got > 0) {
                wrote++;
            } else if (got < 0 && (rc == 0 || rc == -ENOMEM)) {
                rc = got;
            }
        }
    }
    vfs_node_unlock(&file);
    return rc != 0 ? rc : wrote;
}

/** The one write-back pass over the pages of a disk file's record, which a
 * release, msync, fsync, sync(2), the flusher and the unmount of its base all
 * run: each page of `ds` from page `first` up to page `end` that is dirty when
 * the pass begins (`dshare_owe`), and not one that a store reaches later,
 * written through the record's writer (`wr_handle`), a word of `stored` at a
 * time (`dshare_write_word`), which takes write access from the pages' entries
 * and clears their bits before it writes them, whether or not a writable
 * mapping lives. `passes` keeps the writer while the pass sleeps, and the pass
 * holds the file, as Linux's write-back holds the inode (`I_SYNC`, which evict
 * waits for, fs/inode.c:800): the last put of a removed file that comes
 * meanwhile leaves its pages alone (`filemap_evict_unlinked`), and the pass's
 * own is then the last. A page whose write fails keeps its bit for a later
 * pass, as Rach2 retries a failed write where Linux drops the folio's dirty bit
 * (fs/buffer.c:1959-1996). A refusal of memory leaves the page dirty and
 * records no error; a later pass that writes it can succeed. The first other
 * failure takes precedence and is recorded in the file's own error sequence and
 * for syncfs (`vfs_ino_err_set`), which each description of the file reports
 * once through its next fsync, fdatasync or MS_SYNC whatever later passes do,
 * as Linux's inode keeps it in its mapping's `wb_err` (mm/filemap.c:726). What
 * was written may have been dirty since `clean`, which the file's mount keeps
 * for the flusher (`vfs_writeback_aged`), and a write of every page that
 * succeeds moves `clean` to its own start. A failed pass with no writable
 * mapping left drops the dirty bits (`dshare_drop`) when the device has gone.
 * Returns 0, also when the record has no writer, which leaves no page dirty, or
 * the first failure. The caller keeps `ds` in memory and its base mount. It may
 * hold this file's lock, as fallocate does, and those of the directories of a
 * rename, which come before it, but no other file's. The pass gives way between
 * words (`sched_service_point`). It allocates a page to write by and the record
 * of a failure, and goes on without either (`dshare_write_bytes`,
 * `vfs_ino_err_set`).
 *
 * The write-back of the cache that a file system asks of a writer past the
 * dirty limit is put off to between two words (`writeback_put_off`), since it
 * writes the whole device and would keep the file's lock, and the faults that
 * bring its pages in, all that time.
 */
static int dshare_pass(struct dshare *ds, uint32_t first, uint32_t end)
{
    uint64_t start = tick_count(), clean;
    struct vfs_ref file;
    uint32_t i, next, flags;
    uint8_t *whole;
    int rc = 0, wrote = 0, alone, have;

    flags = spin_lock_irqsave(&dshare_lock);
    have = ds->wr_handle != NULL;
    file.mnt = ds->mnt;
    file.node = ds->wr_node;
    ds->passes += have != 0;
    spin_unlock_irqrestore(&dshare_lock, flags);
    if (!have) {
        return 0;
    }
    vfs_ref_hold(&file);
    whole = dshare_dirty(ds) != 0 ? kalloc_pages_try(1, NULL) : NULL;
    end = end < ds->sh.npages ? end : ds->sh.npages;
    dshare_owe(ds, first, end);
    for (i = first; i < end; i = next) {
        int word_rc;

        writeback_put_off(1);
        word_rc = dshare_write_word(ds, i, end, &next, whole);
        writeback_put_off(-1);
        if (word_rc > 0) {
            wrote = 1;
        } else if (word_rc != 0 && (rc == 0 || rc == -ENOMEM)) {
            rc = word_rc;
        }
        sched_service_point();
    }
    if (whole) {
        kfree_pages(whole, 1);
    }
    flags = spin_lock_irqsave(&dshare_lock);
    clean = ds->clean;
    if (rc == 0 && first == 0 && end >= ds->sh.npages && start > clean) {
        ds->clean = start;
    }
    alone = ds->writers == 0;
    spin_unlock_irqrestore(&dshare_lock, flags);
    if (wrote) {
        vfs_writeback_aged(ds->mnt, clean);
    }
    if (rc != 0 && rc != -ENOMEM) {
        vfs_node_err_set(ds->mnt, file.node, ds->ino, rc);
    }
    if (rc != 0 && alone && vfs_mount_gone(ds->mnt)) {
        dshare_drop(ds);
    }
    flags = spin_lock_irqsave(&dshare_lock);
    ds->passes--;
    spin_unlock_irqrestore(&dshare_lock, flags);
    vfs_ref_put(&file);
    return rc;
}

/**
 * Write the dirty pages of `ds` from `first` up to `end` back in the one
 * pass (`dshare_pass`), and with `own`, the mapping an msync was given, and
 * `flush`, for MS_SYNC, run the file system's fsync after them through
 * `own`'s description, whose cursor into the write-back errors moves, as
 * Linux's msync syncs the region's own file (mm/msync.c:87). A reference to
 * that description is taken before the pass sleeps, and the page range is
 * bounded before it, so later mappings and faults cannot extend the call.
 * The pass needs no release to end first: the stores of a mapping whose
 * release has not begun, or is writing, are in its pages' bits, which the
 * pass writes, and a store after the pass's walk marks its page again. Then
 * the record lets its writer go once no page is dirty and no writer lives
 * (`dshare_settle`).
 *
 * A failed page write is the answer, with or without `flush`, and is
 * recorded in the file's own error sequence (`dshare_pass`) unless it is
 * -ENOMEM, so `own`'s
 * cursor into the file system's errors does not move for it. With `flush`,
 * `own`'s description reports a failure recorded in the file's sequence
 * since it last looked (`vfs_ino_err_check`) when nothing else failed, as
 * Linux's fsync of the region's file checks and advances the file's cursor;
 * its cursor moves past this pass's failure too, since the answer reports
 * it, so that the description is not told it twice. The caller keeps `ds` in
 * memory and its base mount. Returns 0 or the first failure.
 */
static int dshare_sync(struct dshare *ds, uint32_t first, uint32_t end, struct filemap *own,
                       int flush)
{
    struct open_file *mine = NULL;
    int rc, wrote;

    end = end < ds->sh.npages ? end : ds->sh.npages;
    if (own && own->entry.ofd && own->entry.ofd->vmnt) {
        mine = own->entry.ofd;
        fd_ofd_ref(mine);
    }
    wrote = dshare_pass(ds, first, end);
    rc = wrote;
    if (mine && flush && wrote == 0) {
        rc = vfs_fsync(mine->vmnt, mine->fhandle, &mine->wb_seen);
    }
    if (mine && (flush || wrote != 0)) {
        int kept = vfs_node_err_check(mine->vmnt, mine->vnode, mine->ino, &mine->ino_seen);

        rc = vfs_sync_told(rc, kept);
    }
    dshare_settle(ds);
    if (mine) {
        fd_ofd_unref(mine);
    }
    return rc;
}

/** Add the frame `phys`, with the reference it was read or lent with, to
 * the pages in memory of the disk file of `m` as page `pgoff`, under the
 * file's lock, which the caller shares or holds. A page that reclaim
 * evicted from the table counts as a refault (`lru_refault`), whether the
 * file cache still had it or the file was read. Returns the frame with a
 * mapping reference, or 0 when the table had no memory to reach the page. */
static uintptr_t disk_adopt(struct filemap *m, uint32_t pgoff, uintptr_t phys)
{
    if (!shmem_resident(m->sh, pgoff)) {
        lru_refault(dshare_key(m), pgoff, phys);
    }
    return shmem_adopt(m->sh, pgoff, phys);
}

/** `disk_adopt` of each frame `phys[i]` that bit i of `which` names, lent by
 * the file cache with a mapping's reference beside the file's, as page
 * `first + i` of the disk file of `m`, which has none of these pages, in one
 * step for all of them, since a fault adopts a window of pages
 * (`filemap_around_disk`) and a program's start makes thousands of such
 * faults. Returns the pages the file has now, a bit each, with `phys[i]` 0
 * for one the table could not reach. */
static uint32_t disk_adopt_run(struct filemap *m, uint32_t first, uint32_t which, uintptr_t *phys)
{
    lru_refault_run(dshare_key(m), first, which, phys);
    return shmem_adopt_run(m->sh, first, which, phys);
}

/* The pages a fault reads into frames of its own at most, its page among them,
 * from half of them before it (`disk_run_fetch`): the default readahead window
 * of 128 KiB (VM_READAHEAD_PAGES, include/linux/pagemap.h:1375). The window it
 * has the cache read is as long or longer (`filecache_window_pages`). Both are
 * read only while the file's misses stay at most MMAP_LOTSAMISS
 * (do_sync_mmap_readahead, mm/filemap.c:3092, 3187-3203). */
#define DISK_AROUND      32u
#define DISK_LOTS_MISSED 100u
#define DISK_MISSES_MOST (DISK_LOTS_MISSED * 10u)

/** Whether a region of protection `prot` is read at random, MADV_RANDOM's word,
 * so that a fault of it reads its page alone and says nothing of the file's
 * misses, as VM_RAND_READ is to do_sync_mmap_readahead and
 * do_async_mmap_readahead (mm/filemap.c). A program's text never is. */
static int disk_random(uint32_t prot)
{
    return (prot & (VM_PROT_RANDREAD | VM_PROT_EXEC)) == VM_PROT_RANDREAD;
}

/** Count faults of the disk file of `m` in its misses: `read` more that read
 * their page, as do_sync_mmap_readahead counts mmap_miss, and `found` pages
 * fewer that were in memory, as do_async_mmap_readahead does (mm/filemap.c).
 * The word is read once and written once, so that of two counts at one moment
 * one may be lost and none takes the word below 0, as Linux's READ_ONCE and
 * WRITE_ONCE have it. */
static void disk_count(struct filemap *m, uint32_t read, uint32_t found)
{
    uint32_t was = m->ds->misses, n = was > found ? was - found : 0;

    n = n + read < DISK_MISSES_MOST ? n + read : DISK_MISSES_MOST;
    if (n != was) {
        m->ds->misses = n;
    }
}

/** Whether the calling thread's fault may share a file's lock and let it go to
 * wait: it may sleep, and its thread holds no lock of a file, which may be this
 * one, and none of a mount's namespace, which another's read of the page may
 * need to end. */
static int disk_lets(void)
{
    return kirq_enabled() && proc_in_syscall() && current_proc->file_locks == 0 &&
           current_proc->ns_locks == 0;
}

/** Take the lock of the disk file of `m` for a fault, shared when `lets`
 * (`disk_lets`), and otherwise alone, since the thread may have it already. */
static void disk_lock(const struct filemap *m, int lets)
{
    if (lets) {
        vfs_node_share(&m->file);
    } else {
        vfs_node_lock(&m->file);
    }
}

/** Give back what `disk_lock` took with the same `lets`. */
static void disk_unlock(const struct filemap *m, int lets)
{
    if (lets) {
        vfs_node_unshare(&m->file);
    } else {
        vfs_node_unlock(&m->file);
    }
}

/** Ask the disk file of `m` its size, into `*size` and for the pages in memory,
 * whose own size (`sh->size`) a page is lent by with no lock of the file. The
 * caller shares the file's lock or holds it, so that no truncation is under
 * way, which would set the size of the pages before this one did. 0 or -EIO. */
static int disk_size(const struct filemap *m, uint64_t *size)
{
    struct vfs_stat st;

    if (vfs_getattr(m->file.mnt, m->file.node, &st) != 0) {
        return -EIO;
    }
    if (shmem_size(m->sh) != st.size) {
        shmem_size_set(m->sh, st.size);
    }
    *size = st.size;
    return 0;
}

/** Find page `pgoff` of the disk file of `m` in memory: the resident page, or
 * the frame the file page cache has of it, which joins the resident pages, as
 * Linux maps the page cache's folio (`filemap_fault`, mm/filemap.c:3326-3370).
 * The resident page comes first, since it alone may hold stores the file lacks;
 * the cache has either the same frame or one read from the file, which the
 * write-back of those stores drops. A page still being read is not found. The
 * caller holds the file's lock or shares it. 0 with a mapping's reference in
 * `*phys`; -EAGAIN for a page not in memory; -ENXIO for one past the file's
 * end; -EIO when the file cannot be asked its size; or -ENOMEM.
 */
static int disk_page_find(struct filemap *m, uint32_t pgoff, uintptr_t *phys)
{
    uint64_t size;

    if (disk_size(m, &size) != 0) {
        return -EIO;
    }
    if ((uint64_t)pgoff * PAGE_SIZE >= size) {
        return -ENXIO;
    }
    *phys = disk_page_get(m->sh, pgoff);
    if (*phys) {
        return 0;
    }
    if (filecache_lend(m->real, pgoff, 1, phys, 1) == 0) {
        return -EAGAIN;
    }
    *phys = disk_adopt(m, pgoff, *phys);
    return *phys ? 0 : -ENOMEM;
}

/** The pages from `start` to the end of the disk file of `m`, at most `most`,
 * as `disk_size` has just read its size. */
static uint32_t disk_left(const struct filemap *m, uint32_t start, uint32_t most)
{
    uint64_t pages = (shmem_size(m->sh) + PAGE_SIZE - 1) / PAGE_SIZE;

    if (start >= pages) {
        return 0;
    }
    return pages - start < most ? (uint32_t)(pages - start) : most;
}

/** The first page of the disk file of `m` from page `from` to before page `end`
 * that is in memory, or `end`. */
static uint32_t disk_next_in(const struct filemap *m, uint32_t from, uint32_t end)
{
    uint32_t have, n;

    for (; from < end; from += n) {
        n = end - from < 32u ? end - from : 32u;
        have = shmem_resident_run(m->sh, from, n);
        if (have) {
            for (; !(have & 1u); have >>= 1) {
                from++;
            }
            return from;
        }
    }
    return end;
}

/** The page behind the last one of the disk file of `m` from page `from` to
 * before page `end` that is in memory, or `from`. */
static uint32_t disk_past_in(const struct filemap *m, uint32_t from, uint32_t end)
{
    uint32_t have, n;

    for (; from < end; end -= n) {
        n = end - from < 32u ? end - from : 32u;
        have = shmem_resident_run(m->sh, end - n, n);
        if (have) {
            for (; !(have >> (n - 1u) & 1u); n--) {
                end--;
            }
            return end;
        }
    }
    return from;
}

/** Set the window `*w` to the pages from `start` on of the disk file of `m`, at
 * most `most` and up to the file's end, with the resident ones in `w->have` and
 * no mark. Under the file's lock, shared or not, as what follows here to choose
 * a window: a page may join the file's pages or leave them meanwhile, and the
 * window is then a page too long or too short. */
static void disk_window_from(const struct filemap *m, uint32_t start, uint32_t most,
                             struct filecache_window *w)
{
    uint32_t i;

    k_memset(w, 0, sizeof(*w));
    w->start = start;
    w->count = disk_left(m, start, most);
    w->mark = FILECACHE_NO_MARK;
    for (i = 0; i < w->count; i += 32u) {
        w->have[i / 32u] =
            shmem_resident_run(m->sh, start + i, w->count - i < 32u ? w->count - i : 32u);
    }
}

/** The first page of the window `*w` from its page `i` on that it reads, for
 * the mark, or FILECACHE_NO_MARK. */
static uint32_t disk_mark(const struct filecache_window *w, uint32_t i)
{
    while (i < w->count && filecache_window_has(w, i)) {
        i++;
    }
    return i < w->count ? w->start + i : FILECACHE_NO_MARK;
}

/** Set the window `*w`, which is of page `pgoff` of the disk file of `m` alone,
 * to the pages round it, at most `most` and from half of them before it, up to
 * the first in memory on either side, with the first page of its last quarter
 * for the mark unless the region is a program's `text`. */
static void disk_around(const struct filemap *m, uint32_t pgoff, uint32_t most, int text,
                        struct filecache_window *w)
{
    w->start = disk_past_in(m, pgoff > most / 2u ? pgoff - most / 2u : 0, pgoff);
    most = disk_next_in(m, pgoff + 1u, w->start + disk_left(m, w->start, most));
    w->count = most - w->start;
    w->mark = most - (w->count + 3u) / 4u;
    w->mark = w->mark > pgoff ? w->mark : pgoff + 1u;
    if (text || w->mark >= most) {
        w->mark = FILECACHE_NO_MARK;
    }
}

/** Whether a fault of the disk file of `m` reads the pages round its own too:
 * not once the file has missed often, nor while an instruction that a group's
 * memory.max has refused a page has yet to end (`reads_alone`): the frames
 * charged for the refused page are for it and its private copy, and the pages
 * round the instruction's others, which reclaim may have taken, would fill the
 * room that these need. */
static int disk_reads_round(const struct filemap *m)
{
    return m->ds->misses < DISK_LOTS_MISSED && current_proc->reads_alone == 0;
}

/** Set `*w` to the pages of the disk file of `m` to read for a fault that found
 * page `pgoff` absent in a region of protection `prot`, as Linux's
 * do_sync_mmap_readahead chooses them (mm/filemap.c), as many as the file's
 * disk asks for (`filecache_window_pages`): the read-around window
 * (`disk_around`), whose mark has a fault that comes so far start the next; the
 * pages from `pgoff` on, whose second half is marked so, in a region read in
 * order (VM_PROT_SEQREAD); and the page alone in one read at random
 * (VM_PROT_RANDREAD) or where the pages round it are not to be read
 * (`disk_reads_round`). A program's text is not read in order, and its window
 * has no mark. Linux's read-around window goes on past the pages it finds in
 * memory. Here it ends there: most of a file read at random is in memory, the
 * pages past those are of no use to the fault, and with them such a reader got
 * a quarter fewer pages. 0, with nothing set, for a file the cache does not
 * keep. The caller is as `disk_window_from`'s, and `disk_page_find` has just
 * read the file's size.
 */
static int disk_window(const struct filemap *m, uint32_t pgoff, uint32_t prot,
                       struct filecache_window *w)
{
    uint32_t most;

    if (!filecache_keeps(m->real)) {
        return 0;
    }
    most = filecache_window_pages(m->real);
    if ((prot & VM_PROT_SEQREAD) && current_proc->reads_alone == 0) {
        disk_window_from(m, pgoff, most, w);
        w->mark = disk_mark(w, most / 2u);
        return 1;
    }
    disk_window_from(m, pgoff, 1u, w);
    if (!disk_random(prot) && disk_reads_round(m)) {
        disk_around(m, pgoff, most, (prot & VM_PROT_EXEC) != 0, w);
    }
    return 1;
}

/**
 * Set `*w` to the window that a fault of page `pgoff` of the disk file of `m`,
 * which has a window's mark, starts for the pages to come, as Linux's
 * page_cache_async_ra goes on from the first page missing after the marked one
 * (mm/readahead.c): as many pages as `disk_window` takes, cut at the file's
 * end, the first that is read marked in its turn. 0 when none is missing among
 * so many pages after `pgoff` or the file ends there. The caller is as
 * `disk_window_from`'s, and `disk_size` has just read the file's size.
 */
static int disk_next_window(const struct filemap *m, uint32_t pgoff, struct filecache_window *w)
{
    uint32_t most = filecache_window_pages(m->real), first;

    disk_window_from(m, pgoff + 1u, most, w);
    filecache_present(m->real, w);
    first = disk_mark(w, 0);
    if (first == FILECACHE_NO_MARK) {
        return 0;
    }
    disk_window_from(m, first, most, w);
    w->mark = first;
    return 1;
}

/* The queues on which faults wait for the end of another's read of a page
 * (`disk_read_wait`), by record and read. */
#define DISK_READ_WAITS 64u
static wait_queue_t disk_read_wqs[DISK_READ_WAITS];

/** The queue of who waits for the read `number` of `ds`, the faults that want a
 * page of it and the one that made it. */
static wait_queue_t *disk_read_wq(const struct dshare *ds, uint64_t number)
{
    return &disk_read_wqs[((uint32_t)ds->made + (uint32_t)number) % DISK_READ_WAITS];
}

/** Set `*r` up for a read of page `pgoff` of the disk file of `m`, with the
 * file cache's count of changes as it is now. The caller holds the file's
 * lock or shares it. */
static void disk_read_init(const struct filemap *m, struct disk_read *r, uint32_t pgoff)
{
    k_memset(r, 0, sizeof(*r));
    r->pgoff = pgoff;
    r->count = 1;
    r->epoch = filecache_epoch(m->real->ofd->vmnt, m->real->ofd->vnode);
}

/** The number of a read of page `pgoff` of `ds` that a fault makes now, or 0.
 * Under `bits`. */
static uint64_t disk_read_at(const struct dshare *ds, uint32_t pgoff)
{
    const struct disk_read *r;

    for (r = ds->reads; r && !(pgoff >= r->pgoff && pgoff - r->pgoff < r->count); r = r->next) {
    }
    return r ? r->number : 0;
}

/** `disk_read_at`, which takes `bits`. */
static uint64_t disk_read_of(struct dshare *ds, uint32_t pgoff)
{
    uint32_t flags = spin_lock_irqsave(&ds->bits);
    uint64_t number = disk_read_at(ds, pgoff);

    spin_unlock_irqrestore(&ds->bits, flags);
    return number;
}

/** Bring the pages from `*lo` to before `*hi`, page `pgoff` among them, down to
 * those round it that no fault reads now, and `pgoff` itself. */
static void disk_read_clear_of(struct dshare *ds, uint32_t pgoff, uint32_t *lo, uint32_t *hi)
{
    uint32_t flags = spin_lock_irqsave(&ds->bits), end;
    const struct disk_read *r;

    for (r = ds->reads; r; r = r->next) {
        end = r->pgoff + r->count;
        if (r->pgoff < pgoff && end > *lo) {
            *lo = end < pgoff ? end : pgoff;
        }
        if (end > pgoff + 1u && r->pgoff < *hi) {
            *hi = r->pgoff > pgoff + 1u ? r->pgoff : pgoff + 1u;
        }
    }
    spin_unlock_irqrestore(&ds->bits, flags);
}

/** Put `r`, which `disk_read_init` has set up, on the reads of `ds`, so that
 * the caller may let the file's lock go, which it shares: 0. When another fault
 * reads page `pgoff` of it already, which it may have begun since the caller
 * looked, that read's number, with nothing done; but not with `twice`, for a
 * caller that has waited for such a read once. */
static uint64_t disk_read_begin(struct dshare *ds, struct disk_read *r, uint32_t pgoff, int twice)
{
    uint32_t flags = spin_lock_irqsave(&ds->bits);
    uint64_t other = twice ? 0 : disk_read_at(ds, pgoff);

    if (!other) {
        r->number = ++ds->read_made;
        r->next = ds->reads;
        ds->reads = r;
    }
    spin_unlock_irqrestore(&ds->bits, flags);
    return other;
}

/** Take `r` off the reads of `ds` and wake who waits for it. The caller shares
 * the file's lock again since before it put what it read among the file's
 * pages, so that no change comes between the two, and a woken fault finds the
 * page there. */
static void disk_read_end(struct dshare *ds, const struct disk_read *r)
{
    struct disk_read **link;
    uint32_t flags = spin_lock_irqsave(&ds->bits);

    for (link = &ds->reads; *link != r; link = &(*link)->next) {
    }
    *link = r->next;
    spin_unlock_irqrestore(&ds->bits, flags);
    wq_wake_all(disk_read_wq(ds, r->number));
}

/* A fault's wait for another's read of its page. */
struct disk_read_wait {
    struct dshare *ds;
    uint64_t number; /* the read's */
};

/** Whether the read that `arg`, a `struct disk_read_wait`, names has ended. */
static int disk_read_ended(void *arg)
{
    const struct disk_read_wait *w = arg;
    const struct disk_read *r;
    uint32_t flags = spin_lock_irqsave(&w->ds->bits);

    for (r = w->ds->reads; r && r->number != w->number; r = r->next) {
    }
    spin_unlock_irqrestore(&w->ds->bits, flags);
    return r == NULL;
}

/**
 * Wait until the read `number` of page `pgoff` of the disk file of `m`, which
 * another fault makes, has ended, however it did: a wait for a disk (psi.h),
 * and a stall of memory when the page is one of the working set that went, as
 * Linux's folio_wait_bit_common counts one for a locked workingset folio
 * (mm/filemap.c). The caller holds no lock of a file and none of a mount's
 * namespace, which the reader may need to end. Sleeps; no signal ends it.
 */
static void disk_read_wait(const struct filemap *m, uint32_t pgoff, uint64_t number)
{
    int stall = filecache_refault(m->real, pgoff), io;
    struct disk_read_wait w;
    unsigned long pflags;

    w.ds = m->ds;
    w.number = number;
    if (stall) {
        psi_memstall_enter(&pflags);
    }
    io = psi_io_enter();
    (void)wq_wait_event_nointr(disk_read_wq(m->ds, number), disk_read_ended, &w);
    psi_io_leave(io);
    if (stall) {
        psi_memstall_leave(&pflags);
    }
    current_proc->disk_waits++;
}

/** Make the read `r` of a page of the disk file of `m` into a new frame. The
 * frame, if there is one, and what came of the read are in `*r`. With the
 * file's lock held or not. */
static void disk_read_fill(struct filemap *m, struct disk_read *r)
{
    unsigned long pflags;
    int stall;

    r->got = -ENOMEM;
    r->phys = alloc_user_frame();
    if (!r->phys) {
        return;
    }
    stall = filecache_refault(m->real, r->pgoff);
    if (stall) {
        psi_memstall_enter(&pflags);
    }
    r->got = filemap_read_page(m, r->pgoff, r->phys);
    if (stall) {
        psi_memstall_leave(&pflags);
    }
}

/**
 * Put the page that `r` has read among the pages of the disk file of `m`, under
 * the file's lock, which the caller holds or shares, when nothing has changed
 * the page since `disk_read_init`. The file page cache keeps the frame too, and
 * has it before the table does, which `disk_may_take` counts on. 1 with a
 * mapping's reference in `*phys`, that of another fault's frame when one has
 * brought the page meanwhile, or a negative errno, the read's own among them,
 * with the frame given back.
 */
static int disk_read_join(struct filemap *m, const struct disk_read *r, uintptr_t *phys)
{
    *phys = 0;
    if (r->got < 0) {
        if (r->phys) {
            free_frame(r->phys);
        }
        return r->got;
    }
    if (r->got > 0) {
        filecache_keep(m->real, r->pgoff, r->phys, r->epoch);
    }
    *phys = disk_adopt(m, r->pgoff, r->phys);
    return *phys ? 1 : -ENOMEM;
}

/** Bring page `pgoff` of the disk file of `m`, which `disk_page_find` did not
 * find, into the file's pages under the file's lock, which the caller holds
 * alone and throughout, so that other faults wait that need it: the way of a
 * fault that may not let the lock go, and the last of `disk_page_fetch`.
 * Answers as `disk_read_join` does. */
static int disk_page_read(struct filemap *m, uint32_t pgoff, uintptr_t *phys)
{
    struct disk_read r;

    disk_read_init(m, &r, pgoff);
    disk_read_fill(m, &r);
    return disk_read_join(m, &r, phys);
}

/* A fault's read of a run of pages into frames of its own, on its stack. The
 * device's answers come to `disk_run_done`, which counts them under the
 * record's `bits`. */
struct disk_run {
    struct disk_read r;
    struct dshare *ds;
    uint32_t pending; /* the pages whose read has not ended */
    uint32_t good;    /* bit i: page `r.pgoff + i` was read whole */
    uint64_t size;    /* the file's as the read began */
    uintptr_t phys[DISK_AROUND];
};

/** The completion of the read of `count` pages of the run `arg` from its page
 * `index`, as `block_frames_fn` calls it. Once the last has ended, the reader
 * may go on and the run is no more. Any context. */
static void disk_run_done(void *arg, uint32_t index, const uintptr_t *frames, uint32_t count,
                          int status)
{
    struct disk_run *run = arg;
    struct dshare *ds = run->ds;
    wait_queue_t *wq = disk_read_wq(ds, run->r.number);
    uint32_t i, left, flags = spin_lock_irqsave(&ds->bits);

    (void)frames;
    for (i = 0; status == 0 && i < count; i++) {
        run->good |= 1u << (index + i);
    }
    run->pending -= count;
    left = run->pending;
    spin_unlock_irqrestore(&ds->bits, flags);
    if (left == 0) {
        wq_wake_all(wq);
    }
}

/** Whether every page of the run `arg` has been answered for. */
static int disk_run_ended(void *arg)
{
    struct disk_run *run = arg;
    uint32_t flags = spin_lock_irqsave(&run->ds->bits);
    int ended = run->pending == 0;

    spin_unlock_irqrestore(&run->ds->bits, flags);
    return ended;
}

/** Set `*r` to the pages a fault of page `pgoff` of the disk file of `m` reads
 * as one run: those round it that are neither in memory nor being read, from at
 * most half of DISK_AROUND before it, or the page alone (`disk_reads_round`). A
 * stream has its last pages in memory, and so the whole run ahead of it, as
 * Linux's do_async_mmap_readahead reads on by whole windows. The caller shares
 * the file's lock, under which `disk_page_find` has just read the file's size.
 * Another fault may begin a read of some of the pages meanwhile; the first to
 * end then puts them among the file's. */
static void disk_run_pages(const struct filemap *m, uint32_t pgoff, struct disk_read *r)
{
    uint32_t start = pgoff, end = pgoff + 1u;

    if (disk_reads_round(m)) {
        start = pgoff > DISK_AROUND / 2u ? pgoff - DISK_AROUND / 2u : 0;
        end = pgoff + disk_left(m, pgoff, DISK_AROUND);
        disk_read_clear_of(m->ds, pgoff, &start, &end);
        start = disk_past_in(m, start, pgoff);
        end = end - start < DISK_AROUND ? end : start + DISK_AROUND;
        end = disk_next_in(m, pgoff + 1u, end);
    }
    r->pgoff = start;
    r->count = end - start;
}

/** Give the run `run` a frame for each page, that of page `pgoff`, whose fault
 * it is, first, then those behind it and those before, and cut the run to the
 * pages that got one: 1, or 0 when `pgoff` got none. The others may take the
 * free count a batch of reclaim below the min watermark, below which the next
 * fault reclaims a batch before it looks for its page (`mem_balance`). */
static int disk_run_frames(struct disk_run *run, uint32_t pgoff)
{
    uint32_t lo = pgoff - run->r.pgoff, hi = lo + 1u, i;
    size_t least = mem_wmark_min();

    least = least > DISK_AROUND ? least - DISK_AROUND : 0;
    run->phys[lo] = alloc_user_frame();
    if (!run->phys[lo]) {
        return 0;
    }
    while (hi < run->r.count && frame_free_count() > least &&
           (run->phys[hi] = alloc_user_frame()) != 0) {
        hi++;
    }
    while (hi == run->r.count && lo != 0 && frame_free_count() > least &&
           (run->phys[lo - 1u] = alloc_user_frame()) != 0) {
        lo--;
    }
    for (i = lo; i < hi; i++) {
        run->phys[i - lo] = run->phys[i];
    }
    run->r.pgoff += lo;
    run->r.count = hi - lo;
    return 1;
}

/**
 * Read the pages of `run` of the disk file of `m` into its frames and wait
 * until each has been answered for, which `run->good` then tells: one request
 * for pages that lie in a row on the disk, with no copy, and no lock of the
 * file held while the disk works (`vfs_read_frames` with a completion). A stall
 * of memory when page `pgoff`, the fault's, is one of the working set that
 * went.
 */
static void disk_run_read(const struct filemap *m, struct disk_run *run, uint32_t pgoff)
{
    const struct open_file *ofd = m->real->ofd;
    int stall = filecache_refault(m->real, pgoff), io;
    struct block_frames_done done;
    unsigned long pflags;
    int32_t got;

    run->pending = run->r.count;
    run->good = 0;
    done.fn = disk_run_done;
    done.arg = run;
    done.index = 0;
    if (stall) {
        psi_memstall_enter(&pflags);
    }
    got = vfs_read_frames(ofd->vmnt, ofd->fhandle, run->r.pgoff, run->r.count, run->phys, &done);
    got = got < 0 ? 0 : got;
    if ((uint32_t)got < run->r.count) {
        disk_run_done(run, (uint32_t)got, NULL, run->r.count - (uint32_t)got, -EIO);
    }
    io = psi_io_enter();
    (void)wq_wait_event_nointr(disk_read_wq(m->ds, run->r.number), disk_run_ended, run);
    psi_io_leave(io);
    if (stall) {
        psi_memstall_leave(&pflags);
    }
    current_proc->disk_waits++;
}

/** Zero what the last page of the file has past the end the file had as the
 * read of `run` began, when the run has that page: the device's bytes there may
 * be anything (`read_frames`). A file that has grown since has zeros there, or
 * a write, whose mark voids the page. */
static void disk_run_clear_end(struct disk_run *run)
{
    uint32_t in = (uint32_t)(run->size % PAGE_SIZE), flags;
    uint64_t last = run->size / PAGE_SIZE;
    uint8_t *page;

    if (in != 0 && last >= run->r.pgoff && last - run->r.pgoff < run->r.count) {
        page = kmap_cpu(run->phys[last - run->r.pgoff], &flags);
        k_memset(page + in, 0, PAGE_SIZE - in);
        kunmap_cpu(page, flags);
    }
}

/**
 * Put the pages of `run` that were read whole, that no change of the file has
 * reached since and that the disk file of `m` still lacks among the file's
 * pages, under the file's lock, which the caller shares, and give the other
 * frames back. The file page cache keeps the frames too, as `disk_read_join`
 * says. A page that nothing maps yet goes with the reclaim of such pages
 * (`filemap_scan`), which may come at once. Returns page `pgoff`, the fault's,
 * with a mapping's reference, which keeps it, or 0 when the run did not bring
 * it.
 */
static uintptr_t disk_run_join(struct filemap *m, struct disk_run *run, uint32_t pgoff)
{
    uint32_t i, which = 0;
    uintptr_t phys, mine = 0;

    disk_run_clear_end(run);
    for (i = 0; i < run->r.count; i++) {
        phys = run->phys[i];
        if (!(run->good & ~run->r.changed & (1u << i)) || shmem_resident(m->sh, run->r.pgoff + i)) {
            free_frame(phys);
            continue;
        }
        filecache_keep(m->real, run->r.pgoff + i, phys, run->r.epoch);
        frame_ref(phys);
        which |= 1u << i;
    }
    which = disk_adopt_run(m, run->r.pgoff, which, run->phys);
    for (i = 0; i < run->r.count; i++) {
        if (!(which & (1u << i))) {
            continue;
        }
        if (run->r.pgoff + i == pgoff) {
            mine = run->phys[i];
        } else {
            free_frame(run->phys[i]); /* the mapping's reference: none maps it yet */
        }
    }
    return mine;
}

/** Give back the frames of `run`, which has read nothing. */
static void disk_run_drop(const struct disk_run *run)
{
    uint32_t i;

    for (i = 0; i < run->r.count; i++) {
        free_frame(run->phys[i]);
    }
}

/** Bring page `pgoff` of the disk file of `m`, which `disk_page_find` did not
 * find, and those round it that are not in memory (`disk_run_pages`) into the
 * file's pages with one read into frames of the fault's own, the file's lock
 * let go meanwhile, as Linux reads its window with one request whether memory
 * is short or not (page_cache_ra_unbounded, mm/readahead.c): the way of a page
 * that the file cache's read did not bring. The caller shares the lock at the
 * call and at the return, and may wait as `disk_page_fetch` says. 1 with a
 * mapping's reference in `*phys` when the page was read, 0 when it was found in
 * memory after, -EAGAIN when it was not brought, for `disk_page_fetch`, or
 * another negative errno. With -EAGAIN and the number of a read in `*other`
 * nothing was read, since another fault reads the page (`disk_read_begin`,
 * which `twice` is for); else `*other` is 0.
 */
static int disk_run_fetch(struct filemap *m, uint32_t pgoff, uintptr_t *phys, int twice,
                          uint64_t *other)
{
    struct disk_run run;
    uintptr_t own;

    *other = 0;
    disk_read_init(m, &run.r, pgoff);
    disk_run_pages(m, pgoff, &run.r);
    if (!disk_run_frames(&run, pgoff)) {
        return -ENOMEM;
    }
    own = run.phys[pgoff - run.r.pgoff];
    run.ds = m->ds;
    run.size = shmem_size(m->sh);
    *other = disk_read_begin(m->ds, &run.r, pgoff, twice);
    if (*other) {
        disk_run_drop(&run);
        return -EAGAIN;
    }
    vfs_node_unshare(&m->file);
    disk_run_read(m, &run, pgoff);
    vfs_node_share(&m->file);
    *phys = disk_run_join(m, &run, pgoff);
    disk_read_end(m->ds, &run.r);
    if (*phys) {
        return *phys == own;
    }
    return disk_page_find(m, pgoff, phys);
}

/* The reads of a page that a fault makes with the file's lock let go before it
 * reads a page that changes each time under the lock. */
#define DISK_READ_TRIES 2

/**
 * Bring page `pgoff` of the disk file of `m`, which `disk_page_find` did not
 * find, into the file's pages by a read with the file's lock let go, which the
 * caller shares at the call and at the return: the way of a file the file
 * cache does not keep, and of a page that the cache's read did not bring.
 *
 * The pages round it are read with it (`disk_run_fetch`) from a file the cache
 * keeps. A page that the run did not bring, and one of any other file, is read
 * by itself, whose error the fault gives, as Linux's `filemap_fault` reads a
 * folio not up to date once more by itself (mm/filemap.c).
 *
 * A read of the page that another fault makes already is waited for, once. The
 * page is then looked for again, as it is after a read of this fault's own,
 * since another fault may have brought it, or a truncation cut it off. A page
 * that a change of the file has reached during the read (`disk_reads_void`) is
 * read again; after `DISK_READ_TRIES` such reads it is read with the lock held
 * alone, one read of the file at a time (`disk_page_read`). Linux's truncation
 * waits for a folio's read, and its write for the folio's lock (mm/truncate.c);
 * here neither waits.
 *
 * The caller's thread may as `disk_lets` says. 0 with a mapping's reference in
 * `*phys` for a page found in memory, 1 for one this fault read, or a negative
 * errno.
 */
static int disk_page_fetch(struct filemap *m, uint32_t pgoff, uintptr_t *phys)
{
    uint64_t other = disk_read_of(m->ds, pgoff);
    struct disk_read r;
    int rc, tries, waited = 0;

    do {
        if (other) {
            vfs_node_unshare(&m->file);
            disk_read_wait(m, pgoff, other);
            vfs_node_share(&m->file);
            rc = disk_page_find(m, pgoff, phys);
            if (rc != -EAGAIN) {
                return rc;
            }
            other = 0;
            waited = 1;
        }
        if (filecache_keeps(m->real)) {
            rc = disk_run_fetch(m, pgoff, phys, waited, &other);
            if (rc != -EAGAIN) {
                return rc;
            }
        }
    } while (other);
    for (tries = 0; tries < DISK_READ_TRIES; tries++) {
        disk_read_init(m, &r, pgoff);
        (void)disk_read_begin(m->ds, &r, pgoff, 1);
        vfs_node_unshare(&m->file);
        disk_read_fill(m, &r);
        vfs_node_share(&m->file);
        rc = disk_page_find(m, pgoff, phys);
        if (rc == -EAGAIN && !r.changed) {
            rc = disk_read_join(m, &r, phys);
            disk_read_end(m->ds, &r);
            return rc;
        }
        disk_read_end(m->ds, &r);
        if (r.phys) {
            free_frame(r.phys);
        }
        if (rc != -EAGAIN) {
            return rc == 0 ? r.got >= 0 : rc;
        }
    }
    vfs_node_unshare(&m->file);
    vfs_node_lock(&m->file);
    rc = disk_page_find(m, pgoff, phys);
    rc = rc == -EAGAIN ? disk_page_read(m, pgoff, phys) : rc;
    vfs_node_unlock(&m->file);
    vfs_node_share(&m->file);
    return rc;
}

/** Start the next window of the disk file of `m` when page `pgoff`, which a
 * region of protection `prot` faults on, has a window's mark in the file page
 * cache, with no lock of the file held for the start, as Linux's
 * do_async_mmap_readahead does. A region read at random, and a fault that reads
 * its page alone at a memory.max (`disk_reads_round`), starts none and takes no
 * mark away. The caller may sleep and holds no lock of a file; `lets` is as
 * `disk_lock` has it. */
static void disk_read_ahead(struct filemap *m, uint32_t pgoff, uint32_t prot, int lets)
{
    struct filecache_window w;
    uint64_t size;
    int starts;

    if (disk_random(prot) || current_proc->reads_alone != 0 || !filecache_marked(m->real, pgoff)) {
        return;
    }
    disk_lock(m, lets);
    starts = disk_size(m, &size) == 0 && disk_next_window(m, pgoff, &w);
    disk_unlock(m, lets);
    if (starts) {
        filecache_ahead(m->real, &w);
    }
}

/**
 * Give disk page `pgoff` of the file of `m` for a mapping: a resident page with
 * no lock of the file (`struct dshare`), and any other under the file's lock,
 * shared by the faults, where it joins the file's resident pages with no write
 * and no truncation meanwhile.
 *
 * A page not in memory is read into the file page cache, with the window round
 * it (`disk_window`), and waited for with the file's lock let go
 * (`filecache_fault`), so that a change of the file goes on meanwhile, as
 * Linux's `filemap_fault` waits with the folio's lock alone and never the
 * inode's (mm/filemap.c). The page is then looked for again, since a
 * truncation, a write or a reclaim may have come between, and one that is still
 * missing is read into a frame of the fault's own, with the lock let go too
 * (`disk_page_fetch`). The lock is held alone, and for that read as well
 * (`disk_page_read`), by a fault that may not sleep, and by one whose thread
 * holds a file's lock or a mount's namespace lock already, which another read
 * of the page may need to end, and which this lock may be: an overlay's file
 * has its mount's. The pages so read outlive the file's last mapping in the
 * cache, as Linux's page cache outlives the mappings of its folios: a program
 * started again or a library mapped again does not come from the disk again.
 *
 * A fault that comes to a window's mark first has the next window read
 * (`disk_read_ahead`), whether its own page is still being read or not, so that
 * a mapping read in order has a request under way while it uses the pages of
 * the last. `prot` is the protection of the fault's region. Returns 0 with a
 * mapping's reference in `*phys`, 1 the same when the fault found the page
 * neither resident nor in the cache, a major one, or a negative errno.
 */
static int filemap_disk_page(struct filemap *m, uint32_t pgoff, uintptr_t *phys, uint32_t prot)
{
    int waits = kirq_enabled() && proc_in_syscall() && current_proc->file_locks == 0;
    int lets = disk_lets(), rc, tries, read = 0, found;
    struct filecache_window w;

    found = shmem_lend_run(m->sh, pgoff, 1, 1, phys) != 0;
    if (waits) {
        disk_read_ahead(m, pgoff, prot, lets);
    }
    if (found) {
        disk_count(m, 0, !disk_random(prot));
        return 0;
    }
    disk_lock(m, lets);
    rc = disk_page_find(m, pgoff, phys);
    found = rc == 0;
    /* A second try is for a page whose read another fault started and lost. */
    for (tries = 0; rc == -EAGAIN && waits && !read && tries < 2; tries++) {
        if (!disk_window(m, pgoff, prot, &w)) {
            break;
        }
        disk_unlock(m, lets);
        read = filecache_fault(m->real, pgoff, &w);
        disk_lock(m, lets);
        rc = disk_page_find(m, pgoff, phys);
    }
    if (rc == -EAGAIN) {
        read = 0; /* the cache's read brought nothing: the next one decides */
        rc = lets ? disk_page_fetch(m, pgoff, phys) : disk_page_read(m, pgoff, phys);
    }
    rc = rc == 0 ? read : rc;
    /* A page another fault's read brought is no hit, as a locked folio is
     * none to do_async_mmap_readahead. */
    if (!disk_random(prot)) {
        disk_count(m, rc > 0, found);
    }
    disk_unlock(m, lets);
    return rc;
}

/**
 * Let a fault of the disk file of `m` sleep on the file's lock and in its
 * read, as `filemap_read` lets one: a fault outside a system call enters
 * one for the time of the call, with interrupts on, and `disk_call_end`
 * leaves it. 1 when it entered one, with the interrupt state in `*flags`;
 * 0 when the fault may already sleep or the file reads without sleeping;
 * -1 when it may not sleep and the file needs to.
 */
static int disk_call_begin(const struct filemap *m, uint32_t *flags)
{
    if (kirq_enabled() && proc_in_syscall()) {
        return 0;
    }
    if (current_proc && !current_proc->in_syscall) {
        current_proc->in_syscall = 1;
        *flags = kirq_save();
        arch_irq_enable();
        return 1;
    }
    return filemap_fault_readable(m->real->ofd->vmnt) ? 0 : -1;
}

/** End what `disk_call_begin` began, given its result `entered` and the
 * `flags` it saved. */
static void disk_call_end(int entered, uint32_t flags)
{
    if (entered > 0) {
        kirq_restore(flags);
        current_proc->in_syscall = 0;
    }
}

/** Borrow the file's disk page, enabling sleep across its lock and read
 * when faulting outside a system call, as `filemap_read` does. The caller
 * holds the mapping. Returns 0 for a resident page, 1 after a read, ENXIO
 * past EOF, or another negative errno. */
static int filemap_share_disk(struct vm_file *f, uint32_t pgoff, uintptr_t *phys, uint32_t prot)
{
    struct filemap *m = (struct filemap *)f;
    uint32_t flags = 0;
    int entered = disk_call_begin(m, &flags);
    int rc;

    if (entered < 0) {
        return -EIO;
    }
    rc = filemap_disk_page(m, pgoff, phys, prot);
    disk_call_end(entered, flags);
    return rc;
}

/**
 * The `mkwrite` of a shared mapping of a disk file: mark page `pgoff` as one
 * its stores may reach (`dshare_mark`) before the fault maps it writable,
 * as Linux's do_page_mkwrite and the dirtying of the folio come before a
 * shared mapping's page gains write access (mm/memory.c), under the file's
 * lock, which other faults share, with sleep enabled across it as
 * `filemap_share_disk` enables it. The caller holds the mapping and a reference
 * on the frame `phys`, which keeps the page in the table until its mark is set.
 * Refuse a frame truncation removed or replaced before the lock was taken, or
 * beyond EOF, as Linux checks the folio's mapping in filemap_page_mkwrite.
 * Returns 0, -EAGAIN for a stale frame, -ENOMEM, or -EIO when the fault may not
 * sleep.
 */
static int filemap_mkwrite_disk(struct vm_file *f, uint32_t pgoff, uintptr_t phys)
{
    struct filemap *m = (struct filemap *)f;
    struct vfs_stat st;
    uint32_t flags = 0;
    int entered = disk_call_begin(m, &flags);
    int rc, lets;

    if (entered < 0) {
        return -EIO;
    }
    lets = disk_lets();
    disk_lock(m, lets);
    rc = vfs_getattr(m->file.mnt, m->file.node, &st);
    if (rc == 0) {
        rc = (uint64_t)pgoff * PAGE_SIZE < st.size && shmem_resident(m->sh, pgoff) == phys
                 ? dshare_mark(m->ds, pgoff)
                 : -EAGAIN;
    }
    disk_unlock(m, lets);
    disk_call_end(entered, flags);
    return rc;
}

/**
 * Lend the pages `first` to `first + count - 1` of the disk file of `f`
 * that are in memory, each in `phys[i]` with a reference for a mapping, and
 * 0 in `phys[i]` for a page that is not, which is left to its own fault and
 * read then: the pages a fault maps around the one it reads, as Linux's
 * filemap_map_pages maps only the folios already in the page cache and
 * reads none (mm/filemap.c:3634-3719). A page the file page cache has
 * counts as in memory: it joins the file's pages, so that a program started
 * again maps its text sixteen pages a fault, as it would were the pages still
 * mapped. When the file's pages have all of them no lock of the file is taken;
 * else the cache is asked under it. A page past the file's end is lent by
 * neither: the file's pages are lent up to their size, which a truncation sets
 * before it moves the counts of zaps that the fault compares (`struct dshare`),
 * and the cache lends only pages of the file as it is now. With `hits` set, the
 * pages lent count against the file's misses; without it, after the fault's
 * read, they may be pages that read brought in, and count for nothing. Returns
 * the pages lent.
 */
static uint32_t filemap_around_disk(struct vm_file *f, uint32_t first, uint32_t count,
                                    uintptr_t *phys, int hits)
{
    struct filemap *m = (struct filemap *)f;
    uint32_t flags = 0, more, lent = 0, have = shmem_lend_run(m->sh, first, count, 1, phys);
    uint64_t size;
    int entered, lets;

    if (have != 0xFFFFFFFFu >> (32u - count) && (entered = disk_call_begin(m, &flags)) >= 0) {
        lets = disk_lets();
        disk_lock(m, lets);
        if (disk_size(m, &size) == 0 &&
            (more = filecache_lend(m->real, first, count, phys, 2)) != 0) {
            have |= disk_adopt_run(m, first, more, phys);
        }
        disk_unlock(m, lets);
        disk_call_end(entered, flags);
    }
    for (; have; have &= have - 1u) {
        lent++;
    }
    if (hits) {
        disk_count(m, 0, lent);
    }
    return lent;
}

/* The releases that wait for a walk of reclaim (`walks_end`). */
static wait_queue_t walk_wq;

/** Let go of a walk's hold of `m`, whose release may free it from then on. Does
 * not sleep. */
static void walk_put(struct filemap *m)
{
    if (ref_put(&m->holds)) {
        wq_wake_all(&walk_wq);
    }
}

/** The wait condition of `walks_end`: no walk holds the mapping `arg`. */
static int walks_over(void *arg)
{
    return ((const struct filemap *)arg)->holds == 0;
}

/**
 * Wait until no walk of reclaim looks at the pages of a file through `m`, which
 * no region maps and no record lists any more, so that no walk can find it. A
 * walk does not sleep, so the wait is short. Reclaim takes no reference to the
 * mapping in place of this: the last one would be its own then, and who unmaps
 * a file and unmounts its volume at once would find the file open and the
 * volume busy. On Linux too reclaim holds a folio and never the file, and who
 * ends the inode waits for the folio's lock (truncate_inode_pages_range,
 * mm/truncate.c).
 */
static void walks_end(struct filemap *m)
{
    if (!ref_put(&m->holds)) {
        (void)wq_wait_event_nointr(&walk_wq, walks_over, m);
    }
}

/** Free the record of shared anonymous memory whose `rcu` is `head`. */
static void record_free(struct rcu_head *head)
{
    kfree((char *)head - offsetof(struct filemap, rcu));
}

/**
 * Let go of the mapping `f` with the last region that maps it, and of the
 * copy of the descriptor it keeps, as a close of the descriptor would.
 * Shared anonymous memory's own pages go last, giving way every leaf
 * (`shmem_free_yielding`): its last region is gone by then, and the release
 * runs from `mm_reap`, which holds no regions' lock and whose callers let it
 * sleep in a write-back. The record goes after a grace period then, since
 * reclaim may still look at its table.
 *
 * The last writable shared mapping of a disk file to go (`writers`) writes
 * its dirty pages back first, in the one pass (`dshare_pass`). The mapping
 * always goes. When pages are still dirty
 * after it, which the bits decide and not the pass's answer, since another
 * thread may store into a page between the pass's write of it and its end,
 * the record keeps its own writer (`wr_handle`) and a later pass writes
 * them; a record with no dirty page and no writer lets its writer go
 * (`dshare_settle`). The mapping leaves the record before it lets the
 * descriptor go, whose file's inode number the record is found by, and waits
 * between the two for the walks of reclaim that use it (`walks_end`).
 */
static void filemap_release(struct vm_file *f)
{
    struct filemap *m = (struct filemap *)f;
    struct dshare *ds = m->ds;
    uint32_t flags;

    if (ds) {
        int rc = 0, last = 0;

        if (filemap_writes(m)) {
            flags = spin_lock_irqsave(&dshare_lock);
            last = --ds->writers == 0;
            spin_unlock_irqrestore(&dshare_lock, flags);
        }
        if (last) {
            rc = dshare_pass(ds, 0, ds->sh.npages);
        }
        if (rc != 0) {
            klog(KLOG_WARN, "mm", "shared mapping: %s: write-back failed: %d",
                 m->vf.path ? m->vf.path : "a file", rc);
        }
        flags = spin_lock_irqsave(&dshare_lock);
        link_del(m);
        ds->sh.maps--;
        ds->shared -= m->shared != 0;
        spin_unlock_irqrestore(&dshare_lock, flags);
        walks_end(m);
        dshare_settle(ds);
        dshare_put(ds);
    }
    maps_del(m);
    if (m->sh && !ds) {
        shmem_map_count(m->sh, 0);
    }
    if (m->entry.ofd) {
        fd_release_backing(&m->entry);
    }
    kfree(m->vf.path);
    if (m->sh == &m->own) {
        shmem_free_yielding(&m->own);
        call_rcu(&m->rcu, record_free);
    } else {
        kfree(m);
    }
}

/**
 * Whether the mapped files `a` and `b` map the same pages through one open
 * file description, as two of Linux's regions with one struct file do, so
 * that neighbouring regions of them whose offsets continue merge (vm.c's
 * `vm_merge`): both lend the pages a tmpfs file or a disk file's shared
 * record keeps, in the same way, under the same path. A mapping with pages
 * of its own, a private one read through another file system or shared
 * anonymous memory, never merges with another.
 */
static int filemap_same(const struct vm_file *a, const struct vm_file *b)
{
    const struct filemap *ma = (const struct filemap *)a;
    const struct filemap *mb = (const struct filemap *)b;
    const char *p = a->path, *q = b->path;

    if (a->release != filemap_release || b->release != filemap_release || !ma->entry.ofd ||
        ma->entry.ofd != mb->entry.ofd || ma->entry.flags != mb->entry.flags || !ma->sh ||
        ma->sh != mb->sh || ma->sh == &ma->own || ma->ds != mb->ds || ma->shared != mb->shared ||
        a->fill != b->fill || a->share != b->share || a->device != b->device ||
        a->around != b->around || a->mkwrite != b->mkwrite || a->wb_spaces != b->wb_spaces ||
        ma->writable != mb->writable || !p != !q) {
        return 0;
    }
    while (p && *p && *p == *q) {
        p++;
        q++;
    }
    return !p || *p == *q;
}

const fd_entry_t *filemap_mapped(const fd_entry_t *e)
{
    const fd_entry_t *real =
        e->ofd && e->ofd->vmnt ? overlay_behind(e->ofd->vmnt, e->ofd->fhandle) : NULL;

    return real && !overlay_map_upper(e->ofd->vmnt, e->ofd->fhandle) ? real : e;
}

/** A mapped file for `e` as `filemap_new` makes it, not on the list of
 * mappings. */
static struct filemap *filemap_make(const fd_entry_t *e)
{
    struct filemap *m = kzalloc(sizeof(*m));
    fd_entry_t *behind =
        e->ofd && e->ofd->vmnt ? overlay_behind(e->ofd->vmnt, e->ofd->fhandle) : NULL;

    if (!m) {
        return NULL;
    }
    m->real = behind ? behind : &m->entry;
    m->holds = 1;
    m->vf.refs = 1;
    m->vf.regions = 1;
    m->vf.fill = filemap_fill;
    m->vf.release = filemap_release;
    m->vf.same = filemap_same;
    m->entry = *e;
    m->entry.flags &= ~(uint32_t)FD_FLAG_CLOEXEC;
    fd_ofd_ref(m->entry.ofd);
    return m;
}

struct vm_file *filemap_new(const fd_entry_t *e)
{
    struct filemap *m = filemap_make(e);

    if (!m) {
        return NULL;
    }
    maps_add(m);
    return &m->vf;
}

struct shmem *filemap_shmem(const struct vm_file *f)
{
    return f && f->release == filemap_release ? ((const struct filemap *)f)->sh : NULL;
}

uint64_t filemap_id(const struct vm_file *f)
{
    const struct shmem *sh = filemap_shmem(f);

    return sh ? sh->id : 0u;
}

const struct open_file *filemap_ofd(const struct vm_file *f)
{
    return f && f->release == filemap_release ? ((const struct filemap *)f)->entry.ofd : NULL;
}

uint64_t filemap_anon_ino(const struct vm_file *f)
{
    return f && f->release == filemap_release ? ((const struct filemap *)f)->anon_ino : 0u;
}

const fd_entry_t *filemap_entry(const struct vm_file *f)
{
    if (!f || f->release != filemap_release || !((const struct filemap *)f)->entry.ofd) {
        return NULL;
    }
    return &((const struct filemap *)f)->entry;
}

/** The pages of `filemap_incore` that the type of the file of `m` counts in
 * memory (`vfs_cachestat`), of those that `in` lacks: asked for the whole run
 * first, since most runs have none or all. */
static uint32_t incore_counted(const struct filemap *m, uint32_t first, uint32_t count, uint32_t in)
{
    const struct open_file *ofd = m->real->ofd;
    struct vfs_cachestat cs;
    uint32_t i, more = 0;

    if (!ofd || !ofd->vmnt) {
        return 0;
    }
    vfs_cachestat(ofd->vmnt, ofd->vnode, first, (uint64_t)first + count - 1u, &cs);
    if (cs.cache == 0 || cs.cache == count) {
        return cs.cache ? 0xFFFFFFFFu >> (32u - count) : 0;
    }
    for (i = 0; i < count; i++) {
        if (!(in & (1u << i))) {
            vfs_cachestat(ofd->vmnt, ofd->vnode, first + i, first + i, &cs);
            more |= (uint32_t)(cs.cache != 0) << i;
        }
    }
    return more;
}

uint32_t filemap_incore(const struct vm_file *f, uint32_t first, uint32_t count)
{
    const struct filemap *m = (const struct filemap *)f;
    uint32_t i, in = 0;

    if (f->release != filemap_release) {
        return 0;
    }
    for (i = 0; m->sh && i < count; i++) {
        in |= (uint32_t)shmem_incore(m->sh, first + i) << i;
    }
    if (m->sh && !m->ds) {
        return in;
    }
    in |= filecache_has(m->real, first, count);
    return in == 0xFFFFFFFFu >> (32u - count) ? in : in | incore_counted(m, first, count, in);
}

int filemap_in_memory(const struct vm_file *f)
{
    return f && f->share == filemap_share;
}

/** A mapping through `e` of the file in memory whose pages are `sh`,
 * shared when `shared`; NULL when the heap has no room. */
static struct vm_file *filemap_memory(const fd_entry_t *e, struct shmem *sh, int shared)
{
    struct filemap *m = filemap_make(e);

    if (!m) {
        return NULL;
    }
    m->sh = sh;
    m->shared = shared;
    shmem_map_count(sh, 1);
    m->vf.fill = NULL;
    m->vf.share = filemap_share;
    m->vf.around = filemap_around;
    m->vf.cut_spaces = &sh->spaces;
    return &m->vf;
}

/** `unmapped` of a shared mapping that may be written: a seal of the file's
 * writes need not wait for it any longer. */
static void memory_unmapped(struct vm_file *f)
{
    shmem_unmap_writable(((struct filemap *)f)->sh);
}

struct vm_file *filemap_shared(const fd_entry_t *e, struct shmem *sh, int writable)
{
    struct vm_file *f = filemap_memory(e, sh, 1);

    if (f) {
        ((struct filemap *)f)->writable = writable;
        f->unmapped = writable ? memory_unmapped : NULL;
    }
    return f;
}

/** The record of the file `ino` of the base mount `base`, found or made, with
 * a mapping of it counted: a shared one with `shared`, and one of its
 * `writers` with `writes`. NULL when memory runs out. */
static struct dshare *dshare_join(struct vfs_mount *base, uint64_t ino, int shared, int writes)
{
    struct dshare *ds, *made = NULL;
    uint32_t flags;

    for (;;) {
        flags = spin_lock_irqsave(&dshare_lock);
        ds = dshare_find(base, ino);
        if (!ds && made) {
            ds = made;
            made = NULL;
            ds->made = ++dshare_made;
            ds->next = *dshare_bucket(ino);
            *dshare_bucket(ino) = ds;
            dshare_count++;
        }
        if (ds) {
            ds->users++;
            ds->sh.maps++;
            ds->shared += shared != 0;
            ds->writers += writes != 0;
        }
        spin_unlock_irqrestore(&dshare_lock, flags);
        if (ds) {
            kfree(made); /* another made the record meanwhile */
            return ds;
        }
        made = kzalloc(sizeof(*made));
        if (!made) {
            return NULL;
        }
        spin_lock_init(&made->bits, "dshare.bits");
        vm_spaces_init(&made->spaces);
        shmem_init(&made->sh);
        made->sh.disk = 1;
        made->mnt = base;
        made->volume = vfs_sync_base(base);
        made->ino = ino;
        made->refs = 1;             /* its bucket's */
        made->clean = tick_count(); /* no store is older than its first mapping */
    }
}

/**
 * Mark the disk file of `m`, a shared mapping through a descriptor open for
 * writing, as one whose pages may hold stores (`stores`), under the file's
 * lock. A loop device attaches a file under the same lock and looks for
 * its shared mappings there (`filemap_disk_shared_mapped`), so either it
 * finds this mapping, which its record counts already, or this finds the
 * device: 0, or -EBUSY for a file that backs one. The pages the file page
 * cache has of the file stay: a mapping's stores reach them there, as they
 * reach the one folio Linux has of a page. May sleep.
 */
static int disk_map_stores(struct filemap *m)
{
    struct dshare *ds = m->ds;
    uint32_t flags;
    int busy;

    vfs_node_lock(&m->file);
    busy = loop_backs(m->file.mnt, m->file.node);
    if (!busy) {
        flags = spin_lock_irqsave(&dshare_lock);
        dshare_stores_in[dshare_index(ds->ino)] += !ds->stores;
        ds->stores = 1;
        spin_unlock_irqrestore(&dshare_lock, flags);
    }
    vfs_node_unlock(&m->file);
    return busy ? -EBUSY : 0;
}

/** A mapping of the disk file of `e`, its file's pages in memory found or
 * made (`dshare_join`), shared when `shared`, which through a descriptor open
 * for writing gives the record its own writer (`dshare_take_writer`) and
 * marks the file as one whose pages may hold stores (`disk_map_stores`): a
 * shared mapping through one open only for reading can never be made
 * writable (VM_PROT_NOWRITE). NULL when memory runs out, the writer cannot be
 * opened, or the file backs a loop device and is to be written. The caller
 * holds no file's lock; this may sleep. */
static struct vm_file *filemap_disk_map(const fd_entry_t *e, int shared)
{
    const struct open_file *file = filemap_mapped(e)->ofd;
    struct vfs_mount *base = file->vmnt->bind_of ? file->vmnt->bind_of : file->vmnt;
    int writes = shared && (e->flags & FD_FLAG_WRITE);
    struct filemap *m = filemap_make(e);
    uint32_t flags;

    if (!m) {
        return NULL;
    }
    m->shared = shared;
    m->file.mnt = file->vmnt;
    m->file.node = file->vnode;
    m->vf.fill = NULL;
    m->vf.share = filemap_share_disk;
    m->vf.around = filemap_around_disk;
    m->vf.mkwrite = shared ? filemap_mkwrite_disk : NULL;
    m->ds = dshare_join(base, file->ino, shared, writes);
    if (m->ds) {
        m->sh = &m->ds->sh;
        m->vf.wb_spaces = writes ? &m->ds->spaces : NULL;
    }
    if (!m->ds || (writes && (dshare_take_writer(m->ds, e) != 0 || disk_map_stores(m) != 0))) {
        filemap_release(&m->vf);
        return NULL;
    }
    flags = spin_lock_irqsave(&dshare_lock);
    link_add(&m->ds->first, m); /* last, since reclaim may hold it from here on */
    spin_unlock_irqrestore(&dshare_lock, flags);
    return &m->vf;
}

struct vm_file *filemap_disk_shared(const fd_entry_t *e)
{
    return filemap_disk_map(e, 1);
}

int filemap_disk_pages(const struct vm_file *f)
{
    return f && f->share == filemap_share_disk && ((const struct filemap *)f)->shared;
}

struct vm_file *filemap_private(const fd_entry_t *e, struct shmem *sh, int disk)
{
    if (sh) {
        return filemap_memory(e, sh, 0);
    }
    return disk ? filemap_disk_map(e, 0) : filemap_new(e);
}

int filemap_disk_shared_mapped(const struct vfs_mount *mnt, uint64_t ino)
{
    const struct vfs_mount *base = vfs_mount_base(mnt);
    const struct dshare *ds;
    uint32_t flags;
    int held;

    flags = spin_lock_irqsave(&dshare_lock);
    ds = dshare_find(base, ino);
    held = ds && (ds->shared != 0 || ds->wr_handle);
    spin_unlock_irqrestore(&dshare_lock, flags);
    return held;
}

int filemap_memory_shared_writable(const struct vfs_mount *mnt, void *node)
{
    const struct shmem *sh;
    struct vfs_ref real;
    uint32_t writable;

    if (overlay_shown(mnt, node, &real)) {
        mnt = real.mnt;
        node = real.node;
    }
    if (mnt->type != &vfs_tmpfs_type || !(sh = tmpfs_shmem(node))) {
        return 0;
    }
    writable = *(volatile const uint32_t *)&sh->writable;
    return (tmpfs_seals(node) & TMPFS_SEAL_SHRINK) || (writable != 0 && writable != SHMEM_SEALED);
}

int filemap_disk_stores(const struct vfs_mount *mnt, uint64_t ino)
{
    const struct dshare *ds;
    uint32_t flags;
    int stores;

    if (dshare_stores_in[dshare_index(ino)] == 0) {
        return 0;
    }
    mnt = vfs_mount_base(mnt);
    flags = spin_lock_irqsave(&dshare_lock);
    ds = dshare_find(mnt, ino);
    stores = ds && ds->stores;
    spin_unlock_irqrestore(&dshare_lock, flags);
    return stores;
}

int filemap_disk_mapped(const struct vfs_mount *mnt, uint64_t ino)
{
    const struct dshare *ds;
    uint32_t flags;

    if (dshare_count == 0) {
        return 0;
    }
    mnt = vfs_mount_base(mnt);
    flags = spin_lock_irqsave(&dshare_lock);
    ds = dshare_find(mnt, ino);
    spin_unlock_irqrestore(&dshare_lock, flags);
    return ds != NULL;
}

int32_t filemap_read_resident(const struct open_file *ofd, uint64_t off, char *dst, uint32_t count)
{
    uint32_t in = (uint32_t)(off % PAGE_SIZE), done, take, flags;
    struct dshare *ds = dshare_get(ofd->vmnt, ofd->ino);
    uint8_t buf[512];
    uintptr_t phys = 0;
    uint8_t *page;
    size_t left = 0;

    if (ds) {
        phys = count != 0 && off / PAGE_SIZE < ds->sh.npages
                   ? disk_page_get(&ds->sh, (uint32_t)(off / PAGE_SIZE))
                   : 0;
        dshare_unref(ds);
    }
    if (!phys) {
        return 0;
    }
    if (count > PAGE_SIZE - in) {
        count = PAGE_SIZE - in;
    }
    for (done = 0; done < count && left == 0; done += take) {
        take = count - done < sizeof(buf) ? count - done : (uint32_t)sizeof(buf);
        page = kmap_cpu(phys, &flags);
        k_memcpy(buf, page + in + done, take);
        kunmap_cpu(page, flags);
        left = copy_to_buffer(dst + done, buf, take, BUFFER_FAULT);
    }
    free_frame(phys);
    return left == 0 ? (int32_t)count : -EFAULT;
}

void filemap_disk_written(const struct vfs_mount *mnt, uint64_t ino, uint64_t off, const void *buf,
                          uint32_t len)
{
    struct dshare *ds = dshare_get(mnt, ino);
    const uint8_t *in = buf;

    if (ds) {
        disk_reads_void(ds, off, off + len);
    }
    while (ds && len) {
        uint32_t at = (uint32_t)(off % PAGE_SIZE);
        uint32_t take = PAGE_SIZE - at, flags;
        uintptr_t phys = disk_page_get(&ds->sh, (uint32_t)(off / PAGE_SIZE));
        uint8_t *page;

        if (take > len) {
            take = len;
        }
        if (phys) {
            page = kmap_cpu(phys, &flags);
            k_memcpy(page + at, in, take);
            kunmap_cpu(page, flags);
            free_frame(phys);
        }
        in += take;
        off += take;
        len -= take;
    }
    if (ds) {
        dshare_unref(ds);
    }
}

/* What `disk_probe` found of a frame's first mapping. */
struct disk_probe {
    struct filemap *m; /* its mapping of a disk file, held (`holds`); NULL for any other */
    uint32_t pgoff;    /* the file's page it maps there */
    int uncached;      /* a private copy of a file no cache keeps, named `key` */
    uint32_t key;
};

/** The `rmap_unmap_as` take of `filemap_reclaim`'s first walk, which takes no
 * entry: the mapping of a disk file and its page that the region over `va` of
 * `mm` names, from the frame's first record, in `*(struct disk_probe *)arg`,
 * held, since the region may go once its space's lock is let go, and RMAP_KEEP
 * to end the walk; or the name of the page of a file no cache keeps that a
 * private mapping copied there (`fill_uncached`). The record may be stale; for
 * a disk file the caller checks that the file's page is the frame. */
static int disk_probe(struct mm *mm, uintptr_t va, uintptr_t phys, uint32_t *left, void *arg)
{
    struct disk_probe *p = arg;
    const vma_t *r;

    (void)phys;
    (void)left;
    va &= ~(uintptr_t)(PAGE_SIZE - 1);
    r = vm_find(&mm->vm, va);
    if (!r || va < r->start || !r->file) {
        return RMAP_KEEP;
    }
    p->pgoff = r->pgoff + (uint32_t)((va - r->start) / PAGE_SIZE);
    if (r->file->share == filemap_share_disk) {
        p->m = (struct filemap *)r->file;
        ref_get(&p->m->holds);
    } else if (!r->file->share && r->file->fill == filemap_fill) {
        p->uncached = fill_uncached((const struct filemap *)r->file, &p->key);
    }
    return RMAP_KEEP;
}

/** Take a reference on the frame `phys` when it is page `pgoff` of `ds`: 1, or
 * 0. It keeps the frame from another use while the caller works on it, though a
 * truncation takes the page away. */
static int disk_page_hold(struct dshare *ds, uint32_t pgoff, uintptr_t phys)
{
    uintptr_t now = disk_page_get(&ds->sh, pgoff);

    if (now && now != phys) {
        free_frame(now);
    }
    return now == phys;
}

/**
 * The `may` of `shmem_take` for reclaim, which has a reference on the frame
 * `phys`, page `pgoff` of the disk file of the mapping `arg`: whether the page
 * is clean, no device holds it, and nothing but the table, the file cache and
 * the caller has a reference on it. Another reference may be a fault's that
 * found the page in the table and will map it after: were the page taken out,
 * that mapping would keep a frame that no later write of the file reaches
 * (`filemap_disk_written`) and whose store's mark finds no page, so the page
 * stays, as Linux's __remove_mapping leaves a folio that anything but the page
 * cache and reclaim holds (folio_ref_freeze, mm/vmscan.c).
 *
 * The table's lock is held, so no fault takes a new reference from the table.
 * The references are read first: the cache may drop its own at any time, and
 * the count then reads too high, never too low, and it takes none on a frame
 * that is in the table already. When the cache turns out not to have the page,
 * they are read again, since it lets a page and its reference go in one hold of
 * its lock: without that the page stayed in the table, unmapped, until the walk
 * of such pages came to it at some later time (`idle_pages`). A frame lent by
 * the cache alone comes to the table by way of `disk_adopt`, which finds the
 * page there or puts it there again. The dirty bit is read after the
 * references, since a fault sets it before it lets its own go.
 */
static int disk_may_take(void *arg, uint32_t pgoff, uintptr_t phys)
{
    const struct filemap *m = arg;
    const struct open_file *real = m->real->ofd;
    uint32_t refs = paging_frame_refs(phys);

    if (refs != 2 &&
        !(refs == 3 && (filecache_holds(vfs_mount_base(real->vmnt), real->ino, pgoff, phys) ||
                        paging_frame_refs(phys) == 2))) {
        return 0;
    }
    return !frame_pinned(phys) && !dshare_stored(m->ds, pgoff);
}

/** Take the frame `phys`, page `pgoff` of the disk file of `m`, which no entry
 * maps and on which the caller has a reference that goes with the call, out of
 * the file's pages and the file cache, when nothing but them holds it
 * (`disk_may_take`), and remember its eviction with the marks `bits`: 1 when
 * the frame went back to the allocator. A page the cache kept would be looked
 * at by reclaim once more before its frame came free, and stay in memory while
 * its neighbours went. */
static int disk_give(struct filemap *m, uint32_t pgoff, uintptr_t phys, uint32_t bits)
{
    const struct open_file *real = m->real->ofd;
    int took = shmem_take(&m->ds->sh, pgoff, phys, disk_may_take, m);

    free_frame(phys);
    if (!took || (paging_unref_left(phys) != 0 &&
                  !filecache_give(vfs_mount_base(real->vmnt), real->ino, pgoff, phys))) {
        return 0;
    }
    lru_remember(dshare_key(m), pgoff, bits);
    return 1;
}

/** Pass over a dirty page of `ds` in a reclaim: the flusher is woken to write
 * it, and a later scan takes it. */
static void disk_leave_dirty(const struct dshare *ds)
{
    writeback_kick_mapped(ds->mnt->dev);
    mem_reclaim_busy();
}

/** `filemap_reclaim` of the frame `phys`, which the first of its entries maps
 * as page `pgoff` of the disk file of `m`, a mapping the caller holds. With no
 * lock of the file, as Linux's shrink_folio_list has the folio's alone: a fault
 * may map the page again behind the walk that unmaps it, and a store mark it,
 * for both of which the page stays (`disk_give`). */
static int disk_reclaim(struct filemap *m, uint32_t pgoff, uintptr_t phys, int *freed)
{
    struct dshare *ds = m->ds;
    uint32_t bits;
    int rc, held;

    if (frame_pinned(phys)) {
        return RMAP_KEEP;
    }
    held = disk_page_hold(ds, pgoff, phys);
    if (held && dshare_stored(ds, pgoff)) {
        free_frame(phys);
        disk_leave_dirty(ds);
        return RMAP_BUSY;
    }
    bits = lru_shadow_bits(phys);
    rc = rmap_unmap_as(phys, paging_take_disk, NULL, held ? NULL : freed);
    if (held && rc == RMAP_UNMAPPED) {
        *freed = disk_give(m, pgoff, phys, bits);
    } else if (held) {
        free_frame(phys);
    }
    return rc;
}

int filemap_reclaim(uintptr_t phys, int *freed)
{
    struct disk_probe p;
    uint32_t bits;
    int rc;

    *freed = 0;
    p.m = NULL;
    p.pgoff = 0;
    p.uncached = 0;
    p.key = 0;
    rc = rmap_unmap_as(phys, disk_probe, &p, NULL);
    if (p.m) {
        rc = disk_reclaim(p.m, p.pgoff, phys, freed);
        walk_put(p.m);
        return rc;
    }
    if (rc == RMAP_BUSY || !p.uncached) {
        return rc == RMAP_BUSY ? RMAP_BUSY : -1;
    }
    bits = lru_shadow_bits(phys);
    rc = rmap_unmap(phys, freed);
    if (*freed && mem_reclaim_tiny()) {
        lru_remember(p.key, p.pgoff, bits);
    }
    return rc;
}

void filemap_pin_dirty(struct vm_file *f, uint32_t pgoff)
{
    struct filemap *m = (struct filemap *)f;

    if (!f || f->share != filemap_share_disk || !filemap_writes(m)) {
        return;
    }
    if (dshare_mark(m->ds, pgoff) != 0) {
        klog(KLOG_WARN, "mm", "shared mapping: inode %u: page %u: a device's stores lost",
             (unsigned)m->ds->ino, (unsigned)pgoff);
    }
}

/** What `filemap_file_truncated` unmaps of a file on `maps`: the pages from
 * `first` on of the file `ino` of the base mount `mnt`. */
struct file_cut {
    const struct vfs_mount *mnt;
    uint64_t ino;
    uint32_t first;
};

/** Whether `m`, a mapping on `maps`, is of the file `c` names. */
static int cut_names(const struct file_cut *c, const struct filemap *m)
{
    const struct open_file *ofd = m->real->ofd;

    return ofd && ofd->vmnt && ofd->ino == c->ino && vfs_mount_base(ofd->vmnt) == c->mnt;
}

/** The part of the region `r` that maps its file's pages from `first` on, in
 * `*lo` and `*hi`: 1, or 0 when it maps none. */
static int part_from(const vma_t *r, uint32_t first, uintptr_t *lo, uintptr_t *hi)
{
    uintptr_t pages = (r->end - r->start) / PAGE_SIZE;

    if (r->pgoff < first && pages <= first - r->pgoff) {
        return 0;
    }
    *lo = r->pgoff < first ? r->start + (uintptr_t)(first - r->pgoff) * PAGE_SIZE : r->start;
    *hi = r->end;
    return 1;
}

/** The `paging_zap_where` match of `maps_cut`, whose `struct file_cut` `arg`
 * is. */
static int file_cut_match(const vma_t *r, void *arg, uintptr_t *lo, uintptr_t *hi)
{
    const struct file_cut *c = arg;

    return r->file && r->file->release == filemap_release && r->file->fill == filemap_fill &&
           cut_names(c, (const struct filemap *)r->file) && part_from(r, c->first, lo, hi);
}

/** Take the pages from `first` on of the file `ino` of `mnt` out of its
 * mappings on `maps`, private copies among them, as Linux's
 * truncate_pagecache does for every file (mm/truncate.c:785). No table names
 * these pages, so when there is such a mapping every process is walked
 * (`paging_zap_where`). The file has its new size, so that a fault reads none
 * of them again. */
static void maps_cut(const struct vfs_mount *mnt, uint64_t ino, uint32_t first)
{
    const struct filemap *m;
    struct file_cut c;
    uint32_t flags;

    c.mnt = vfs_mount_base(mnt);
    c.ino = ino;
    c.first = first;
    flags = spin_lock_irqsave(&maps_lock);
    for (m = maps; m && !cut_names(&c, m); m = m->next) {
    }
    spin_unlock_irqrestore(&maps_lock, flags);
    if (m) {
        paging_zap_where(file_cut_match, &c);
    }
}

void filemap_file_truncated(const struct vfs_mount *mnt, uint64_t ino, uint64_t size)
{
    struct dshare *ds = dshare_get(mnt, ino);
    uint32_t first = (uint32_t)((size + PAGE_SIZE - 1) / PAGE_SIZE);

    if (ds) {
        disk_reads_void(ds, size, ~(uint64_t)0);
        (void)shmem_truncate(&ds->sh, size);
        (void)dshare_unmark_from(ds, first);
        dshare_unref(ds);
    } else {
        maps_cut(mnt, ino, first);
    }
}

/* The walk takes write access before the bytes go, so that a store which comes
 * after them waits in `mkwrite` for the file's lock, and is then one into the
 * longer file. */
void filemap_file_grows(struct vfs_mount *mnt, void *node, uint64_t to)
{
    struct dshare *ds;
    struct vfs_stat st;
    uint32_t i, in, flags;
    uintptr_t phys;

    if (dshare_count == 0 || vfs_getattr(mnt, node, &st) != 0 || to <= st.size) {
        return;
    }
    in = (uint32_t)(st.size % PAGE_SIZE);
    ds = in != 0 ? dshare_get(mnt, st.ino) : NULL;
    if (!ds) {
        return;
    }
    i = (uint32_t)(st.size / PAGE_SIZE);
    phys = ds->stores ? disk_page_get(&ds->sh, i) : 0;
    if (phys) {
        uint8_t *page;

        paging_wrprotect_spaces(&ds->spaces, i, i + 1u);
        page = kmap_cpu(phys, &flags);
        k_memset(page + in, 0, PAGE_SIZE - in);
        kunmap_cpu(page, flags);
        free_frame(phys);
    }
    dshare_unref(ds);
}

void filemap_file_zeroed(const struct vfs_mount *mnt, uint64_t ino, uint64_t off, uint64_t len)
{
    struct dshare *ds = dshare_get(mnt, ino);

    if (ds) {
        disk_reads_void(ds, off, off + len);
        (void)shmem_punch(&ds->sh, off, len); /* which fails for a page in swap alone */
        dshare_unref(ds);
    }
}

int filemap_sync_file(const struct open_file *ofd)
{
    return filemap_write_file(ofd->vmnt, ofd->ino);
}

int filemap_write_file(const struct vfs_mount *mnt, uint64_t ino)
{
    struct dshare *ds = dshare_get(mnt, ino);
    int rc;

    if (!ds) {
        return 0;
    }
    rc = dshare_sync(ds, 0, 0xFFFFFFFFu, NULL, 0);
    dshare_unref(ds);
    return rc;
}

/* A walk of every record: the bucket it is in and the number below which
 * the records of that bucket are still to come. It holds no lock between
 * two records, so a record made meanwhile may be passed by. */
struct dshare_walk {
    uint32_t bucket;
    uint64_t below;
};

#define DSHARE_WALK_ALL {0, ~(uint64_t)0}

/** The next record of the walk `w`, kept in memory for the caller's
 * `dshare_unref`, or NULL at the end. A bucket's records are in falling
 * order of their numbers, so the walk goes on from one that has left its
 * bucket since. A record in a bucket keeps its base mount's file system in
 * use, and an unmount takes the last out before the mount's own record goes,
 * a grace period later: so a caller that does not know the mount for one that
 * stays enters it in the RCU read section of this call. */
static struct dshare *dshare_walk_next(struct dshare_walk *w)
{
    struct dshare *ds = NULL;
    uint32_t flags = spin_lock_irqsave(&dshare_lock);

    for (; w->bucket < DSHARE_BUCKETS; w->bucket++, w->below = ~(uint64_t)0) {
        for (ds = dshares[w->bucket]; ds && ds->made >= w->below; ds = ds->next) {
        }
        if (ds) {
            w->below = ds->made;
            ds->refs++;
            break;
        }
    }
    spin_unlock_irqrestore(&dshare_lock, flags);
    return ds;
}

/*
 * The pages of a disk file that no entry maps any more stay in the file's table
 * while another mapping of the file lives, as after the unmap of a window over
 * a large file, or the end of one of the processes that map a library. They are
 * on none of the page lists, which hold what an entry maps (lru.h), so that
 * `filemap_reclaim` never sees them, where Linux's page cache has them on its
 * lists as any other folio. Reclaim has a source of their own for them, which
 * walks the tables (`filemap_scan`).
 */

/* Where the walk goes on, for the one pass that is under way (`idle_walking`)
 * or the next. */
struct idle_walk {
    struct dshare_walk records; /* the records still to come */
    uint64_t made;              /* the number of the one it is in */
    int found;                  /* this round over the records took a page or had to leave one */
    uint64_t begun;             /* `idle_changes` at the round's start */
};
static struct idle_walk idle_next = {DSHARE_WALK_ALL, 0, 1, 0};
static int idle_walking; /* a pass is under way; under `dshare_lock` */

/** The frames whose last entry went: without a new one no page has become one
 * that no entry maps. */
static uint64_t idle_changes(void)
{
    struct lru_counts c;

    lru_counts(&c);
    return c.unmapped;
}

/** Take page `pgoff` of the disk file of `m`, which was the frame `phys` and
 * which no entry maps, out of the file's pages when it is clean, for
 * `idle_pages`: 1 when its frame came back. */
static int idle_page(struct filemap *m, uint32_t pgoff, uintptr_t phys)
{
    struct dshare *ds = m->ds;

    if (!disk_page_hold(ds, pgoff, phys)) {
        return 0;
    }
    if (dshare_stored(ds, pgoff)) {
        if (!mem_reclaim_group() || !mem_frame_protected(phys)) {
            disk_leave_dirty(ds);
        }
    } else if (!frame_pinned(phys) && !mem_frame_protected(phys)) {
        return disk_give(m, pgoff, phys, lru_shadow_bits(phys));
    }
    free_frame(phys);
    return 0;
}

/** Take the clean pages no entry maps out of the pages of the disk file of `m`,
 * with no lock of the file, from the place `at`, until `want` frames came
 * back or `*looks` entries were looked at. A page that reclaim passes over
 * (`mem_frame_protected`) stays, and a dirty one is left to the flusher, which
 * is woken for it unless a group reclaims and the page is another's. With
 * `fresh`, the caller's round comes to the file only now, and what a walk under
 * way has seen of it says nothing of this round. Returns the frames that came
 * back, with the page of `at` 0 at the walk's end. */
static uint32_t idle_pages(struct filemap *m, struct filemap_place *at, int fresh, uint32_t want,
                           uint32_t *looks)
{
    struct dshare *ds = m->ds;
    uint32_t freed = 0, page = at->page;
    uintptr_t phys = 1;

    if (page == 0) {
        at->left = ds->sh.held;
    }
    at->found = page == 0 ? 0 : at->found || fresh;
    while (freed < want && at->left != 0 && (phys = shmem_next(&ds->sh, &page, looks)) != 0) {
        if (!rmap_mapped(phys)) { /* the page lists have the others */
            at->found = 1;
            freed += (uint32_t)idle_page(m, page, phys);
        }
        at->left--;
        page++;
    }
    at->page = at->left == 0 || (phys == 0 && page >= ds->sh.npages) ? 0 : page;
    return freed;
}

/** A mapping of the record `ds`, held (`holds`) until `walk_put`, through which
 * reclaim reaches the file, since it keeps the file's node; or NULL for a
 * record with none, which has the dirty pages its last one left, and goes with
 * them. A mapping on the record's list has its own hold still, since its
 * release takes it off first. */
static struct filemap *idle_mapping(struct dshare *ds)
{
    uint32_t flags = spin_lock_irqsave(&dshare_lock);
    struct filemap *m = ds->first;

    if (m) {
        ref_get(&m->holds);
    }
    spin_unlock_irqrestore(&dshare_lock, flags);
    return m;
}

/** `idle_pages` of the record `ds` for the machine's walk `w`, through one of
 * its mappings (`idle_mapping`). `*more` is set when the walk of its pages has
 * not come to its end. */
static uint32_t idle_record(struct dshare *ds, struct idle_walk *w, uint32_t want, uint32_t *looks,
                            int *more)
{
    struct filemap *m = idle_mapping(ds);
    uint32_t freed;

    *more = 0;
    if (!m) {
        return 0;
    }
    freed = idle_pages(m, &ds->idle, ds->made != w->made, want, looks);
    *more = ds->idle.page != 0;
    w->found |= ds->idle.found;
    w->made = ds->made;
    walk_put(m);
    return freed;
}

/** One pass, from where the last one ended. `*ended` is set by the pass that
 * ends a round over the records, and `*same` when that round found nothing to
 * take and no page lost its last entry during it. Passes go one at a time,
 * since they share the places where the walk goes on, and one that finds
 * another under way ends at once.
 */
uint32_t filemap_scan(uint32_t want, uint32_t scan, uint32_t *scanned, int *ended, int *same)
{
    static const struct dshare_walk all = DSHARE_WALK_ALL;
    uint32_t looks = scan, freed = 0, flags;
    struct idle_walk w;
    struct dshare *ds;
    int more;

    *ended = 0;
    *same = 0;
    flags = spin_lock_irqsave(&dshare_lock);
    if (idle_walking) {
        spin_unlock_irqrestore(&dshare_lock, flags);
        *scanned = 1;
        return 0;
    }
    idle_walking = 1;
    w = idle_next;
    spin_unlock_irqrestore(&dshare_lock, flags);
    while (freed < want && looks != 0) {
        ds = dshare_walk_next(&w.records);
        if (!ds) {
            *ended = 1;
            *same = !w.found && w.begun == idle_changes();
            w.records = all;
            w.made = 0;
            w.found = 0;
            w.begun = idle_changes();
            break;
        }
        freed += idle_record(ds, &w, want - freed, &looks, &more);
        if (more) {
            w.records.below = ds->made + 1u; /* the rest of its table */
        }
        looks -= looks != 0;
        dshare_unref(ds);
    }
    flags = spin_lock_irqsave(&dshare_lock);
    idle_next = w;
    idle_walking = 0;
    spin_unlock_irqrestore(&dshare_lock, flags);
    *scanned = scan - looks;
    return freed;
}

/** A hand of zeros begins with the first record. Threads that reclaim for one
 * group at a time each walk from where the hand stands, and the last to end
 * says where it stands next: the pages between are the same group's, which
 * another has looked at. */
uint32_t filemap_scan_group(struct filemap_hand *hand, uint32_t want, uint32_t scan,
                            uint32_t *scanned, int *ended)
{
    uint32_t looks = scan, freed = 0, flags;
    struct dshare_walk w;
    struct filemap_hand h;
    struct filemap *m;
    struct dshare *ds;

    *ended = 0;
    flags = spin_lock_irqsave(&dshare_lock);
    h = *hand;
    spin_unlock_irqrestore(&dshare_lock, flags);
    w.bucket = h.bucket;
    w.below = h.below != 0 ? h.below : ~(uint64_t)0;
    while (freed < want && looks != 0) {
        ds = dshare_walk_next(&w);
        if (!ds) {
            *ended = 1;
            w.bucket = 0;
            w.below = ~(uint64_t)0;
            break;
        }
        if (h.made != ds->made) {
            h.made = ds->made;
            h.at.page = 0;
        }
        m = idle_mapping(ds);
        if (m) {
            freed += idle_pages(m, &h.at, 0, want - freed, &looks);
            walk_put(m);
        } else {
            h.at.page = 0;
        }
        if (h.at.page != 0) {
            w.below = ds->made + 1u; /* the rest of its table */
        }
        looks -= looks != 0;
        dshare_unref(ds);
    }
    h.bucket = w.bucket;
    h.below = w.below;
    flags = spin_lock_irqsave(&dshare_lock);
    *hand = h;
    spin_unlock_irqrestore(&dshare_lock, flags);
    *scanned = scan - looks;
    return freed;
}

int filemap_sync_mount(struct vfs_mount *mnt)
{
    struct dshare_walk w = DSHARE_WALK_ALL;
    struct dshare *ds;
    int rc = 0;

    while ((ds = dshare_walk_next(&w)) != NULL) {
        if (ds->mnt == mnt) {
            int err = dshare_sync(ds, 0, 0xFFFFFFFFu, NULL, 0);

            rc = rc == 0 ? err : rc;
        }
        dshare_unref(ds);
    }
    return rc;
}

/* The file's lock is not taken: the caller may hold another file's, and
 * nothing else can reach the marks. A fault, a pin's release and the last
 * release need a mapping, a truncation a description or a name, and a pass
 * the writer, which is taken off in the hold that finds none running. A
 * pass that runs puts the node at its end, which comes here again. */
void filemap_evict_unlinked(struct vfs_mount *mnt, uint64_t ino, void *node)
{
    struct dshare *ds = dshare_get(mnt, ino);
    struct vfs_ref file;
    void *handle = NULL;
    uint32_t flags;

    if (!ds) {
        return;
    }
    flags = spin_lock_irqsave(&dshare_lock);
    if (ds->wr_handle && ds->wr_node == node && ds->sh.maps == 0 && ds->passes == 0) {
        handle = dshare_take_off(ds, &file);
    }
    spin_unlock_irqrestore(&dshare_lock, flags);
    if (handle) {
        (void)dshare_unmark_from(ds, 0);
        dshare_let_writer(ds, handle, &file);
    }
    dshare_unref(ds);
}

/** Whether the flusher `own` writes the pages of `ds`, whose mount an RCU read
 * section keeps. */
static int dshare_by(const struct dshare *ds, const struct writeback_own *own)
{
    const block_device_t *dev = ds->mnt->dev;

    return (dev ? dev->own : NULL) == own;
}

/** Write the marked pages of every record, or, when `volume` is not NULL, of
 * those on the file system of that base mount alone, or, when `own` is not
 * NULL, of those of the flusher `*own`. One whose mount an unmount lets nobody
 * enter is, with `wait`, looked at again once that unmount has ended, with
 * neither the record nor any mount held meanwhile, and otherwise passed over,
 * as it is when a SIGKILL ends the wait. Returns whether one was, with the
 * first failure of the writes, or 0, in `*rc`. */
static int dshare_write_all(int wait, const struct vfs_mount *volume,
                            const struct writeback_own *const *own, int *rc)
{
    struct dshare_walk w = DSHARE_WALK_ALL;
    struct vfs_ending end;
    struct dshare *ds;
    int passed = 0;

    *rc = 0;
    for (;;) {
        uint64_t made;
        int refused, mine;

        rcu_read_lock();
        ds = dshare_walk_next(&w);
        mine = ds && (!volume || ds->volume == volume) && (!own || dshare_by(ds, *own));
        refused = mine && vfs_enter_sync(ds->mnt, &end) != 0;
        rcu_read_unlock();
        if (!ds) {
            return passed;
        }
        if (!mine) {
            dshare_unref(ds);
            continue;
        }
        made = ds->made;
        if (!refused) {
            *rc = vfs_sync_told(*rc, dshare_sync(ds, 0, 0xFFFFFFFFu, NULL, 0));
            vfs_leave_own(ds->mnt);
        }
        dshare_unref(ds);
        if (refused && end.mnt) {
            if (wait && vfs_ending_wait(&end) == 0) {
                w.below = made + 1;
            } else {
                passed = 1;
            }
        }
    }
}

int filemap_sync_all(struct vfs_mount *asked)
{
    int rc;

    (void)dshare_write_all(1, asked ? vfs_sync_base(asked) : NULL, NULL, &rc);
    return rc;
}

int filemap_writeback_all(void)
{
    int rc;

    return dshare_write_all(0, NULL, NULL, &rc);
}

int filemap_writeback_by(const struct writeback_own *own)
{
    int rc;

    return dshare_write_all(0, NULL, &own, &rc);
}

/**
 * End the records of the files of `mnt`, a base mount that nothing holds
 * any more, at its unmount: each is written in one pass, a page whose write
 * fails is dropped (`dshare_drop`), and the record lets its writer go and
 * is freed, as Linux writes a file system's dirty pages at the shutdown of
 * its last active reference and evicts what failed (generic_shutdown_super,
 * fs/super.c:466-471, 618, 624). No mapping can be left, since each holds a
 * description, which holds the base, and no other pass can run, since the
 * flusher's and sync(2)'s enter the mount first (`filemap_sync_all`) and the
 * unmount has drained those. Called by the unmount after its operations
 * drained and before the file system is written; no step of the unmount
 * after this one can fail and return the mount to active (`unmount_mount`),
 * so the dropped stores never belong to a live mount. May sleep.
 */
void filemap_unmount(struct vfs_mount *mnt)
{
    struct dshare_walk w = DSHARE_WALK_ALL;
    struct dshare *ds;

    while ((ds = dshare_walk_next(&w)) != NULL) {
        if (ds->mnt == mnt && ds->writers == 0) {
            (void)dshare_pass(ds, 0, ds->sh.npages);
            if (dshare_dirty(ds) != 0) {
                dshare_drop(ds);
            }
            dshare_settle(ds);
        }
        dshare_unref(ds);
    }
}

int filemap_msync(struct vm_file *f, int flush)
{
    struct filemap *m = (struct filemap *)f;

    return f->share == filemap_share_disk ? dshare_sync(m->ds, 0, 0xFFFFFFFFu, m, flush) : 0;
}

/* The name /proc/PID/maps gives shared anonymous memory, Linux's for the
 * shmem file shmem_zero_setup makes (mm/shmem.c:5383). */
static const char anon_shared_name[] = "/dev/zero (deleted)";

struct vm_file *filemap_anon_shared(void)
{
    struct filemap *m = kzalloc(sizeof(*m));
    char *path = m ? kmalloc(sizeof(anon_shared_name)) : NULL;

    if (!path) {
        kfree(m);
        return NULL;
    }
    k_memcpy(path, anon_shared_name, sizeof(anon_shared_name));
    m->vf.path = path;
    m->vf.refs = 1;
    m->vf.regions = 1;
    m->vf.share = filemap_share;
    m->vf.around = filemap_around;
    m->vf.release = filemap_release;
    m->sh = &m->own;
    shmem_init(&m->own);
    m->own.maps = 1;
    shmem_set_swap(&m->own, 1);
    m->anon_ino = tmpfs_new_ino(vfs_memfd_mount());
    return &m->vf;
}

/** What `filemap_shmem_cut` unmaps of a disk file: the pages of `sh` from
 * `first`. */
struct shmem_cut {
    const struct shmem *sh;
    uint32_t first;
};

/** The `paging_zap_where` match of `filemap_shmem_cut`: the part of the
 * region `r` that maps the cut pages of `arg`, a `struct shmem_cut`. */
static int shmem_cut_match(const vma_t *r, void *arg, uintptr_t *lo, uintptr_t *hi)
{
    const struct shmem_cut *c = arg;

    return r->file && r->file->share == filemap_share_disk &&
           ((const struct filemap *)r->file)->sh == c->sh && part_from(r, c->first, lo, hi);
}

void filemap_shmem_cut(struct shmem *sh, uint32_t first)
{
    struct shmem_cut c;

    if (!sh->disk) {
        paging_cut_spaces(&sh->spaces, first);
        return;
    }
    c.sh = sh;
    c.first = first;
    paging_zap_where(shmem_cut_match, &c);
}
