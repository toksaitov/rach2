# How the seventeenth system was put together

The seventeenth system is a kernel alone, over the sixteenth, 095674e07 ([sixteenth.md](sixteenth.md)). It is `later/seventeenth`, closed for the first time at 7a1407dea on 24 December 2026 at 09:27, and for good at 5c358cd65 at 10:17; times are UTC+6. Between the two its own checks found a fault, and each repair led its reader to the next one.

| Its parts | The reader's yes |
|---|---|
| mounts, unmounts and namespaces without the big lock, `later/mounts-seventeenth` ea456ed90 ([mounts.md](mounts.md)) | loop s, 09:05, with one repair, 442ca3d0d, read by loop d, 09:16 |
| interval timers, bfc81a4fa; terminals, radios and VFIO, 06a96700e | loop s, 08:50 |
| the files of `/proc`, `/sys`, `/dev` and the cgroups without the big lock, `later/proc-files` c4c1ebdbe | loop s, 09:18, after three repairs by loop a and with two more, read by the manager, 09:25 |
| 7fa73a8fc and 5313b9508, two small ones of loop a | loop s, 09:27 |
| the comment of `write_follower`, 4b593b908 | loop s |
| `EBUSY` beside an unmount, e05b1320c | loop d, 09:48; the manager for the disk, 09:41 |
| `sync` beside an unmount, 9a5f39c04 | the manager, 09:59; loop d, 10:01 |
| an unmount that answered 0 with a file open, ed488e602, and small places of the first kind, 4df834386, both by loop d | the manager, 10:02; loop s, 10:07 |
| the same beside a copy in another namespace, 5c358cd65, by loop d | the manager, 10:16; loop s, 10:20 |

## What had counted on the big lock

Taking a lock away shows who had leaned on it. Each of these is a place that was right while every call ran under the one lock, and that no commit had touched.

| Found by | What went wrong | |
|---|---|---|
| the reader of the mounts | the look-up of a bind's place in `/dev` read an entry that had just been freed: the kernel stops within 0.1 s | forced |
| the same | attributes of devices were read without the lock of their tables; a bind in two steps could go on a mount just taken off | read |
| the reader of `/sys` | a listing ended early beside a removal: 133 of 527,549 wrong, 0 of 1,100,030 after | forced |
| the same | the release of the graphics card could wait for ever for a read of a connector's file | read, forced later by loop a |
| the lock checker | a mutex taken at the boot with interrupts off, for the mouse's port | reported |
| the close | `fstatat` below an open directory answered `EBUSY` beside an unmount, once in 65,680 walks | forced |
| the repair of that | `sync(2)` and a power off passed over a mount that was being unmounted | forced |
| the reader of the two repairs | `umount` answered 0 with a file open on the volume: 25 of 64 times, 0 of 53 on the sixteenth | forced |
| the reader of that repair | the same where another namespace has a copy of the mount, as on the LENOVO: 660 of 1,115 times, 616 of 1,061 on the sixteenth | forced |

The last four are told in [mounts.md](mounts.md). Of these the first had passed every check of its own branch, whose walks all began at a path. It was met only since the close runs one load that was written for another part, and then on one kernel of three. The other three were found by asking who else reads the state of a mount, and in what order, which is the question to ask whenever the lock over a state changes. The last two are the worst: a person may pull a stick after that answer.

## Checks

Each once, in guests with their disks in memory. The first part ran at 7a1407dea and again at e05b1320c; the second at the heads after it, since each repair was followed by the checks that run its code and not by the whole close.

| At e05b1320c | |
|---|---|
| Three kernels link | yes |
| 10,145 paths, asked beside renames and at rest, on x86-64, i686 and the lock checker's | 0 wrong |
| Names and mounts raced, 15 rows, on the three | right; at 7a1407dea one row of the lock checker's was wrong, the `EBUSY` |
| Names on ext2, timers and sleeps raced, on two | right, no report |
| Writes and flushes of the two counted loads | 19 and 11; 4,634 and 2,193, as on the sixteenth |
| `runtime` and `mapped` of ext2cut, seed 6315 | pass, 6,096 and 5,445 power cuts; reclaim took 731 pages |
| A cut during a fork, 20 rounds on each of two kernels | 0 pages read past the end |
| `ofdprobe` | passes |
| Ten calls beside an unmount that decides, on the three | none answers `EBUSY` |
| A walk beside an unmount (loop d), x86-64 | 11,739 mounts, 0 wrong |

| After it | |
|---|---|
| Three kernels link | at 9a5f39c04, 4df834386 and 5c358cd65 |
| A `sync` and a power off beside an unmount, six guests a kernel | every byte on the medium, on the three at 9a5f39c04 and on x86-64 at 4df834386 and 5c358cd65 |
| The same with a copy of the mount in another namespace, six guests, x86-64, at 5c358cd65 | every byte on the medium |
| `runtime` | passes at 9a5f39c04, 6,148 power cuts, and at 5c358cd65, 6,137 |
| Opens beside an unmount, on the three at 4df834386 and 5c358cd65 | no answer 0 with a file open, no path lost |
| The same with a copy in another namespace, on the three at 5c358cd65 | the same |
| Ten calls beside an unmount that decides, x86-64, at 5c358cd65 | none answers `EBUSY` |
| The host tests that name a changed source, at 9a5f39c04 | 83 of 86 compile; `term`, `term_keys` and `term_unicode` need the source of libtsm, which the tree of the close had not unpacked |
| The 14 host tests nearest to the repairs | pass; `open`, `corefile`, `procfs`, `ns_limits` and `filemap` again at 4df834386 and 5c358cd65 |

Two checks passed while they checked nothing. A script that compiles the host tests printed nothing, since it had been started with `sh`, which has no `export -f`, and had compiled none. The guests that hold an unmount ran once on a kernel without the hook, whose edit no longer fitted the source, and every byte was there. When a copy joined them, three of the six did not hold the unmount at first, which had answered `EBUSY` before the hook; they say so, and it was seen at once. A check that prints only its failures must also print what it did, and a forced case must say that the force was applied.

The walk of the install, from the sixteenth's system, passed. [release-system.md](../92-apps/release-system.md) has its times, and the system with its twin.

## The kernels

Linked from 5c358cd65: x86-64 `26902403799b9f82886b4d70666627cd440e03dfc7939de84f7151ed26e933d9`, 5,078,032 bytes, i686 `f799893aa4ca8bc0143f81c94432ea89b048b5b878398c1c7d3208666ce3cdf8`.
