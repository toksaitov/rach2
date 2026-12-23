# Questions answered by a pass over the whole machine

What the kernel at f35a128555 asked of every process or every open file, and what `later/no-passes` has in its place, measured on 23 December 2026 beside Linux 6.18.67 in one guest. It is fault 5 of [plan.md](plan.md) and its step 94-3. It is in the ninth system, whose kernel the manager tried on the LENOVO on 24 December. No suite has run on it.

| Question | It asked | It asks now | Commit |
|---|---|---|---|
| May this directory be removed? | every process, twice, whether it is its root | whether something is mounted there | 0494c15b9 |
| May this mount become read-only? | every open file, with interrupts off | the mount's count of its writers | bb5d08682 |
| May this file system? | every open file, with interrupts off | its count of writers through all its mounts | e888bce33 |
| Who is in this thread group? | every thread | the group's own list | 144832db0 |
| The next entry of `/proc` | every process before it | a tree of the PID namespace's numbers, from the last one | 1fd18e3a7 |
| Open a file of `/proc` | the generator, for the whole text | nothing; the first read makes the text | 3b32fd84d |

bb5d08682 and 144832db0 are task 6899's. KRFFS does not count who holds a directory, so there alone a removal still asks every process.

## What they cost

Microseconds of one call in a guest with 4 processors and its disk in memory, one run each, without a serial port: our kernel writes each record of its log there, half a millisecond a line, and a remount makes one.

| Processes asleep | `rmdir`, tmpfs, before | after | Linux | a listing of `/proc`, before | after | Linux |
|---:|---:|---:|---:|---:|---:|---:|
| 0 | 1.0 | 0.9 | 2.3 | 5 | 4 to 6 | 26 |
| 250 | 2.1 | 0.9 | 2.3 | 380 to 436 | 20 to 22 | 81 |
| 1,000 | 12.4 | 0.9 | 2.3 | 4,300 to 9,300 | 92 to 103 | 250 to 289 |

| Open files | a bind made read-only, before | after | Linux | a file system, before | after | Linux |
|---:|---:|---:|---:|---:|---:|---:|
| 0 | 1.4 | 1.1 | 1.1 | 1.6 | 1.3 | 1.8 |
| 2,000 | 17.5 | 1.1 | 1.1 | 15.5 | 1.3 | 1.8 |
| 10,000 | 129 | 1.1 | 1.1 | 144 | 1.3 | 1.8 |

| | opened and closed, before | after | Linux | with a read, before | after | Linux |
|---|---:|---:|---:|---:|---:|---:|
| `/proc/stat` | 50.1 | 1.2 | 2.5 | 50.5 | 51.2 | 8.0 |
| `/proc/cpuinfo` | 635 | 1.2 | 2.3 | 636 | 628 | 38.7 |
| `/proc/self/mountinfo` | 4.2 | 2.1 | 3.1 | 6.6 | 4.5 | 9.1 |

* On ext2 a `rmdir` takes 640 to 790 us before and after, and on ext4 without a journal 6. That is the write of the directory's block, which [writes.md](writes.md) treats.
* A program that reads the file pays at the read what it paid at the open. Only a table of mounts costs less in all, since it was made at the open and again at the read.
* Of some 25 runs with 1,000 processes on the new kernel, one took 5.3 ms for a listing, and two guests side by side took 1.94 ms at the same moment. A kernel that checked the whole tree at each change found it right in 4 guests, and the unchanged kernel swings by a factor of two as well. It is taken for the host's load on the cache, without proof.

## What a program sees

* **A directory that is a process's root or working directory can be removed,** as on Linux. The process keeps an empty directory in which no name can be made, `getcwd` fails with `ENOENT`, `/proc/PID/cwd` ends in " (deleted)", and the line of a bind of it in `mountinfo` has "//deleted".
* **A listing of `/proc` misses no living process.** A position was a count, so a process that ended moved those behind it up by one. In 3,363 listings beside processes that come and go, one living process was missed.
* **A process's file that was opened and never read answers `ESRCH`** once the process is gone. One that was read in part reads on.
* `maps`, `smaps`, `numa_maps`, `auxv`, `fdinfo`, the ID maps, `/proc/net`, `/proc/sysvipc`, `/proc/asound` and `/sys` are still made at the open: their text judges the opener, or is of the opener's namespaces.

## How it was tried

[`passes.c`](passes/passes.c) is the init of the guest. Its parts give the answers to compare with Linux's, the races, the times and the counts of the disk's writes; [`sides.sh`](passes/sides.sh) boots it on several kernels at once by [`run.sh`](../92-apps/unlink-cost/run.sh).

* The answers on open descriptors and listings differ from Linux's in 22 lines at f35a128555 and in 9 at 3b32fd84d, all 9 among the 22. Three of the nine are of `cgroup`, which the Linux guest does not mount.
* In the races no writer was found on a mount that is read-only, no process was missed or listed twice, no shared text was wrong, and the inodes and blocks in use after them were those before.
* The kernel with the lock-order checker made no report under any of the races.
* A fixed set of names made, renamed and removed costs the disk the same writes, sectors and flushes at e888bce33 as before. The later commits touch nothing that writes.

## Left as it is

* When the first process of a PID namespace is reaped, the others of that namespace are still listed. Linux lets it be reaped only after all of them.
* `maps` and `smaps` of a process that ended between the open and the read give a text, and Linux `ESRCH`. `uid_map` and `auxv` read at 0 after the end give `ESRCH`, and Linux a text.
* The texts themselves: `/proc/stat` takes 51 us against 8, `/proc/cpuinfo` 628 against 39.
* Each remount of a bind writes a line into the kernel's log, which journald takes, and Linux writes none. bwrap makes 359 at a start of Steam. What they cost was not measured.
