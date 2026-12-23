# The terminals with a lock of their own

The other half of step 94-9.10 of [plan.md](plan.md), written on 23 December 2026: `later/tty-lock` at b60b68fc6, over the seventh system, `later/seventh` 39723e030. One repair follows it, c4eb4bd24 on `later/tty-lock-stat`, which is the head to take; the times and the counts below are b60b68fc6's. It is not installed, it has not run on the LENOVO, and no suite has run on it. The input layer is the first half, [input.md](input.md). Lines of Linux are of 6.18.67, in `drivers/tty`.

* **A terminal window's bytes no longer wait for the big lock.** Both ends of a pseudo-terminal are read, written and polled without it, and their settings, counts, flushes and window size are asked for and changed without it.
* **Four busy terminals no longer queue for one lock.** 4000 bytes of output take 15 to 18 us in each of four pairs at once, before 122 to 128, and 15 to 19 in one alone, before 29. A key and its answer take 2.6 to 3.6 us in each of four, before 11 to 14, and 1.3 to 1.6 in one alone, before 2.2 to 2.3. Before is the seventh system.
* **The console still has the big lock,** and so do an open, a last close, the sessions and every signal. The list is below.
* Nothing here writes to a disk.

## The locks, beside Linux's

A terminal of ours has one spinlock, `lock` in `struct tty` (`rach2/sys/tty/tty.h`), held with interrupts off. Linux has five locks for the same, three of which sleep. One is enough for ours, since no copy to or from a program, no sleep and no signal is done under it: a hold lasts for a piece of 1024 bytes read or of 256 fed or written, and at a byte that ends or erases a line for that line.

| What | Ours now | Linux |
|---|---|---|
| the settings, and the input by them | the terminal's `lock` | `termios_rwsem`: shared by a read, a write and the input (`n_tty.c:2226`, `2360`, `1686`), alone for a change (`tty_ioctl.c:333`) |
| output and echo | the same | `output_lock` (`n_tty.c:123`, `2398`) |
| output stopped by ^S or TCXONC | the same | `flow.lock` (`tty_io.c:767`, `tty_ioctl.c:948`) |
| the session, the foreground group, packet mode's status | the same, and the big lock to change the first two | `ctrl.lock` (`tty_jobctrl.c:102`, `426`, `509`; `pty.c:60`, `213`) |
| the window size | the same | `winsize_mutex` (`tty_io.c:2310`, `2330`; `pty.c:289`) |
| one reader of an end at a time | a mutex for each end, `m_read` and `s_read` | `atomic_read_lock` (`n_tty.c:122`, `2219`) |
| one writer of a terminal at a time | `writing`, taken by `tty_write_lock` | `atomic_write_lock` (`tty_io.c:941`) |
| the bytes from one end to the other | the slave's `lock` is the lock of the pair, and the writer feeds the other end itself | a flip buffer and a kernel worker (`tty_buffer.c`) |
| open, last close, the list of terminals | the big lock | `tty_mutex` and `legacy_mutex` (`tty_io.c:145`, `1952`, `1663`; `tty_mutex.c:18`) |
| a hang-up beside a read or a write | the terminal's `lock` | `ldisc_sem` (`tty_ldisc.c:243`, `301`) |

