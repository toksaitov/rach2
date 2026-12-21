# callsmusl's sample-and-arm row on a loaded host

[Issue #6735](https://github.com/toksaitov/rach2/issues/6735). The release's WSL full run at 30c72f4509 failed one of 160 probes of machine.selfbuild.kernel on x86_64, callsmusl's `ptimer-tick-at-arming`: `cputime_test did not have a tick come due between each setting's sample and arming and charged by its end`. The kernel was right. The row's hook in the kernel judged by the clock that a tick had come due in its wait, while QEMU, under the host's load, had not yet raised the tick's interrupt; no tick was held at the arming, and the row counted a setting it had not exercised.

## The cause

* debugfs's `cputime_test` holds each CPU-time setting for two ticks with interrupts off, right after its sample, so that a tick is held there and charged as the setting lets `timer_lock` go, before the row reads the clock. `test_arm_wait` set `waited` when the monotonic clock was half a tick past what the processor had charged, which it always is after a wait of two ticks.
* Under TCG, QEMU raises the local APIC timer's interrupt when its main loop runs the timer's callback. On a loaded host that thread runs late, and the interrupt comes after the arming, however long the timer's count has read 0.
* A trace in an instrumented copy of the kernel, at six settings that did not land in three runs: the APIC timer programmed for a time 74 to 98 ms before the check, its count at 0, and no tick served since; IRR clear at four of them, and at the other two the interrupt raised only after the arming, since nothing blocked it: where read, ISR, TPR and PPR were 0 and the timer's LVT unmasked. At one, IRR went from 0 to 1 between two reads a moment apart. In an earlier build's runs the hold-off of `apic_hr_leave` had also put the device's time later, from 2 ms still to come to 59 ms past, and again no interrupt had come.
* It is no fault of TinyCC: the kernel built with GCC fails the same way under the same load. Without the load, the kernel built with TinyCC passes the row in a boot of its own and after the 151 probes that precede callsmusl in machine.selfbuild.kernel's single boot.

The load that makes the trigger certain: QEMU, as guest.default runs callsmusl (TCG, one processor, 128 MiB), pinned with `taskset` to one host processor beside eight CPU-only spins pinned to the same one. Kernels built from the milestone's head before the change, 0bb85e077, failed the row in 11 of 12 runs: 8 of 9 built with TinyCC and 3 of 3 with GCC.

## The change

* `timer_tick_raised` (pit.c) reads the counter under the tick: whether its interrupt has been raised at this processor's controller and not yet taken.
* `test_arm_wait` counts a wait as holding a tick only when a tick was charged during it or the tick's interrupt is raised at its end, and only such a wait counts against the `arm` count.
* callsmusl sets the timer again until cputime_test has held ARM_WAITS (25) ticks, at most 200 settings, and requires every one of them charged by the arming's end; it clears the waits left when it stops short.

## Proof

Trial boots on 2026-12-21 under TCG on the testing host, of the x86-64 kernel built with the staged TinyCC from the change: the row passed in 3 of 3 runs without the load and in 4 of 4 with it; a fifth run under the load stopped before the row, at `time-call`, whose time() reads the clock at the last tick, and one of the four stopped after it, at `ptimer-reused-tid`, which failed under the same load before the change too. The release's rerun of machine.selfbuild.kernel is the proof of record.
