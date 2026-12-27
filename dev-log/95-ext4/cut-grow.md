# A grow that was cut

`growroot` changes the partition's entry first and then has `resize2fs` grow the volume. A loss of power in between is mended by a second run, or was meant to be: once `resize2fs` had begun to write, the second run often ended at its own check, `e2fsck -f -p`, and the volume was grown only after `e2fsck -fy` by hand. No file was lost. Since #7193 the second run does that itself.

## What a cut leaves

[`cut-grow/run.py`](cut-grow/run.py) records what `resize2fs` writes, on eleven kinds of volume, and rebuilds the volume as a cut after each write leaves it, and as a disk leaves it that kept only some of the writes since the last flush. In all of these states every file is there, since a grow moves no block of a file; wrong are the resize inode, which holds the blocks kept for more descriptors, the bitmaps and counts, and the superblock, when it was written in part. `e2fsck -fy` makes each of these again from the rest of the volume. `e2fsck -p` does not, since it leaves them to a person.

On ext4 nearly every cut after the first writes was such a state, and on ext2 and ext3 the cuts in the resize inode.

## What growroot does

A run that finds the entry at its size has `e2fsck -fn` write its log of problems, which gives each a code and an inode. When all of them are of the kinds above, `growroot` runs `e2fsck -f -y` in place of `-p` and goes on. Any other problem ends the run as before, and so does one on the run that changes the entry, since that volume was not grown yet.

`e2fsck -fn` named a wrong resize inode, or a wrong checksum of a descriptor, and ended with 0, and it started over without end on a group whose descriptor names no bitmap; `vendor/e2fsprogs/patches/read-only-check.patch` repairs both ([upstream.md](upstream.md#e2fsck--n-ends-with-status-0-on-a-resize-inode-it-found-not-valid)).

## A volume of one group

A volume of one group, at most 8 MiB with blocks of 1 KiB and 128 MiB with blocks of 4 KiB, has one superblock and no copy. `resize2fs` writes it twice, first with the mark that a grow is under way and last with the new size, and on ext4 a cut inside either write leaves a wrong checksum. `e2fsck` refused such a volume with status 8, since `torn-super.patch` took a superblock without a copy only when the volume filled its device, and `growroot` ended there at every run: in 20 of 107 states of a grow from 6 to 8 MiB, in 19 of 56 of one from 40 to 100 MiB, and in 1 of 81 of one from 128 to 700 MiB, and more often when the second run was cut. Since #7289 it takes one that is smaller than its device too, and with `-n` it goes on with the superblock as it is, so that `growroot` sees all that is wrong before anything is written.

Linux has the same refusal: its kernel does not mount the volume (`fs/ext4/super.c`, `ext4_superblock_csum_verify`), and upstream's `e2fsck` looks for a copy that is not there.

## What ran

* `cut-grow/run.py`, on 2026-12-27 with e2fsprogs 1.47.4 and the patches: 1,422 states of a grow cut once and 2,964 of one whose second run was cut too, on eleven kinds of volume. All were grown, checked clean and had every file. Volumes with eight kinds of real damage were refused, with nothing written, one of them with a torn superblock too.
* The case `machine.grow.measured` stops a grow in a guest as `resize2fs` clears the resize inode's block. Before the repair it failed on both architectures: `e2fsck -fn` ended with 0, and `growroot` run again with `e2fsck status 4; the volume is not grown`.
* Upstream's 408 tests of e2fsprogs with the patch: 397 pass and 11 are left out by their own conditions. None fails without the patch either. The new `f_resize_inode_no` passes only with it. With the change of #7289, the 262 of them that run `e2fsck` or its journal's replay, without `f_large_dir` and `f_large_dir_csum`, which upstream leaves out as slow: 261 pass, and `f_detect_junk` is left out for want of `libmagic`. The new `f_super_torn_short` passes only with that change.

To run it again, build e2fsprogs for the host with the patches of `vendor/e2fsprogs/patches/series` and `--enable-debugfs`, and give `run.py` the directory. It takes about two minutes for all kinds, or under one when each runs by itself beside the others.
