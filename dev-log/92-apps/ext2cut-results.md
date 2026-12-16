# Ext2 power cuts on i686 and on a loop device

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
