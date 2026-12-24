# What Steam's start writes to the disk and waits for, beside Linux

[Issue #6917](https://github.com/toksaitov/rach2/issues/6917) asked why a start of Steam on the LENOVO is 0.6 to 0.8 s later with its home on the disk than with it in memory, and whether Linux would wait for as much. Read and counted on 23 December 2026 at 39723e030, the seventh system, beside Linux 6.18.67. Nothing of what is written, or when, was changed. The programs are in `steam-writes/`.

* **Linux would not wait for it.** From the same disk, up to the drawn window, ours makes 14,535 writes of 68 MiB and 328 flushes, Linux 111 writes of 0.45 MiB and 42 flushes. Both answer the same 36 `fdatasync`s on the volume, ours in 585 ms and Linux in 57.
  Both counts end at the window. [steam-blocks.md](steam-blocks.md) follows them to a minute after a `sync`: 80 MiB on ours, 16 on Linux, and 25 on an ext4 with its journal.
* **The write-back thread is not the cause.** It wrote nothing before the window, on either kernel. All 68 MiB were written inside calls that waited for them.
* **Three rules of our ext2 make nearly all of it:** a removed name is written in the call (52 in 100 of the bytes), an `fdatasync` writes the whole device once any file was closed without a sync (32), and a bitmap is written before a freed inode or block is given out again (16).
* **The pause in which nothing runs is one `fdatasync` of 4 KiB.** Steam saves `registry.vdf`, and the call writes the container that `pressure-vessel` has just set up: 16.6 MiB, 3,064 writes, 149 flushes.
* **First proposal: let a closed file keep its list of blocks** (chapter 2). It ends that pause with a few lines, and it changes when the data of an unsynced file reaches the disk. So it needs a decision, like the journal of [writes.md](writes.md), which is the cure for the rest. It is built since, on `later/sync-own-file` and in no version: [what came of it](#built-on-latersync-own-file).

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

### Built on `later/removals-alone`

33e5507c0 over the thirteenth system, 24 December. It is in `later/fourteenth` with two repairs of `later/removals-alone-read`, 46d3dbf83. It is the way of `task/6897-old-names`, by the loop that wrote that, without chapter 2's branch. The removal of a name waits in memory, and the inode's lower count or its free waits behind it (`removal_keep`). An `fsync`, a free that takes no order, a new name in the same block or the write-back puts it on the disk.

**The start of Steam,** once each, the disk in memory:

| | Thirteenth | The removals alone | With chapter 2's branch |
|---|---:|---:|---:|
| writes | 14,581 | 6,562 | 6,500 |
| MiB written | 68.5 | 37.2 | 36.8 |
| flushes | 369 | 367 | 359 |
| ms in the 46 syncs | 85 | 127 | 135 and 219 |
| the longest, ms | 17 | 17 | 26 and 35 |

* So the fear above, that the removals would go with the next `fdatasync` and Steam would wait for them there, has not come true: a sync writes each directory's block once for all its removals.
* **A power cut can bring a removed file or an empty directory back,** whole, for up to 35 s, until any program syncs. On Linux's ext4 it can for some 5 s. Nothing else changes beside today.
* **Checked, once each:** 16 cases of `ext2cut` pass, 99,720 cuts. `packs` fails, at least 24 of 3,680, as without the branch. 20 cuts of `gitlike.c`, all whole. The host tests `ext2`, `bcache` and `ext2_reserve`. The lock checker's kernel under `names-mix`, `locks` and `runtime`. The case `again` ran without its mount after every cut.
* **The reader found two faults,** repaired on `later/removals-alone-read` 46d3dbf83, which is the branch to take. An `fsync` that ended beside a removal on another processor forgot that one, and the next `fsync` left its name on the disk. And a removal in a second block of a directory wrote the first again, with names given there meanwhile ahead of older ones. A row of the host test forces each. `runtime`, `commits`, `again`, `saves-copy`, `moves`, `tree` and `names-mix` pass on it. `later/sync-set` has both faults still.
* **Not checked:** the LENOVO, and i686 beyond the link.

A listing beside a kept removal shows the directory as the call left it, since the removal changes the cached block under the directory's lock and only its write waits. `listrace.c` judges it: two programs list a directory while two others make and remove its files, one syncs and one changes sizes and modes by path. On the fourteenth joined with `later/file-attributes`, whose calls change sizes and modes without the big lock, 47 million names were judged beside 3,800 removals: none was missed, seen after its removal or seen twice. With a fault planted by the word `early` it sees 157,123.

## 2. An `fdatasync` writes the whole device after any file was closed unsynced

**Ours.** A file's node lists the blocks its `fsync` must write. At the last close the list counts as lost (`node_list_lost`, `ext2.c:318`; called at a close in `node_closed_store` and `node_unref_from`). The mark is one for the mount, `shared_lost`. The next sync of any file sees it (`node_wants_device`, `ext2_file.c:1555`) and writes everything (`bcache_sync`, 1637).

**Why.** Until 23 December the node left memory at the last close and the list with it. A later `fsync` of that file could no longer know its blocks, and the mark did not say which file it was, so the whole device was the safe answer (805cd5f67, 2b173c5ae and b39ab662d, 6 November). Since 5a7f91e76 the node stays with its name. That commit left the list in place and so had Linux's behaviour; e0be99716 took it back on the same day, so that an install which changed the walk of names did not also change what reaches the disk.

**Linux.** `generic_buffers_fsync` (`fs/buffer.c:646`) writes the pages of this file, the blocks on its list and its inode. The others wait for the write-back.

**Proposal: leave the list with the node at the last close.** Drop the two calls at a close and keep the one in `node_drop`, for a node that really leaves memory. The file's own `fsync` later finds its list.

* *When:* it changes. A file that was written, closed and never synced goes to the disk with the write-back, 30 to 35 s later, or past the threshold of chapter 6, and no longer with the next sync of another program. **A power cut can so lose more of what nobody synced, as on Linux.**
* *Order:* each rule between two blocks stays. While the list is there, `table_names` (`ext2.c:3165` and on) still keeps an inode behind its blocks. But between two files there is no rule: today an unsynced file is on the disk before a later file's `fsync` returns, and then it need not be.
* *Worth:* at most the fourth second's 173 ms on the LENOVO, 157 of them with nothing running. In the guest 473 ms of the syncs' 585. Other programs that save small files beside a copy or an unpacking gain the same.
* *Proof it needs:* the power cuts of the case `runtime`, and a file written, closed, opened again and synced, with a cut after it.

### Built on `later/sync-own-file`

[Issue #6926](https://github.com/toksaitov/rach2/issues/6926), 24 December, over 220d4bf83, with the power cuts of `later/cuts-in-memory`. It is in no version, since a file that is safe today could be lost by it. `later/sync-set` 6063e3b7f joins it with chapter 1's removals, over the repair of the rename; the removals alone are on [`later/removals-alone`](#built-on-laterremovals-alone). There are two steps: b15f4dbc8, the sync of a file writes that file only, and de5cc2618, the sync of a directory writes that directory only.

**What the proposal above lacked:**

* **The names of new directories.** The write of the whole device had also put the directories above the file on the disk. Without it, a file synced alone in a directory just made has no path after a cut: 81 of 4,379 cuts lost such a file. So a sync now writes those names too (`ext2_path_sync`), as Linux's ext4 driver does without a journal (`ext4_sync_parent`, `fs/ext4/fsync.c:46`).
* **Files that leave memory.** In one start of Steam 39 files left it with a list, pushed out of the name cache or with one of their names removed, and one lost list makes the next sync write everything. The mount now keeps the lists of up to 512 of them (`em->left`). Past that number the whole device is written, as today. Linux keeps such an inode in memory.
* **The sync of a directory.** It wrote the whole device by itself. With the first step alone it took over what the files' syncs no longer wrote, and Steam's start gained nothing.
* **Files that grow in the block they have.** Such a write takes no new block, so nothing was listed, and the new size could go before the new bytes: a log that was closed and never synced read as zeros at its end after a cut, on every try. Until now the lost list of each close hid it. The write now lists the block (`node_list_grown`, 17ef1c0e2).
* **A fault that is in the system today:** a file with a second name whose node left memory after its last store had its list dropped as if it were written. The branch keeps it. I found it by reading.

**The calls,** by the same program, one run each, side by side with other work on the host, so the milliseconds are rough. Each cell has writes, sectors, flushes, ms.

| Step | Before | First step | Both | Linux |
|---|---|---|---|---|
| a new file, `fdatasync`, beside 200 closed files | 409, 27,376, 5, 281 | 11, 304, 5, 5 | 11, 304, 5, 13 | 3, 16, 1, 1.5 |
| then `sync` | 2, 16, 1, 0.7 | 402, 27,088, 5, 194 | 402, 27,088, 5, 230 | 408, 28,880, 0, 50 |
| 4 KiB over old bytes, `fdatasync`, beside 200 new closed files | 409, 27,376, 5, 340 | 1, 8, 1, 1 | 1, 8, 1, 3 | 2, 8, 1, 0.3 |
| one of those 200 opened again, `fsync` | 0, 0, 0, 0.1 | 434, 27,368, 7, 160 | 434, 27,368, 7, 231 | 3, 144, 1, 0.4 |
| a new file in three new directories, `fdatasync` | 13, 136, 4, 12 | 16, 136, 4, 10 | 16, 136, 4, 4 | 3, 16, 1, 0.3 |
| a directory with a new file, `fsync`, beside 200 closed files | 410, 27,376, 5, 251 | 410, 27,376, 5, 176 | 10, 80, 6, 8 | 3, 16, 1, 6 |
| a new file in a new directory named beside the one of the 200 | 8, 80, 4, 2 | 10, 80, 5, 12 | 42, 2,128, 6, 24 | 3, 16, 1, 0.4 |
| 4 KiB more, `fdatasync`, beside 1,000 new links | 16, 152, 5, 18 | 5, 40, 2, 6 | 5, 40, 2, 3 | 3, 16, 1, 0.5 |

* The other steps write what they wrote before.
* **What stays dearer than Linux:** no name goes to the disk before its inode, and no inode before its blocks. So a sync takes along the new files whose names or inodes share a block with its own. That is the fourth row, where all 200 names are in one block.

**Steam's start,** recorded as above:

| | Before | Both steps | Linux |
|---|---:|---:|---:|
| syncs, some of them on a tmpfs | 46 | 41 | |
| of them write the whole device | 24 | 0 | 0 |
| writes in the syncs | 3,429 | 184 | |
| MiB in the syncs | 21.7 | 0.7 | |
| flushes in the syncs | 260 | 89 | |
| ms in the syncs | 2,474 | 495 | 57 |
| the longest, ms | 1,480 | 157 | 10.9 |
| all writes to the window | 14,758 | 15,174 | 111 |
| MiB of them | 69.2 | 66.8 | 0.45 |

* The two starts of ours were recorded one after the other while other tests loaded the host, so their milliseconds compare with each other and not with Linux's, which are the study's. On the quiet host of the study the syncs took 585 ms before.
* In an earlier pair the syncs made 3,413 writes before and 209 after, of 21.6 and 4.8 MiB. 4 of the 4.8 were one new file of 4 MiB whose inode lies in the same block as the inode of a synced file.
* **Since the twelfth system little of this is left to gain.** That one, and the thirteenth after it, write new files out before a removal, so a sync finds less. The same 46 syncs, by the same guest with its disk in memory: 1,675 ms on the tenth system, 145 on the twelfth, 85 on the thirteenth, 135 and 219 with this branch joined.
* What it still gives: a file saved right behind a copy of 200 MiB, on a disk of 500 MB/s, takes 3 ms. On the twelfth system it takes 20, on the thirteenth 91 and 101, on Linux's ext4 1.2.
* **All writes stay nearly as many,** since most are removals and bitmaps (chapters 1 and 3). The write-back thread makes the others later, when nobody waits in a sync. It writes all that is dirty once anything on the volume is noted as 30 s old, so it can also come sooner than 30 s.

**What a power cut loses,** beside today and Linux:

| | Today | With both steps | Linux |
|---|---|---|---|
| a file that a program synced | nothing, its path neither | the same | the same with the ext4 driver; its ext2 driver writes no path |
| a file written and closed, never synced | until the next sync of any program on the volume, 35 s at most | 35 s at most, whoever syncs | the same, 35 s |
| a file put over an old one by `rename`, not synced | nothing: the new one is there at the return | the same | the old one may be back, up to 35 s |
| a removed name | nothing: it is gone at the return | the same | it may be back, up to 35 s |

* 65 MiB written in 5 s and closed: ours wrote the last of them 31 to 34 s after the last write, Linux 27 and 32 s after. More than a tenth of the cache in new data, 102 MiB on the LENOVO, goes sooner, as today. So does everything at a `sync`, a `syncfs`, an unmount or a shutdown.
* A file that a cut loses is not there, is empty or ends early. It never holds another file's bytes.
* **Programs that sync nothing,** by `strace` on Ubuntu: `cp`, `mv` to another disk, `tar`, `rsync`, `gcc`, `sed -i`, `gio copy`, `git add` and `git commit`. BusyBox's `cp`, `tar`, `vi` and `wget` have no such call.
* **Programs that sync what they save:** Steam, the Chromium in it, SQLite, `vim`, GLib's `g_file_set_contents` over an old file, and `git clone` for its pack.
* **Nix** syncs its database and not its files. Today the database's sync carries them. Our profile has set `fsync-store-paths` since a cut once left a path recorded valid without its last directories, so each file and directory is synced before. Nix cannot sync a symbolic link; the sync of its directory writes it, with a long target too, which the case `ops` cuts.

**The gap of `git commit`, which is in the system today.** `rename` over an old file writes the new name at once, but the files made just before it wait. `git commit` does just that: the branch file is replaced, and the commit it names is a new file. `gitlike.c` makes the calls of one commit, and `gitcut.sh` ends the guest behind it. Linux is 6.18.67 with its default options, and `e2fsck` played ext4's journal back first:

| The disk after a cut | At once | Ten seconds later | At once, but behind another program's `fdatasync` |
|---|---|---|---|
| before, and the ninth system | **the branch names a commit that is not there** | the same | the new commit, whole |
| both steps alone | **the branch names a commit that is not there** | the same | the same |
| the repair below, and the set | the new commit, whole | the same | the same |
| Linux's ext4 | the old commit, whole | **the branch names the new commit, whose files are there but empty** | the old commit, whole |
| Linux's ext2 | the old commit, whole | the same | the same |

* Linux's ext4 is safe for the first seconds alone. Its journal writes names and inodes every 5 seconds, and a new file gets its blocks at the write-back, some 30 seconds after the write. Only a file renamed over another one has its bytes started at the rename.
* So this branch alone makes the gap longer, since the next sync of any program closed it until now. It is not to be taken without a repair of the rename.
* **The repair,** `later/rename-unsynced` 071940eec, is in the tenth system: a rename over a file first writes all that is older, of whatever file, unless a sync has covered the renamed file's bytes. git syncs nothing, so its branch waits. An editor syncs its file, so its save does not wait for a large copy beside it. A program that syncs only its last file and not the others is left as it was.
* **A branch in `packed-refs`,** as `git gc` leaves it, is renamed to a free name by the next commit. That name waits in the cache with the rest, so the gap is only inside a write-out that puts the name before the commit's files. With `git pack-refs --all` before each commit the case below fails on the ninth system, at least 68 of 2,708 cuts, with the repair, at least 15 of 3,094, and on the set, at least 9 of 2,958.
* **The twelfth system** adds to it: before a file's last name goes, the names and the bytes that only new files have are put on the disk (`names_commit`), and the thirteenth takes in the files closed since. So `cp` and `rm`, and a branch that `git gc` has packed, are whole after a cut behind the calls. A cut while the disk is written still finds a commit's name ahead of its files, at least 24 of 3,680 with real git and packed branches (`packs`, a case on this branch alone). That one is open.
* `mv` from one disk to another has the same shape, and is [repaired on a branch of its own](#a-file-moved-to-another-volume).

**Checked, each once:**

* Both kernels link.
* A new case of `ext2cut`, `closed`: files written, closed, opened again and synced, in new directories, under new names, after their nodes left memory, directories synced alone, and logs that grow beside them. 7,738 cuts pass. Each part was taken out once, and the case then fails: without the path 81 of 4,379 cuts, without the lists at least 8 of 4,387, without the directory's path 15 of 6,111, and without the listed block of a growing file at least 140 of 7,738.
* A second new case, `commits`: the host's git makes twelve commits in the guest, followed by nothing, by another program's `fdatasync`, by a `sync` or by the write-back, and `git fsck` and `git log` judge every cut. It fails on the ninth system, at least 56 of 2,421 cuts, and on this branch alone, at least 60 of 2,261. It fails also when the replaced name waits for its own file alone, at least 51 of 2,048. With the repair it passes, 2,725 cuts.
* **Linux in the same way:** the same git and the same commits, a stop after every write, `e2fsck -fy`, then the same two questions. ext4 leaves a commit of empty files in 79 of 200 cuts (66 of 180 in a second run), and with a packed branch an empty branch in 75 of 198. ext2 has mostly lost the branch, 273 of 356. Ours are harder cuts, since they lose writes behind the last flush too.
* The other cases of `ext2cut`: `tree`, `mix`, `names`, `names-mix`, `moves`, `locks`, `mount`, both of `rename`, `places`, `places-flusher`, `runtime`, `saves` and `renames` pass on the two steps before 17ef1c0e2; `sizes`, the four of `ops`, `saves-copy`, `renames-beside` and `truncs`, 19,254 cuts, on it.
* The host test `ext2` passes whole. One of its rows asked that a sync write everything once a file with a list had left memory, and now asks that it does not.
* `e2fsck` found the volumes of `syncs.c` clean.
* **The set,** `later/sync-set` 6063e3b7f: `commits`, `runtime`, `closed`, `saves`, `places`, `tree`, `names`, `names-mix`, `moves`, `renames` and `ops` pass, 78,635 cuts. `packs` fails, at least 27 of 3,643. The host tests `ext2`, `bcache` and `ext2_reserve` pass. The lock checker's kernel reports nothing under `names-mix` and `locks`.
* **A fault of the set alone, found by a cut and repaired** (244683276): a removal kept back wrote its block later and took a newer name in the same block along, a branch ahead of its commit. A new name now waits until the removals of its block are written. A row of the host test forces it.

**Not checked:** the case `closed` with each write lost in turn, and the LENOVO, so what it saves there is still the bound above.

### A file moved to another volume

`mv` to another volume is a copy and a removal. Each volume writes when it likes, so a cut could find neither. `later/move-between-volumes` 8d33c96b4, over the thirteenth system, has the removal of a file with bytes wait until the other volumes have written what programs of the same session put there (`vfs_given_write`). It is for a later version and needs no decision, since it only makes a removal wait. The guest was stopped hard, by `gitcut.sh` and `movecut.sh`:

| | Thirteenth | With the repair | Linux's ext4 |
|---|---|---|---|
| between two ext2 volumes: at once, 10 s later, behind another program's sync | lost | whole | lost from some 5 to 30 s after |
| from a FAT32 or an exFAT stick to the disk | lost | whole | not run |
| from the disk to such a stick | whole | whole | not run |
| 4,000 files, while an unmount of the target is tried and refused all the time | 936 lost | 0 lost | not run |
| 24 MiB, while the target's unmount writes them to a slow disk | lost | whole, the removal waits 1.06 s | not run |

* The longest of the 4,000 removals took 23 ms. The move of a large file to a slow stick now ends when the stick has it.
* **Left open:** the removal of an empty directory, a rename over a file, a removal through an overlay, a copy by one session removed by another, and a KRFFS volume as the target.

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

## 8. A block passes to who waits for it

While one program changed sizes without a pause, some 100,000 times a second or more, a `creat`, `sync` or `fsync` on the same volume waited for seconds, on the thirteenth and on `later/next` d6d403622. It had two causes in the cache.

* A wait looked for a moment in which nobody held the block, and the other program had it again first. `bcache_wait_unheld`, `sync_batches` and every get did so.
* A write-out never came to the end of what its block waits for. A block bitmap waits for a table block, and the table block for the data its inodes name. The program changed the table block and the data as fast as they were written. With the first cause repaired alone, one sync of block 17, the bitmap a file's first block is taken in, wrote 68,492 blocks in 9.2 s and waited for nobody.

Since then a caller that has waited has a turn: whoever comes to take the block after it waits behind it. A write-out has its turn also at the blocks on its way that wait for others, once eight blocks dirtied since it began were on that way. What is written and in which order is decided as before. The order of the wait beside the locks held at each place that takes a block is in [vfs.Readme.md](../../rach2/sys/fs/vfs.Readme.md).

`turns.c` has two programs make and remove files, one call `sync`, one `fsync` and one change sizes and modes, for 25 s on a disk in memory in a guest of four processors. The longest of three runs without the change and of six with it, 24 December:

| Call | Without | With |
|---|---|---|
| `creat`, with a write of 100 bytes and the `close` | 25.0 s, not ended | 0.035 s |
| `sync` | 25.0 s, not ended | 0.93 s |
| `fsync` | 0.19 s | 0.10 s |

* The 0.93 s are of a run beside the guest without the change, which kept the processors busy. In the other five the longest `sync` took 0.23 to 0.31 s. `creat` was measured with its write in two runs without the change and three with it.
* In `listrace.c` the longest `fsync` was 9.6 s without the change and 0.1 s with it, and the longest `sync` 2.9 s and 0.2 s.
* A `sync` there writes some 600 blocks twice over, beside two removals that each write the device, so 0.2 to 0.3 s is its work.
* The program that changes sizes makes 60,000 to 80,000 changes a second beside the four, where it made 270,000 to 330,000: it now waits for the write-outs too. Alone it is as fast as before, 426,000. Four of them on the same files make 850,000 to 900,000 against 900,000 to 950,000, and as many as before on a busy host.
* The part `runtime` of ext2cut passes, with 1,313 writes and 811 flushes against 1,308 and 802, and the volumes check clean.
* `tests/host/bcache_lock_hosttest.c` has a rival that takes a block again at once, or changes a block's way at each write. It is stopped after 1,000 takes, which the old code needs in each of the five rows; the new one ends them after 1 to 10.

A removal of a file's last name still waits for a write of the device, 0.2 s and more here, since the names and the files closed before it go first (chapter 1).

## In which order

| | Proposal | When | Order | LENOVO, at most |
|---|---|---|---|---:|
| 1st | chapter 2, the list stays at a close; built, and since the twelfth system worth little | changes | rules stay | 173 ms |
| 2nd | chapter 1, the journal, or `task/6897-old-names`; the second is built and can go alone | changes | a journal replaces the rules; the branch keeps them | 340 ms |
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

* `sh steam-writes/syncs.sh PROGRAM OUT KERNEL [MODULES]` runs `syncs.c`, a minute for each kernel; `timers-graphics/build.sh` builds it. The steps on files opened again, on new directories and on the sync of a directory came with chapter 2's branch and are in its table alone.
* `sh steam-writes/gitcut.sh PROGRAM KERNEL WORDS [MODULES]` ends a guest behind the calls of `gitlike.c`, a commit, a copy or a move, at once or ten seconds later, and prints what its disks hold; `FS=ext4` takes Linux to ext4, and `TWO=vfat` or `TWO=exfat` makes the second disk a stick's.
* `sh steam-writes/movecut.sh PROGRAM KERNEL WORD [SECONDS]` ends a guest behind the 4,000 moves of `movevol.c`, beside unmounts of their target.
* `sh steam-writes/listrace.sh PROGRAM KERNEL [WORDS]` runs `listrace.c` as init, a quarter of a minute, and checks the volume.
* `sh steam-writes/turns.sh PROGRAM KERNEL [WORDS]` runs `turns.c` as init, half a minute, and checks the volume.
* `python3 steam-writes/lxcut.py ext4|ext2 [packed]` runs the commits of ext2cut with a real git on Linux, `gitload.c`, and judges the disk after every write, half a minute.
* `trace.patch` goes on 39723e030. It adds `wtrace` to debugfs, a record of each request and sync with the program and the functions that led to it, and holds the counts of [rename-wait](../92-apps/rename-wait.md).
* `steam-writes/start.sh` records one start in a guest of `../92-apps/rename-wait/guest.sh`. `requests.py` reads the record of ours and `lintrace.py` that of Linux. Only a test account's home was used. The script joins the two that made these records, one for each kernel, and was not run in this form.
* The LENOVO's figures are from the records of task 6858 of the same day, `out.41` (home on the disk) and `out.44` (in memory), which lie on the testing host.
