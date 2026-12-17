# The disk work of punch's syncs before and after the sync change

[Issue #6521](https://github.com/toksaitov/rach2/issues/6521) asked whether the kernel of 3b98bb1363 makes more disk work out of the same load than 524fbbc73e, or whether only the host was slow. `machine.punch.stress` took 1,228 and 1,277 s, i686 and x86-64, in the full run at 524fbbc73e, and 3,877 and 3,907 s in the release's repeats at 3b98bb1363, with the same 612 files, 2,821,193,662 bytes, 30 cuts and fewer `sync` calls (loop m2's figures, 2:03 on the issue). Between the two, 47fe4cbf10 capped a sync's level scans at four rounds and wrote the rest in order (`rach2/sys/fs/bcache.c`).

It is the host. On a disk whose flushes cost nothing, the new kernel makes as many writes and flushes in the `dirsync` half as the old one, within 4%, and fewer for each `sync` call. On one that holds each flush 15 ms, it makes as many flushes in each round of that half, in the same time. Under the everyday load below it makes some 13% fewer flushes. The kernel therefore does not explain the repeats' time; the host does, whose flushes took 14.8 ms each at 1:42 (loop m2's figure), and at 15 ms a flush the old kernel's load alone took 33 minutes.

## How it ran

* The testing host, 2026-12-18, from 01:50 to 03:00 (UTC+6): 32 processors, WSL 2's kernel 6.18.58.1, QEMU 10.2.1 under KVM, with other loops' guests beside.
* The kernels, x86-64 only, since x86-64 showed no difference: 524fbbc73e; 3b98bb1363; and 3b98bb1363 with 47fe4cbf10 taken back, each built with `make ARCH=x86_64 rach2` in a worktree of its own. All three booted the same test image, `build/x86_64/images/test.krffs`, whose `punchmusl` is the same in both commits; `tests/musl/punchmusl.c` last changed on 2026-11-13.
* The machine as `tests/cases/machine.punch.json` gives it: 4 processors, 512 MiB, `-cpu max`, the debug shell by `rach2.rescue`, a 4 GiB disk on an ICH9 AHCI port with the 2 GiB ext2 volume that the case's scenario makes with `mkmbr` and `mke2fs`, and `punchmusl /dev/disk0p1 6`: six rounds on a writeback mount, then three on a `dirsync` mount where the sync process calls `sync` as often as it can. [punch-sync-counts/run.sh](punch-sync-counts/run.sh) makes the disk in `/dev/shm` and judges it with `e2fsck -fn` after the run; every volume was clean.
* [punch-sync-counts/count.py](punch-sync-counts/count.py) starts QEMU, types the command at the shell, and at each `PUNCH ROUND` line and each phase's end reads `query-blockstats` of the disk: writes, bytes written and flushes. [punch-sync-counts/table.py](punch-sync-counts/table.py) makes the rows below from its log.
* The slow disk: QEMU's throttle, with which #6484 and #6496 slowed their disk, limits writes and bytes but holds no flush. [punch-sync-counts/slownbd.py](punch-sync-counts/slownbd.py) serves the same file in memory over NBD instead, answers reads and writes at once and each flush after 15 ms, the time loop m2 measured for a flush of the host's disk at 1:42. QEMU's own count gave 15.5 ms for each flush.
* `punchmusl` prints its `sync` and `fsync` calls only at its end, in `PUNCH TOTAL`, so there is no count for each round. The sync process's calls in the `dirsync` half are that total less the 598 that the program's code fixes: 12 syncs on the sparse files' tokens and 390 fsyncs in the first half, 196 fsyncs in the second. "Per `sync` call" divides all of the half's disk work by those calls, the `dirsync` writes and the fsyncs among it.

## The free disk

