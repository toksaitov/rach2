# How the sixteenth system was put together

The sixteenth system is a kernel alone, over the fifteenth, b3ce548b3 ([fifteenth.md](fifteenth.md)). It is `later/sixteenth`, closed at 095674e07 on 24 December 2026 at 08:18; times are UTC+6. The manager closed it without loop d's mounts, since its repair of `linkat` ends a hole that the installed system has.

| Its parts | The reader's yes |
|---|---|
| `msync` without the big lock, f33b3454d | loop s, 07:29 |
| the rest of the files in memory: a tmpfs's directories told to inotify, e41232933; the bind and connect of a Unix socket by path, ec93c4737; `O_TMPFILE` and `linkat` by descriptor, d666e5a0d | loop s, 07:29, with one old fault, below |
| a thread that outruns the callbacks of RCU waits for them, 8e7b0905f | loop s, 07:59 |
| the repair of `linkat`, a7e28d260 | loop s, 08:08 |
| tests and pages: the host tests of both loops, 5a17f396b, and the power cuts on stores through shared mappings, `later/mapped-cuts` a51150dbd | loop s, 07:59 |

Nothing here changes what is written to a disk, or when.

## A name for a file that was only handed over

`linkat(fd, "", ..., AT_EMPTY_PATH)` gives a name to an open file. A process may do that only to a file that its own credentials opened, since otherwise it could keep, and open anew to write, a file that another process had handed it to read. The call checked the descriptor and then looked it up again to make the link. A `dup2` in another thread between the two put another file at the number, which nobody checked. The reader found it in new code, but the code before had it as well, back to the installed systems.

One thread calls `dup2` in a loop and another `linkat`, for 5 s (loop m, #6899 at 08:05):

| | Links to a file that was only handed over, of all calls | Repaired |
|---|---:|---:|
| x86-64, without the big lock | 26,736 of 1,086,629 | 0 of 998,227 |
| x86-64, under it | 332,800 of 947,393 | 0 of 1,960,297 |
| i686, without the big lock | 47,047 of 842,502 | 0 of 1,359,328 |
| i686, under it | 282,978 of 754,798 | 0 of 1,684,119 |

The big lock did not help, since `dup2` runs without it. A look and a use of a descriptor must be of one held copy, whatever other lock the call has.

## More to free than one thread can free

What a removed file leaves in memory is freed after a grace period of RCU, by one thread for all processors. Eight threads that make and remove files on a busy host outran it until some 170,000 removed files filled the kernel's heap, and calls that need memory failed. Now a thread that queues a callback while over 10,000 wait sits out a grace period when it returns to user mode, where it holds no lock.

The wait does not begin in ordinary work. 16 makers on four processors for 4 s had at most 2,751 callbacks waiting with `fork` and `exec`, and 7,688 with files made and removed. On the LENOVO eight processes that made and removed files for 15 s had at most 4,471 (the manager, #6899 at 07:54). Linux has each processor run its own callbacks; that is a later step, #6933.

## A test that passed without running

The first run of the case `mapped` at the close said "pass", and had tested nothing. The guest's program in the reader's tree had been built before the case was written. It did not know the name `cut.load=mapped`, fell through to the load of files, and that load's cuts were all right. Two things gave it away: the count of writes was 14,022 on this kernel and on the fifteenth's, to the last one, which eight processes under reclaim never repeat; and the line on what reclaim took was not there.

The rebuilt guest ran the case: 723 pages taken by reclaim, 2,472 writes, 5,340 cuts, no fault. From 3143f4f6e on, which is in the seventeenth, the guest names the load it runs, stops on a name it does not know, and the script refuses a guest that did not name the right one.

## Checks

Each in guests of four processors with their disks in memory, on c82012160, over which the closed head changes one sentence of a Readme.

| | |
|---|---|
| Three kernels link | yes |
| 10,145 paths, asked beside renames and at rest, on x86-64, i686 and the lock checker's | 0 wrong |
| Names and mounts raced, 15 rows, on the three; names on ext2, on two | right; 0 failed |
| Timers and sleeps raced, on two | none lost, no report |
| Writes and flushes of the two counted loads | 19 and 11; 4,634 and 2,193, as on the fifteenth |
| `runtime` of ext2cut, seed 6315 | passes, 6,144 power cuts |
| `mapped` of ext2cut, seed 6315 | passes, 5,340 power cuts |
| A cut during a fork, 20 rounds, on x86-64 | 0 pages read past the end |
| `ofdprobe` | passes |
| The host tests `tmpfs`, `filemap`, `open`, `procfs`, `i915_gem`, `devmap`, `zapspaces`, `paging`, `leave`, `rcu`, `unix` | pass |

The eight host tests that did not compile at the fifteenth's close are the first eight of that last row. They must compile at every close from now on.

The walk of the install, from the fifteenth's system, passed. [release-system.md](../92-apps/release-system.md) has its times, and the system with its twin.

## The kernels

Linked from c82012160: x86-64 `cff6cd1908d6b6f0b893b8a964daed379ba60bc05da444a2d1a908437e0a6a13`, 5,049,296 bytes, i686 `e75f58d7867b27bcf3a7871d74a45f9a00c844ba2118b91c6985db9d1725c5f3`.
