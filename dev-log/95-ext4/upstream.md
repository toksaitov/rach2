# Upstream faults of milestone 95

The format and the index of every milestone's faults are in [dev-log/upstream.md](../upstream.md).

## e2fsck cannot end a truncation that empties one of several extent blocks

* Project: e2fsprogs 1.47.4, `e2fsprogs-1.47.4.tar.gz` with SHA-256 `da274408...3b96`, which `vendor/e2fsprogs` pins; Ubuntu's 1.47.2 does the same. The lines below are of 1.47.4.
* Fails: `e2fsck -fy` stops the truncation of an orphan at the first extent block it empties, when the file has more than one, with `Already cleared indirect block (2070) found in orphaned inode 12.`, and then makes a longer file of what is left. `release_inode_blocks` (`e2fsck/super.c:220`) walks the file with `BLOCK_FLAG_DEPTH_TRAVERSE`, which gives `release_inode_block` an extent block after the blocks it maps. When the last extent of a block goes, `ext2fs_extent_delete` has freed the extent block itself (`lib/ext2fs/extent.c:1699`), and `ext2fs_block_iterate3`, which read the next entry before it changed this one, visits the block all the same. `release_inode_block` finds it free in the bitmap (`e2fsck/super.c:119`) and gives the walk up. Pass 1 then takes the size from the extents that remain: a file of 341 blocks and as many holes, being cut to nothing, came back 2,772,992 bytes long with one block of its old bytes. A file with one extent block, 340 extents in blocks of 4 KiB, is cut as it should be. `debugfs punch`, which walks the tree in another way, empties the file of 341 blocks. Where the tree has three levels the truncation also loses blocks that the file keeps: of a file of 30,000 extents in blocks of 1 KiB, cut to 7,001 of its blocks, 112 of those were no longer mapped after `e2fsck -fy`.
* Found: 2026-12-24 on the testing PC, milestone 95, task #6988: a power cut inside Linux's truncation of a file of thousands of extents, in the case `half` of `tests/run ext4cut`. `e2fsck -fn` accepted the volume as the cut left it.
* Reproduction: on an ext4 volume of 4 KiB blocks without `orphan_file`, write with `debugfs` a file of 341 blocks, each followed by a hole of one; set its size to 0 with `sif` and make it the orphan with `ssv last_orphan`; run `e2fsck -fy`. With 340 blocks the same steps end well.
* Evidence: the steps above gave the message with 341, 700, 1,360, 1,500 and 3,000 blocks and size 0, and not with 100 and 340 blocks, nor where the new size left the first extent block in use. gdb shows the two visits of block 2070, first from `ext2fs_extent_delete` and then from `ext2fs_block_iterate3`. With the patch, truncations of files of 340 to 30,000 extents to nothing, to a half and to a part of a block end with the right size, bytes and blocks and an `e2fsck -fn` that finds nothing; and of 600 cuts of the case `ext4-half`, 422 with such a file, e2fsck ends every one, and the 150 volumes of the 600 that Linux mounted too have the same files after both, where without the patch the case fails.
* Rach2: `orphan-truncate.patch` of `vendor/e2fsprogs` takes the extents from the file's end (`truncate_extents`), with each block checked as before, so that a block that is illegal or free still ends in a full check. The judge of `tests/run ext4cut` gives such a volume to Linux 6.12.107 alone (`half_cut` in `tests/system/ext4/cuts.py`), which ends the truncation and leaves a volume that `e2fsck -fn` finds clean.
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

## e2fsck takes the attributes of a file whose truncation it ends

* Project: e2fsprogs 1.47.4, as above; Ubuntu's 1.47.2 does the same.
* Fails: when e2fsck ends the truncation of an orphan that has a name, the file loses its block of extended attributes, its ACLs among them, so that a file an ACL shut a user out of is open to that user by its mode alone. `release_inode_blocks` goes on to `release_acl` (`e2fsck/super.c:238`) for a file that is only cut as for one that is removed. It leaves `i_blocks` as it was, one block too many, and `e2fsck -p` calls the volume clean. Linux's `ext4_orphan_cleanup` truncates such a file and leaves its attributes.
* Found: 2026-12-25 on the testing PC, milestone 95, task #7003: a power cut inside a truncation of Rach2's, in the case `rach2-ext3-ops-pressure` of `tests/run ext4cut`, once memory was short enough. Every transaction in the journal named the block; the volume after e2fsck did not.
* Reproduction: on an ext3 or ext4 volume of 4 KiB blocks without `orphan_file`, write a file of 200,000 bytes with `debugfs`; give it a value of 675 bytes with `ea_set`; set its size to 1,184 with `sif` and make it the orphan with `ssv last_orphan`; run `e2fsck -p`, then `e2fsck -fn` and `ea_get` of `debugfs`.
* Evidence: `i_blocks is 16, should be 8` and no value after the steps, on ext3 and on ext4, and the same with the sizes 0 and 100,000. With the patch the value is there and `e2fsck -fn` finds nothing in all six; a file without a name still gives its block back.
* Rach2: `orphan-truncate.patch` of `vendor/e2fsprogs` ends `release_inode_blocks` before the attributes for a file with a name. The judge of `tests/run ext4cut` runs the host's e2fsck, and gives a cut with such a file to Linux 6.12.107 alone (`half_cut` in `tests/system/ext4/cuts.py`).
* Status: unreported.
* Next: `super.c` on the branch master is that of 1.47.4 (the first entry); report it with that one.

## e2fsck -p gives up on a superblock that a power cut tore

* Project: e2fsprogs 1.47.4, as above; Ubuntu's 1.47.2 does the same.
* Fails: a volume with `metadata_csum` on a disk of 512-byte sectors does not come back by itself after a power cut between the two sectors of its superblock. What a mount changes stands in the first, the checksum in the second, so the superblock is sound and its checksum wrong. Linux refuses the mount, `Found ext4 filesystem with invalid superblock checksum.  Run e2fsck?`, before it looks at the journal. `e2fsck -p`, which a distribution runs at the start, ends with `Superblock checksum does not match superblock while trying to open` and status 8, since it tries the backups only without `-p` (`e2fsck/unix.c:1533`). `e2fsck -y` goes on from a backup, and on a volume of one block group, which has none, it ends with status 8 too.
* Found: 2026-12-25 on the testing PC, milestone 95, task #7023: tried by hand, since no power cut of the tests had fallen inside a block.
* Reproduction: make an ext4 volume of 64 MiB and one of 300 with `mke2fs -t ext4`, change byte 1072 of each, in the time of its last write, and run `e2fsck -p` and `e2fsck -fy`; mount them on Linux.
* Evidence: status 8 from `-p` on both, with a journal to replay and without, and from `-fy` on the smaller; Linux 6.18.67 refuses both. With the patch `-p` ends with status 1, the journal is replayed, and `e2fsck -fn` finds nothing. A superblock with one bit changed in the count of blocks, the sizes of a group, the journal's inode or the size of an inode or a descriptor is left alone, with status 8, as before.
* Rach2: `torn-super.patch` of `vendor/e2fsprogs` mends the checksum when the superblock agrees with the checksummed descriptors of all groups, the root's inode and the first sound backup, or for a volume of one group, when it fits its device. The kernel refuses such a volume as Linux does, and init and bootctl send it to that e2fsck.
* Status: unreported.
* Next: look at `unix.c` on the branch master and through the list's archive, then report it to linux-ext4 with the steps.

