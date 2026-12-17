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
