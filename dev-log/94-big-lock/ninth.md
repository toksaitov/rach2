# How the ninth system is put together

The ninth system is a kernel alone, over the eighth, 220d4bf83. It is `later/ninth`. A branch goes in when a second reader has said yes to it. Written on 23 December 2026, before the last of its parts was in.

| Its parts, in the order of the merges | The reader's yes |
|---|---|
| `later/sleeps-signals` 219e1fc16, which holds `later/drm-queues` and `later/sleeps` | 22:17 |
| `later/exit` c324c1dfb | 23:10 |
| `later/tty-lock-stat` c4eb4bd24 | 23:10 |
| `later/run-queues` 0f16aed9b | 23:06 |
| `later/file-ops` a3abab036 | 22:59 |
| `later/detached-reap` da2d24f52 | 23:14 |
| `later/unix-sockets` 83c96f2a6 | 23:28 |

Times are UTC+6. Still to come: `later/net-paths`, `later/end`, `later/name-calls` with `later/heap-names`, `later/name-changes` and `later/idea-start`.

**It changes nothing in what is written to a disk, when or in what order,** up to 6cb19e3e2: both lists of writes are the seventh's to the last line. `ext2.c` is touched in one place: the free of an inode also forgets the inotify watches left on it, which reads and writes no block.

## What the merges had to decide

* **The order of the big lock and the process list's lock at a terminal.** The eighth takes the list's lock in `tty_signal_group`, and `later/tty-lock` the big lock. Git put the big lock inside the other without a conflict, twice. Every other place takes the big lock first, so two processors could wait for each other. `ninth/tty-signal.c` forces it, ^C on two terminals beside forks and new groups: the wrong order stopped a guest within its first second, and the right one runs its six. **A merge without a conflict is read too, where both sides touched one function's locks.**
* **Pidfds.** Two branches had written them anew. The counts are atomic, from `later/exit`. `pidfd_open` and a poll find the thread under the process list's lock, as `later/file-ops` has it, in every PID namespace and without the big lock. RCU alone would not do: an exec exchanges the ids of two threads, and a poll at that moment would report a hang-up. An end takes `pidfd_lock` under the list's lock.
* **A thread's own lock.** `process_alloc` no longer clears the record, which comes cleared, since the lock is set up before.
* **The CPU clock of a process.** A sleep on it lets the process go before it sleeps, since the eighth counts the holds on a process.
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

## Two rows that judged the clock

* **The count of a periodic timer** (`timers-graphics/timer-races.c`) was compared with the clock once. A host that stopped the guest for 3.8 ms after the last signal made it wrong. The kernel counts from the clock when a signal is taken, so none can be missing. The row now looks again, up to 20 times.
* **`BACK` of `timers-graphics/sleep-races.c`** allows a sleeper 20 ms after the clock is set right. In a guest among nine it took 24. The row stands as it is, and the program runs alone.
