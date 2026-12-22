# Fork gives way between page tables

[Task 6843](https://github.com/toksaitov/rach2/issues/6843): a program that starts another by `fork` held the big kernel lock for the whole copy of its page tables, some 13 ms for labwc on the LENOVO, and no thread that woke meanwhile ran ([volume-key.md](https://github.com/toksaitov/rach2/blob/later/volume-study/dev-log/92-apps/volume-key.md)). `later/fork-files` leaves the pages of files to the child's faults. The branch `later/fork-yield`, cut from it, has the second half:

* `paging_fork_copy` calls `sched_give_way` after each page table it has copied, 512 entries on x86-64 and 1024 on i686.
* `fork_protect` makes a parent's page read-only in one exchange, a repair of a fault this reading found (below).
* `tests/musl/forkyieldmusl.c` is the check of both.
* khugepaged gives way before each space it scans, a repair of a hang the check met (below).

It is not merged, and nothing of it has run on the LENOVO.

## Linux

`mm/memory.c` and `kernel/fork.c` of Linux 6.12.115, read for this; 6.18.67 gives way at the same points. `dup_mmap` holds the parent's `mmap_lock` to write from before the first region to after `flush_tlb_mm`. `copy_pte_range` holds the two page-table spinlocks, looks at `need_resched` and at waiters for the locks after every 32 steps, a page being 8 of them, lets go when either is due, and calls `cond_resched` after each table. The flush of the parent's translations comes once, at the end. So Linux too lets other threads run while entries are read-only and the flush is owed, with the regions' lock alone to keep the parent's map whole.

## What may change while fork has given way

Fork holds the parent's regions' lock to write from before `mm_note_anon` until the child has its regions and is on the lists of the objects it maps. The big lock goes only at the breaks.

| Another's change | What keeps it out, or what fork sees |
|---|---|
| A fault of another thread, and a copy to or from its memory that faults | Takes the regions' lock to read, and waits until fork ends. A store that needs no fault goes on: before the page's copy it is in the child too; after it, through a translation not yet flushed, it lands in the frame both share, as if it came before the fork. A thread whose store faults stores nothing more, so the child has a thread's stores up to one of them and none after it. |
| `munmap`, `mmap`, `mprotect`, `mremap`, `brk`, `madvise`, `mlock` | Take the regions' lock to write, and wait. |
| A check that a page is there, followed by a copy under the big lock (`vm_resident`) | Tries the regions' lock and answers no while fork has it. One that answered yes copies before it lets the big lock go, and fork changes entries only under the big lock. |
| Reclaim of the parent's pages, and swap out | Tries the regions' lock and passes over the page (`rmap_unmap_as`). A scan clears accessed bits by an exchange. Fork reads each entry anew after a break, and a huge page is made whole again whatever the accessed bits are. |
| Reclaim of the child's pages | The reverse map leads to the child, whose lock is free, but no region holds the page yet, and reclaim leaves such an entry (`take_file_entry`, `paging_swap_entry`). |
| Swap in | A fault: waits. |
| `swapoff` | Reads a space back under the regions' lock, and waits at the parent. The child's swap entries hold their slots (`swap_dup`), so a further pass follows, which finds the child: its record is on the process list before the copy, and gets the copy before the big lock goes again. |
| The collapse to huge pages, and the split of underused ones | `MADV_COLLAPSE` takes the lock to write and waits; khugepaged and the shrinker try it and pass the space over. |
| A truncation, a device's zap, write-back's walk | Finds the parent, on the process list or the object's own list, waits for its lock and starts again from the first space (`zap_lock`). By then the child is on the same list with its regions. This is the row that needs the child listed before the lock goes, which `paging_spaces_fork` and `fork_mm` do. |
| A hole punched in a tmpfs or a memfd | Goes on: a mapped page keeps its frame, which is zeroed in place (`shmem_punch`), so no entry changes, and parent and child see the zeros alike. |
| A second fork by another thread | Takes the lock to write, and waits. A fork by another process that shares frames has entries of its own; the frames' counts have a lock of their own. |
| `exit` and `exec` by another thread | Neither frees the space while fork's thread is a user of it. `do_fork` looks for the kill, the end or the exec after the copy and discards the child. |
| The OOM killer's reaper | Tries the lock, or waits for it when no user is left that can run. |
| A pin, KVM's fault, i915's userptr | Take the lock to read, and wait. The notice of the pages made read-only goes out before a region's first page is copied, and nothing maps them again until the lock goes. |
| The switch to another thread | Fork keeps no spinlock, no temporary mapping and nothing of the processor's across a break; its batch of pages to flush is on its stack. |

`forkyieldmusl` has a case for a fault, for each call of the second row but `brk` and `mlock`, for `vm_resident` (a write from the pages to a mapped memfd), reclaim of the pages, swap in, `swapoff`, `MADV_COLLAPSE`, khugepaged, a truncation, a hole, a second fork, `exit`, `exec`, the reaper (process_mrelease(2), which runs it on a killed process) and a pin (vmsplice(2)). Followed by reading alone, with no case: the shrinker of underused huge pages, a device's zap, write-back's walk, KVM's fault and i915's userptr.

## A store lost across a fork

`fork_copy_page` read the parent's entry, mapped the page in the child and then wrote the entry back without its write bit. A read fault maps an anonymous page of a writable region writable and marked as one of zeros, and the processor's dirty bit alone tells that a store came since (`PTE_IS_ZERO`). A first store by another thread between the read and the write set that bit, and fork's write took it away again. The page then counted as one of zeros, and reclaim dropped it, for the parent and the child. The fault needs no giving way and is older than this branch. `fork_protect` takes the write bit in one exchange, as `protect_page` does for `mprotect`, and the child gets the entry as it was then.

On d6efd263c with a wait of 20 us between the read and the write, the case `zero` finds the loss in each of its 8 rounds on both architectures: the kernel takes a page stored to for one of zeros, and under reclaim neither the parent nor the child has the stored word any more. With the same wait inside `fork_protect`, stores fell in the window in 2 or 3 of 8 rounds and none was lost. On a kernel as built the window is some nanoseconds long, and the loss was not seen there.

## A hang of khugepaged

The case of khugepaged sets `scan_sleep_millisecs` to 0, which Linux takes for no rest between two scans. `khugepaged_wake` then ran again at once, never gave its processor away, and the machine hung with a soft lockup, on d6efd263c as well. It now calls `sched_give_way` before each space, where Linux's `khugepaged_do_scan` calls `cond_resched`.

## Results

All of it on the testing host, in QEMU with KVM. The guests of the checks run by hand have four processors.

### Correctness

| Check | Kernel | x86-64 | i686 |
|---|---|---|---|
| `forkyieldmusl`: 20 cases with pages of 4 KiB, 21 with `out` | this branch with a sleep of 10 ms at each break and the wait of 20 us | pass | pass |
| `forkyieldmusl huge`: 21 cases | the same | pass | no huge pages |
| All of these | this branch | pass | pass |
| All of these | this branch's, with the lock checker | pass, no report | pass, no report |
| `forkfilemusl` | this branch, and with the lock checker | pass | pass |
| `latemusl`, 15 s | this branch, and with the lock checker | pass | pass |
| The named cases of fork, copy on write, swap and huge pages: 32 of `default`, `reclaim-none` and `reclaim-partition` of `cgroup2`, `zap-4096` and `oom-two-users` of `memory`, four of `mempressure`, `smpmusl-4`, `races` of `maprace`, `stressprobe` | this branch, at 7dcfd1f7a | pass, `zap-4096` aside, which is for i686 | pass |

With the sleeps, a change that takes the regions' lock ended 8 ms before fork's return at the most, though it began at a random moment of the 150 to 210 ms before it, so it waited; `punch` and two whole scans of khugepaged ended some 200 ms before it. Two earlier versions of the check passed while they proved less, and their runs do not count: in one the helper waited at its own stack, which fork had copied, before it began a change, and in the other `huge` ran on pages of 4 KiB, since `enabled` is `never` in these guests until something sets it. The program now prints the pages that are huge at the fork: 4096 of 4096, but for `absent`, `scan` and the two cases of a file.

### Time

A process of 512 MB of its own pages forks 60 times beside a real-time thread of another process on each processor that wakes each millisecond, and 100 times alone. "Late" is the latest wake during a fork. Each figure is the median of five rounds, each round the median of its forks, with the three kernels side by side. The host was busy with other work: with pages of 4 KiB rounds 1 and 2 were partly twice as slow on all three kernels, and during the rounds with huge pages its load was above its 32 processors.

| | Before (d6efd263c) | A break at each table | A break at each 64 entries too |
|---|---|---|---|
| Late, x86-64, pages of 4 KiB | 10.1 ms | 0.29 ms | 0.29 ms |
| Late, x86-64, huge pages | 13.7 ms | 1.0 ms | 1.1 ms |
| Late, i686 | 13.4 ms | 0.39 ms | 0.33 ms |
| Fork alone, x86-64, pages of 4 KiB | 8.83 ms | 8.69 ms | 8.93 ms |
| Fork alone, x86-64, huge pages | 12.98 ms | 13.07 ms | 13.14 ms |
| Fork alone, i686 | 12.26 ms | 12.47 ms | 12.65 ms |
| Fork beside the threads, x86-64, pages of 4 KiB | 10.9 ms | 11.6 ms | 11.6 ms |
| Fork beside the threads, x86-64, huge pages | 14.2 ms | 15.7 ms | 15.9 ms |
| Fork beside the threads, i686 | 13.9 ms | 15.7 ms | 15.5 ms |

* **The longest hold** while the forks ran with pages of 4 KiB was fork's own in all runs before, 16 to 72 ms, and another call's in all runs with a break at each table, 3.5 to 11 ms where no pause of the host fell. With huge pages it was fork's in five of five rounds before and in none after.
* **Fork alone** takes the same time within the spread between rounds. Beside threads that want the processor it takes 6 to 13 % longer, the time they now run.
* **A break at each table** is therefore the smallest hold worth having: one at each 64 entries shortens the wait by nothing on x86-64 and by 0.06 ms on i686, less than the rounds differ.

## Not checked

* The sound itself: neither labwc's volume key nor any desktop ran on this branch.
* The LENOVO.
* The rows of the table named above that have no case.
* A hole punched in a file of a disk's file system: only a memfd's was.
* No suite ran whole, and no review was made.
