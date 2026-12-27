/*
 * The files mmap maps. A mapping of a file keeps the file open as a
 * descriptor would, with a copy of the descriptor that holds its open file
 * description, for as long as a region maps it, so a program may close the
 * descriptor after mmap as it may on Linux. A page of a private mapping is
 * borrowed from tmpfs or ext2 until its first write, or read from another
 * file system when first touched; a page of a shared mapping is
 * the page of the file in memory, or of the shared anonymous memory, itself
 * (mm/paging.c).
 */
#ifndef _FILEMAP_H_
#define _FILEMAP_H_

#include "../lib/kint.h"
#include "../lib/kuser.h"
#include "../fs/fd.h"
#include "vm.h"

struct shmem;
struct writeback_own;

/** Check mmap's access mode and execute permission for the descriptor `e`,
 * as Linux's do_mmap checks them before the file's own mmap runs: -EBADF
 * for an O_PATH descriptor, -EACCES for one not open for reading or for a
 * shared writer through one not open for writing, -EPERM for execute asked
 * of a file `filemap_noexec` names, and zero otherwise. */
int32_t filemap_access(const fd_entry_t *e, int shared, uint32_t prot);

/** Check mmap's access mode, execute permission (`filemap_access`) and
 * mapping operation. Return zero or the error to report before creating a
 * mapping: -ENODEV for a descriptor with neither its own mmap nor a file. */
int32_t filemap_check(const fd_entry_t *e, int shared, uint32_t prot);

/** Whether the file `e` is open on was reached through a noexec mount or
 * lies on a file system that forbids execution, so that a mapping of it may
 * never execute, as Linux's path_noexec: 1 or 0. The mount is the file's
 * (`vmnt`), that of the device node a device was opened through
 * (`dev_mnt`), or that of a synthetic node such as /dev/zero opened by
 * its path (`synth_mnt`), as Linux judges the open's f_path. */
int filemap_noexec(const fd_entry_t *e);

/** The open file whose pages a mapping through `e` maps, which `e` keeps: `e`
 * itself, or for a file of an overlay the file of the layer behind it, as
 * Linux's `ovl_mmap` maps it (fs/overlayfs/file.c), but where the overlay has
 * pages of its own (`overlay_map_upper`). `e` says still who may map it and
 * how, and names it. */
const fd_entry_t *filemap_mapped(const fd_entry_t *e);

/**
 * A mapped file for the open descriptor `e`, for a private mapping, with one
 * reference, which the caller puts once a region has taken its own; NULL
 * when the heap has no room.
 */
struct vm_file *filemap_new(const fd_entry_t *e);

/** A private mapping through `e`, borrowing `sh` for tmpfs, or with `disk`
 * the ext2 file's pages, until its first store makes a copy: those of the
 * file `filemap_mapped` answers. Other file systems use `filemap_new`.
 * Returns one reference, or NULL when the heap has no room. */
struct vm_file *filemap_private(const fd_entry_t *e, struct shmem *sh, int disk);

/**
 * The same for a shared mapping of the file in memory whose pages are `sh`
 * (a tmpfs file, `tmpfs_shmem`): the mapping maps the file's own pages. With
 * `writable` stores may reach them, now or after an mprotect: the caller has
 * counted the mapping (`shmem_map_writable`), whose release takes the count
 * back, and takes it back itself when this returns NULL.
 */
struct vm_file *filemap_shared(const fd_entry_t *e, struct shmem *sh, int writable);

/** The pages in memory `f` maps when it is a shared mapping of a tmpfs
 * file, as `filemap_shared` made it; NULL for any other mapped file. */
struct shmem *filemap_shmem(const struct vm_file *f);

/** The number of the pages that the shared mapping `f` shows, of a file in
 * memory, of one on a disk or of shared anonymous memory, which every mapping
 * of them has and no other file ever does (`struct shmem`'s `id`); 0 for a
 * device's memory and the vDSO's data page, which are no file's pages. */
uint64_t filemap_id(const struct vm_file *f);

/** The open file description the mapped file `f` keeps, whose mount and
 * inode number name the file; NULL for shared anonymous memory and for a
 * region object that is not a mapped file. */
