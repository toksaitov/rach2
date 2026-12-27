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
 *
 * Each table has a spinlock (`lock`), which every function here takes for
 * itself, so that a fault, a read, a write, a truncation and reclaim may
 * meet on one file with no other lock in common. A frame a function gives
 * without a reference stays only while the caller keeps the table from
 * changing by a lock of its own.
 */
#ifndef _SHMEM_H_
#define _SHMEM_H_

#include "../lib/kdef.h"
#include "../lib/kint.h"
#include "vm.h"

/* The entries of a node of a table, and so the pages one leaf reaches, as
 * Linux's xarray has 64 slots in a node (XA_CHUNK_SIZE): a node is one block
 * of the heap, 512 bytes on x86-64 and 256 on i686. */
#define SHMEM_LEAF_BITS 6u
#define SHMEM_LEAF      (1u << SHMEM_LEAF_BITS)

/* The pages a walk of a table looks at before it gives way, a node it finds
 * counting as SHMEM_LEAF of them. */
#define SHMEM_WALK 1024u

/*
 * A count of the pages that files hold against a limit, which a tmpfs mount
 * keeps for its files; a limit of 0 is none. `used` changes in atomic steps,
 * a page at a time, each against the limit it finds, since the files of a
 * mount share the count and no lock. Both are as wide as the frame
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
 * apart (mempolicy.c), under the file's `policy_lock`, as Linux's are under
 * the lock of `struct shared_policy`; each holds a reference to its policy.
 */
struct shmem_policy {
    struct shmem_policy *next;
    uint32_t start, end;
    struct vm_policy *pol;
};

/*
 * The bytes of a file kept in memory: a table of frames, one per page, a page
 * allocated when it is first written or mapped, and a size. A tmpfs file and
 * the memory of a shared anonymous mapping are one each. The table is a tree
 * of nodes of SHMEM_LEAF entries, as Linux's xarray is: a leaf's entries are
 * the pages, another node's the nodes below it, and a level comes on top when
 * a page lies past those the tree reaches. A node is made when a page in its
 * span is and goes with the last one, so a hole costs nothing, a page alone in
 * its span costs at most six small blocks, and no file needs a run of the
 * heap's pages. The table holds one reference to each frame, and
 * a shared mapping holds one more for every page it maps. `maps` counts the
 * mappings (filemap.c) that map the memory. A truncation sets the size first
 * and then takes the pages it frees out of every mapping, so that a mapping
 * never keeps a page the file no longer has: a fault that looks for a page
 * after it finds the new size, and one that had its page before finds the
 * space's count of zaps moved (`paging_cut_spaces`). `policies` are the
 * policies mbind gave its pages, which a truncation leaves and `shmem_free`
 * frees.
 *
 * `lock` is Linux's `i_pages` lock and its folio locks in one: it is over the
 * table and every member but `id`, `quota`, `policies`, `spaces`, `disk`,
 * `swap` and the links and the hold of the list of tables. It is taken with
 * interrupts off, before a page-table lock, the page lists' and swap's, and
 * nothing sleeps under it. The frames and nodes a change needs are made
 * before it is taken, and the entry is looked at again.
 *
 * Reclaim finds a table from a frame with no lock but RCU's read section
 * (`shmem_reclaim`), so the memory of a table that was `swap` is freed only
 * after a grace period (`call_rcu`).
 */