## e2fsck clears a leaf of an extent tree that lies behind the size

* Project: e2fsprogs 1.47.4, as above; Ubuntu's 1.47.2 does the same.
* Fails: `e2fsck -fn` calls a sound volume wrong, with `end of extent exceeds allowed value` for two index entries of a file, when the file's extent tree has two levels of index blocks and one of its leaves lies whole behind the file's size. `-f -p` stops there with `UNEXPECTED INCONSISTENCY; RUN fsck MANUALLY` and status 4, and `-f -y` clears both entries, with the blocks below the size that the first of them maps. An entry of a leaf may lie behind the size when it is unwritten (`e2fsck/pass1.c:2993`), but an index entry has no such mark and is refused. libext2fs takes the end of the last index entry from the size (`lib/ext2fs/extent.c:566`), so that one which begins behind it has the length 4,294,963,244.
* Found: 2026-12-26 on the testing PC, milestone 95, task #7145: a power cut on Rach2 between the mapping of a block and the size, in the case `rach2-half-1k` of `tests/run ext4cut`.
* Reproduction: on an ext4 volume of 1 KiB blocks write 400 blocks, each followed by a hole of one, then give the file 100 more such blocks behind its size, by `fallocate` with `FALLOC_FL_KEEP_SIZE` or by that command of `debugfs`; run `e2fsck -fn`.
* Evidence: Linux 6.12.107 made the volume so by `fallocate`, and 1.47.4 and 1.47.2 both refused it. On the volume of the cut `e2fsck -p` replays the journal and says `clean`, as it does with the patch, since it makes no full check; `-f -y` takes 87 of 24,104 blocks in use, and with the patch none.
* Rach2: `leaf-behind-size.patch` of `vendor/e2fsprogs` lets an index entry end behind the size and holds the entries below it against the size, so that a block there that is marked written is still a fault. The case `ext4-behind` of `tests/run ext4cut` has a volume of each kind, and the judge of that suite runs the patched program. Since #7177 the driver leaves such a leaf only by `FALLOC_FL_KEEP_SIZE`, as Linux does ([size-with-mapping.md](size-with-mapping.md)).
* Status: unreported.
* Next: read `pass1.c` and `extent.c` on the branch master, look through the list's archive, then report it to linux-ext4 with the steps.

## Linux's ext4 lists a block again when its last names go

* Project: Linux 6.12.107, Debian's `linux-image-6.12.107+deb13-cloud-amd64-unsigned` 6.12.107-1, which `tests/kvm/guests/debian.txt` pins. The lines below are of 6.12.115.
* Fails: a program that lists a directory without an index gets names twice, though nobody touched them, when the last names of a block are removed while its listing stands just before them. `ext4_readdir` (`fs/ext4/dir.c:236`) goes through the block from its start when the directory has changed, to find a record at or past its place. The record before the removed ones now ends with the block, so the offset it finds is the block's size. Line 254 joins that to the block's place by `|`, not by `+`: for a block with an odd number the bit is set already, so the place falls back to the block's start and all its names come again. For an even one it is the next block's, which is right.
* Found: 2026-12-25 on the testing PC, milestone 95, task #7002, where Rach2 and Linux change the same directories in turn (`htree/turns.sh`): a listing of Linux beside four processes that make, rename and remove names gave 29 names twice.
* Reproduction: `htree/again.c` as process 1 of a guest, with a second disk made by `mke2fs -t ext3 -b 4096 -O ^dir_index`. It lists 340 names, a name a call, and removes the last name of a block once the one before it was given.
* Evidence: 67 names twice for block 1 and for block 3, none for blocks 2 and 4. On the kernel of this task the same program gets each name once for all four.
* Rach2: nothing to repair; `dir_realign` in `ext2_dir.c` goes on at the next block. `turns.c` lets Linux give a name twice in a directory without an index.
* Status: unreported.
* Next: `fs/ext4/dir.c` on the branch master, read on 2026-12-25 with its last change of 2026-12-21, has the same expression at line 260; look through the archive of linux-ext4 and see whether `fs/ext2` and `fs/ext3` of older versions differ, then send a patch that adds the offset.

## Linux shows a direct read the old bytes of a block just given on ext3

* Project: Linux 6.12.107, Debian's `linux-image-6.12.107+deb13-cloud-amd64-unsigned` 6.12.107-1, which `tests/kvm/guests/debian.txt` pins. The lines below are of 6.12.115.
* Fails: an `O_DIRECT` read of a hole into which another process stores through a mapping can return what the block's last owner left there, another user's bytes. The read has its pages written back once (`kiocb_write_and_wait`, `fs/iomap/direct-io.c:626`) and then looks up the blocks one after another (line 692), under the inode's lock, which `ext4_page_mkwrite` (`fs/ext4/inode.c:6250`) and the write-back do not take. A page stored into and written back between the two has a block whose data is still on its way to the disk, and the read takes what the disk has. `iomap` knows of the race: for a block only reserved it answers `EIO`, with the reason in a comment (line 539). A file with extents gets an unwritten one first (`dioread_nolock`), which reads as zeros; a file mapped by pointer blocks, as on ext3, has no such mark.
* Found: 2026-12-25 on the testing PC, milestone 95, task #7005: the load `stranger` of `tests/run ext4cut`, which reads as another user on a disk of old bytes, run on Linux with ext3, once in seven runs.
* Reproduction: `direct/stale.sh` with `direct/stale.c` as process 1 of a guest, on a volume of `mke2fs -t ext3` whose free blocks hold the byte `O`. One process stores into the pages of a hole, one calls `sync_file_range`, and one reads 256 pages at a time past the cache.
* Evidence: old bytes in 372, 459, 589, 376 and 424 of 8,192 pages in five runs with ext3, and in none in three runs with ext4.
* Rach2: nothing to repair; a direct read goes through the cache under the node's lock. The load `stranger` runs on Rach2 alone.
* Status: unreported.
* Next: `fs/iomap/direct-io.c` on the branch master, read on 2026-12-25, has the same order at line 772 and the same comment at line 672; look through the archives of linux-ext4 and linux-fsdevel for the case of a mapped block, then report it with the program.

