# What a file below an overlay costs beside Linux

Steam starts its programs in containers whose files lie on an overlay: the lower layers on the ext2 disk, the changes on a tmpfs. Before this work every call on such a file took the big lock and asked the layers anew. This page has the times of the calls on 24 December 2026, what was changed, what was checked and what is left. The code is on `later/overlay-join` 715e12591, over the closed twelfth system, 98295ec1a. A second loop has read it and repaired two faults. It came to the LENOVO with the thirteenth system, whose head 1a37af15f was tried there, and every system since has it. How it works is in [the overlay's Readme](../../rach2/sys/fs/overlay/Readme.md).

## Where the time went

* **Names.** The name cache kept none of an overlay's names, so a `stat` walked the whole path under the big lock and looked each name up in each layer. A name that is in no layer, as a program asks for when it searches for a library, cost the same each time.
* **Pages.** A read went past the file page cache, and a mapping copied each page of the lower file for itself. So each start of a program below an overlay read its pages again.
* **Listings.** Each call for entries read the directory from its start, and looked each name up in every layer above. The time grew with the square of the names.
* **One lock for each step.** With the names in memory, a `stat` by four processes still took 5,500 ns at times. Each call moved a count of the node's users from 0 to 1 and back under one lock of the whole mount, and so for each directory above it.

## What the changes gave

In a guest of x86-64 with 4 processors, on a busy host, ns for one call, the best of 15 rounds, one run, at 6b826dcea, before the reading. The changes go to a tmpfs. "Before" is the twelfth system without the branch.

| On an overlay | Before | After | After, no overlay | Linux 6.18 |
|---|---:|---:|---:|---:|
| `stat` | 5,038 | 939 | 888 | 2,136 |
| `stat`, four processes | 23,789 | 1,273 | 1,230 | 2,189 |
| `open` and `close` | 5,705 | 1,591 | 1,473 | 4,336 |
| `open` and `close`, four processes | 17,423 | 1,909 | 1,772 | 4,436 |
| `stat` of no file | 4,537 | 795 | 826 | 1,709 |
| `stat` of no file, four processes | 29,057 | 1,126 | 1,102 | 1,750 |
| read of 4096 bytes | 436 | 164 | 160 | 492 |
| private mapping, a page | 947 | 138 | 138 | 201 |
| private mapping, a page, four processes | 2,480 | 331 | 340 | 218 |
| start of a program | 91,160 | 42,958 | 41,968 | 121,858 |
| start of a program, four processes | 175,278 | 99,215 | 94,566 | 71,217 |
| list 64 names of each of two layers | 32,722 | 9,407 | 3,428 | 29,922 |
| list 2,000 names of each of two layers, a name | 41,200 | 88 | 25 | 261 |
| list 2,000 names that both layers have, a name | 22,810 | 146 | 26 | 451 |

**A call on an overlay costs what it costs without one,** to within a tenth, for names, reads, mappings and programs. On Linux a name costs half to three quarters more there, and a read a quarter more. A listing of a merged directory costs three to six times a plain one here and five to ten times on Linux. The two rows in which Linux is faster, four programs at once and four mappings at once, are as slow without an overlay, so their cause is not here.

With the changes on ext2 as well, `stat` takes 903 ns in place of 5,359, `open` and `close` 1,561 in place of 7,065, and a name of a long listing 62 in place of 12,115. Each of these calls took the big lock once or twice and none takes it now. The start of a program took it 22 times and takes it 4 times, as without an overlay.

At 715e12591, with the repairs of the reading and the closed twelfth, one run gave the same: `stat` 920 ns and 904 without an overlay, `open` and `close` 1,639 and 1,504, a page of a mapping 132 and 136. The start of a program took 41.9 to 45.4 us in twelve more runs, and it takes the big lock 3 times now, with an overlay or without, since the twelfth's `execve` takes it less.

## Steam on the LENOVO

Seconds until Steam is drawn, in a later start without the watcher, by the manager's trial of 1a37af15f, kernel `40fa9b2df15a`, on 24 December 2026 at 05:03 (UTC+6). The start is `run.sh unwatched steam` of `dev-log/92-apps/start-profile`.

| `/data` and `/home` | This system | The seventh | Linux |
|---|---:|---:|---:|
| below one overlay, its changes in a tmpfs | 7.21, 7.03 | 11.25, 11.48 | 7.28, 7.40 |
| no overlay, the home in memory | 7.13, 7.22 | 8.02 | |
| on the disk, as a user has it | 7.99, 8.09, 7.94 | | |

An overlay costs Steam nothing that two starts can show, and Steam starts below one as fast as on Linux. The first start in the tree took 9.31 s below the overlay and 7.43 with the home in memory. The other five programs started as on the twelfth system, no service failed, and the log was clean.

## Faults found on the way

Each was in the system before the branch, and each is repaired on it.

| Fault | How it showed | Commit |
|---|---|---|
| `rm -r` left names behind, since a listing passed over a name for each one removed meanwhile | the overlay's own check, with a small buffer | 761e35c15 |
| A listing left out a name that was copied up since it began | in 15 directories of 40; in none now | 405fe0a8a |
| A change of an extended attribute did not take the lock of the upper file | read in the code | d13ca4054 |
| A fault of a private mapping waited for the disk with interrupts off | read in the code | 86adf7966 |
| A listing of a tmpfs, with an overlay or without, took time with the square of its names: 1,846 ns a name for 2,000 names below an overlay | the cost of a listing whose changes go to a tmpfs | eb6f308b8 |

One fault came with the branch's first step, d13ca4054, and went with its second, c81f89e10: a write to an upper file was lost when the file was mapped for the first time beside it. With the moment held open it was lost 20 times of 20, and 0 of 20 since.

**Two faults came with the branch and were found by its second reader,** loop m. Both are in `nodes.c`, and neither the twelfth nor any system before it has them.

| Fault | Forced on 6b826dcea, x86-64 | With the repair | Commit |
|---|---|---|---|
| The end of an overlay could stop the machine. A node is freed a grace period after its last hold, and the callback that did it read the record of the overlay. Each processor has a list of callbacks of its own, and nothing orders one list after another, so the record could be freed first | a file closed on processor 3 right before the overlay ends on processor 0: a panic, a page fault in `node_free` | 3,000 overlays, no fault | a4e3f68a9 |
| `getcwd` in a directory of an overlay answered `ENOENT` while that directory was renamed, since for a moment it was out of its table | the moment held open by a short loop: 206,192 wrong answers of 6.2 million | 0 of 6.2 million | aed06c77d |

What follows from the first for every `call_rcu` in the kernel: a callback may read its own object and nothing that another callback frees.

## What was checked

Each once on 715e12591, the join with the closed twelfth, on x86-64, on i686 and on the kernel with the lock-order checker unless the line says otherwise:

* The overlay's own check, `check.c`, with its new parts, with the layers on tmpfs and on ext2: passes in all six guests.
* Mappings, reads and programs, and copies beside them, over four pairs of layers: 42 or 43 rows in each of 12 guests, no fault.
* Walks, listings, mappings, changes and mounts beside each other, with 128 MB of memory: 9 guests, no fault, no report of the checker.
* Listings and seeks with buffers of every size, and removals while a directory is listed: 8,909 rows in each of 6 guests, no fault.
* Overlays that end right after a close on another processor, 3,000 in each of 3 guests, and `getcwd` beside 200,000 renames of its directory: no fault, no wrong answer.
* The lost write with its moment held open, on x86-64: 0 of 20.
* **The disk gets the same writes in the same order** as from the closed twelfth: 351 writes and 349 flushes of the load `overlay-writes.c`, on x86-64. `e2fsck` finds nothing after it.
* The host tests `corefile`, `open`, `filemap`, `filecache`, `fd`, `devmap`, `pagecache`, `tmpfs` and `ext2` pass.

**Not checked:** `tests/run overlay`, whose two cases run the same `check.c`, and the power cuts of `ext2cut` on this join. `runtime` of ext2cut passed on 1a37af15f, 6,218 cuts.

## What is left as it is

* A read through a file that was opened before a copy-up gives the lower file. Linux gives the upper one. A mapping keeps the lower file on both.
* A change made in a layer behind a mounted overlay is not seen while the name is in memory. Linux calls the result of such a change undefined.
* The names of a merged directory are read again for each listing. Linux keeps the merged list until the directory changes.
* A removal with the changes on ext2 takes 2.0 to 2.4 ms, before the branch too, and 20 us on Linux. The time goes to the flushes that put the whiteout on the disk before the name is gone. They must stay.
* The changes of one overlay run one at a time under its namespace lock. They left the big lock with #6939 ([other-volumes.md](other-volumes.md)).

**What `redirect_dir=on` would need.** Today a directory that a lower layer has cannot be renamed: the call answers `EXDEV`, and the program copies the tree. Linux can write the old path into `trusted.overlay.redirect` of the moved directory. For that, a rename of a merged or lower directory would have to write the attribute before the move, each lookup below would have to read it and go on in the lower layers at the path it names, a copy-up would have to follow it, and an overlay mounted without the option would have to refuse such a tree or ignore the attribute as Linux does. No program that the project runs has asked for it.

**Tried and set aside:**

* mapping an upper file of ext2 by the file itself: the overlay's writes and syncs look for the mapped pages under the overlay's mount;
* letting the page cache know the overlay's nodes: a page of a lower file would then be in memory once for each overlay;
* a second description of the layer's file in the system's list: it would be counted and shown as an open file;
* reading an inode during a listing: it runs under the lock of the directory.

## The programs

In [`overlay/`](overlay). Each `.c` runs as process 1 of a guest and powers it off. The scripts run in `/tmp/6921` on the testing host, some with shorter names for the programs, which their first lines give.

* `overlay-cost.c`, started by `cost.sh`: the table above.
* `overlay-mappings.c` by `omap.sh`, `overlay-races.c` by `races.sh`, `overlay-listing.c` by `olist.sh`: the checks above. `check.sh` runs the overlay's own check.
* `overlay-end.c`, in a guest of 4 processors without a disk (`og.sh NAME KERNEL PROGRAM 60 ARCH none`): the two faults that the reading found.
* `overlay-write-race.c` by `orace.sh`: the lost write. `overlay-write-hold.py` puts the sleeps that hold its moment open into a throwaway checkout, and stops when the source's text has changed.
* `overlay-writes.c` by `ovwrites.sh`: each write that reaches the disk. `cutlog.py` reads the log of the writes and `cutsteps.py` puts each under the step that made it.
* `setup.sh` comes first: it makes `build/tmp/overlay` here and `/tmp/6921` on the testing host. `send.sh`, `kb.sh`, `put.sh` and `on.sh` then send a working tree there and build it, as `sh build/tmp/overlay/send.sh x64 i686 dep`. `prog.sh`, `og.sh` and `lxg.sh` build a program and start a guest on Rach2 or on Linux. `host.sh` and `hostone.sh` build and run host tests. `sizes.sh` judges the lengths of the changed functions.
