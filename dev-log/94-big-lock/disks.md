# The table of the disks under a lock of its own

Task #6948, what step 94-3 of [the plan](plan.md) left of the files of `/proc` and `/sys`: the disks, their partitions, the loop devices and the numbers of the devices. The code is in `later/lock-out`, 197db3df8f, and not installed. Nobody else has read it. The base of the counts is 18da05bd78, and Linux's lines are 6.18.67's.

* **No file or name of a disk in `/proc` and `/sys` takes the big lock.** On the base each call took it 1 to 4 times.
* **kueventd never takes it.** While sticks came and went for 20 s it took it 22,034 times on the base, for 120 ms, and waited 2.0 s for it.
* **Fourteen races were forced** on x86-64, i686 and the lock checker's kernel. Without its protection each went wrong, and with it none did. The checker reported nothing.
* **Four faults of the base went with it**, [below](#faults-met-on-the-way).
* **What is written to a disk, and how a device is opened or let go, is as it was.** The changes of the table still hold the big lock, beside the new one.

## The count

[count.c](disks/count.c) makes each call many times in a guest of four processors and reads `bkl/calls`. Holds and their length for one call of the base, on x86-64; i686 has the same holds. **Every row of this table is 0 now**, on both.

| Call | Holds | us |
|---|---:|---:|
| `stat` of `/sys/block/disk0/size` | 3 | 1.2 |
| open and close of it | 3 | 1.5 |
| read of it | 1 | 0.1 |
| a name that is not in `/sys/block` | 1 | 0.5 |
| `stat` of a partition's `start` | 4 | 1.3 |
| `readlink` in `/sys/dev/block` | 2 | 0.9 |
| `stat` through that link | 4 | 2.6 |
| read of `loop/backing_file` | 4 | 2.7 |
| read of a disk's `uevent` | 3 | 1.6 |
| `change` written to it | 1 | 0.4 |
| listing of `/sys/block` | 3 | 2.9 |
| listing of `/sys/block/disk0` | 4 | 3.3 |
| listing of `/sys/dev/block` | 3 | 3.2 |
| `/proc/diskstats`, `partitions`, `disk`, `loop`, `usb`, `vmstat` | 1 each | 0.1 to 0.9 |

Alone, a call takes as long as before or up to 1.7 us less, but for two: `/proc/diskstats` and `/proc/partitions` take 1.7 us more, 3.6 and 3.3 in place of 1.8 and 1.7, since they take the new lock once for each of the 132 places of a node, the empty ones too. The gain is beside others. [sticks.c](disks/sticks.c) plugs sticks of two sizes in turn for 20 s, while four programs read `/proc` and `/sys`, one attaches and detaches a loop device and one has a table read again. The two kernels ran side by side, on x86-64:

| In 20 s | Base | Now |
|---|---:|---:|
| reads of `/proc/disk` | 294,580 | 3,679,868 |
| reads of `/proc/partitions` | 302,257 | 2,214,367 |
| reads of `/proc/usb` | 305,898 | 5,076,211 |
| walks of all of `/sys/block` | 393 | 6,697 |
| holds of kueventd | 22,034 | 0 |

Each text was checked, and none was wrong on either kernel. The host had more to run than processors, so the figures are rough.

The texts of all these files, 291 lines, are the same on both kernels, on x86-64 and i686, but for the random GUIDs of the test disk, the limit of the cache, and the polls and the times of requests.

A start of the desktop was not measured. Loop d counted some 200 holds of this group in one, and a part of those of `openat`.

## What each lock guards

| What | Linux | Ours |
|---|---|---|
| a disk's name, numbers, size, model, table and counts, for a reader | RCU over the disk's partitions (`diskstats_show`, block/genhd.c:1361; `show_partition`, 970) | the spinlock `disks`, held for the copy of one row (`devfs_disk_row`) |
| a disk by its number | the hash of the inodes, then a reference (`blkdev_get_no_open`, block/bdev.c:813) | `disks`, for the index of its node (`devfs_disk_numbered`) |
| a change of a disk's table | `open_mutex` (`bdev_disk_changed`, block/partitions/core.c:642) | the big lock and `disks`; one scan at a time |
| a loop device's file, size and flags, for a reader | `lo_lock` (`loop_attr_backing_file_show`, drivers/block/loop.c:656) | `loop_lock` (`loop_shown`) |
| the devices drivers registered in `/dev`, for a reader | `chrdevs_lock` (`chrdev_show`, fs/char_dev.c:51) | the spinlock `devfs_reg` |
| the uevent of a device that comes | the caller sends it in `device_add` (drivers/base/core.c:3739) | the pass of kueventd or of the caller, one at a time under the mutex `sysfs_sync` |
| the numbers of the uevents | `uevent_sock_mutex` (lib/kobject_uevent.c:46) | `uevent_mutex`, as before |
| a stick's record | the device's reference | `usbdisk_lock`, and a count of the sticks that have had the record |

**One hold, one row.** A reader copies all it wants of a disk while it holds `disks`, and writes its text after. So a line never mixes two disks or two tables. Two files may be of two moments, as on Linux.

**What a disk that has gone may still be asked.** A disk, a partition and a loop device are known by the index of their node, and an index names one window of one disk number for good. Once the disk has gone, its index gives no row, and a call on a file of it that a program still holds is `ENOENT`, as on the base; Linux answers `ENODEV` (fs/kernfs/file.c:259). Its name and its whole disk stand, so a path made from the index is still a path, and names nothing. The next disk of that number answers by the same index. The driver's record of a device is never freed, so nothing that a reader copied can go from under it.

**A pass that meets a device on its way out.** A pass of kueventd looks at a device a second time just before it sends its `add`, and sends none for one that has gone. For a device that goes while its variables are written, it keeps those of the last uevent, so that the `remove` has its numbers.

## The races

[races.c](disks/races.c) runs on a kernel with the holds of [hold.py](disks/hold.py). One side stops at the spot until the other has begun, and the row says what came out. Each is forced once without its protection and once with it. The answers are the same on the three kernels.

| Race | Without | With |
|---|---|---|
| a row of `/proc/partitions` and a new table | `disk1p1` with the number and the size of another partition | the old row |
| a disk's lines in `/proc/disk` and a table that goes | the kind of a table with none of its partitions | the old lines |
| a table half read | one partition of two | no partition until the table is whole |
| a new partition and its node's old name | the new partition under the old name | no row until the name is there |
| `BLKRRPART` and a mount of a partition of the scan before it | the table read again under the mount | `EBUSY` |
| a loop device's line and another file | the size of one file with the path of the other | one file's |
| the ioctl of a loop device beside a pass | the ioctl returns before the uevent | the uevent has gone |
| two passes at once | two `add` of one device | one |
| the `add` of a partition that goes | an `add` with no numbers | none |
| the `change` of a partition that goes | a `change` with no numbers | one with its last numbers |
| a driver's node and another in its slot | one's name with the other's numbers | one node's |
| a stick's line and another stick in its place | the size of the first with the partitions of the second | one stick's |
| a stick entered | `fixed` in `/proc/disk` | `removable` |
| a row of a disk that goes | the kernel stops: a page fault at 0xe8 | the old row |

The last one, on i686, reads the size at address 0, where that kernel has memory, and its processor never comes back.

The race of the stick's line was wrong in my own first version too: the second stick had the same record, the same slot and the same disk number, so the second look saw no change. 9d2f6f3b61 counts the sticks.

## Faults met on the way

* **A table under a scan was shown half read.** `/proc/partitions` and `/sys/block` could show one partition of two while the disk was read, since a scan sleeps and gives the big lock back. The table is read aside now and shown whole.
* **A disk that was registered moved the index of every loop device.** The first stick after the boot sent `remove` and `add` of an attached `loop0`, which nobody had touched. The loop devices' indices now come after those of all the disks there can be.
* **A second `BLKRRPART` could take the table from under a mount.** It judged whether the disk was in use, then waited for the scan before it, whose partitions could be mounted by the time it went on. It judges after the wait.
* **The ioctl of a loop device could return before its uevent** when kueventd was in a pass. It waits for that pass and makes its own.

## What still takes the big lock

* A change of the table: a disk registered or released, and the end of a scan, for which `usb-storage` takes it some 100 times in those 20 s.
* `LOOP_SET_FD` with `LOOP_CLR_FD`, 3 holds, and a mount with an unmount of an ext2 volume, 28, both as on the base. While they wait for the disk they give it back.
* The names of the disks in `/dev`: 1 for a `stat` and 2 for an open. They belong to the task of the opens.
* `/proc/loop` and a loop device's `loop` directory, once, for a device whose file's medium has gone.

## Running it

`guest.py PROG KERNEL..` runs `count`, `races` or `sticks` as the init of a guest on each kernel, side by side, and its first lines name what it needs. [build.sh](memory-files/build.sh) builds the kernels, those of the races with `hold.py`. `APPEND=race.crash` forces the one race that stops the kernel. All of it takes a minute or two for the three kernels.

The host tests of the changed files compile and link on 197db3df8f and were not run.
