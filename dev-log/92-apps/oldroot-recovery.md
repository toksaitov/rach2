# The new recovery and the older system's root after a power cut

[Issue #6427](https://github.com/toksaitov/rach2/issues/6427) asked whether the recovery system that the install puts on the Lenovo's partition 2, that of e2e1576a6, mends partition 3, the older system of 0ebf4af22e that the machine keeps as its fallback, after a power cut, and whether the older system starts on what it mended. It does. On 72 cuts of an older system writing as a desktop does, the new recovery's `e2fsck -p` ended with status 1 every time and left a volume that `e2fsck -fn` finds clean, with the same features, every synced file and every file nobody touched as it was. The older system then started 297 times on those volumes, writable each time. The older recovery stops at status 4 on 44 of the 72 and waits for a person; the new one never does. On 2 cuts the older system armed the check by itself, and the machine went through the new recovery and back to the older system with nothing left for `e2fsck`.

## How it ran

* The testing host, QEMU 10.2.1 with KVM, x86-64, on 2026-12-17 from 09:50 to 10:15 (UTC+6).
* The disk: the older checkout's `rach2-sealed.disk`, made by `make ARCH=x86_64 rach2-sealed-disk` at 0ebf4af22e: GRUB, its menu, its kernel in both slots, and on partition 3 its metal root, whose init is `init-metal`, as the GNU root's is. `tools/image/mkext2.sh` makes both roots and requires the same features of each: `resize_inode`, `filetype`, `sparse_super`, `large_file` and `extra_isize`. Partition 2 has the recovery of e2e1576a6, `boot/recovery` and `boot/recovery.krffs`, built by `make ARCH=x86_64 rach2-recovery rach2-recovery-image`. Nothing came from the Lenovo.
* The load, [oldroot-recovery/load.sh](oldroot-recovery/load.sh), as root at the older system's console, 8 rounds in run 1 and 12 in run 2. Each round writes 30 small files, two of them given to uid 1000 and one made mode 600. It appends to a file that grows and renames a new copy over a file with no sync. It removes the round before last's small files, makes a directory three deep with a file in it, and removes the last round's. It saves a file as an editor does: written to a second name, fsync, renamed over the file, fsync of the directory. It makes a new file of mode 640 owned by uid 1000, synced with its directory. Every other round ends with a full `sync`. Each line of a file names the file, its version and its line. The load says on the console when a file is synced and before it changes or removes one, and waits for the host's answer, so the host knows how far the log had come.
* [oldroot-recovery/oldcut.py](oldroot-recovery/oldcut.py) logs every write and flush with QEMU's blklogwrites driver and cuts the log as ext2cut's `replay.py` does: a cut keeps every write before the last flush and a random part of those after it, and half the cuts fall just before a flush, where the most writes are in flight. Run 1 has 918 log entries, 500 notes and 31 cuts from seed 6427. Run 2 has 1,383 entries, 794 notes and 41 cuts from seed 6428. The cuts kept 0 to 30 writes past their last flush, and `e2fsck -fn` finds faults on 62 of the 72 cut volumes.
* Each cut disk is started three ways. As it is, through GRUB. By the new recovery's check alone, with `rach2.fsck=UUID` as the older `bootctl fsck` arms it, and then the older system through GRUB ten times in a row on every third cut and once on the others, each start ending in `poweroff`. By the older recovery's check alone. After each, the host reads partition 3: `e2fsck -fn`, `dumpe2fs -h`, every file the load had synced and not changed since, with its bytes, mode and owner, all 1,860 files of the root that the load and the system did not write, with theirs, and every file of the load, which must hold its own lines and no other file's.
* [oldroot-recovery/arm.py](oldroot-recovery/arm.py) follows the older system's own arming of the check through the menu on two kept cuts. One is run 1's cut at entry 392, which the script arms with the older `bootctl fsck` at the console. The other is run 2's cut at entry 407, which the older init armed by itself. Each runs under the older disk's menu, and under the new build's boot partition with the older kernel in its fallback slot and `saved_entry=fallback`, as an install leaves the machine before its commit. [oldroot-recovery/summ.py](oldroot-recovery/summ.py) counts a run.

## Results

| | Run 1, 31 cuts | Run 2, 41 cuts |
| --- | --- | --- |
| The older system started as it is | up on partition 3 on all 31 | up on all 41 |
| Its kernel's check at the mount | keeps lost blocks and orphan inodes for e2fsck and mounts writable on 27 | the same on 29; leaves the root read-only on 2 |
| Recovery's check armed by the older init | none | the 2 read-only roots: the new recovery's status 1, then the older system writable, `e2fsck -fn` clean |
| The new recovery's `e2fsck -p` | status 1 on all 31 | status 1 on all 41 |
| Partition 3 after it | clean, features unchanged, no synced or untouched file changed | the same |
| Inodes it put in `/lost+found` | 1 to 31, on 20 cuts | 1 to 31, on 24 cuts |
| Starts of the older system after it | 130, 10 in a row on 11 cuts; all writable; still clean | 167, 10 in a row on 14 cuts; all writable; still clean |
| The older recovery's `e2fsck -p` | status 1 on 11, status 4 on 20 | status 1 on 17, status 4 on 24 |

The inodes in `/lost+found` are files the load was removing when the power went. The older kernel's check counts them as orphans and keeps them for e2fsck, and `e2fsck` finds them unattached. The new recovery's `/etc/e2fsck.conf` lets `-p` attach them to `/lost+found` ([../../vendor/e2fsprogs/Readme.md](../../vendor/e2fsprogs/Readme.md)). The older recovery has no such file, so its `-p` stops at status 4 on an unattached inode, on 28 cuts, or on an unconnected directory, a directory being made or removed when the power went, on 16, and that recovery stays up. Both run e2fsprogs 1.47.4, and neither mounts partition 3.

Arming through the menu: all four runs of `arm.py` went from the older system to the new recovery's check, status 1, and back to the older system writable, with no fault on the volume. Under the new boot partition the older system came back by the fallback entry, `rach2.slot=fallback`, with `saved_entry` still `fallback`.

Unsynced files: `grow.log` ends in up to 2491 NUL bytes on 17 cuts, where its new size reached the disk before its data. No file holds another file's bytes.

## What the older system does on its own

The older kernel leaves the root read-only only when its check at the mount stops at a fault, here an orphan directory whose `..` names no orphan directory, and only then does the older init arm recovery's check. On the 56 cuts where it kept something for e2fsck, the older kernel mounted the root writable with its error bit set, and the older `bootctl` of 0ebf4af22e cannot arm a check for such a volume; that came later, with `bootctl booted`. Partition 3 then keeps what the kernel left for e2fsck until a check runs. That is so with either recovery on partition 2.

## Not covered

The real GNU root, with its programs and its desktop's writes; the menu that `rach2-install` writes, where the new build's own GRUB disk stood in for it, as #6419 walked the install's menu; the machine after the commit, whose saved default is the new system, so that recovery's restart goes there; extended attributes, symbolic and hard links in the load; i686.
