# The join of the sixth system, and the input layer with locks of its own

Two pieces of work of 23 December 2026. `later/sixth` joins the finished steps on USB, the timers, `process_madvise` and the end of an address space. `later/input-lock`, over it, is the input half of step 94-9.10 of [plan.md](plan.md). Neither is installed, neither has run on the LENOVO, and no suite has run on them. Every test guest had its disks in memory.

* **A keyboard's or a mouse's report over USB no longer waits for the big lock, and neither does a key of a PS/2 keyboard.** The longest wait went from 15.4 ms, beside a stick pulled in use, and from 48.7 ms, beside two programs that hold the lock again and again, to none.
* **A program reads its events without the big lock too:** beside those two programs at most 0.1 ms after an event's time, before 5.4 ms.
* **A PS/2 mouse, touchpad or TrackPoint still waits at its interrupt's entry on this branch.** `later/kernel-threads` ends that, step 94-8.5, in the way given below.
* No write to a disk, no flush and no order of writes changes, but for the one that `later/mmput-thread` moves, below.

## The join, `later/sixth` at 440242425

Master 12771561b with `later/timers` at 2fd003c07, `later/usb-lock` at 8d116a65b, `later/madvise-hold` at 86b68b910 and `later/mmput-thread` at a0cdff838.

The last of them moves a write in time, in a rare case: the pages that an ending process stored in a mapped file are then written by a kernel thread, a moment after the truncation that met them. It is the last merge on both branches, so it can be left out by itself: without it the join is 50164a188 and the input step 2dbf80dee.

**The boot processor no longer takes the big lock to ask USB,** neither at a tick nor when it goes idle. What still takes it at a tick is a signal to post, an ATA transfer that waits, and a record of the kept log.

Three faults that no branch has alone, the last made by Git without a conflict:

* **The look for a lost interrupt could be put off for ever.** Each question when USB is next due counted from the question, not from the last look, and an idle processor asks at each wake. With the controller's interrupts silenced behind the driver's back and a kernel timer every 20 ms on the boot processor, a pulled stick was noticed after 4.395 s; with 50164a188 after 0.015 s.
* **Under the kernel's own shell no thread runs,** and the timers' branch would have asked USB ten times a second there. It is asked each millisecond, as before.
* Two host tests, `paging_hosttest` and `devmap_hosttest`, had got the same missing function from two branches and did not link.

## The locks, beside Linux's

| | Ours now | Linux 6.18.67 |
|---|---|---|
| an event and its device's state | a lock for each device (`evdev.c`) | `event_lock` |
| the queue of one open | a lock for each open | `buffer_lock` (`drivers/input/evdev.c`) |
| which devices there are | `evdev_lock`, before both | `input_mutex` |
| a key held, and its repeat | `input_lock`, held until the event has gone out | `event_lock` |
| what the console does with a key | a queue of 64 keys, taken in order by whoever has the big lock: the reporter if it is free, else a timer | a terminal's flip buffer and a work queue |
| a PS/2 keyboard's driver | `kbd_lock` (`ps2kbd.c`) | `serio->lock` |
| the writes to the 8042 | `i8042_lock` | `i8042_lock` |

The order is `kbd_lock`, then `i8042_lock` or `input_lock`; that and `evdev_lock`, then a device's, then an open's or the console's queue. The table in [`proc/Readme.md`](../../rach2/sys/proc/Readme.md) has it, and the [terminal's Readme](../../rach2/sys/tty/Readme.md) describes the path of a key.

**The big lock is still taken** for what the console does with a key, since its terminal has no lock of its own; to add an input device or take one away, a PS/2 keyboard's reconnect among them; and for an open, a close, a write and a request of an event device. While a graphical session has the screen, a key for the console is only counted, and that needs no big lock.

## The commits of `later/input-lock`

| Commit | What it does |
|---|---|
| 9eff3534d | a key ends a suspend and lights the console from any processor |
| 15b2207ac | the locks of a device, of an open and of the console's queue; read and poll without the big lock |
| 9dccb961c | USB's reports without the big lock; a change of the lights asks the USB thread for a pass |
| c5df98023 | a host test's row for the order of a repeat and a release |
| fcc673526 | interrupts off while the console takes a key, which 15b2207ac had missed |
| 2dbf80dee | the PS/2 keyboard's interrupt without the big lock |
| 4079e29af | takes in the join's last branch |
| ec317bb3f | takes in the seventh system, `later/seventh` at 39723e030 |

The seventh system and the input step meet in one file of code, `display/blank.c`, where the seventh starts the unblanking timer once for each unblank asked for (cd1f58c5c). Both hold together: whoever sets `unblank_asked` starts the timer after it, and the unblank clears it under the console's lock.

## What it gave

Most lines are one guest on each kernel, so a time says what can happen and not how often.

| Longest time, ms | The join | With the locks |
|---|---:|---:|
| **a USB keyboard and mouse in use beside 6 pulls of a stick** | | |
| a pass's wait for the big lock | 15.4 | 0 |
| from the interrupt to the end of the pass | 18.1 | 4.3, 10.0 and 12.1 |
| **the same beside two programs that hold the big lock again and again, no pull, 2 guests each** | | |
| a pass's wait for the big lock | 48.7 and 1.3 | 0 and 0 |
| from the interrupt to the end of the pass | 48.9 and 1.7 | 3.4 and 0.4 |
| from an event's time to the program that reads it, 1 guest each | 5.4 | 0.1 |

