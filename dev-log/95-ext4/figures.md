# The two open figures: the mount after a cut, and the names

Both of the plan's figures are met on volumes with the features and the journal of 64 MiB that `mke2fs -t ext4` gives by default, checksums among them. Taken on 2026-12-25 on the testing PC in QEMU with KVM, 4 processors, volumes in memory, one guest at a time, while other loops kept 4 to 6 of the host's 16 processors busy. The kernel of the first readings is that of 64550c69c2 and that of the last 0444d51fe9. Linux is Debian's 6.12.107 of `tests/system/ext4/mklinux.sh`.

## The mount after a cut

A volume of 8 GiB has 200,000 files in 2,000 directories. Four processes change modes all over it and make, fill, move and remove files until QEMU is killed, and each system then mounts a copy of the same volume. The goal is under a second.

| Who wrote | Blocks to replay | Rach2 at first | Rach2 | Linux |
|---|---:|---:|---:|---:|
| Rach2, 3 s | 12,088 | 1,618 ms | | 286 ms |
| Rach2, 3 s | 12,033 | | 620 ms | 278 ms |
| Rach2, 3 s | 12,073 | | 731 ms | 292 ms |
| Linux, 6 s | 10,599 | | 690 ms | 257 ms |
| Linux, 6 s | 15,943 | | 629 ms | 245 ms |

* The log has 16,384 blocks, so the last row is one that is nearly full, 97%. Rach2 itself lets it fill to three quarters.
* A clean volume mounts in 7 to 10 ms, and in 62 to 70 on Linux.
* After each mount every file of a sample could be read and `e2fsck -fn` found nothing.
* **The cause of the miss:** the replay wrote each block of the log by a request of its own and waited for it, 0.13 ms apiece. The blocks now go into the buffer cache (`replay_write`), as in Linux's replay: one that several transactions changed is written once, and the writes rise over the disk with neighbours joined. The order that a cut relies on is the old one: the blocks, a flush, the empty log, a flush.
* **What was left:** of 705 ms for 10,605 blocks, reading the log took 116 and the writes with their flush 577, since the cache sent one request, waited, and sent the next. It now has several on the disk at once, in a replay, a checkpoint and every sync of a volume with a journal, and the mount takes a third of that ([several-writes.md](several-writes.md)).

## The names

`../94-big-lock/writes/names-scale.sh`, directories of 250 names, microseconds a call by one process and by four at once, the median of 15 rounds. The goal is `rename`, `unlink` and `rmdir` within twice Linux's.

| | Rach2 at first | | Rach2 | | Linux | | Rach2 to Linux | |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| create and close | 6.8 | 14.9 | 5.0 | 10.6 | 7.9 | 8.8 | 0.6 | 1.2 |
| `link` | 5.1 | 6.8 | 3.8 | 5.8 | 5.9 | 6.2 | 0.7 | 0.9 |
| `rename`, a file with two names | 11.6 | 15.3 | 9.2 | 12.6 | 9.2 | 9.5 | 1.0 | 1.3 |
| `unlink` of one of the two | 4.5 | 6.5 | 3.3 | 4.6 | 3.5 | 3.7 | 0.9 | 1.2 |
| `unlink` of the last | 10.1 | 17.2 | 6.0 | 9.9 | 5.2 | 5.8 | 1.1 | 1.7 |
| `mkdir` | 11.5 | 35.3 | 10.0 | 34.4 | 11.7 | 20.4 | 0.9 | 1.7 |
| `rmdir` | 13.7 | 27.3 | 8.7 | 21.2 | 8.8 | 11.7 | 1.0 | 1.8 |

At first four processes that remove last names missed the goal, at 2.6 times the 6.5 us of Linux's reading beside it. A profile of those calls gave three causes, each repaired:

* **28% of the samples were in the checksum of metadata.** Each change of a block sums it whole, and the tables took 1.4 us for 4 KiB. The processor's CRC32 instruction takes 0.3 (`arch_crc32c`).
* **Over half of those sums were of one block of the orphan file**, which all four changed, twice for each file, under one sleeping lock. A note now takes a place in a block of the running processor's own, and no lock of the whole file, as in Linux (`orphan_room_take`).
* **A fifth to a third was the cache's spinlock.** Every release of a buffer moved it to the end of the release order, which writes its neighbours there, under the one lock. A buffer that is near the end already now stays (`lru_touch`).

What is left between one process and four is that spinlock, and the freeing of nodes and names after a grace period, 12 to 23% of the samples.

## Running them

`../94-big-lock/timers-graphics/build.sh OUT SOURCE` builds `names-scale.c` and `mount-after-cut/aftercut.c`, and `tests/system/ext4/mklinux.sh` gives Linux and its module. Then, with TMPDIR on a tmpfs:

```
WORDS="ns.rounds=15 ns.only=ext4" sh dev-log/94-big-lock/writes/names-scale.sh KERNEL names-scale [MODULES]
python3 -I dev-log/95-ext4/mount-after-cut/run.py [--writer linux --seconds 6] KERNEL LINUX aftercut MODULE
```

`WORDS="ns.only=ext4 ns.profile=4" PROFILE=FILE` leaves the samples of the calls that remove a last name in FILE.
