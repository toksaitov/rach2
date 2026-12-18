# A move between directories waits for the disk

[Issue #6513](https://github.com/toksaitov/rach2/issues/6513) asked why `machine.steam.start` ran out of time in the full run, in the step `update`. Steam unpacks its client's update in one directory and then moves some 13,800 files to their places with `rename`. On our ext2 each such move waits for about 3 flushes of the disk, and on the loaded testing host a flush took 45 ms. Steam did not hang, and Valve's servers were not slow.

## What was measured

The case ran alone on the testing host on 2026-12-18, in a KVM guest of 4 processors and 8 GiB, with other loops' work beside it. Times are from the start of the step `update`.

| | Disks as the full run had them | Flushes kept from the host |
| --- | --- | --- |
| Kernel | a later build of the branch, 23:40 of 2026-12-17 on the host's clock | 524fbbc73e, the full run's |
| Host's load | 55 to 58 | 47 to 57 |
| Written after about 2 min | 671 MB | 2,313 MB |
| Written after about 3 min | 2,275 MB | 3,000 MB |
| Written after about 13 min | 2,368 MB | the step had ended |
| Flushes of the data disk | 12,180 in the first 13 min | 90,088 in the whole step |
| Time in those flushes | 536 s | 3 s |
| The step `update` | stopped by hand after 14 min | 5 min 39 s, and the case passed |

The kernels differ. An earlier run of the full run's kernel on ordinary disks stood in the same place, with some 25 small writes a second, but was ended by a mistake of the measurement after 8 minutes.

A trace of Steam's calls on the ordinary disks showed no `fsync`. One thread called `rename`, from one directory to another, 447 times in 71 s, while the disk had some 1,400 flushes. After 10 minutes 3,872 of the files were in place, so all of them would take some 37 minutes. The case's gap allows 15 minutes without progress.

The case's last recorded pass, of 2026-12-16, took 620 s in all and had its longest gap, 518 s, in the same step.

## Why a move waits

`rename_file` (`rach2/sys/fs/ext2_dir.c`) keeps a file reachable at every stop. It raises the file's link count, adds the new name, removes the old name and lowers the count. The count must be on the medium before the new name, and the new name before the removal. `dir_remove_at` then writes the removal at once (`DIR_NOW`), which takes what it waits for with it, and the disk is flushed between one level and the next.

A rename inside one directory avoids this in the common case (`DIR_MOVE`). A move between two directories never does.

Linux's ext4 driver, with which Debian mounts ext2, leaves the blocks in memory for its journal or the later write-back, as the Readme of ext2 says. Debian was not measured here.

## What a user meets

A program that moves thousands of files between directories is as slow as the disk's flush: 13,800 moves at 3 flushes are 41,400 flushes. That is 41 s on a disk that flushes in 1 ms and half an hour on one that takes 45 ms. The Lenovo's disk was not measured. It is slowness only: the order keeps each file reachable.

## The repair, after the release

The removal should wait in the cache, ordered after the new name, as an added name does. Writing it with `DIR_ORDER` is not enough. The raised and the lowered count are in one block of the inode table, which would have to reach the disk both before the new name and after the removal. The repair has to settle that first, for example by a count that the cache holds back while a move is open. It changes the order of writes in a file system, so it was not made in the last days before a release.

Its proof is the power cuts of `ext2cut` with moves between directories among its loads, and the flushes that 1,000 such moves cost, before and after.

## Until then

The case keeps the flushes of its root and data disks from the host (`flush` false in `tests/cases/machine.steam.json`), since it judges Steam and not the disk. It can have them back after the repair.

## The repair

Task #6571 made it for milestone 92. A rename of a file to a free name whose old name is not in the new name's block, which a move between directories always is, now leaves the removal of the old name in the cache, ordered after the new name, on a mount that writes back. The file's count stays one above its names on the disk until the medium has the removal (`n->moved`, `inode_encode`), so its table block waits for nothing, and the lowered count is stored once the removal is on the medium, with no order (`ext2_moved_settle`). A stop in between leaves a count above the names, which the check and e2fsck set.

The name cache lets a moved file's node go as the call ends, and its last put would have written the removal and flushed at once. The first build did that, and 60 moves still took 177 flushes. So the mount holds each moved node on a list (`em->moved`) until the flusher finds the removal on the medium (`ext2_moved_old`); the node's last put then stores the lowered count with no write. A sync, an unmount, a remount and the next change of the file's names write what the medium lacks, flush, and store the lowered count. A move over an existing file still writes at once, as before.

`ext2cut` has two new cases, `places` and `places-flusher`: 600 synced files, each moved by rename from one directory into one of 40 made and synced before, with no sync between, the second with the flusher waking every 50 ms so that held files are let go while the moves go on. Both are cut at the flushes and after each write.

| Run, in QEMU under WSL | Kernel | Moves | Flushes during the moves | Cuts, all clean |
| --- | --- | --- | --- | --- |
| `places`, 60 files | before | 60 | 172 | not run, the count failed first |
| `places`, 1,000 files | before | 1,000 | 2,938 | not run, the count failed first |
| `places`, 60 files | after | 60 | 0 | 280 |
| `places` | after | 600 | 0 | 921 |
| `places`, i686 | after | 600 | 0 | 916 |
| `places`, 1,000 files | after | 1,000 | 2 | 1,272 |
| `places-flusher` | after | 600 | 8 | 934 |
| `moves`, its mix of renames, links and unlinks | before | 180 | 1,042 | 6,384 |
| `moves` | after | 180 | 848 | 5,220 |
| `ops-moves` | after | 130 | 1,249 | 8,826 |

The committed build passed again: `places` with no flush during the moves on x86-64 and on i686 (915 and 931 cuts), `places-flusher` with 7 (935 cuts), `ops-moves` (8,891 cuts) and `moves` (5,220 cuts).

The log of a second `places-flusher` run, kept for the purpose, showed 548 raised counts written during the moves and 6 of them lowered again before the last move, which only the flusher's release does in that load. A move between directories so costs a few thousandths of a flush where it cost about three, and the flushes that are left come from the write-back's turns, not from the moves. The `moves` case, whose moves are mostly links, unlinks and renames of directories that the repair leaves as they were, also takes fewer.

The Steam case still keeps the flushes of its disks from the host (`tests/cases/machine.steam.json`). Whether Steam's update moves to free names, which the repair covers, or over files already there, which still write at once, was not traced; a run of the case with the flushes given back settles it.
