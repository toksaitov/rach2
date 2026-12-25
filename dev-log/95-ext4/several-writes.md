# Several writes on the disk at once

The buffer cache had one write on the disk at a time and slept until it was answered. It now has up to six for the blocks that no order binds to one another: those of a volume with a journal, whose commits keep the order, and those of a replay ([vfs.Readme.md](../../rach2/sys/fs/vfs.Readme.md#a-device-with-a-journal)). A volume without a journal is written as before.

## What it gains

Medians of five rounds on 25 December 2026 on the testing PC, in QEMU with KVM, one guest at a time with 4 processors and 4 GiB, each round with the kernel before (b1132f0558), the one after (8dfae253ad) and Linux 6.12.107 in turn. Other loops kept the host's load between 4 and 15. The disk is a file in memory, or the same with each read, write and flush answered 100 us later, as an SSD does.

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

## What is left

A commit writes its part of the log one request after the other, and reads and writes on a volume without a journal are as they were.

## The proof

* **The host test** `bcache_several_hosttest.c`: a disk that ends the writes in any order and fails any of them, beside another process that holds and changes blocks, halts the device's writes or ends its journal. 26 mutants of the cache each fail it, among them one that lets a sync's flush begin with a write still out, one that waits for a buffer with a write out, and one that goes on after a failure. `request_hosttest.c` has a row for the block layer's sets, which seven mutants fail.
* **The second reading** (#7018) found no way to lose data and two places to repair, each with a case in the host test now: a sync that slept for room among the requests sent its next write though the journal had stopped meanwhile, and the end of one part of a block marked all of it clean once the journal had ended.
* `jbd2_commit_hosttest`, `ext2_journal_hosttest` and the driver's other host tests pass with the writes ended in random order.
* **Cuts of the power,** with what was written between two flushes lost in part and in another order (`tests/system/ext4`), each sampled to about a minute: `runtime`, `full` and `again` on both types, `revoke` on ext3, `beside`, `ops`, `largest`, `held` and `writing` on ext4, `again` and `full` with blocks of 1 KiB, 300 to 600 cuts each; `runtime`, `full`, `again` and `beside` on i686, 200 each; and ten turns with Linux on each type with the plug pulled. With the final bound `runtime` on both types, and `full`, `again`, `beside` and `writing` on ext4, ran again.
* **Requests that fail:** every kind of `fails` and each request of a mount, on both types, and on i686 on ext4.
* **The lock checker's kernel** reported nothing in 14 of these loads.
* **A volume without a journal:** the requests of `../94-big-lock/syncs/order.sh` on ext2 and FAT32 are the same, block for block, with the kernel before and the one after, and `ext2cut`'s `runtime`, `ops` and `saves` pass.

## Running it

`run.py` in `several-writes` says how its programs are built and the volumes made. The table is each of its cases with each kernel in turn:

```
python3 -I dev-log/95-ext4/several-writes/run.py --base BASE --cut CUT [--answer 100] [--type ahci|nvme] rach2 KERNEL syncs aftercut
```