struct shmem {
    struct spinlock lock;
    /* Its number, from `shmem_init` on, which no other table ever has: a
     * futex in a shared mapping is named by it (proc/futex.c), as Linux names
     * one by the inode's i_sequence. */
    uint64_t id;
    uintptr_t *root; /* the top node, which with one level is a leaf; NULL for none */
    uint32_t levels; /* the nodes from the top one to a leaf, both counted */
    uint32_t npages; /* the pages the levels reach, 0 for a table with none */
    uint32_t held;   /* the frames the table holds */
    /* The pages [undone_from, undone_to) that the last `shmem_allocate` to
     * fail passed or made, both 0 for none. Linux frees what such a call made;
     * here it stays, a hole still for the call that asks again. */
    uint32_t undone_from, undone_to;
    /* The file's size in bytes, changed by `shmem_size_set` alone, and read
     * without the lock by `shmem_size`: two words on i686, whose change
     * `size_moves` counts, odd during one. */
    uint64_t size;
    uint32_t size_moves;
    uint32_t maps; /* the mappings of it */
    /* The shared mappings of it through a description open for writing,
     * or SHMEM_SEALED once a seal refuses them (`shmem_map_writable`). */
    uint32_t writable;
    struct shmem_quota *quota;   /* the count its pages are held against, or NULL */
    struct spinlock policy_lock; /* over `policies` alone */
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
    uint8_t disk;   /* a disk file's pages, whose mappings `spaces` lacks */
    /* Of the entries, those that name a slot of swap in place of a frame;
     * the quota and the commit count them as pages still. */
    uint32_t swapped;
    /* The address spaces that may map its pages, which a fault joins before
     * it looks for a page (`cut_spaces` of `struct vm_file`), as Linux
     * reaches a file's mappings through its tree of regions. It has a lock
     * of its own. */
    struct vm_spaces spaces;
    /* The holds of the walks of the tables that are `swap`, which keep it
     * on their list (`shmem_set_swap`), and its links there. Under the
     * list's lock. */
    uint32_t unuse;
    struct shmem *swap_prev, *swap_next;
};

/* `writable` once a seal refuses a new shared writable mapping. */
#define SHMEM_SEALED 0xFFFFFFFFu

/** Make `sh`, in a zeroed record, an empty table with a number of its own,
 * before anything can reach it. */
void shmem_init(struct shmem *sh);

/** Count a mapping of `sh` that comes, or with `on` 0 one that goes. */
void shmem_map_count(struct shmem *sh, int on);

/**
 * Count a shared mapping of `sh` through a description open for writing,
 * before it is made: 0, or -EPERM once a seal refuses one, as Linux's
 * mapping_map_writable. `shmem_unmap_writable` takes the count back.
 */
int shmem_map_writable(struct shmem *sh);
void shmem_unmap_writable(struct shmem *sh);

/** Refuse every later `shmem_map_writable` of `sh`, for a seal of its
 * writes: 0, or -EBUSY with nothing changed while a mapping it counted
 * lives, as Linux's mapping_deny_writable, or while a page is pinned
 * (`frame_pin`), which a device may write though its mapping has gone.
 * Linux waits some 150 ms for such a pin before it answers EBUSY
 * (memfd_wait_for_pins, mm/memfd.c); this answers at once. The caller holds
 * the file's locks, so that one seal comes at a time. */
int shmem_deny_writable(struct shmem *sh);

/** Make `size` the size of `sh`, with no page freed or made. The caller's
 * own lock keeps two changes of a size that is read first apart, as Linux's
 * i_size_write needs the inode's. */
void shmem_size_set(struct shmem *sh, uint64_t size);

/** The size of `sh` for a caller with no lock, whole on i686 too, as Linux's
 * i_size_read reads it there under a sequence. */
uint64_t shmem_size(const struct shmem *sh);

/**
 * Charge `pages` to the committed memory for `sh`, which holds no page, as
 * Linux's shmem_acct_size charges the size of shared anonymous memory and
 * of a System V segment when it is made, in place of a charge for each
 * page: 0, or -ENOMEM when the overcommit policy refuses it (commit.h).
 */
int shmem_commit(struct shmem *sh, uint32_t pages);

/**
 * Let the pages of `sh`, which holds none, go to swap, or not with `on` 0:
 * a tmpfs file's but memfd_secret's, and shared anonymous memory's. With
 * `on` 0 it may sleep, while a swapoff walks past the table.
 */
