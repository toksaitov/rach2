/*
 * filecache.h: the pages of ext2 files that read(2), private mappings and
 * exec read, kept in free frames between them (mm/Readme.md).
 */

#ifndef _FILECACHE_H_
#define _FILECACHE_H_

#include "../lib/kint.h"
#include "../lib/kuser.h"

struct vfs_mount;
struct fd_entry;
struct open_file;

/** Make the tables that find a file's pages, sized for the frames the machine
 * has. The boot calls it once, after `init_paging`; when the heap cannot give
 * them, it logs a warning and the cache keeps no page. */
void init_filecache(void);

/** Copy page `pgoff` of the file `e` is open on into the frame `phys` when
 * the cache has it as the file is now: 1 then, and 0 when it has not. */
int filecache_read(const struct fd_entry *e, uint32_t pgoff, uintptr_t phys);

/** The same for page `pgoff` of the file `node` of `mnt`, into the kernel
 * buffer `buf` of a page, as exec reads a program. */
int filecache_read_node(struct vfs_mount *mnt, void *node, uint32_t pgoff, void *buf);

/**
 * Lend the frame of each page `first + i`, for `i` below `count`, at most
 * 32, of the file `e` is open on that the cache has as the file is now and
 * whose `phys[i]` is 0, in `phys[i]` with `refs` references for the caller,
 * leaving the other entries as they are. A page with a window's mark is lent
 * only when `count` is 1, so that its own fault meets the mark
 * (`filecache_marked`). The frame stays the cache's too, so
 * its holder changes it only as a write or a truncation of the file changes
 * the file, which then drops the pages it changed from the cache
 * (`filecache_changed`), or by a shared mapping's stores, while its table has
 * the page for whoever reads the file (`filemap_read_resident`) and until their
 * write-back, which is such a write. One look at the file serves the whole
 * range. Returns the frames lent, a bit each.
 */
uint32_t filecache_lend(const struct fd_entry *e, uint32_t first, uint32_t count, uintptr_t *phys,
                        uint32_t refs);

/** The pages `first + i`, for `i` below `count`, at most 32, of the file `e` is
 * open on that the cache has as the file is now, their reads ended, a bit
 * each. The pages keep their places in the use order, since mincore(2), which
 * asks, is no use of them. May sleep, as it asks the file its size. */
uint32_t filecache_has(const struct fd_entry *e, uint32_t first, uint32_t count);

/* No page to mark. */
#define FILECACHE_NO_MARK 0xFFFFFFFFu

/* The most pages a window takes on any device: 2 MiB, twice the longest request
 * (`block_ahead_sectors`). */
#define FILECACHE_WINDOW_MOST 512u

/* The pages a mapping of a file has the cache read at once: `start` to
 * `start + count - 1`, but those that `have` has the bit of, page `start + i`
 * bit `i % 32` of word `i / 32`, since the mapping has them; a bit past `count`
 * says nothing. `mark` is the page whose fault is to start the next window,
 * Linux's PG_readahead, or FILECACHE_NO_MARK. */
struct filecache_window {
    uint32_t start;
    uint32_t count; /* at most FILECACHE_WINDOW_MOST */
    uint32_t mark;
    uint32_t have[FILECACHE_WINDOW_MOST / 32u];
};

/** Whether the mapping has page `i` of the window `*w`. */
static __inline__ int filecache_window_has(const struct filecache_window *w, uint32_t i)
{
    return (int)(w->have[i / 32u] >> (i % 32u) & 1u);
}

/**
 * The pages a window of a mapping of the file `e` is open on takes now: what
 * the disk the file is on asks for (`block_ahead_sectors`), 32 on one that does
 * not turn, and past 32 at most a sixteenth of the pages that are free or the
 * cache's, so that the windows of a few readers do not push each other's pages
 * out before they are used. Linux has no such bound.
 */
uint32_t filecache_window_pages(const struct fd_entry *e);

/**
 * Have page `pgoff` of the file `e` is open on read for a fault of a mapping
 * of the file, and wait for it. When the cache lacks the page, the reads of
 * the pages of `*w`, `pgoff` among them, that it lacks are started, each into
 * a page put in the cache locked until its read ends, as
 * `filecache_file_read` starts a window's, but down to the frames a fault may
 * take, and with one request over a few pages in memory between two that are
 * not. The caller then sleeps until the read of `pgoff` alone, this call's or
 * another reader's, has ended, as Linux's `filemap_fault` starts
 * `do_sync_mmap_readahead` and waits on the lock of its own folio
 * (mm/filemap.c). Returns 1 when the cache lacked the page, and 0 when it
 * had it or does not keep the file. The page may be missing after either,
 * when its read failed, when it was dropped meanwhile or when no frame was
 * to be had. The caller holds the description, may sleep, and holds no
 * file's lock: whoever started the read of a locked page may yet wait for
 * the file's to find the page's blocks.
 */
int filecache_fault(const struct fd_entry *e, uint32_t pgoff, const struct filecache_window *w);

