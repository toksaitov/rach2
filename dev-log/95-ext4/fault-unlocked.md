# Reading a mapped file's page without the file's lock

When memory is short, a fault of a mapped ext2, ext3 or ext4 file reads its page from the disk under the file's lock, and a file that a writable shared mapping has mapped is always read so. Reclaim takes a file's clean pages only under that lock, which it tries and never waits for. A program that reads a mapping larger than memory goes from one such read to the next, so reclaim finds the lock held, takes other programs' memory instead, and in the end a program is killed (#7171). A rest of one tick before the read, 902438c292, stopped most of the kills and left the reader at some 7,000 pages a second in a guest of 128 MB, where Linux reads 347,000.

**The repair:** the fault lets the file's lock go for the read, as Linux does. It notes the read on the file's record first. A write, a cut or a write-back of the page that comes meanwhile marks the note, and the page so read is then thrown away and read again.

The kills had a second cause, the kernel's rule of a sustained stall, which measured something else than the rule of `systemd-oomd` it stands for. [The rules that end a program](#the-rules-that-end-a-program) has its faults and repairs, and [What ran](#what-ran) the figures. The sections before them are from the sources, ours at 902438c292 and Linux 6.18.67.

## How Linux does it

* **A page joins its file before it is read.** `filemap_add_folio` (`mm/filemap.c:967`) locks the new folio (983) and puts it into the file's tree under the tree's own spin lock alone (`__filemap_add_folio`, 860). A second fault that comes to add the same page gets `-EEXIST` (888) and finds the first one's folio.
* **The read holds the folio's lock and no lock of the inode.** `filemap_read_folio` (2457) starts it, and the end of the transfer marks the folio up to date and unlocks it.
* **Others wait for the folio** (`lock_folio_maybe_drop_mmap`, 3236). They then look whether the folio is still the file's (3531) and up to date (3543). One that is not is read once more by the fault itself, and a second failure is SIGBUS (3594-3607).
* **The invalidate lock** keeps a page from being read out of blocks that a cut is about to free. A fault takes it shared around the adding and the read (3513), readahead does too (`mm/readahead.c:233`), and so does a read (`filemap_create_folio`, 2596, whose comment gives the reason). A cut and a punch take it alone (`fs/ext4/inode.c:6022`).
* **A cut** stores the new size (6084), then takes the pages out (6106): it locks each folio, so it waits for a read under way, and for its write-back (`mm/truncate.c:460`). A fault that has its folio asks the size again under the folio's lock (`mm/filemap.c:3580`).
* **A write** holds the folio's lock while it copies (`generic_perform_write`, 4259), and `page_mkwrite` while it marks the page dirty (3918).
* **Reclaim** tries the folio's lock (`mm/vmscan.c:1135`) and leaves a folio that anyone else holds or that is dirty (`__remove_mapping`, 768, 771). A read keeps it from one folio, never from the file's others.

## What relies on the file's lock here

A mapped file has a record (`struct dshare`, `rach2/sys/mm/filemap.c`) with a table of its pages in memory. The file's lock (`vfs_node_lock`), which every writer holds for its whole change, does four things for a fault's read:

* **The read sees one state of the file.** No write, cut or hole falls between the start of the read and the page's place in the table.
* **A change finds every page.** `filemap_disk_written` copies a write's bytes into the page in the table, `filemap_file_truncated` takes the pages behind the new end out and clears the last one's tail, and `filemap_file_zeroed` clears a hole's. Each looks into the table alone. A page still being read is not in it, so today's lock is all that keeps such a page from missing the change.
* **One read for each page.** A second fault of the page waits for the lock and finds it.
* **What the file is stays decided:** whether its pages may be the file page cache's own frames, or must be copies because a writable shared mapping exists (`stores`).

These do not rely on it:

* **The table** has a spin lock of its own.
* **The file page cache** refuses a page whose file changed after its count was taken (`filecache_epoch`).
* **ext2's own read** takes the node's lock for itself. While it is the only hold, it lets it go across a transfer and looks the blocks up again after (`read_fetch`, `rach2/sys/fs/ext2_file.c`). Today the fault's hold is a second one, so the lock stays held to the end. Without it the transfer is free, with no change in the driver.
* **The entry in the caller's page table** goes in only if no cut has passed over the address space since (`zaps`, `rach2/sys/mm/paging.c`).

A window's read (`filecache_fault`) already goes without the file's lock: its pages are locked in the cache and waited for there. This is the way while memory suffices. Below the low mark the cache gets no frame, and the page is read alone.

## The design

**A note, and no half-read page in the table.** Linux's way would put the page into the table locked, and everyone who looks there would have to know of it: the lenders of pages around a fault, `mincore`, the counts, the write-back, reclaim's walk. Here the reading fault puts a note on its record's list instead, on its own stack: the page, a number, and whether the page has changed. The page joins the table when it is whole, as today.

**One rule carries it.** A read begins in one hold of the file's lock and ends in another, and each change of the file lies within one hold. So a change comes

* before the beginning: the read sees it;
* after the end: it finds the page in the table;
* or between the two: it finds the note, and marks it.

That is what Linux has from the folio's lock and the invalidate lock together. One thing is better here: a cut or a write marks the note and goes on, and never waits for the disk.

**The fault,** once it has found its page neither in the table nor in the cache, and the window has not brought it:

1. If another fault is reading the page, it lets the lock go, waits for that one read to end, and looks again. It waits once. A page that is there then is a minor fault, as on Linux.
2. It puts its note on the list, with the cache's count of changes, and lets the lock go.
3. It takes a frame and reads the page into it, or copies it from the cache when the file's pages must be copies.
4. It takes the lock, takes the note off, wakes who waits for it, and looks for the page again.
   * It is in memory by now: that frame is used, and its own goes back.
   * It is behind the file's end by now, or there is no memory: that is the answer.
   * The note is marked: the frame goes back and the fault begins again at 2, once.
   * The read failed: its error is the answer.
   * Otherwise the page joins the table and the cache. Whether as the cache's frame or as a copy is decided only now.
5. After two marked reads it reads under the lock, as today, so that a program that writes the page all the time cannot hold the fault up forever. The page's blocks are then in memory as a rule. It does so as well when it has a frame and no temporary mapping of it: on i686 each read under way holds one of a fixed number, and under the lock there is one read of the file at a time.

