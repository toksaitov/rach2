# The terminals, the console and the input devices without the big lock

Task #6950, what step 94-9.10 of [the plan](plan.md) had left: the opens, the closes and the sessions of the terminals, the console's output and its keys, the log, and the calls on the input devices. The code is in `later/lock-out`, 7c8373bd2b, and not installed. It has not run on the LENOVO, no suite has run on it, and nobody else has read it. The base of the counts is the branch before the task. Linux's lines are 6.18.67's. [terminals.md](terminals.md) and [input.md](input.md) have the first halves.

* **No call on a terminal, the console, the log or an input device takes the big lock**, but for one hold in the walk of the path to a terminal on a KRFFS root, which an installed system does not have. On the base most took it 1 to 4 times.
* **A busy console held it longest.** Two seconds of lines, records, answers and settings took it 45,246 times, for 1.51 s. They take it 63 times now, for 0.4 ms, and the programs that change the settings get through 4.7 times as many.
* **One processor at a time writes the log and the console**, whichever comes first, and the others leave their records to it, as Linux's `console_sem` works. A record may be made under any lock.
* **Thirty-two races were forced** on x86-64, i686 and the lock checker's kernel. Without its protection each went wrong, and with it none did. The checker reported nothing.
* Nothing here writes to a disk.

## The count

[count.c](terminals-input/count.c) makes each call many times in an idle guest of four processors with a KRFFS root, and reads `bkl/calls`. Holds for one call, and their length on the base, on x86-64:

| Call | Base | us | Now |
|---|---:|---:|---:|
| open and close of `/dev/ptmx` | 2 | 16.6 | 1 |
| open and close of a slave | 3 | 2.8 | 1 |
| TIOCGPGRP of a master, TIOCSPTLCK, `vhangup` | 1 each | | 0 |
| a session that opens a terminal | 2 | | 1 |
| a session that takes it and sets its group | 3 | | 1 |
| open and close of `/dev/console` | 2 | 0.9 | 0 |
| a byte written to the console | 1 | 59.5 | 0 |
| an empty read of the console, TCSETS | 1 each | | 0 |
| TCXONC, stop and start | 2 | 20.4 | 0 |
| KDSKBMODE, twice | 2 | 18.2 | 0 |
| KDSKBLED, twice | 2 | 20.2 | 0 |
| a blank and an unblank by TIOCLINUX | 2 | 1,127 | 0 |
| a record written to `/dev/kmsg` | 1 | 245 | 0 |
| open and close of an event device | 2 | 1.2 | 0 |
| EVIOCGNAME, an empty read of `/mouse` | 1 each | | 0 |
| EVIOCGRAB, twice | 2 | | 0 |
| a key's press and release written to an event device | 2 | 1.0 | 0 |
| the PS/2 mouse's rate in `/sys`, read | 1 | | 0 |
| the same, written | 1 | 216 | 0 |
| a virtio keyboard's `unbind` and `bind` | 4 | 12,600 | 0 |

The hold that is left is the walk of the path to `/dev/ptmx` or `/dev/pts/N`, 0.4 to 1.0 us, since KRFFS still counts its nodes under the big lock. i686 and the checker's kernel have the same holds.

Three loads ran beside others on the base and on the new kernel, side by side:

| Load | Base: holds | time | Now: holds | time |
|---|---:|---:|---:|---:|
| 2 s of opens, closes, sessions and hang-ups of pseudo-terminals | 83,587 | 808 ms | 22,627 | 100 ms |
| 2 s of the console: lines, records, answers, settings, blanks | 45,246 | 1.51 s | 63 | 0.4 ms |
| 4 s of the input devices: keys, reads, modes, rebinds | 313,610 | 5.4 s | 3,535 | 0.9 s |

The rest of the first load is KRFFS's names. The rest of the third was `/mouse` and the binds of the virtio devices, which left the big lock after this run: on 7c8373bd2b the answers and the same load take it 96 times. The changes of the console's settings went from 2,116 to 9,953 in the 2 s, and the keys through the event devices from 5,409 to 62,655 in the 4 s.

A start of Xfce on the test disk with GNU's programs, in 10 s: the twenty calls and threads that hold it longest took it 2,490 times for 63.2 ms on the base, and 121 times for 4.0 ms now. The branch held the work of other tasks by then, so a part of that is theirs. The 230 ms that the terminals held in a start on the LENOVO were not measured again.

## What each lock guards