## QEMU's write log fails a joined request of as many pieces as the host takes

* Project: QEMU 10.2.1, Ubuntu's `1:10.2.1+ds-1ubuntu3.4`.
* Fails: with `blklogwrites` between virtio-blk and a file, a long write of the guest ends with an I/O error now and then, and the log keeps a gap of zeros in its place, behind which nobody can read it. virtio-blk joins neighbouring requests up to the pieces of memory the drive takes (`hw/block/virtio-blk.c:310`), 1,024 for a file, the host's `IOV_MAX`. `blk_log_writes_co_log` adds two pieces of its own to them (`block/blklogwrites.c:504`), and the host refuses the call. The driver's `bdrv_refresh_limits` (line 328) sets the alignment and leaves `max_iov` as its children have it.
* Found: 2026-12-25 on the testing PC, milestone 95, task #7005: one of ten runs of the case `ext4-revoke` of `tests/run ext4cut`, whose judge stopped at `log entry 9 writes nothing`.
* Reproduction: a guest of Linux writes many MiB in one piece to a virtio disk of QEMU behind `blklogwrites`, without `request-merging=off`, until four requests of 256 pieces are joined.
* Evidence: the guest's `I/O error, dev vda, sector 16784 op 0x1:(WRITE) flags 0x4000 phys_seg 254` and `sector 18816 ... phys_seg 2`, and so on for eight requests, which are two joined ones of 1,024 pieces; the log's next entry stands 4 MiB and one sector behind the empty one. None in 24 runs of the same case and of `ext4-stranger` with `request-merging=off`.
* Rach2: `tests/system/ext4/check.py` and `tests/system/ext2cut/check.py` give the disk `request-merging=off`. A guest's own request has 254 pieces at most.
* Status: unreported.
* Next: `block/blklogwrites.c` on the branch master, read on 2026-12-25, has the same lines; have its `bdrv_refresh_limits` take two from `max_iov`, try that, and send it to qemu-block.

## GLib empties the file it replaces when the disk is full

* Project: GLib 2.90.1, `glib-2.90.1.tar.xz`, SHA-256 `93c941aa17d5eb1d53fe838365f29a8b4e539c222a256d974ec8f30fc413e396`, which the pinned nixpkgs of `nix/lock` builds.
* Fails: `g_file_replace_contents` writes a temporary file and renames it over the old one, so that a failure leaves the old one whole. After a failed write it closes the stream as after a good one (`gio/gfile.c:8610`), and the close of a local file does the rename (`gio/glocalfileoutputstream.c:421`). The old contents are gone, and the file has what was written, which on a full volume is nothing. The function without a wait, `g_file_replace_contents_async`, does the same.
* Found: 2026-12-25 on the testing PC, milestone 95, task #7016, in the trial of the user test's step with a full `/data`: Mousepad 0.7.0 saved a changed text over its file, said `Error writing to file: No space left on device`, and left the file with 0 bytes. The same save on Linux 6.18.67, on the same disk, did the same.
* Reproduction: fill the volume of the home as an ordinary user, open a text of that volume in Mousepad, type a word and press Ctrl+S.
* Evidence: `strace` of the save has `write(12, ..., 26) = -1 ENOSPC`, `fsync(12) = 0` and `rename(".../.goutputstream-DIWU03", ".../note.txt") = 0`, in that order.
* Rach2: `nix/repairs/glib-failed-replace.patch` is the repair for 2.90.1, and `nix/repairs` puts the GLib that has it into the finished system, for the programs of 64 and of 32 bits, with nothing else compiled anew. The case `full` of `tests/run installed-desktop` is this save. `vendor/gnu/glib` rebuilds the `libgio` of Debian's 2.84.4 with it for the GNU root, amd64 and i386. A program of an account's own profile, Steam's runtime, an AppImage and a container bring a GLib of their own, which keeps the fault.
* Status: fixed upstream in 2.91.1, commit fd3c6a067d843771643bfcc2b581680319ce233a of 2026-12-15. The branch `glib-2-90` did not have it on 2026-12-25, at 2.90.3.
* Next: take it with the next pin of nixpkgs, or of the Debian snapshot, that has it, and drop that patch then; if that stays on 2.90, ask for the commit on `glib-2-90`.

## Thunar stays in the folder of a disk that was pulled out

* Project: Thunar 4.20.10, the tag `thunar-4.20.10` with the Nix hash `sha256-jHS59xc1GVLFePaWsT+aQrHi5nwKRwKwzzin24cRVPk=`, with GVfs 1.62.0 and udisks 2.11.2, all of the pinned nixpkgs of `nix/lock`.
* Fails: when a USB disk is pulled out while its folder is open, a window says `Failed to open directory "linux-ext3". Error opening directory '/run/media/desktop/linux-ext3': Permission denied.`, and after Close the file manager stays on the folder, which is no longer there, with the old count of files in its last line. Two things meet. The window is to go home when a device goes, but `thunar_window_device_changed` (`thunar/thunar-window.c:5314`) returns while the volume still has its mount, and once it has none `thunar_device_get_root` (`thunar/thunar-device.c:660`) has no root for it. GVfs says `VolumeRemoved` before `MountRemoved`, so that `thunar_device_monitor_mount_removed` (`thunar/thunar-device-monitor.c:583`) then finds no device for the mount and tells nobody. And `thunar_folder_monitor` (`thunar/thunar-folder.c:960`) takes the end of the mount for a change of the folder and reads it again. udisks unmounts first (`umount -l`) and removes the directory below afterwards (`src/udisksstate.c:793` and `821`), so for some 15 ms the path is the empty directory of root's, of mode 0700, which the user may not open.
* Found: 2026-12-25 on the testing PC, milestone 95, tasks #7020 and #7022: scenario E3 of the user test, step 6.
* Reproduction: as an ordinary user open a USB disk in Thunar and pull it out. In QEMU `plug ext3` and `unplug ext3` of `tests/fixtures/user-test/ext4.sh`, on Rach2 or with `RACH2_DESKTOP_LINUX`.
* Evidence: the same disk of the same installed system gave the same window and the same empty folder on Linux 6.18.67 and on Rach2, twice on each. `strace` on Linux has `umount2(..., MNT_DETACH)` at 12.905, `IN_UNMOUNT` at 12.908, `openat(".../linux-ext3") = -1 EACCES` at 12.911 and `rmdir` at 12.920; Rach2's has the same calls in the same order with the same answers. `busctl monitor` on Linux has `DriveDisconnected`, `VolumeRemoved` and `MountRemoved`, in that order.
* Rach2: nothing to repair. The comparison showed one difference, which is repaired: `IN_UNMOUNT` for a directory now has `IN_ISDIR`, as on Linux.
* Status: unreported.
* Next: the four functions on the branch master, read on 2026-12-25, still do this; try that version, whose window was not seen, then report it to Thunar's tracker with the order of the signals.

