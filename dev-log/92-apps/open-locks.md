# Waits in open, stat and access

Task 6857. The kernel at 2c5c371416 was measured before any proposed change. Its ext2 path walk and system call sources agree with 58310f9c65. The first run used four virtual processors and 2 GiB of memory under KVM on WSL, with a disposable ext2 root and tmpfs. The Linux comparison used NixOS 6.18.67 with its ext4 driver on the same ext2 disk, one guest at a time. The same static musl program ran as init in both guests, warmed each path, then made 20,000 calls per thread. The open row includes close. Each absolute path starts at `/ext` or `/mem`, then has nine directory names and a file name.

[measure.c](open-locks/measure.c) prints the counters before and after each row. [count.diff](open-locks/count.diff) is the scratch counter patch. It counts the slow path of each spinlock by address on the processor that waits, from just after the failed compare-and-exchange until it has the lock. The table is the sum of the differences of the processors' counts; the big lock is from `bkl/calls`, for openat and close, stat and access respectively. The big lock column gives holds, since that file counts every hold. Each of the other lock columns gives contended acquisitions followed by their total microseconds. Other activity of the guest may also contribute to a spinlock's counts. Each run reached MEASURE DONE and powered off.

| Volume | Call | Threads | Rach2 elapsed ms | Linux elapsed ms | Name cache waits/us | Mount table waits/us | Big lock holds/us |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| ext2 | open | 1 | 42.290 | 64.675 | 0/0 | 0/0 | 2/0 |
| ext2 | open | 4 | 153.990 | 77.740 | 383015/116195 | 91054/13717 | 2/0 |
| ext2 | stat | 1 | 32.147 | 36.841 | 0/0 | 0/0 | 20000/12 |
| ext2 | stat | 4 | 166.939 | 46.774 | 0/0 | 0/0 | 80000/454881 |
| ext2 | access | 1 | 29.874 | 30.319 | 0/0 | 0/0 | 0/0 |
| ext2 | access | 4 | 136.078 | 38.628 | 637325/230577 | 105240/15056 | 0/0 |
| tmpfs | open | 1 | 74.998 | 77.376 | 0/0 | 0/0 | 40002/74 |
| tmpfs | open | 4 | 444.976 | 88.564 | 3264/558 | 7109/1159 | 160002/1081813 |
| tmpfs | stat | 1 | 45.967 | 41.001 | 0/0 | 0/0 | 20000/75 |
| tmpfs | stat | 4 | 206.432 | 41.622 | 0/0 | 0/0 | 80000/523962 |
| tmpfs | access | 1 | 34.366 | 31.917 | 0/0 | 0/0 | 20000/23 |
| tmpfs | access | 4 | 215.565 | 37.728 | 11609/1130 | 228/1017 | 80000/570329 |

The next largest spinlock wait in four-thread ext2 open was `heap_lock`, 27,642 us from 122,966 waits. In four-thread ext2 access it was `seq_lock`, 267 us from 329 waits. The Linux kernel did not supply `/proc/lock_stat`. Its figures are elapsed times only. The scratch kernel's slow-path counters add work to a contended acquisition, and the measured times are single turns under a shared host's load.

The biggest waits on tmpfs are for the big lock. The type's own locking would have to change to admit its walks without the big lock, which is outside this study. On ext2, stat's wait exceeds either name-cache wait because musl issues the native stat call (4 on x86-64), which enters `do_stat64` with the big lock, whereas newfstatat can use `stat_at_unlocked`. For cached opens and access, the cache's one spinlock costs much more than the mount table's. It moves each entry to the newest end of its age list even when the same path is walked again.

## Change

The name cache now has 16 bucket locks. A hit checks its bucket and gains a node hold there. It marks the entry recent and counts hits on the running processor, so neither the age list nor the hit counter needs the global cache lock on a cached walk. A writer holds the cache lock and then its bucket's lock to add or remove an entry. The age list, reverse-name and directory lists, generation, pending puts and entry counts still belong to the cache lock. The cache limit remains 8192. On an insertion that needs room, up to 16 recently hit old entries get a second chance, bounding the scan even when names are being hit continuously. Until a writer gets the bucket lock, the entry holds its directory and its node. After the lookup drops that lock, the walk holds the node itself. Rename and unlink still forget their names before giving up their old nodes, and unmount drains the walkers before it forgets the mount's names. The mount table's fixed hash permits a read of one empty bucket without taking its lock. A reader of a nonempty bucket still takes the lock before reading any of its records. The walk's final sequence check covers the empty case as well, from before its root was taken through its answer, since making a mount active, moving one or unmounting one changes the sequence. `stat64` and `lstat64` use the existing cached walk of newfstatat, on both native kernels and i386 on x86-64, and keep their full walk under the big lock for what it cannot finish.

