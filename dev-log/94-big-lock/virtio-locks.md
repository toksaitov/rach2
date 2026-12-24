# The virtio console, the virtio disks and the last file tables without the big lock

Task #6955, the places that loop a's table on #6944 found on no card of [plan.md](plan.md). Written on 24 December 2026 and read beside Linux 6.18. The code is in `later/lock-out` up to 5065ddb4da. Nothing of it is installed, nothing has run on the LENOVO, no suite has run, and no second reader has read it.

* **The virtio console and the virtio disks have locks of their own,** and with them every virtio device's interrupts, probe and removal run without the big lock.
* **A virtio disk that was held at its removal gives its number back,** within 100 ms of its last holder's end. The step that did it ran at the entry of a call that takes the big lock, and since #6947 there was no such call.
* **A call on a file of debugfs takes no big lock,** nor do the two of runtime power in `/sys`. In a guest with a virtio GPU and the fake i915, 41 pairs of a file and a call take it in place of 671.
* **A power off takes the big lock nowhere.** The ports of a virtio console were the last thing there that needed it.
* **22 protections were forced,** each left out and each in place, on x86-64, i686 and the lock checker's kernel. With all of them nothing went wrong and the checker reported nothing. [The table](#the-races) says what each one prevents, and what was not forced.
* **What is written to a disk, and in which order, has not changed.** No request of a virtio disk takes a new lock.

## The locks

| Data | Lock | Linux 6.18 |
|---|---|---|
| the consoles' list, what each port is, its names, nodes, terminal and hvc number | `vcon_mutex` | `ports_lock` of the device, `pdrvdata_lock`, `hvc_structs_mutex` |
| a port's guest end and the message that tells it | the device's `ctl_mutex` | `c_ovq_lock` |
| whether a port is there and what its ends are | the console's lock and `vcon_tx_lock`, both to write, either to read | `inbuf_lock` and `outvq_lock` of the port |
| a reap of a receive queue | `vcon_irq_lock` | `inbuf_lock` |
| whose record each of the eight virtio disks is, over a bind, a removal and their work | `vblk_mutex` | the device's lock, and `flush_work` of the disk's configuration work |
| a fair server's runtime and period | `server_mutex` | the run queue's lock |
| the text of `bkl/profile` and its zeroing | `profile_mutex` | none; Linux has no such file |
| the sleep of the lockup test | one claim, exchanged | none; its test is a module |
| the text of an EDID override | the mode lock | `edid_override_mutex` of the connector |
| i915's reads of the chip in debugfs | the GEM lock | a wake reference of the device; its files go before the device does |
| the offset of an open whose object seeks by itself | the description's lock | `f_pos_lock` |

