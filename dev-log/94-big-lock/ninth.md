# How the ninth system is put together

The ninth system is a kernel alone, over the eighth, 220d4bf83. It is `later/ninth`. A branch goes in when a second reader has said yes to it. Its last part went in at 945080ef7, at 00:28 on 24 December 2026, and it was closed with its repairs at f8c7f7197. It is on the LENOVO since 01:44 that day.

| Its parts, in the order of the merges | The reader's yes |
|---|---|
| `later/sleeps-signals` 219e1fc16, which holds `later/drm-queues` and `later/sleeps` | 22:17 |
| `later/exit` c324c1dfb | 23:10 |
| `later/tty-lock-stat` c4eb4bd24 | 23:10 |
| `later/run-queues` 0f16aed9b | 23:06 |
| `later/file-ops` a3abab036 | 22:59 |
| `later/detached-reap` da2d24f52 | 23:14 |
| `later/unix-sockets` 83c96f2a6 | 23:28 |
| `later/name-changes` 90b98502b | 23:47 |
| `later/idea-start` c4d24dd23 | 00:09 |
| `later/heap-names` 9726de34d, which holds `later/name-calls` and the repair of `synth_put` | 00:06, the repair 00:02 |
| 73beaba32 of `later/usb-lock` | 00:18 |
| `later/ninth-net` 12d28935b, which holds `later/net-paths` and `later/end` | 00:06 and 00:18 |
| `later/end-repairs` bf553f7ce | 00:28 |

Times are UTC+6.

**It changes nothing in what is written to a disk, when or in what order:** both lists of writes are the seventh's to the last line. `ext2.c` is touched in one place: the free of an inode also forgets the inotify watches left on it, which reads and writes no block.

## What the merges had to decide

* **The order of the big lock and the process list's lock at a terminal.** The eighth takes the list's lock in `tty_signal_group`, and `later/tty-lock` the big lock. Git put the big lock inside the other without a conflict, twice. Every other place takes the big lock first, so two processors could wait for each other. `ninth/tty-signal.c` forces it, ^C on two terminals beside forks and new groups: the wrong order stopped a guest within its first second, and the right one runs its six. **A merge without a conflict is read too, where both sides touched one function's locks.**
* **Pidfds.** Two branches had written them anew. The counts are atomic, from `later/exit`. `pidfd_open` and a poll find the thread under the process list's lock, as `later/file-ops` has it, in every PID namespace and without the big lock. RCU alone would not do: an exec exchanges the ids of two threads, and a poll at that moment would report a hang-up. An end takes `pidfd_lock` under the list's lock.
* **A thread's own lock.** `process_alloc` no longer clears the record, which comes cleared, since the lock is set up before.
* **The CPU clock of a process.** A sleep on it lets the process go before it sleeps, since the eighth counts the holds on a process.
* **The PID namespaces.** Their list has a lock of its own, and a namespace leaves it with its last reference. A number leaves the namespace's tree in the hold of the process list's lock in which it is given back, since the big lock no longer covers the trees.
* **The directories of a process.** One record with one lock has the working directory, the root, the kept name of a removed root and the holds of a caller that changes another process's directories. `/proc/PID/cwd` and `root` read with a hold on the directory.
* **A new entry of the name cache.** Two branches kept a removed directory out of the cache; one of the two repairs stays. A stale entry of `/sys` or `/dev` gives way first.
* **A remount to read-only** asks the count of a file system's writers, in place of a walk of the lists of open files, of which each processor has one now.
* **The signal of a broken pipe** is posted without the big lock, with the sender's id from the credentials.

`ninth/ignored-signal.c` counts sleeps that end early beside a signal the process ignores: none.

## An open that waited for itself

Found on the way, and as old as the seventh: a program opens a file on a mount while another detaches that mount (`umount -l`, or a sandbox that lets its old root go). The open dropped the mount's last reference while its own walk still stood on the mount. `reap_after_walks` then waited up to a second for every walk on the mount to end, its own among them, and gave the mount up. Its directory stayed busy until some other mount changed.