void shmem_set_swap(struct shmem *sh, int on);

/** Read `count` bytes at `off` into `buf`, memory of the kernel's or of the
 * calling process's (`copy_to_buffer`), a hole as zeros, a page in swap read
 * back first, which may sleep. A caller needs no lock against a truncation:
 * the size is read again once each page is held. The bytes read, fewer at
 * the end of the data or before a byte of `buf` that cannot be written;
 * -EFAULT when that is the first, -EIO when a page could not be read from swap
 * before a byte was read, or -ENOMEM when no frame could be had for it.
 */
int32_t shmem_read(struct shmem *sh, void *buf, uint32_t count, uint64_t off);

/** Write `count` bytes of `buf`, memory of either kind as for `shmem_read`,
 * at `off`, growing the size, a page in swap read back first. The caller holds
 * the file's lock, so no page of `buf` is brought in: the write ends before the
 * first that is not there, with 0 when that is the first (`file_write_pieces`
 * in syscall_fs.c). The bytes written, fewer also when a page could not be had
 * or mapped part way. When that is the first, -ENOSPC when the quota has no
 * room or the overcommit policy refuses the page, -ENOMEM when no memory could
 * be had, for which a system call waits and runs again (`mem_call_wait`), as
 * Linux waits in its allocator, or -EIO when the page could not be read from
 * swap. -EFBIG for a range that passes SHMEM_MAX_SIZE. */
int32_t shmem_write(struct shmem *sh, const void *buf, uint32_t count, uint64_t off);

/**
 * Set the size, freeing the pages past it, which it then takes out of
 * every region that maps them (`filemap_shmem_cut`), and their slots of
 * swap. The caller's lock of the file keeps out every other change of the
 * size and every write; a read, a fault and reclaim may meet it. Sleeps. The
 * part of the last page past the new end is zeroed in its frame before the
 * size changes, so that it reads as zeros if the file grows again,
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
 * a fault counts as major; -ENOSPC when the quota has no room or the
 * overcommit policy refuses the page, -EFBIG at or past SHMEM_MAX_SIZE, -ENOMEM
 * when no frame or no room in the heap could be had, -EIO when swap could not
 * be read. With `sized` a page past the size is -ENXIO, which is judged in the
 * hold of the lock that finds the page or puts it in the table, so that no
 * page joins one that a truncation has cut, as Linux's shmem_get_folio_gfp
 * judges it under the folio's lock.
 */
int shmem_get_page(struct shmem *sh, uint32_t pgoff, int sized, uintptr_t *phys);

/** The frame of page `pgoff` if the memory has one, else 0, a page in swap
 * among the 0s; nothing is allocated and no reference is taken, so the answer
 * is that of a moment unless something of the caller's keeps the page there. */
uintptr_t shmem_resident(struct shmem *sh, uint32_t pgoff);

/** Which of the `count` pages, at most 32, from `first` on have a frame, a bit
 * each, as `shmem_resident` finds one, all of one moment. */
uint32_t shmem_resident_run(struct shmem *sh, uint32_t first, uint32_t count);

/** Whether page `pgoff` of the memory is in memory, for mincore(2): in a frame
 * of its own, unless it is only set aside (`shmem_allocate`), as Linux's
 * mincore_page passes over a folio not up to date, or in swap with its page in
 * the swap cache still or again. */
int shmem_incore(struct shmem *sh, uint32_t pgoff);

/** The entries of the inclusive range [first, last] that name a slot of
 * swap, without visiting absent leaves, for a mapping's Swap in smaps. */
uint64_t shmem_swapped_in(struct shmem *sh, uint32_t first, uint32_t last);

/** Count resident pages in the inclusive range [first, last], without
 * visiting absent leaves. The caller keeps `sh` alive; the walk offers
 * scheduling between leaves and keeps no pointer across those points. */
uint64_t shmem_count(struct shmem *sh, uint32_t first, uint32_t last);

