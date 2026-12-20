# A system call refused a frame at the reserve

[Issue #6641](https://github.com/toksaitov/rach2/issues/6641): under memory pressure, an unprivileged process's fork, exec and read of a file failed with ENOMEM, where Linux's allocator waits in reclaim and, if need be, for the OOM killer. At the reserve `mem_may_take` refuses frames to a process without privilege; its faults from user mode waited for reclaim (`mem_oom_fault`), but a system call's allocation failed at once. #6634's dry run in QEMU found it: bash ended on a failed fork with status 254, and ld.so could not read libc.

## The change

* `mem_may_take` and `mem_frames_ran_out` mark the thread when they refuse it a frame (`call_refused` in its record), except while it reads pages back for swapoff, whose shortage still fails the swapoff.
* The dispatcher clears the mark before it runs a handler. A handler that returns ENOMEM with the mark set has unwound; the dispatcher lets go of the descriptors and walk keeps the call held, waits in `mem_call_wait` and runs the handler again within the same entry, so a tracer sees one call, as on Linux.
* `mem_call_wait` does what a refused fault does (`refused_reclaim`, shared with `mem_oom_fault`): a victim of a sustained stall when one is due, a direct batch of reclaim, a victim when reclaim has made no progress, then a tick's wait for kswapd, until the reserve no longer refuses the process. It gives up, and the call returns ENOMEM, once the process is a victim or exiting or has SIGKILL pending.
* The reserve stays closed to such a process; root's login and reclaim's writes still take from it without waiting.

## Proof

Each load ran on two kernels: the milestone head 0ad802852 without the change, and 1bd0f5f6f with it. The guests ran under KVM on the testing host, with #6628's settings: zswap lz4 at 20%, swappiness 100, page-cluster 0, watermark_scale_factor 125. The scripts are in [call-wait](call-wait). In os-real's guest (`proof.sh`) the loops ran as the account `test` beside memaccept's case 3, the runaway that root starts; on the installed system (`desk-proof.sh`), beside case 1's loads for 600 s and then case 3. The loops:

* the issue's loop, `while :; do x=$(date +%T); sleep 1; done`;
* a shell loop that execs a program from an ext2 volume and reads a 64 MiB file there: tcc and `/data` on os-real, python3 and `/var/tmp` on the installed system;
* `forker`, which holds 64 MiB, whose page tables each fork copies, and five times a second forks, forks and execs, and reads the 64 MiB file.

os-real's root is in memory, so the first form of the loops, which read and exec'd from it, never reached the fault on either kernel; their refusals were page faults, which waited already.

| Guest | Without the change | With it |
|---|---|---|
| os-real x86_64, 4 GiB, 4 GiB swap | the date loop's shell ended, `sh: can't fork: Out of memory`, status 2; forker: fork, fork for exec, exec and read each failed with ENOMEM | no error; every loop alive at the end |
| os-real i686, 1 GiB, 1 GiB swap | forker: fork failed twice with ENOMEM, fork for exec and read once each | no error; every loop alive |
| installed system x86_64, 4 GiB, 4 GiB swap partition | forker: a read failed with ENOMEM in case 1, a fork in case 3 | no error; every loop alive |

The kernel's kills were the same on both kernels. In case 3 the runaway alone died in each round, at the same size, 7680 MiB on os-real x86_64, 1792 MiB on i686, 5376 and 4864 MiB on the installed system, with the reason no progress or out of memory on os-real, either kernel giving each, and stall on the installed system, 29.4 to 29.6 s and then 20.7 s after each round began. Case 1's 4 GiB cycler beside its 2 GiB tmpfs was killed for stall 34 s in, on both kernels: those loads do not fit a guest of 4 GiB. SSH probes failed alike on both kernels: under the forced load on os-real x86_64, 2 of 185 without the change and 2 of 187 with it; in the installed system's case 3, 4 of 13 and 4 of 14; none in the other runs.

On i686 a guest of 4 GiB does not reach the reserve: the 32-bit runaway's mmap is refused with ENOMEM at 2976 MiB, its address space being full below 3 GiB, and nothing is killed. That ENOMEM follows no refused frame, so with the change too it returns at once, some 780 times on each kernel. Case 3 on i686 runs at 1 GiB, as memaccept's Readme gives it.

The stall suite passed all ten of its cases on both architectures under KVM. Under TCG, `capacity`, `capacity-swap` and `usb` fail on both architectures on both kernels alike: the holder grows about 5 MiB a second and is not ended within the hold. Free memory stayed above the reserve throughout, so no frame was refused and the change did not act there.