It showed as the one row of 15 that the short race lost on i686, "Device or resource busy". A kernel that notes who stands on each mount named the thread. A thread that stands on a mount now leaves the reaping to the end of its system call, as Linux's `mntput` does by `task_work` (da2d24f52).

`ninth/detach-open.c` forces it, three threads that open beside a fourth that mounts and detaches for 6 s:

| Kernel | Opens over 0.1 s | Longest | Detaches | Directory free at the end |
|---|---:|---:|---:|---|
| the seventh, 39723e030 | 6 | 1,008 ms | 512 | no |
| the eighth, 220d4bf83 | 6 | 1,017 ms | 501 | no |
| da2d24f52 | 0 | 9 ms | 9,606 | yes |
| da2d24f52, lock checker | 0 | 21 ms | 12,078 | yes |

Beside nine other guests its longest open is 0.1 to 0.2 s, on da2d24f52 alone as on the ninth. So it runs alone.

## An alarm that was lost at an exec

A fault of the ninth's own, from `later/detached-reap` (c261fdb35); the eighth does not have it. When another thread than the first calls `execve`, it takes the first one's place. The kernel exchanged the two ids, which marks the old record as unused, and only then moved the process's alarm. The exec holds the big lock there, and an interrupt on its processor may post signals under that hold. One that came in the gap posted SIGALRM to the old record, which takes nothing any more, and stopped its timer. No alarm was left to move.

It showed when `later/end` was joined, as 2 of 400 in `timers-graphics/timer-races.c`. The end of the first thread holds the process list's lock without the big lock now, so the exec waits for that lock with interrupts off, and the late interrupt comes just as the exchange ends. The alarm moves first now (80e39764f).

| Kernel, the row alone | Lost |
|---|---:|
| 314923727, on one processor of the host, twice | 11 and 11 of 4,000 |
| the ninth before that join, and the seventh, the same | 0 of 4,000 |
| with the repair, the same | 0 of 4,000 |
| `ninth/alarm-gap.py old` | 22 of 120 |
| `ninth/alarm-gap.py new`, with the repair | 0 of 120 |

Left as it is, read and not forced: a SIGPROF or SIGVTALRM that a tick leaves on a thread is dropped when the thread ends within the millisecond before a holder of the big lock posts it. Linux sends it from the thread's exit.

## What a call by path costs

`one-walk/walk-times.c`, ns a call, the least of five guests, one placement of each kernel. The host had other work, and a placement alone moves a row by some per cent.

| Call | Seventh, ext2 root | Ninth | Seventh, root in memory | Ninth |
|---|---:|---:|---:|---:|
| `open` and `close` | 597 | 592 | 1,842 | 1,793 |
| `stat` | 254 | 253 | 1,106 | 1,069 |
| `fstatat` | 200 | 201 | 1,397 | 1,348 |
| `stat` of a deep path | 354 | 305 | 1,734 | 1,685 |
| `stat` through a link | 353 | 370 | 604 | 566 |
| `stat` on tmpfs | 294 | 285 | 383 | 317 |
| `stat` in `/proc` | 1,321 | 1,420 | 1,500 | 1,450 |
| `stat` of a name that is not there | 174 | 172 | 785 | 696 |
| `access` | 226 | 224 | 1,100 | 1,060 |

## Two rows that judged the clock

* **The count of a periodic timer** (`timers-graphics/timer-races.c`) was compared with the clock once. A host that stopped the guest for 3.8 ms after the last signal made it wrong. The kernel counts from the clock when a signal is taken, so none can be missing. The row now looks again, up to 20 times.
* **`BACK` of `timers-graphics/sleep-races.c`** allows a sleeper 20 ms after the clock is set right. In a guest among nine it took 24. The row stands as it is, and the program runs alone.
