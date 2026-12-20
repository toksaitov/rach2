# Sigreturn under memory pressure

[Issue #6640](https://github.com/toksaitov/rach2/issues/6640): rt_sigreturn took an area from the kernel heap to load the frame's floating-point state, and when the heap was refused a frame at the reserve, the process ended with SIGSEGV and nothing was logged. The fix builds the state in the thread's own area, which the switch neither saves over nor loads while the thread's `fpu_taking` is set, and takes no memory (`frame_load` in `rach2/sys/arch/x86/fpu.c`). Signal delivery took no memory of its own before the fix either: a fault in its copies to the user's stack waits for reclaim as a user fault does.

Everything here ran on the testing host on December 20, 05:40 to 06:20 UTC+6, in guests of memaccept's `guest.sh` under KVM with four processors, os-real's image, a swap partition and zswap on: x86-64 with 4 GiB of memory and 4 GiB of swap, i686 with 1 GiB and 1 GiB. The head is milestone/92-apps-rdpfix 0ad802852, the fix task/6640 d0daaab50. `sigreturn-heap/run.sh` makes one boot: beside memaccept's case 3, three rounds of a runaway that takes memory until the kernel ends it, it runs as the unprivileged account `test` five copies of `sigloop.c`, three loops of `tests/fpuprobe` and one `sigswap.c`.

* `sigloop` does what bash does for the issue's `while :; do x=$(date +%T); sleep 1; done`: it catches SIGCHLD and runs two children a round. BusyBox's ash catches no SIGCHLD, so its loops take no signal. os-real has neither `/bin/date` nor `/bin/sleep`, so each child's exec failed and it exited at once, and each loop that lived took 30,000 to 140,000 SIGCHLDs in a boot.
* `sigswap` makes the copy inside the return sleep. Its handler points the frame's state at the next page of a 32 MiB pool, each page a valid state with its own marker in xmm0 and random bytes that zswap refuses, which the runaway pushes out to the swap disk; the code after the return checks xmm0.

## Results

| Boot | Loops ended by SIGSEGV | Heap refusals logged | sigswap returns, of them paged in from disk, wrong | fpuprobe runs, failed |
| --- | --- | ---: | --- | --- |
| x86-64 head | 2 of 5, status 139 | 12 | not run | 72, 0 |
| x86-64 fix | 0 of 5 | 21 | not run | 72, 0 |
| x86-64 fix | 0 of 5 | 30 | 13,312, not counted, 0 | 260, 0 |
| x86-64 fix | 0 of 5 | 23 | 8,960, 7,090, 0 | 266, 0 |
| i686 head | 0 of 5 | 10 | 8,960, 7,574, 0 | 244, 0 |
| i686 head | 2 of 5, status 139 | 43 | 9,216, 7,035, 0 | 825, 1 |
| i686 fix | 0 of 5 | 22 | 8,960, 7,564, 0 | 244, 1 |
| i686 fix | 0 of 5 | 22 | 9,472, 7,293, 0 | 805, 1 |
| i686 fix | 0 of 5 | 57 | 9,216, 7,130, 0 | 795, 3 |
| i686 fix | 0 of 5 | 3 | 8,960, 7,534, 0 | 721, 0 |

* On the head each death came with a refusal of one page, the size of sigreturn's area, 2,432 bytes and 64 of alignment: on x86-64 two at 110.9 s, 4 s after round 1's kill, and two loops dead; on i686 two at 99.4 and 101.0 s, after round 1's kill at 95.4 s, and two loops dead. Case 3 itself read PASS, since nothing was logged.
* On the fix no loop died, though every boot logged refusals, of a single page among them in two i686 boots; those were other callers', since sigreturn takes no memory now.
* Every fpuprobe failure whose status was kept, on both kernels, is its exec row with the child's status 0x0200: the child's `execve` failed and the child exited 2. Each came within 0.15 s after a runaway's kill, when memory was at its end. The first i686 fix boot's loop kept no status; its one failure, at the same moment of round 2, was a run that printed FPUPROBE OK.
* At 4 GiB on i686 the runaway, a 32-bit process, cannot reach the end of memory and swap: its first round neither grew nor died for 300 s, on the head and on the fix, so i686 ran at 1 GiB, as memaccept's own runs there do.
