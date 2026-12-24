# How the thirteenth system was put together

The thirteenth system is a kernel alone, over the twelfth, 98295ec1a ([twelfth.md](twelfth.md)). It is `later/thirteenth`, closed at 596069cf3 on 24 December 2026 at 05:15 and installed on the LENOVO at 05:45 ([the record](../fixups/2026-12-24-thirteenth.md)); times are UTC+6. A branch goes in when a second reader has said yes to it.

| Its parts, in the order of the merges | The reader's yes |
|---|---|
| `later/twelfth-closed-bytes` 0aa9d06ea: before the last name of a file goes, the files closed since the last such removal are written | 04:33; the one line its reader moved, 0610df846, 04:47 |
| `later/overlay-join` 715e12591: an overlay is read from memory ([overlay.md](overlay.md)) | 04:22 |
| `later/unix-calls` c47c26293: a receive on a Unix socket wakes the senders only when the queue was full | 04:28 |
| `later/signals` 958060fe0: signals, ids and limits without the big lock ([signals.md](signals.md)) | 04:55 |
| `later/net-join-ports` e331319e6: a closed netlink socket's port is free again, and a device's event reaches only the containers that may see it | 05:11, by the manager |

The first part changes what is written to a disk, and when. The others change nothing that is written.

## The join of the signals

Nine files had conflicts, since the twelfth had taken two of the ten faults out of `later/signals` ahead of it and had moved the commit of an `execve` off the big lock. [signals.md](signals.md) names the side to keep. Two places are more than a choice of a side:

* `exec_take_leader` keeps one hold of the big lock around the old leader's alarm and the exchange of the two pids. A call that found the old leader under the big lock is then done with that record.
* `execve` and `execveat` stay without the big lock, and the marks that `rt_sigprocmask` had for it are gone.

The reader's questions were about who may take which lock under which, and the text answers them all:

* The order is the control groups' lock, the list lock, `timer_lock` or a process's `cpu_lock`, `sig_lock`, and then the locks of alarms, wait queues and run queues.
* No stop signal and no SIGCONT is posted under `sig_lock`, so none needs `timer_lock` where it is too late to take it. A fault's signal is posted there, and it discards nothing.
* A thread's mask is written by the thread itself, by a fault's signal, which marks the thread, and by the copy of a fork.
* The wait for the function of a deleted timer cannot go in a circle, since that function takes nothing once the timer is deleted.

## Host tests that had the kernel wrong

No host test had run on the signals' branch. Four failed on the join, and in each the test's model was out of date:

| Test | What it had wrong |
|---|---|
| `timerfd` | It called the POSIX timers without `timer_lock`. One row put another sender's signal between a timer's look and its post, which are one hold of `sig_lock` now |
| `syscall` | It forbade the big lock in every sleep; a sleep on a CPU clock holds it |
| `sched`, `exit` | A thread drains the loopback queue only when its own sends left something there, since the twelfth |

1749d8663 repairs them.

## Checks

Each ran once in guests of four processors with their disks in memory, on the head after the first three parts, 1a37af15f, on the head after the signals, 1749d8663, and on the head after the last part, 433fd7458. The closed head adds one sentence to the Readme of the NixOS system, and its kernel is that of 433fd7458.

| | 1a37af15f | 1749d8663 | 433fd7458 |
|---|---|---|---|
| Three kernels link | yes | yes | yes, the lock checker's for i686 too |
| 10,145 paths, asked beside renames and at rest, on x86-64, i686 and the lock checker's | 0 wrong | 0 wrong | 0 wrong |
| Names and mounts raced, 15 rows, on the three; names on ext2, on two | right; 0 failed | right; 0 failed | right; 0 failed |
| Timers and sleeps raced, on two | none lost, no report | none lost, no report | none lost, no report |
| Writes and flushes of the two counted loads | 22 and 11; 5,002 and 2,193 | the same | the same |
| `runtime` of ext2cut, seed 6315 | passes, 6,218 power cuts | not run | passes, 6,288 power cuts |
| The overlay's 33 guests and its two forced faults, by the overlay's author | pass | not run | not run |
| The programs of [signals](signals), 32 runs each | not run | pass on x86-64, i686, i386 programs on x86-64 and the lock checker's, no report | pass on the lock checker's for i686, no report |
| Eight programs of the network's and the name spaces' calls, on x86-64, i686 and both lock checkers | not run | not run | pass, no report |

The twelfth's second load took 4,997 writes and 2,187 flushes. The list of closed files adds five and six.

On the LENOVO, 1a37af15f drew Steam below an overlay after 7.21 and 7.03 s, by the manager's trial at 05:03. The seventh took 11.25 and 11.48 s there, and Linux 7.28 and 7.40 s. With its home in memory and no overlay it took 7.13 and 7.22 s, on the disk 7.94 to 8.09 s.

1749d8663 was on the LENOVO at 05:13, by the manager's trial, each program three times. None was slower than on the twelfth, signals in a terminal were right and none was missed:

| | s |
|---|---|
| Steam, the first start and three later ones | 10.36; 7.89, 7.96, 7.88 |
| Firefox | 2.39, 2.35, 2.32 |
| Chromium | 1.38, 1.42, 1.45 |
| IDEA | 9.07, 8.68, 8.96 |
| VS Code | 3.94, 3.85, 3.85 |
| Blender | 1.34, 1.34, 1.36 |

## The kernel and the system

The kernels, linked from the closed head: x86-64 `0838f347a7b258423e01498e6dbe064b971b2d14420ada7ff52cbed474863798`, i686 `c8c0b5e48f8ef85df77894aa6c7c5ce18cf23bf35a5adaa99644f48389f4cb66`. [release-system.md](../92-apps/release-system.md) has the system and its twin.

A kernel must be linked from the pushed head. It carries the number of the last commit that changed it, and a longer number, as that of a tree with changes, moves the text behind it: the same code then has another digest.

The system's path does not depend on the kernel, so a system whose changes are the kernel's alone would have the path of the one before, and publishing it would arm nothing. The sentence in `nix/Readme.md` gives it a path of its own.