/** Make `phys`, a frame the caller filled, page `pgoff` unless the memory
 * has one by now; the table takes the caller's reference, and the caller's
 * frame is given back when another is there. Returns the page's frame with
 * a reference taken for the caller's mapping, or 0, with the caller's frame
 * given back, when the table cannot reach the page. */
uintptr_t shmem_adopt(struct shmem *sh, uint32_t pgoff, uintptr_t phys);

/** The frame of each of the `count` pages, at most 32, from `first` on, in
 * `phys[i]`, with a reference taken for the caller's mapping, or 0 for a page
 * with none, in swap, only set aside, or, with `sized`, past the size. All are
 * of one moment. Returns the pages with a frame, a bit each. */
uint32_t shmem_lend_run(struct shmem *sh, uint32_t first, uint32_t count, int sized,
                        uintptr_t *phys);

/** `shmem_adopt` of each frame `phys[i]` that bit i of `which` names, as page
 * `first + i`, each with two references of the caller's, the table's and
 * the mapping's; `phys[i]` becomes what `shmem_adopt` returns. Others may add
 * pages and take them meanwhile, since each page is looked at and added in one
 * hold of the lock. Returns the pages it has, a bit each. */
uint32_t shmem_adopt_run(struct shmem *sh, uint32_t first, uint32_t which, uintptr_t *phys);

/** Take page `pgoff` out of the table when it holds the frame `phys` and
 * `may(arg, pgoff, phys)` says so, asked in the hold of the table's lock that
 * takes the page, in which nobody can find it there: 1, the table's reference
 * passing to the caller, or 0 with nothing changed. This is how reclaim evicts
 * a file's clean page, as Linux's __remove_mapping freezes a folio's references
 * and looks whether it is dirty under the lock of the mapping's xarray
 * (mm/vmscan.c). `may` takes no lock but one that comes after the table's, and
 * does not sleep.
 */
int shmem_take(struct shmem *sh, uint32_t pgoff, uintptr_t phys,
               int (*may)(void *arg, uint32_t pgoff, uintptr_t phys), void *arg);

/**
 * Find the first page from `*pgoff` on that has a frame, for a walk of the
 * table of a disk file: the frame, with the page in `*pgoff`, or 0 at the
 * table's end or once `*looks` entries were looked at. No reference is taken,
 * so the frame may be another page's by the time the caller looks at it. Each
 * entry, or gap between two leaves, takes one off `*looks`, and `*pgoff` is
 * where the walk goes on.
 */
uintptr_t shmem_next(struct shmem *sh, uint32_t *pgoff, uint32_t *looks);

/** The first byte at or after `from` in a page the memory has, in a frame or in
 * swap, or with `hole` in one it has not, into `*at`, for lseek(2) with
 * SEEK_DATA and SEEK_HOLE, as Linux's `mapping_seek_hole_data` finds it: the
 * end of the bytes is a hole. A page that `shmem_allocate` set aside is a hole
 * until it is written, mapped, set aside again or taken to swap. 0, or -ENXIO
 * when `from` is at or past the end or no page follows. Gives way in a long
 * walk, so whoever wants one answer for the whole of it keeps writers out. */
int shmem_seek(struct shmem *sh, int hole, uint64_t from, uint64_t *at);

/** The first page from `pgoff` on in a leaf the table has, or the table's
 * reach, `npages`, for none: a walk passes the gap between two leaves in one
 * step, however long. */
uint32_t shmem_next_leaf(struct shmem *sh, uint32_t pgoff);

/** Give every page of [off, off + len) that the memory has neither in a frame
 * nor in swap a zeroed frame, as fallocate(2) does, and leave the size as it
 * is, giving way after every SHMEM_WALK pages; 0, or the errors of
 * `shmem_write`. A page made here is marked as set aside, which it stays until
 * a write, a call that gives its frame out to be mapped (`shmem_get_page`,
 * `shmem_adopt`) or a second call of this one takes it, as Linux's shmem has it
 * (`shmem_get_folio_gfp`); `shmem_read` and `shmem_resident` leave it so. The
 * pages made before an error stay, so that a call that waited for memory and
 * runs again goes on behind them, and count as made by it (`undone_from`). It
 * reads none that went to swap back, or it would take the frames it waited
 * for. */