There is no change to `name.c`. A three-way merge of the code with `later/names-by-directory` at 6cd26fae14 reports no conflict. Both change the VFS Readme, at different lines.

## After the change

After the first change, the bucket locks took 40,548 us for the four-thread open, and the mount table took 48,347 us, against 13,717 us before. The four-thread stat's big lock took no wait, and the mount table took 82,295 us. This led to skipping an empty mount bucket. With that change too, the counted kernel gave the following. The bucket column sums the 16 locks. The remaining name-cache writer lock had no contended acquisitions in these rows.

| Volume | Call | Threads | Elapsed ms | Cache writer waits/us | Bucket waits/us | Mount table waits/us | Big lock holds/us |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| ext2 | open | 1 | 47.754 | 0/0 | 0/0 | 0/0 | 2/0 |
| ext2 | open | 4 | 227.566 | 0/0 | 133160/40992 | 29592/8658 | 2/0 |
| ext2 | stat | 1 | 34.385 | 0/0 | 0/0 | 0/0 | 0/0 |
| ext2 | stat | 4 | 83.000 | 0/0 | 58488/19028 | 38445/8641 | 0/0 |
| ext2 | access | 1 | 36.286 | 0/0 | 0/0 | 0/0 | 0/0 |
| ext2 | access | 4 | 131.746 | 0/0 | 115178/38169 | 36207/12146 | 0/0 |
| tmpfs | open | 1 | 80.031 | 0/0 | 0/0 | 0/0 | 40002/39 |
| tmpfs | open | 4 | 368.903 | 0/0 | 2978/352 | 5542/944 | 160002/851354 |
| tmpfs | stat | 1 | 64.866 | 0/0 | 0/0 | 0/0 | 20000/2003 |
| tmpfs | stat | 4 | 259.380 | 0/0 | 1588/150 | 100809/7644 | 80000/557937 |
| tmpfs | access | 1 | 55.292 | 0/0 | 0/0 | 0/0 | 20000/109 |
| tmpfs | access | 4 | 248.290 | 0/0 | 8995/1029 | 149/525 | 80000/507079 |

The heap lock is now the largest counted wait of an ext2 open: 103,775 us from 210,393 waits. The one name-cache lock's 116,195 us became 40,992 us across the buckets, and access's 230,577 us became 38,169 us. The mount-table wait fell to 8,658 us on open, and the big lock's wait on stat to zero. The counted turn's open took longer after the change. The host's variation and the counts' own overhead make a single turn unsuitable for judging the price of the change.

Three more pairs of boots ran the original and changed kernels in turn without the scratch counters or cycle accounting. Each figure is the median elapsed milliseconds of the three turns. The Linux figures are the medians of the three Linux boots, which ran interspersed with the counted turns. Each used a newly made overlay on the same root. The individual uncounted turns are in [turns.tsv](open-locks/turns.tsv).

| Volume | Call | Threads | Rach2 before | Rach2 after | Linux |
| --- | --- | ---: | ---: | ---: | ---: |
| ext2 | open | 1 | 51.0 | 48.1 | 72.713 |
| ext2 | open | 4 | 312.6 | 275.7 | 90.700 |
| ext2 | stat | 1 | 35.9 | 26.9 | 43.133 |
| ext2 | stat | 4 | 206.0 | 189.5 | 46.774 |
| ext2 | access | 1 | 35.0 | 31.8 | 36.528 |
| ext2 | access | 4 | 174.0 | 159.0 | 49.871 |
| tmpfs | open | 1 | 75.7 | 77.9 | 77.376 |
| tmpfs | open | 4 | 452.8 | 441.3 | 87.388 |
| tmpfs | stat | 1 | 45.7 | 58.1 | 43.934 |
| tmpfs | stat | 4 | 262.3 | 277.1 | 52.043 |
| tmpfs | access | 1 | 52.5 | 54.0 | 35.347 |
| tmpfs | access | 4 | 235.2 | 239.6 | 46.355 |

