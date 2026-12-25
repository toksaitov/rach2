# Guests that did not end on the testing host

Task #6923. Written on 24 and 25 December 2026. On 23 December a guest did not end at 19:20 (`writes.md`) and another at 21:47 (`eighth.md`). Times are UTC+6.

* **QEMU loses a wake-up of its own main loop.** Since version 10.2 that loop waits on io_uring, and a processor's thread can take the wake-up away from it. The loop then sleeps over every later request of the guest: a disk's, or the power off. This is shown by trace, forced, and repaired in a QEMU built for it.
* **The guest itself needs no fault for it.** A small guest with no system in it stops the same way, in 3 runs of 3 on the host's own QEMU.
* **It fits the two guests that stopped since and whose logs were kept.** Loop m3's, on 24 December at 00:32, ended as its monitor was opened. One of loop v's, on 25 December at 06:15 (#7011), was ended after 50 s and is known by its log alone. Both had finished their work, and both logs end with `poweroff: the platform did not power off yet; asking again every 10 s`, as that of a Rach2 guest forced into the lost wake-up does.
* **It is the likely cause of the two of 23 December, not a shown one.** They ran on that QEMU with virtio disks, but nothing of them was kept.
* **On our side nothing was found,** by reading and by one forced run.
* **The repair is to refuse io_uring to QEMU.** Every guest that `etude` starts had that since 16 December ([the upstream entry](../92-apps/upstream.md#qemus-main-loop-on-io_uring-loses-its-wake-up-when-a-processor-thread-polls)); the ones that stopped were started by hand, without it. Now the checks and the scripts in use start theirs by `tests/system/guest_limit.py`, which refuses it and reads a guest that stops.

## Where the wake-up is lost

1. A guest stops a virtio disk. Its processor's thread, with QEMU's lock, waits in `aio_poll` on the main loop's own ring, once for each queue (`virtio_blk_stop_ioeventfd`).
2. That thread has just woken the main loop by a write to its eventfd. The completion of the poll on that eventfd is in the ring.
3. The thread takes the completion before the main loop, already awake, looks. `process_cqe_aio_handler` prepares a new poll, which only a later submission would give to the kernel.
4. The main loop finds the ring empty and goes back to `ppoll`. It submits nothing until it wakes, and it can wake only by what is submitted.

From then on each request adds one to an eventfd that no poll watches. Linux's part is right: every wake arrives, and `ppoll` returns for it. Any event on the loop's other ring ends the sleep: a timer of QEMU's, or somebody who opens the monitor. This is why loop m3's guest ended under the question.

QEMU's own clock chip has a timer in a guest's first second or so, which hides the loss there. A guest without MSI-X is woken by another write at the same place. Rach2 and Linux both use MSI-X.

## Measured

The guest starts a virtio disk, reads a sector, stops the disk and reads a sector of an IDE disk, again and again ([bare-guest.c](power-off-stop/bare-guest.c)). An answer later than 100 ms is a stop. "Woken" means that the trace wakes the loop after each stop, so that the count goes on. The host has ten processors, at a load of 6 to 12, and QEMU 10.2.1 unless the row says otherwise.

| QEMU | Queues | Stops |
|---|---:|---|
| the host's, no trace | 1 | stands for good after 215, 349 and 225 restarts |
| the host's, woken | 1 | 24 in 1,200 |
| the host's, woken | 4 | 6 in 20,000 |
| the host's, window held open | 1 | 98 in 100 |
| the host's, window held open | 4 | 0 in 600 |
| the host's, io_uring refused | 1 | 0 in 3,000 |
| built as released, window held open | 1 | 149 in 150 |
| built with the repair, window held open | 1 | 0 in 150 |
| built as released, woken | 1 | 40 in 2,500 |
| built with the repair, woken | 1 | 0 in 2,500 |

A guest of four processors has four queues unless it is told otherwise. The stop of a later queue then mostly wakes the loop again, and so the stop was rare here. The repair is [qemu-submit-rearm.patch](power-off-stop/qemu-submit-rearm.patch): the thread submits what it has prepared while the main loop sleeps.

**With Rach2 as the guest,** x86-64, 60d6aa7813, with one queue and the window held at the power off: 3 of 3 stood, each with three wake-ups untaken, and each ended as its monitor was opened. With io_uring refused the same guest ended in 3.7 s.

## Our side

**Read, no window found:** the kick and the reap of a virtio queue, the wait for a disk's last requests at the shutdown, `kernel_shutdown`, `power_stop`, `smp_stop_others`, the timers of an idle processor, `smp_kick`, and the way to the halt. An idle processor looks for work with interrupts off and halts by `sti; hlt`, so that an interrupt in between ends the halt.

**Forced once,** at the three places where a wake could be lost if that reading were wrong, by waits of 20 to 220 us, one time in four ([idle-holds.py](power-off-stop/idle-holds.py)): between the ring's index and the look at whether the device wants a kick, between the mark for an interrupt and the look at the first answer, and between the last look for work and the halt. Four guests did 4,800 synced writes each and powered off. Each had some 3,000, 3,000 and 6,000 waits, and all four ended in 3.3 s with no write failed.

## A processor halted with a lock, on the kernel of 21:47

Written on 24 December. The kernel is dca3593ee, x86-64; the repair is b043fff30b.

The processor that powers off asks the others to stop. One of them then holds the lock under test and waits, with interrupts off, for a second spinlock, which a third processor lets go 5 ms after the request. One run each, a guest that does nothing but power off:

| Lock held | without the repair | with it |
|---|---|---|
| none | ended in 0.7 s | ended in 0.7 s |
| the serial port's, `report_owner` | stands | ended in 0.7 s |
| the log's ring, `ring_lock` | stands | ended in 0.7 s |
| ACPICA's hardware lock | stands | ended in 0.7 s |

Without the repair the waiting processor halts inside `q_lock_slow` with the lock held. With it, the processor lets the lock go first and stops after that. Only the half of b043fff30b in `proc/smp.c` was put on this kernel. The half in `klog.c` changes an owner of the log that this kernel does not have.

**What such a guest looks like:** one thread of QEMU uses 100 of 100 ticks, in `report_get`, `ring_get` or `AcpiOsAcquireLock` below `AcpiEnterSleepState`; the other three processors are halted in `arch_stop`; and the log ends with `virtio-blk: ... shutdown: reset with no request in flight`, without `poweroff: acpica: status cleared`.

### Whether the two programs can reach it

Both ran once on the same kernel with no lock held. `timer-races.c`, with the one row that the stopped guest ran, took 11.2 s, and `names-scale.c` 5.3 s. In both, all three other processors took the stop from the interrupt out of the idle halt, within 1.7 and 2.1 ms.

After the stop the last processor asks for five locks before it writes SLP_EN:

| Lock | Can a stopped processor hold it? |
|---|---|
| ACPICA's hardware lock and its GPE lock | Held for some register accesses, with no wait inside. `power_prepare` has disabled every GPE before. |
| `ring_lock` | Held while bytes are copied, with no wait inside. |
| `report_owner` | Taken to write a record, by the holder of the big lock, which is the last processor itself. The others are the report of a lock checker's kernel and `klog_flush_stuck`, after a hard lockup has been reported. |
| `console_spin` | It does not matter: the last processor gives up after a second. |

One way is left: the host keeps a virtual processor from running for a second while it holds one of the first three, and the NMI then halts it there. The half of the repair in `proc/smp.c` does not change that. At both ends no other processor was at work, so this does not fit either.

## The next stop

`python3 tests/system/guest_limit.py LIMIT OUT QEMU ARG...` stands where `timeout LIMIT QEMU ARG...` stood. At the limit it reads the guest into OUT before it ends it, and its line says which side it was:

| | QEMU asleep | A processor halted with a lock | A wake lost in our kernel |
|---|---|---|---|
| The line | `QEMU ended once its monitor was asked`, or `the guest said more` | `the guest stands` | `the guest stands` |
| Wake-ups untaken | some | none | none |
| QEMU's threads | after a power off one uses a whole processor, which asks again every 10 s; else none | one uses a whole processor | none |
| End of the log | the work's, or `asking again every 10 s` | `reset with no request in flight` | the work's |

The processor time alone does not tell the first from the second, as the card's table of 24 December had it.

* **In the tests:** the checks of ext2cut, ext4, NixOS, systemd, the generations and NixOS's boot use it. `etude` refuses io_uring itself, and at its limit it asks QEMU over QMP, which wakes the loop.
* **In the scripts that the loops still use:** [last-reads/guest.sh](last-reads/guest.sh), [timers-graphics/guest.sh](timers-graphics/guest.sh), [names-scale.sh](writes/names-scale.sh), [steam-writes/turns.sh](steam-writes/turns.sh), and milestone 95's in `htree/` and `write-cost/`. The programs that move a volume to ext4 refuse io_uring too.
* **Not changed:** the scripts of closed cards, which still say `timeout`. Whoever takes one up puts `guest_limit.py` there. `unlink-cost/run.sh` cannot refuse io_uring, since its disk asks for it; its `guest.py` opens the monitor at the limit.
* The times that `write-cost/run.sh` gave before had QEMU on io_uring. Compare new ones only with new ones.

## Not shown

* What stopped the two guests of 23 December. Their kernels, b4ca5ded3 with the heap's branch and dca3593ee, did not run under these loads.
* i686 and a restart in place of a power off, for the lost wake-up and for our side.
* QEMU 11.1.2, which the installed system has, and QEMU's master of 22 December have the same code, by reading alone.

## The programs

All in [power-off-stop/](power-off-stop/):

* `bare.sh LIMIT COUNT` runs `bare-guest.c` on the host's QEMU. `TRACE=FILE` preloads `main-loop.c`, which writes the last events before each stop to FILE; `RESCUE=1` and `FDS=N` are its words.
* `rach2.sh KERNEL PROGRAM OUT LIMIT` runs `later.c`, which powers off after three seconds, or `sleepy.c`, the load of our side. `RING=1` leaves QEMU its io_uring.
* `hold.py TREE`, `run.py` and `off.c` are those of the halted processor: the hold in a throwaway tree, the guest and its reading, and the program that only powers off. The kernel writes to QEMU's debug port each processor's place at its stop and each lock the last one asks for.