| A PS/2 keyboard and mouse beside the two programs | Before 2dbf80dee | After |
|---|---:|---:|
| 63 interrupts of the keyboard waited for the big lock, ms in all | 47.4 | 0 |
| 90 interrupts of the mouse, ms in all | 77.9 | 82.1 |

* What is left from the interrupt to the end of a pass is the pass itself. QEMU carries out a stick's transfer inside the write that starts it, up to 10 ms, and a real controller does not.
* No key was lost and none came out of order: 145 of 145 keys and 435 of 435 movements beside the pulls, on the last kernel but the merge.
* A light that a program changes while the stack rests reaches the keyboard in 2 ms, before in 3.

## What the big lock had kept apart

Three races that it had hidden, each forced once in a host test without its repair and once with it. None could happen before this work, though the message of 15b2207ac reads as if the first had.

* **A repeat after its key's release.** The repeat's timer let `input_lock` go before it sent the event, so that a release on another processor could come between, and a program would see the key held. Now the event goes out under the lock its state changed under.
* **A key that comes while the console blanks,** which found the screen not dark yet and left it dark. The blanking now looks again for a key after it.
* **COM1's interrupt in the middle of a USB key.** Both feed the console's terminal. A USB report used to turn interrupts off for the console's part; 15b2207ac did not, and fcc673526 does.

## What ran

* Both kernels and the lock checker's link at both heads.
* The host tests of the changed files, by hand: `input`, `evdev`, `evdev64`, `kd`, `blank`, `devfs`, `hid`, `hid_parse`, `usb_interrupt`, `ps2kbd`, `ps2kbd250`, `ps2mouse`, `synaptics`, `psmouse_synaptics`, `psmouse_attr`, `trackpoint`, `alps`, `elantech`, `virtio_input`, `xhci`, `ath9k_ant`; for the join `timercal`, `mm`, `paging`, `devmap`, `rss`.
* **The lock checker's kernel, once each:** the eight USB loads of [usb.md](usb.md) at 2dbf80dee, and the PS/2 keyboard beside the two programs. The only report in each is the one made on purpose; the load in the kernel's own shell ends before that one and has none.
* The kernel's own shell by a USB keyboard, and suspends ended by a USB and by a PS/2 key, in 0.04 s.

**Not run:** i686, which was only linked; anything on the LENOVO; the load that forced loop m's fault, on the join.

## For 94-8.5: the PS/2 mouse

Done since on `later/kernel-threads`, as this chapter has it: the lock is `serio_lock`, and [kernel-threads.md](kernel-threads.md) has the race forced. The trial boot is still to come.

Its interrupt drives the touchpads and the TrackPoint, some 9,000 lines (`ps2mouse.c`, `synaptics.c`, `trackpoint.c`, `alps.c`, `elantech.c`). By reading, one lock is enough, as Linux's `serio->lock`:

* Every command to the device begins in `cmd_begin_state` and ends in `cmd_end_state`, and between them the interrupt reads nothing. So the lock goes over the interrupt's whole work and over those two places.
* `cmd_end_state` calls the interrupt's handler itself and must call the part under the lock.
* Beside them the packet's state is changed by the ALPS pad's flush timer (`flush_run`) and by `platform_mouse_resync`, and `reconnect_wanted` by the interrupt and by `kpsmoused`.
* The writes to the controller have their lock already.

Before an installation, a trial boot on the LENOVO: its keyboard is a PS/2 one, and QEMU's never resets itself.

A remark on the join said that `kusbd` makes a pass each millisecond while a mouse moves and for a second after. It does not: a report that ended well is no activity (`event_is_activity`, `usb/xhci.c`). 31 keys and 93 movements cost 171 passes.

## A key without a person

The 8042's command 0xD2 puts a byte into the controller's buffer as if the keyboard had sent it, so the whole path from the interrupt on runs. A throwaway kernel (`input/inject-0xD2.patch`) gives it a file, `/sys/kernel/debug/kbd/inject`. `input/kbdtry.c` presses and releases F13 through it 1000 times beside three programs that fork and a Caps Lock light that changes every 70 ms, then holds it for a second.

Once each on the join with the seventh system, ec317bb3f, in a guest of four processors:

| | Plain kernel | Lock checker's |
|---|---:|---:|
| events, lost, wrong | 2000, 0, 0 | 2000, 0, 0 |
| half within, us | 173 | 300 |
| longest, us | 6461 | 3157 |
| repeats in the second, each after | 23, 33.0 ms | 23, 33.0 ms |
| repeats after the release | 0 | 0 |

No fault in either log. The load and the patch are the manager's, whose own two runs, on a kernel of the branch before this join, gave the same but for a half within 236 us.

## The programs

The key's in `input/`: `kguest.sh KERNEL PROGRAM LOG` boots `kbdtry`, built with the host's compiler and `-static`. The others in `usb/`, as [usb.md](usb.md) says. New in [`usbguest.py`](usb/usbguest.py): `HOGS=1` with `input 0`, `PS2=1`, `lamp N`, and `lost N`, which needs a kernel made to lose the controller's interrupts.
