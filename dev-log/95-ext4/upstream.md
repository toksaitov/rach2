# Upstream faults of milestone 95

The format and the index of every milestone's faults are in [dev-log/upstream.md](../upstream.md).

## e2fsck cannot end a truncation that empties one of several extent blocks

* Project: e2fsprogs 1.47.4, `e2fsprogs-1.47.4.tar.gz` with SHA-256 `da274408...3b96`, which `vendor/e2fsprogs` pins; Ubuntu's 1.47.2 does the same. The lines below are of 1.47.4.
* Fails: `e2fsck -fy` stops the truncation of an orphan at the first extent block it empties, when the file has more than one, with `Already cleared indirect block (2070) found in orphaned inode 12.`, and then makes a longer file of what is left. `release_inode_blocks` (`e2fsck/super.c:220`) walks the file with `BLOCK_FLAG_DEPTH_TRAVERSE`, which gives `release_inode_block` an extent block after the blocks it maps. When the last extent of a block goes, `ext2fs_extent_delete` has freed the extent block itself (`lib/ext2fs/extent.c:1699`), and `ext2fs_block_iterate3`, which read the next entry before it changed this one, visits the block all the same. `release_inode_block` finds it free in the bitmap (`e2fsck/super.c:119`) and gives the walk up. Pass 1 then takes the size from the extents that remain: a file of 341 blocks and as many holes, being cut to nothing, came back 2,772,992 bytes long with one block of its old bytes. A file with one extent block, 340 extents in blocks of 4 KiB, is cut as it should be. `debugfs punch`, which walks the tree in another way, empties the file of 341 blocks. Where the tree has three levels the truncation also loses blocks that the file keeps: of a file of 30,000 extents in blocks of 1 KiB, cut to 7,001 of its blocks, 112 of those were no longer mapped after `e2fsck -fy`.
* Found: 2026-12-24 on the testing PC, milestone 95, task #6988: a power cut inside Linux's truncation of a file of thousands of extents, in the case `half` of `tests/run ext4cut`. `e2fsck -fn` accepted the volume as the cut left it.
* Reproduction: on an ext4 volume of 4 KiB blocks without `orphan_file`, write with `debugfs` a file of 341 blocks, each followed by a hole of one; set its size to 0 with `sif` and make it the orphan with `ssv last_orphan`; run `e2fsck -fy`. With 340 blocks the same steps end well.
* Evidence: the steps above gave the message with 341, 700, 1,360, 1,500 and 3,000 blocks and size 0, and not with 100 and 340 blocks, nor where the new size left the first extent block in use. gdb shows the two visits of block 2070, first from `ext2fs_extent_delete` and then from `ext2fs_block_iterate3`. With the patch, truncations of files of 340 to 30,000 extents to nothing, to a half and to a part of a block end with the right size, bytes and blocks and an `e2fsck -fn` that finds nothing; and of 600 cuts of the case `ext4-half`, 422 with such a file, e2fsck ends every one, and the 150 volumes of the 600 that Linux mounted too have the same files after both, where without the patch the case fails.
* Rach2: `orphan-truncate.patch` of `vendor/e2fsprogs` takes the extents from the file's end (`truncate_extents`), with each block checked as before, so that a block that is illegal or free still ends in a full check. The judge of `tests/run ext4cut` runs the host's e2fsck, and gives such a volume to Linux 6.12.107 alone (`half_cut` in `tests/system/ext4/cuts.py`), which ends the truncation and leaves a volume that `e2fsck -fn` finds clean.
* Status: unreported.
* Next: `super.c` and `block.c` on the branch master, read on 2026-12-25 at `76b5934a82da`, are those of 1.47.4, and `extent.c` differs in debugging code alone; look through the list's archive, then report it to linux-ext4 with the steps.

## e2fsck leaves a cut file's old bytes in its last block

