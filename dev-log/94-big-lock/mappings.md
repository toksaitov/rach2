# Mapping, unmapping and faults without the big lock

Task #6927, step 94-5.5 of [plan.md](plan.md). `munmap`, the page fault, `mmap`, `mprotect`, `madvise`, `mremap`, `brk` and `msync` no longer take the big lock, but for files of the first root. The code is on `later/mappings`, 6fcc356ee, over the fifteenth system, b3ce548b3, which has all of it but `msync` (f33b3454d) and the host tests (6fcc356ee). "Before" is the fourteenth system, 9de589278. Files in memory are #6929's work, on `later/memory-files`, and are in the figures here. Loop s has read the branch up to f33b3454d. Linux's lines are 6.18.67's.

The processors are told of a changed mapping before its page is given back, as before and as in Linux.

## What it saves

[kinds.c](mappings/kinds.c) runs each kind of mapping 500 times, `huge` and `thread` 100 and `collapse` 20, beside a second thread of the same address space, and reads `bkl/calls`, which counts the holds of the big lock by call. The table gives holds and calls on x86-64 before the change. **Now each of these numbers of holds is 0,** on x86-64 and on i686.

| Kind | `mmap` | `munmap` | The change | Faults |
|---|---:|---:|---:|---:|
| Anonymous | 0 / 500 | 500 / 500 | | 0 / 8000 |
| Its rights changed | 0 / 500 | 500 / 500 | `mprotect` 1000 / 1500 | 0 / 8000 |
| Its pages given back | 0 / 500 | 500 / 500 | `madvise` 1000 / 2500 | 0 / 24000 |
| Huge pages | 0 / 100 | 100 / 100 | `mprotect` 100 / 100 | 0 / 300 |
| Huge pages, collapsed | 0 / 20 | 20 / 20 | `madvise` 40 / 60 | 0 / 20480 |
| ext2, private | 500 / 500 | 1000 / 500 | `mprotect` 500 / 500, `madvise` 500 / 1000 | 500 / 9500 |
| ext2, shared | 500 / 500 | 1500 / 500 | `mprotect` 500 / 500, `madvise` 500 / 1000 | 8500 / 17000 |
| ext2, shared and synced | 500 / 500 | 1500 / 500 | `msync` 500 / 500 | 8500 / 8000 |
| A library, as the loader maps it | 1500 / 2000 | 1000 / 500 | `mprotect` 500 / 500 | 500 / 4000 |
| tmpfs, private | 500 / 500 | 1000 / 500 | `mprotect` 500 / 500, `madvise` 500 / 1000 | 1500 / 9500 |
| tmpfs or memfd, shared | 500 / 500 | 1000 / 500 | `mprotect` 500 / 500, `madvise` 500 / 1000 | 1500 / 1500 |
| Anonymous, shared | 500 / 500 | 1000 / 500 | | 8000 / 8000 |
| `/dev/zero` | 500 / 500 | 500 / 500 | | 0 / 8000 |
| `brk` | | | `brk` 500 / 1500 | 0 / 8000 |
| Moved | 0 / 500 | 500 / 500 | `mremap` 500 / 1000 | 0 / 8000 |
| Reserved, then used | 0 / 500 | 0 / 500 | `madvise` 500 / 500 | 0 / 8000 |
| A thread's stack | 0 / 100 | 100 / 100 | `mprotect` 0 / 100 | 0 / 2100 |

A file of the first root, KRFFS, keeps one hold in each `mmap`, `munmap` and fault that reads it.

**What a neighbour gains.** One process opens and closes `/dev/zero`, which needs the big lock, beside three that run one kind on the other processors. The table gives the time that 1 of 100 of its turns exceeds, in microseconds, in each of two runs.

| Beside | Before | Now | Linux 6.18.67 |
|---|---:|---:|---:|
| Nothing | 1.4, 1.6 | 1.4, 1.3 | 3.7, 2.5 |
| Anonymous | 3.8, 16.5 | 1.4, 1.9 | 3.7, 2.9 |
| Its rights changed | 3.2, 16.6 | 1.4, 1.6 | 4.9, 2.9 |
| ext2, private | 4.6, 13.0 | 1.7, 1.7 | 4.6, 2.8 |
| ext2, shared | 4.2, 13.9 | 1.6, 1.7 | 4.2, 2.8 |
| ext2, shared and synced | 26.8, 41.8 | 1.5, 2.2 | 4.8, 3.3 |
| A library | 5.6, 11.3 | 1.4, 1.9 | 3.2, 2.6 |
| tmpfs, shared | 5.1, 13.0 | 1.4, 1.8 | 5.0, 2.8 |
| memfd, shared | 5.2, 16.0 | 1.4, 1.9 | 4.3, 2.7 |
| Anonymous, shared | 5.2, 62.7 | 1.4, 1.4 | 3.0, 3.4 |
| Huge pages | 36.0, 40.5 | 32.7, 26.5 | 3.2, 3.4 |

