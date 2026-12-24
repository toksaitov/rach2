# The small devices of /dev and ACPI without the big lock

Task #6953, groups 11 and 12 of the places that [last-places.md](last-places.md) left. Written on 24 December 2026 and read beside Linux 6.18.67. The code is in `later/lock-out`, f4c9e9441b. Nothing of it is installed, nothing has run on the LENOVO, no suite has run, and no second reader has read it.

* **These devices no longer take the big lock:** `/dev/dsp`, `/dev/dsp1` and `/dev/mixer`, `/dev/rtc0`, `/dev/rfkill`, `/dev/wsim`, `/fb`, the i2c nodes, the watchdog, `/dev/mem`, `/dev/kmsg` and the other logs, and in `/sys` and `/proc` the batteries, the adapter, the radio switches, the clock's alarm and `/proc/acpi/call`. On an installed system none of their opens, reads, writes, ioctls and closes does ([below](#each-device)).
* **`/dev/loop-control` takes it for one attachment or detachment alone.** The rest of the loop devices is #6954's.
* **No last close takes it for inotify any more**, of a device or of a file, but for a directory of `/proc` opened through `/dev/fd`, whose attributes need it. On a desktop, whose `/dev` and root always have a watch, each close that a watch might want took it.
* **In a short use of a desktop the whole system took it 13,561 times, for 2.66 s, and takes it now 82 times, for 11 ms** ([below](#the-counts)). One `hwclock -r` had it for most of a second.
* **Thirteen protections were forced**, each with it and without it, on x86-64, i686 and the lock checker's kernel. With all of them nothing went wrong and the checker reported nothing. Without any one, the program goes wrong on all three.
* **The power off waits for no sleeping lock of ACPI.** The manager asked; [the answer](#the-power-off) was forced too.
* **Five faults were found by the way** that the installed system has too ([below](#faults)). None writes to a disk, and nothing here changes what a disk is sent.

## The counts

[use.sh](small-devices/use.sh) starts an installed desktop in a guest, logs in, plays five sounds while the volume moves, blocks and frees the radios, reads the clock three times and attaches a loop device. [sites.py](last-reads/sites.py) counts each place that takes the lock, and [holds.py](small-devices/holds.py) adds them up. Before is 605e8b6dbd, and now is f4c9e9441b, which has the syncs of #6947 and the first parts of #6944 too; one run of each, side by side:

| | Holds, before | now | Held, before | now |
|---|---:|---:|---:|---:|
| The start, up to the login | 1,300 | 754 | 689 ms | 686 ms |
| The use | 13,561 | 82 | 2,656 ms | 11 ms |
| of it the ioctls of `hwclock -r`, three times | 12,402 | 0 | 2,622 ms | 0 |
| of it PipeWire's thread on `/dev/dsp` | 965 | 0 | 2 ms | 0 |

* **`hwclock -r` asks for the time in a loop** until the second turns, and each question waits for the clock's registers. So its count depends on where in the second it begins; two other runs gave 10,081 and 13,887.
* **The time of the start is not these devices'.** Of the 686 ms, 682 are three syncs of a file of ext2 by the boot itself, before the first program runs, and they are 665 of the 689 on the old kernel.
* **Of the 82, only the loop device's are of a device named here.** Its two ioctls have the lock for 3.5 ms and 6.8 ms. The most, 32, are PipeWire's opens of `/dev/aloadC0` and its like, names that `/dev` does not have.

### Each device

[holds.c](small-devices/holds.c) opens, asks and closes each device 100 times, `/dev/dsp`, `/dev/wsim` and `/fb` 4 times, and counts the thread's holds; x86-64, as the init of a guest, whose root is a KRFFS:

| | Opens, before | now | Reads or ioctls | now | Closes | now |
|---|---:|---:|---:|---:|---:|---:|
| `/dev/dsp` | 4 of 4 | 0 | 100 | 0 | 4 of 4 | 0 |
| `/dev/mixer`, `/dev/rtc0`, `/dev/mem`, `/dev/loop-control` | 100 | 0 | 100 | 0 | 0 | 0 |
| `/dev/rfkill` | 100 | 0 | 100 | 0 | 100 | 0 |
| `/dev/wsim` | 4 of 4 | 0 | 100 | 0 | 7 in 4 | 0 |
| `/dev/kmsg` | 100 | 0 | 0 | 0 | 0 | 0 |
| `/fb` | 4 of 4 | 4 of 4 | 100 | 0 | 4 of 4 | 0 |
| any device of `/dev`, `/dev/null` too, while an inotify watch is on `/dev` | 100 | 100 | as above | as above | 100 | 0 |

* **The opens that are left are for the KRFFS root of that guest.** A walk that may sleep has the lock while a KRFFS is mounted (`mounts_big`), and #6945 takes that out. On the installed desktop, which mounts none and whose udev watches `/dev`, the same program counts 0 in every column, on the plain and on the lock checker's kernel. `/fb` answers EINVAL there and was not counted; by the code its open takes the lock for a KRFFS alone.
* i686 and the checker's kernel give the same numbers.
* The watchdog and the i2c nodes are not in the table, since a guest has neither.

## The locks

| Data | Lock | Linux 6.18 |
|---|---|---|
| the radio switches: their coming and going, and a change of a soft block with the owner's answer | `rfkill_mutex`; `rfkill_lock`, a spinlock, over the states and the opens' queues | `rfkill_global_mutex` (net/rfkill/core.c:107), `rfkill->lock` |
| the table of the software radios | `wsim_table_lock`, a spinlock | `hwsim_radio_lock` (mac80211_hwsim.c:643) |
| the clock's alarm: each set, switch and reading, whole | `rtc_ops_lock`, a mutex | `rtc->ops_lock` (drivers/rtc/interface.c) |
| the numbers of the i2c adapters | `core_lock`, a mutex | `core_lock` (i2c-core-base.c:63) |
| the watchdog | its spinlock, as before | `wd_data->lock` |
| the owners of `/fb` and its mode | `fb_lock`, a mutex; what a read, a write or a poll looks at changes under the console's lock too | `fb_info->lock` (`lock_fb_info`) |
| the pixels of a picture | the console's lock, ten lines at a time, with a look at the owner before each ten | none: a program maps them |
| an open of `/dev/dsp` | a mutex of the open, which each wait gives back; its spinlock is the card's service's | `runtime->oss.params_lock` (pcm_oss.c) |
| the channels that share a card | `vchan_mutex`; the mix's spinlock | none: the mix is Rach2's |
| the mixer | `mixer_lock`, a mutex; a caller's memory is read and written outside it | `reg_mutex` (mixer_oss.c) |
| the Sound Blaster's registers, DMA and state | `sb16_lock`, a spinlock, in its interrupt too | `chip->reg_lock` (sb16_main.c) |
| the HDA card's streams | the stream mutex, as before | `chip->open_mutex`, `bus->reg_lock` |
| a battery's figures | a spinlock, as before, with a number for each reading | `battery->update_lock`, a mutex over the reading |

* **While the HDA card's thread does not run**, the service runs in the timer or the interrupt. That is so when the boot could not make the thread, and once a shutdown has turned the scheduler off. This card had an operation take the big lock before the stream mutex then; since f701f193d0, of #6944, the service takes the stream mutex by a try and leaves an operation under way alone.
* **The embedded controller and the IdeaPad's command register** let the big lock go around each wait. No caller holds it any more but the debug shell at a power off, whose wait passes it on, so `osl_poll_begin` and `osl_poll_end` are gone.
* The order of all locks is in [the processes' Readme](../../rach2/sys/proc/Readme.md#locking).

## Faults

In the installed system too, all repaired on `later/lock-out`. The first was forced; the others are by the code, and were forced only without the new lock or not at all, as the table of the races says.

1. **A drain of `/dev/dsp` could end before the last block had played.** It read the count of queued bytes, and then the place of the last byte, with the card's service free to move both between.
2. **A plug of the adapter could send no event.** A program that read `online` at that moment kept the new state, and the driver then found nothing changed.
3. **An older reading of a battery could take the place of a newer one**, since a method lets other threads run while it waits for the embedded controller.
4. **Of two writes to the IdeaPad's radio switch, the switch could end as one asked and the radio as the other**, for the same reason.
5. **A picture of `/fb` could be drawn on the screen of a DRM master** that had just taken it, since such a master takes the console's lock alone.

Of the change alone, found before they could show: a phy's switch was open to writes before its work could be queued, and a sound call beside a shutdown could meet the card's service.

## The races

[devrace.c](small-devices/devrace.c) is the init of a guest. A kernel of dd54b7c781 made with [devoff.py](small-devices/devoff.py) leaves out one protection by a word on its line, `off=BITS`, and holds the windows open. `off=1024` holds them open and leaves nothing out: 0 wrong. [races.sh](small-devices/races.sh) runs them all.

| Left out | What happens, on x86-64, i686 and the checker's kernel |
|---|---|
| `rfkill_mutex` | an interface that comes up although its switch blocks it, or does not come up: 2, 3 and 3 times in 440 |
| `wsim_table_lock` | one radio for two opens: 112, 72 and 313 |
| `rtc_ops_lock` | the time of one alarm, switched as the other: 3 to 12 million readings |
| the exchange of the refused frames | two frames refused for one: 19, 19 and 166 |
| `fb_lock` | the keyboard left in the mode of an owner that has gone: 2 or 3 of 4 |
| the look at the owner before each ten lines | a picture on another owner's screen, in every run |
| the mutex of an open of `/dev/dsp` | a period of 128 bytes where 512 or 4,096 is due: 103, 146 and 146 |
| `vchan_mutex` | EBUSY for an open that may share the card: 532, 499 and 520 |
| the one hold of a drain | an end too soon, by 2,519 bytes at most in the lines logged: 27, 23 and 26 |
| `mixer_lock` | the level of another caller told: 1,554, 1,742 and 1,453 |
| `sb16_lock` in the interrupt | a block filled for a stream that has closed: once in most runs of 57 closes |
| the big lock of an HDA operation at a shutdown | a service in the middle of an operation, in every run |
| the number of a battery's reading | a figure older than the one before it: 110 and 125 of 1,760 on x86-64 and the checker's kernel, 4 of 440 on i686 |

The battery is [battery.asl](small-devices/battery.asl), whose charge is the count of its readings. The kernel logs six lines at most of what it finds itself, for the pictures, the Sound Blaster and the HDA card.

**The close of a watched device** has inotify's own lock, `watch_lock`, which is older than this card. [closes.c](small-devices/closes.c) has three threads open and close a watched device each, 20,000 times, while a fourth adds and removes a watch on `/dev`. Every open and every close was read once on x86-64, i686 and the checker's kernel. With that lock left out of `inotify_file`, 28,725 of the 120,000 events were lost on x86-64, 55,173 on i686 and 48 on the checker's kernel. The probe [inotifyloadmusl.c](../../tests/musl/inotifyloadmusl.c), which checks the same for files on tmpfs and ext2, passed on all three.

**Not forced:**

* `core_lock` of the i2c adapters, since only i915 adds one, which a guest lacks;
* the position and the plug of an HDMI output, for the same reason;
* the queue of a phy's switch before its registration ends, and the event of an adapter, whose repairs hold no lock;
* the free number that `/dev/loop-control` gives, which a caller must be ready to lose to another in any case.

## The power off

`power_stop` stops the other processors, perhaps in the middle of a firmware method, and then writes the sleep state through ACPICA.

* **That path takes two locks of ACPICA**, `AcpiGbl_HardwareLock` and `AcpiGbl_GpeLock`, both spinlocks held with interrupts off for a few accesses to registers, and `maps_lock`, another, for a register in memory. A processor takes the stop with interrupts on, and so holds none of them.
* **It runs no method**, so it asks for neither the interpreter nor the namespace, whose locks sleep. `\_PTS(5)` ran earlier, while every processor did.
* **Forced:** three processors stay in a method of 2 ms ([firmware.asl](small-devices/firmware.asl)) while the fourth powers the machine off. All of 10 guests powered off, and in 7 a stopped processor held the interpreter. `off=16384` has the power off ask for the interpreter after the stop: all 12 guests in which it was held hung, and the 3 in which it was free did not.
* **One older gap stays**, in `proc/smp.c`: a processor that waits in the queue of a spinlock takes the stop there and leaves its place in the queue, for which a later taker of that lock waits for good. For these two locks it takes two other processors at one of them at that very moment, after every GPE is off and ACPICA's thread has run dry. It has not been forced. Linux's processors stop there only by the NMI, after a second.

## What is left

* `loop_command` in `block/loop.c`, for one attachment or detachment: #6954, with the nodes of disks.
* The opens on a machine with a KRFFS mounted: #6945.
* An open in `/dev` of a name it does not have, such as ALSA's `/dev/aloadC0`, takes the lock before it finds nothing, since `devfs_opens_unlocked` answers for the devices it finds alone. The question goes once every device's open is marked.
* The gap above, for whoever takes `proc/smp.c` next.