**The run** (`disk_run_fetch`, #7192, in the same release). With the design above alone a page was still read by itself, through the disk's buffers, whenever the cache got no frame or a writable shared mapping existed. The fault now reads the absent pages round its own too, each into a frame of its own:

* From 16 pages before the fault's page, 32 in all, up to the first page that is in memory or being read. After 100 misses in excess of the hits, the page alone, as with the cache's window.
* The note covers the run and has a mark for each page, so a write of one page costs that page alone. Pages that are marked, failed or brought by another fault meanwhile are left out. When the fault's own page is among them, steps 2 to 5 read it by itself.
* The frames are taken down to 32 below the min watermark, first for the pages behind the fault's. The next fault finds the free count short and reclaims before it holds any lock.
* `read_frames` starts the transfers under the file system's own lock and returns, and the fault waits for them with no lock at all.
* The bytes past the end that the file had as the read began are cleared before the page joins. A file that grew has zeros there, or a write that marked the page.
* While the free count was under the high watermark, the cache was not asked first, since it gave a few of its oldest frames and the rest was read page by page. #7202 changed that: the cache now gives a fault's window frames down to the same 32 below the min watermark, and the run is left to a file stored into and to a page the cache did not bring. [The next window](#the-next-window) says why.

**The blocks that say where the file lies** went from memory at each batch of reclaim, once the run was in. Without swap kswapd asked the buffer cache for the whole batch before anything else. Each run then waited for those blocks to be read again, under the file's lock; reclaim found the lock held at 97 to 99 of 100 looks, got nothing and took the blocks again. With four readers at 128 MB that made the run slower than none. Each cache is now asked for its part by its size, as with swap (`sources_round`, `pressure.c`), and only a round of direct reclaim that found nothing asks them for all.

**Who marks,** always under the file's lock:

| Change | Pages |
|---|---|
| `filemap_disk_written`, a write of any kind | those with a byte written |
| `filemap_file_truncated` | from the one with the new end on, that one too, since its tail must read as zeros if the file grows again |
| `filemap_file_zeroed`, a hole or zeros | those with a byte cleared |
| `dshare_write_word`, the write-back of a mapping's stores | each one written |

A file that grows needs no mark: a page under way has no stores of a mapping, and its bytes behind the old end were read as zeros. A first writable shared mapping needs none, since step 4 asks again whether pages must be copies, and the cache's count refuses the frame.

**The list** changes under the file's lock and the record's innermost spin lock (`bits`), and a waiter, who may not take the file's lock, reads it under the latter. Waiters sleep on one of 64 queues by record and page, as those for a page of the cache do. A wait names the read by its number, not by its page, so another read of the page does not prolong it.

**Who still reads under the lock:** a fault that may not sleep, and one whose thread holds a file's lock or a mount namespace's already. The latter two may hold what the other reader needs to end, so they may neither wait for it nor let the lock go. An overlay's upper file has its mount's namespace lock as the file's lock, which is why that one counts too.

**#7171's rest** goes out of the fault. It gave reclaim the lock for a tick, and reclaim now has it for the length of each read. The rest of a write-back pass stays, since a pass still holds the lock while it writes.

**A reader beside two writers of the same file** had a program killed at 902438c292 too. Such a file is always read a page at a time, and step 2 is what helps it: reclaim gets the lock during each of those reads, where it found it held by the reader or by a writer. The rule's repair helps it as well, and which of the two would do alone was not measured.

## The races

| Meanwhile | What happens |
|---|---|
| **A cut** before the page | The size is asked again at step 4: SIGBUS, as on Linux. The blocks may be another file's by then: ext2 looks a page's blocks up again after each transfer, and what was read is thrown away anyway |
| **A cut, then growth** past the page again | The size is no help. The note is marked, and the page is read again, as zeros |
| **A cut inside the page** | Marked. The second read has zeros behind the new end |
| **A hole or zeros** | Marked, and read again |
| **A write(2)** of the page | Marked, and read again. Half of the write's bytes cannot stay |
| **Reclaim** | It finds the file's lock free and takes the file's other pages. The page under way is in no table, and its frame has one owner. A page that has joined and is not mapped yet is left alone, since the fault's reference shows (`disk_may_take`) |
| **Write-back and reclaim of the same page** | The one case where a mark saves data that no system call changed. A second fault, which may not wait, reads the page under the lock. Its program stores into it, the pass writes the store to the file, and reclaim takes the page. The first read still has the bytes from before the store. Without the pass's mark they would join the table, and the next store beside them would write them over the file's |
| **A second fault** | It waits for the first one's read and finds the page. If it may not wait, it reads for itself under the lock. The first then finds that page and gives its own frame back |
| **A read that fails** | Its error goes to its own fault. Nothing is left in the table or on the list. Whoever waited reads once for itself, as Linux reads once more |
| **No frame** | The same, and the fault takes its usual way: it frees memory with no lock held and comes again |
| **A first writable shared mapping** | Nothing changes (#7205): the page joins the table and the cache as one frame, before the first store or after it. Until #7205 the mapping dropped the cache's pages of the file, and the frame stayed the mapping's own |
| **An unmount, or the last mapping's end** | Neither can come: the fault holds its mapping, and that the record, the file and the mount. The list is empty when a record goes |
| **A device that is gone** | The read fails with EIO |
| **SIGKILL** | The read and the wait go to their end, as Linux's read does; both end with the disk's answer |

## The next window

#7202, the second line that #7192 left. Until then a fault waited for its whole window, and the next one was asked for only by the fault that found nothing in memory.

**What the measurement showed.** The old kernel had no request at the disk for 77% of a run of one reader. Its 9,600 requests had 19 pages each. Linux made 7,700 of 198 pages, since it takes a window of 8 MiB on a disk that says it rotates and names no best size (`optimal_io_size`), as QEMU's do. That window is most of the four to five times in the last table of [What ran](#what-ran). On an SSD, as in the LENOVO, Linux's window is 128 KiB like ours, and with that Linux is some 1.3 times the old kernel. The rest was in three places: the wait for each window, the file's lock, which reclaim found held in 60 to 92% of its tries, and the flushes of other processors' translations.

**The mark** (`disk_window`, `disk_read_ahead`). A window has a mark on one of its pages, a bit of the page's record in the file cache. The fault that comes to that page takes the mark away and starts the next window without a wait, as `do_async_mmap_readahead` does.

* A miss reads the 32 pages round it, marked at the first page of the last quarter. A window the mark starts is the next 32 pages from the first one missing, marked there, so one request is always a whole window ahead.
* A window round a miss ends at the first page in memory on either side. Linux goes on past such pages. At random most of a file is in memory, and with the longer window such a reader got a quarter fewer pages.
* A window ahead does go over up to four pages in memory between two that are missing, with one request and one frame for the bytes nobody needs. Reclaim leaves such holes, and a request costs more than a few pages.
* A marked page is never mapped round another's fault. Its own fault has to come.
* A file that has missed often is read a page at a time, as before. `MADV_RANDOM` reads the page alone and starts nothing, `MADV_SEQUENTIAL` reads 32 pages from the fault on, and a program's text has a window without a mark, all as on Linux. The two advices were accepted and forgotten before. `smaps` now shows them as `rr` and `sr`.
* While a fault that a group's `memory.max` refused waits for its frame, its thread reads pages alone and starts no window ([the controllers' Readme](../../rach2/sys/proc/controllers/Readme.md)).

**Short memory.** The window takes frames down to 32 below the min watermark, like the run before it. With the read's rule, the high watermark, it got no frame as long as kswapd worked, which is all the time for a file larger than memory.

**The file's lock.** Reclaim only tries the lock, since it may not sleep there. Several readers hold it most of the time, each for a moment, and a page that reclaim leaves for that goes back to the young end of its list. It then stays as a hole in what the next pass has to read. Reclaim now waits up to 20 us for the lock (`dshare_try`), and after a wait in vain not again until it has found the lock free at once. A page it takes also leaves the file cache in the same step (`disk_give`), where the frame came back only when the cache's own list came to it. #7280 took the wait and the try away: [reclaim needs no lock of the file](#no-lock-of-the-whole-file).

**The flushes.** With four readers and little memory, 60 to 80% of all four processors went into `smp_tlb_shootdown_spaces` on a busy host. Each batch of 32 pages that a processor reclaims ends with a flush on the others, and one lock covered each flush from the request to the last answer. Linux has no such lock. Each processor now counts the full flushes asked of it and those it has answered. A sender adds one, sends an interrupt only when no answer is outstanding, and waits for its own number. One flush answers all who asked before it.

**The races** of a window that nobody waits for:

