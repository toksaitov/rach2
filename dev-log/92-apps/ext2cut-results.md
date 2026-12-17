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
