# The mounts of volumes without the big lock

Task #6954, of step 94-9 of [plan.md](plan.md). Written on 24 December 2026 and read beside Linux 6.18.67. A volume is mounted, remounted and unmounted without the big lock, and so are the files of disks and loop devices read, opened and commanded, a swap area turned on, and the machine shut down. The code is on `later/lock-out`, 7b64937f1a. Nothing of it is installed, nothing has run on the LENOVO, and no suite has run.

* **A mount with its unmount takes the lock 0 times** for ext2, FAT32, exFAT and KRFFS. It took it 16 to 29 times and held it for as long as the disk took, 3 to 6 ms.
* **What a disk is sent, and in which order, has not changed** ([below](#the-disks)). One answer has: a power off that meets a file just removed now leaves its ext2 volume clean.
* **Eighteen races were forced** on x86-64, i686 and the lock checker's kernel, and one more at a power off. With the protections none went wrong and the checker reported nothing. Without its own each went wrong.
* **Five faults of the old kernel went with it**, [below](#faults-met-on-the-way). One refused an unmount as busy for a file nobody had open.

## The counts

[count.c](volumes/count.c) makes each call 50 times in a guest of four processors and reads `bkl/calls`. The base is 4327f46b32. Holds of one call and their length on x86-64; i686 and the checker's kernel have the same holds.

| Call | Before | us | Now |
|---|---:|---:|---:|
| `mount` and `umount` of ext2 | 25 | 5831 | 0 |
| of FAT32 | 16 | 2985 | 0 |
| of exFAT | 29 | 4640 | 0 |
| of KRFFS on a loop device | 29 | 4280 | 0 |
| ext2 made read-only and writable again | 19 | 3161 | 0 |
| ext2 made synchronous and back | 3 | 1134 | 0 |
| `FSCONFIG_CMD_RECONFIGURE` of ext2 | 1 | 0.2 | 0 |
| `LOOP_SET_FD` and `LOOP_CLR_FD` | 3 | 1147 | 0 |
| `BLKRRPART` | 3 | 1506 | 0 |
| `BLKGETSIZE64`, `lseek` of a disk | 1 each | 0.04 | 0 |
| a read of a disk, 4 or 64 KiB | 3 | 30, 37 | 0 |
| open and close of a disk, a partition or a loop device | 2 | 1.0 to 1.7 | 0 |
| `swapon` and `swapoff` | 3 | 11 | 0 |

**The installed desktop** makes some 1,700 mount calls in a start, nearly all of them the binds of its sandboxes. They took the lock 167 times and take it 148 times: the volumes among them are few, and the rest is the look at the attributes of places in `/proc` that are bound (`vfs_getattr_any`). A user's mounts after the login, an ext2 and a FAT32 on loop devices, a tmpfs and a bind, took it 44 times and take it 0 times. [start.sh](volumes/start.sh) counts both. The system logs in, shows its desktop, mounts, and shuts down with every volume clean.

**Beside others** the gain is larger. [crowd.c](volumes/crowd.c) runs eleven loads at once for some seconds and reads back each file it wrote. The two kernels ran side by side, on x86-64:

| Rounds | Before | Now |
|---|---:|---:|
| ext2: mount, write, remount, unmount | 31 | 48 |
| FAT32 | 81 | 94 |
| exFAT | 37 | 53 |
| ext2 on a USB stick | 26 | 33 |
| KRFFS on a loop device | 3,963 | 9,396 |
| ext2 on a loop device that comes and goes | 387 | 243 |
| `swapon` and `swapoff` | 413 | 2,270 |
| opens and reads of two disks | 574 | 946 |
| `BLKRRPART` | 423,343 | 1,198,576 |

The loop device's own row does less, since the ten others now run beside it.

## What the lock guarded

| Data | Who counts on it | Now | Linux 6.18 |
|---|---|---|---|
| a partition between the look that found it and its claim | `mount`, `swapon`, against `BLKRRPART` and a stick that goes | `devfs_window_claim`: the look and the claim in one hold of `disks_lock` | `bd_prepare_to_claim` under `bdev_lock` (block/bdev.c:577) |
| the opens of a disk's node, and its one writer | an open, a close, a scan, a mount | counted and marked in the hold that looks at the window | `disk->open_mutex` (block/bdev.c:940) |
| a scan of one disk against another | `BLKRRPART`, a stick that comes | one scan of a disk at a time (`devfs.c`) | `open_mutex`, and -EBUSY with a partition open (`bdev_disk_changed`, block/partitions/core.c:642) |
| the attachment of a loop device | its commands, a mount, the last unmount, a stick that goes | each deciding step is one hold of `loop_lock`; `mounts` counts the mounts on it, `releasing` marks the one thread that lets go | `lo_mutex` (drivers/block/loop.c:75), Lo_rundown (1222) |
| the offset of a disk's description | reads and writes, against a seek | the description's lock, held across the transfer | `f_pos_lock` |
| the static staging buffer of raw reads, for want of memory | two transfers at once | `raw_lock` | none: Linux reads through the page cache |
| the read-only flag of a mount whose device fails | a remount, beside a failed write | one rule in one hold of `mount_table_lock`: `vfs_mount_stop` counts the fault and keeps the first error, and `remount_store` leaves the mount read-only when the count moved | `reconfigure_super` under `s_umount` (fs/super.c:1019); `ext2_error` sets `SB_RDONLY` (fs/ext2/super.c:80) |
| the record of a mount in the walk of a failed device | `vfs_device_failed` | an RCU read section | no walk |
| the bitmap of a volume's check | the first mounts of ext2, FAT32 and exFAT | taken and given back by an atomic exchange, so one check runs at a time and the next mount waits | none: Linux does not check |
| the table of names of a tmpfs, made at the first mount | two first mounts | a mutex | none |
| the pages of a volume's mapped files at its end | `filemap_unmount` | the locks of the files' pages | `generic_shutdown_super` (fs/super.c:612) |
| a KRFFS root between its last flush and the clear of its dirty flag | the shutdown | the root's namespace lock, taken for good before the flush (#6944) | `s_umount` |
| one remount at a time | every remount | `vfs_mntns_hold`, as before | `s_umount` (fs/namespace.c:3340, fs/fsopen.c:270) |

The disks' table and the loop slots have spinlocks that take no other lock below them. Whatever sleeps, a sync, a close, a read of a table, runs between two holds, and the second looks again.

## Each type

| Type | Its mount and its end | A remount |
|---|---|---|
| ext2 | without the lock | without; the volume's own gate keeps the writers out |
| FAT32, exFAT, `fuseblk`, FUSE, virtiofs, the overlay | without | no `remount`: a change to read-only is -EINVAL, as before |
| KRFFS | without, since #6945 gave it locks of its own | none, the same |
| tmpfs, debugfs | without | without |
| `proc`, `sysfs`, `devtmpfs`, `devpts` | without | none |
| pstore, mqueue, cgroup2 | under the lock (`mount_big`) | without |
| nsfs, fusectl | under the lock | none |

A type says that it needs no lock by `VFS_ENDS_MOUNTS`. The five left under it are mounted once in a start and hold no disk.

## The disks

[requests.c](volumes/requests.c) mounts, writes, remounts and unmounts in a fixed order, under QEMU's `blklogwrites`. [requests.py](kernel-threads/requests.py) gives the number of requests and a digest of their kinds, places and lengths in order. Eight guests, old and new, x86-64 and i686, two runs each, gave one line for each volume:

| Volume | Writes | Flushes | Digest |
|---|---:|---:|---|
| ext2 | 411 | 322 | 01716bef0b3b |
| FAT32 | 356 | 341 | 06c8768c9d8c |
| exFAT | 305 | 200 | 1dbb24d3a0ed |

KRFFS was not measured: its mount and its unmount run the code they ran before.

## The races

[races.c](volumes/races.c) forces each on a kernel of [hold.py](volumes/hold.py), which stops one thread inside the window until the other has gone on, or for as long as it waits. `race.off` leaves the protections out. After each run e2fsck, fsck.fat and fsck.exfat read the volumes.

| Race | Without | With |
|---|---|---|
| two first mounts of a tmpfs | the second's name is lost | it waits, the name is there |
| a mount's claim and a scan | both answer 0, and the table goes from under the mount | the scan is EBUSY |
| an open and a scan | an open of `disk1p1` gets another partition's sectors | ENXIO |
| two writers of one disk | both open it | the second is EBUSY |
| two scans of one disk | a table of both | the right table |
| two attachments of one loop device | both answer 0 | the second is EBUSY |
| a detach and a mount | both answer 0, a volume on nothing | the mount is ENXIO |
| two detaches and an attach | the new file is let go | ENXIO, and the attach EBUSY |
| a device that clears itself, and an open | the open answers 0 and every read ENXIO | it stays attached |
| an attach and a shared mapping of the file | both answer 0 | the attach is EBUSY |
| two reads by the static buffer | the bytes of the other disk | its own |
| a read and a seek of one description | the seek is lost | the seek waits |
| a remount and a failed write | the failed volume is writable | read-only |
| a failed write and an unmount | the record is freed under its reader | it is there |
| an unmap and another thread's release | the unmount is EBUSY | 0 |
| an attach and a stick pulled | attached to a file whose disk is gone | EIO |
| a mount and another stick | the next stick takes the claimed place, `disk6` | it is `disk7`, the mount EIO |
| the checks of two FAT volumes | a page fault stops the kernel, but on i686 | the second waits |

* **At a power off** [power.c](volumes/power.c) changes a KRFFS root on another processor, and [power.py](volumes/power.py) puts 30 ms between the flush and the clear of the dirty flag. No change came in between on the three kernels. With the root's namespace lock given back first there were 2 to 29, and the disk was marked clean all the same. That lock at a power off is #6944's, c106b7a100; [krffs.md](krffs.md#faults-met-on-the-way) has the fault.
* **A file that is let go 30 ms into a power off** ([leave.c](volumes/leave.c)) left the ext2 root and an ext2 volume marked in use on the base, on all three kernels, and leaves both clean now.
* **One after another**, [answers.c](volumes/answers.c) asks for the same answers with no race: a second writer, and a stick pulled from under a swap area.

## Faults met on the way

All were on the base too.

* **An unmount or a remount was refused as busy for a file nobody had open** (19c61ca8c8). A mapped file's last put leaves it on one list for the whole system, and whoever comes first releases it. The thread that had just called `munmap` and `close` went on while another still wrote the file back, and its `umount` met the hold. It now waits for the release of what it put itself, as Linux's `task_work_run` ends a thread's own puts before it returns. A load of four loop devices beside syncs was refused 9, 87, 12 and 12 times in some 300 rounds each on the checker's kernel, and is refused 0 times.
* **A disk could have two writers** (609971b2f2). A program that had the disk open for writing and closed a partition of it, open for writing too, gave the disk's reservation away, and the next open for writing answered 0.
* **A stick took the place of one that was pulled from under a swap area** or a mount being made (609971b2f2), with its name, while swap still wrote to the old one.
* **A remount could make a volume writable whose write had just failed** (24d9aea888). #6947 found the same place, and its rule and this one are now one.
* **A power off left an ext2 volume marked in use for a file just removed** (c9464d556f). An unlink stops counting as a writer before its caller has let the inode go, and the last writer to leave is what wakes the shutdown. Under writers 2 of 22 power offs did so on the base, 6 of 22 once the shutdown no longer waited for the lock, and 0 of 16 now that it waits up to 100 ms for that put. No file was lost: the next mount checked the volume.

The lock checker also reported the shutdown of two FAT volumes as a second take of one lock, which it was not (13798a3f23).

**What stays as it was:** a file that is removed while a program really has it open at a power off leaves its ext2 volume marked in use, by design, and [mapped.c](volumes/mapped.c) shows it. On FAT32 such a file's clusters stay taken, and `fsck.fat` gives them back. `init` ends every program first, so only a direct `reboot(2)` meets either.

## What still takes the lock

* The mounts of pstore, mqueue, nsfs, cgroup2 and fusectl.
* The attributes of a place in `/proc` that a bind is made of (`vfs_getattr_any`), and the renames of paths that the kernel keeps (`vfs_places_renamed`).
* The end of a description of a type that needs it (`ofd_end_big`), which a detach of a loop device may reach.
* A file under a loop device on a type that opens or closes its files under it.
* Some passes of the sticks' driver (`usbdisk.c`) and of virtio's older transports, and the ports of a virtio console, for which alone a shutdown still takes it.

## The checks

* **The kernels.** x86-64, i686 and the lock checker's link at 7b64937f1a, where the counts, the requests, the races, the answers, the crowd and the power offs of a KRFFS root ran. The desktop ran on c1e900c3c3. The landed kernel differs from that in the clean mark of a KRFFS root, in what a KRFFS does when its unmount cannot write the dirty flag, in the stops of the walk gate, which only a test arms, and in comments.
* **The host tests.** Those that name a changed file link, and so do the fuzzers. Only the rows of ext2's nodes were run, for the row this change adds (`shutdown_last_put_row`): they pass, and without the wait the new row fails.
* **Not checked:** no suite, no real disk, no stick but QEMU's.

## Running the programs

`W` is a scratch directory and `TREE` a built tree. [guest.py](volumes/guest.py) makes the disks, runs a program as the init of a guest and has the host's checkers read the disks after it.

    sh memory-files/build.sh SRC now
    sh memory-files/build.sh SRC hold volumes/hold.py
    sh memory-files/build.sh SRC pow volumes/power.py
    python3 volumes/guest.py count now64 now32 nowdep base64
    python3 volumes/guest.py races hold64 hold32 holddep hold64:race.off hold64:race.crash
    LOG=1 python3 volumes/guest.py requests now64 base64
    python3 volumes/guest.py crowd now64 base64
    python3 volumes/guest.py power pow64 pow64:power.off
