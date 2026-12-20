# Unity's editor ended by SIGSEGV in case 1 on the Lenovo

[Issue #6643](https://github.com/toksaitov/rach2/issues/6643): in #6628's case 1 on the Lenovo, on December 20, Unity's runner exited with status 139 while Rider's, CLion's and Steam's exited 0. No core was kept and the kernel's log has no line on the fault. The evidence is in /var/tmp/6628-case1 on the testing host; the kernel's log is netconsole.log there, whose trial boot begins at its line 21423.

## What the Lenovo's records show

* The kernel was the milestone head a5ba6ea03's, SHA-256 f6010f28d404a928, which has #6640's sigreturn (1da2457ed) and #6641's wait of a refused call (5cead7d5a). 0f0a40cdf builds the same bytes.
* The runner, `nix/apps/unity/editor.sh`, runs the editor with `exec` from a shell that has set `ulimit -c 0`, and exits with the editor's own status when the editor ends before its time. 139 is the editor's death by SIGSEGV; the limit kept the core.
* The editor ended between 07:27:23 and 07:27:59 (UTC+6), 631 to 667 s into case 1, before the 2 GiB tmpfs and the 4 GiB cycler, which start at 900 s. At the kernel's 773.7 s, 07:27:59, the gvfs mount of the editor's desktop was detached, which its session's end does; editor.sh ends that desktop within 36 s of the editor's end, a second's poll and a picture bounded at 35 s. Three of case 1's seven gaps of ping over 0.6 s came in that time, 0.65 to 1.00 s, at 07:27:36 to 07:27:58.
* Memory was not short then. kswapd took 47,970, 49,568 and 52,320 frames from the caches at 687, 704 and 727 s, each time with about 72,300 frames (282 MiB) free before, and logged nothing more until 1446 s. The reserve is 16,384 frames. The boot's first refusal of any kind, a user page at the reserve, came at 2440.9 s, in case 2, and its first refusal of the heap at 2441.2 s.
* The kernel logs a user fault only when the process has no handler for the signal and no tracer (`_exception_handler` in `rach2/sys/arch/x86/isr.c`, the fault path in `rach2/sys/mm/paging.c`), as Linux's `show_unhandled_signals` does. Unity's editor has one: its crash handler writes the faulting address and the stack to `Editor.log` and then dies of SIGSEGV, as in its crash in #6605. So the address and the frame are in the run's `w/unity/Editor.log`, which the section below reads.

## What this rules out

* #6640's death on sigreturn needs the heap refused; a5ba6ea03's sigreturn takes no memory, and nothing was refused.
* #6641's wait runs only after a refusal, and none came before 2440 s.
* A fault answered under pressure: no fault was refused, and the only reclaim was kswapd's from the caches, with 282 MiB free.

What is left of the kernel's are paths that every program uses all the time, pressure or not: the switch's floating-point state (`fpu_taking`, new in 1da2457ed), signal delivery and return, the refault of a file's page after reclaim, and i915's buffers, which Unity alone of the four programs drew with.

## The load in QEMU

Unity's editor cannot run in QEMU here: it is installed only in the owner's home on the Lenovo, with the owner's licence. [gcstorm.c](unity-segv/gcstorm.c) asks of the kernel what the editor's runtime asks, and checks every answer:

* 24 threads load ymm0-15, r8-r15 and MXCSR with values of their own, take a fault on a guard page that a SIGSEGV handler on the alternate stack answers by moving RIP on and setting RBX, as Mono answers a null reference in managed code, spin, and check every value;
* a collector stops them all every few milliseconds as Boehm's does, with SIGPWR, whose handler waits in sigsuspend for SIGXCPU; every handler overwrites the vector registers and MXCSR before it returns;
* each thread keeps its share of 1 GiB of anonymous memory, a known word in each page, which pressure sends to swap, and maps and unmaps a megabyte now and then;
* two readers check pages of a 512 MiB file through a shared mapping and pread, and a writer keeps a 64 MiB file as LMDB keeps Unity's asset database, pwrite and fdatasync, and checks through a shared mapping that each write shows at once and every page holds its last write.

On the testing host's Linux it ran clean, and with a bit of a saved register flipped in the frame by its handler it named each flip. [run.sh](unity-segv/run.sh) runs it as the unprivileged account `test` beside memaccept's case 1 with its loads alone, the 2 GiB tmpfs and the 4 GiB cycler, in os-real's guest under KVM on the testing host: 6 GiB of memory, an 8 GiB swap partition, four processors with AVX and without AVX-512, which gives the Lenovo's XCR0 of 0x7 and 832-byte area, zswap lz4 at 20%, swappiness 100, page-cluster 0, watermark_scale_factor 125.

## Results

Three runs on the milestone head's kernel, f6010f28d404a928, the Lenovo's own, on December 20 from 08:15 to 09:18 (UTC+6). The first gcstorm had no database writer yet.

| Case 1's loads | Case 1 | Swap in use at most | Collections | Faults answered | Anonymous checks | File checks | Database checks | Wrong |
|---|---|---|---:|---:|---:|---:|---:|---:|
| 600 s | PASS, 689 s | 1,867,012 kB | 69,432 | 42,957,575 | 42,957,575 | 8,364,994 | - | 0 |
| 900 s | PASS, 1066 s | 1,635,328 kB | 125,637 | 85,299,697 | 85,299,697 | 364,368 | 473,088 | 0 |
| 1200 s | PASS, 1357 s | 1,648,080 kB | 162,562 | 107,179,382 | 107,179,382 | 405,248 | 693,504 | 0 |

* Every run pushed 3.1 to 3.3 GiB to the swap disk and 4.2 to 4.3 GiB through zswap (pswpout 816,926 to 853,536, zswpout 1,113,553 to 1,137,743), PSI some 206 to 311 s, with MemAvailable at 0 for minutes at a time: far more than the Lenovo's case 1, whose swap held at most 336,576 kB.
* The kernel refused 10 to 20 heap requests and 20 to 30 user pages at the reserve in each run, and killed nothing. gcstorm ended with status 0 each time: no register, MXCSR, page of anonymous memory, file page or database page came back wrong, and no SIGSEGV but the guard page's.
* The first run's file checks ran fast once case 1 had ended and its memory came back; its count is not comparable.

So in the paths it reaches, the switch's floating-point state with `fpu_taking`, signal delivery and return on the alternate stack and in sigsuspend, a fault answered by a handler that moves the thread on, swap, zswap, and the page cache's refaults and writes under reclaim, this kernel kept every value of a runtime like Unity's under more pressure than the Lenovo had. It does not reach i915: the guest has no Intel GPU.

## The runner's other three deaths

Case 1 also counted Rider, CLion and Steam as ended before the end, though each runner exited 0. That was memaccept's fault. Case 1's loop counted its 30 s steps, not the clock, and each step also ran three checks for prompts, which were slow under load, so the case lasted 2302 s of its 1800, while each program's desktop is bounded at 1800 + 300 s by its own clock: by the case's final check, all three had been stopped, and their `env` files were gone. `target.sh` now times the loop by the clock. In the third run above, case 1's cycler was stopped 1198 to 1203 s into a case of 1200 s, by its samples, and the 155 s after it went to reading the tmpfs back, which comes after the check of the programs.

## The editor's log

Loop m fetched the run's `w/unity` from the Lenovo at 09:31 (UTC+6) into /var/tmp/6628-case1/unity on the testing host. Its `Editor.log` ends at the end of the editor's start, just after the domain reload and the save of its window layout:

* `Unable to load font face for [LegacyRuntime]. Make sure "Include Font Data" is enabled in the Font Import Settings.`, from `FontAsset:CreateFontAsset` under `TextSettings:GetLegacyRuntimeFontAsset`, then `Font asset is null`;
* `Caught fatal signal - signo:11 code:1 errno:0 addr:0x64`, a read at offset 0x64 from a null pointer, in `FontAsset::GetLineGap(int) const`, called by `TextLayoutService::AppendLineInfo` and `TextLib::GenerateText`, from the first layout of the editor's panels (`EditorPanel:ValidateLayout`, `EditorGUI:get_s_DelayedTextEditor`).

That is the crash #6605 met on the Lenovo on December 19, with no load beside it, as the editor's window opened. The editor's text engine reads the system's fonts only from `/usr/share/fonts`; with none there, its LegacyRuntime font has no face and its font asset stays null. 0b4e945d4 links `/usr/share/fonts` to the system's fonts in `nix/apps/unity/default.nix`. It is on milestone/92-apps-rdpfix, but not in the root the trial booted, the release af6bf17e5, which came before it.

## What decides

The fault is Unity's, on the null pointer that the missing fonts leave, and not the kernel's: the faulting address is a field of a null object, no signal frame, saved register, page or i915 buffer is in its path, and the same crash came without any load. The kernel needs no fix, and case 1's verdict should not count the editor's status against it. On a root without 0b4e945d4 the editor ends this way each time its window opens, unless its runner gives it the fonts through a mount namespace, as #6605's second run did; on a root with 0b4e945d4 it opens.