* **An open, a close and a transfer of a port never take `vcon_mutex`.** A removal holds it while it waits for the opens under way, so an open that wanted it would stop both. Loop a had seen this before the work began.
* **A transfer looks at its port in the hold in which it uses the queue.** The removal marks the port gone under the same lock before it resets the device and frees the queue.
* **The texts of `bkl/calls`, `bkl/long` and `bkl/trace` take the big lock themselves,** since it is what they measure. They go with it (#6944).
* **The shutdown keeps both mutexes.** `virtio_blk_park` and `virtio_console_park` wait for a bind, a removal or the work under way while the scheduler still runs, and no later one begins. In the debug shell, where the scheduler is off, they only try, since a thread stopped inside would never let go.

## The disks' work

`vblk_work` is a work of the kernel's shared queue. A removal that finds the disk held queues it for 100 ms later, and it queues itself again until nothing holds the disk. `usb-storage` looks at a pulled stick as often.

It counts the holders in one order: the opens and claims (`disk_holds`, #6954), the mounts, the buffer cache's blocks and the views' requests, the device's requests. Nothing opens or claims a disk that was withdrawn, a claim ends only after its mount has its record, and a request is made for one of the holders before it. So a holder that lets go during the look is still seen in what it began.

## What the calls take

[kinds.c](last-reads/kinds.c) makes each call on each file of a guest and prints those that took the lock:

| | Files | Calls with a hold |
|---|---:|---:|
| fcd68afc9e, before | 1,291 | 671 |
| 5065ddb4da | 1,409 | 41 |

The second run has more files, since that guest also had the virtio GPU and the fake i915. Of the 41, 17 are of `/dev/cpu/N/msr` and 4 of debugfs's `mem_lock`. Most of the rest are one call each of files whose other calls take none.

An unbind of a console under a steady load takes 11.8 ms in place of 13.2, and a bind 22 ms as before. Beside two threads that do nothing but flush the console's input, an unbind takes 8 to 9 ms in place of 6, and the longest seen took 76 in place of 16, since a flush now holds the console's lock while it looks for the port.

## Faults

1. **A removed virtio disk kept its number for good** when something held it at the removal, above. d3d4fa1c73.
2. **A read of a console's port gave the end of the file ahead of the last bytes.** With one vector for all queues the handler comes to the control queue first and learns that the host closed its end before it has the bytes the host wrote. Now the port's queue is reaped before the end is recorded, as Linux's `port_has_data` looks in the queue. addf319464.
3. **A read under way undid a seek** through the same description, when the object seeks by itself: the read stored its own offset last. The seek now holds the description, as a read does. 418c8315f9.
4. **`_llseek` had a copy of that code,** which a 32-bit program's seek uses, so two seeks at once lost a step there after the repair of `lseek`. Both now go one way. 8ac68464f0.
5. **Mine:** the boot's wait for a console's ports had interrupts off while it took the new mutexes. eb49b65a97.

## The races

Each row was seen to go wrong on all three kernels with its protection left out, but where it says otherwise. `off` is the bit that leaves it out.

| `off` | Protection of the console | What goes wrong without it |
|---:|---|---|
| 1 | a transfer looks at its port in the hold in which it uses the queue | the guest stands still |
| 2 | a read looks at the port's life again | bytes of the port that has gone, in a read of the next |
| 4 | a read looks at the bytes and the host's end at once | the end of the file, and bytes after it |
| 8 | the mutex of the control queue | an open gets no answer, since the host heard of it before the last close |
| 16 | a close drops what came before the next open | the next open reads it, or gets no answer |
| 32 | an open looks and claims in one hold | two opens of one port |
| 64 | the last close and the device's removal in one hold | a panic |
| 128 | a flush holds the port it empties | a panic, seldom on x86-64 |
| 512 | the thread's hold on `vcon_mutex` | a panic |
| 2048 | the shutdown's hold on it | a panic in the power off; not seen on i686 in six runs |
| 4096 | the queue is reaped before the host's end is recorded | the end of the file ahead of its last bytes |

| `off` | Protection of the files | What goes wrong without it |
|---:|---|---|
| 1 | the mode lock over an EDID override's text | the text is that of freed memory |
| 2 | the mutex over a fair server's pair | a runtime and a period set at once: one is lost |
| 4 | the claim of the lockup test | two to four sleeps at once |
| 8 | the description held for a seek | a seek or a step is lost |
| 16 | the mutex over `bkl/profile` | the count of samples does not match the rows |
| 32 | the big lock over `bkl/trace` | a page fault in the kernel, and a panic |
| 64 | the GEM lock over i915's reads | a freed status page in the text |
| 128 | the GEM lock over first light | the second run ends with EIO |

| `off` | Protection of the disks | What goes wrong without it |
|---:|---|---|
| 1 | the work for a held disk | its number does not come back; the old kernel does the same |
| 2 | the mutex over the work | the work lets go of a disk that a bind has just taken: the new disk is gone |
| 4 | the shutdown's hold on the mutex | the disk of a bind under way is never reset, and still has the rings of a kernel that has stopped |

With nothing left out: 0 wrong in 150 to 200 rounds of each family on each kernel, and 0 wrong with the same windows held open (`off=1024`). The disks were read all the while, one on MSI-X and one on an INTx line, beside their own unbinds.

Not forced:

* **The console:** the exchange of `vcon_work` and `resize_due`, which keeps a change that comes while the thread looks.
* **The files:** `bkl/calls` and `bkl/long`, which have the shape of `bkl/trace`; the order of `reset` and `reset_set`; the open of `i915_forcewake_user`; the read of PCH_RAWCLK; the reset of an underrun.
* **The disks:** the order in which the holders are counted. A request to a device that has gone is answered at once, so no window was found.
* **A capacity that a handler cannot read** goes to the disks' work. No transport of today needs it, and only the host test takes that way.

The heap grows by some 8 kB with each unbind and bind. The old kernel's does too.

## To run it again

In a built tree, with W a directory in memory:

```
sh dev-log/94-big-lock/last-reads/build.sh TREE new
sh dev-log/94-big-lock/virtio-locks/console.sh new 64 32 dep
sh dev-log/94-big-lock/virtio-locks/tables.sh new 64 32 dep
sh dev-log/94-big-lock/virtio-locks/disks.sh new 64 32 dep
```

For the protections, in a tree with no edits, with `consoleoff.py`, `tableoff.py` or `diskoff.py` in place of OFF and the script that goes with it:

```
sh dev-log/94-big-lock/last-reads/build.sh TREE off "$PWD/dev-log/94-big-lock/virtio-locks/OFF.py"
BITS="1:held 2:rebind 4:none 8:none 1024" sh dev-log/94-big-lock/virtio-locks/disks.sh off 64
```

A bit may name the one family to run. `none` runs none and leaves the power off, whose last line counts the disks that were up and those that were reset. `DEVICES` of [guest.sh](last-reads/guest.sh) may now name the guest's files by `@O@`, which the sockets of the console's ports need.

## What is left

* **`/dev/cpu/N/msr`:** its reads and writes take the big lock, since its table has `FILE_OPS_UNLOCKED` alone. It is on no card, and I have told loop a.
* **A start on the LENOVO,** which has no virtio device but reads i915's files from the real chip.
