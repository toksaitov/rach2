# The copy of an address space and its end

94-5.1 of [plan.md](plan.md): the copying of page tables in `fork` and the freeing of a dead address space without the big lock. Written on 23 December 2026 on `later/address-spaces`, f3b6918a8, with `later/process-list` 166e20382 merged in, and not installed. The programs are in `address-spaces/`.

* **Both ran whole under the big lock.** A fork of a program with 64 MiB of small pages held it for 0.9 ms, and the child's end for 0.5 ms more. It was let go for a moment after each page table when another processor asked.
* **Neither needs it.** The parent's regions' lock keeps the parent's tables still, and nothing else reaches the child's, nor those of a space that nobody uses any more.
* **Both are out of it, and cheaper by themselves:** a fork of 64 MiB takes 0.38 ms in place of 1.02, the end 0.27 in place of 0.48. A neighbour's call that waited 5.8 us on average beside such forks now takes 0.13, as beside nothing.
* **Nothing here touches what is written to a disk, or when.**

## What it cost

**In the starts on the LENOVO,** by the samples of task 6901 at f35a12855, a sample some 4 ms:

| | The copy, ms a start | The free, ms a start |
|---|---:|---:|
| Steam | 20 | 110 |
| IDEA | 14 | 22 |
| Firefox | 8 | 20 |

**On a counting kernel,** 9c1f8bf21 with two counters, thrown away after, in a guest with 4 processors: 99 of 100 us of both walks passed with the big lock held. A page table of 512 small pages took 23 us to copy. For a small program the copy is 1.4 us and the free 5.4 of a round of 25 us, so the forks of small programs gain little here; the rest of their round is 94-5.3.

## How Linux does it

* **`dup_mmap`** (`mm/mmap.c:1719`) runs with the parent's `mmap_lock` held to write and takes the child's inside it. `copy_page_range` (`mm/memory.c:1518`) copies table by table. `copy_pte_range` (1238) holds the lock of the child's table and that of the parent's, and gives way between tables. A run of pages of one large folio takes its references and its mappings at once (`copy_present_ptes`, 1131), and the counts of the space are added once a table (`add_mm_rss_vec`, 1360).
* **`exit_mmap`** (`mm/mmap.c:1254`) runs when the last user has gone. It holds `mmap_lock` to read for the pages and to write for the tables, and no other lock but those of the tables.
* **The locks of the tables** are there for the walks that do not take `mmap_lock`: reclaim, by the reverse map, and the truncation of a file.

Ours have no such walk yet. Reclaim takes the regions' lock to read, by a try, before it touches an entry (`rmap_unmap_as`), and so does the take-back of a file's or a device's pages (`zap_lock`, which waits). So the regions' lock, held to write, is enough for the copy today. The page-table lock comes into both walks with the step that lets reclaim go without the regions' lock (94-9.7), and not before.

## What stood in the way

**`vm_resident` does not.** The plan names it, since code that finds a page writable under the big lock stores into it with no fault expected until it sleeps: a read of ext2 into a program's buffer, and a `recv` of a TCP socket. The copy takes the right to write away. The two cannot meet all the same:

1. The check takes the regions' lock to read, by a try (`vm_resident`), or waits for it (`vm_prefault_range`).
2. A fork takes that lock to write while it holds the big lock, and lets the big lock go only then.
3. So a step that began before has ended, and a check made later fails or waits until the copy is over.

The same holds for `munmap`, `mprotect` and `mremap`, with one difference: they take the regions' lock without the big lock. They need one take of the big lock after it, or the check without a fault that step 3 below brings.

**Who finds a space without being its user stood in the way of the rest of its end.** There are two:

* Reclaim comes by a record of the reverse map, which names the directory (`mm_dir_call`).
* The walks that take a file's or a device's pages back, or write access to them, come by the object's list of spaces (`paging_zap_spaces`, `paging_wrprotect_spaces`).

Both read the directory and then took the regions' lock, and only the big lock kept the space from ending in between. A walk that had to wait for the lock even took a user's count of the space. For one that was ending, that count was the first after the last, and its put ended the space a second time. Now the end takes the directory away with the regions' lock held to write. Both hold the record, take the lock and read the directory under it.

## The steps

| | Step | State |
|---|---|---|
| 1 | The free of a dead space without the big lock (`bkl_pause` in `mm_put`) | db8858d27 |
| | The copy without it (`paging_fork_copy`) | 20974f834 |
| | References, records of the reverse map and counts for 16 pages at a time, in place of three locks for each page | d35d0cf50 |
| | A cache line for each of the reverse map's 64 locks of chains | e7602edd4 |
| 2 | Reclaim and the walks of an object's spaces hold the space they find, and its end takes the directory away under the regions' lock held to write, as `exit_mmap` frees the tables. The end takes the big lock itself for the ranges of drivers and the files alone, so an `mm_put` may begin with it or without it. The counts of the pages are cleared after the directory is gone, since reclaim could take a page between the two and count it below zero, as the second reader found | 93fa60430, f3b6918a8 |
| 3 | A copy to a program's page that ends short in place of a check beforehand, as Linux's `copy_page_to_iter` with faults off: ext2's reads (94-4), the sockets, whose `recv_lock` sleeps, so that their copy may simply fault, as Linux's `tcp_recvmsg` does (94-7). `vm_resident` goes, and with it the last need of `unmap_user_range`, `paging_protect_range` and `paging_move_range` for the big lock | with 94-4 and 94-7 |
| 4 | The rest of `fork_mm`: the regions' copy (`vm_copy`) and the lists of the files it joins. The child's regions' lock must then be held to write from the first page on, as `dup_mmap` takes it inside the parent's: today reclaim leaves the child's pages alone because it finds no region for them until `vm_copy`, which builds the tree of the regions under the big lock | with 94-5.3 |
| 5 | The list of the spaces that keep a program's file (`exe_list`), for which each end still takes the big lock, by a lock of its own; the close of the file comes with 94-6 | open |