const struct open_file *filemap_ofd(const struct vm_file *f);

/** The inode number of shared anonymous memory `f` on the mount
 * `vfs_memfd_mount` has (`filemap_anon_shared`); 0 for any other mapped
 * file and for a region object that is not one. */
uint64_t filemap_anon_ino(const struct vm_file *f);

/** The descriptor entry the mapped file `f` keeps, whose /proc link target
 * names the file; NULL for shared anonymous memory and for a region object
 * that is not a mapped file. It lives as long as a reference to `f`. */
const fd_entry_t *filemap_entry(const struct vm_file *f);

/**
 * The pages `first + i`, for `i` below `count`, at most 32, of the file that
 * `f` maps that are in memory, mapped or not, a bit each, for mincore(2), as
 * Linux's mincore_page asks the page cache: the pages a file in memory or
 * shared anonymous memory has, those in the swap cache among them
 * (`shmem_incore`), and of any other file those its mappings share, those the
 * file page cache has and those its type counts for cachestat(2), a page just
 * written among them. None for a file no cache keeps, whose next fault reads it
 * again, and for a region object that is not a mapped file. The answer may be
 * old once it is given, as on Linux. May sleep; the caller holds a reference to
 * `f`, and neither the regions' lock nor a file's.
 */
uint32_t filemap_incore(const struct vm_file *f, uint32_t first, uint32_t count);

/** Whether the pages `f` maps are memory's own, with no file on a disk
 * behind them: a tmpfs file's, a memfd's, shared anonymous memory's. Linux
 * counts such pages in a process's RssShmem, and a disk file's in RssFile. */
int filemap_in_memory(const struct vm_file *f);

/**
 * The same for a shared mapping of a file on a disk: the mapping maps the
 * file's pages in memory, which every shared mapping of the file maps, read
 * from the file at a page's first touch and written back to it by
 * `filemap_sync_file`, by `msync`, by sync(2), by the flusher, and when the
 * last mapping through a descriptor open for writing goes. A page keeps a
 * dirty bit from a store's fault until a write-back, which first takes
 * write access from every entry that maps the page, so that the next store
 * faults and sets the bit again, and each write-back writes only the pages
 * stored since their last write; a failed write keeps the bit, and so does
 * a write of a page a device holds. Every write-back writes through a
 * handle of the pages' own, opened on the file system that holds the file
 * at the first such mapping, which holds no mount, so that a bind the
 * mapping was made through may go while pages are dirty. The pages and the
 * handle go once the file has no mapping and no dirty page. A device that
 * has gone, and the unmount of the file system itself, drop what cannot be
 * written (`filemap_unmount`). NULL when the heap has no room or the handle
 * cannot be opened.
 */
struct vm_file *filemap_disk_shared(const fd_entry_t *e);

/** Whether `f` is a shared mapping of a file on a disk, as
 * `filemap_disk_shared` made it, whose reference keeps the file's pages in
 * memory and the copy of its descriptor; 0 for NULL and any other file.
 * A short-term write pin and an i915 userptr pin hold it until the device
 * has finished (mm/pin.c, drm/i915/i915_gem_userptr.c). */
int filemap_disk_pages(const struct vm_file *f);

/**
 * Reclaim the frame at `phys` when it holds a page of an ext2 file's pages in
 * memory, which its private and shared mappings map, for the scan of the
 * inactive file list (lru.c), as Linux's shrink_folio_list frees a clean
 * page cache folio: under the file's lock, taken only when free, every
 * entry that maps the page is taken (`paging_take_disk`), the page leaves
 * the file's pages, and its eviction is remembered (`lru_remember`), so
 * that the next access reads it again and counts as a refault. A page a
 * shared mapping has stored into stays, and the flusher is asked to write
 * it, as Linux's reclaim leaves dirty file pages to the flusher; once
 * written it is clean for a later scan. A page that anything but the file's
 * pages and the file cache still holds then, a fault that found it and will
 * map it among them, stays in the file's pages, so that a write of the file
 * reaches that mapping. A frame the file's pages do not hold is only taken
 * from its entries. A private mapping's copy of a page of a file no cache
 * keeps, the boot root's among them, is unmapped (`rmap_unmap`), and its
 * eviction remembered too while reclaim has only a few pages left
 * (`mem_reclaim_tiny`), so that the rules that choose a victim see no more
 * than before on a machine with more to reclaim. Returns what `rmap_unmap`
 * returns, with `*freed` 1 when the frame went back to the allocator, or -1
 * for a frame that is neither. From a thread that holds
 * no page-table lock; nothing here sleeps, and the release of a mapping whose
 * last region goes meanwhile waits for the end of the call, so that who unmaps
 * a file finds it closed.
 */