| Meanwhile | What happens |
|---|---|
| **A write or a cut** of a page being read ahead | It drops the page from the cache, and the read's end finds no page of that frame there and changes nothing. A window whose pages join the cache only after the change is refused by the file's count of changes |
| **A fault** of a page being read ahead | It finds the page locked in the cache, waits for that page alone and is minor |
| **Two faults** of the marked page | One takes the mark, under the cache's lock. The other finds none |
| **A read that fails** | Its pages leave the cache. The fault that comes to one reads it itself and gets the error |
| **Reclaim** of a page read ahead and not yet used | It may go, as any page of the cache. The fault then misses |
| **A first writable shared mapping** | Nothing changes (#7205). Until then it dropped the cache's pages of the file, and no window ahead was started from then on ([below](#a-file-that-a-mapping-stores-into)) |
| **The last mapping's end, an unmount** | The fault that starts the window holds the mapping until every request is with the disk. After that a request names no mapping and has a reference to each of its frames, as one of read(2)'s windows |
| **A flush asked during another's answer** | The processor reads the count again after a full barrier, and flushes again |

**In figures,** pages a second, on 2026-12-26. The guests ran one at a time in turns, on disks in the host's memory. 5e2620cc1e is the milestone without #7202. Linux 6.18.67 has 22 MB more, and takes a window of 128 KiB on an SSD and of 8 MiB on these disks.

| Guest | 5e2620cc1e | a533680600 | Linux, 128 KiB | Linux, 8 MiB |
|---|---|---|---|---|
| one reader, 128 MB, 2 processors, AHCI | 132,000; 143,000 | 157,000; 160,000 | 169,000 | 375,000 |
| the same, virtio | 191,000 | 258,000 | 251,000 | 389,000; 427,000 |
| the same, virtio, ext4 | 167,000; 183,000 | 253,000; 213,000 | 344,000; 276,000 | |
| the same, virtio, i686 | 123,000; 168,000 | 219,000; 247,000 | | |
| the same, virtio, through a writable descriptor | 168,000; 213,000 | 199,000; 200,000 | 308,000; 311,000 | |
| the same, virtio, at random | 44,000; 22,000; 26,000 | 44,000; 43,000; 21,000 | 8,000 | |
| four readers beside 200 MB in use, the LENOVO's settings, 512 MB, 4 processors, virtio | 177,000 to 289,000 in 4 runs | 355,000 to 388,000 in 4 | 640,000 to 671,000 in 3 | 684,000 |
| memory to spare: one reader, a file of 640 MB once, 1 GiB, AHCI | 158,000; 180,000 | 242,000; 281,000 | 190,000; 227,000 | 891,000; 876,000 |
| the same, four readers, 4 processors, virtio | 1,021,000 | 1,100,000; 1,039,000 | 1,630,000 | 1,589,000 |

No page was wrong in any run.

The host's other work decides much. These runs are from times when a guest's processors waited for one of the host's in at most 7% of their time. With half of the time lost so, four readers get 50,000 pages with the old kernel, 50,000 to 59,000 with the window ahead alone, 65,000 to 83,000 with the flush's repair too, and Linux 148,000. The figures of #7192 below are from such times.

What is left between us and Linux with four readers and little memory is in two places, by samples of the processors: reclaim's wait for the file's lock, some 14%, and the other program's memory, which goes to the compressed swap and comes back, some 15%. #7280 removed the first.

### A file that a mapping stores into

#7205, the first of the two lines that #7202 left. The first shared mapping through a writable descriptor dropped the cache's pages of its file, and from then on the table had frames of its own, which the cache did not know. A window ahead would have had each page twice, so none was started. The cache now keeps its pages. A fault takes the cache's frame into the table, as for any other file, and the two have one frame of a page, as Linux has one folio. Every special case of such a file in the faults is gone.

What a window under way must not do is bring back bytes from before a store. Each race of the table above, for a file stored into:

| Meanwhile | Why the store stays |
|---|---|
| **A store** into a page being read ahead | It cannot come. The page is in no table until its read has ended, so no program has it mapped |
| **A store** into a page of the table, while the cache has the page too | It is the same frame |
| **A fault that may not wait** reads the page under the lock, into a frame of its own, while the window's read of it is under way, and its program stores into it | The table's page is looked for first, by every fault and by read(2) (`file_read_cut`), so nobody gets the cache's. A dirty page does not leave the table before it is written, and the write is a write of the file: it drops the cache's page, whether its read has ended or not, and raises the count, which refuses a window that has yet to join |
| **Write-back and reclaim** of that page after it | The same. When reclaim takes the page from the table, the cache's older one is gone since the write |
| **A write or a cut** | They change the page in the table and drop the cache's, as before. When both were one frame, the table keeps it |
| **A cut inside the last page, then growth** | Write-back clears what is past the end, and so does growth before it moves the end (`filemap_file_grows`), in the frame that both have |
| **Two faults of the mark, a failed read** | Nothing of them depends on who stores |
| **Reclaim** of a page read ahead | It takes a clean page out of the table and the cache in one step (`disk_give`) and leaves a dirty one to the write-back |
| **The last mapping's end, an unmount** | The last mapping writes its dirty pages back first. The cache keeps the pages that no write dropped |
| **An overlay's upper file**, which has a record of its own beside that of the file behind it | Both tables take the cache's frame, so a store through one is seen through the other. Each table keeps its own marks of what to write, and reclaim leaves a frame that another table has (`disk_may_take`) |

### A disk that turns

#7205, the second line. A disk with a head needs some 8 ms to move it, in which it could read 1 MB, so with several readers the length of a window decides the rate. Linux takes a window of twice the best size the disk names, and of twice its largest request where a disk that turns names none (`blk_apply_bdi_limits`, block/blk-settings.c:63-86). We now do the same (`block_ahead_sectors`): 2 MiB on AHCI, ATA and virtio, whose requests go to 1 MiB, and 1 MiB on a USB disk. Linux's requests go to 4 MiB, and its window to 8.

* **What turns:** an ATA disk whose IDENTIFY word 217 is not 1, which covers one that does not say; every virtio disk, which has no word for it, as on Linux; and a USB disk whose medium cannot be taken out. Linux takes a stick for one too, since its USB driver does not ask. Here a stick keeps 128 KiB: it has no head, and a program started from a slow one would wait for 2 MiB around each fault.
* **What is said:** `queue/rotational`, `read_ahead_kb` and `max_sectors_kb` in `/sys/block`, which were the same three constants for every disk, and `BLKRAGET`, now give the disk's own.
* **The bound by memory:** past 32 pages a window takes at most a sixteenth of the pages that are free or the cache's. Each reader has up to two windows in memory, so four readers fill half of it. Linux has no such bound. The first 32 pages may still take frames down to 32 below the min watermark, the others only down to it.
* **ext2's block of pointers:** the driver looked up the places of a whole window before it started any of it. Once in each 4 MiB of a file it had to read a block of pointers for that, which lies behind the first pages of the window, so the head went over those, read the block and came back: 22% of the disk's time for one reader. The pages in front of the block now start first (`frame_map_turns`), as Linux's do when its reader goes to sleep for the block. A file of ext4 with extents has no such blocks.

The disk of these runs is a server of QEMU's NBD protocol with one head: 8 ms for each request that does not go on from the last one, or the time of the bytes between when that is less, and 150 MB/s. It is `slowdisk.c` of [queue-logins](../92-apps/queue-logins/) with [head.patch](stores/head.patch).

**In figures,** pages a second of readers in order of a mapped file, each of its own part, on 2026-12-26: 512 MB, a file of 1 GiB, two processors. The first figure of each entry is from a quieter host than the other two. The old window's first figures are those of a kernel with the first line alone, and #7205's first on USB those of a draft of its change of ext2's pointers. No page was wrong.

| Disk | Readers | The old window | #7205 | Linux 6.18.67 |
|---|---|---|---|---|
| SATA | one | 18,700; 15,000; 13,600 | 26,500; 24,900; 29,500 | 32,900; 16,800; 25,300 |
| SATA | four | 4,500; 4,300; 4,100 | 15,100; 16,000; 14,200 | 25,700; 18,000; 24,000 |
| USB | one | 14,400; 9,500; 9,900 | 19,400; 7,900; 10,300 | 24,600; 8,700; 17,900 |
| USB | four | 3,400; 2,600; 2,800 | 12,500; 6,100; 7,500 | 12,000; 5,900; 9,700 |

One reader of a file larger than the memory, 128 MB (Linux 150), one processor, disks in the host's memory, the kernels in turn, two runs each:

| Mapping | Disk | Before | #7205 | Linux 6.18.67 |
|---|---|---|---|---|
| writable | virtio | 108,600; 162,600 | 286,100; 371,200 | 277,100; 326,500 |
| writable | SSD | 146,000; 119,400 | 174,700; 157,500 | 153,400; 135,100 |
| read-only | virtio | 235,100; 228,800 | 200,200; 266,600 | 247,800; 332,400 |
| read-only | SSD | 163,100; 135,200 | 187,000; 143,500 | 138,200; 134,900 |

### A USB disk

#7216. The reads ahead of a USB disk still waited in the fault that started them, 128 KiB at a time.

* **The cause:** `block_read_frames_async` starts a read without a waiter only on a device that takes page frames (`BLOCK_FRAMES`), and the storage driver took a buffer alone. The fault then read the window itself, through a buffer and a copy.
* **The change:** `xhci_submit_frames` gives the controller the frames of a bulk transfer, one block for each, and `usb/msc.c` hands a read's frames on to it. The fault starts the window and goes on when its own page is there, as on SATA. The stick still has one command at a time, and the other reads wait in the driver's queue. A controller without 64-bit addresses fills pages below 4 GiB, and the bytes are copied from there. No line of a write or a flush changed.
* **A fault met on the way:** a disk could be taken down while the end of such a read still used its record. `block_device_holds` counted a read in flight and one given up on, and not one that was answered and whose completion had yet to return. An unmount waits for no such read, so nothing else holds a stick that is pulled then, nor a virtio disk that is unbound, whose reads went this way before. Such a read now counts until its completion has returned.

**In figures,** pages a second of the same readers, file and disk as above, the kernels in turn on 2026-12-26. The stick is the same server without the 8 ms and says that its medium can be taken out. No page was wrong.

| Disk | Readers | Before | #7216 | Linux 6.18.67 |
|---|---|---|---|---|
| USB, a head | one | 21,300; 19,600; 21,000 | 25,900; 24,600; 26,100 | 25,100; 25,500; 26,800 |
| USB, a head | four | 12,300; 14,100; 13,700 | 14,900; 15,800; 15,600 | 12,000; 12,000; 11,800 |
| USB stick | one | 20,800; 21,100; 20,600; 21,200; 21,000; 19,500 | 19,900; 23,000; 23,000; 23,100; 23,000; 21,200 | 25,500; 25,600 |
| USB stick | four | 18,300; 20,900; 19,500 | 23,000; 23,200; 19,800 | 25,900; 25,600; 26,100 |

On i686 one reader of the disk with a head has 24,900 and 25,200, where it had 20,200 and 19,700. SATA and virtio, which the change does not touch, stayed as they were: one reader of the SATA disk with a head 34,700 and 34,700 before, 34,600 and 34,800 now, four 19,500 and 19,500 before, 20,100 and 19,000 now; four readers of an SSD on the average of four rounds 204,000 before and 213,000 now, of a virtio disk 419,000 and 426,000.

**What goes wrong under such a read** is forced by [run.py](usb-ahead/run.py), on ext2 with two readers, on a kernel with [force.patch](usb-ahead/force.patch) and a disk with [disk.patch](usb-ahead/disk.patch), while other reads wait behind it: the data stage stalls; it fails, and the class's reset runs; the disk falls silent past the transfer's time; the disk refuses the read; the stick is pulled; it is pulled while its volume is unmounted. Each read started ended once. The pages of a failed one were let go, and the fault that came to one read it again, so that after all but a pull no page was refused or wrong. After a pull the reader gets SIGBUS, the unmount ends, and the next stick is read whole. The first five passed on both architectures as an earlier draft of the program ran them, and all six on x86-64 as kept. A stall, a failure and a pull passed too with every frame above 4 GiB and a controller held to 32 bits. Two controls fail as they must: a kernel that leaves the failed read's completion out stands still, and one without the repair of `block_device_holds`, in which the end of the failed read is held for 0.4 s, takes the disk down before that end has returned.

### No lock of the whole file

#7280. Several readers of one large file still met at its lock. A fault let it go for the read from the disk alone, and took it for everything else, so that one reader at a time looked for its page, asked for its window and put its pages into the table, and reclaim waited up to 20 us for the lock before it took a page.

**Measured first,** on the milestone before the change, 75ec6c571a: four readers of 640 MB in 384 MB, each in a quarter of its own. 27% of all processor time was reclaim that spun for the lock (`dshare_try`) and some 5% faults that waited for it. A trial in which faults shared the lock and reclaim took none, not safe beside a write or a cut, moved the median of four rounds from 261,000 pages a second to 569,000, where Linux had 670,000. With the whole file in memory the lock took 1%.

**What needs the lock now:**

| Step | Lock of the file | Linux |
|---|---|---|
| A fault finds its page in memory | none: the table's own spin lock, in one hold with a reference on the frame (`shmem_lend_run`) | none, `filemap_get_folio`, `mm/filemap.c:3485` |
| A fault brings pages in | shared with any other fault (`vfs_node_share`) | the invalidate lock, shared, 3513 |
| The file system finds the blocks | ext2's and ext4's own lock of the file, shared too | `i_data_sem`, shared, `fs/ext4/inode.c:784` |
| A write, a cut, a hole, a write-back | alone | the inode's lock and each folio's |
| A fault marks a page as stored to | shared | the folio's lock |
| Reclaim takes a page out | none: the table's lock (`shmem_take`) | the folio's lock and the mapping's own, `__remove_mapping`, `mm/vmscan.c:725` |

**The three rules that take its place:**

* **A page stays while someone has it.** Whoever finds a page in the table takes a reference on its frame in the same hold. Reclaim takes a page out only when nobody but the table, the file cache and itself has one and no store has marked it, and it looks at both in the hold that takes the page (`disk_may_take`), as Linux freezes the folio's count. So the write-back, a write(2), a growth of the file and a read(2) take a reference for as long as they are at the page's bytes, where the file's lock kept reclaim away.
* **A cut sets the size first.** Without the lock a fault takes a page only up to the size that the table has. A cut sets that size, then takes the entries of all programs away and counts them (`zaps`), then takes the pages out of the table. A fault that found its page before the size was set sees the count moved and begins again.
* **One read for each page still.** Two faults that share the lock look whether a page is being read and note their own read in one hold of the record's innermost lock (`disk_read_begin`). The pages join the table before the note goes, so that whoever waited finds them.

A fault that may not sleep, or whose thread has a file's lock already, takes the lock alone as before.

**In ext2 and ext4** the read of a file into frames shares the driver's own lock of the file, so what it notes in the file's node had to bear that. The run of blocks that ext4 keeps from its last look is read and set by a count of its turns: a look during another's change does not use it. The place of a run of blocks is asked for once, where it was once for each block.

**In figures,** pages a second, the kernels one after another on a virtio disk in the host's memory, ext4, 4 processors, x86-64 unless it says another, on 2026-12-27. Each entry is the median, with the lowest and the highest round. "Before" is 75ec6c571a. Linux 6.18.67 has 22 MB more and a window of 128 KiB like ours.

| Guest | Before | #7280 | Linux |
|---|---|---|---|
| four readers of one file, 384 MB, 5 rounds | 522,000 (500,000 to 527,000) | 873,000 (396,000 to 889,000) | 995,000 (822,000 to 1,032,000) |
| the same through a writable descriptor, 3 | 344,000 (196,000 to 493,000) | 717,000 (362,000 to 854,000) | 857,000 (448,000 to 990,000) |
| the same, i686, 3 | 468,000 (431,000 to 478,000) | 726,000 (667,000 to 769,000) | |
| beside 200 MB in use, 512 MB, 3 | 529,000 (463,000 to 543,000) | 771,000 (761,000 to 797,000) | 717,000 (676,000 to 784,000) |
| one reader, 128 MB, 2 processors, 3 | 334,000 (330,000 to 336,000) | 335,000 (334,000 to 340,000) | 436,000 (429,000 to 457,000) |
| the same four with read(2), 384 MB, 3 | 1,914,000 (1,774,000 to 1,953,000) | 1,779,000 (1,180,000 to 1,909,000) | 1,822,000 (1,268,000 to 1,858,000) |

The host's other work moves each figure by a third and more, so only kernels of one row compare. In the profile of four readers no wait for a lock of the file is left. Reclaim's own work, the flushes of other processors' translations, 10%, and the wait for the disk are what remains.

**A stick** has another cause, which stays. One reader there got 23,600 pages a second at most, 22,700 before, and Linux 25,400 with its own window of 1 MiB. Linux with our 128 KiB got 22,700. A stick has no head to move, and a long window of its slow bytes holds up what else is read from it ([above](#a-disk-that-turns)).

**The proof** is in [readers](readers/). `beside.c` has six readers of a file larger than the memory beside a process that writes, punches holes, cuts the file and lets it grow, and holds each word they find to its page and its generation. `force.py` makes the three short moments long, and takes the guard of one away: the count of turns, the reference, the size. With each guard gone a reader finds bytes that are old or another page's. With all three, and the moments as long, none did in 29 million looks on both architectures.

### Room for the next window

#7299. One reader of a file larger than the memory still had some three quarters of Linux's rate, and no lock was in it. Four readers did not show it, since one reads while another waits.

**The cause.** A trace of the windows showed it. On a disk that turns a window has 512 pages, more than the free frames of a guest of 128 MB between its watermarks. A window takes no frame below the min watermark, so with memory short it ended after 32 to 169 pages. The page whose fault starts the next window, the mark, lay past that end. So no window was ahead any more, and the reader slept for the disk at each request, some 2,400 times a second and 47% of the time, where Linux waits 1%. On Linux the allocations of a window ahead reclaim for themselves (`readahead_gfp_mask`, `include/linux/pagemap.h`, forbids only the retries), and kswapd goes on once to a boosted watermark (`balance_pgdat`, `mm/vmscan.c`).

**The repair:**

* **The reader makes the room.** Before it starts the next window it gives back what the free count lacks of the window above the min watermark (`mem_reclaim_ahead`, `rach2/sys/mm/pressure.c`). When the window after would not fit either, kswapd gives back as many frames past the high watermark, once.
* **Only clean pages of files make it.** Such a reclaim swaps nothing, writes nothing and passes over what `memory.low` protects. Four batches in a row that gave nothing end it, and the window is then shorter.
* **A window that ends early keeps its mark,** on the first page of the last quarter that it read (`fc_mark_cut`, `rach2/sys/mm/filecache.c`).
* **The rule that ends a program does not count it.** Four readers make room for half their time, and none of them lacks a page. Counted as any other stall, their figure stood at 48 to 54%, where the rule begins at 50. A kernel with that count and the limit at 30% ended a reader after 20 s; with the limit as low and the count as it is now none ended. `/proc/pressure` and `memory.pressure` show the stall.

A window that a fault waits for, and a reader that jumps about, reclaim as before. No flush, no order of writes and no sync is touched.

**In figures,** pages a second, a file of 640 MB on ext4, a virtio disk in the host's memory, the kernels one after another, on 2026-12-27. Each entry is the median, with the lowest and the highest round. "Before" is 4f767e07ca. Linux 6.18.67 has 22 MB more and its window of 8 MiB.

| Guest | Rounds | Before | #7299 | Linux |
|---|---|---|---|---|
| one reader, 128 MB, 2 processors | 5, Linux 3 | 317,000 (258,000 to 352,000) | 814,000 (740,000 to 906,000) | 416,000 (412,000 to 450,000) |
| the same, i686 | 4 | 290,000 (262,000 to 317,000) | 456,000 (396,000 to 621,000) | |
| the same on an SSD, whose window is 128 KiB | 2 | 217,000 and 276,000 | 228,000 and 239,000 | |
| four readers, 128 MB, 4 processors | 10, Linux 2 | 748,000 (567,000 to 832,000) | 1,010,000 (791,000 to 1,150,000) | 521,000 and 573,000 |
| four readers, 384 MB, 4 processors | 4 | 440,000 (414,000 to 447,000) | 526,000 (483,000 to 901,000) | |

In each of the ten pairs of rounds of four readers in 128 MB the new kernel was the faster one. The host's other work moves every figure: of ten other pairs, some on a host with more to do, two had it slower, 407,000 against 602,000 and 526,000 against 694,000. The four readers in 384 MB were measured in such an hour; in a quieter one an earlier form of the change, which woke kswapd at every window, had 904,000 and 962,000, the old kernel 802,000 and 803,000, and Linux 811,000 and 859,000. The reader now waits for the disk 0.3% of the time, and its two processors are idle 1% of it: what remains is the reclaim's own work.

### Stores, a power cut and a refused write

The manager asked for more than the speed, since the bytes of such a file now lie in one place where they lay in two.

* **A store is seen by read(2), and a write by the mapping, at once and from another process.** [hold.c](stores/hold.c) forces it: each read of the disk takes 10 ms, a reader goes through the file by its mapping or by read(2), and a second process changes pages up to 60 in front of it, which the window has under way. 41 to 51 rounds passed on ext2 and on ext4, on both architectures, and on an overlay whose upper file it is. A kernel whose writes leave a page alone that is being read fails in the first round. The suite's `maprace`, which races faults with reclaim, writes, stores, cuts and punched holes, passed too, on its ext2 and by hand on ext4.
* **What a sync covered is on the disk after a power cut,** also with memory so short that reclaim takes the pages between a store and its sync. That is the load `mapped` of `ext2cut`, which passed on ext2 on both architectures and with blocks of 1 KiB. `ext4cut` had no such case and now has two, `rach2-ext3-mapped` and `rach2-ext4-mapped`. A kernel that skips one sync in four fails there.
* **A page whose write the disk refuses is told by the next `fsync`,** with the error EIO: by the `fsync` or the `msync` that writes it, and by the next `fsync` when a `sync` wrote it, or a `sync` after the `munmap`. The answers are the same as before #7205. The volume is read-only after that, which #7207 repairs. On the two branches merged the file alone has the error, once; its next `fsync`, that of another file and a later store of the same page go well, and a new mount has them. This holds on ext2 and ext4, over old bytes and in a hole, and on an overlay over ext4.

## What it does not do

* A stick keeps a window of 128 KiB, and one and four readers get 76% to 90% of Linux's rate there.
* On AHCI a machine of less than some 300 MiB has a shorter request, and so a shorter window, 856 KiB with 128 MiB, since its polled buffer bounds the request.
* A write-back pass keeps the file's lock while it writes. A fault of a page in memory needs no lock and goes on beside it, one that has to read waits for the pass to rest.

## The rows of the host test

`tests/host/filemap_hosttest.c`, `--unlocked-only` for these alone. The stand-in for the file system's read runs the other party in the middle of the read, so each race is forced:

* the read is made with the file's lock free;
* a write of the page, a write of another page (no second read), a cut before it, a cut inside it, a cut with growth after it, a hole;
* the page brought meanwhile by a fault that may not wait;
* the same page stored to, written back and taken by reclaim meanwhile;
* a second fault that waits, finds the page and counts as minor; one whose first reader failed; one that finds another read of the page after its wait;
* a failed read, one that failed while the page changed, a refused frame, a refused mapping of it, a writable shared mapping made meanwhile;
* a page that changes at every read, whose third is under the lock;
* a thread that holds a file's lock, and one that holds a namespace's;
* no note left after any of them, and each frame given back once.

For the run the model has a file of 48 pages with a frame and a count of references for each: the run's bounds, too few frames, a page of it written, cut off, brought by another or failed, the fault's own among them, a call that starts only some pages or none, answers that come after the call, the end of the file, and a file stored into. `mmnotify_hosttest` has the rows of the buffer cache's part.

For #7280: `filemap_hosttest` has a lookup beside a cut that has set the size and not yet taken its page, two faults that share the lock and one page, a run whose page another begins to read while the frames are taken, and reclaim beside a fault, a write-back, a write(2), a growth and a read that each have a page of it; `tmpfs_hosttest` the taking of a page by its condition in one hold; `ext2_hosttest`, `--file-share-only` for these alone, and `ext4_extents_hosttest` the reads that share a file's lock and the kept run that a second reader sets meanwhile.

For #7299: `filecache_hosttest` has a long window with memory short, which ends at the min watermark with its mark moved into what it read, and the same window whole where reclaim makes the room that it asks for.

For the next window: `filemap_hosttest` has the pages and the mark of each kind of window, what starts one ahead and what does not; `filecache_hosttest` has the mark's life in the cache, the reads over holes, a window ahead whose pages a write drops, and the frames a fault's window may take; `smp_hosttest` has the flush: no lock held, one interrupt and one flush for two who ask, a flush asked during another's answer, the counts' wrap, and a processor that goes offline.

For #7205: `filemap_hosttest` has the windows of a disk that asks for 40 pages, round a fault, ahead, over a page past the 32nd and in order, and the runs and windows of a file stored into; `filecache_hosttest` a window of 80 pages, what it reads with no heap for its arrays and with memory short, and how long the disk and the memory let a window be; `block_hosttest`, `msc_hosttest`, `virtio_blk_hosttest` and `devfs_hosttest` which disk turns and what `BLKRAGET` says; `ext4_groups_hosttest` the pages in front of a block of pointers.

## The rules that end a program

Two rules of `pressure.c` stand for `systemd-oomd`, which Rach2 does not run: a unit whose `full` memory pressure over ten seconds stands at 50% for 20 s loses a program, and so does a machine whose swap is more than 90% full. The limits are Fedora's and were not changed. What the rules read was wrong in eight places, each a commit:

* **kswapd counted as a stalled program.** The kernel's reclaim, alone on a processor, held the figure near 60% while the programs stalled 15% of the time. The faster a reader, the more kswapd runs, so the repair of the read alone brought the kill nearer. On Linux kswapd is in no unit.
* **One figure for the machine.** `systemd-oomd` judges each unit by its own `memory.pressure`. The rule now does the same for each group right below the root and for the programs of the root group itself, with 20 s for each, and ends a program of the unit that stalls.
* **Full swap alone ended a program.** `SwapUsedLimit` asks that more than 90% of memory be used too, by `MemAvailable`.
* **`MemAvailable` left out a page of a mapped file that had left the file cache.** With 412 MiB of such pages of 495 it said 0. Each frame now has a mark for each of its two holders, the cache and the file's table, and counts once while either has it.
* **The clock of the refault history stood still at an activation.** Linux moves it when a scan makes a page active. Without that an eviction seems more recent than it is: 71% of the pages a thrasher read back joined the active list, where Linux has 35 to 40%.
* **Every page that came back soon was a stall.** Linux marks only one that was active before it went (`PG_workingset`).
* **A thread asleep in a stall was taken for one of the ready threads,** so that a stall beside a working thread counted as `full`, 2% of the time on a machine where nothing stood.
* **A victim that was due was put off** for a second whenever the free count stood at the high mark at that moment, up to nine times. kswapd brings it there all the time for a program that takes the frames again at once. It is put off now only when memory was short at no look of the last second, or with twice the mark free.

Two more faults ended a second program beside the right one, both on several processors, in the milliseconds in which a victim's pages come back:

* **A victim counted as given back when the taking back began.** Another processor found memory as short as before, with no victim to wait for, and chose the next program. This is older than the work here. Linux has two marks, `MMF_UNSTABLE` before its reaper and `MMF_OOM_SKIP` after it; `reaped` and `reap_over` in the space's record are ours. No wait for a victim lasts longer than a second, so that one whose pages cannot come back lets another be chosen.
* **A victim due for full swap stood after the shortage had ended,** by the repair of the put-off above: the reading that made it due fell between the choice of the runaway and the return of its pages, and a program was ended with 430 MiB free. Swap and memory are now read again before the kill.

The first came once in 32 guests. Eight small programs that map, touch and give back 2 MiB all the time beside a runaway bring it once in some 24 rounds of half a second, and with the taking back stretched by 50 ms in most rounds.

**The figure beside Linux's.** One program of four threads that thrashes its own memory, alone in a group, 128 MB (Linux 150), 2 processors, x86_64; the mean `full` from 28 to 36 s of three runs each, by turns, one guest at a time:

| Disk | Rach2 | Linux 6.18.67 |
|---|---|---|
| as fast as the host's memory | 26, 26, 27 | 31, 32, 31 |
| 5000 requests a second | 52, 52, 50 | 49, 45, 46 |

* The two are near and not inside each other's spread. Two runs of Linux on the slow disk, minutes apart, gave 56 and 45 to 49.
* The parts differ more than the sum. In 3 s of four threads on the fast disk Linux's reclaimed for themselves for 4.0 s and waited 1.3 s for pages; before the last two repairs ours waited 7.0 s and reclaimed for 0.1 s, since kswapd reclaims for them.

**A runaway that no rule ended.** On a busy host a program that takes all it can stood at its end for 90 s in the suite's `stall.usb` and `stall.capacity`, and nobody was ended. The rule that ends it for want of memory asks that reclaim have found nothing, and reclaim found something each time. That was three faults of reclaim, found under #7196:

* **Dirty buffers hid the clean ones.** Each batch began at the oldest buffer of the disk's cache, and a batch's worth of dirty ones there was all it saw. It now goes on where the batch before it ended (4e3c658072).
* **`memory.low` was never given up.** Direct reclaim takes the protected pages once it has looked at the others twice for nothing, and each thread kept that count for itself. A page read back a moment before started it again. The count is now of all threads together (ee3091be2d). The old kernel also ended a program of 330 MB beside 200 MB of protected idle pages in 512 MB, which fits now, as on Linux.
* **Nobody wrote the dirty buffers.** Near the end the programs' file pages are down to some ten on the lists, and 1,300 to 2,900 buffers are left, nearly all dirty. kswapd wrote about a hundred a second, and each one freed counted as progress, so the end was put off while every program read its own code back page by page. When a batch of Linux's finds dirty pages alone, it wakes the flushers (`shrink_inactive_list`, `mm/vmscan.c:2075`). Ours now does so once 32 buffers in a row were dirty (96f860f2e8).

The third in figures, a runaway in 1 GiB, 4 processors, without swap, beside a program that sleeps 250 ms at a time and says how long it slept at worst:

| | Runaway ended after | Longest sleep |
|---|---|---|
| before, 14 guests | 14 to 33 s | 1.6 to 5.2 s |
| with the repair, 6 guests | 8 to 11 s | 0.28 to 0.47 s |
| Linux 6.18.67, 4 guests | 11 to 19 s | 0.30 to 0.79 s |

On the head that also asks the buffer cache for its part alone ([The design](#the-design)), four guests side by side: without the repair the runaway was ended after 24 and 21 s with sleeps of 1.9 and 3.0 s, with it after 18 and 15 s with sleeps of 0.36 and 0.43 s.

**A trap for the test.** `stallkillmusl` judged the kill by the time since the first page read back, which says nothing of the rule. At 5000 requests a second a unit stands about the limit on both kernels, and whether it is ended is chance. The test now reads its unit's own figure and wants the end 17 to 25 s after that reached 50%, on a disk of 2000 requests a second, where Linux's unit passes the limit too.

A copy of the old test, kept in the script that runs these guests, brought the question back as #7213: its thrasher was ended 41 to 50 s into the stall, or not at all with 4 processors. The kernel was not the cause. f4ae89a638, on which that copy had passed some hours before, now failed it as bc02acd83b did, each pair of guests started at the same moment:

| Disk of 5000 requests a second, 4 threads, x86_64 | f4ae89a638 | bc02acd83b | Linux 6.18.67 |
|---|---|---|---|
| the old test, 2 processors, ended after the first page read back | 43.5, 49.5 s | 43.1, 49.7 s | |
| the old test, 4 processors | 60.1 s | not in 119.5 s | |
| a unit's mean `full` from 30 to 45 s, 4 processors, three pairs, then Linux twice | 42, 42, 43% | 41, 42, 42% | 38, 39% |
| the same from 35 to 50 s, some minutes before, one run each | ended at 60% | 47% | 56% |
| pages the program touched a second in the runs that were not ended, 4 processors | 16,100 to 19,400 | 16,300 to 20,300 | 9,000 to 16,000 |

* The rule did what it says in every run that ended the thrasher: 20 s after the figure had reached 50%. What varied is how long the figure took to get there, 23 to 30 s with 2 processors. A page read back is a stall only once it has been active before, so the figure begins near 0.
* At 41 to 47% the program goes on: it gets 3,400 to 4,300 pages a second from swap, most of what the disk gives. By its figure `systemd-oomd` would have spared Linux's program in the two later runs and ended it in the first, which stood over 50% for 33 s.
* Two guests of one moment were mostly within a point of each other, and the same guest some minutes apart differed by 5 to 18, Linux's by 17. So it is the host that moves the figure. In which direction a load moves it was not found.
* The new test passes on both kernels, but on f4ae89a638 with 4 processors its unit stood at 45 to 48% for 40 s before it passed the limit, and little of the wait was left. The test now says so when the wait ends before the rule was tried, in place of "no victim".

## What ran

On the testing PC, on 2026-12-26, in guests with everything in memory. Each row is one run unless it says more.

| What | Code | Result |
|---|---|---|
| `filemap_hosttest`, `--unlocked-only` too | e535329274 | pass; 15 copies with one step or mark taken out each fail a row, two by a hang |
| the eight host tests that build the changed files | 4e38a9e163 | pass |
| a reader of a mapping, 128 MB, 2 processors, pages a second | 12048b05fe, 902438c292, 44e44e1c70, Linux | 2,700; 7,100; 19,200; 347,000 |
| the LENOVO's settings, 512 MB, 4 processors, a reader beside 200 MB in use, 60 s | 44e44e1c70 | nothing ended; some 50,000 pages a second; the other program's round over its memory 0.23 s at worst |
| `mapbigmusl`, two writers beside the reader, both architectures | 9b71031426 | pass, no page lost or old, `e2fsck` clean |
| six loads of a runaway, both architectures, 1 and 4 processors | 9b71031426 | each ended, and only it, in 0.5 to 5.7 s |
| `stallkillmusl` whole, both architectures | 4e38a9e163 | pass, ended 21 and 22 s after the limit |
| the same with 2 and 4 processors | bc02acd83b with #7213's test | pass, ended 20.6 to 21.1 s after the limit |
| `psimusl` whole, both architectures | 42f2bab4ae | pass; its last row had failed since before this work |
| the kernel that checks the order of locks: the thrasher on the slow disk, and a runaway with swap, both architectures | 44e44e1c70 | on, no report |
| the LENOVO's settings with one, four and eight readers, in a group and in the root group; 32 MB of swap beside programs that fit | f4ae89a638 | nothing ended in 14 guests |
| `machine.large.mapped`, both architectures | f4ae89a638 with #7171's tests | pass |
| eight loads of a runaway, both architectures, 1 and 4 processors; the LENOVO's settings; 32 MB of swap | cd550cbec2 | 32 of 32 ended, and only it; nothing ended in the other 8 |
| eight small programs and an idle one beside a runaway with swap, 60 rounds, both architectures; 40 more on the kernel that checks the order of locks | cd550cbec2 | only the runaway ended; no report |
| `stall.usb` and `stall.capacity` of the suite, both architectures, without KVM | f4ae89a638 | pass, ended after 43 to 71 s |
| the load of these two by hand beside 8 busy loops, both architectures | cd550cbec2 | 4 of 4 ended, and only the runaway, after 34 to 41 s |
| the same with the third repair | df818a7ce6 | 4 of 4, after 14 to 21 s |
| the suite's two cases again, both architectures, with KVM | df818a7ce6 | pass, ended after 7 to 9 s |
| the same with the buffer cache asked for its part alone | 5bb6e3f06e with the third repair | pass, ended after 7 to 19 s |
| `msc_hosttest`, `xhci_hosttest` and `request_hosttest` with their new rows; `usb`, `hub`, `usbdisk` and `uvc_hosttest` | #7216 | pass; the old `block_device_holds` fails its row |
| [run.py](usb-ahead/run.py)'s six cases and its two controls | #7216 | the cases pass, the controls fail |
| #7171's ten guests of readers, `mapbigmusl` and `wsetmusl`; the LENOVO's settings; 32 MB of swap beside programs that fit | bc02acd83b | nothing ended in 18 guests |
| the nine host tests that build the cache of buffers, reclaim or `/proc`; four broken copies of `bcache.c` | df818a7ce6 | pass; each copy fails a row |

44e44e1c70 is 4e38a9e163 rebased onto the milestone's branch, on `later/fault-unlocked-2`. f4ae89a638 adds #7196's repairs of reclaim, and cd550cbec2, on `later/fault-unlocked-3`, is all of it on the milestone's branch with the two repairs above. df818a7ce6 is 96f860f2e8 before its rebase.

In the suite's cases on i686 a whole guest stood still now and then, keys, stick and network alike, mostly for 0.5 to 2 s and once for 4.9 s, with this change and without it, and mostly after the kill, with 118 MB free or more, when reclaim does not run. The cause is below the guest, and there are two (#7203). They were found with a library in QEMU that read KVM's counts for each processor every 10 ms and, once no interrupt had come into the guest for 40 ms, each processor's registers.

* The host had no huge page ready. The guest's memory is taken in huge pages, and a first touch of one had the host move pages about for 0.1 to 0.9 s with the lock on QEMU's address space held. QEMU's main thread, which maps 64 KiB for each virtio-gpu object, waited for that lock, or a processor of the guest waited in the fault while it held one of our spinlocks and the others spun for it. This comes on both architectures, mostly while the memory is first touched. With the guest's memory taken beforehand (`-mem-prealloc`) one start of the load had a longest delay of 96 ms, where the one beside it had 376 ms.
* KVM under Hyper-V stood at a system call. A processor of the guest stayed at one `int $0x80` with the same registers for 0.26 and 0.7 s, while the host took it out 190,000 times a second, and the other processors spun with interrupts off for its answer to a shootdown. This is KVM's delivery of a software interrupt that a fault of the host broke off ([upstream.md](upstream.md#kvm-under-hyper-v-stands-at-a-software-interrupt-it-delivers-again)). An x86-64 program enters by `syscall`, which nothing delivers, so it does not come there. Linux's guest stands in the same way: with its memory taken out of the nested page tables every millisecond, Debian's kernel stood for up to 3 s in an i686 program that enters by `int $0x80`, ours for up to 0.16 s, and neither in an x86-64 program or without that load.

The cases now ask QEMU ten times a second and print each time in which the guest itself stood, by how late the answer is and how often the host took a processor out, with the presses due in it ([tests/kvm/Readme.md](../../tests/kvm/Readme.md)).

One order of locks was wrong on the way and was found by reading, not by a run: the rule of full swap woke kswapd under the rules' lock, while a unit is judged with that lock taken under the groups' lock, which a wake takes too (c37521857b).

The run and the buffer cache's part (#7192), pages a second of readers of a mapped file larger than memory. The three kernels ran at the same time in guests of their own, on a disk in the host's memory and a host with other work, so that two runs differ by a third:

| Guest | 9d4c6aa024 | with both | Linux 6.18.67 |
|---|---|---|---|
| one reader, 128 MB (Linux 150), 2 processors, ext2 | 17,400; 12,000 | 73,500; 54,600 | 374,000; 272,000 |
| four readers, the same guest | 20,700 | 52,700 | 245,000 |
| four readers beside 200 MB in use, the LENOVO's settings, 512 MB (Linux 534), 4 processors | 19,700 | 61,000 | 235,000 |
| one reader, i686 | 16,600 | 71,300 | |
| one reader, ext4 | 24,700 | 89,100 | |
| one reader through a writable descriptor, ext2 | 27,700 | 75,500 | |
| one reader through a writable descriptor, i686, ext4 | 46,600 | 86,300 | |
| one reader at random | 3,600 | 4,400 | |

No page was wrong and no program ended in any of them. The last five rows are one run each, before the last change of the buffer cache's part. 21 copies of `filemap.c` with one step of the run taken out each fail a row of the host test, and three of `pressure.c`.

For [the next window](#the-next-window) (#7202), whose figures stand there:

| What | Code | Result |
|---|---|---|
| the host tests of every file that builds the changed ones, 48; 30 copies of `filemap.c` and `filecache.c` and 12 of `smp.c` with one step taken out | 831f2945f2 | pass; each copy fails a row |
| `memcallmusl` whole, with the marks of a region in `smaps`, both architectures | daba97caa6 | pass, and on Linux |
| `smptlbmusl`, 4 processors, both architectures and the kernel that checks the order of locks | a533680600 | the counts of flushes and interrupts as before, no report |
| one, four and eight readers at the LENOVO's settings, in a group and in the root group | a533680600 | nothing ended, no page wrong |
| `mapbigmusl` and `wsetmusl`, both architectures, `e2fsck` after each | a533680600 | pass, no page wrong or old |
| the LENOVO's settings with 1 GiB of swap, and with 32 MB beside programs that fit, both architectures, 1 and 4 processors | a533680600 | nothing ended in 8 guests |

daba97caa6, a533680600 and 831f2945f2 are f495ed33ef, cfcdf57c5b and 16faade339 after the rebase.

For [a file that a mapping stores into](#a-file-that-a-mapping-stores-into) and [a disk that turns](#a-disk-that-turns) (#7205), on 2026-12-26 on its task branch with the milestone's 57cbba7fff merged in, and where the table says so once more with c4f1af5315:

| What | Result |
|---|---|
| the host tests of the changed files and of those that build them, 21; 18 copies of `filecache.c`, `filemap.c`, `block.c`, `msc.c` and `devfs.c` with one step changed | pass; each copy fails a row |
| `maprace` on ext2 and on ext4, both architectures | pass |
| `ext2cut`'s `mapped` on both architectures and `mapped-1k` | pass, 4,563 to 6,805 cuts each |
| `ext4cut`'s `rach2-ext3-mapped` and `rach2-ext4-mapped`, and both with blocks of 1 KiB, a shape the suite does not run | pass, 600 or 700 cuts each |
| the races of `hold.c` on ext2 and ext4, both architectures, also with c4f1af5315, and with it on an overlay over each | pass |
| a refused store in four ways and in a hole, ext2 and ext4, before, after and with #7207, and with #7207 on an overlay | as above |
| the LENOVO's settings with 1 GiB of swap, and with 32 MB beside programs that fit, both architectures, 1 and 4 processors, with c4f1af5315 | nothing ended in 8 guests, no page wrong |
| one, four and eight readers at the LENOVO's settings, in a group and in the root group, `mapbigmusl` and `wsetmusl` on both architectures with `e2fsck` after each, with c4f1af5315 | nothing ended, 53,100 to 132,000 pages a second, no page wrong |

For #7280, on 2026-12-27:

| What | Result |
|---|---|
| 30 host tests that build the changed files, on both architectures; 14 copies of `filemap.c` with one step taken out, two of `ext4_extents.c` and two of ext2's read | pass; each copy fails a row |
| `maprace`, `mapbigmusl` and `wsetmusl` on ext2 and on ext4, both architectures, `e2fsck` after the last two | pass |
| `beside.c` on ext2 and ext4, both architectures, and with the moments forced | pass; the three kernels without a guard fail |
| `hold.c` on ext2, ext4 and an overlay, both architectures | pass |
| a refused store in four ways and in a hole, before and after | the same answers; after `munmap` of a store in a hole read(2) finds the store or zeros by chance, before as after |
| `stallkillmusl`, both architectures | pass |
| four guests of a runaway at once beside busy loops, both architectures | only the runaway ended, after 8 to 10 s; no sleep longer than 0.3 s |
| the kernel that checks the order of locks: `maprace`, `beside.c`, `hold.c`, `mapbigmusl`, `wsetmusl` | on, no report |

For #7299, on 2026-12-27, in guests, both architectures unless it says one:

| What | Result |
|---|---|
| the loads of [the table](#room-for-the-next-window), and x86-64 alone: eight readers; four beside 200 MB in use, with swap; a reader that jumps about | no page wrong, nothing ended; by the median none of these three slower but the last, by 2%, with an earlier form of the change |
| `beside.c` on ext4, and on ext2 on x86-64 | pass, no word late, `e2fsck` clean |
| `filecache_hosttest`; copies without the call for room and without the moved mark | pass; each copy fails its row |
| `mmnotify_hosttest`, both widths | pass |

Not run: a suite, the kernel that checks the order of locks, and the LENOVO.

## What is left to run

1. **Races in guests:** faults of a file's pages against `write`, `ftruncate`, `fallocate`, `msync` and reclaim on the same pages, with the disk held back, on ext2, ext4 and an overlay's upper file, each page checked for bytes that are old or not the file's. Then `ext2cut`'s mapped load. The races with writes, stores and `msync` have run so since (#7205, [hold.c](stores/hold.c)), those with cuts in `maprace`, and those with `fallocate`, cuts and reclaim on a file larger than the memory in [beside.c](readers/beside.c) (#7280); the last two have no overlay.
2. **Suites:** the cases named on #7171 for the same lines, `machine.mempressure`, `machine.memory`, `machine.large` and `host.ext2cut`, and `pagecachemusl`, `mapiomusl`, `pagekeepmusl`, `privatefilemusl`, `swapmusl` and `callsmusl`.
3. **On the LENOVO:** the reader of a mapping larger than memory beside a program in use, before and after.
