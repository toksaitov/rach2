/*
 * shmem: the bytes of a file kept in memory, for a tmpfs file, shared
 * anonymous memory and the pages that shared mappings of a disk file map.
 *
 * The pages of a tmpfs file, a memfd, a System V segment and shared
 * anonymous memory are swap-backed, as Linux's shmem pages are: reclaim
 * may write one to swap (swap.h) and put the swap entry of its slot in the
 * table in place of its frame, and the next read, write or fault brings it
 * back. Such a table is `swap`. Once swap is set up, each frame of one sits
 * on the anonymous page lists (lru.h) whether or not a process maps it, and
 * the kernel knows the table and page of each, so that reclaim finds them
 * from the frame (`shmem_reclaim`). A page is written to swap only when
 * nothing holds its frame but the table and the entries that map it, which
 * reclaim takes first; a frame a device or a driver holds stays. The pages
 * of a disk file and of a driver's object never go to swap.
 */
#ifndef _SHMEM_H_
#define _SHMEM_H_

#include "../lib/kdef.h"
#include "../lib/kint.h"
#include "../lib/spinlock.h"
#include "vm.h"

/* The pages one leaf of a table reaches: a page of entries. */
#define SHMEM_LEAF 1024u

/*
 * A count of the pages that files hold against a limit, which a tmpfs mount
 * keeps for its files; a limit of 0 is none. Both are as wide as the frame
 * counts, so a mount on x86-64 may hold more than 16 TiB of pages. A quota
 * with `cap` reads its limit from it at each page taken instead, 0 then
 * meaning no room: memfd_secret's count of a user's pages, against the
 * RLIMIT_MEMLOCK of the process that touches one.
 */
struct shmem_quota {
    size_t used;
    size_t limit;
    size_t (*cap)(void);
};

/*
 * The policy mbind gave the pages [start, end) of a file in memory, Linux's
 * shared policy of a shmem inode: it belongs to the pages and not to a
 * mapping, so that every mapping of them in every process reads it, and it
 * stays when the last mapping goes. A file's records are in page order and
 * apart (mempolicy.c); `pol` is a copy, whose `refs` nothing reads.
 */
struct shmem_policy {
    struct shmem_policy *next;
    uint32_t start, end;
    struct vm_policy pol;
};

/* `cut` of a guard while no truncation of its table runs. */
#define SHMEM_NO_CUT 0xFFFFFFFFu

/*
 * What lets a fault find a page of a disk file's table without the file's
 * lock (`shmem_lend`), as Linux's filemap_map_pages finds a folio under RCU.
 * `lock` is held for each change of what such a fault reads: the directory
 * and its length, a leaf's place in it, and an entry. A page therefore leaves
 * the table for reclaim in the hold that counts its references (`shmem_take`).
 * A truncation instead sets `cut`, the first page it frees, before it unmaps
 * any, and clears it when they have gone: no fault finds a page from `cut` on,
 * so their entries and leaves go without the lock.
 *
 * The lock is taken with interrupts off after the file's lock and the big
 * lock, and before the file cache's and the frames'. Nothing is allocated or
 * freed under it.
 */
struct shmem_guard {
    struct spinlock lock;
    uint32_t cut;
};

/*
 * The bytes of a file kept in memory: a table of frames, one per page, a page
 * allocated when it is first written or mapped, and a size. A tmpfs file and
 * the memory of a shared anonymous mapping are one each. The table is a
 * directory of leaves of SHMEM_LEAF entries, a leaf made when a page in its
 * span is, so a hole costs nothing and a file reaches SHMEM_MAX_SIZE without
 * one array of that length. The table holds one reference to each frame, and
 * a shared mapping holds one more for every page it maps. `maps` counts the
 * mappings (filemap.c) that map the memory, and while it is not 0 a
 * truncation takes the pages it frees out of them first, so that a mapping
 * never keeps a page the file no longer has. `policies` are the policies
 * mbind gave its pages, which a truncation leaves and `shmem_free` frees.
 */
struct shmem {
    uintptr_t **leaves; /* the directory: each leaf's frames, NULL for none */
    uint32_t nleaves;   /* the directory's length */
    uint32_t npages;    /* the pages the directory reaches, nleaves leaves' */
    uint32_t held;      /* the frames the table holds */
    /* The file's size in bytes. */
    uint64_t size;
    uint32_t maps;             /* the mappings of it, which a truncation reaches */
    struct shmem_guard *guard; /* its owner's, for `shmem_lend`, or NULL */
    struct shmem_quota *quota; /* the count its pages are held against, or NULL */
    struct shmem_policy *policies;
    /* The pages it has charged to the committed memory (`vm_commit_pages`),
     * which `shmem_free` gives back: its size, charged when it was made
     * (`shmem_commit`), or with `commit_each` set, each page the table
     * holds, charged as the table takes it, as Linux charges a shmem file
     * with VM_NORESERVE (shmem_acct_blocks). */
    uint32_t commit;
    uint8_t commit_each;
    uint8_t swap;   /* its pages may go to swap (`shmem_set_swap`) */
    uint8_t locked; /* SHM_LOCK: they stay in memory meanwhile */
    /* Of the entries, those that name a slot of swap in place of a frame;
     * the quota and the commit count them as pages still. */
    uint32_t swapped;
    /* Swapoff's hold while it reads its pages back, which a free waits
     * for, and the mark of the pass that last read them. */
    uint32_t unuse;
    uint32_t unuse_mark;
    struct shmem *swap_prev, *swap_next; /* the tables that are `swap` */
};

