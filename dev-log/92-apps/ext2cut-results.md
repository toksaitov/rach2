# Ext2 power cuts

Task [#6327](https://github.com/toksaitov/rach2/issues/6327) ran on QEMU with KVM on the testing host, with at most six replay workers. The i686 and x86-64 kernels were built from candidate `e3b3f5b8d5`. The five original loads came from that tree.

QEMU logged writes and flushes at the virtual disk. The power-cut replay draws the writes the disk keeps after its last flush. The plain-kill replay keeps the whole prefix ending at each write. The five original loads use the seed only in the replay, so each recorded history gives three power-cut samples and one set of plain kills. The judge runs `e2fsck -fn` and checks the bytes and paths of synced files.

## i686

All five original cases passed. The table gives the power-cut counts by seed. Plain kills cover each write of the shared history once.

| Case | Power cuts, seed 6315 | Seed 1 | Seed 2 | Plain kills |
| --- | ---: | ---: | ---: | ---: |
| `tree` | 2,058 | 2,058 | 2,058 | 12,601 |
| `mix` | 7,998 | 7,998 | 7,998 | 16,895 |
| `names` | 672 | 672 | 672 | 11,457 |
| `names-mix` | 7,998 | 7,998 | 7,998 | 21,646 |
| `moves` | 7,782 | 7,782 | 7,782 | 3,041 |

The `ops` load and judge came from [#6319](https://github.com/toksaitov/rach2/issues/6319) at `5f92dd2e37`. The seed also chooses guest operations, so each seed has its own write history. Each of the following replays passed.

| `ops` seed | Power cuts | Plain kills |
| --- | ---: | ---: |
| 1 | 6,732 | 3,570 |
| 2 | 6,954 | 3,835 |
| 3 | 7,080 | 3,731 |
| 4 | 6,786 | 3,801 |

## Small volumes

The candidate mounts ext2 with 1 KiB or 2 KiB blocks read-only because the buffer cache writes a whole 4 KiB buffer. Two dependent metadata blocks in one buffer cannot be written in order. This rule is independent of inode size, `filetype` and `sparse_super`. All eight mount probes returned `EROFS` from `mkdir`. The probes crossed both block sizes with 128-byte and 256-byte inodes on both architectures, with `filetype` and `sparse_super` disabled. The kernel logged the block-size rule in each boot. The requested `ops` seeds 1 to 3 could not run on those shapes.

## Volume in a file

The guest mounts the virtio disk as ext2, attaches its preallocated 64 MiB file to `/dev/loop0`, and runs `ops` on the ext2 volume in that file. The replay applies each cut to the outer disk. It checks the outer file system and uses the sectors of the backing file in that same cut to check the inner file system and its synced files. It verifies that the log leaves the backing file's name, size and block pointers intact, and compares the reconstructed whole inner image to an independent extraction after unmount.

On x86-64 with `ops` seed 1, both volumes passed all 7,998 power cuts and all 4,033 plain kills.

## Kept frees and renames in one block, cut at every write

Task [#6449](https://github.com/toksaitov/rach2/issues/6449) tested two changes of 16 December by power cuts. The first is ef5aebe4a, under which a small truncate keeps its frees for later. The second is 51ed84201, ef10799de and 2367c17ef, under which a rename within a directory leaves the old name's removal in the cache. The loops ran on the testing host, on x86-64. The cases are `truncs`, `renames` and `renames-beside`, on a 16 MiB volume of the installed root's features, as `rach2/sys/fs/ext2.Readme.md` describes them.

The replay cuts the power after every write. Of the writes since the last flush, each cut keeps all of them, or all but one for each one in turn, or the last alone, or two parts drawn by the seed. A write is not lost alone when a later kept write covers it whole. After each cut, `e2fsck -fn` judges the volume, along with the bytes of every file and the synced files under their names. Every volume that passes is then mounted writable by the same kernel, eight to a boot, so that the kernel's check repairs it. The same judge runs again after the repair. There, a mount left read-only, a mount with no unmount, a link count other than the names, and the `..` of a directory no name reaches naming a directory the root reaches are faults as well (6eecdca8c).

### The kernel of 4f353d8447

The manager named 4f353d8447 in place of e2e1576a6, since it holds the repair of #6447. Every cut of every seed passed, and so did every cut again after the mount's repair. Loops m and a and the manager ran these, each from its own run of the load, with `replay.py` of 6eecdca8c or later.

| Case | Seed 6315 | Seed 1 | Seed 2 | Seed 3 | Seed 4 | Cuts |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `truncs` | 18,039 | 18,314 | 19,837 | 19,641 | 17,097 | 92,928 |
| `renames` | 2,750 | 2,738 | 2,737 | 2,752 | 2,739 | 13,716 |
| `renames-beside` | 10,983 | 10,496 | 9,792 | 10,457 | 11,117 | 52,845 |

That makes 159,489 cuts, every one also mounted and judged again. A `truncs` load writes 3,874 to 4,126 times, with 1,301 to 1,429 flushes. A `renames` load writes 1,063 times with 543 flushes, the same for each seed, since one process runs alone and the seed changes only the sizes and the parts a cut keeps. A `renames-beside` load writes 3,651 to 4,142 times.

After each `truncs` load's last sync and unmount, `e2fsck -fn` passes the volume with no line: 18/4096 files, 3236/4096 blocks. In the log of e2e1576a6, 5,233 times a block that a file held at one flush was held by no inode at the next while its bit was still set. These are kept frees waiting between flushes, 860 blocks in all, each freed and kept 5 to 8 times. Of them, 907 waited one flush, 2,590 two to five, 1,698 six to 64, and 38 waited 137 flushes. 5,211 ended with the bit cleared and 22 with a new owner, and none was still waiting at the last flush.

### Each order broken on purpose

Each run below used e2e1576a6 with one order broken in `rach2/sys/fs`, on seed 6315, and every one failed. A replay stops each of its parts at its third failed cut, so the counts are lower bounds. Every failure showed in `e2fsck -fn` or in a file's bytes right after the cut, before the mount.

| Order broken | Case | First failed cut | What the cut shows |
| --- | --- | ---: | --- |
| `punch_free_now`: a kept free's bit clear and descriptor write lose `WRITE_AFTER` | `truncs` | 325 | The request that writes the group descriptors and the block bitmap together clears the bits of blocks 3330 and 3332-3335, while inode 51, a maker's directory, and inode 52, its file, still name them on the device. At least 258 of 20,794 cuts fail, all with blocks in use marked free. |
| `name_unwritten`: every old name counts as one the device never had | `renames` | 34 | The inode table lowers the count of `/s0/a.1` to 1, while the flushed directory block holds both `a.1` and `a.1.o`. At least 48 of 2,047 cuts fail. |
| the same | `renames-beside` | 64 | `b.2`, removed in the cache alone, names the inode of `b.4` (loop v). |
| `dir_replace`: the new name over a file stays in the cache | `renames` | 29 | `a.1` still names the old file's inode, which `a.1a` has now (loop v). |
| the same | `renames-beside` | 1889 | `a.27` names a freed inode (loop v). |
| `name_unwritten`: its note holds though the block was written since | `renames` | 165 | In an editor's save, the count falls to 1 before the old name goes (loop v). |
| the same | `renames-beside` | 315 | Inode 51 is freed while the block with the removal of `c.12` is not on the disk (loop v). |

### What the runs do not judge

* A disk may keep part of a request of many sectors, but the replay keeps or loses each request whole.
* The cuts do not cover every subset of the writes after a flush. Every pair is kept and lost in both orders, but not every set of three or more.
* The second judge runs only on the cuts that `e2fsck -fn` passed first.
* A cut inside the check's own writes is not judged, since the guest syncs and unmounts before the host reads the volume.
* The `/ballast` of `truncs` is not judged. In the phase `enospc` it takes the kept frees, so a ballast whose pointer reached the disk before its data would show a cut file's old records and pass (loop d).
* A file or directory whose name and inode both go is not judged. That is what a stale inode-table block written with a stale directory block would leave. The digest catches a synced file lost so, but nothing catches the makers' directories or their unsynced files (loop d).
* The free counts of a group and of the superblock are not judged either way, also after the repair.
* The timing between processes varies only with the seed and with the host's load. Nothing forces a particular order of two processes.

## A save beside a large copy

Task [#6569](https://github.com/toksaitov/rach2/issues/6569) took the repair of [#6540](https://github.com/toksaitov/rach2/issues/6540) from `later/save-wait` onto `milestone/92-apps-rdpfix`. An inode's `fsync`, and the commit of its new name, write that inode's part of the inode table block alone. Each neighbour whose slot may name blocks the device lacks goes as the device holds it (`bcache_sync_slot`, `bcache_order_slot`). The runs below used KVM on the testing host on 2026-12-19. The repaired kernels were built from `task/6569`, and the control kernels from the milestone branch at 225f84568, the same tree without the repair.

### The new case

`saves-copy` saves four synced files of 2,500 bytes eight times, as an editor saves with an `fsync` before the rename. Before each save, a copy grows by 1 MiB without a sync. The copy's inode, 17, shares the files' table block, which holds inodes 17 to 32. The volume has the root's features, is 64 MiB and has groups of 4 MiB, so the copy's 8 MiB cross groups and reach its double-indirect block. The flusher's periodic write-back is stopped and the dirty thresholds are raised, so only the saves and the load's syncs write. `check.py` counts the copies' blocks each save writes between the guest's mark before its create and the mark after its rename.

| Kernel | Architecture | Writes per save | Flushes | Copy blocks per save | Create, write and `fsync`, ms | Rename, ms |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| control | x86-64 | 11 to 13 | 5 to 6 | 257 to 259 | 27.4 to 33.6 | 6.1 to 7.1 |
| control | i686 | 11 to 13 | 5 to 6 | 257 to 259 | 28.0 to 35.6 | 6.4 to 7.6 |
| repaired | x86-64 | 9 to 10 | 4 | 0 | 20.8 to 22.8 | 8.6 to 13.0 |
| repaired | i686 | 9 to 10 | 4 | 0 | 22.3 to 29.5 | 6.1 to 7.2 |

On the control kernel, each save wrote every block the copy had dirtied since the previous save: 256 data blocks and the pointer blocks above them. In every save on both kernels, the saved file's inode was 18 to 22, in the copy's table block. On the control kernel the case fails at each of the eight saves. The guest's times are for the record only, since the log goes to the host's disk, which writes 1 MiB in a few milliseconds. The timed load below shows what the copy's blocks cost a save.

On the repaired kernel, the two saves the repair leaves to the whole write took it, as #6540's limits say. A save whose new name went into the directory block holding a second copy's name, which the device lacked, wrote 2,308 blocks of the copies, all of their dirty blocks. A save right after two `mkdir`s in the copy's table block wrote 259, copy 0's last 1 MiB and its pointer blocks.

The replay cut the power at every write. Of the writes since the last flush, each cut lost each one in turn, and every volume `e2fsck -fn` passed was then mounted writable by the same kernel and judged again. Each copy must hold its own bytes in every block below its size. On each architecture, the log had 149 writes and 59 flushes, and all 674 cuts passed both judges.

The manager merged the two kernel commits into the milestone branch at 992f516aa, with a count in `slot_held` renamed. Rebased onto c1ec175fb, `saves-copy` passed again on both architectures. Each near save wrote 9 or 10 blocks with 4 flushes and none of the copies', the name save 2,308 of the copies' blocks and the mkdir save 259, and all 674 cuts passed both judges.

### The power-cut rounds

The cases below ran on the repaired kernel at seed 6315, each on both architectures, cut and judged as the earlier sections describe. Every cut passed. `sizes` ran in a first launch, stopped once it had passed, and the rest in a second.

| Case | Cuts on x86-64 | Cuts on i686 |
| --- | ---: | ---: |
| `sizes` | 846 | 846 |
| `saves` | 15,038 | 15,038 |
| `truncs`, at every write and mounted | 21,732 | 20,464 |
| `renames`, at every write and mounted | 2,916 | 2,916 |
| `renames-beside`, at every write and mounted | 10,439 | 10,358 |
| `ops-root` | 21,328 | 21,379 |
| `ops` | 13,261 | 13,206 |

Seeds 1 to 4 of `truncs`, `renames` and `renames-beside` were started and then stopped after a minute, unjudged, since the manager runs ext2cut and persist on both architectures at 992f516aa, which holds the same kernel code.

### The save beside a copy, timed

`save-wait/beside.c` is the guest's process 1 and `save-wait/run.sh` boots it on each kernel in turn, in QEMU under KVM with 4 processors and 6 GiB. The volume is a sparse file of 24 GiB on the testing host, made with the features of the LENOVO's data partition and attached as a virtio disk. A child copies a sparse file of 4 GiB with reads and writes of 128 KiB, as `cp` does, while the parent saves a document of 4 KiB ten times, half a second apart: a create, a write, an `fsync` and a rename over the old one. In the row "near", the document's inode, 15 or 16, shares the copy's table block with the copy, 14. In the row "far", 64 files lie between, and the document's inode is 79 or 80, four table blocks away. The figures are for the saves that ended while the copy ran, from the create to the end of the rename, in seconds. The demo's kernel is e8df5a1c38 and the control is the milestone at 225f84568. Each round ran the three kernels in turn, and two rounds ran one after the other, on 2026-12-19, while other accounts kept the host at a load of 30 to 37 on its 32 threads.

| Kernel | Round | Near saves during the copy | Near, middle | Near, longest | Far, middle | Far, longest | Copies, s |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| demo | 1 | 10 | 1.35 | 2.41 | 0.66 | 1.44 | 23.6 and 51.1 |
| demo | 2 | 10 | 2.26 | 2.61 | 0.74 | 2.19 | 36.4 and 39.6 |
| control | 1 | 7 | 1.99 | 3.96 | 0.36 | 0.49 | 23.0 and 17.9 |
| control | 2 | 7 | 1.91 | 3.45 | 0.25 | 0.36 | 21.2 and 14.6 |
| repaired | 1 | 10 | 0.36 | 0.58 | 0.41 | 0.72 | 20.2 and 17.8 |
| repaired | 2 | 10 | 0.27 | 0.39 | 0.30 | 0.44 | 13.6 and 13.9 |

Every far row had ten saves during the copy. On the control kernel, the middle near save took five to eight times the middle far one: its `fsync` took 0.51 to 3.32 s and its rename 0.62 to 2.21 s. The copy ended before the eighth near save did, and the three saves that ended after it took 0.08 to 1.66 s. On the repaired kernel, a near save took what a far one did, below the demo's in both rows. The demo's saves were slower in both rows, and its copies took longer.

The demo's figures of 17 December (#6502) came from m3's load in QEMU guests on the same host: a longest save of 88, 36 and 19 s on the kernel of that day against 4, 6 and 5 s on the demo's, and in m3's table of 22:10 a middle of 2.9 s and a longest of 7.3 s on the demo's kernel. That load is not in the repository and its volume and memory differ from these, so the figures compare only within each run. In both, the kernel before the repair saves slowest beside the copy. Here, after the repair, the longest near save is below the demo's middle one.

`e2fsck -fn` passed every volume after its guest powered off.