## What it gives

`spaces.c`, one run on each kernel, one after the other, in a guest with 4 processors on the shared host; microseconds. "Before" is 9c1f8bf21, "now" e7602edd4, Linux 6.18.67 in the same guest.

| | Before | Now | Linux |
|---|---:|---:|---:|
| `fork`, 64 MiB of small pages | 1,021 | 376 | 188 |
| the child's end | 483 | 270 | 203 |
| `fork`, 64 MiB of huge pages | 1,044 | 415 | 15 |
| the end of a child with 64 MiB of its own | 819 | 640 | 867 |
| `fork`, 4 MiB, one, two, four at once | 61, 114, 189 | 29, 66, 136 | 20, 21, 23 |
| the child's end | 46, 95, 199 | 32, 52, 113 | 20, 21, 21 |
| the end of a child with 4 MiB of its own | 92, 147, 282 | 77, 105, 153 | 65, 69, 71 |
| `fork`, a small program | 6.5, 11.1, 19.2 | 6.7, 10.0, 20.1 | 8.8, 9.6, 10.6 |
| the child's end | 17.6, 23.6, 48.9 | 17.0, 21.5, 33.1 | 6.8, 7.3, 7.4 |

A neighbour on another processor that calls `umask` without a pause, while a program of 64 MiB forks:

| | Before | Now | Linux |
|---|---:|---:|---:|
| a call, on average | 5.80 | 0.13 | 0.06 |
| calls of more than 50 us | 8,386 of 85,784 | 12 of 3,168,886 | 41 of 5.9 million |

**What is left, by the profile of four at once:**

* **The reverse map.** A record for each entry comes from one pool under one lock, and each frame's chain is under one of 64. In four forks of 4 MiB the waits for the two were 49 of 100 samples; since each chain's lock has a cache line of its own, such a fork is a tenth faster. Linux keeps no record for an entry: a region finds its pages by arithmetic, through its `anon_vma`. That is a change of the reverse map's design and belongs with reclaim, 94-9.7. A small stock of records for each processor would take the pool's lock out before it.
* **Huge pages.** A fork splits each into 512 entries, copies them and makes the parent's huge again. Linux copies one entry (`copy_huge_pmd`, `mm/huge_memory.c:1786`): 15 us where we need 415. The split and the making whole again are about a tenth of ours, by the 376 us that small pages take; the rest is a count and a record of the reverse map for each of the 512 frames, where Linux has one of both for the whole page (`folio_try_dup_anon_rmap_pmd`). So 94-5.4 is put off until a huge page has them too.
* **Small programs.** What four at once wait for is the big lock around the rest of `fork`, the end and `wait4`: 94-5.3.

## What proves it

Each once, in guests in memory.

* **A store with no fault expected beside a fork.** `fork-recv.c`: two threads receive from a TCP connection while a third forks, with a wait of 300 us in the kernel between the check and the store, and a line for each store that faults. A kernel whose check does not try the regions' lock: 319 such stores in 620 forks. The branch: none in 642.
* **Every other change beside a fork.** `forkyieldmusl`, all three kinds, with a wait of 2 ms after each page table: 62 cases, `munmap`, `mremap`, `mprotect`, a truncation, a pin, stores of the program and by `process_vm_writev`, an exit, an `exec`, the memory's take-back and `swapoff` among them. In all but 3 of the 496 rounds the change began inside the fork. The kind `out` has some 580 of the program's 4,096 pages in a swap area at the fork. All pass. On i686 the kind `small` passes on the kernel as built.
* **An end beside who finds the space.** `end-reclaim.c`: programs that map a file and end without a pause, in a group too small for the file, while another process syncs it, with waits that make them meet. A kernel whose walk takes a user's count, as before, stops at the first wait for a space that is ending. With the repair reclaim met 778 spaces that had ended under its look and the walk waited 5 times for one that was ending; every page was right. Without reclaim's hold nothing broke either, since the end still takes the big lock for its files before its record goes. The hold is there for the day it does not.
* **Reclaim beside the end of a space,** `end-reclaim.c` on a kernel that checks the counts and waits 400 us before the directory goes: with the counts cleared before it panics at once ("a resident count goes below zero"), with them cleared after it 1,180 programs end and every page is right.
* **The lock checker** has nothing to report under `spaces.c`, `fork-recv.c` and `end-reclaim.c`.
* **The host test of the processors** has a row for `bkl_pause` and passes. The other host tests that include these files link and were not run.

**Not checked:** the suites; the LENOVO.