## findmnt --verify warns of a list of types that fstab may have

* Project: util-linux 2.42.4, `util-linux-2.42.4.tar.xz` with SHA-256 `fbd62a10...30ec`, which `vendor/gnu/sources.txt` pins; Ubuntu's 2.41.3 does the same.
* Fails: `findmnt --verify` says `[W] ext4,ext3,ext2 does not match with on-disk ext4` for a line of `/etc/fstab` whose third field names several types, the volume's among them. fstab(5) allows such a list, "More than one type may be specified in a comma-separated list", and mount(8) tries each. `verify_fstype` compares the whole field with the one name that libblkid gives, by `strcmp` (`misc-utils/findmnt-verify.c:476`). It is a warning, so the exit status stays 0.
* Found: 2026-12-25 on the testing PC, milestone 95, task #7058, when the rows of `tests/run gnu` were read against the branch: `/etc/fstab` of the GNU root gives `ext4,ext3,ext2` since `bc20a3a0c1`.
* Reproduction: `mke2fs -t ext4 v.img 8M`; a file `f` with the line `/full/path/v.img /mnt ext4,ext3,ext2 loop,noauto 0 0`; `findmnt --verify -F f`. With `ext4` alone in the third field the warning is gone, and the other one, that the source is a regular file, stays.
* Evidence: both runs on Ubuntu with 2.41.3 on 2026-12-25, as the reproduction has them; and in the GNU root on Rach2 on 2026-12-26, with 2.42.4 and a data partition, a warning for each of the two lines of `/etc/fstab`, where the patched program says `Success, no errors or warnings detected`. The builds of both architectures still warn of a list without the type on the disk.
* Rach2: `ports/util-linux-fstype-list.patch` of `vendor/gnu` gives a list to `match_fstype`, by which `mount` judges one, and the row `utillinux` of `tests/system/gnu_rows.sh` expects no warning. The NixOS system keeps nixpkgs' program, since its `/etc/fstab` names one type in a line, `auto` for the root.
* Status: unreported.
* Next: the function on the branch master, read on 2026-12-25 at `1bd40cb3c9d8`, still compares the whole field; look through the project's issues, then report it with the two runs and the patch.

## debugfs drops an attribute without a word on a volume that lacks the feature

* Project: e2fsprogs 1.47.4, `e2fsprogs-1.47.4.tar.gz` with SHA-256 `da274408...3b96`, which `vendor/e2fsprogs` pins; Ubuntu's 1.47.2 does the same.
* Fails: on a volume without the feature `ext_attr`, `ea_set`, `ea_get`, `ea_rm` and `ea_list` of `debugfs` do nothing, print nothing and end with status 0. `ext2fs_xattrs_open` refuses such a volume with `EXT2_ET_MISSING_EA_FEATURE` (`lib/ext2fs/ext_attr.c:1753`), and each of the four commands returns past its message (`debugfs/xattrs.c:100`, `200`, `290` and `348`).
* Found: 2026-12-25 on the testing PC, milestone 95, task #7137: `ext2_attrs_hosttest` failed 26,360 rows in the Rach2 guest and none on Linux. The guest has no `/etc/mke2fs.conf`, and the defaults compiled into our `mke2fs` leave `ext_attr` out.
* Reproduction: `mke2fs -t ext4 -O ^ext_attr v.img 8M`; `debugfs -w -R 'write FILE f' v.img`; `debugfs -w -R 'ea_set /f user.a 1' v.img`; `debugfs -R 'ea_get /f user.a' v.img`. With `ext_attr` the last prints `user.a (1) = "1"`.
* Evidence: both runs on Ubuntu with 1.47.2 on 2026-12-25, and the test's volume with 1.47.4.
* Rach2: `missing-attributes.patch` of `vendor/e2fsprogs` has each of the four give the error, with a test of it for upstream's `make check`, `d_xattr_missing`. `ext2_attrs_hosttest.c` names `ext_attr` for its volumes, and ends when a volume does not have what debugfs was told to write.
* Status: unreported.
* Next: `xattrs.c` on the branch master, read on 2026-12-25 at `76b5934a82da`, is that of 1.47.4; look through the list's archive, then report it to linux-ext4 with the steps and the patch.

## TinyCC reports success for a program it could not write

* Project: TinyCC 0.9.27, `vendor/tcc/tcc-0.9.27.tar.bz2` with SHA-256 `de23af78...ceb9c`.
* Fails: on a full disk the compiler leaves a program or an object cut short and ends with status 0. `tcc_write_elf_file` calls `fclose` and returns 0 without a look at its result (`tccelf.c:2007`), and `tcc_output_elf` passes over that of each `fwrite` and `fputc` (`tccelf.c:1930` to `1972`). `make` then takes the file for made, and the program fails when it is run.
* Found: 2026-12-26 on the testing PC, milestone 95, task #7146: the x86-64 case `machine.tcc.compile` built its programs on a disk of 48 MiB with 116 KiB free. Two of them had about 1 KiB and would not run.
* Reproduction: fill a small file system to some KiB, then `tcc -o /mnt/p p.c; echo $?; ls -l /mnt/p`.
* Evidence: the case's record of that run, which no commit keeps, and the source of 0.9.27. Forced on 2026-12-26 on a tmpfs of 64 KiB with 4 KiB free, by the i386 and the x86-64 compiler: a program and an object of 20 KiB, a library, the text of `-E` in a file and on standard output, and the rules of `-MD` each ended with status 0, the files with 0 or 4,096 bytes. With the patch each is an error with its reason, and no file is left.
* Rach2: `vendor/tcc/rach2-write-errors.patch` ends every output with a look at its writes and its close, and removes one cut short. The disk of the case has 60 MiB since `105bb0c143`.
* Status: unreported. The owner has it that nothing is posted to the project.
* Next: `tccelf.c` on the branch mob, read on 2026-12-26, still passes over every `fwrite`, `fputc` and `fclose` of its output; it reports only an open or an `fdopen` that fails. A patch for mob would be the local one, made anew for its source.

## TinyCC removes a device that its output names