int filemap_reclaim(uintptr_t phys, int *freed);

/**
 * Give back up to `want` of the pages of ext2 files in memory that no entry
 * maps any more, which the page lists do not hold (lru.h), looking at no more
 * than `scan` entries of the files' tables: a clean one is taken out of the
 * file's pages under the same rules as `filemap_reclaim`, and a dirty one is
 * left to the flusher. `*scanned` is set to the entries looked at, `*ended`
 * when the pass came to the end of the last file, after which the next begins
 * with the first again, and `*same` when a pass made at once would find nothing
 * either, until an entry goes (`lru_counts`' `unmapped`). One pass goes at a
 * time: a call beside another's has one look, takes nothing and ends no round.
 * Returns the frames that came back. Neither sleeps nor waits for the lock of
 * a file. Reclaim's, as `filecache_scan` is.
 */
uint32_t filemap_scan(uint32_t want, uint32_t scan, uint32_t *scanned, int *ended, int *same);

/* A place in a walk over the pages of one file: the page, 0 when the walk
 * begins anew, the frames the file's table still has from there on, and whether
 * the walk took a page or had to leave one. */
struct filemap_place {
    uint32_t page, left;
    int found;
};

/* Where the walk of a memory group over the files' pages goes on: the files
 * still to come, by the place of their records, and the place in the file whose
 * record has the number `made`. All zeros at the start. */
struct filemap_hand {
    uint32_t bucket;
    uint64_t below, made;
    struct filemap_place at;
};

/**
 * `filemap_scan` for the memory group the calling thread reclaims for
 * (`mem_reclaim_in`), whose pages alone it takes, from the group's own place
 * `hand`, which it moves: the machine's walk takes other pages, and its rounds,
 * by which a turn of kswapd ends, must not count a walk that left them. It
 * waits for the lock of a file that is held, two ticks in all. With interrupts
 * on, in a process that holds no lock.
 */
uint32_t filemap_scan_group(struct filemap_hand *hand, uint32_t want, uint32_t scan,
                            uint32_t *scanned, int *ended);

/**
 * Rest for two ticks at the end of a write(2) of the file `ino` of `mnt`, with
 * every lock of the write let go, when reclaim has found the file's lock held:
 * reclaim never waits for that lock, and a program that writes a file with one
 * large call after another lets it go for an instant between two, so that the
 * file's pages in memory could not be given back while it wrote. Linux's
 * reclaim takes a folio's own lock alone. Nothing for a file that no program
 * maps, for one whose last rest ended less than two ticks before, or for a
 * caller that holds a file's lock. Sleeps.
 */
void filemap_write_rest(const struct vfs_mount *mnt, uint64_t ino);

/** Whether the file `ino` of `mnt` has resident pages for any private or
 * shared mapping, a page that a fault of one reads now, or dirty pages its
 * last mapping left, which descriptor writes must update and fsync writes
 * (`filemap_sync_file`). Asked under the file's lock (`vfs_node_lock`), a no
 * stays true until it is let go, since a page joins a file's pages only at a
 * fault, which takes that lock. */
int filemap_disk_mapped(const struct vfs_mount *mnt, uint64_t ino);

/** Whether the pages in memory of the disk file `ino` of `mnt` may hold
 * stores the file lacks: whether a shared mapping through a descriptor open
 * for writing has mapped it. A file that only private mappings or read-only
 * shared ones map has pages equal to the file, so a read that finds none
 * reads the file, and one that finds some reads the pages first
 * (`filemap_read_resident`). */