| What | Linux | Ours |
|---|---|---|
| the pairs, their numbers, opens and last closes | `tty_mutex` (drivers/tty/tty_io.c:145; `ptmx_open`, pty.c:823) and `devpts_mutex` (pty.c:814) | the mutex `tty_mutex` (`tty/tty.c`), and a count in the pair, `opening`, of the opens between the choice of the pair and its binding |
| a claim, the foreground group, a hang-up, a session's end | the terminal's `legacy_mutex` (`tty_lock`, tty_mutex.c:15; `tiocsctty`, tty_jobctrl.c:369; `__tty_hangup`, tty_io.c:581), `ctrl.lock` (tty_jobctrl.c:509) and `tasklist_lock` | `tty_mutex` for the step, and the terminal's own lock for the change |
| who writes the log and the console | `console_sem` and its `console_owner` (kernel/printk/printk.c:96, 1868; `do_con_write`, drivers/tty/vt/vt.c:3224) | klog's owner (`klog_owner`, `klog.c`), a processor that does not sleep while it is one; a record beside it is kept in a queue any processor may add to |
| the screen's text beside a blank, a scroll and a font | the same `console_sem` (vt.c:499, 3572) | the spinlock `console_lock`, under the owner |
| the blank | the same (`do_blank_screen`, vt.c:4620) | `dark_lock` (`display/blank.c`), under which the state is read and the lights are given it |
| the keys on their way to the console | `kbd_event_lock` (drivers/tty/vt/keyboard.c:138, 1537) | the spinlock `console_keys_lock` over the queue of keys, and one processor at a time that empties it (`console_taking`, `input.c`) |
| the console's keyboard mode and LEDs | `kbd_event_lock` and `led_lock` (keyboard.c:139, 1844) | the mutex `kd_mode_lock` (`kd.c`), and `input_lock` for the step from the flags to the devices |
| a program's write or request on an event device | the device's `mutex` (drivers/input/evdev.c:35, 516, 1268) | a mutex in each event device (`evdev.c`) |
| the grab, the readers and the events | the same mutex and `client_lock` (evdev.c:34), `event_lock` (`input_inject_event`, drivers/input/input.c:419) | the same mutex, the device's spinlock, and one for the queue of each open |
| the coming and going of a device | `input_mutex` (input.c:50, 2376) | the spinlock `evdev_lock`; a device is shown once its driver has described it, and an open whose device was replaced meanwhile answers `ENODEV` |
| the PS/2 keyboard's commands | the keyboard's `mutex` and its work (`atkbd_event_work`, drivers/input/keyboard/atkbd.c:638) | `kbd_lock`, a timer of its own, and one processor at a time that moves the commands on (`moving`, `arch/x86/ps2kbd.c`) |
| the files of the PS/2 mouse | `psmouse_mutex` (drivers/input/mouse/psmouse-base.c:115) | the driver's one run of commands at a time (`port_change_begin`, `arch/x86/ps2mouse.c`); the removal of the files does not wait for a write under way |
| a pointer's motion | `event_lock` of each device | the spinlock `motion_lock` (`mouse.c`), over the touchpads' and the event devices' part |

**Why one mutex serves for the terminals.** Linux holds `tty_mutex` over its list and a mutex for each terminal over its claims. Ours are rare and wait for nothing but memory, so `tty_mutex` does both. The bytes of a terminal never take it: they have the terminal's spinlock, as before.

**The log's owner.** A record tries to become the owner. Where another processor is, or the maker has interrupts off and may hold a spinlock the screen or the port wants, the record is kept whole, and the owner writes it before it leaves, or the next tick does. So `klog` never waits. A write to the console does wait, with no spinlock held. A reader of `/dev/kmsg` first has the kept records put in the ring (`klog_sync`), so it finds what was logged before its read. A processor that waits for the big lock with interrupts off writes the kept records out as well, since the report of a hard lockup may be among them, and nobody else may be left to write it.

**The timers.** The console, its blank, its keys, the quiet start and the PS/2 keyboard had timers that ran under the big lock, in a thread made for them. Each has a timer of its own now. `bkltimer.c` keeps the timers that take no lock, and the thread `kbkltimer` is gone.

## The races

[pts.c](terminals-input/pts.c), [con.c](terminals-input/con.c) and [inp.c](terminals-input/inp.c) run on a kernel with the holds of [ptshold.py](terminals-input/ptshold.py), [conhold.py](terminals-input/conhold.py) and [inphold.py](terminals-input/inphold.py). One side stops at the spot until the other has come, and the row says what came out. Each is forced without its protection and with it, on the three kernels.