* Project: TinyCC 0.9.27, as above.
* Fails: `tcc -c -o /dev/null p.c`, run by root, removes `/dev/null` and writes a regular file there, since `tcc_write_elf_file` unlinks whatever has the output's name before it opens it (`tccelf.c:1988`). GNU ld unlinks only a regular file or a symbolic link (`unlink_if_ordinary`).
* Found: 2026-12-26 on the testing PC, milestone 95, task #7178: read in the function while the fault above was repaired, and then forced.
* Reproduction: `mkfifo f; tcc -c -o f p.c & cat f > o; ls -l f`, which needs no root.
* Evidence: with the steps above both compilers left a regular file in the pipe's place and its reader got nothing; with the patch the pipe is there and the reader has the object.
* Rach2: `unlink_output` in `vendor/tcc/rach2-write-errors.patch` removes only a regular file or a symbolic link.
* Status: unreported. The owner has it that nothing is posted to the project.
* Next: the branch mob, read on 2026-12-26, has the same `unlink`.

## TinyCC's x86-64 call skips the copy of a structure before an argument x && y

* Project: TinyCC 0.9.27, `tcc-0.9.27.tar.bz2`, SHA-256 de23af78fca90ce32dff2dd45b3432b2334740bb9bb7b05bf60fdbfc396ceb9c, `x86_64-gen.c`.
* Fails: a function that takes a structure of more than 16 bytes, or a `long double`, and after it an argument `x && y`, `x || y` or `!(x && y)`, reads what the stack held in place of the structure when `x` decides. `gfunc_call` (`x86_64-gen.c` line 1236) copies the arguments passed in memory first. It loads a last argument that is the flags of a comparison, `VT_CMP`, before that, but not one that is a jump not yet joined, `VT_JMP` or `VT_JMPI`, so the copy lies on one of the jump's two paths.
* Found: 2026-12-26 on the testing PC, milestone 95, task #7034: on the x86-64 kernel that TinyCC built in `machine.selfbuild-ext2.kernel`, `connect(2)` to 127.0.0.1 answered ENETUNREACH at once on a blocking socket and worked on a non-blocking one. `do_connect` passes an address of 28 bytes and `entry->ofd && (entry->ofd->status_flags & OFD_NONBLOCK)` to `stream_connect` since 77725b056b.
* Reproduction: `struct s { long w[4]; }; int f(int k, struct s a, int b) { return a.w[0]; }`; `f(1, a, x && y)` with `x` 0 and `a.w[0]` 3 returns another number than 3.
* Evidence: the `jump-built` and `jump-arguments` assertions of `machine.tcc.compile` in `tests/cases/machine.tcc.json`. Of 400 random programs of calls 204 gave other results than GCC's before the patch and none after it.
* Rach2: `vendor/tcc/rach2-pending-jump.patch` loads the pending jump's value before the copy.
* Status: fixed upstream on mob, in no release: 200 random programs of calls, made to compare compilers, all give GCC's results with mob's f2486b0e of 2026-12-25.
* Next: nothing to report; take the patch out when a release after 0.9.27 replaces it.

## TinyCC's i386 code saves a register on one path of a comparison of two long longs

* Project: TinyCC 0.9.27, `tcc-0.9.27.tar.bz2`, SHA-256 de23af78fca90ce32dff2dd45b3432b2334740bb9bb7b05bf60fdbfc396ceb9c, `tccgen.c`.
* Fails: a value that an earlier part of an expression left in a register is lost when a comparison of two `long long` follows. `gen_opl` (`tccgen.c`, under `compare operations`) jumps once the high halves decide, and saves no register before that jump. A save made after it, to load the low halves or by `expr_land`, `expr_lor` or `expr_cond`, runs on the path that did not jump alone, and the other path reads the value from memory that nobody wrote.
* Found: 2026-12-26 on the testing PC, milestone 95, task #7034, by the random programs that tried the repair of the fault above. No fault of Rach2 was traced to it.
* Reproduction: with `int c = 1; long long x = 1LL << 32, y = x + 6;`, `printf("%d %d\n", c && x < y, x == y || x != y);` prints another first number than 1 on i386.
* Evidence: the assertion `jump-arguments` of `machine.tcc.compile` on i686. With the next fault, 94 of 400 random programs gave other results than GCC's before the patch.
* Rach2: `vendor/tcc/rach2-pending-jump.patch` saves the registers in use before the first jump, as mob does.
* Status: fixed upstream on mob, in no release: 200 random programs of calls, made to compare compilers, all give GCC's results with mob's f2486b0e of 2026-12-25.
* Next: nothing to report; take the patch out when a release after 0.9.27 replaces it.

## TinyCC's i386 code gives one register to both operands after a cast from long long

* Project: TinyCC 0.9.27, `tcc-0.9.27.tar.bz2`, SHA-256 de23af78fca90ce32dff2dd45b3432b2334740bb9bb7b05bf60fdbfc396ceb9c, `tccgen.c` and `i386-gen.c`.
* Fails: a comparison is encoded with a wrong operand, and the program reads a wrong address or gets a wrong result, once the three registers are in use and one of the values came from a `long long` that was cast to `char` or `short` or converted to a floating type. The value keeps `r2`, the register of the high half. `get_reg` (`tccgen.c` line 1062) takes that register for used; `save_reg_upstack`, which it calls to free it, looks at the value's type and does nothing, so that `get_reg` returns the same register for the next value too. `gv2` loads an operand again once, and `gen_opi` then writes the code of an operand that is in memory as that of a register.
* Found: 2026-12-26 on the testing PC, milestone 95, task #7034, by the same random programs. No fault of Rach2 was traced to it.
* Reproduction: with `long long l = 5; int o = 1, z = 0, g = 1, a[3] = {0, 3, 0};` and `int h(char p, char q, int r)`, the call `h((char)l, (char)a[o], z != g)`, where `z`, `g` and `a` are global, compares through an address and ends in SIGSEGV on i386.
* Evidence: 9 of 400 random programs still failed with the two repairs above, and none of 300 with this one.
* Rach2: `vendor/tcc/rach2-pending-jump.patch` has `get_reg` look at the second register only of a `long long` where a pointer has four bytes.
* Status: fixed upstream on mob, in no release: 200 random programs of calls, made to compare compilers, all give GCC's results with mob's f2486b0e of 2026-12-25.
* Next: nothing to report; take the patch out when a release after 0.9.27 replaces it.

## e2fsck -n ends with status 0 on a resize inode it found not valid