/** Whether the quota of `sh` has no room for another page, which a mapping
 * that touches a page it lacks answers with SIGBUS, as Linux does. */
int shmem_quota_full(const struct shmem *sh);

/**
 * Charge `pages` to the committed memory for `sh`, which holds no page, as
 * Linux's shmem_acct_size charges the size of shared anonymous memory and
 * of a System V segment when it is made, in place of a charge for each
 * page: 0, or -ENOMEM when the overcommit policy refuses it (commit.h).
 */
int shmem_commit(struct shmem *sh, uint32_t pages);

/**
 * Let the pages of `sh`, which holds none yet, go to swap, or not with
 * `on` 0: a tmpfs file's but memfd_secret's, and shared anonymous memory's.
 * Under the big lock.
 */
void shmem_set_swap(struct shmem *sh, int on);

/** Read `count` bytes at `off` into `buf`, a hole as zeros, a page in swap
 * read back first, which may sleep: the bytes read, fewer at the end of the
 * data, or -EIO when no temporary mapping was free or a page could not be
 * read from swap before a byte was read, -ENOMEM when no frame could be had
 * for it. */
int32_t shmem_read(struct shmem *sh, void *buf, uint32_t count, uint64_t off);

/** Write `count` bytes of `buf` at `off`, growing the size, a page in swap
 * read back first: the bytes written, fewer when a page could not be had
 * or mapped part way; -ENOSPC when none could be written, -EIO when the
 * first page could not be read from swap, and -EFBIG for a range that
 * passes SHMEM_MAX_SIZE. */
int32_t shmem_write(struct shmem *sh, const void *buf, uint32_t count, uint64_t off);

/**
 * Set the size, freeing the pages past it, which it first takes out of
 * every region that maps them (`filemap_shmem_cut`), and their slots of
 * swap. The part of the last page past the new end is zeroed in its frame
 * before any page goes, so that it reads as zeros if the file grows again,
 * as Linux's shmem_undo_range zeroes its partial folio; for a smaller size
 * a page in swap is read back for it first, which may sleep, while past an
 * end that grows or stays the bytes were past the old end too. 0; -EFBIG
 * past SHMEM_MAX_SIZE; or -ENOMEM or -EIO, with nothing changed, when that
 * page could not be read back, since its slot would keep the old bytes for
 * a read past the end after a growth.
 */
int shmem_truncate(struct shmem *sh, uint64_t size);

/** The frame of page `pgoff`, allocated zeroed when there is none and read
 * back when it is in swap, which may sleep, with a reference taken for the
 * caller's mapping; 0 when no frame can be had, the quota has no room, the
 * page could not be read, or it lies at or past SHMEM_MAX_SIZE. */
uintptr_t shmem_map_page(struct shmem *sh, uint32_t pgoff);

/**
 * `shmem_map_page` with the reason of a failure: 0 with `*phys` the frame
 * and a reference taken, 1 the same when the page was read from swap, which
 * a fault counts as major; -ENOSPC when the quota or the table has no room,
 * -ENOMEM when no frame could be had, -EIO when swap could not be read.
 */
int shmem_get_page(struct shmem *sh, uint32_t pgoff, uintptr_t *phys);

/** The frame of page `pgoff` if the memory has one, else 0, a page in swap
 * among the 0s; nothing is allocated and no reference is taken. */
uintptr_t shmem_resident(const struct shmem *sh, uint32_t pgoff);

/**
 * Lend the frames of the `count` pages from `first` that the table has, each
 * in `phys[i]` with a reference for a mapping, with 0 for each other page;
 * but none when the table lacks page `first + need`. Returns the pages lent,
 * 0 for a table with no guard. It takes the guard's lock alone and does not
 * sleep; the caller keeps `sh` alive. The page may be past the file's new end
 * while a truncation has yet to reach the table, and a truncation may unmap
 * it before the caller maps it.
 */
uint32_t shmem_lend(struct shmem *sh, uint32_t first, uint32_t count, uint32_t need,
                    uintptr_t *phys);

/** The entries of the inclusive range [first, last] that name a slot of
 * swap, without visiting absent leaves, for a mapping's Swap in smaps. */
uint64_t shmem_swapped_in(const struct shmem *sh, uint32_t first, uint32_t last);

/** Count resident pages in the inclusive range [first, last], without
 * visiting absent leaves. The caller keeps `sh` alive; the walk offers
 * scheduling between leaves and keeps no pointer across those points. */