int filemap_disk_stores(const struct vfs_mount *mnt, uint64_t ino);

/** Whether any shared mapping holds this disk file's pages, or dirty
 * pages a shared mapping left keep them. Private mappings alone do not
 * prevent a loop device attaching the file. Under the file's lock a no
 * stays true of the mappings that may write it until the lock is let go,
 * since each looks for a device under that lock before its first store. */
int filemap_disk_shared_mapped(const struct vfs_mount *mnt, uint64_t ino);

/**
 * Whether stores may reach the pages of `node`, a file of `mnt`, without a
 * write of the file: on tmpfs, a shared mapping through a descriptor open
 * for writing, which maps the file's own pages, or a seal against shrinking,
 * which /dev/udmabuf and the virtio shared-memory transport require before
 * they hand the pages to a device or a mapping and keep no record against
 * the file. 0 on any other type. A loop device does not attach such a file.
 * It takes no lock: a caller that must not miss a mapping being made
 * publishes what mmap looks for before or as it asks (`loop_publish`).
 */
int filemap_memory_shared_writable(const struct vfs_mount *mnt, void *node);

/** After a write of the file `ino` on `mnt` that the file system accepted, copy
 * the `len` bytes at `off` from the kernel buffer `buf` the write was made from
 * into the file's pages in memory, clean or dirty, setting no dirty bit, since
 * the file has the bytes: every byte a write puts in the file is in the pages
 * before the file's lock goes, so that no write-back puts older bytes over it.
 * A fault that reads one of the pages with the lock let go reads it again.
 * The caller holds the file's lock, and made the write from `buf` under the
 * same hold of it. Does not sleep or allocate. */
void filemap_disk_written(const struct vfs_mount *mnt, uint64_t ino, uint64_t off, const void *buf,
                          uint32_t len);

/**
 * Mark page `pgoff` of the file `f` maps dirty, as the holder of a write pin of
 * its frame lets the pin go, before the frame's unpin, as Linux's
 * unpin_user_pages_dirty_lock dirties each page a device may have written
 * (mm/gup.c:285-325): a write-back that began while the device still stored
 * into the frame writes the page again on its next pass. Does nothing unless
 * `f` is a shared mapping of a disk file through a description open for
 * writing. The file's lock is not taken, so a page a truncation has freed since
 * is marked too: a pass finds none there, or writes once more the bytes the
 * file has. The caller holds `f`; this does not sleep. A write pin through
 * `pin_user` needs no call, since a long-term write pin refuses such a mapping.
 */
void filemap_pin_dirty(struct vm_file *f, uint32_t pgoff);

/*
 * The system calls on a file's descriptors call the four functions below,
 * with `filemap_disk_written` above, so that the file and its resident
 * mapped pages agree.
 * Each may sleep, and each but `filemap_file_truncated` does nothing when the
 * file has no resident-page owner.
 */

/**
 * Copy up to `count` bytes at `off` of the file `ofd` is open on to `dst`, the
 * caller's memory or the kernel's (`copy_to_buffer`), from the page in memory
 * that holds `off`, as Linux's filemap_read copies the page cache's folio, so
 * that a read sees the stores of shared mappings without writing them back. The
 * copy stays within that page; the caller has cut `count` at the file's end.
 * Returns the bytes copied; 0 when the page is not in memory, and the caller
 * then reads the file; or -EFAULT when the buffer cannot be written. A
 * reference on the page is held across the copy, which may sleep; the page is
 * mapped (`kmap_cpu`) only to copy each piece of at most 512 bytes into a
 * buffer on the stack, so no mapping is held across the user copy, whose fault
 * may wait for a file's lock. The page is looked for under the file's lock,
 * which this takes and lets go before the copy.
 */
int32_t filemap_read_resident(const struct open_file *ofd, uint64_t off, char *dst, uint32_t count);