* Project: e2fsprogs 1.47.4, `e2fsprogs-1.47.4.tar.gz` with SHA-256 `da274408...3b96`, which `vendor/e2fsprogs` pins; Ubuntu's 1.47.2 does the same.
* Fails: `e2fsck -fn` of a volume whose resize inode names none of the reserved descriptor blocks prints "Resize inode not valid.  Recreate? no" and ends with status 0, with no warning that errors are left. `main` looks at the resize inode (`e2fsck/unix.c:1889`), where the answer "no" takes the volume's valid mark away (`e2fsck/problem.c:2648`), and then marks the volume valid for the passes (`unix.c:1900`), so the test at the end (`unix.c:2145`) finds nothing left. With `-p` the same volume ends with status 4, since the problem is not one that `-p` may repair (`problem.c:354` and `2620`). A wrong checksum of a group's descriptor is lost the same way: `check_super_block` finds it and takes the valid mark away (`e2fsck/super.c:1160` and `1166`) before the same line of `main` puts it back, so `-fn` prints "One or more block group descriptor checksums are invalid.  Fix? no" and ends with 0.
* Found: 2026-12-26 on the testing PC, milestone 95, task #7153: a grow in recovery was stopped while `resize2fs` wrote the resize inode anew. `fix_resize_inode` sets the inode's count to one block and zeroes its double indirect block before it makes the inode again (`resize/resize2fs.c:2818` and `2834`). Rach2's check at the mount reported the blocks that inode no longer named, and `e2fsck -fn` ended with 0. The descriptor's checksum was met the same day in task #7208, where a driver made to leave out the checksum of `uninit_bg` passed a host test that read the status alone.
* Reproduction: `mke2fs -q -t ext2 -b 1024 v.img 16M`; `debugfs -R 'stat <7>' v.img` names the block after `(DIND)`; `debugfs -w -R 'sif <7> blocks 2' v.img`; `dd if=/dev/zero of=v.img bs=1024 seek=BLOCK count=1 conv=notrunc`; `e2fsck -fn v.img; echo $?` prints the question and 0, and `e2fsck -fp v.img; echo $?` prints 4. For a descriptor: `mke2fs -q -t ext4 -b 4096 -O ^metadata_csum,^metadata_csum_seed,^orphan_file,^64bit,uninit_bg w.img 32M`; `printf '\0\0' | dd of=w.img bs=1 seek=4126 conv=notrunc`; `e2fsck -fn w.img; echo $?` prints the question and 0.
* Evidence: the steps above on Ubuntu with 1.47.2 on 2026-12-26; in a Rach2 guest with 1.47.4, the volume of a grow stopped by `TEST_IO_BLOCK=5 TEST_IO_WRITE_ABORT=1 growroot`, whose record no commit keeps; the row `resize_unnamed_row` of `tests/host/ext2_hosttest.c`.
* Rach2: `vendor/e2fsprogs/patches/read-only-check.patch` marks the volume valid between the looks at the descriptors and at the resize inode, and leaves the mark away when a "no" left a problem of the descriptors, with the test `f_resize_inode_no` in upstream's form. A wrong free count of the superblock alone still ends with 0, as upstream's `f_readonly_fsck` asks. The host tests run the host's e2fsck, so `run` of `tests/system/ext2cut/check.py` and `sound` of `tests/host/compat/ext2_volume_host.c` look for the words on the descriptors beside the status. The mount's check counts such blocks by themselves and marks the volume for e2fsck since `e43615f5b1`, and `growroot` run again on such a volume mends it and grows it.
* Status: unreported. `unix.c` on the branch master, read on 2026-12-26, has the same order.
* Next: report it to linux-ext4 with the steps and the patch.

## e2fsck -n starts over without end on a group whose descriptor names no bitmap

* Project: e2fsprogs 1.47.4, `e2fsprogs-1.47.4.tar.gz` with SHA-256 `da274408...3b96`, which `vendor/e2fsprogs` pins.
* Fails: `e2fsck -fn` of a volume whose superblock does not open and whose first backup has descriptors of zeros behind it prints pass 1 and "Restarting e2fsck from the beginning..." again and again and never ends. A descriptor that names no block for a bitmap or for the inodes sets `invalid_bitmaps`; at the end of pass 1 `handle_fs_bad_blocks` (`e2fsck/pass1.c:2116`) gives the group new blocks and asks for a new start. With `-n` nothing of that is written, so the next start reads the same descriptors.
* Found: 2026-12-26 on the testing PC, milestone 95, task #7193, among the states of a grow that was cut once in `resize2fs` and once more in the `e2fsck -fy` that mends it.
* Reproduction: `mke2fs -q -t ext2 -b 1024 -N 256 v.img 32M`; `dd if=/dev/zero of=v.img bs=1 seek=1080 count=2 conv=notrunc` takes the magic number; `dd if=/dev/zero of=v.img bs=1 seek=8390720 count=64 conv=notrunc` takes the first descriptors behind the backup in block 8193; `timeout 10 e2fsck -fn v.img | grep -c ^Restarting`.
* Evidence: the test `f_resize_inode_no` of the patch below, whose last line is 0 with the patch and the number of starts in 1,000 lines without it.
* Rach2: `vendor/e2fsprogs/patches/read-only-check.patch` leaves out the new blocks and the new start when nothing may be written. The check then ends where it would read the bitmaps, with status 12.
* Status: unreported. `pass1.c` on the branch master, read on 2026-12-26, has the same lines.
* Next: report it to linux-ext4 with the steps and the patch.

## KVM under Hyper-V stands at a software interrupt it delivers again