int shmem_allocate(struct shmem *sh, uint64_t off, uint64_t len);

/** Make [off, off + len) read as zeros, as a punched hole does: a page it
 * covers whole is freed while no mapping maps the memory and zeroed in place
 * while one does, and the parts of the pages at its ends are zeroed. A page in
 * swap covered whole gives its slot back; one at an end is read back first,
 * which may sleep. The walk passes over the gap between two leaves in one step,
 * and gives way after every SHMEM_WALK pages. The caller's lock of the file
 * keeps a write and a truncation out. 0, or -ENOMEM or -EIO when a page at an
 * end could not be read back, the pages before it made zeros already. */
int shmem_punch(struct shmem *sh, uint64_t off, uint64_t len);

/** Free every page, its slot of swap, the policies of the pages and the list
 * `spaces`; the size is 0 after. No mapping of the memory is left. Nothing here
 * sleeps; a table that is `swap` is freed by `shmem_free_yielding`, which
 * waits for a swapoff that reads it. */
void shmem_free(struct shmem *sh);

/** Move the pages of `from`, a driver's object's table, neither `swap` nor
 * charged, to `to`, a new one that nothing else reaches; `from` keeps its
 * size, with a hole for every page. The caller keeps the pages from those who
 * take a frame without a reference. Any context. */
void shmem_move(struct shmem *to, struct shmem *from);

/**
 * Free as `shmem_free` does, giving way to the tick's switch after every
 * SHMEM_WALK pages (`sched_give_way`), for a caller that may sleep and whose
 * `sh` no other thread reaches. There are three: tmpfs, for a file that has
 * lost its last name and its last hold, `filemap_release`, for shared anonymous
 * memory's own pages once the mapping is off its list and its last region is
 * gone, and the i915 object's free by the holder that took the GEM lock, for
 * the free or before it.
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
 * table or region. The table is found under RCU and its lock is held from the
 * look at the page to the entry's change, across the unmap, so that a fault,
 * a read or a write finds the page or its slot and nothing between, as
 * Linux's reclaim holds the folio's lock across try_to_unmap. Nothing here
 * sleeps.
 */
int shmem_reclaim(uintptr_t phys, int *freed);

/**
 * Make the table of the owner of each frame and put on the anonymous page
 * lists every frame the tables that are `swap` hold, once, when swap is
 * first set up (`swap_setup`): 0 or -ENOMEM, after which no shmem page goes
 * to swap. Sleeps.
 */
int shmem_swap_setup(size_t frames);

/**
 * Read back every page of a table that is `swap` whose slot is on the area
 * `area`, for swapoff: 0, -EINTR on a signal, -ENOMEM or -EIO. Sleeps, and
 * gives way after every 16 leaves scanned or pages read back
 * (`sched_give_way`). The caller holds no lock but a mutex.
 */
int shmem_swap_unuse(int area);

/* What /proc/meminfo counts: the frames tables that are `swap` hold,
 * Linux's Shmem, and their entries in swap; and what reclaim asks for, the
 * frames the tables of disk files (`disk`) hold, mapped or not. */
struct shmem_counts {
    size_t resident;
    size_t swapped;
    size_t disk;
};

/** Read the counts. Any context. */
void shmem_counts(struct shmem_counts *c);

/* The largest size a file in memory may have, the last page a 32-bit page
 * index reaches, as Linux's tmpfs has it on i386: 16 TiB less a page. */
#define SHMEM_MAX_SIZE 0xFFFFFFFF000ull

#endif /* _SHMEM_H_ */