Huge pages still hold a neighbour up, and not by the big lock: in 3,000 turns six samples met a holder. The cause is not traced.

**The calls themselves.** `kinds r` times a turn of map, touch and unmap. For one process it takes what it took, within 6% in every kind: 8.9 us for 16 anonymous pages, against 9.1. For four processes at once some kinds are faster and some slower. These are the lowest of six runs of each kernel, side by side in two guests, in microseconds; the other kinds are within 3%.

| Four processes at once | Before | Now |
|---|---:|---:|
| Anonymous, shared | 33.2 | 21.3 |
| Huge pages | 10.8 | 8.3 |
| A library | 16.7 | 14.0 |
| ext2, shared | 29.5 | 24.8 |
| Anonymous | 17.4 | 18.1 |
| `brk` | 16.3 | 17.6 |
| Reserved, then used | 16.9 | 18.2 |
| Its pages given back | 49.0 | 53.1 |
| `mlock` | 14.5 | 16.6 |

**The next locks.** The slower rows wait elsewhere. With four processes that map, touch and unmap 16 anonymous pages, 47% of 3,284 samples of the processors stood in or under a wait or an atomic step, and most of these at three locks that the whole machine shares: the frame allocator's (`user_frame`), that of the reverse map's records (`recs_alloc`, `recs_free`) and that of the page lists (`lru_add_run`, `lru_del`). So four take twice as long as one, before and now, where on Linux they take the same. Linux gives each processor lists of free pages (`struct per_cpu_pages`, include/linux/mmzone.h:744) and batches of pages for its lists (`struct cpu_fbatches`, mm/swap.c:50). Both are #6933's, on `later/page-lists`, with the figures after them in [page-lists.md](page-lists.md).

What a start of Steam gains is not measured; the manager reads it at a trial start on the LENOVO.

## What each call reads and writes

| Data | Who touches it | Lock before | Lock now | Linux |
|---|---|---|---|---|
| The regions of an address space | all these calls to write; a fault to read | the regions' lock | the same | `mmap_lock`: mm/util.c:579, mm/vma.c:3290, mm/mprotect.c:892, mm/madvise.c:1755, mm/mremap.c:1952, mm/mmap.c:125; a fault first tries the region's own lock, arch/x86/mm/fault.c:1325 |
| The entries of its page tables | `munmap`, `mprotect`, `mremap`, `madvise`, a collapse, faults | the big lock and the page-table lock; faults the second alone | the page-table lock | the table's lock: `zap_pte_range`, mm/memory.c:1868; `change_pte_range`, mm/mprotect.c:286 |
| The other processors' translations | each change of a present entry | flushed before the page goes | the same | `tlb_flush_mmu_tlbonly` before `tlb_flush_mmu`, mm/memory.c:1896-1924 |
| The ranges a driver has asked to hear of | each change of entries | the big lock | looked for under the page-table lock; the call runs under the big lock when a range meets the change | the subscriptions' lock and SRCU, mm/mmu_notifier.c:103, 234, 296 |
| The spaces that map a buffer or a file in memory, or store to a file | the first fault, a fork, a walk that takes pages back | the big lock | a spinlock in the list (`struct vm_spaces`) | `i_mmap_rwsem`: mm/vma.c:290, mm/mmap.c:1816-1824; the walk, mm/memory.c:4277-4281 |
| The count of pages taken back, `mm->zaps` | the walk writes it, a fault compares it before it sets an entry | the regions' lock and the big lock | the regions' lock and the page-table lock | the folio's lock, and a look whether it was truncated, mm/filemap.c:3527-3530 |
| The record of a mapped disk file: found and counted | `mmap`, the last `munmap`, read, write, fsync, a write-back | the big lock | `dshare_lock` | reached from the inode; counted with the file, mm/vma.c:461 |
| Its pages in memory | faults, read, write, truncation, a write-back | the big lock and the file's lock | the file's lock | the mapping's `i_pages` lock, mm/filemap.c:887, and the folio's |
| Its marks of pages stored to | a store's fault, a write-back, a device's unpin | a spinlock, `bits` | the same | `i_pages`' lock |
| How old a mount's unwritten pages are | a write-back, the flusher | the big lock | a spinlock | the inode's and the writeback list's locks |
| The list of mappings of files of the first root and in memory | `mmap`, the last `munmap`, an unlink, a loop device | the big lock | `maps_lock` | none: the inode's own counts |
| The pages of a file in memory, and its count of writable mappings | faults, `mmap`, `munmap`, truncation, seals | the big lock | the file's own locks, #6929 | `i_pages`' lock, mm/shmem.c:937; `i_mmap_writable`, include/linux/fs.h:608 |
| The pages of i915's buffers and of a udmabuf | a fault, a purge | the GEM lock under the big lock | the GEM lock | the object's `dma_resv` lock |
| A program's buffer in a read or a write of a file | the copy, beside an unmap by another thread | a look that the pages are there, right only under the big lock | a copy that a fault ends | `copy_from_user` and its kin, whose fault ends the copy |

