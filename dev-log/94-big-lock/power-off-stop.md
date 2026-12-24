# The stop of the other processors at a power off, forced

Task #6923. Written on 24 December 2026. The kernel is dca3593ee, x86-64, the one whose guest stopped on 23 December at 21:47 (`eighth.md`). The repair is b043fff30b on `later/lock-out`.

* **The fault is real in that kernel.** With one of three locks held by a processor that waits for another spinlock, the guest never ends. With the repair it ends.
* **It is not shown to be the cause of either stop of 23 December, and it hardly can be.** In both programs the other three processors were idle at the power off, and no code of that kernel waits for another processor while it holds one of these locks.
* **What is left** is the other candidate of the card, a QEMU that sleeps over a request of its guest. The card stays open.

## The forced case

The processor that powers off asks the others to stop. One of them then holds the lock under test and waits, with interrupts off, for a second spinlock, which a third processor lets go 5 ms after the request. One run each, a guest that does nothing but power off:

| Lock held | without the repair | with it |
|---|---|---|
| none | ended in 0.7 s | ended in 0.7 s |
| the serial port's, `report_owner` | stands | ended in 0.7 s |
| the log's ring, `ring_lock` | stands | ended in 0.7 s |
| ACPICA's hardware lock | stands | ended in 0.7 s |

Without the repair the waiting processor halts inside `q_lock_slow` with the lock held. With it, the processor lets the lock go first and stops after that. Only the half of b043fff30b in `proc/smp.c` was put on this kernel. The half in `klog.c` changes an owner of the log that this kernel does not have.

**What such a guest looks like:** one thread of QEMU uses 100 of 100 ticks, in `report_get`, `ring_get` or `AcpiOsAcquireLock` below `AcpiEnterSleepState`; the other three processors are halted in `arch_stop`; and the log ends with `virtio-blk: ... shutdown: reset with no request in flight`, without `poweroff: acpica: status cleared`.

## Whether the two programs can reach it

Both ran once on the same kernel with no lock held. `timer-races.c`, with the one row that the stopped guest ran, took 11.2 s, and `names-scale.c` 5.3 s. In both, all three other processors took the stop from the interrupt out of the idle halt, within 1.7 and 2.1 ms.

After the stop the last processor asks for five locks before it writes SLP_EN:

| Lock | Can a stopped processor hold it? |
|---|---|
| ACPICA's hardware lock and its GPE lock | Held for some register accesses, with no wait inside. `power_prepare` has disabled every GPE before. |
| `ring_lock` | Held while bytes are copied, with no wait inside. |
| `report_owner` | Taken to write a record, by the holder of the big lock, which is the last processor itself. The others are the report of a lock checker's kernel and `klog_flush_stuck`, after a hard lockup has been reported. |
| `console_spin` | It does not matter: the last processor gives up after a second. |

One way is left: the host keeps a virtual processor from running for a second while it holds one of the first three, and the NMI then halts it there. The half of the repair in `proc/smp.c` does not change that. At both ends no other processor was at work, so this does not fit either.

## Not checked

* The kernel of 19:20, b4ca5ded3 with the heap's branch, was not built. Its `power.c` and its use of ACPICA are the same, and its `klog.c` and `smp.c` differ in no line of this path.
* i686, and a restart in place of a power off.
* Nothing was kept of the two guests but that they did not end, so no reading can be held against theirs.

## The programs

`power-off-stop/hold.py TREE` puts the hold into a throwaway tree, `power-off-stop/run.py` runs a guest and reads one that stands, and `power-off-stop/off.c` is the guest that only powers off. The kernel writes to QEMU's debug port each processor's place at its stop and each lock the last one asks for.