uint64_t shmem_count(const struct shmem *sh, uint32_t first, uint32_t last);

/** Whether the table has the leaf that holds page `pgoff`, so that
 * `shmem_adopt` of the page allocates nothing and changes only its entry
 * and the counts, leaving the arrays a reader walks where they are. */
int shmem_has_leaf(const struct shmem *sh, uint32_t pgoff);

/** Make `phys`, a frame the caller filled, page `pgoff` unless the memory
 * has one by now; the table takes the caller's reference, and the caller's
 * frame is given back when another is there. Returns the page's frame with
 * a reference taken for the caller's mapping, or 0, with the caller's frame
 * given back, when the table cannot reach the page. */
uintptr_t shmem_adopt(struct shmem *sh, uint32_t pgoff, uintptr_t phys);

/**
 * Take page `pgoff` out of the table when it holds the frame `phys`, the
 * table's reference passing to the caller, as reclaim evicts a file's clean
 * page: 1, or 0 with nothing changed. The caller holds the file's lock and
 * the big lock, as a truncation does, and the lock of the table's guard since
 * before it counted the frame's references, so that no fault and no reader of
 * the table meets the page meanwhile.
 */
int shmem_take(struct shmem *sh, uint32_t pgoff, uintptr_t phys);

/** Give every page of [off, off + len) a frame, zeroed where there was none,
 * as fallocate(2) does, and leave the size as it is; 0, or -ENOSPC when a
 * frame or the quota's room runs out, or -EFBIG past SHMEM_MAX_SIZE. */
int shmem_allocate(struct shmem *sh, uint64_t off, uint64_t len);

/** Make [off, off + len) read as zeros, as a punched hole does: a page it
 * covers whole is freed while no mapping maps the memory and zeroed in place
 * while one does, and the parts of the pages at its ends are zeroed. A page
 * in swap covered whole gives its slot back; one at an end is read back
 * first, which may sleep. The walk passes over a leaf the table does not
 * have whole. 0, or -ENOMEM or -EIO when a page at an end could not be read
 * back, the pages before it made zeros already. */
int shmem_punch(struct shmem *sh, uint64_t off, uint64_t len);

/** Free every page, its slot of swap and the policies of the pages; the
 * size is 0 after. Nothing here sleeps; a table that is `swap` is freed
 * by `shmem_free_yielding`, which waits for a swapoff that reads it. */
void shmem_free(struct shmem *sh);

/**
 * Free as `shmem_free` does, giving way to the big lock's waiters and the
 * tick's switch after each leaf of SHMEM_LEAF pages (`sched_give_way`), for
 * a caller that may sleep and whose `sh` no other thread reaches. There are
 * three: tmpfs, for a file that has lost its last name and its last hold,
 * `filemap_release`, for shared anonymous memory's own pages once the
 * mapping is off its list and its last region is gone, and the i915
 * object's free by the holder that took the GEM lock, for the free or
 * before it.
 */
void shmem_free_yielding(struct shmem *sh);

/* ---- swap, for swap.c, lru.c and procfs ---- */

/**
 * Write the frame `phys` to swap when it is a page of a table that is
 * `swap`, for reclaim's scan of the inactive anonymous list: every entry
 * that maps it is taken (`paging_take_shmem`), it goes to the swap cache
 * with a new slot, and the table names the slot in its place; the swap
 * writer writes it and frees it later, so `*freed` stays 0. Returns
 * RMAP_UNMAPPED, RMAP_BUSY, RMAP_KEEP for a frame of no such table, one
 * that something else holds, or no free slot, or RMAP_LOCKED for a locked
 * table or region. Under the big lock; nothing here sleeps.
 */
int shmem_reclaim(uintptr_t phys, int *freed);

/**
 * Make the table of the owner of each frame and put on the anonymous page
 * lists every frame the tables that are `swap` hold, once, when swap is
 * first set up (`swap_setup`): 0 or -ENOMEM, after which no shmem page goes
 * to swap. Takes the big lock.
 */
int shmem_swap_setup(size_t frames);

/**
 * Read back every page of a table that is `swap` whose slot is on the area
 * `area`, for swapoff: 0, -EINTR on a signal, -ENOMEM or -EIO. Sleeps;
 * takes the big lock, and lets it go after every 16 pages read back and
 * every leaf scanned (`bkl_mem_break`). The caller holds no other lock but
 * a mutex.
 */
int shmem_swap_unuse(int area);

/* What /proc/meminfo counts: the frames tables that are `swap` hold,
 * Linux's Shmem, and their entries in swap. */
struct shmem_counts {
    size_t resident;
    size_t swapped;
};

/** Read the counts. Any context. */
void shmem_counts(struct shmem_counts *c);

/* The largest size a file in memory may have, the last page a 32-bit page
 * index reaches, as Linux's tmpfs has it on i386: 16 TiB less a page. */
#define SHMEM_MAX_SIZE 0xFFFFFFFF000ull

#endif /* _SHMEM_H_ */
