# The kernel's threads, timers and interrupts without the big lock

Task #6932, steps 94-8.2, 8.4 and 8.5 of [plan.md](plan.md), written on 24 December 2026 and read beside Linux 6.18.67. The code is on `later/kernel-threads`, 3a43d169e3, over the sixteenth system by way of `later/memory-files`, a7e28d260d. It is joined with the seventeenth, and that with the lists for each processor ([below](#the-two-joins)). Nothing of it is installed.

* **An idle minute of the desktop in a guest counts no hold of the kernel's own but those of QEMU's graphics card.** It counted 1,367 with those, for 36 ms.
* **A kernel thread begins without the big lock.** One whose work still needs it takes it first.
* **The tick takes it only for log records** that were kept for a holder of the lock. A start of Java took it 388 times in the tick for 16.3 ms, and takes it 0 times now.
* **A graphics buffer is closed without it** on the Intel driver, which the manager's figures of the LENOVO asked for.
* **Sixteen races were forced**, on x86-64, i686 and the lock checker's kernel. Without its protection each goes wrong; with it none does.
* **The disk sees the same requests in the same order**, flushes among them.
* **Some of it can only be tried on the LENOVO**: the embedded controller, the batteries, the touchpad, the TrackPoint and the real graphics chip ([below](#what-only-the-lenovo-can-show)).

## The count

[idle.sh](kernel-threads/idle.sh) lets the desktop stand at its login window for 60 s and reads `bkl/calls` and `bkl/tick`. Four processors, one run each.

| Holds in an idle minute | Before | Now |
|---|---:|---:|
| the tick | 88, 16.3 ms | 0 |
| `writeback` | 575, 5.6 ms | 0 |
| `kueventd` and the other threads | 699, 13.3 ms | 0 |
| the virtio devices' shared line | 5, 0.5 ms | 0 |
| `virtio_gpu`, QEMU's graphics card | among the 699 | 31, 0.6 ms |
| the ends of programs, at `vector 0` | 2 | 4, 0.04 ms |

* **The counter was wrong first.** A hold that ends at a switch was charged to the thread switched to, so the holds of a thread that went to sleep were the idle task's. c252d32dd8 charges the thread that took it. Before that nobody could see which thread it was: `kueventd` made 10 passes a second.
* **`vector 0` is `exit`.** [sites.py](kernel-threads/sites.py) names the place of each hold. The 4 are the ends of the `sleep` and the `cat` that measure. A thread that ends is in no call any more, so the counter has no name for it.

Other loads, one run each:

| Load | Before | Now |
|---|---|---|
| 40 scopes of systemd, 20 ended by `memory.max` ([scopes.sh](kernel-threads/scopes.sh)) | `cgroup_destroy` 43 holds, 5.5 ms; `memcg_notify` 18, 0.2 ms | 0 |
| swap under pressure, 20 s ([press.sh](kernel-threads/press.sh)) | `writeback` 248,228 holds, 688 ms; `swapwrite` 4,438, 582 ms; `kswapd0` 446,566, 7.8 s | 0; 0; `kswapd0` 517,081, 9.1 s |
| the graphics probes with their resets ([gpu.sh](kernel-threads/gpu.sh)) | `ki915` 59 holds, 423 ms | 0 |
| 240 moves of a PS/2 mouse and 6 hot plugs ([acpi.sh](kernel-threads/acpi.sh)) | the mouse 968 holds, 51 ms, and 174 ms of waiting; `kacpid` 21 | the mouse 0; `kacpid` 12 |
| a start of `javac` and Java ([start.sh](kernel-threads/start.sh)) | the tick 388 holds, 16.3 ms | 0 |
| closes of graphics buffers, 9 s ([buffers.c](kernel-threads/buffers.c)) | 6,511,173 holds, 4.1 s, and 7.4 s of waiting | 0 |

`kswapd0` holds the lock inside reclaim, which is step 94-9.7. The reader of the mouse got all 720 events on both kernels.

## What each lock guards

| What | Linux | Ours |
|---|---|---|
| the groups' samples of pressure | `avgs_lock` (`kernel/sched/psi.c:588`) | `psi_groups` |
| the rule that ends a program in a long stall | `oom_lock` (`mm/oom_kill.c:68`) | `mem_rules` |
| devices that come, change and go, for `/sys` and udev | each driver sends its event (`device_add`) | each table kicks `kueventd` (`sysfs_dev_kick`), which then makes its pass under the big lock |
| a mount and a file's pages while the flusher is there | `s_umount`, tried (`super_trylock_shared`), and the inode's count | a visit of the mount and a count of the pages' record, each taken in a read section of RCU |
| the file behind a loop device | its own locks | the same, for a type that writes without the big lock |
| the virtio devices on one interrupt line | `free_irq` waits for the handler (`kernel/irq/manage.c:1906`) | `vp_line_wait` |
| the IOMMU's fault records, VFIO's messages | `register_lock`; `free_irq` | the same lock; `isr_vector_sync` |
| the PS/2 mouse's port, for the touchpads and the TrackPoint too | `serio->lock` (`drivers/input/serio/serio.c:964`) | `serio_lock` |
| the windows of memory ACPI maps | `acpi_ioremap_lock` (`drivers/acpi/osl.c:89`) | `acpi_maps_lock` |
| whether the embedded controller's queries are queued | `ec->lock` over `event_state` (`drivers/acpi/ec.c:456`) | `ec_event_lock` |
| the batteries' figures | `battery->lock` (`drivers/acpi/battery.c:561`) | `psy_figures_lock` |
| the watchdog's registers and countdown | `wd_data->lock`, `io_lock` | `watchdog_lock` |
| a wait of an ATA drive | the port's lock | the channel's lock, in the tick |
| the swap writer's progress | the area's lock | `swap_lock` |
| kswapd's failures in a row | an atomic (`mm/vmscan.c:7168`) | one atomic step |
| a memory group told of its events | a reference that fails once the group is gone (`css_tryget`) | the same, `cgroup_get_live` |
| the mounts of cgroup2 while a group's files change | `kernfs_notify_workfn` (`fs/kernfs/file.c:912`), under RCU | `vfs_type_visit`, under RCU |
| the devices the graphics thread walks | a work for each engine, ended by `cancel_work_sync` | `submit_lock` over the list; `i915_requests_leave` waits |
| submissions while a ring is reset | `reset_prepare` stops the engine's tasklet | `i915_submit_hold` |
| a graphics buffer's handle | `table_lock` | the table's lock, as before |

The orders are in the [Readme of the processes](../../rach2/sys/proc/Readme.md). The lock checker's kernel ran the loads above, with no report.

**The watchdog still catches a deadlock with the big lock.** Its feed needed the lock, so a processor that kept it for good also stopped the feed, and the chipset reset the machine. Now the feed needs none, so it looks: once one hold has lasted half the timeout, it is left out.

**The graphics thread only tries the driver's lock.** An unbind waits for the thread with that lock held. The first form of the change waited for it in the thread, so the two waited for each other for ever; 2e41989300 repairs it.

**The order of the writes stays.** [writes.sh](kernel-threads/writes.sh) runs one program of writes, syncs and pauses, and [requests.py](kernel-threads/requests.py) reads what QEMU logged for the disk. On the old and the new kernel, x86-64 and i686, twice each, it was the same: 513 writes and 150 flushes in one order, with 3,840 of 10,144 kB written by the kernel's threads, and `e2fsck` found nothing. In the swap writer only the counts and the lock around them changed.

## The races, forced once

[hold.py](kernel-threads/hold.py) puts a wait into the window and a bit that leaves the protection out, and [races.c](kernel-threads/races.c) drives both sides, each row once without and once with. A row counts only when the wait was seen from its start to its end.

| Race | Without the protection | With it |
|---|---|---|
| a memory group told of its events as it goes | the teller takes a group that is gone | it passes it over |
| a group's pressure freed in a sample | freed under the sampler | freed after it |
| a mount written as it is unmounted | its record freed under the flusher | freed after |
| a file's pages and the end of their mount | their record freed under the flusher | freed after |
| the watchdog opened as the kernel feeds it | fed for the kernel, though a program has it | fed before the open |
| a mouse's byte as a command begins | the byte goes into the command's answer | it is taken first |
| a batch let go in a reset | given to the stopped ring | given after the reset, and it runs |
| the graphics card unbound while its thread is there | the card gone under the thread | gone after |
| ACPI's queue looked at as a work begins | called idle with a work in hand | idle once the work ended |
| a semaphore of ACPI deleted beside its signal | deleted before the wake | deleted after it |
| two maps of one page for ACPI | two windows for one page | one |
| a virtio device that leaves the shared line | gone under the handler | gone after it |
| the swap writer's progress beside reclaim's | a count lost | none lost |
| kswapd's failures and their clear | the clear lost | the clear stands |
| one handle of a buffer closed twice at once | both closes take it | one does, the other finds none |
| a buffer looked up as its handle closes | freed before it was counted | counted first |

x86-64, i686 and the lock checker's kernel gave the same 32 rows.

**The rows are only as good as their holds.** The runs on the join showed four faults of the programs, now repaired: a row could take the hold of the row before it for its own; a new buffer at an old address counted as the old one; the row of kswapd could be met with no failure to clear; and a rival could sit on the processor that held, and wait for that alone. A row that is not met now says so.

**Kicks that were forgotten** would leave a device without its event. [unkicked.py](kernel-threads/unkicked.py) makes a kernel that also passes ten times a second and logs what it finds that no kick told of; [devices.sh](kernel-threads/devices.sh) makes, changes and removes a loop device, partitions, a disk, a stick, a network card, interfaces, a namespace, a radio and its switch. With the kicks nothing was logged, without them each kind was.

## Faults found

* **`linkat` with `AT_EMPTY_PATH` could link a file that nobody had checked** (`later/memory-files`, a7e28d260d, in the sixteenth). It looked the descriptor up twice, and a `dup2` between the two exchanged the file. [linkfd.c](memory-files/linkfd.c) named the other file in 26,736 of 1,086,629 calls, and in none with the repair.
* **A reset could lose a waiter's batch.** Nothing kept a submission of a thread on another processor out of a ring that was being reset, with the big lock or without. Read in the old code, and forced in the new.
* **The clear of kswapd's failures could be lost**, so that kswapd gave up while direct reclaim made progress.
* **io_uring's thread ran with interrupts off** from its start to its first sleep.

## What still takes the lock

| What | Why |
|---|---|
| `kswapd0` in reclaim, `heap_balance`, the end of a program in a stall | the caches and drivers it asks, 94-9.7 |
| the console: `kconsoled`, `kdrmcon`, its timers, the first serial port, the PS/2 keyboard's commands | 94-9.10 left it; none ran in the guest's idle minute, and on the LENOVO the card allows it |
| `virtio_gpu` | the driver's queues are under it; no real machine has it |
| `kueventd`'s pass, `kacpid` for a card that comes or goes | the PCI list and `/sys`; only when a device changes |
| `kmmput` for the files of a space, `writeback` for KRFFS | `later/mounts` has the first; 94-9.9 |
| `kpsmoused` | only after a mouse is lost or found |
| the camera, VFIO's threads and its INTx line, USB disks, virtiofs, the shared memory of virtio, `vkms`, the SB16, netconsole's start, io_uring's workers | none runs on an idle LENOVO |

**The embedded controller still waits by looks**, not by its interrupt: a new way to speak to the hardware is not part of the task.

## What only the LENOVO can show

Compiled and read, but run nowhere: the embedded controller's keys and events, the batteries, the special keys, the touchpad and the TrackPoint through the new lock, and the thread `ki915` on the real chip. A trial start shows them:

* After an idle minute, `/sys/kernel/debug/bkl/calls` should have no `kthread` line but the console's, and no vector but 0 with holds. In `bkl/tick` the column `held` should be 0 but for `console`, `input` and `klog`.
* The keyboard, the touchpad and the stick work, also after a suspend; the battery's figures change when the plug is pulled; the brightness keys answer.
* `dmesg` has no line of a lost mouse, a hang of the graphics or an ACPI error that the sixteenth does not have.

## The checks

* Both kernels and the lock checker's link at 3a43d169e3 and on both joins.
* The 32 rows, on three kernels. The three graphics probes, one beside the other too, on three kernels before the change of a buffer's close and on x86-64 and the lock checker's after it.
* [buffers.c](kernel-threads/buffers.c), 4 to 7 million closes on each of three kernels: no wrong mark, and the kernel's heap the same after the second pass and the sixth.
* The host tests: of 428, 414 link, on this branch and on the join with the seventeenth; the other 14 need sources of other projects that the worktree lacks, or the runner's own way to build them. Only `bkltimer`, which has a new row, was run, and passes.
* **Not run:** the suites, a start of Steam, the LENOVO.

## The two joins

**With the seventeenth system:** ae303ccfdb on `later/kernel-threads-seventeenth`, over 9a5f39c047. `later/eighteenth` has it since 7ce3cfd6c6, over the seventeenth's last head. Eleven files met. What was decided by hand:

* **The passes over the pages of mapped files.** The seventeenth has `sync` wait for an unmount that decides or writes, and counted on the big lock for the mount's record until then. Here each mount is entered by its `vfs_enter_sync` in a read section of RCU, so neither `sync`'s pass nor the flusher's needs the lock. The flusher still waits for no unmount and looks again at its next turn.
* **The batteries' files.** Both had taken them out of the lock. They read a copy made under `psy_figures_lock`.
* **The visit of a type's mounts** stays this branch's: the flusher's way in, a visit counted inside a read section.
* **22 host tests of the display did not link** on the seventeenth, which had no stand-in for the clock there. The eighteenth has the repair of task #6936.

**With the lists for each processor:** 028356a24b on `later/kernel-threads-page-lists`, the eighteenth at e3e274d5bf with `later/page-lists` at 2d881bc7bb. **No system may take it before `fork` is as quick again there** (#6936); a repair on `later/page-lists` then merges into this branch. By hand:

* `batch_main` in `rcu.c` began with `bkl_exit()`, which stops the boot now that a thread begins without the lock. The line is gone.
* The two calls that give the lists back before a victim is chosen stand just before `rules_lock` is taken. In `direct_reclaim` the progress is judged under that lock, so the lists are given back unless the reclaim made progress by any reading.

| On the kernels of | the seventeenth | the lists |
|---|---|---|
| an idle minute, x86-64 and the lock checker's | `virtio_gpu` 24 and 22 holds, `vector 0` 2 | 23 and 25, and 2 |
| the 32 rows of the races, three kernels | three runs, all as they should be | one run, the same |
| closes of buffers, three kernels | no wrong mark, no hold | the same |
| the order of the disk's requests, two runs each of x86-64 and i686 | the same digest as before | the same |
| the start of Java | the tick 0 holds | 0, on the lock checker's kernel too |
| scopes, swap under pressure, on the lock checker's | no group left, no program ended for memory | the same |
| devices with [unkicked.py](kernel-threads/unkicked.py), x86-64 | no change without a kick | not run |
| the lists' own loads, three kernels | | `short` chooses a victim with 0 frames on the lists; `turns` has no wrong page in 30,000 turns, nor in 10,000 with too little memory; the six races go as [page-lists.md](page-lists.md) has them |

The lock checker reported nothing in any of them.

## Running the programs

`W` is a scratch directory, `TREE` the checkout with the built disk of the desktop check, `TREE_BUILT` one with the built musl.

```
sh build.sh TREE last                 # three kernels into $W/k
sh build.sh TREE sites $PWD/sites.py  # a kernel that names the place of each hold
sh idle.sh $W/k/last64 idle
sh races.sh TREE                      # ROWS=ab runs those rows alone
PROG=buffers TAG=last sh races.sh
sh writes.sh old last                 # the order of the disk's requests
python3 -I where.py $W/k/sites64.debug $W/i/idle/tick
```

`build.sh` with a change refuses a tree with edits and puts it back at the end.
