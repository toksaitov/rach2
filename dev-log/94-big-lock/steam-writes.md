# What Steam's start writes to the disk and waits for, beside Linux

[Issue #6917](https://github.com/toksaitov/rach2/issues/6917) asked why a start of Steam on the LENOVO is 0.6 to 0.8 s later with its home on the disk than with it in memory, and whether Linux would wait for as much. Read and counted on 23 December 2026 at 39723e030, the seventh system, beside Linux 6.18.67. Nothing of what is written, or when, was changed. The programs are in `steam-writes/`.

* **Linux would not wait for it.** From the same disk, up to the drawn window, ours makes 14,535 writes of 68 MiB and 328 flushes, Linux 111 writes of 0.45 MiB and 42 flushes. Both answer the same 36 `fdatasync`s on the volume, ours in 585 ms and Linux in 57.
* **The write-back thread is not the cause.** It wrote nothing before the window, on either kernel. All 68 MiB were written inside calls that waited for them.
* **Three rules of our ext2 make nearly all of it:** a removed name is written in the call (52 in 100 of the bytes), an `fdatasync` writes the whole device once any file was closed without a sync (32), and a bitmap is written before a freed inode or block is given out again (16).
* **The pause in which nothing runs is one `fdatasync` of 4 KiB.** Steam saves `registry.vdf`, and the call writes the container that `pressure-vessel` has just set up: 16.6 MiB, 3,064 writes, 149 flushes.
* **First proposal: let a closed file keep its list of blocks** (chapter 2). It ends that pause with a few lines, and it changes when the data of an unsynced file reaches the disk. So it needs a decision, like the journal of [writes.md](writes.md), which is the cure for the rest.

## The start

One recorded start on each kernel, one after the other from the same disk: a guest of 8 GiB and 4 processors, the disk in the host's memory, flushes free, drawing by software. Ours has the tracing of `trace.patch`. Linux mounts the volume as NixOS does, by the ext4 driver without a journal.

| Ours, by cause | Writes | MiB | ms in the writes | Flushes |
|---|---:|---:|---:|---:|
| `unlink`, the directory's block | 7,699 | 30.1 | 874 | 21 |
| `rmdir`, the same | 1,307 | 5.1 | 152 | 0 |
| a sync that writes the whole device, 9 of 36 | 3,250 | 21.5 | 388 | 175 |
| a bitmap before a freed number or block is used again: `symlink` | 1,693 | 9.3 | 185 | 20 |
| the same in `mkdir`, `create` and frees | 353 | 1.4 | 56 | 8 |
| `rename` | 122 | 0.5 | 95 | 44 |
| the other syncs, their own file | 111 | 0.4 | 62 | 60 |
| the write-back thread | 0 | 0 | 0 | 0 |
| **All** | **14,535** | **68.3** | **1,812** | **328** |
| **Linux, all** | **111** | **0.45** | | **42** |

* On Linux the 8,538 `unlink`s of the start wrote nothing. The write-back threads woke 6 times, every 5 s, and found nothing 30 s old. Up to 28 MiB stayed dirty in memory.
* The removals, the links and the directories are `pressure-vessel`'s, which sets up the container of Steam's runtime anew at each start.

**It is the LENOVO's start too.** The LENOVO wrote 140,368 sectors in its start and the guest 139,856. Its record names no caller, but the calls it counts by the second fit: 71,680 of the 75,016 sectors of the first two seconds are its 8,960 removals at 8 sectors each. In the fourth second it wrote 33,816 sectors, and the guest's longest `fdatasync` alone wrote 33,936. So I take that second for this call; that is a conclusion from the two sizes. The record's samples of sleeping processes fit too: of the three that waited for the disk in a file's call, two were in `fdatasync` and one in `unlinkat`.

| LENOVO, second | 1 | 2 | 3 | 4 | 5 | 6 | 7 | Sum |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| MiB written | 11.9 | 24.8 | 9.8 | 16.5 | 4.3 | 0.7 | 0.1 | 68.0 |
| some wait for the disk, ms | 115 | 226 | 54 | 173 | 7 | 36 | 9 | 620 |
| all wait for it, ms | 89 | 72 | 46 | 157 | 2 | 10 | 7 | 383 |
| mostly | removals | removals | bitmaps | the `fdatasync` | | | | |

With the home in memory both waits are nil and nothing is written. The 620 ms are the 0.6 to 0.8 s of the issue.

**Whose syncs.** The issue counted some 15 `fdatasync`s in the first five seconds by the number of the call, which 32-bit programs use for another one. By the trace there are 36 on the volume, the same on both kernels:

| Program | File | Calls | Ours, ms, all and longest | Linux |
|---|---|---:|---:|---:|
| `steam` | `~/.steam/registry.vdf`, by way of a new file, 13; `logs/bootstrap_log.txt`, 1 | 14 | 409.9, 343.4 | 11.4, 1.3 |
| the web helper's `ThreadPoolForeg` | below `config/htmlcache`: its preferences, a LevelDB log and an SQLite file | 20 | 165.5, 36.3 | 43.6, 10.9 |
| `steamsysinfo` | `logs/steamsysinfo.txt` | 1 | 7.1 | 1.0 |
| `CFileWriterThre` | `~/.steam/exportedsettings.json`, by way of a new file | 1 | 2.6 | 1.0 |

9 of ours wrote the whole device and took 473 of the 585 ms. Other syncs in the start are on a tmpfs, where they cost nothing, and the journal's on the system's own image, 1 on ours and 3 on Linux.

## The calls one by one

`syncs.c`, the same program on both kernels, one run each, 4 GiB, ext2 driver on both, the disk in memory and flushes free. Each step begins after a `sync` unless its name says otherwise. `e2fsck` found both volumes clean.

| Step | Calls | Ours: writes, sectors, flushes, ms | Linux |
|---|---:|---|---|
| 4 KiB over old bytes, `fdatasync` | 1 | 2, 16, 2, 1.29 | 2, 8, 1, 0.30 |
| the same, `fsync` | 1 | 2, 16, 2, 0.96 | 2, 8, 1, 0.58 |
| 4 KiB more at the end, `fdatasync` | 10 | 50, 400, 30, 15.8 | 40, 240, 10, 6.4 |
| a new file of 4 KiB, `fdatasync` | 1 | 6, 48, 3, 2.33 | 3, 16, 1, 0.19 |
| a new file of 4 KiB, `fsync` | 1 | 6, 48, 3, 3.05 | 3, 16, 1, 1.47 |
| a new file, `fsync`, `rename` over the old one | 1 | 9, 72, 4, 4.82 | 3, 16, 1, 0.24 |
| **a new file, `fdatasync`, beside 200 closed files of 12.5 MiB** | 1 | **409, 27,376, 5, 237** | 3, 16, 1, 0.38 |
| the same file again | 1 | 1, 8, 1, 0.36 | 2, 8, 1, 0.16 |
| then `sync` | 1 | 2, 16, 1, 0.48 | 408, 28,880, 0, 45.9 |
| **4 KiB over old bytes, `fdatasync`, beside 200 new closed files** | 1 | **409, 27,376, 5, 131** | 2, 8, 1, 0.18 |
| 4 KiB more, `fdatasync`, beside 8 MiB in a file still open | 1 | 5, 40, 2, 5.14 | 3, 16, 1, 0.27 |
| 4 KiB more, `fdatasync`, beside 1,000 new links | 1 | 16, 152, 5, 2.11 | 3, 16, 1, 0.44 |
| `link` | 1,000 | 0, 0, 0, 10.3 | 0, 0, 0, 14.3 |
| **`unlink`, the file has another name** | 1,000 | **1,000, 8,000, 0, 320** | 0, 0, 0, 2.8 |
| `mkdir` | 1,000 | 0, 0, 0, 29.7 | 0, 0, 0, 20.7 |
| **`rmdir`** | 1,000 | **1,000, 8,000, 0, 317** | 0, 0, 0, 12.0 |
| **`mkdir` right after them** | 100 | **82, 704, 5, 26.4** | 0, 0, 0, 2.4 |

Linux counts its flush as a write of no sectors too.

**What nobody asked for.** 65 MiB written in 5 s and closed, then 40 s of rest:

| | Begins at | Then |
|---|---:|---|
| ours, 4 GiB | 2.0 s, with 26 MiB written | 63.9 MiB by 5.0 s, the last 6.9 at 38.5 s |
| Linux | 31.0 s | 17.3 MiB at 31.0 s, 53.2 at 36.0 s |

## 1. A removed name is written in the call

**Ours.** `dir_commit` (`ext2_dir.c:1756`) with `DIR_NOW` writes the directory's block and waits, for each removal (2510, 2530, 2566). Only a name that the disk never had goes from memory alone.

**Why.** After a cut no name may stand for an inode that was already cleared or given to another file (cdab153f5, 13 November). 101166739 and 51ed84201 took the wait from new names and from names the disk never had.

**Linux.** ext2 writes the block in the call only for a directory with `dirsync` (`ext2_handle_dirsync`, `fs/ext2/dir.c:440`), and ext4 without a journal does the same (`fs/ext4/namei.c:3264`). Neither keeps an order here; `e2fsck` mends what a cut leaves.

**Our comment is out of date.** The comment of `dir_commit` and `ext2.Readme.md:231` say that Linux's `ext2_handle_dirsync` writes "with no test of `dirsync`" and name 6.12.115. 6.18.67 has the test in its first line. I did not look at 6.12.115. The rule rests on our own reason, and the text should say so with the next change there.

**Proposal: the journal of [writes.md](writes.md), chapter 1.** If the answer to it is no, `task/6897-old-names`, which keeps the removal in memory and writes each block once. Linux's way without either gives up the reason above and is not proposed.

* *When:* it changes. A removal reaches the disk with the next sync that needs it, or with the write-back.
* *Order:* with `task/6897-old-names` it stays, the name before the inode. With a journal the transaction takes its place.
* *Worth:* at most the first two seconds' 340 ms on the LENOVO.

**Not before chapter 2.** As long as an `fdatasync` writes the whole device, the removals kept back would go with the next one, and Steam would wait for them there.

## 2. An `fdatasync` writes the whole device after any file was closed unsynced

**Ours.** A file's node lists the blocks its `fsync` must write. At the last close the list counts as lost (`node_list_lost`, `ext2.c:318`; called at a close in `node_closed_store` and `node_unref_from`). The mark is one for the mount, `shared_lost`. The next sync of any file sees it (`node_wants_device`, `ext2_file.c:1555`) and writes everything (`bcache_sync`, 1637).

**Why.** Until 23 December the node left memory at the last close and the list with it. A later `fsync` of that file could no longer know its blocks, and the mark did not say which file it was, so the whole device was the safe answer (805cd5f67, 2b173c5ae and b39ab662d, 6 November). Since 5a7f91e76 the node stays with its name. That commit left the list in place and so had Linux's behaviour; e0be99716 took it back on the same day, so that an install which changed the walk of names did not also change what reaches the disk.

**Linux.** `generic_buffers_fsync` (`fs/buffer.c:646`) writes the pages of this file, the blocks on its list and its inode. The others wait for the write-back.

**Proposal: leave the list with the node at the last close.** Drop the two calls at a close and keep the one in `node_drop`, for a node that really leaves memory. The file's own `fsync` later finds its list.

* *When:* it changes. A file that was written, closed and never synced goes to the disk with the write-back, 30 to 35 s later, or past the threshold of chapter 6, and no longer with the next sync of another program. **A power cut can so lose more of what nobody synced, as on Linux.**
* *Order:* each rule between two blocks stays. While the list is there, `table_names` (`ext2.c:3165` and on) still keeps an inode behind its blocks. But between two files there is no rule: today an unsynced file is on the disk before a later file's `fsync` returns, and then it need not be.
* *Worth:* at most the fourth second's 173 ms on the LENOVO, 157 of them with nothing running. In the guest 473 ms of the syncs' 585. Other programs that save small files beside a copy or an unpacking gain the same.
* *Proof it needs:* the power cuts of the case `runtime`, and a file written, closed, opened again and synced, with a cut after it.

## 3. A bitmap is written before a freed number is used again

**Ours.** One image of a bitmap holds set bits or cleared ones, never both (`bit_turn`, `ext2_alloc.c:306`). After a removal the next `symlink` or `mkdir` in the group therefore writes the bitmap first, behind the inodes and pointers that the removals cleared (`ext2_inode_alloc`, 885; `bit_lock`, 336; for a block, 519).

**Why.** A set bit must be on the disk before the inode that uses it, a cleared one after the inode that gave it up (988716bcc, 14 November). `freed_take` spares the write only where the same number is taken back.

**Linux.** ext2 sets and clears in the same buffer and keeps no order; ext4 gives a freed block out only after the commit, if it has a journal.

**Proposal: none by itself.** A journal ends this rule. Without one, look first for a group whose bitmap has no cleared bits waiting, and write only if there is none.

* *When:* it would change. The bitmap and what it waits for go later.
* *Order:* it stays. What changes is where a new file lies, which can put a directory's files further apart.
* *Worth:* at most the third second's 54 ms.

## 4. A sync flushes for single blocks after its fourth round

**Ours.** A sync of the device writes all blocks that need no flush first, flushes once, and goes on with the next level (`sync_batches`, `bcache.c:4775`). After `SYNC_LEVELS`, 4 rounds (4688), it writes the rest one by one, each with the flushes it needs. In the long `fdatasync` 4 of the 149 flushes came from the rounds, 144 from single blocks after them, and one ended the call. A tree of new directories has more than four levels, since each name waits for its inode and for the names above it.

**Why.** Beside a steady writer the scans of the whole cache began again and again; 47fe4cbf1 (17 December) capped them.

**Linux.** One flush for each `fdatasync`, at its end. `sync` made none on its ext2.

**Proposal: count only rounds that wrote little against the cap,** so that a deep tree is written level by level and a steady writer still ends the scans.

* *When:* no change. The same blocks go in the same call.
* *Order:* each rule stays. Inside the call, blocks without a rule between them go in another sequence.
* *Worth:* unknown. The guest's flushes were free, and the LENOVO's flush was not measured. With chapter 2 only `sync`, an unmount and a shutdown would still meet it. A like repair for `unlink` ([unlink-cost.md](../92-apps/unlink-cost.md)) saved 373 flushes and cost 1.9 s of the processor, so the processor's time must be counted with it.

## 5. A sync waits for each write before it sends the next

**Ours.** `write_buffer_flags` (`bcache.c:2084`) and `write_run_met` (2773) send one request and sleep until it is answered. In the long `fdatasync` 2,942 of the 3,064 writes are of one block, 292 of its 343 ms. In the table above 409 writes take ours 237 ms and 408 take Linux 46.

**Why.** After each write the cache settles what it let go and what may follow, under one lock (`wb_lock`), with one staging buffer for all runs. I found no decision against more than one at a time.

**Linux.** It sends all pages of a file, then waits for them (`file_write_and_wait_range`, `fs/buffer.c:602`).

**Proposal: send the blocks of one level together and wait once, before the flush.** The block layer can start only reads without a waiter (`block_read_frames_async`), so it needs the same for writes.

* *When:* no change; the same call.
* *Order:* no rule changes. Between two flushes the disk may keep writes in any order already.
* *Worth:* all long syncs, copies to a stick and the write-back; for Steam's start little once chapter 2 is done. A journal's commit needs the same thing, so it is best built there.

## 6. The write-back begins at a tenth of the cache, not of the memory

**Ours.** The background threshold is a tenth, and the hard one a fifth, of what the buffer cache may hold (`dirty_limits`, `bcache.c:321`), which is an eighth of the memory and at most half the kernel heap's region, itself an eighth (`bcache_limit`, 254). By this the threshold is 26 MiB with 4 GiB, and that is where the program saw it. With the LENOVO's 16 GiB it is 102 MiB, more than a start of Steam writes. The age, 30 s, and the interval, 5 s, are Linux's.

**Why.** All dirty data lies in the buffer cache, whose buffers are pages of the kernel's heap. A tenth of the memory is more than the whole cache (870ae176f, 13 November).

**Linux.** A tenth of the free and file pages (`domain_dirty_limits`, `mm/page-writeback.c:355`).

**Proposal: leave it.** Steam's start does not reach it. A higher ratio changes *when* and not the *order*, and it takes clean buffers from the readers.

## 7. A single small sync makes more writes and flushes

**Ours.** A new file with its `fdatasync` is 6 writes and 3 flushes against 2 writes and 1 flush. Ours also writes the bitmap, the descriptor, the directory's block and what they wait for, and flushes between the data and the inode, and before the end (`node_write_out`, `ext2_file.c:1606`).

**Why.** After the call returns, a cut leaves the file with its name, and at no moment an inode that names a block without its data. Linux's ext2 promises neither.

**Proposal: keep it.** A journal makes it one commit. One block is needless: `sync` and the write-back leave the mark `dirty_meta` set, which only the file's own sync clears (`ext2_file.c:1618`), so the first `fdatasync` after them writes the inode's block for its times alone. That is the second write of the table's first row.

* *When:* clearing the mark would let the times of such a file go later. *Order:* no change. *Worth:* one write and one flush for each such sync, so it can wait for the next change there.

## In which order

| | Proposal | When | Order | LENOVO, at most |
|---|---|---|---|---:|
| 1st | chapter 2, the list stays at a close | changes | rules stay | 173 ms |
| 2nd | chapter 1, the journal, or `task/6897-old-names` | changes | a journal replaces the rules; the branch keeps them | 340 ms |
| with the journal | chapters 3 and 5 | 3 changes, 5 not | rules stay | 54 ms |
| only if long syncs are felt | chapter 4 | no change | rules stay | not known |
| no change | chapters 6 and 7 | | | |

The waits are the pressure figures of one start. They are bounds and not a forecast: what is not waited for in the call leaves the processors more to do at once. The start in memory, 0.6 to 0.8 s sooner, is the bound for all of them together.

## Not known

* One run each, so differences of a few milliseconds mean nothing. The times are of a disk in memory; only counts carry over to the LENOVO.
* The windows came after 14.1 s on ours and 6.7 s on Linux in the guest. That is with the tracing and drawing by software, and is no figure of the disk's share.
* On the LENOVO, Linux ran with its home below a tmpfs, so what its own disk waits would be there is not measured.
* What a flush costs on the LENOVO. The trace on the machine itself was not run.
* i686.

## Making it again

* `sh steam-writes/syncs.sh PROGRAM OUT KERNEL [MODULES]` runs `syncs.c`, a minute for each kernel; `timers-graphics/build.sh` builds it.
* `trace.patch` goes on 39723e030. It adds `wtrace` to debugfs, a record of each request and sync with the program and the functions that led to it, and holds the counts of [rename-wait](../92-apps/rename-wait.md).
* `steam-writes/start.sh` records one start in a guest of `../92-apps/rename-wait/guest.sh`. `requests.py` reads the record of ours and `lintrace.py` that of Linux. Only a test account's home was used. The script joins the two that made these records, one for each kernel, and was not run in this form.
* The LENOVO's figures are from the records of task 6858 of the same day, `out.41` (home on the disk) and `out.44` (in memory), which lie on the testing host.