* Project: the virtualization of the testing PC: WSL's Linux 6.18.58.1-microsoft-standard-WSL2, `kvm_amd` on Hyper-V's nested SVM, on an AMD Ryzen 9 7950X3D, with QEMU 10.2.1. The lines below are of Linux 6.18.58, since Rach2 keeps the source of neither layer.
* Fails: a processor of the guest stays at one `int $0x80` for up to 3 s, taken out of the guest by interrupts of the host 160,000 to 190,000 times a second, and takes no interrupt of its own meanwhile. When a fault in the nested page tables breaks off the delivery of a software interrupt, KVM delivers it again itself (`svm_complete_interrupts`, `arch/x86/kvm/svm/svm.c:4196`). If an interrupt for the guest is pending too, it asks for an exit right after that delivery (`kvm_check_and_inject_events`, `arch/x86/kvm/x86.c:10405`), which `svm_vcpu_run` makes by a rescheduling interrupt to its own processor (`svm.c:4315`). That relies on the order the comment at `svm.c:4307` gives, that the event is delivered before an external interrupt ends the run. Under Hyper-V the exit comes first and gives the event back undelivered, so KVM begins again with the same state. Whether KVM may rely on that order, or Hyper-V breaks it, is not settled here.
* Found: 2026-12-26 on the testing PC, milestone 95, task #7203: guests of `machine.stall.usb` on i686 stood still, with keys, a USB stick and the network, for 0.26 s and for 0.7 s, 10.6 and 5.7 s after the kernel had ended a process.
* Reproduction: build [`int80.c`](stands/int80.c) as a static i686 program and make it `/init` of an initramfs; build [`shake.c`](stands/shake.c) as a shared library; run `SHAKE=1000 LD_PRELOAD=./shake.so qemu-system-x86_64 -accel kvm -cpu max -smp 4 -m 512M -kernel VMLINUZ -initrd INITRD -append console=ttyS0 -serial stdio -display none -no-reboot` with a kernel of Linux that runs i686 programs. The program prints each second how long its calls stood. QMP's `query-stats` of the vCPUs gives `irq_exits`, which rises by over 100 a millisecond in a stand and by some 1 otherwise.
* Evidence: each guest watched every 10 ms. Debian's 6.12.107 with the i686 program, stopped after 25 s, when it had not got through its 12 s: 34 times over 40 host interrupts a millisecond for 10 ms or longer, 11.4 s over its four processors, the longest 2.97 s. Rach2's i686 kernel: 15 times, the longest 0.16 s. With the x86-64 program, which enters by `syscall`, on either kernel, and with either i686 guest without `shake.c`: none. In the stands `KVM_GET_VCPU_EVENTS` gives 0x80 as the number of the queued interrupt, which only the delivery again sets, and the program counter is at the `int $0x80`. The host's count of rescheduling interrupts rose by 39,823 on that processor in 210 ms.
* Rach2: nothing in the kernel. The cases of `tests/run stall` print when the guest itself stood, so that a lost key press of that time is not taken for the kernel's.
* Status: unreported. A search of the web on 2026-12-26 found no report of it.
* Next: run the reproduction on an AMD host without Hyper-V, where the order should hold, and on an Intel host under Hyper-V, where KVM can ask for the exit by the preemption timer; then report it to kvm@vger.kernel.org and, if the order is Hyper-V's to keep, to Microsoft through WSL's issues.

## QEMU counts the first extent of a VMDK descriptor twice behind a blank line

* Project: QEMU 10.2.1, Ubuntu's package 1:10.2.1+ds-1ubuntu3.4; the source read is that of 11.1.2, `qemu-11.1.2.tar.xz` with SHA-256 `731b5681...8016`, which has the same lines.
* Fails: a descriptor with a blank line before its first `RW` line gives a disk with that extent twice, so that the disk is longer by it and every byte behind it is displaced, with no word of it. `vmdk_parse_extents` (`block/vmdk.c:1169`) goes from line to line and gives each to `sscanf` with the format `%10s ...`, which skips white space, line ends among it: at the blank line it reads the `RW` line behind it, and at that line reads it again.
* Found: 2026-12-27 on the testing PC, task #7295, with a descriptor that put a file of the host into a volume without a copy: the guest found no root inode on it.
* Reproduction: `truncate -s 1M a.bin`; `printf '# Disk DescriptorFile\nversion=1\nCID=fffffffe\nparentCID=ffffffff\ncreateType="twoGbMaxExtentFlat"\n\nRW 2048 FLAT "a.bin" 0\n' > v.vmdk`; `qemu-img info v.vmdk` gives 2 MiB and two extents, and without the blank line 1 MiB and one.
* Evidence: the two runs of the reproduction on 2026-12-27 with 10.2.1.
* Rach2: nothing in the tree writes such a descriptor. One written by hand has no blank line.
* Status: unreported. Whether QEMU's list has it was not looked up.
* Next: look for it among QEMU's issues, try the current master, and report it there; the repair skips a line that is empty before `sscanf`.

## WineD3D's worker reads the list of contexts between its two stores at a reset

* Project: Wine 11.0 as in GE-Proton11-12, `GE-Proton11-12-x86_64.tar.gz` with SHA-256 `0595159e...`; the source read is `wine-11.0.tar.xz`, SHA-256 `c07a6857...`.
* Fails: a Direct3D 9 program on WineD3D's Vulkan renderer can end with an access violation when it resets its device. `device_context_add` (`dlls/wined3d/device.c:112`) stores the new `context_count` and then `contexts`, on the program's thread. `wined3d_device_reset` (`device.c:5270`) has by then queued the new state to the worker thread, whose `device_invalidate_state` (`device.c:5608`) reads the count and then the list with no lock. The list was freed and set to null earlier in the reset, so a read between the two stores finds a count of 1 and a null list.
* Found: 2026-12-28 on the testing PC, #7293, in the full run at 4206ca2dfd: Wine's `d3d9:device` on Venus ended with 5 after 5 test records, by a read of address 0 at `wined3d.dll` + 0x1C9C7.
* Reproduction: a spin of 5 us between the two stores ends the unit on Debian in most runs. With the library as it is, run the unit four at a time: the threads seldom meet when it runs alone.
* Evidence: `dev-log/95-ext4/wined3d-reset/`: `deaths.txt` has the exception of each death on both guests, `gap.txt` the times of the gap and the counts of units, and `hold.s` the patch that timed the gap and held it open. The whole logs of Debian's three deaths and the single times were not kept; the two files have what was printed of them. On 2026-12-28, with Mesa 26.0.8 on the host and 8 processors, the library as it is, four units at once: 4 of 124 dead on Rach2, all at that place, and 0 of 100 on Debian, which was not seen to die without the spin. With the spin: 3 of 4 dead on Debian at the same place. A copy of the library that times each reset gave the time from before the first store until both are visible, over 600 resets on each: a median of 462 cycles at 4.2 GHz on Rach2 and 420 on Debian, 99 of 100 below 2394 and 2310, the longest 2898 and 87822. With the stores held 2000 cycles apart, a null list was read in 1 of 600 resets on Rach2 and 5 of 600 on Debian. One null list was caught on Rach2 with the gap as it is, and the list was there 924 cycles later.
* Rach2: `tests/graphics/d3d/ref/venus.json` names the death at that module and offset as an alternate crash of the unit, and `run.py` reads the place from Wine's messages on the exception. The system is not changed.
* Status: fixed upstream in Wine 11.23 for a reset, by commit 837eaae30522, which no longer makes the context anew there; its message names another fault. The two stores keep their order in `device_context_add`.
* Next: when Proton is updated to a Wine of 11.23 or later, take the alternate crash out of the reference. A report needs only the order of the two stores.

## Mesa's crocus loses a row or a column of a viewport that lies between two pixels

