# USB with locks of its own, and its thread with interrupts on

What `later/usb-lock` changes in the USB stack, measured on 23 December 2026 in guests beside 312cdbf97, the commit it was cut from. It is the first part of fault 3 of [plan.md](plan.md), its step 94-8.1. It holds master 12771561b, the fifth system. Nothing of it has run on the LENOVO, and no suite has run on it.

* **One thread makes every pass over the stack, with interrupts on and without the big lock.** Before, a pass was made with interrupts off, by the thread, by the tick inside its interrupt and by programs' calls.
* **A stick no longer waits for the big lock.** Beside two programs that hold it again and again, 16 MiB are read in 0.44 s, before in 1.43 s. With nothing beside it the time is the same.
* **What is written to a stick, and in what order, is the same.**
* **A pulled stick's disk goes 0.1 s after the pull, before 0.03 s.** The thread that lets it go looks ten times a second at a stick still in use.

## The commits

| Commit | What it does | Step of the plan |
|---|---|---|
| 8ea677009 | a stick's disk is made and let go in a thread of its own, `usb-storage`, which may sleep; before, in the passes and at the entry of every system call | what (a) needs |
| 923c36f50 | every pass is made in `kusbd`, with interrupts on; the tick only looks for what a lost interrupt left | what (a) needs |
| 01fde6329 | takes in master 12771561b | |
| 0400c3f00 | a mutex for each device, and locks for what a class driver and a stick's requests share with a pass, all still under the big lock | (a), (b) |
| 79fbe6320 | the pass leaves the big lock, and the look leaves the tick's locked part | (c) |
| 8d116a65b | a sentence of the x86 Readme | |

The step left the tick before the locks came, and not after them as the plan has it: a mutex cannot be taken in an interrupt. Each commit links on both architectures and can be taken back alone, the last first.

## The design, beside Linux's

| | Ours now | Linux 6.18.67 |
|---|---|---|
| a device | a mutex, a hub's before those of the devices below it (`device_mutex`, `usb/core.c`) | `usb_lock_device` (`drivers/usb/core/hub.c:5908`) |
| who registers a device and takes leave of one | `kusbd` alone | `hub_event` in one queue (`hub.c:5883`) |
| the requests and transfers of a driver | the spinlock `class_lock` | `hcd_urb_list_lock` |
| the controller's rings | a spinlock for each controller, as before | `xhci->lock` |
| an ended transfer | the interrupt wakes `kusbd`, which hands it out | the interrupt hands it out, or a bottom half (`drivers/usb/host/xhci-ring.c:3238`) |
| a lost interrupt | a look ten times a second, which wakes `kusbd` | nothing |
| a stick's disk | `usb-storage` | the SCSI layer's own work |

The big lock is still taken for two kinds of call out of a pass, since the state behind them has no other lock: those into the input layer, a report or a device that comes or goes (a report no longer, since [input.md](input.md)), and the four calls into a class driver, today the camera's (`usb_call_begin`). It is never waited for under a spinlock. A reader that holds the big lock may wait for a device's mutex, since a wait for a mutex gives the big lock up.

`/proc/usb` and `/sys` take one device's mutex and copy, so they wait for the step of one device and never for a pass. The USB [Readme](../../rach2/sys/usb/Readme.md) describes all of it.

## With interrupts off

The longest stretch with interrupts off in a pass, by a probe in a test build of both kernels, which ran in turn. The time inside the controller's registers is left out: QEMU carries out a transfer inside the write that starts it, up to 10 ms, and a real controller does not.

| | Before | After |
|---|---:|---:|
| **a stick pulled 6 times in use, 5 guests each** | | |
| longest stretch of each guest, ms | 6.4 to 16.6 | 0.7 to 5.9 |
| stretches past 1 ms, each guest | 92 to 250 | 0 to 3 |
| longest step inside the tick, ms | 3.5 to 4.6 | 0 |
| **the same 5 times, with a keyboard and a mouse in use, 3 guests each** | | |
| longest stretch of each guest, ms | 6.0 to 27.7 | 11.3 to 17.1 |
| stretches past 1 ms, each guest | 296 to 315 | 42 to 51 |
| of these, the wait for the big lock before a report | not told apart | 40 to 44 |
| longest look or step inside the tick, ms | 4.9 to 6.4 | 0 to 1.2 |

* **What is left is the wait for the big lock before a report.** `bkl_enter` spins with interrupts off for every caller. It went when the input layer got locks of its own ([input.md](input.md)).
* The other stretches past 1 ms are 0 to 7 in a guest. Some wait for another processor's answer, when a pass asks whether an interrupt is still on its way (`smp_call`). The rest fall each time in another function that does little. They are taken for the host, which was busy and stopped the processor, without proof.
* The look's 1.2 ms are, by reading the code, its reads of the root ports' registers, four times a second, each of which leaves the guest. The probe did not separate them there.

**An idle machine:** 10 passes a second before, none after. The timer's interrupts are the same, 23.2 and 23.9 a second.

## The speed of a stick

Milliseconds, the middle of 3 to 5 times in each guest, the kernels in turn. The emulated stick reads some 180 MB/s.

