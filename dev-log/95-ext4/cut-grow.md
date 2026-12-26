# A grow that was cut

`growroot` changes the partition's entry first and then has `resize2fs` grow the volume. A loss of power in between is mended by a second run, or was meant to be: once `resize2fs` had begun to write, the second run often ended at its own check, `e2fsck -f -p`, and the volume was grown only after `e2fsck -fy` by hand. No file was lost. Since #7193 the second run does that itself.

## What a cut leaves

[`cut-grow/run.py`](cut-grow/run.py) records what `resize2fs` writes, on nine kinds of volume, and rebuilds the volume as a cut after each write leaves it, and as a disk leaves it that kept only some of the writes since the last flush. In all of these states every file is there, since a grow moves no block of a file; wrong are the resize inode, which holds the blocks kept for more descriptors, the bitmaps and counts, and the superblock, when it was written in part. `e2fsck -fy` makes each of these again from the rest of the volume. `e2fsck -p` does not, since it leaves them to a person.

On ext4 nearly every cut after the first writes was such a state, and on ext2 and ext3 the cuts in the resize inode.

## What growroot does

A run that finds the entry at its size has `e2fsck -fn` write its log of problems, which gives each a code and an inode. When all of them are of the kinds above, `growroot` runs `e2fsck -f -y` in place of `-p` and goes on. Any other problem ends the run as before, and so does one on the run that changes the entry, since that volume was not grown yet.

`e2fsck -fn` named a wrong resize inode, or a wrong checksum of a descriptor, and ended with 0, and it started over without end on a group whose descriptor names no bitmap; `vendor/e2fsprogs/patches/read-only-check.patch` repairs both ([upstream.md](upstream.md#e2fsck--n-ends-with-status-0-on-a-resize-inode-it-found-not-valid)).

## What ran

* `cut-grow/run.py`, on 2026-12-26 with e2fsprogs 1.47.4 and the patches: 1,262 states of a grow cut once and 2,555 of one whose second run was cut too. All but 17 were grown, checked clean and had every file. The 17 are of a volume of a single group, whose only superblock was written in part, and are refused. Volumes with seven kinds of real damage were refused, with nothing written.
* The case `machine.grow.measured` stops a grow in a guest as `resize2fs` clears the resize inode's block. Before the repair it failed on both architectures: `e2fsck -fn` ended with 0, and `growroot` run again with `e2fsck status 4; the volume is not grown`.
* Upstream's 408 tests of e2fsprogs with the patch: 397 pass and 11 are left out by their own conditions. None fails without the patch either. The new `f_resize_inode_no` passes only with it.

To run it again, build e2fsprogs for the host with the patches of `vendor/e2fsprogs/patches/series` and `--enable-debugfs`, and give `run.py` the directory. It takes about two minutes for all kinds, or under one when each runs by itself beside the others.