The order is: the file's lock, `dshare_lock`, `bits`. The big lock, where a truncation still needs it, comes after the file's lock. `maps_lock`, the lock of a list of spaces and that of the mounts' ages are taken last, with nothing under them.

## What stands in its place

| Commit | What it does |
|---|---|
| 12cf79865 | a read or a write of a file copies to and from the program by a copy that a fault ends; a type that stores by plain accesses gets a kernel buffer |
| f9946224f | `munmap`, `mprotect`, `mremap`, `madvise` and a collapse change the entries under the regions' and the page-table lock |
| 2ae75de36 | a change looks for a driver's range under the page-table lock, and takes the big lock only when one meets it |
| f1e522c38 | the lists of address spaces have a lock, and a walk goes on from one space to the next without starting again |
| b9ce72fc2, 7353bf54b | a mapped disk file's record has `dshare_lock` and its pages the file's lock; `read`, `write` and `fsync` of a mapped file run without the big lock too |
| 4744cf93b | `mmap` of a file on a disk; `maps_lock` |
| 2caa03faf | the buffers of i915 and of a udmabuf, mapped and touched |
| ceb98488a | the length of a mapped ext2 file; only a cut that finds pages past the new end takes the big lock |
| f0c08c49d | the child of a fork comes after its parent on a list of spaces |
| f33b3454d | `msync` |
| b07ca0224, bce6d2dc2, 87b4e14d7 | files in memory, for #6929 |

## Faults found

| Fault | What a user could see | Where it was | Repair |
|---|---|---|---|
| A write to a FAT disk stored from the program's buffer by plain accesses, while another thread unmapped it | the kernel stops | on the base; seen | 12cf79865 |
| Reclaim, in one thread's fault, took back a buffer's page that the driver had just given to another's | a freed page mapped into the program | on the base, by reading | f1e522c38 |
| Each open of a device, or of a file of `/sys`, kept 512 bytes of the kernel's heap | the heap fills, and the machine hangs | in the twelfth, thirteenth and fourteenth systems; measured there, and by the manager on the LENOVO | 6db14d872, on `later/table-open-name` and in the fourteenth as installed |
| A cut of a file missed the child of a fork that ran meanwhile, which stood at a free place before its parent on the list | the child reads pages cut from the file, where it must get SIGBUS | would have come with f1e522c38; found by loop s | f0c08c49d |
| `F_SEAL_WRITE` was given while a shared mapping could write | a sealed file that still changes | on the base; found by loop m | bce6d2dc2 |

[path-heap.c](mappings/path-heap.c) was written for the third. It makes 76 kinds of call that take a path on 51 paths each, as root, as another user and with no free descriptor, and compares the heap. With the repair nothing is lost. `mkdir` and `rmdir` on ext2 grow the cache of blocks, which stops at its bound.

## The races, forced

[mutants.py](mappings/mutants.py) draws out the window of one race in the source, and with `off` takes away what shuts it. Both kernels have the window. The runs are at f33b3454d, of 6 to 15 s each.

| Race | Program | Protection off: x86-64, i686 | On, both |
|---|---|---|---|
| Two spaces join a list at once | [stores.c](mappings/stores.c), ext2 | the kernel stops; over 5,313 places lost | none lost |
| A mapping, a write-back and the last unmap count one record | the same | the kernel stops, on both | right |
| Two mappings of files join their list | [maplist.c](mappings/maplist.c), vfat | 937,985 and 555,009 additions lost | none lost |
| Reclaim takes a buffer's page between the driver's answer and the entry | [gem.c](mappings/gem.c), 192 MiB | 18 and 15 wrong reads, one crash | none |
| A page past the new end is touched between the new length and the unmap | [cut.c](mappings/cut.c), ext2 | wrong after 160 and 40 cuts | 0 wrong in 132,160 and 117,760 |
| A file is cut while a process that maps it forks | [forklist.c](mappings/forklist.c) | 61,558 and 44,387 pages read past the end | 0 in 8,942 and 6,589 forks |
| A buffer is unmapped in a read or a write of a file | [buffers.c](mappings/buffers.c), at 12cf79865 | the kernel stops, on both | right |