/** Whether page `pgoff` of the file `e` is open on is in the cache with the
 * mark of a window (`struct filecache_window`, or a read's window), its read
 * ended or not, and take the mark away: the caller is then the one to start the
 * next window. May sleep, as it asks the file its size. */
int filecache_marked(const struct fd_entry *e, uint32_t pgoff);

/** Add to `w->have` the pages of the window `*w` of the file `e` is open on
 * that the cache has or is reading. May sleep, as `filecache_marked` may. */
void filecache_present(const struct fd_entry *e, struct filecache_window *w);

/** Start the reads of the pages of `*w` that the cache lacks, as
 * `filecache_fault` does, and wait for none, as Linux's
 * do_async_mmap_readahead does (mm/filemap.c), with room made for them first
 * when memory is short (`mem_reclaim_ahead`). The caller is as there. */
void filecache_ahead(const struct fd_entry *e, const struct filecache_window *w);

/** Take page `pgoff` of the file `ino` of the base mount `mnt` out of the cache
 * when `phys` is its frame, as reclaim does with a page it has taken from the
 * file's mappings: 1 when the frame went back to the allocator with it, or will
 * at the flush of the caller's unmap batch (`paging_unref_left`). The context
 * of `filecache_holds`. */
int filecache_give(const struct vfs_mount *mnt, uint64_t ino, uint32_t pgoff, uintptr_t phys);

/** Whether the cache keeps the frame `phys` as page `pgoff` of the file
 * `ino` of the base mount `mnt`, and so has a reference to it, whether or
 * not the file has changed since the page was read. A frame that a mapping
 * holds joins the cache only under the file's lock, but reclaim may drop
 * one at any time. Any context but under a page's or the cache's lock. */
int filecache_holds(const struct vfs_mount *mnt, uint64_t ino, uint32_t pgoff, uintptr_t phys);

/** The count of the changes recorded so far of the file `node` of `mnt`
 * and of the few files that share its counter (`filecache_forget`,
 * `filecache_forget_mount`), taken before a page is read for
 * `filecache_store`. */
uint32_t filecache_epoch(struct vfs_mount *mnt, void *node);

/** Read at most one ready cached page into `buf`, faulting in the user
 * buffer at the copy. Return 1 with `*got` set to the bytes read, 0 at
 * EOF, or -EFAULT when no byte fits. A miss, a locked or readahead-marked
 * page, or a range that needs more than one page returns 0, with nothing
 * copied. The caller holds the description and may sleep. */
int filecache_read_hit(struct open_file *ofd, char __user *buf, uint32_t count, uint64_t offset,
                       int32_t *got);

/* What ends a read through the cache before a page after its first, since the
 * caller must read that page some other way: a nonzero answer of `ask(of)`,
 * where `of` is the description the caller reads for. It is not the read's own
 * when that is the one behind a file of an overlay (`overlay_behind`). */
struct filecache_cut {
    int (*ask)(const struct open_file *of);
    const struct open_file *of;
};

/**
 * Read up to `count` bytes at `offset` of the file `ofd` is open on into the
 * user buffer `buf` through the cache, as read(2) does: each page the cache
 * has as the file is now is copied from it, and a page it lacks is read
 * with the window the description's readahead gives (`ofd->ra`), each page
 * into a new frame, which joins the cache locked until the disk answers;
 * the reader submits each window's reads itself without waiting for them,
 * reaching a marked page submits the next window so, and reaching a locked
 * page waits until its read ends. Returns 0, with nothing done, for a
 * file the cache does not keep, which the caller reads itself; 1 with `*got`
 * the bytes read, 0 at or past the end of the file, -EFAULT for a
 * buffer that takes no byte, or the file system's error. `cut`, when it is
 * not NULL, may end the read with the pages before one. The caller holds the
 * description's lock, and may sleep.
 */
int filecache_file_read(struct open_file *ofd, char __user *buf, uint32_t count, uint64_t offset,
                        int32_t *got, const struct filecache_cut *cut);

/**
 * Submit, in the caller's own context, the reads of the pages of the `len`
 * bytes at `offset` of the file `ofd` is open on, all of them for a `len`
 * of 0, into pages put in the cache locked until their reads end, and
 * return without waiting for the disk, as Linux's POSIX_FADV_WILLNEED and
 * readahead(2) start
 * their reads (`force_page_cache_ra`, mm/readahead.c:327-353): at most what
 * one request to the device moves or the description's window, whichever
 * is larger, cut at the file's end. A file the cache does not keep is left
 * alone. The caller may sleep.
 */
void filecache_willneed(struct open_file *ofd, uint64_t offset, uint64_t len);

/**
 * Drop the pages the cache has of the whole pages of the `len` bytes at
 * `offset` of the file `ofd` is open on, and of a last partial page that
 * ends the file, as Linux's POSIX_FADV_DONTNEED drops clean pages
 * (mm/fadvise.c:113-167); every page here is clean, since a write drops
 * its file's pages. May reschedule between batches, and sleeps while
 * another range walk of the file runs, so the caller holds no spinlock.
 */