The three-pair median of four-thread ext2 open is 12% shorter, but its individual times vary enough that one pair goes the other way. The stat and access medians also fell on ext2. On tmpfs stat now attempts the cached walk, fails it and takes the big lock for the old walk; its median grew 27% alone and 6% with four threads. This is work still to weigh before a release. The performance of evictions across a large working set was also not measured. Neither the counted turns nor the elapsed turns show the performance of an application startup.

## Proof

Both kernels and both lock-order checker kernels linked on the Mac. [race.c](open-locks/race.c) makes one disposable ext2 root's file, names and mount points. Four readers open, read and stat a name while a writer renames it away and back, then unlinks it and publishes a replacement, then mounts another directory over its parent and detaches the mount. After the mount or detach returns the writer checks the byte of the current view. Finally a child makes its own mount namespace and alternates a bind and an ordinary unmount while the parent's readers check that they always see the original file. Each change runs 300 rounds. The symlink checks also cover stat, lstat and lstat with a trailing slash. The following are completed opens of the concurrent readers, whose answers all passed. The exact-base branch `later/open-locks` starts at 58310f9c65, and its kernel change is ad44040e76. The lock-checker runs used the same changed VFS sources on the task's branch at 7279e7dae6, which differs from that base in memory-management code.

| Kernel on WSL, four processors under KVM | Rename | Unlink | Mount and detach | Namespace | Lock reports |
| --- | ---: | ---: | ---: | ---: | --- |
| x86-64, exact-base branch | 430072 | 728498 | 40028 | 9465 | |
| i686, exact-base branch | 79294 | 168895 | 36144 | 2223 | |
| x86-64, lock checker | 88010 | 266347 | 74656 | 9691 | 0 |
| i686, lock checker | 72391 | 127783 | 17005 | 2398 | 0 |

Every guest printed RACE DONE and powered off. Both checkers remained on and reported zero reports not made. The normal kernels on the task's branch also passed the earlier form of the race before its namespace row was added. The runs were direct boots of the new programs and the hooks ran on the commits. The existing named suite cases for names, rename, mounts and namespaces were left for a release under the worker's instruction to run no suites or existing tests. No host test, review, LENOVO trial or install ran. Linux's lock statistics were unavailable on the reference kernel. The remaining waits for the heap, the tmpfs stat cost and the name cache's eviction performance are recorded for any decision on releasing this study.


## Second pass

Task 6863. On the earlier changed kernel at 5530dbe13d, a native stat that missed the cached walk entered `stat64_locked`, whose `vfs_resolve` tried the cache again before the full walk. A counting-only change ([walk-count.diff](open-locks/walk-count.diff)) to `resolve_path` called `walk_gate(WALK_GATE_UNLOCKED)` at its own cached attempt, in addition to the count already made by `resolve_unlocked`. The warmed single-thread stat of the ext2 file gave 101 cached attempts, 1 miss and 1 full walk for 100 calls and the open of the gate for its report. Tmpfs gave 201 attempts, 101 misses and 101 full walks. Each tmpfs stat tried the cache twice and always entered the full walk. Repeating the count with the repair gave 101 attempts, 101 misses and 101 full walks including the gate read. The change prepares an absolute path in the page holding the caller's text and saves the directory ending, as open does. When the cached walk misses, `VFS_WALK_FULL` takes the full walk at once. A relative path is joined again to the working directory under the big lock. The full resolver still checks the walk sequence and takes the lock of the mount it reaches.

After warming a regular ext2 path, an ordinary read-only open allocates an open description and its spare access-count record (`ofd_alloc`), a name record (`name_new`) and a copy of its original path (`ofd_record_path`). The path pages stay with the calling thread already. Ext2's regular-file open uses the handle in its node. The name record must outlive the open for rename and unlink, and the original path is used for bind mounts, deleted names and descriptor reopen. The change keeps one ended description together with its spare per processor, after the release of its resources and removal from the live list. A hit saves two allocations and two frees. The two objects are cleared again at allocation. A miss allocates both as before, and a release to a full slot frees both. No new heap mechanism or mutable live-object sharing is needed.