The last row's window was put in by hand and is not in `mutants.py`. `gem` finds its race only when its buffers do not fit in memory.

## The checks

All ran in guests under KVM, on x86-64 and i686 unless a line says otherwise.

* The kernels of both architectures and the lock checker's link with no warning.
* **The lock checker's kernel** reported nothing under `kinds`, `cut`, `forklist`, `stores` and, on x86-64, `gem`. It counts a hold in each change of a mapping, which is its own check of the resident pages.
* **Plain accesses.** [smap.py](mappings/smap.py) has the processor report each access of a program's memory outside the copies meant for it. At 12cf79865 there was none under the 290 test programs of the tree and on the GNU system with sound, a browser, git, SQLite, KVM's tests, gdb and gcc. The same loads showed eight places on the base.
* **Memory pressure.** In 128 MiB, `stores` found no wrong byte on x86-64. There 552,299 of 5,710,459 faults and 4,713 of 92,707 `mmap` took the big lock, for reclaim.
* **Buffers.** At 2caa03faf, 1,107,407 `mmap` of i915's buffers took one hold, as many `munmap` none, and 10.4 million faults 26.
* **Host tests.** `zapspaces`, with a new row for the fork, `paging`, `devmap`, `mm`, `pagecache`, `rss`, `tlb`, `pin`, `thp`, those of the DRM, bochs, virtio-gpu and i915, `corefile`, `devfs`, `unix` and `ext2_reserve` pass.

Not checked:

* `later/mappings` has not run on the LENOVO, and no suite has run.
* No power was cut while programs stored through shared mappings of a disk file. Loop v makes that case for the fifteenth.
* The buffers of i915 ran on the driver's model in QEMU alone.
* `ext2_hosttest` was stopped by a time limit of mine at the last head and gave no verdict. Its groups for reads, writes, locks and fsync passed at 12cf79865.
* The missed child of a fork was forced for a file in memory, not for i915's buffers, which have the same list and the same repair.

## What still takes the big lock

* The mapping, the last unmap and a read by a fault of a file on the first root, whose holders an unlink counts under it.
* A truncation that finds pages of a mapped disk file past the new end. It walks every process, since the file's list has only the spaces that store to it.
* The purge of a buffer of a DRM device other than i915, which walks every process too, and the faults of an object that does not say it runs without the lock.
* The call to a driver whose range meets the change: a ring's registered buffers, a guest's memory, i915's user pointers.
* Reclaim, when a call or a fault finds memory short, which is 94-9.7's.
* `mincore`, `mseal`, `pkey_alloc` and `pkey_free`.

Left open, older than this work and found by reading:

* A truncation of a file on the RAM root, which keeps no record of its pages, does not look for a program's private copies past the new end, which stay readable. Linux takes them too (`unmap_mapping_range`, mm/truncate.c:799). Repaired in af1eda3b31 on `later/page-lists`. This page first named every file with none of its pages in memory; a file on a disk or in a tmpfs has its copies taken ([copies.c](page-lists/copies.c)).
* A `write` to a file of an overlay answers 0, not a count, when the first page of the buffer leaves memory between the call's entry and the copy. Repaired in c81f89e104, in the eighteenth system, and forced with and without it ([other-volumes.md](other-volumes.md#the-races-forced-once)).

## Joining it

The fifteenth system has it up to f0c08c49d, joined by loop s. `later/memory-files` db399d9aa has the whole of `later/mappings`, `msync` and the host tests among it, so the next system takes that branch alone. It also mends the host tests `tmpfs`, `filemap`, `open` and `procfs`, and the paragraphs on files in memory in the Readme of `sys/mm`.

## The programs

[guest.sh](mappings/guest.sh) builds the kernels of a tree, with a race put in when it is named, and runs a program in one guest for each architecture. [init.c](mappings/init.c) is the guest's process 1.

```
export TREE=... BUILT=... W=...
guest.sh build new
guest.sh build cut-off cut off
guest.sh run kinds 0 ext2:64 new
guest.sh run kinds b ext2:64 new
guest.sh run stores 12,ext2 ext2:128 new
guest.sh run maplist 6,vfat vfat:128 new
guest.sh run cut 8 ext2:64 cut-off
guest.sh run forklist 10 none new
MEM=192 guest.sh run gem 15,104k none new
SECS=170 guest.sh run path-heap 0 ext2:64 new
```

`TREE` stands at the commit to build and has no change of its own. `BUILT` is a tree with musl and the KRFFS tools built, `TREE` itself unless it is set. `W` keeps the kernels and what the guests said. On the testing host each `run` goes through `etude-launch legacy`.
