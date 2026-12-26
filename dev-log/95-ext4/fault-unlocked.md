# Reading a mapped file's page without the file's lock

When memory is short, a fault of a mapped ext2, ext3 or ext4 file reads its page from the disk under the file's lock, and a file that a writable shared mapping has mapped is always read so. Reclaim takes a file's clean pages only under that lock, which it tries and never waits for. A program that reads a mapping larger than memory goes from one such read to the next, so reclaim finds the lock held, takes other programs' memory instead, and in the end a program is killed (#7171). A rest of one tick before the read, 902438c292, stops the kills and leaves the reader at some 10,000 pages a second in a guest of 128 MB, where Linux reads 350,000 (loop s's figures).

**The repair:** the fault lets the file's lock go for the read, as Linux does. It notes the read on the file's record first. A write, a cut or a write-back of the page that comes meanwhile marks the note, and the page so read is then thrown away and read again.

Nothing has run: all of this is from the sources, ours at 902438c292 and Linux 6.18.67.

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

## The races

| Meanwhile | What happens |
|---|---|
| **A cut** before the page | The size is asked again at step 4: SIGBUS, as on Linux. The blocks may be another file's by then: ext2 looks a page's blocks up again after each transfer, and what was read is thrown away anyway |
| **A cut, then growth** past the page again | The size is no help. The note is marked, and the page is read again, as zeros |
| **A cut inside the page** | Marked. The second read has zeros behind the new end |
| **A hole or zeros** | Marked, and read again |
| **A write(2)** of the page | Marked, and read again. Half of the write's bytes cannot stay |
| **Reclaim** | It finds the file's lock free and takes the file's other pages. The page under way is in no table, and its frame has one owner. A page that has joined and is not mapped yet is left alone, since the fault's reference shows (`dshare_alone`) |
| **Write-back and reclaim of the same page** | The one case where a mark saves data that no system call changed. A second fault, which may not wait, reads the page under the lock. Its program stores into it, the pass writes the store to the file, and reclaim takes the page. The first read still has the bytes from before the store. Without the pass's mark they would join the table, and the next store beside them would write them over the file's |
| **A second fault** | It waits for the first one's read and finds the page. If it may not wait, it reads for itself under the lock. The first then finds that page and gives its own frame back |
| **A read that fails** | Its error goes to its own fault. Nothing is left in the table or on the list. Whoever waited reads once for itself, as Linux reads once more |
| **No frame** | The same, and the fault takes its usual way: it frees memory with no lock held and comes again |
| **A first writable shared mapping** | It drops the cache's pages of the file and raises the count. Step 4 sees `stores`, and the frame stays the mapping's own |
| **An unmount, or the last mapping's end** | Neither can come: the fault holds its mapping, and that the record, the file and the mount. The list is empty when a record goes |
| **A device that is gone** | The read fails with EIO |
| **SIGKILL** | The read and the wait go to their end, as Linux's read does; both end with the disk's answer |

## What it does not do

* A file with a writable shared mapping is still read a page at a time through the disk's buffers, two copies for each page and no window.
* While the cache gets no frame, any file is read so. Linux reads its window ahead then too. How much of the distance to 350,000 pages a second this leaves is to be measured. If it is much, the next step is a window that reads into the mapping's own frames.
* A write-back pass keeps the file's lock while it writes.

## The rows of the host test

`tests/host/filemap_hosttest.c`, `--unlocked-only` for these alone. The stand-in for the file system's read runs the other party in the middle of the read, so each race is forced:

* the read is made with the lock free, and reclaim's try takes it then;
* a write of the page, a write of another page (no second read), a cut before it, a cut inside it, a cut with growth after it, a hole;
* the page brought meanwhile by a fault that may not wait;
* the same page stored to, written back and taken by reclaim meanwhile;
* a second fault that waits, finds the page and counts as minor; one whose first reader failed; one that finds another read of the page after its wait;
* a failed read, one that failed while the page changed, a refused frame, a refused mapping of it, a writable shared mapping made meanwhile;
* a page that changes at every read, whose third is under the lock;
* a thread that holds a file's lock, and one that holds a namespace's;
* no note left after any of them, and each frame given back once.

## What the proof takes

After the release, on the testing PC, in guests with everything in memory:

1. **Host tests:** `filemap_hosttest` and the others that compile `filemap.c`, both widths; each mark taken out in turn, with the row that must then fail.
2. **#7171's guests** (`/tmp/7171` has them): `wsetmusl` at 128 MB on both architectures with 1, 2 and 4 processors, and at 512 MB and 1 GB; the reader of a mapping at 128 MB, and with the LENOVO's settings; pages a second and the worst stall for 12048b05fe, 902438c292, this branch and Linux by turns. This decides whether the fault's rest may go. If reclaim falls behind without it, it goes back in before step 2.
3. **Races in guests:** faults of a file's pages against `write`, `ftruncate`, `fallocate`, `msync` and reclaim on the same pages, with the disk held back, on ext2, ext4 and an overlay's upper file, each page checked for bytes that are old or not the file's. Then `ext2cut`'s mapped load.
4. **Suites:** the cases loop s names on #7171 for the same lines, `machine.mempressure`, `machine.memory`, `machine.large` and `host.ext2cut`, and `pagecachemusl`, `mapiomusl`, `pagekeepmusl`, `privatefilemusl`, `swapmusl` and `callsmusl`.
5. **On the LENOVO:** the reader of a mapping larger than memory beside a program in use, before and after.