| | 524fbbc73e | 3b98bb1363 | 3b98bb1363 without 47fe4cbf10 |
| --- | ---: | ---: | ---: |
| Writeback half: writes | 94,284 | 107,740 | 103,595 |
| Writeback half: MiB written | 1,938 | 1,942 | 1,939 |
| Writeback half: flushes | 8,468 | 7,428 | 7,814 |
| `dirsync` half: writes | 171,034 | 176,550 | 176,072 |
| `dirsync` half: MiB written | 1,495 | 1,499 | 1,515 |
| `dirsync` half: flushes | 100,945 | 104,686 | 104,164 |
| Its rounds 1, 2 and 3: writes | 48,778, 51,295, 50,710 | 51,736, 50,685, 50,789 | 49,556, 51,514, 51,398 |
| Its rounds 1, 2 and 3: flushes | 27,689, 30,590, 29,139 | 29,978, 29,895, 28,760 | 28,165, 30,251, 30,119 |
| `sync` calls of its sync process | 8,274 | 9,078 | 9,159 |
| Per `sync` call: writes, KiB, flushes | 20.7, 185, 12.2 | 19.4, 169, 11.5 | 19.2, 169, 11.4 |
| The whole run | 164 s | 102 s | 170 s |

## Each flush held 15 ms

| | 524fbbc73e | 3b98bb1363 |
| --- | ---: | ---: |
| Writeback half: writes, MiB, flushes | 78,374, 1,940, 9,698 | 73,726, 1,933, 6,131 |
| Writeback half: time | 190 s | 144 s |
| `dirsync` rounds: flushes | 28,408, 27,451, 28,414 | 28,242, 29,071; the manager's run 29,150 |
| `dirsync` rounds: time | 519, 493, 509 s | 513, 508 s; the manager's run 574 s |
| `dirsync` half: writes, MiB, flushes | 159,011, 1,462, 95,067 | stopped after its rounds |
| `sync` calls of its sync process | 6,870 | stopped before `PUNCH TOTAL` |
| Per `sync` call: writes, flushes | 23.1, 13.8 | |
| The whole run | 1,973 s | |

The new kernel's runs were stopped once its rounds had been counted, as the manager asked: loop a's after two rounds, the manager's, which ran beside other guests, after one. The old kernel spent 1,628 s of its 1,973 in flushes, by QEMU's count.

## The everyday load

The manager ran an everyday load on both kernels side by side, each flush held 15 ms: [punch-sync-counts/load.sh](punch-sync-counts/load.sh), run at boot as the guest's `/sbin/init` from a base disk the manager made, an ext2 root of 3.5 GiB that holds `/src.tar`, the branch's source tree of 477 MB and 11,726 entries. BusyBox unpacks it three times while 4 KiB are saved once a second with `fsync` and a rename. [punch-sync-counts/count2.py](punch-sync-counts/count2.py) reads the counters at each `LOAD` line, and [punch-sync-counts/ev.sh](punch-sync-counts/ev.sh) runs a guest of 1 GiB on a copy of the base disk. Every run wrote 1,489 to 1,490 MiB, ended with 31,681 files and a clean volume.

| From `LOAD START` to `LOAD END` | 524fbbc73e | 3b98bb1363 |
| --- | ---: | ---: |
| Flushes, three pairs | 1,658, 1,670, 1,598 | 1,469, 1,447, 1,377 |
| Writes, three pairs | 21,905, 21,799, 22,090 | 22,197, 22,284, 22,375 |
| Flushes while a save ran, mean of each run | 32, 36, 31 | 40, 34, 30 |
| The longest save | 19.8, 4.4, 2.2 s | 28.2, 3.7, 2.0 s |
| Time | 125, 55, 47 s | 121, 53, 43 s |

The flushes while a save ran are every flush of the disk between the save's `begin` and `end` lines, the unpacker's among them, so a longer save counts more of them: in the first pair, the saves of 3.5 to 5.3 s had 110 to 152, those under a second 10 to 25. That row compares the kernels only as roughly as the saves' times do. In the first pair, the manager found, both kernels stood 17 to 28 s in two saves with few flushes, in the same minute. In `EvOld` 11 s also passed between one save's end and the next one's begin, where only a `sleep 1` and a `dd` of 4 KiB stood, so those waits were not for flushes.

## Limits

* One run of each kernel on each disk. The free disk's three runs differ by up to 14% in the writeback half's writes, so differences of that size are within a run's variation.
* `slownbd.py` holds every flush 15 ms whatever the disk holds unwritten, where a real disk's flush takes longer the more it must write. A kernel that sent more writes before each flush would pay no more here; the writes and bytes in the tables show that neither did.
