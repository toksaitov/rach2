# Several writes on the disk at once

The buffer cache had one write on the disk at a time and slept until it was answered. It now has up to six for the blocks that no order binds to one another: those of a volume with a journal, whose commits keep the order, and those of a replay ([vfs.Readme.md](../../rach2/sys/fs/vfs.Readme.md#a-device-with-a-journal)). A `sync` and an unmount of a volume without a journal have several out since 26 December, [below](#a-volume-without-a-journal).

## What it gains

Medians of five rounds on 25 December 2026 on the testing PC, in QEMU with KVM, one guest at a time with 4 processors and 4 GiB, each round with the kernel before (2f323a43f5), the one after (c711211042) and Linux 6.12.107 in turn. Other loops kept the host's load between 4 and 15. The disk is a file in memory, or the same with each read, write and flush answered 100 us later, as an SSD does.

| | Before | After | Linux | Before, 100 us | After, 100 us | Linux, 100 us |
|---|---:|---:|---:|---:|---:|---:|
| Mount that replays the log | 710 ms | 241 ms | 247 ms | 1,682 ms | 468 ms | 491 ms |
| Unmount after 8,000 changed inodes, the checkpoint | 454 ms | 82 ms | 82 ms | 1,060 ms | 211 ms | 90 ms |
| 60,000 changed inodes and an `fsync`, three times the log | 1,029 ms | 594 ms | 662 ms | 2,750 ms | 1,050 ms | 723 ms |
| 256 MiB of new data, written | 282 ms | 153 ms | 115 ms | 290 ms | 191 ms | 109 ms |
| and the `sync` behind it | 18 ms | 18 ms | 99 ms | 23 ms | 33 ms | 100 ms |
| 20,000 small files, written | 246 ms | 229 ms | 191 ms | 252 ms | 248 ms | 204 ms |
| and the `sync` behind them | 54 ms | 31 ms | 177 ms | 81 ms | 50 ms | 224 ms |
| `fsync` beside a copy of 2 GiB, median | 3.2 ms | 2.8 ms | 1.3 ms | 3.9 ms | 3.8 ms | 2.0 ms |
| nine of ten within | 5.3 ms | 4.6 ms | 22 ms | 5.8 ms | 5.4 ms | 28 ms |
| the copy | 2,263 ms | 1,360 ms | 1,176 ms | 2,601 ms | 1,818 ms | 1,196 ms |

* **The wait was the disk's.** A kernel with a clock at each step of a write counted 83 to 90% of the time between the submission and the answer, 7 to 16% in waking the caller, and under 2% in the cache, the pool of requests and the copy into the request.
* The `sync`s alone gain little, since a file's data goes out while it is written. There the gain is in the `write` calls, whose caller writes back itself once too much is dirty.
* Through AHCI and NVMe, at 100 us, medians of three: the replay from 1,463 to 650 ms and from 1,694 to 722, the checkpoint from 1,172 to 316 and from 1,263 to 334, the full log from 2,897 to 1,624 and from 2,802 to 1,910.
* `e2fsck -fn` found every volume clean.

## How much is out

A set has six writes, two fewer than a device's share of the request pool. The buffers held for them are bounded too, since an `fsync` beside a copy waits for what the disk was sent before its own writes. Medians of four rounds in turn, at 0 and at 100 us:

| | `fsync`, median | The copy |
|---|---:|---:|
| one run of 1 MiB, as before | 2.9 and 3.4 ms | 2,091 and 2,317 ms |
| two runs of 1 MiB | 3.7 and 4.1 ms | 1,237 and 1,330 ms |
| two runs of 512 KiB | 2.8 and 3.4 ms | 1,496 and 1,646 ms |

The last is what the cache does: the copy gains, and the `fsync` pays nothing for it.

## A volume without a journal

There a block may have to follow another, so a `sync`, and an unmount with it, sent one request and waited for its answer before the next. Since 26 December a pass sends every block that waits for nothing at that time, up to six requests at once, and a block that must follow another goes once the disk has that one ([vfs.Readme.md](../../rach2/sys/fs/vfs.Readme.md#the-buffer-cache)). The unmount of ext2 with blocks of 4 KiB on a disk that answers each request after 5 ms, one guest for each number, on x86-64:

| What the unmount has to write | Before | After | Linux |
|---|---:|---:|---:|
| 2,500 inodes with a new mode, each in a block of its own | 1,058 ms | 223 ms | 51 ms |
| the same inodes, their files removed | 1,200 ms | 251 ms | 74 ms |
| 200 new directories with 10 files each | 3,552 ms | 308 ms | 81 ms |
| 60 new files of 8 blocks far apart, each with its pointer blocks | 4,901 ms | 909 ms | 151 ms |

* On i686 they are 1,070, 1,218, 3,601 and 4,955 ms before, and 236, 265, 306 and 854 after. The tree of new directories goes out in 240 writes, where it took 657.
* On a disk that answers at once the four take 27, 35, 35 and 108 ms, where they took 53, 116, 130 and 179.
* `e2fsck -fn` found each volume clean.

### Blocks of 1 and 2 KiB

The cache kept every device in blocks of 4 KiB. A buffer of a volume with smaller ones held several of them, which the order of writes has to tell apart, so such a volume was written as one mounted with `sync`, each change out before the next. The mount now gives the cache the volume's own block (`bcache_set_block`), as Linux's does with `sb_set_blocksize`, and the volume is written back in the order of one with 4 KiB. On a disk that answers at once, one guest for each number, on x86-64:

| | 1 KiB, before | 1 KiB, after | 1 KiB, Linux | 2 KiB, before | 2 KiB, after |
|---|---:|---:|---:|---:|---:|
| 1,000 files of 3,000 bytes made | 2,285 ms | 14 ms | 20 ms | 2,818 ms | 11 ms |
| 64 MiB written | 565 ms | 241 ms | 63 ms | 475 ms | 138 ms |
| the 1,000 files removed | 1,985 ms | 16 ms | 4 ms | 2,700 ms | 10 ms |

The `sync`s behind them, which had nothing left to write, now take 2 to 24 ms. On i686 the three are 22, 265 and 17 ms with 1 KiB, where they were 2,857, 820 and 2,581, and 14, 152 and 12 with 2 KiB. A volume with a journal keeps the 4 KiB in the cache, since its journal keeps the order.

## What is left

A commit writes its part of the log one request after the other, and reads are as they were.

## The proof

* **The host test** `bcache_several_hosttest.c`: a disk that ends the writes in any order and fails any of them, beside another process that holds and changes blocks, halts the device's writes or ends its journal. 26 mutants of the cache each fail it, among them one that lets a sync's flush begin with a write still out, one that waits for a buffer with a write out, and one that goes on after a failure. `request_hosttest.c` has a row for the block layer's sets, which seven mutants fail.
* **The second reading** (#7018) found no way to lose data and two places to repair, each with a case in the host test now: a sync that slept for room among the requests sent its next write though the journal had stopped meanwhile, and the end of one part of a block marked all of it clean once the journal had ended.
* `jbd2_commit_hosttest`, `ext2_journal_hosttest` and the driver's other host tests pass with the writes ended in random order.
* **Cuts of the power,** with what was written between two flushes lost in part and in another order (`tests/system/ext4`), each sampled to about a minute: `runtime`, `full` and `again` on both types, `revoke` on ext3, `beside`, `ops`, `largest`, `held` and `writing` on ext4, `again` and `full` with blocks of 1 KiB, 300 to 600 cuts each; `runtime`, `full`, `again` and `beside` on i686, 200 each; and ten turns with Linux on each type with the plug pulled. With the final bound `runtime` on both types, and `full`, `again`, `beside` and `writing` on ext4, ran again.
* **Requests that fail:** every kind of `fails` and each request of a mount, on both types, and on i686 on ext4.
* **The lock checker's kernel** reported nothing in 14 of these loads.
* **A volume without a journal** kept its requests, block for block, in the change for the journal: those of `../94-big-lock/syncs/order.sh` on ext2 and FAT32 were the same with the kernel before and the one after.
* **Its own several writes,** of 26 December: `bcache_order_hosttest.c` draws changes and the orders among them, has the disk answer in any order and keep what it answered in a cache of its own, and judges at the end of each write that all it must follow was on the medium when it was sent. `ext2cut` passes on x86-64 with every load it has, and on i686 with `tree`, `runtime`, `moves`, `saves`, `ops`, `renames` and `mapped`.
* **Blocks of 1 and 2 KiB:** `bcache_hosttest.c` has the rows of the block's size. `ext2cut` has seven cases of its own for them, `ops-1k`, `ops-2k`, `closed-1k`, `commits-1k`, `again-1k`, `truncs-1k` and `mapped-1k`, which pass on x86-64, and with 1 KiB the ordinary loads `tree`, `runtime`, `locks`, `names`, `places`, `mix`, `moves`, `closed`, `ops`, `ops-moves` and `renames` pass too. On i686 `closed-1k`, `truncs-1k`, `mapped-1k`, `ops-1k`, and `tree`, `runtime`, `mix`, `names` and `ops` with 1 KiB pass.

## Running it

`run.py` in `several-writes` says how its programs are built and the volumes made. The table is each of its cases with each kernel in turn:

```
python3 -I dev-log/95-ext4/several-writes/run.py --base BASE --cut CUT [--answer 100] [--type ahci|nvme] rach2 KERNEL syncs aftercut
```