In the order of locks a reader's mutex is in row 1, before the big lock, and a terminal's `lock` in row 11 ([`proc/Readme.md`](../../rach2/sys/proc/Readme.md)). The [terminal's Readme](../../rach2/sys/tty/Readme.md) has the rules.

**A signal waits for the end of the hold.** ^C is found under the lock, but the walk of its processes needs the big lock, which comes earlier in the order. So the hold only notes the signal, ends at that byte, and `tty_unlock` posts it. No reader gets the bytes behind ^C first.

## The steps

| Step | Commit | What it does |
|---|---|---|
| 1 | 9f8b2ad6b | the lock, where interrupts off and the big lock stood |
| 2 | f8d498c55 | read, write, vectors and poll of both ends without the big lock |
| 3 | 078cfe1a5 | the requests that need no more than the pair's lock (`pty_request_free` in `syscall.c`) |
| | dd3fa9e3e, 7f3c7fd59, 47decd2d3 | the host test's stand-ins, its races, and the longest hold as the documents state it |
| | 4721d1f83 | the join with the seventh system: `console_drain` takes the terminal's lock itself and returns whether its budget ended it, which the console's timer needs |
| 4 | b60b68fc6 | the console's timer starts when a session takes the console by TIOCSCTTY too |
| | c4eb4bd24 | the repair of the [second reading](#the-terminals-read-by-a-second-loop): an `fstat` of a slave takes the big lock again |

**Two faults met on the way.**

* **Master and the seventh system have the first, and step 1 repairs it.** A master's read of more than 512 bytes copies them in pieces and lets go between two. A flush by the other end in between left it reading bytes that were no longer there, and the count of waiting bytes went below 0. The table of races has it, race 5.
* **The seventh system has the second, and step 4 repairs it.** What comes over the serial line before a session has the console waits in COM1's ring. The seventh starts a timer for it in `tty_set_session`, but a session gets the console by TIOCSCTTY, which sets the fields itself. So a ^C typed early came only with the next byte or the next read. It is small: a shell reads at once, and a keyboard's keys do not go through that ring.

## What takes the big lock, and what it costs

Takes for each call, from `/sys/kernel/debug/bkl/calls`, 1000 calls of each kind, in one x86-64 guest with 4 processors for each kernel:

| Call | master, the seventh | step 1 | step 2 | step 3, b60b68fc6 |
|---|---:|---:|---:|---:|
| read, write, `readv`, `writev` of either end | 1 | 1 | 0 | 0 |
| `poll` of both ends | 2 | 2 | 0 | 0 |
| TCGETS, TCSETS, TIOCGWINSZ, FIONREAD, TIOCOUTQ, TCFLSH | 1 | 1 | 1 | 0 |
| TIOCGPGRP of the master | 1 | 1 | 1 | 1 |
| `open` and `close` of either end, each | 1 | 1 | 1 | 1 |

Microseconds a round in each pair, half a second for each figure: one run of master and of each step, and two of the seventh and of b60b68fc6, in turn. Two runs of one kernel differ by up to a third, so a smaller difference says nothing.

| | master | step 1 | step 2 | step 3 | the seventh | b60b68fc6 |
|---|---:|---:|---:|---:|---:|---:|
| a key and its answer, 1 pair | 2.26 | 1.64 | 1.40 | 1.43 | 2.23, 2.31 | 1.55, 1.34 |
| a key and its answer, 4 pairs at once | 12.55 | 7.50 | 1.84 | 2.94 | 11.30, 14.20 | 2.60, 3.55 |
| 4000 bytes of output, 1 pair | 29.45 | 15.54 | 16.33 | 16.95 | 28.77, 29.05 | 19.13, 14.76 |
| 4000 bytes of output, 4 pairs at once | 120.81 | 67.54 | 17.26 | 19.50 | 121.61, 127.64 | 18.44, 15.33 |

* A key and its answer are 16 bytes in and 64 out, with a poll before each read. One process has both ends, so no wake of another is in these figures.
* Linux gave no fair figure to set beside them. The testing PC's own Linux, 6.18.58, took 74 us for a key and its answer with one pair and 65 with four, but it was busy with other work, and there each byte goes through a kernel worker.

## The races, each forced once

Until now the big lock kept these apart, all but the fifth. In a throwaway kernel one side stands still for 30 ms at the place of the race while the other acts: once with the pair's lock held over the place, as on the branch, and once with the lock let go for the hold, as if each half had taken it alone. All ran on 23 December at 21:03 UTC+6, on x86-64, and the right column once more at b60b68fc6 at 21:44, with the same answers.

| Race | The lock let go | As on the branch |
|---|---|---|
| 1. The slave writes 10 bytes and closes, beside a master's read | the read fails with EIO, and the 10 bytes come after it | 10 bytes, then EIO |
| 2. The master writes a line and closes, beside a slave's read that does not wait | 0, an end of file, and the 10 bytes come after it | EAGAIN, 10 bytes, 0 |
| 3. A `vhangup` beside a slave's write | 3 bytes of the hung-up writer are left for the master | none |
| 4. A change of the settings that flushes, beside a slave's read of a line of 4 bytes | 0, a false end of file | 4 |
| 5. A flush beside a master's read of 2000 bytes | on master's kernel: 2000, of which 1488 were flushed, and FIONREAD then says -1488 | 512, and FIONREAD says 0 |
| 6. The master closes beside an open of the slave | without the open's count: ENXIO, then a page fault in the kernel | ENXIO, and the next pair gets the same number |
| 7. Another pair closes beside an `fstat` of a slave that TIOCGPTPEER opened with no devpts mounted | without the big lock: device 0:0, read from the freed pair, whose memory another call had filled with 0 | device 136:0 |

* Race 6 is kept apart by the big lock and by the count of opens under way (`opening`), as before.
* Race 7 is kept apart by the big lock alone. It ran at c4eb4bd24, at 23:05 UTC+6: once as there, and once with the repair taken out, which is b60b68fc6. The six before it ran again beside it, with the same answers.
* The host test `tty_hosttest` forces 1 to 5 as well: another processor's call comes just before each take of the pair's lock. It passes. Against sources that let the lock go at the places of the table it reports 9 failures, at least one for each of the five.

## The console, typed at

A program is process 1 of a guest, and its script types on the guest's serial line and keyboard. One run of each kernel on x86-64, 23 December, 21:42 to 21:50 UTC+6:

| Typed | The seventh | b60b68fc6 |
|---|---|---|
| ^C on the line before a session has the console, which takes it by TIOCSCTTY and does not read | nothing in 500 ms; it ends the next read | SIGINT after 2 ms |
| a line with two characters erased on the serial line, and a line on the keyboard | right | right |
| ^S on the line and ^Q 200 ms later, and Scroll Lock twice, each beside a write | the write waits | the write waits |
| ^C at a read that waits | EINTR, one SIGINT | the same |
| 1000 lines of 64 bytes as fast as QEMU gives them, beside a process that changes the settings without a pause | all right | all right |
| 500 lines at 115200 baud and 40 keys, beside the same process | all right, the keys in order | the same |

**Keys pressed during the fast flood are lost in part, on the seventh as well, and no lock is the cause.** COM1's interrupt and the keyboard's both go to processor 0. COM1's handler reads for as long as the line has bytes. A line of QEMU's has no speed, so the handler ran for 120 to 190 ms at a time, and once for some 500. QEMU's keyboard holds 8 keys meanwhile and drops the rest. A log of the interrupts showed none lost: whenever a byte waited, its interrupt was pending. `later/input-lock` loses more keys there than the seventh: its keyboard handler does not hold the big lock, so the reader empties COM1's ring beside it, and COM1's next interrupt, which goes first, mostly comes after 2 or 3 bytes of the keyboard's, on the seventh after 6 to 12. At the speed of a real line no kernel lost a key.

## What still takes the big lock

* **The console:** its output, since each byte waits for the screen or COM1, and what it does with a key, which [input.md](input.md) leaves to whoever has the big lock. Its terminal has its lock now; the screen and the port have none.
* An open, the last close of an end, the list of the pairs, an `fstat` of a slave, which looks its node up in that list, and a `vhangup`.
* The sessions and foreground groups (TIOCSCTTY, TIOCSPGRP, TIOCGPGRP and their like), whose calls look through the processes. The list of processes has its own lock on `later/process-list`, so these can be the next step once the two are joined.
* Every signal a terminal posts, and the judging of a process that seems to be in the background, until 94-9.1.
* The rare requests: TIOCSPTLCK, TIOCGPTN, TIOCPKT, TIOCGPTPEER, TCSBRK.

## What ran

* Both kernels link at b60b68fc6.
* The load on each kernel of the table, and on the lock checker's kernel at each step and at b60b68fc6: whole, no report.
* The load on i686 at b60b68fc6, twice: the same takes as on x86-64, and 2.48 and 2.41, 2.85 and 2.79, 18.04 and 17.62, 18.65 and 18.20 us in the order of the table.
* The races with their holds on x86-64. Their program without the holds on i686 and on the lock checker's kernel, both at b60b68fc6, for the paths of each close, hang-up and open: the right answers, no report.
* The console's program on the lock checker's kernel at b60b68fc6 as well: the same answers, no report.
* `tty_hosttest` and `virtio_console_hosttest`, each alone: they pass. Without step 4 the first has 3 failures.
* At c4eb4bd24: both kernels and the lock checker's link; the seven races with their holds on x86-64; their program without the holds on i686 and on the lock checker's kernel, with no report.

**Not run:** the races with their holds on i686 and on the lock checker's kernel; a real terminal program; anything on the LENOVO.

**To join it with the eighth system,** `later/eighth` 602dba9eb, which has `later/input-lock`: they meet in no code, only in rows 1, 11 and 12 of the table of locks in `proc/Readme.md` and in the lines of `tty_hosttest.c` and `kd_hosttest.c` in `tests/host/Readme.md`, where the words of both sides stay. A trial join with `later/input-lock` alone, ec317bb3f, linked on x86-64 and for the lock checker, and the console's program had the right answers on both, with no report. It was not kept.

## The names, read by a second loop

The same task read `later/names-kept` whole, from 12771561b to 3d37a4ce3, before the terminals. It found four faults; the verdict and what each repair showed are on #6899. Loop m1 repaired two, 8ec45bcb1 (freed memory used when a volume is unmounted beside a walk) and 97fe20445 (a path that gave the file under a mount), and loop s the other two. All four are in `later/seventh`, 39723e030. The forced cases are in `writes/`: `names-unmount.c`, `names-view.c` and `names-walk.c`, run by `names-forced.sh`, with `names-holds.py` for the kernel of the first.

## The terminals, read by a second loop

Loop m2 read the whole of `git diff 39723e030 b60b68fc6` and the callers of what it changes. The verdict is on #6899: yes, with one repair.

* **The fault.** An `fstat` of a slave looks its node up in the list of the pairs, which the big lock guards. `fstat_unlocked` in `syscall_fs.c` lets the lock go for every object whose operations have the mark `FILE_OPS_UNLOCKED` and whose description records no mount, and step 2 gave a slave that mark. So the walk of the list ran beside the closes that free a pair of it. `newfstatat` and `statx` with an empty path ask the same function.
* **Who meets it.** A slave opened by its path records the mount of its devpts, and its `fstat` kept the big lock. TIOCGPTPEER records one only where a devpts is mounted on `/dev/pts`, so it takes a small image or a container without one. An installed system mounts one.
* **The repair** leaves an `fstat` of a slave to the big lock, as on the seventh. The node could be read from the pair that the descriptor holds, with no list and no lock. That is a later step, if an `fstat` of a terminal is ever seen to wait.
* **For the next type that gets the mark:** the kernel asks it for more than the operations. `file_ops_unlocked` also decides for `fstat`, for a seek and for the last close, so each of them has to be read too.

The rest was found right: the waits and their wakes, two readers of one end, a reader stopped by a signal, a tracer or a freeze while it has the mutex, a close beside an open, the signals after a hold, `poll`, epoll, the requests without the big lock, and the virtio console's thread. Every other walk of the list has the big lock.

The join with the process list, 019c2dee2 on `later/ninth-parts`, takes the big lock before the list's lock where a terminal signals a group. The other order, which git had made without a conflict, let two processors wait for each other.

## The programs

In `terminals/`, each built by `timers-graphics/build.sh`, or for i686 by hand in the same way with `vendor/musl/install`, and run by `guest.sh KERNEL PROGRAM`:

* `tty-load.c`: the takes for each call, then the rounds.
* `console.c`: the console, typed at. Its script is `console.sh KERNEL PROGRAM`, in place of `guest.sh`.
* `races.c`: the seven races. Its kernel has the holds that `races.py` puts into the sources; `races.py open` lets the lock go for the first six, `races.py stat` takes the repair of the seventh out, `races.py master` is for the sources before the lock.