A counted pair on WSL used the volume-study kernel with the stat repair in both builds, and with `fd.c` from 5530dbe13d in the first. Both contained [count.diff](open-locks/count.diff) and [walk-count.diff](open-locks/walk-count.diff) and ran the same load. The table gives contended acquisitions and wait microseconds at `heap_lock`, summed across the processors, for 20,000 opens in each thread. The single-thread rows had no contended acquisitions either way.

| Volume | Threads | Waits before | Waits after | Wait us before | Wait us after | Elapsed ms before | Elapsed ms after |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| ext2 | 1 | 0 | 0 | 0 | 0 | 45.863 | 42.877 |
| ext2 | 4 | 171128 | 73622 | 62551 | 28149 | 189.947 | 244.553 |
| tmpfs | 1 | 0 | 0 | 0 | 0 | 73.781 | 68.543 |
| tmpfs | 4 | 82500 | 1513 | 13732 | 307 | 418.222 | 509.986 |

Heap waits fell by 57% on ext2 and 98% on tmpfs with four threads, though both four-thread counted turns took longer. The counts measure the affected lock directly. The counted elapsed times include the counter overhead and the host's variation. The uncounted turns below measure the price of the three changes together.

The open-lock changes and these two repairs apply separately onto `later/start-speed` at 0fd8793af7, in the order 60ffc22939, 5cf1c36273 and c4d9ed59a9. The resulting detached proof head is 78c0ee4047. Both kernels linked on the Mac. The x86-64 kernels at the start-speed base and the proof head ran [measure.c](open-locks/measure.c) in alternating order on WSL under KVM, four virtual processors and 2 GiB, from the same disposable ext2 disk with tmpfs mounted during the run. Each guest printed MEASURE DONE and powered off. The [individual turns](open-locks/followup-turns.tsv) give elapsed nanoseconds. The medians in milliseconds are below. The four-thread open includes close, as before.

| Volume | Call | Threads | Before | After |
| --- | --- | ---: | ---: | ---: |
| ext2 | open | 1 | 47.682 | 30.058 |
| ext2 | open | 4 | 307.184 | 120.965 |
| ext2 | stat | 1 | 22.216 | 20.280 |
| ext2 | stat | 4 | 157.434 | 149.995 |
| ext2 | access | 1 | 20.450 | 19.388 |
| ext2 | access | 4 | 190.219 | 184.029 |
| tmpfs | open | 1 | 47.356 | 46.754 |
| tmpfs | open | 4 | 372.829 | 342.580 |
| tmpfs | stat | 1 | 31.599 | 29.554 |
| tmpfs | stat | 4 | 222.924 | 196.859 |
| tmpfs | access | 1 | 34.857 | 32.991 |
| tmpfs | access | 4 | 199.323 | 195.012 |

The median tmpfs stat fell by 6.5% in one thread and 11.7% with four. The single-thread ext2 open fell by 37.0% and the four-thread open by 60.6%. All twelve medians fell. Individual turns vary under the shared host's load, particularly with four threads, and these are the costs of warmed paths rather than the cost of starting a program.

The earlier race program ran on the rebased kernels under KVM on WSL, from individual ext2 disk overlays, with four processors and 2 GiB. Both guests said RACE DONE and powered off. Their completed opens are below.

| Kernel | Rename | Unlink | Mount and detach | Namespace |
| --- | ---: | ---: | ---: | ---: |
| i686 | 52436 | 83003 | 24383 | 2594 |
| x86-64 | 121552 | 342280 | 73219 | 3518 |

The named cases at 78c0ee4047 passed on both architectures in QEMU TCG on the Mac. The run selected thirteen cases per architecture with `RACH2_CASES`, to cover the name cache, rename, mounts, namespaces, stat, access and description lifetime. The two ext2 names cases both reported 8800 warm names and zero directory reads.

* `machine.ext2.links`, `machine.ext2.names`, `machine.ext2.probe-mvtest`
* `guest.default.mountapimusl`, `guest.default.mountinfomusl`, `guest.default.mountpropmusl`, `guest.default.nsmusl`
* `guest.default.ofdprobe`, `guest.default.openat2probe`, `guest.default.pathcanon`, `guest.default.permmusl`, `guest.default.statmusl`, `guest.default.statxmusl`

The run ended with all four selected architecture and family groups passed, 26 cases in all. The proofs used no Lenovo trial or installed system and no complete suite. The counts and the benchmark judge ordinary cached file operations. They do not measure application startup or cache eviction under memory pressure.