/** After a truncation of the file `ino` of `mnt` to `size`, free the pages
 * in memory past the new end, which are first taken out of every mapping
 * (`shmem_truncate`), and clear their dirty bits; a fault that reads one of
 * them, or the page with the new end, with the file's lock let go looks at the
 * size again and reads anew what is left. The pages that the mappings
 * of a file with no record hold past it, such as one of the RAM root, are
 * taken out of them too, private copies among them. The caller holds the
 * file's lock, or the mount's namespace lock on a type whose changes take
 * that (`file_locks_changes`), under which a fault looks for a page, so that
 * none brings one in again. On another type, such as FUSE, it holds neither:
 * the size is set already, past which no later fault finds a page, and a
 * fault under way begins again, since the count of zaps moved. */
void filemap_file_truncated(const struct vfs_mount *mnt, uint64_t ino, uint64_t size);

/** Before the file `node` of `mnt` gets longer by a change that leaves its end
 * short of `to`, a new length or the place of a write behind the end, zero what
 * its last page has in memory past the end. A mapping may have stored there,
 * and the bytes would be the file's, where it is to read as zeros; Linux's ext4
 * zeroes them as well (`ext4_block_truncate_page`). Nothing for a file that
 * does not get longer than it is, or whose pages hold no stores. The caller
 * holds the file's lock from before the call to the end of the change. */
void filemap_file_grows(struct vfs_mount *mnt, void *node, uint64_t to);

/** After a hole was punched in the file `ino` of `mnt`, or a range of it
 * zeroed, make the `len` bytes at `off` zeros in the file's pages in memory,
 * where mappings show them, and have a fault that reads one of the pages with
 * the file's lock let go read it again. The caller holds the file's lock and
 * has written the dirty pages under it before the change
 * (`filemap_write_file`), so that none holds a store the file lacks. */
void filemap_file_zeroed(const struct vfs_mount *mnt, uint64_t ino, uint64_t off, uint64_t len);

/** For fsync of the file `ofd` is open on, write the file's dirty pages
 * back, those of mappings whose release is still queued among them; 0, or
 * the errno of this write-back's first failure, which the caller returns, as
 * Linux's fsync returns its own write-back's error. A page whose write fails
 * stays dirty for the next write-back, and the failure is recorded in the
 * file's own error sequence and for syncfs (`vfs_ino_err_set`), which the
 * caller's check then moves `ofd`'s cursor past (`vfs_ino_err_check`), so
 * that each other description of the file reports it once and the fsync of
 * another file of the file system does not. This may sleep. */
int filemap_sync_file(const struct open_file *ofd);

/** `filemap_sync_file` for the file `ino` of `mnt`, which a file system names
 * so before a change that must not overtake the file's bytes: its dirty pages
 * are written to the file, and nothing waits for the disk. Each write takes the
 * file's lock, which the caller may hold, and is a call of its own to the file
 * system. */
int filemap_write_file(const struct vfs_mount *mnt, uint64_t ino);

/** For sync, write back the dirty pages of every file a shared mapping maps
 * or left dirty pages of; for syncfs of a file on the mount `asked`, of the
 * files on its file system alone, those that an overlay with its upper layer
 * there maps among them (`vfs_sync_base`), and NULL is sync's. A file whose
 * mount's unmount writes is waited for (`vfs_ending_wait`), so the caller is on
 * no mount but by a reference. 0, or the first failure, before a want of memory
 * any other: each but that is recorded too, in the file's own error sequence
 * and for syncfs (`vfs_ino_err_set`), and the page stays dirty for a later
 * write-back. This may sleep. */
int filemap_sync_all(struct vfs_mount *asked);

/** `filemap_sync_all` for the flusher and the shutdown, which waits for no
 * unmount. Returns whether it passed over a file for one. */
int filemap_writeback_all(void);

/** `filemap_writeback_all` of the files whose device has the flusher `own`, or
 * for NULL has none of its own (`struct writeback_own`). */
int filemap_writeback_by(const struct writeback_own *own);

/** For a remount of `mnt`, a base mount, read-only, once new writers are
 * refused (`fd_mount_readonly_begin`): write back the dirty pages of every
 * file of it, as Linux's remount syncs the file system first
 * (fs/ext2/super.c:1334). 0, or the errno of the first failure, with the
 * pages that failed still dirty. The caller keeps the mount from going, as a
 * remount does by a reference. This may sleep. */
