# xen_shinfo_test's two stands

[Issue #6750](https://github.com/toksaitov/rach2/issues/6750) asked why the release's run at 30c72f4509 stopped machine.kvm.selftests on x86-64 after its test 61, `x86_64/xen_shinfo_test`, whose console had nothing after its random seed. The manager asked whether the test's steal time loop also waits for ever on Linux, and how Rach2 and Linux count a thread's run delay when it yields.

The test can stand at two places, and both stand on Linux too. Its steal time check yields until the thread has waited 50 us on a run queue: a yield alone on a processor makes no wait on either system, and the wait comes from other threads that run there, which Linux has in its per-processor kernel threads and Rach2 has not. Its poll race moves the shared info to guest frame 0 where it means to switch it off, and a poll that halts there after the timer was dropped is never ended. On the way, Rach2 differed from Linux in one place: a Xen timer that expires while the shared info is switched off did not end a poll in progress. Commit 93570403c makes it do so, as Linux's `xen_timer_callback` does.

## How it ran

* The testing host: WSL 2's kernel 6.18.58.1 and QEMU 10.2.1 under KVM, other loops' guests beside, the `max-svm` processor (`max,svm=on,npt=on`) with two processors and 2 GiB, as the failed case had but for its 6 GiB. On 2026-12-22 from 00:15 to 00:48 (UTC+6).
* Rach2: the x86-64 kernel of `milestone/92-apps-rdpfix` at 57bf9d9b7, and with 93570403c, booted by [xen-shinfo/rach2run.sh](xen-shinfo/rach2run.sh) with a KRFFS root whose `/sbin/init` is [xen-shinfo/yieldprobe.c](xen-shinfo/yieldprobe.c).
* Linux: Debian's 6.12.107 cloud kernel of `tests/kvm/guests/debian.txt`, which has `CONFIG_KVM_XEN` and `CONFIG_SCHED_INFO`, booted by [xen-shinfo/linuxref.sh](xen-shinfo/linuxref.sh) with an initramfs of Debian's static BusyBox and [xen-shinfo/linuxref-init](xen-shinfo/linuxref-init). Each boot ran a subset of that script.
* The programs: Linux 6.12.115's `xen_shinfo_test` built static with WSL's gcc, unpatched, with `vendor/gnu/kvm/xen-shinfo-steal-time.patch`, and with that and `vendor/gnu/kvm/xen-shinfo-deactivate-hva.patch`; [xen-shinfo/xen_poll_unblock.c](xen-shinfo/xen_poll_unblock.c), built in the same tree; and `yieldprobe`, built static, which yields on processor 1 for 10 s reading `/proc/TID/schedstat` after each yield as the test's `get_run_delay` does, alone and beside a spinning thread, and runs a program pinned to processor 1 or unpinned while it reads the program's threads every 10 s from processor 0.

## The steal time check

| System | Yields alone, 10 s | Beside a busy thread, 10 s | Unpatched check, pinned | Unpatched check, unpinned |
| --- | --- | --- | --- | --- |
| Linux, 4 boots | +146.6, +1319.7 and +194.2 us of run delay over 9, 18 and 11 switches; +50 us after 1.5, 0.002 and 2.4 s | 9.92, 9.46 and 9.92 s over some 2,500 switches | 19 runs, 0.003 to 1.55 s | 7 runs, 0.004 to 1.55 s |
| Rach2, 5 boots | +33.7, +1415.5, +177.3, +42.1 and +35.1 us over 2 switches each; +50 us within the loop once, after 5.0 s | 9.79 to 9.89 s over some 6,700 switches | 3 runs: 120 s and still waiting, 29.9 s, 25.7 s | 7 runs, 0.004 to 9.7 s |
| Both, with the steal time patch | | | Linux 10 runs, Rach2 23 runs: 0.002 to 0.006 s | Linux 20 runs, Rach2 47 runs: 0.003 to 0.013 s |

* Rach2 counts a wait as Linux does: beside a busy thread both count almost the whole 10 s, and a single switch costs 15 to 20 us of run delay on either. What differs is how often another thread runs on the yielder's processor. On Linux, nine kernel threads are bound to processor 1; over the 20 s of one probe kworker/1:0 was switched in 18 times, ksoftirqd/1 11, a new kworker/1:2 16, migration/1 6 and kworker/1:1 3. Rach2 has four kernel threads in all and none bound to a processor.
* In the pinned run that waited 120 s, Rach2's thread grew its run delay by 30,247 ns in one switch at 100 s. The 1.4 ms of Rach2's second probe came after the loop's last read: the probe saw no 50 us in the loop.
* The unpinned figures near 10 s on Rach2 are the probe's own wake on processor 0 every 10 s, which made the test wait when the test ran there. Without it, as in the release's GNU root, nothing need make it wait.

## The poll race

`juggle_shinfo_state` (`xen_shinfo_test.c:396-434`) switches the shared info between its frame, off, its address and `cache_deactivate_hva`, which is `KVM_XEN_ATTR_TYPE_SHARED_INFO` with `u.shared_info.hva = 0`. The gfn and the hva share a union (`arch/x86/include/uapi/asm/kvm.h:581-585`), so it activates guest frame 0. The guest polls port 0 up to 100 times while the timer, 2 s on, is armed (`xen_shinfo_test.c:368-377`). A poll returns at once when the page is off or port 0 is pending in it, as the host set it in the test's own frame; at frame 0 the port is not pending and the poll halts (`arch/x86/kvm/xen.c:1379-1415, 1492-1504`). The timer ends that halt, whether it delivers its event or, with the page off, drops it after raising KVM_REQ_UNBLOCK (`arch/x86/kvm/xen.c:108-150`). Once it has been dropped, a later poll that halts at frame 0 has no timer to end it, and the host arms the timer again only when the guest asks after its 100 polls.

| System | Unpatched or steal patch | Both patches |
| --- | --- | --- |
| Linux | 2 of 26 runs stood | 30 of 30 passed |
| Rach2 before 93570403c | 2 of 11 runs that reached the race stood | |
| Rach2 with 93570403c | 2 of 40 runs stood | 30 of 30 passed |

* With both patches the timer was dropped and armed again in 8 of Rach2's 30 runs and 9 of Linux's, which then passed in some 6 s.
* Every stand on either system had the vCPU thread asleep in KVM_RUN in its poll's halt: on Rach2 in `kvm_vcpu_block`, the run time fixed for 60 s; on Linux with the stack `kvm_vcpu_block`, `kvm_vcpu_halt`, `kvm_xen_hypercall`, `vcpu_run`, KVM's exits fixed at 784 and `halt_wakeup` rising by some 240,000 every 10 s, a wake by each activation of the shared info, which requests a clock update of every vCPU (`arch/x86/kvm/xen.c:101`), for 61 s. The juggling thread ran throughout.
* Mainline's `tools/testing/selftests/kvm/x86/xen_shinfo_test.c`, read on 2026-12-22 (UTC+6), has both the steal time loop and `cache_deactivate_hva` unchanged.

## Rach2's difference: a timer against a switched-off shared info

`xen_poll_unblock` halts the guest in SCHEDOP_poll of a port that is not pending, arms the Xen timer 500 ms on, switches the shared info off from a second thread 200 ms on, and waits 5 s for the poll to end. Linux's `xen_timer_callback` finds the page unreachable, raises KVM_REQ_UNBLOCK and kicks the vCPU, and its injection then drops the event (`arch/x86/kvm/xen.c:108-150`). Rach2's `timer_fire` dropped the event and left the poll halted with no timer.

| System | Runs | Result |
| --- | --- | --- |
| Linux | 3 | the poll ended at the timer, 300 ms after the switch-off; timer disarmed |
| Rach2 at 57bf9d9b7 | 3 | the vCPU still halted 4.5 s after the timer; timer disarmed |
| Rach2 with 93570403c | 9 | the poll ended at the timer |

## What changed

* 93570403c: `timer_fire` in `rach2/sys/kvm/xen.c` ends a poll in progress when the timer's event cannot reach the shared info, the event still dropped; `rach2/sys/kvm/Readme.md` says so.
* `vendor/gnu/kvm/xen-shinfo-steal-time.patch` came back to the branch: a competing thread on the vCPU thread's processor for the steal time check alone, and line-buffered `-v` output in the lists.
* `vendor/gnu/kvm/xen-shinfo-deactivate-hva.patch` gives `cache_deactivate_hva` the type `KVM_XEN_ATTR_TYPE_SHARED_INFO_HVA`, which switches the page off.
* Both faults are entries of [upstream.md](upstream.md). The release's run of machine.kvm.selftests is the proof in the suite.
