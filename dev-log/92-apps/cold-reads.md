# The first start of a program after a restart

[Issue #6919](https://github.com/toksaitov/rach2/issues/6919), 24 December 2026. How long five programs wait for the disk when they start for the first time after a restart, on the ninth system and on Linux 6.18.67, by the same measure in guests with the same disks, and the change that came of it. The change is fd5ea5ecd on `later/first-start`, over the ninth system at 6cb19e3e2; the head of the figures, 7173e7688, is its join with the ninth system at 37aeb04de. The branch ends at e9f57d712, which joins `later/idea-start` c422971a4, whose fault maps 16 pages of a file in one run. `later/idea-first` a44a222f7 holds the same code with the shorter futex calls beside it, for the tenth system. The change is not installed and has not run on the LENOVO. The programs are in `cold-reads/`.

* **In the guest a start waits for the disk about as long as on Linux,** with the change, and nearly so without it. The time in which only the disk could hold the program up was, on the ninth system, on the head and on Linux: Firefox 0.45, 0.43 and 0.47 s, Chromium 1.38, 1.31 and 1.30, VS Code 0.94, 0.83 and 0.83, Blender 1.40, 1.45 and 1.41, IDEA 0.66, 0.58 and 0.75.
* **What differed was a file's lock.** A fault that read a page of a mapped file held the file's lock until the 128 KiB around the page had been read, and every other fault of the file waited behind it, also for a page already in memory. On the ninth system this took 0.17 s of Chromium's start in which no thread had work, 0.06 of VS Code's and 0.03 of Firefox's, and nothing of Blender's and IDEA's. Now a fault lets the lock go and waits for its own page alone, as Linux's does, and at most 0.002 s is left.
* **The two kernels' pressure files do not count alike,** so 0.41 s beside 0.18 for Firefox on the LENOVO does not say that it waits longer there. In the guest the same sleeps of Firefox make 0.67 s in Rach2's file and 0.33 to 0.40 by Linux's rule.
* **The rest of the difference on the LENOVO is then not the disk's,** as far as the guest can tell. In the seventh system's records there the kernel's processor time differs more: 2.58 s in Firefox's start beside 1.31 and 1.46 on Linux, and 3.14 in VS Code's beside 2.13.
* **Linux's rules for which pages to read were left out,** since the waits are about Linux's without them. They are listed below.

## How it was measured

A guest has four processors, 8 GiB of memory, the LENOVO's installed disk under an overlay and the volumes of the programs, on the testing host under KVM. Linux reads the installed volume with its ext4 driver and the programs' with its ext2 driver. `ssd.c`, loaded into QEMU, answers each read when the LENOVO's SSD would: 70 us for the flash, which up to 32 reads wait at the same time, then the link, which takes one read after another at 540 MB/s and 3 us each. Writes cost nothing. It keeps a record of every read, which `reads.py` adds up by the file and the kind of block.

Each kernel keeps a record of every sleep of the program's threads with its kernel stack: Linux by its tracer, and Rach2 in a kernel with `sleeps.patch`, which is for a guest and never for an installed system. `sleeps.py` reads both. At each moment a thread has work, ready or running; or it waits for the disk, itself or behind a lock whose holder does; or neither. The report gives the time in which at least one thread waited, and the part of it in which no thread had work, when only the disk could hold the program up.

`pair.sh` starts each program once, each in a guest of its own with nothing read before. One start each is behind the figures here, but for Firefox's on the head, which is the middle one of five. Those five waited 0.96 to 1.09 s, and 0.42 to 0.44 of it with no thread at work, so a tenth between two starts says nothing.

The testing host runs other work beside the guest. `reads.py` therefore says how late the host was with the reads that came alone, whose time the model gives exactly: 0 to 17 us at the mean in the starts below. Four starts in which it was 47 to 120 us were left out and taken again. They are the first ones of VS Code, Blender and IDEA on the ninth system, which had waited 6, 19 and 43% longer than the ones in the table, and the first of Firefox on the head, which took 4.53 s to its page where the next five took 1.86 to 2.17. In that one 27 reads came back 5 to 50 ms late, and none in the five. What held the host up is not known.

## The starts

| | | Window, drawn (s) | Reads, MiB | At once | A thread waited (s) | None had work (s) |
|---|---|---:|---:|---:|---:|---:|
| Firefox | seventh | 1.63, 2.12 | 5,448, 279 | 1.23 | 1.14 | 0.47 |
| | ninth | 1.52, 1.93 | 5,441, 278 | 1.23 | 1.08 | 0.45 |
| | with the change | 1.41, 1.80 | 5,428, 279 | 1.29 | 0.98 | 0.41 |
| | head | 1.49, 1.96 | 5,430, 279 | 1.26 | 1.06 | 0.43 |
| | Linux | 1.57, 1.98 | 5,269, 287 | 1.56 | 0.97 | 0.47 |
| Chromium | seventh | 2.93, 2.93 | 7,457, 420 | 1.10 | 2.04 | 1.49 |
| | ninth | 2.59, 2.60 | 7,459, 420 | 1.11 | 1.81 | 1.38 |
| | with the change | 2.38, 2.38 | 7,476, 421 | 1.17 | 1.61 | 1.20 |
| | head | 2.83, 2.83 | 7,469, 421 | 1.14 | 1.74 | 1.31 |
| | Linux | 2.86, 2.87 | 8,614, 408 | 1.21 | 1.73 | 1.30 |
| VS Code | ninth | 1.94, 2.90 | 8,189, 548 | 1.18 | 1.44 | 0.94 |
| | with the change | 1.76, 2.78 | 8,249, 548 | 1.23 | 1.32 | 0.81 |
| | head | 1.87, 2.74 | 8,207, 548 | 1.23 | 1.30 | 0.83 |
| | Linux | 2.22, 3.45 | 9,275, 551 | 1.21 | 1.41 | 0.83 |
| Blender | ninth | 1.51, 3.27 | 5,477, 316 | 1.04 | 1.42 | 1.40 |
| | with the change | 1.70, 3.61 | 5,475, 316 | 1.04 | 1.48 | 1.46 |
| | head | 1.66, 3.48 | 5,476, 316 | 1.04 | 1.46 | 1.45 |
| | Linux | 1.64, 3.57 | 5,940, 314 | 1.08 | 1.42 | 1.41 |
| IDEA | ninth | 5.00, 5.00 | 12,298, 625 | 1.22 | 2.76 | 0.66 |
| | with the change | 5.90, 5.91 | 12,314, 625 | 1.18 | 2.91 | 0.66 |
| | head | 4.07, 4.08 | 12,298, 625 | 1.30 | 2.33 | 0.58 |
| | Linux | 5.15, 5.15 | 24,237, 856 | 1.51 | 2.95 | 0.75 |

* The times to the window and to the page follow the load of the testing host as much as the kernel, and nothing is concluded from them.
* Blender hardly ever waits behind a file's lock, so its first three rows show how far single starts lie apart.
* "At once" is how many reads the disk had at the mean while it had any. A start asks for one or two at a time on either kernel, so the 8 requests that Rach2 lets one disk have, where Linux has 32, are hardly ever met.
* IDEA on Linux reads 230 MiB more, nearly all of it from five files of its own cache in the home directory, of which Rach2's start reads a few pages. Why was not looked into; on the LENOVO the two differ in the same way.

## Behind a file's lock

| | Ninth: waits, their sum (s) | Of it with no thread at work (s) | With the change: waits, sum (s) | Head: waits, sum (s) | A fault's mean wait (us): ninth, with the change, head, Linux |
|---|---:|---:|---:|---:|---|
| Firefox | 344, 0.196 | 0.027 | 4, 0.002 | 5, 0.001 | 422, 328, 342, 363 |
| Chromium | 1,447, 0.967 | 0.169 | 53, 0.014 | 40, 0.010 | 370, 345, 362, 364 |
| VS Code | 536, 0.338 | 0.056 | 14, 0.003 | 13, 0.003 | 421, 369, 370, 399 |
| Blender | 16, 0.004 | 0.001 | 18, 0.003 | 20, 0.004 | 366, 377, 368, 324 |
| IDEA | 214, 0.145 | 0.001 | 12, 0.004 | 9, 0.003 | 425, 403, 345, 440 |

The third column is the most that a start could win by the change. What is left are faults that wait while another looks up the file's blocks. On Linux no fault slept for a file's lock; its sleeps for locks were for the address space's, and 18 in the five starts for a directory's.

## The change

`filemap_disk_page` (rach2/sys/mm/filemap.c) looks for the page under the file's lock. When memory lacks it, the fault chooses the window, 32 pages from 16 before its own, lets the lock go and has the file page cache read it (`filecache_fault`, rach2/sys/mm/filecache.c). The cache does it as it reads ahead for read(2): the pages go into it locked, their reads start, and each page is unlocked as its read ends. The fault sleeps until its own page is unlocked, takes the file's lock again and looks for the page once more.

* A truncation, a write or a reclaim may come while the fault sleeps, so everything is judged again under the lock: the file's size, whether a mapping that may store has come, and whether the page is there.
* A page that the window did not bring is read under the lock, as before, and gives the fault its error.
* A thread that holds a file's lock already does not wait for another's read, which may need that lock to find the page's blocks. It reads its page itself.
* A fault on a page that another thread is reading waits for that read and is a minor one, as on Linux.
* A file that a shared mapping may store to goes the old way, since its pages are not the cache's.

Nothing about writes changed: not what is written, nor when, nor in what order.

## The pressure files

Both kernels give the time in which some thread of a group waited for the disk, and the time in which all did. Rach2 looks at the group's threads every 8 ms, and the state it finds holds until the next look (`psi_sample`, rach2/sys/mm/psi.c). Linux keeps the states of each processor, and every two seconds takes the mean over the processors, each by the time it was busy (`collect_percpu_times`, kernel/sched/psi.c). A thread that waits while others work on three processors counts whole on Rach2 and as a part on Linux.

`sleeps.py` applies Linux's rule to the recorded sleeps of either kernel. It gives a range, since where the two seconds begin is not known. On Linux's own sleeps the range holds what Linux's file said, but for Chromium, where the file said some 0.07 s more.

| `io some`, `io full` (s) | Head: its file | Head: Linux's rule | Linux: its file | Linux: Linux's rule |
|---|---:|---:|---:|---:|
| Firefox | 0.90, 0.67 | 0.37 to 0.43, 0.33 to 0.40 | 0.41, 0.40 | 0.36 to 0.43, 0.34 to 0.41 |
| Chromium | 1.70, 1.25 | 0.58 to 0.64, 0.55 to 0.61 | 0.88, 0.86 | 0.77 to 0.81, 0.74 to 0.79 |
| VS Code | 1.12, 0.80 | 0.43 to 0.61, 0.39 to 0.57 | 0.51, 0.47 | 0.45 to 0.67, 0.40 to 0.62 |
| Blender | 1.64, 1.24 | 0.77 to 1.07, 0.77 to 1.07 | 0.85, 0.85 | 0.71 to 0.88, 0.70 to 0.88 |
| IDEA | 1.78, 0.64 | 0.76 to 0.79, 0.36 to 0.39 | 1.12, 0.74 | 1.04 to 1.14, 0.65 to 0.75 |

Neither file gives the time in which no thread had work. That was 0.43 s of Firefox's start on the head, where `io full` says 0.67, and 1.41 of Blender's on Linux, where it says 0.85. To compare the two kernels by these files, Rach2 would have to keep the states of each processor. That is not part of this change.

## What still differs from Linux

* **The window of a fault.** For a region that may be executed Linux reads 32 pages forward from the fault, cut to the region. For another it marks the page at three quarters of the window, and the fault that meets the mark starts the next window without waiting (`do_sync_mmap_readahead` and `do_async_mmap_readahead`, mm/filemap.c). Rach2 reads 16 pages before and after for all, and sets no mark. A fault would have to tell the file what its region is.
* **The count of misses,** after 100 of which neither reads ahead for faults, is one for each open file on Linux and one for each file on Rach2.
* **`MADV_RANDOM` and `MADV_SEQUENTIAL`** change nothing for a fault on Rach2.
* **The table of inodes.** For an inode that memory lacks Linux's ext4 reads the 32 blocks around it (`__ext4_get_inode_loc`, fs/ext4/inode.c), which its ext2 does not. In Blender's start Linux read the installed volume's tables 15 times and Rach2 119 times. The threads waited for inodes 0.02 to 0.06 s in a start on Rach2, and 0.00 to 0.06 on Linux.

Each would have to show its worth on a program that waits longer than on Linux, and none here does.

## What was checked

* **A second loop read the change and its race whole** and found nothing to repair.
* **Races.** `tests/system/maprace` has a race more, `cut`, a truncation against faults of a file that no mapping may store to; the older one, `truncate`, has such a mapping and never takes the new way. All eight races passed on the head: x86-64 in 27 s, i686 in 43 s, and the lock checker's kernel in 64 s, with nothing reported.
* **Forced.** A test kernel, on no branch, stood still for 3 ms at every eighth passage of four places: before the cache is asked, before the reads start, between a page's lock and the search for its blocks, and after the wait. Of 3,386 waits in the race with write(2), 1,338 found their page gone; of 11,756 in `cut`, 4,993 found it gone and 617 past the file's end; of 1,613 in the race with unlink, 589. Every word read was right, and on i686 too.
* **The new race sees the fault it is for.** A kernel that does not look at the size again after the wait failed it within a second.
* **Host tests.** `filemap` and `filecache` have rows for the new way, each of its ends among them, and ran alone.
* **The join with `later/idea-start`.** All eight races passed again on the three kernels, in 54, 49 and 69 s, and so did that branch's own test, `dev-log/94-big-lock/operations/runfault.c`: on x86-64 10.2 million pages compared beside 1,564 truncations, and every frame came back. Firefox, Chromium and IDEA opened once each and read what they read before.

## Not checked

* The LENOVO. One first start of each program there is the manager's to run.
* Steam, whose account and network the guest does not have.
* A file in many fragments, whose window takes several requests.
* Suites: none ran.

## Running it again

On the testing host, as root, with the images that `guest.sh` names in place:

```
gcc -O2 -shared -fPIC -o ssd.so ssd.c -ldl -lpthread
TRACE=1 bash pair.sh OUT KERNEL firefox chromium code blender idea
python3 -I reads.py DISKS OUT/rach2 firefox
python3 -I sleeps.py -n KERNEL.nm OUT/rach2/firefox.trace
python3 -I sleeps.py OUT/linux/firefox.trace
```

KERNEL is built from the tree with `sleeps.patch`, which applies to both heads above, and KERNEL.nm is `nm` of its `kernel.debug`, the lines of functions alone. DISKS is the directory of the images. Read the host's lateness in `reads.py` first, and take a start again when it stands out.