int filemap_sync_mount(struct vfs_mount *mnt);

/** For the put of the node `node`, inode `ino` of the base mount `mnt`, of a
 * file with no name left, that leaves only the two holds of its record's writer
 * (`wr_handle`): drop the record's dirty pages and let the writer go, as
 * Linux's evict drops an unlinked inode's pages (truncate_inode_pages_final,
 * fs/inode.c:724), since nothing can read them any more and the writer would
 * keep the file's blocks until the unmount. Nothing is done while a mapping of
 * the file lives or a pass writes it. Before the caller drops its hold; this
 * may sleep. */
void filemap_evict_unlinked(struct vfs_mount *mnt, uint64_t ino, void *node);

/** For the unmount of `mnt`, a mount that is no bind and that nothing
 * holds, once its operations have drained and before its file system is
 * written: write the pages in memory of its files, drop what cannot be
 * written, and let the files' handles go, so that no record outlives the
 * mount. No later step of the unmount can fail. This may sleep. */
void filemap_unmount(struct vfs_mount *mnt);

/** msync of the mapping `f` of a region: its file's pages written back
 * when it maps a disk file's, and with `flush`, for MS_SYNC, after a
 * write-back that succeeds, the file system's fsync through `f`'s own
 * description, as Linux's msync syncs the region's file (mm/msync.c:87); 0
 * or the first failure. A failed page write is the answer and is recorded
 * as `filemap_sync_file` records it, but for -ENOMEM, which leaves the page
 * dirty and is recorded nowhere; with `flush`, `f`'s description's
 * cursor into the file's error sequence moves past it, and a failure
 * recorded there since that description last looked (`vfs_ino_err_check`)
 * is the answer when nothing else failed. This may sleep. */
int filemap_msync(struct vm_file *f, int flush);

/**
 * Shared anonymous memory, for MAP_SHARED|MAP_ANONYMOUS: pages of its own
 * that every region mapping it, in this process and the children it forks,
 * maps; freed with the last region. Its path is "/dev/zero (deleted)", the
 * name Linux's /proc/PID/maps gives it, or none when the heap has no room
 * for the name, and its device and inode those of a file of the mount
 * `vfs_memfd_mount` has, with an inode number of its own (`tmpfs_new_ino`),
 * as Linux's are of the shmem file shmem_zero_setup makes on shm_mnt. NULL
 * when the heap has no room.
 */
struct vm_file *filemap_anon_shared(void);

/**
 * Take the pages of `sh` from its page `first` on out of every region that
 * maps them, in every address space, for a truncation that is about to free
 * them: a later access to one faults and maps the page the memory has then,
 * as it would after a first touch. For a file in memory the walk goes by the
 * file's own list of address spaces (`paging_cut_spaces`), and for a disk
 * file by every process (`paging_zap_where`). The caller has set the size,
 * past which no fault finds a page. Sleeps.
 */
void filemap_shmem_cut(struct shmem *sh, uint32_t first);

/**
 * Read `count` bytes of the file `e` is open on from `off` into the kernel
 * buffer `buf`, without moving the descriptor's offset, for a file mapping.
 * Returns the bytes read, fewer at the end of the file, or a negative errno:
 * -ENODEV for a descriptor that is not open on a file. The mount's namespace
 * lock is taken where the type needs it, and not the description's lock,
 * since a read(2) into a mapping of the file being read faults here while
 * that lock is held. May sleep. The file system's part, in syscall_fs.c.
 */
int32_t fs_read_at(fd_entry_t *e, void *buf, uint32_t count, uint64_t off);

/** Write `count` bytes from the kernel buffer `buf` to the file `e` is open
 * on at `off`, as `fs_read_at` reads them, for the writeback of a shared
 * file mapping: the bytes written, or a negative errno. In syscall_fs.c. */
int32_t fs_write_at(fd_entry_t *e, const void *buf, uint32_t count, uint64_t off);

#endif /* _FILEMAP_H_ */
