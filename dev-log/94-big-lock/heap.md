# How small memory is given out: one lock, and its cure

The heap, `rach2/sys/mm/kheap.c`, at 12771561b, read on 23 December 2026 beside Linux 6.18.67: what each does for a `kmalloc` and a `kfree`, what ours costs, the cure, and what the cure keeps. [plan.md](plan.md) is the plan for the big lock, and this is a page beside its chapters: the heap's lock is none of the big lock's work, but every call that leaves the big lock meets it. Nothing here touches a disk. A file and line of Linux is of `mm/slub.c`.

* **Written, on `later/heap-cpus` at a42b092e6,** two commits on 12771561b. "What it gave" has the figures. A second loop reads it before it is offered.
* **Alone it gives little, 5 to 8% with four processes.** It counts once the locks before it are gone: on the branch of the names an open and a close by four processes fall from 1.39 to 1.06 us.

## Ours

**One spinlock for the whole heap, `heap_lock`, with interrupts off.** Each `kmalloc` and each `kfree` takes it, whatever the size and whatever the processor. So do the buffer cache for each page, `fork` for each kernel stack, and whoever takes whole pages. It is held in three regions of very different length:

* A block of a class is some ten loads and stores.
* A page for a class takes a frame and maps it.
* **The runs that wait to be unmapped go with a request to every other processor and a wait for each answer, all under the lock.** Meanwhile nobody can have 16 bytes.

**What it costs.** Four processes that make names on ext2, at e8d50b5e8, after the searches, the bitmaps and the buffers have stopped waiting: 24 of 100 samples of `link` wait for `heap_lock` in `kmalloc`, 17 for the inode's node and 7 for the name's entry. The names of a tmpfs are no example, though I first took them for one: they go through the big lock, which is what they wait for.

**What else suffers:** everything that allocates: a socket's buffers, a pipe, a poll, the records of a page fault, an interrupt that takes a packet.

## Linux

* **Each processor has a page of its own to take blocks from, for each size.** `kmem_cache_cpu` has the page and its free list. A `kmalloc` takes the first block with one compare-and-exchange that no other processor sees (`__slab_alloc_node`, 4852), with interrupts on. A `kfree` of a block of that same page goes back the same way (`do_slab_free`, 6698).
* **A block that another processor frees goes back to its page, not to the one who frees it** (`__slab_free`, 5986): a compare-and-exchange on the page's own count and list, and the lock of the size's list only when the page changes lists. So two processors meet only on one page.
* **Behind that page stand others with room,** for each processor up to 120 free blocks below 256 bytes, 52 below 1024, 24 below a page (`set_cpu_partial`, 7916), and behind those the lists of the node, with a lock for each size.
* **6.18 has a second way, which is to replace the first:** two arrays of blocks for each processor, `main` and `spare`, the second always full or empty (`slub_percpu_sheaves`, 483). A block goes into the array of the processor that frees it, from whatever page it came (`free_to_pcs`, 6270). A full pair gives one array back whole. Today the regions of an address space and the maple tree's nodes use it, 32 blocks an array.
* **A block freed twice** is caught only by `BUG_ON(object == fp)` when the kernel is built for it (634), and only when nothing was freed between. The rest is for kernels built for debugging.

## The cure

**The second way, as it needs no new rule for a page.** Linux's first way changes a page's list from any processor without a lock, for which each page's count and list must change in one step. With stacks for each processor a page's list still changes under `heap_lock` alone, as now, but once for a batch of blocks.

1. **Two stacks of free blocks for each processor and each of the eight sizes,** `now` and `before`, the second full or empty. A `kmalloc` takes from `now`, a `kfree` puts there. When `now` is empty the two change places. When both are empty, one hold of `heap_lock` takes a batch from the pages. When both are full, `before` goes back to the pages in one hold. A batch is 16 blocks up to 128 bytes, 8 of 256 and 512, 4 of 1024 and 2 of 2048. So a load that swings around any point meets the lock once in a batch.
2. **A lock for each processor's stacks,** taken with interrupts off, which nobody else wants but the one who empties them all. Linux has no lock there and asks each processor to empty its own (`flush_all`, 4151), which needs a thread on each; a free lock in the processor's own cache line costs one compare-and-exchange.
3. **A mark in each free block,** below.

Large objects, whole pages, the buffer cache's pages and the kernel stacks keep `heap_lock`. They are few beside the blocks. If the table still shows it after this, the wait for the other processors' answers comes out from under it first.

## What stays true