| | Before | After |
|---|---:|---:|
| 16 MiB read, nothing beside it, 8 guests each | 83, 89, 91, 92, 99, 104, 274, 288 | 88, 91, 92, 93, 113, 182, 190, 284 |
| 16 MiB read beside two programs that hold the big lock, 5 guests each | 1350, 1420, 1428, 1995, 3518 | 347, 394, 439, 567, 580 |
| 8 MiB written and synced beside them | 923, 970, 1032, 1157, 1489 | 819, 819, 899, 937, 1215 |

The slow guests of the first row fall on either kernel, when the host was busy. The writes gain little, since the file system still takes the big lock. The two programs read `/proc/cpuinfo` without end.

## The races

In guests with their disks in memory. "Reclaimed" means that the disk of the pulled stick was let go and the next one had its name.

| Load | Before | After |
|---|---|---|
| a stick written, read, mounted and unmounted, pulled 60 times | 60 reclaimed, in 0.025 s | 60 reclaimed, in 0.116 s |
| two sticks, 20 pulls in turn | 20 | 20 |
| a keyboard and a mouse in use beside 12 pulls | 221 of 221 keys, all motion | 247 of 247 keys, all motion |
| a stick, a keyboard and a mouse behind two hubs, pulled whole 8 times | 8 | 8 |
| a camera pulled 10 times while it streams and is set | found again each time | found again each time |
| the controller without message interrupts (`rach2.msidrop`), 6 pulls | 6, by passes each millisecond | 6, by passes each millisecond |
| the kernel's own shell, 4 pulls | **never reclaimed** | 4, in 0.01 s |
| three suspends, each ended by a USB key | in 0.043 s | in 0.043 s |

* No read gave wrong bytes in any of them, and no unmount was refused.
* After the change alone: on i686 25 pulls and the input, hub, camera, lost interrupts and shell loads; on one processor the input and hub loads, on two the input load and two sticks. All as above.
* **The lock checker's kernel made no report** in eight guests with these loads. It met three device mutexes one inside another behind two hubs. The orders of seven of them together, 114 classes and 310 orders, have no cycle. The checker ran on x86-64 alone.
* **One stick set up** with files made, renamed, removed and synced: 240 writes, 66 flushes and 13,888 sectors before and after, in the same order.

## What a program sees

* A pulled stick's device is still there for 0.1 s and not for 0.03, and reads of it fail. A program that opens and reads it again without a pause fails the more often: up to 14,700 times in 60 pulls, before up to 6,900.
* A camera that goes answers `ENODEV` to a request a moment before `/dev/video0` goes, since the driver is told under the big lock, which may have to be waited for. With the host overloaded that moment lasted long enough for 2,600 tries; otherwise there was one. Linux has the same order: `usb_disconnect` marks the device first (`hub.c:2324`) and calls the driver later.

## Left as it is

* The camera's driver under the big lock: 94-9.11. The input layer has its own locks since, on `later/input-lock` ([input.md](input.md)).
* Keys sent while a pulled hub's keyboard is away are lost, before and after.
* If process 1 ends under the kernel's shell in the moment in which `kusbd` sleeps on a device's mutex, that shell has no USB keyboard. By reading the code: the holders of that mutex copy a record and do not sleep, so it takes a holder stopped in between. No data hangs on it.

## To join it with `later/timers`

Tried on 1ab31e125 without a commit: three files conflict.

* `rach2/kernel.c`: the table `timer_locked_parts` is that branch's without its line for `usb_poll`, which `timer_own_work` calls here. Nothing that only looks is left in the table, so `TICK_ROWS_LOOK` and its use go. The platform's part and the log's flush are then all that the tick does under the big lock.
* `rach2/sys/proc/smp.c`: the rows of `bkl/tick` in the order of `smp.h`, with `usb` after `vblank` and `queue` last.
* `rach2/sys/arch/x86/Readme.md`: the sentence on who keeps a polling interval, with USB "while the kernel's own shell runs".

`later/held-counts`, `later/ext2-names`, `later/ext2-inodes` and `later/names-kept` conflict in the table of locks in `rach2/sys/proc/Readme.md` alone.

## Who should read it

* Who wrote `later/timers`: 923c36f50 and 79fbe6320, for the tick, the look and the thread's sleep.
* Who wrote the lock checker's run and the plan: 0400c3f00 and 79fbe6320, for the order of the locks and what `class_lock` guards.
* Before an installation, a trial boot on the LENOVO with its own hub, mouse and camera, since every controller here was QEMU's.

## The programs

In `usb/`. A directory with `usbload` and the tree's static `busybox` is PROGRAMS.

* `build.sh OUT SOURCE` links [`usbload.c`](usb/usbload.c), process 1 of the guest, with the tree's musl; `CROSS=i686-elf` and `MUSL` make a 32-bit one.
* [`usbguest.py`](usb/usbguest.py) boots one guest, pulls and plugs, and prints the counts. `turns.sh PROGRAMS OUT ROUNDS WHAT [N]` does so on each kernel of `$KERNELS` in turn.
* `locks.sh KERNEL PROGRAMS OUT` runs the eight loads on the lock checker's kernel, in half a minute.
* `probe.py TREE base` or `lock` patches a clean tree of 312cdbf97 or 8d116a65b with the probe, for a build that is never committed; it holds the rate of the test machine's clock. `sites.py LOG DEBUGKERNEL` prints its table by caller.