* Project: e2fsprogs 1.47.4, as above.
* Fails: when e2fsck ends the truncation of an orphan to a size inside a block, the rest of that block keeps the file's old bytes, which a file made longer again then shows. `release_inode_block` is to clear them, but asks for the block `truncate_block` (`e2fsck/super.c:159`), which `release_inode_blocks` has set to the number of blocks the file keeps, the first block that goes. It so clears a part of a block it then frees. Files mapped by extents and by pointer blocks are cut alike.
* Found: 2026-12-25 on the testing PC, milestone 95, task #6990: read in the function while the fault above was repaired, and then forced.
* Reproduction: on an ext4 volume of 4 KiB blocks without `orphan_file`, write a file of 341 blocks with `debugfs`; set its size to 696,420, 170 blocks and 100 bytes, with `sif` and make it the orphan with `ssv last_orphan`; run `e2fsck -p`, and read the block that `bmap` of `debugfs` gives for block 170 of the file.
* Evidence: 3,996 old bytes past the end with the steps above, and as many as the block has past the size in each of 12 more files, of ext4 and of ext3, in blocks of 4 KiB and 1 KiB. None with the patch.
* Rach2: `orphan-truncate.patch` of `vendor/e2fsprogs` clears the last block that stays, but for an encrypted file, whose zeros on the disk would not read as zeros.
* Status: unreported.
* Next: `super.c` on the branch master is that of 1.47.4 (the entry above); report it with that one.

## e2fsck does not count the extent blocks that a truncation frees

* Project: e2fsprogs 1.47.4, as above.
* Fails: after the truncation of an orphan that frees extent blocks, `e2fsck -p` calls the volume clean and writes a superblock whose count of free blocks is too low by those blocks, and the quota files, where the volume has them, charge them to the owner still. `release_inode_block` counts each block it frees in the quota and in `free_blocks` (`e2fsck/super.c:177` and `179`), but the extent blocks are freed by `ext2fs_extent_delete` (`lib/ext2fs/extent.c:1699`), which knows of neither.
* Found: 2026-12-25 on the testing PC, milestone 95, task #6990: read in the function while the fault above was repaired, and then forced.
* Reproduction: as above with a file of 1,500 blocks, each followed by a hole of one, and the size 6,144,000, that of its first half; run `e2fsck -p` and then `e2fsck -fn`. For the quota, make the volume with `-O quota` and run `e2fsck -fy` before the size is set.
* Evidence: `Free blocks count wrong (13563, counted=13565)` after the steps, for two extent blocks, and on the volume with quota `Usage inconsistent for ID 0:actual (3108864, 3) != expected (3117056, 3)`, the 8,192 bytes of the two. Neither with the patch.
* Rach2: `orphan-truncate.patch` of `vendor/e2fsprogs` counts the blocks each `ext2fs_extent_delete` frees, in both.
* Status: unreported.
* Next: `super.c` on the branch master is that of 1.47.4 (the entry above); report it with that one.

## e2fsck leaves blocks of a cut file mapped in clusters it freed

* Project: e2fsprogs 1.47.4, as above.
* Fails: on a volume with `bigalloc`, e2fsck ends the truncation of an orphan with blocks still mapped past the file's end, in clusters it has freed. `release_inode_block` returns before it changes the entry of a block whose cluster it has just met (`pb->last_cluster`), so only the first block of each cluster leaves the map.
* Found: 2026-12-25 on the testing PC, milestone 95, task #6990: read in the function while the fault above was repaired, and then forced.
* Reproduction: on an ext4 volume of 4 KiB blocks made with `-O bigalloc -C 16384`, write a file of 4,000 blocks with no hole, set its size to 1,638,400, 400 blocks, make it the orphan, and run `e2fsck -p` and then `e2fsck -fn`.
* Evidence: `e2fsck -p` calls the volume clean; `e2fsck -fn` then says `i_size is 1638400, should be 16384000` and `i_blocks is 3296, should be 32096`. With the patch it finds nothing, there and where the size falls inside a cluster, with a block of the cluster kept or none.
* Rach2: `orphan-truncate.patch` of `vendor/e2fsprogs` unmaps every block past the end and frees the last cluster when no block that stays is in it. Rach2's driver does not mount such a volume.
* Status: unreported.
* Next: `super.c` on the branch master is that of 1.47.4 (the entry above); report it with that one.
