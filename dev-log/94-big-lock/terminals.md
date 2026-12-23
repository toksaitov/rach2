# The terminals with a lock of their own

The other half of step 94-9.10 of [plan.md](plan.md), written on 23 December 2026: `later/tty-lock` at 47decd2d3, over master 12771561b. It is not installed, it has not run on the LENOVO, and no suite has run on it. The input layer is the first half, [input.md](input.md). Lines of Linux are of 6.18.67, in `drivers/tty`.

* **A terminal window's bytes no longer wait for the big lock.** Both ends of a pseudo-terminal are read, written and polled without it, and their settings, counts, flushes and window size are asked for and changed without it.
* **Four busy terminals no longer queue for one lock.** 4000 bytes of output take 19.5 us in each of four pairs at once, before 120.8, and 17.0 in one alone, before 29.5. A key and its answer take 2.9 us in each of four, before 12.6, and 1.4 in one alone, before 2.3.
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

**A fault met on the way, repaired in step 1; master has it.** A master's read of more than 512 bytes copies them in pieces and lets go between two. A flush by the other end in between left it reading bytes that were no longer there, and the count of waiting bytes went below 0. The table of races has it, race 5.

## What takes the big lock, and what it costs

Takes for each call, from `/sys/kernel/debug/bkl/calls`, 1000 calls of each kind, in one x86-64 guest with 4 processors for each kernel:

| Call | master | step 1 | step 2 | step 3 |
|---|---:|---:|---:|---:|
| read, write, `readv`, `writev` of either end | 1 | 1 | 0 | 0 |
| `poll` of both ends | 2 | 2 | 0 | 0 |
| TCGETS, TCSETS, TIOCGWINSZ, FIONREAD, TIOCOUTQ, TCFLSH | 1 | 1 | 1 | 0 |
| TIOCGPGRP of the master | 1 | 1 | 1 | 1 |
| `open` and `close` of either end, each | 1 | 1 | 1 | 1 |

Microseconds a round in each pair, half a second for each figure, one run of each kernel, so a difference of a few tenths says nothing:

| | master | step 1 | step 2 | step 3 |
|---|---:|---:|---:|---:|
| a key and its answer, 1 pair | 2.26 | 1.64 | 1.40 | 1.43 |
| a key and its answer, 4 pairs at once | 12.55 | 7.50 | 1.84 | 2.94 |
| 4000 bytes of output, 1 pair | 29.45 | 15.54 | 16.33 | 16.95 |
| 4000 bytes of output, 4 pairs at once | 120.81 | 67.54 | 17.26 | 19.50 |

* A key and its answer are 16 bytes in and 64 out, with a poll before each read. One process has both ends, so no wake of another is in these figures.
* Linux gave no fair figure to set beside them. The testing PC's own Linux, 6.18.58, took 74 us for a key and its answer with one pair and 65 with four, but it was busy with other work, and there each byte goes through a kernel worker.

## The races, each forced once

Until now the big lock kept these apart, all but the fifth. In a throwaway kernel one side stands still for 30 ms at the place of the race while the other acts: once with the pair's lock held over the place, as on the branch, and once with the lock let go for the hold, as if each half had taken it alone. All ran on 23 December at 21:03 UTC+6, on x86-64.

| Race | The lock let go | As on the branch |
|---|---|---|
| 1. The slave writes 10 bytes and closes, beside a master's read | the read fails with EIO, and the 10 bytes come after it | 10 bytes, then EIO |
| 2. The master writes a line and closes, beside a slave's read that does not wait | 0, an end of file, and the 10 bytes come after it | EAGAIN, 10 bytes, 0 |
| 3. A `vhangup` beside a slave's write | 3 bytes of the hung-up writer are left for the master | none |
| 4. A change of the settings that flushes, beside a slave's read of a line of 4 bytes | 0, a false end of file | 4 |
| 5. A flush beside a master's read of 2000 bytes | on master's kernel: 2000, of which 1488 were flushed, and FIONREAD then says -1488 | 512, and FIONREAD says 0 |
| 6. The master closes beside an open of the slave | without the open's count: ENXIO, then a page fault in the kernel | ENXIO, and the next pair gets the same number |

* Race 6 is kept apart by the big lock and by the count of opens under way (`opening`), as before.
* The host test `tty_hosttest` forces 1 to 5 as well: another processor's call comes just before each take of the pair's lock. It passes. Against sources that let the lock go at the places of the table it reports 9 failures, at least one for each of the five.

## What still takes the big lock

* **The console:** its output, since each byte waits for the screen or COM1, and what it does with a key, which [input.md](input.md) leaves to whoever has the big lock. Its terminal has its lock now; the screen and the port have none.
* An open, the last close of an end, the list of the pairs, and a `vhangup`.
* The sessions and foreground groups (TIOCSCTTY, TIOCSPGRP, TIOCGPGRP and their like), whose calls look through the processes. The list of processes has its own lock on `later/process-list`, so these can be the next step once the two are joined.
* Every signal a terminal posts, and the judging of a process that seems to be in the background, until 94-9.1.
* The rare requests: TIOCSPTLCK, TIOCGPTN, TIOCPKT, TIOCGPTPEER, TCSBRK.

## What ran

* Both kernels link at 47decd2d3.
* The load on master's kernel, on each step, and on the lock checker's kernel at each step: whole, no report.
* The load on i686 at 47decd2d3: the same takes as on x86-64, and 2.39, 2.71, 17.62 and 18.06 us in the order of the table.
* The races with their holds on x86-64. Their program without the holds on i686 and on the lock checker's kernel, both at 47decd2d3, for the paths of each close, hang-up and open: the right answers, no report.
* `tty_hosttest` and `virtio_console_hosttest`, each alone: they pass.

**Not run:** the races with their holds on i686 and on the lock checker's kernel; a real terminal program; anything on the LENOVO.

**To join it with the other branches:** `later/seventh` and `later/input-lock` both have the timers' change of the console (afa17efa0). It meets this one in four places of `tty.c` around `console_drain` and in the list of files of `tty_hosttest.c`, besides `proc/Readme.md` and `tests/host/Readme.md`. Both changes stay: `console_drain` takes the terminal's lock itself and returns whether its budget ended it.

## The names, read by a second loop

The same task read `later/names-kept` whole, from 12771561b to 3d37a4ce3, before the terminals. It found four faults; the verdict and what each repair showed are on #6899. Loop m1 repaired two, 8ec45bcb1 (freed memory used when a volume is unmounted beside a walk) and 97fe20445 (a path that gave the file under a mount), and loop s the other two. All four are in `later/seventh`, 39723e030. The forced cases are in `writes/`: `names-unmount.c`, `names-view.c` and `names-walk.c`, run by `names-forced.sh`, with `names-holds.py` for the kernel of the first.

## The programs

In `terminals/`, each built by `timers-graphics/build.sh`, or for i686 by hand in the same way with `vendor/musl/install`, and run by `guest.sh KERNEL PROGRAM`:

* `tty-load.c`: the takes for each call, then the rounds.
* `races.c`: the six races. Its kernel has the holds that `races.py` puts into the sources; `races.py open` lets the lock go for them, `races.py master` is for the sources before the lock.