* **A block freed twice is caught, and more often than now.** Today the second `kfree` is seen only when no block of the page is in use; otherwise the block is on the list twice and is given to two owners. A free block has 8 bytes or more that nothing uses beside its link. `kfree` writes a mark there that depends on the block's address, `kmalloc` wipes it. A `kfree` that finds the mark does not trust it, since an owner may have written those bytes: it looks through the page's list and the processors' stacks, and refuses the block only when it finds it there. So the usual `kfree` pays one comparison, and a false alarm costs time and nothing else. The checks of today, a pointer outside the heap, a page without the header, a page with no block in use, stay as they are. One is new, a pointer into the middle of a block, since the mark's place follows from the pointer.
* **Freed memory is not overwritten today,** by any build of ours, but for the block's first bytes: 4 before, and now 12 on x86-64 and 8 on i686, the link to the next free block and the mark. Whoever tries a freed object by overwriting it, as task 6900 did, finds `kfree` in one place as before.
* **Little memory.** The stacks of one processor hold at most 36 KiB of blocks, and at worst keep 172 pages from going back. A request of any kind that finds no room or no frame empties every processor's stacks first, then seeks again, and only then is refused; `kswapd`'s request does it too. `kheap_lacks`, by which the buffer cache leaves room to the rest, counts pages as now. A block on a stack counts as free in `/proc/slabinfo` and `/proc/meminfo`.
* **An interrupt** may call both, as now: the stacks are touched only with interrupts off.
* **A processor that stops** for a panic or the power stops in an interrupt, where it holds none of these locks, or after a second by an NMI, where it may. Today that would leave `heap_lock` held and the whole heap shut. A processor's own lock shuts only its stacks, and whoever empties them all only tries the lock of a processor that is not running. Its blocks are lost to a kernel that is ending.
* **Before the other processors start** there is only processor 0, whose number is known before the heap begins.

## What it gave

Microseconds a call, two runs each that agree to 0.02, by [heap-scale.c](heap/heap-scale.c), whose calls are mostly a `kmalloc` and a `kfree` and take no big lock. `writes/names-scale.sh` starts it. The figures on the names' branch are of the same change before its last small edits.

| | 1 process, before | after | 4 processes, before | after |
|---|---:|---:|---:|---:|
| **On master, 12771561b** | | | | |
| `open` and `close` of a file in the cache | 0.79 | 0.80 | 1.78 | 1.69 |
| a datagram to oneself | 0.45 | 0.47 | 0.89 | 0.82 |
| a datagram from one process to another, 1 and 2 pairs | 0.40 | 0.45 | 0.58 | 0.54 |
| **On the names' branch, e8d50b5e8** | | | | |
| `open` and `close` of a file in the cache | 0.69 | 0.69 | 1.39 | 1.06 |
| a datagram to oneself | 0.47 | 0.47 | 0.89 | 0.84 |
| a datagram from one process to another, 1 and 2 pairs | 0.40 | 0.45 | 0.59 | 0.56 |

* **One pair gets slower, by 0.05 us.** The likely cause, which I did not measure: what one processor allocates and another frees now goes round in batches, so more blocks are on their way, each in the other processor's cache. Before, the block just freed was the next one given.
* **The table of names on ext2 does not move:** `create` 10.3 to 11.0 us with four processes before and 10.3 to 11.2 after, `link` 9.9 to 10.3 before, and after 9.9 twice and 15.8 once, on a machine that others used too. The wait for the heap in `link` fell from 24 to 7 of 100 samples, and what was gained there is now waited for at the next locks, first of all the buffer cache's one spinlock. tmpfs gains about a tenth.
* Batches of twice the size for the four largest classes changed nothing, so the smaller ones stay.

## Steps

| | What | Shown by |
|---|---|---|
| 1 | The stacks and their emptying. Done | the tables above; the host test's rows: one take of the lock for a batch and none for its frees, a block freed on another processor, the last block of a full heap, a processor stopped inside its own lock. Without the emptying the last block is not found |
| 2 | The mark. Done | the host test: a block freed twice, waiting on the same processor, on another and on its page. Without the search it goes out twice and the heap falls over |
| 3 | The lock of the list of kinds of sleeping locks, taken for each lock made anywhere only to see that its kind is listed. Done | read; it was in the samples of `create` and `link` beside the heap |

**The race of the emptying with a processor's own calls was forced** in a throwaway kernel with the lock checker, in which every batch first empties the stacks of all four processors, and which stops when a page gets a block it does not miss: both loads once, no report, no failed call. **Not checked:** the suites, a guest short of memory, a build on Rach2 itself, the LENOVO.

**Next on this path** is not in the heap: `cache_spin`, the one spinlock over all buffers of all disks, which chapter 2 of [writes.md](writes.md) has.