* Project: Mesa 26.3.2, nixpkgs' `mesa-26.3.2`, the crocus gallium driver.
* Fails: a draw with a viewport at a fractional position misses pixels whose centers the viewport holds, and may fill ones it does not. The driver makes a scissor from the viewport's edges (`crocus_state.c`, the scissor of `crocus_upload_dirty_render_state`) by cutting the fraction of each edge off, where the edge has to go to the next pixel center. It also leaves `viewport_subpixel_bits` at 0 (`crocus_screen.c`, beside `max_viewports`), so that a program is told that viewports are whole, while the GPU keeps 8 bits.
* Found: 2026-12-28 on the LENOVO, a Haswell HD 4400, in the fix-up 2026-12-28-graphics, while looking for scenery that a game did not show under WineD3D. The fault was not its cause.
* Reproduction: `dev-log/95-ext4/graphics/viewport.py` draws a square into 8 x 8 pixels with 8 viewports, 6 of them between pixels, and compares the pixels with the centers inside. Its first line that opens libEGL takes nixpkgs' library.
* Evidence: the runs of that program on 2026-12-28: 4 of 8 viewports wrong on crocus, 0 of 8 on llvmpipe of the same Mesa, and 0 of 8 on crocus with the patch.
* Rach2: `nix/devices/crocus-viewport.patch` rounds the scissor's edges to the pixel centers and names 8 bits, from Gen 6 on, in the 64-bit and the 32-bit driver of the Lenovo's system.
* Status: unreported. The main branch had the same lines on 2026-12-28.
* Next: look at how iris rounds the same edges, run piglit's viewport tests on the patched driver, and send the patch to Mesa's GitLab.

## WineD3D widens the empty depth range of a Direct3D 11 program

* Project: Wine 11.0 as in GE-Proton11-12 and in Valve's Proton Experimental of December 2026; the source read is the release's Wine with Staging's and GE's patches.
* Fails: a Direct3D 10 or 11 program that draws with a viewport whose `MinDepth` and `MaxDepth` are equal, or closer than 0.001, draws over a range of 0.001 in its place. `wined3d_viewport_get_z_range` (`dlls/wined3d/wined3d_private.h`) widens the range so for every feature level. Its comment gives the reason, Direct3D 9 games that set an empty range and expect the whole.
* Found: 2026-12-28 on the LENOVO, in the fix-up 2026-12-28-graphics. A Direct3D 11 game with a reversed depth buffer draws its sky at 0 to 0, the far end; at 0 to 0.001 the sky lay before the mountains at the horizon, which were not to be seen.
* Reproduction: a Direct3D 11 program that draws a square at depth 0.0005 and then one over the whole viewport with `MinDepth` and `MaxDepth` 0 and the comparison `GREATER_EQUAL`: the second must not cover the first. The program is not written.
* Evidence: with the comparison in the running game's `wined3d.dll` changed in memory the mountains showed, and with it back they went, three times in turn, on 2026-12-28.
* Rach2: `vendor/gnu/proton/wined3d-depth-range.patch` widens the range below feature level 10 alone; the NixOS system's Proton has it (`nix/apps/games/Readme.md`).
* Status: unreported. The main branch had the same rule on 2026-12-28.
* Next: make the program a test of `dlls/d3d11/tests`, run Wine's d3d8, d3d9 and d3d11 tests with the patch, and send both to WineHQ's GitLab.

## Xfce leaves the display lit behind its blank screen saver

* Project: Xfce Power Manager 4.20.1 and Xfce Screensaver 4.20.2, nixpkgs' packages, under Wayland.
* Fails: the screen saver, set to blank, paints the screen black after its idle time, 5 minutes by default, and the power manager turns the display off after a time of its own, 15 minutes by default. In between the screen is black with its backlight on, and it stays so without end while a program holds the session awake, since the power manager's idle notification honors inhibitors and the saver was up already.
* Found: 2026-12-28 on the LENOVO, in the fix-up 2026-12-28-graphics.
* Reproduction: leave a session with the default settings alone and read `/sys/class/drm/card0-eDP-1/dpms` and the backlight's `bl_power` from the fifth minute on.
* Evidence: on 2026-12-28 the screen was black at 16:13 with `dpms` On, and Off at 16:14:02, 15 minutes after the last input.
* Rach2: `nix/desktop/power-manager-blank.patch` has the power manager follow the saver's `ActiveChanged` and turn the display off 10 seconds after a blank saver comes up. It takes input from ext-idle-notify's version 2, which ignores inhibitors, so that a key lights the display whatever holds the session awake.
* Status: unreported. Whether Xfce's list has it was not looked up.
* Next: look for it among the issues of both projects; the repair may belong in the screen saver, which asked the X server for DPMS under X11.

## WineD3D refuses a shader whose immediate constant buffer has more than 4096 values

* Project: Wine 11.0 as in GE-Proton11-12; the source read is the release's Wine, whose code here Staging's and GE's patches leave alone.
* Fails: a Direct3D 11 shader with an immediate constant buffer of more than 1024 rows is not created, and what the program does with it is skipped. Direct3D allows 4096 rows of four values (`D3D11_REQ_IMMEDIATE_CONSTANT_BUFFER_ELEMENT_COUNT`); `shader_sm4_read_shader_data` (`dlls/wined3d/shader_sm4.c`) counts values and compares the count with `MAX_IMMEDIATE_CONSTANT_BUFFER_SIZE`, which is 4096.
* Found: 2026-12-28 on the LENOVO, in the fix-up 2026-12-28-lighting, in a Direct3D 11 game that computes its indirect light in a compute shader with 1028 rows. All that the sun did not reach was black.
* Reproduction: `dev-log/95-ext4/graphics/constant_table.c` runs a compute shader that copies such a table, and counts the rows that come out wrong. `constant_table.exe 1024 1028 2048 4092` prints `no shader` for all but the first, in 64 bits and in 32, and with the patch `0 wrong` for each.
* Evidence: Wine's log of the game, with `warn+d3d,warn+d3d11,fixme+d3d_shader`: `Unexpected immediate constant buffer size 4112`, `Failed to create wined3d compute shader`, and then `No compute shader bound, skipping dispatch` 79 times. A count of the OpenGL calls had 0 compute dispatches among 246,116 draws, and with the patch one in each frame; the scene was lit.
* Rach2: `vendor/gnu/proton/wined3d-constant-table.patch` counts the limit in rows and allocates the table at its size; the NixOS system's Proton has it (`nix/apps/games/Readme.md`). A table of the full 4096 rows is created but not run: WineD3D gives the table to OpenGL as a uniform array, which with the shader's other uniforms passes Mesa's 16384 components for a stage. A constant array in the shader ends the same way, since Mesa makes a uniform of it; a uniform block of its own would do.
* Status: unreported.
* Next: look at Wine's main branch for the same limit, make the program a test of `dlls/d3d11/tests`, and send both to WineHQ's GitLab.
