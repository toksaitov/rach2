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

**The window** (`disk_run_fetch`, #7192, in the same release). With the design above alone a page was still read by itself, through the disk's buffers, whenever the cache got no frame or a writable shared mapping existed. The fault now reads the absent pages round its own too, each into a frame of its own:

* From 16 pages before the fault's page, 32 in all, up to the first page that is in memory or being read. After 100 misses in excess of the hits, the page alone, as with the cache's window.
* The note covers the run and has a mark for each page, so a write of one page costs that page alone. Pages that are marked, failed or brought by another fault meanwhile are left out. When the fault's own page is among them, steps 2 to 5 read it by itself.
* The frames are taken down to 32 below the min watermark, first for the pages behind the fault's. The next fault finds the free count short and reclaims before it holds any lock.
* `read_frames` starts the transfers under the file system's own lock and returns, and the fault waits for them with no lock at all.
* The bytes past the end that the file had as the read began are cleared before the page joins. A file that grew has zeros there, or a write that marked the page.
* While the free count is under the high watermark, the cache is not asked first. It would give the run a few of its oldest frames, and the rest would be read page by page.

**The blocks that say where the file lies** went from memory at each batch of reclaim, once the window was in. Without swap kswapd asked the buffer cache for the whole batch before anything else. Each window then waited for those blocks to be read again, under the file's lock; reclaim found the lock held at 97 to 99 of 100 looks, got nothing and took the blocks again. With four readers at 128 MB that made the window slower than no window. Each cache is now asked for its part by its size, as with swap (`sources_round`, `pressure.c`), and only a round of direct reclaim that found nothing asks them for all.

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

* A fault waits for its whole window, and no window is read ahead of the program, so one request is under way for each reader. Linux starts the next window before the program comes to it. That and the next point are the distance that is left.
* Reclaim leaves some pages of an earlier pass in memory, and a window ends in front of the first of them. A window that steps over them was tried and was slower, with more and smaller requests.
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

For the window the model has a file of 48 pages with a frame and a count of references for each: the run's bounds, too few frames, a page of it written, cut off, brought by another or failed, the fault's own among them, a call that starts only some pages or none, answers that come after the call, the end of the file, and a file stored into. `mmnotify_hosttest` has the rows of the buffer cache's part.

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
| the nine host tests that build the cache of buffers, reclaim or `/proc`; four broken copies of `bcache.c` | df818a7ce6 | pass; each copy fails a row |

44e44e1c70 is 4e38a9e163 rebased onto the milestone's branch, on `later/fault-unlocked-2`. f4ae89a638 adds #7196's repairs of reclaim, and cd550cbec2, on `later/fault-unlocked-3`, is all of it on the milestone's branch with the two repairs above. df818a7ce6 is 96f860f2e8 before its rebase.

In the suite's cases on i686 a whole guest stood still now and then, keys, stick and network alike, mostly for 0.5 to 2 s and once for 4.9 s, with this change and without it, and mostly after the kill, with 118 MB free or more, when reclaim does not run. The cause is below the guest, and there are two (#7203). They were found with a library in QEMU that read KVM's counts for each processor every 10 ms and, once no interrupt had come into the guest for 40 ms, each processor's registers.

* The host had no huge page ready. The guest's memory is taken in huge pages, and a first touch of one had the host move pages about for 0.1 to 0.9 s with the lock on QEMU's address space held. QEMU's main thread, which maps 64 KiB for each virtio-gpu object, waited for that lock, or a processor of the guest waited in the fault while it held one of our spinlocks and the others spun for it. This comes on both architectures, mostly while the memory is first touched. With the guest's memory taken beforehand (`-mem-prealloc`) one start of the load had a longest delay of 96 ms, where the one beside it had 376 ms.
* KVM under Hyper-V stood at a system call. A processor of the guest stayed at one `int $0x80` with the same registers for 0.26 and 0.7 s, while the host took it out 190,000 times a second, and the other processors spun with interrupts off for its answer to a shootdown. This is KVM's delivery of a software interrupt that a fault of the host broke off ([upstream.md](upstream.md#kvm-under-hyper-v-stands-at-a-software-interrupt-it-delivers-again)). An x86-64 program enters by `syscall`, which nothing delivers, so it does not come there. Linux's guest stands in the same way: with its memory taken out of the nested page tables every millisecond, Debian's kernel stood for up to 3 s in an i686 program that enters by `int $0x80`, ours for up to 0.16 s, and neither in an x86-64 program or without that load.

The cases now ask QEMU ten times a second and print each time in which the guest itself stood, by how late the answer is and how often the host took a processor out, with the presses due in it ([tests/kvm/Readme.md](../../tests/kvm/Readme.md)).

One order of locks was wrong on the way and was found by reading, not by a run: the rule of full swap woke kswapd under the rules' lock, while a unit is judged with that lock taken under the groups' lock, which a wake takes too (c37521857b).

The window and the buffer cache's part (#7192), pages a second of readers of a mapped file larger than memory. The three kernels ran at the same time in guests of their own, on a disk in the host's memory and a host with other work, so that two runs differ by a third:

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

No page was wrong and no program ended in any of them. The last five rows are one run each, before the last change of the buffer cache's part. 21 copies of `filemap.c` with one step of the window taken out each fail a row of the host test, and three of `pressure.c`.

## What is left to run

1. **Races in guests:** faults of a file's pages against `write`, `ftruncate`, `fallocate`, `msync` and reclaim on the same pages, with the disk held back, on ext2, ext4 and an overlay's upper file, each page checked for bytes that are old or not the file's. Then `ext2cut`'s mapped load. So far these races are forced in the host test alone.
2. **Suites:** the cases named on #7171 for the same lines, `machine.mempressure`, `machine.memory`, `machine.large` and `host.ext2cut`, and `pagecachemusl`, `mapiomusl`, `pagekeepmusl`, `privatefilemusl`, `swapmusl` and `callsmusl`.
3. **On the LENOVO:** the reader of a mapping larger than memory beside a program in use, before and after.