| Race | Without | With |
|---|---|---|
| two session leaders claim one terminal | both have it | one |
| an open claims it beside TIOCSCTTY | both | one |
| both ends close at once | the kernel stops | the pair is freed once |
| a slave opened as its master closes | the kernel stops | one or the other |
| a slave's number passes to another user's pair | the user has root's terminal open | the open is refused |
| `/dev/tty`'s number passes on | another session's terminal is opened | the open is refused |
| TIOCSPGRP beside the loss of the terminal | a foreign group in front of the session that has it next | that session's own group |
| `vhangup` beside the last close | freed memory is used, and a processor locks up | the terminal is hung up or gone |
| `chmod` beside a `chown` of a slave | root's terminal has mode 666 | 600 |
| an open of `/dev/ptmx` beside the umount of its devpts | the kernel stops; on i686 the open fails | both succeed |
| a walk of the pairs beside a close | an `fstat` with device number 0 | the slave's |
| two opens at the most pairs of a devpts | 2 pairs in a devpts of 1 | 1 |
| a record beside a line of the console | the line is cut in two | both whole |
| a screen's answer beside a typed byte | the byte lies inside the answer | beside it |
| a stop of output beside its restart | Scroll Lock stays lit | off |
| two changes of the LEDs | the older is shown | the newer |
| a record read back beside another's delivery | not found | found |
| a record at the power off | cut | whole |
| a record beside netconsole's timer | never sent | sent |
| a hard lockup while every other processor waits | reported 26 to 37 ms before the lockup ends | 2.5 s before |
| a blank beside an unblank | a dark screen that says it is lit | lit |
| a key beside KDSKBMODE | a key's code of the old mode in the new one | none |
| two keys on two processors | `ba` | `ab` |
| a queue full of keys | 33 of 61 come | 61 |
| the LEDs through two keyboards | 1 of 3 lit | 3 |
| two writes to one event device | 2 of 16 events inside the other's | none |
| a grab beside the revocation of its open | every other open is `EBUSY` for good | a grab succeeds |
| an open beside a registration | a keyboard without its LEDs | with them |
| an open whose device is replaced | the new device | `ENODEV` |
| a motion written to two mice | 3 of 8 counts | 8 |
| the PS/2 keyboard's reset beside its timer | two processors in its driver | one |
| a write of the mouse's file beside the files' removal | neither ends | both end |

A panic beside a record half written has its own records whole at once. The scrollback and the read of the log at a place (`read_at`) were read for races and not forced.

## Faults met on the way

* **The lights of a virtio keyboard logged an error at every change.** QEMU gives back the bytes it has read as if it had written them, and the virtio core took that for a fault of the device: 2,127 lines in 8 s of a load, each of which held the console. The length of a buffer that the device only reads is taken for 0 now (b0503ee639). The base has it.
* **A key could be shown in the wrong mode, and two keys could change places**, once the keys were taken by more than one processor. Both are in the table above; the base had them under the big lock.
* **The report of a hard lockup came only at its end**, once a record was kept for a holder of the big lock and every other processor waited for that lock.
* **Five sentences of the Readmes** still put this work under the big lock. They are right since 1cd9eb576d.

## What still takes the big lock

* The walk of a path on a KRFFS root, once for an open, and TIOCGPTPEER's.
* The open of the mouse by its old name, `/mouse`. Its reads and its close do not.
* The requests AUDIO_* of the console, for the sound drivers.
* `kvideod`, the cameras' thread, for its files in `/sys` and `/dev`, which have locks of their own now, so it needs it no more.
* A thread that opens or closes a kernel's own pseudo-terminal (`pty_kernel_make`, `pty_kernel_close`), such as `khvcd`, may sleep for `tty_mutex` there.

## The trial of the whole

* The answers of the calls are those of the base: the console's and the input devices' (215 asked) on the three kernels. Every line and record of the console's load was whole, once and in order, at the serial port, and 935 through netconsole.
* A USB keyboard and mouse were pulled and plugged three times, and typed and moved after each.
* Xfce on the test disk: a login typed at the PS/2 keyboard, `desktopctl start`, a pointer that follows the mouse, and `desktopctl stop`, which gives the console and the keyboard back. The same on the checker's kernel, with no report.
* The host tests of the changed files of the log, the blank, the opens and the input devices ran once at their steps and passed, klog, blank, open, evdev, kd, input and those of the keyboards, mice and touchpads among them. They did not run on the last head.

## Running it

[build.sh](terminals-input/build.sh) builds the three kernels of a tree, with the holds or without. [guest.sh](terminals-input/guest.sh) runs one of the programs in a guest on each, side by side, while [typist.py](terminals-input/typist.py) types at the port and at QEMU's monitor. [races.sh](terminals-input/races.sh) runs the races of a program with their protection and then each without. [lines.py](terminals-input/lines.py) reads the port's file for cut lines. Each names what it needs in its first lines. From a tree that is built:

```
cd dev-log/94-big-lock/terminals-input
sh build.sh TREE X; sh build.sh TREE Xp ptshold.py; sh build.sh TREE Xh conhold.py inphold.py
sh guest.sh pts fs:2 X; sh guest.sh con fs:2t:2i X; sh guest.sh inp fs:4 X; sh guest.sh inp v X
sh races.sh Xp pts cbdojtgvmuwn; sh races.sh Xh con ralkye; sh races.sh Xh inp bmoqgwkpnxcu
EXTRA="-smp 2" sh guest.sh con h Xh
```