void filecache_dontneed(struct open_file *ofd, uint64_t offset, uint64_t len);

/** Keep a copy of the frame `phys`, page `pgoff` of the file `e` is open on
 * as it was just read, unless a change of the file has been recorded since
 * `filecache_epoch` gave `epoch`, since the read might have seen part of
 * one. Only an ext2 regular file's page is kept. A new frame is taken while
 * a quarter of the frames are free and the records fit in an eighth of the
 * heap; past that the least recently used page's frame is used. */
void filecache_store(const struct fd_entry *e, uint32_t pgoff, uintptr_t phys, uint32_t epoch);

/** Keep the frame `phys` itself, with a reference of the cache's, as page
 * `pgoff` of the file `e` is open on as it was just read, as
 * `filecache_store` keeps a copy; its holder changes it only as
 * `filecache_lend` allows. */
void filecache_keep(const struct fd_entry *e, uint32_t pgoff, uintptr_t phys, uint32_t epoch);

/** Whether the cache keeps pages of the file `e` is open on: 1 for an ext2
 * regular file, 0 for any other. */
int filecache_keeps(const struct fd_entry *e);

/** Whether `mnt`, which may be NULL, is of the type whose regular files the
 * cache keeps, ext2. Takes no lock and asks the file system nothing, for
 * reclaim. */
int filecache_keeps_type(const struct vfs_mount *mnt);

/** The same for page `pgoff` of the file `node` of `mnt`, from the kernel
 * buffer `buf` of a page. */
void filecache_store_node(struct vfs_mount *mnt, void *node, uint32_t pgoff, const void *buf,
                          uint32_t epoch);

/** Drop every page of the file `node` of `mnt`, which an allocation or a
 * change of its size has just changed. May reschedule between batches. */
void filecache_forget(struct vfs_mount *mnt, void *node);

/* What a file was before a write or a truncation (`filecache_before`). */
struct filecache_was {
    uint64_t size;
    int64_t mtime;
    uint32_t generation;
    int known; /* 0: not a file whose pages the cache keeps */
};

/** Note in `*was` what the file `node` of `mnt` is now, before a write or a
 * truncation changes it (`filecache_changed`). */
void filecache_before(struct vfs_mount *mnt, void *node, struct filecache_was *was);

/**
 * Drop the pages of the file `node` of `mnt` that hold bytes `from` up to
 * `to`, `to` excluded, which a write or a truncation has just changed, and
 * keep its others, as Linux's page cache keeps the folios a write does not
 * touch. The pages kept were read from the file as `*was`, from
 * `filecache_before`, has it: when the cache's record of the file says
 * otherwise, the file changed some other way too, and every page goes.
 * Either way it may reschedule between batches, and a walk of the range
 * sleeps while another walk of the file runs, so the caller holds no
 * spinlock.
 */
void filecache_changed(struct vfs_mount *mnt, void *node, const struct filecache_was *was,
                       uint64_t from, uint64_t to);

/** Drop every page of the files of `mnt` after the VFS sets VFS_UNMOUNTING
 * and drains its users. May reschedule between batches. */
void filecache_forget_mount(const struct vfs_mount *mnt);

/** The frames the cache holds, which `mem_reclaim` can have back. */
uint32_t filecache_pages(void);

/** Whether page `pgoff` of the file `e` opens, about to be read, went recently
 * and from the working set by the refault history (`lru_refault_workingset`),
 * so that its read is a stall of memory (psi.h). Looks, and changes nothing. */
int filecache_refault(const struct fd_entry *e, uint32_t pgoff);

/** Drop pages, the least recently used first, until `want` frames have gone
 * back to the pool or the cache is empty, and remember each page whose
 * frame went (`lru_remember`) for the refault counts. Returns the frames
 * freed, which leaves out a frame a reader still holds. */
uint32_t filecache_shrink(uint32_t want);

/**
 * `filecache_shrink` that looks at no more than `scan` pages, the oldest
 * first, passing over a page within its group's memory.low
 * (`mem_frame_protected`), and takes no more than `turn` pages out of the
 * cache, those whose frames stay with a mapping or a reader among them:
 * reclaim's batch. A mapped page gives no frame here, since the page lists have
 * it (lru.h), so a scan that went on for its frames past every such page would
 * come to those just read ahead, which nothing maps yet, and their reader would
 * read them again; `turn` keeps the cache's order turning no faster than the
 * lists do, so that such a page has as long as on Linux's one inactive list.
 * Adds the pages it looked at to `*scanned`, and sets `*same` when it looked at
 * every page the cache held. Interrupts are let in between batches.
 */
uint32_t filecache_scan(uint32_t want, uint32_t turn, uint32_t scan, uint32_t *scanned, int *same);

/** A count that moves whenever a page is put in the cache. */
uint64_t filecache_changes(void);

#endif /* _FILECACHE_H_ */
