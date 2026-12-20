# A child's write after a fork reached its parent's page

[Issue #6659](https://github.com/toksaitov/rach2/issues/6659): memaccept's controller on i686 raised SIGKILL at itself after the kernel's kill of one of its parts, and ran on ([memaccept-i686.md](memaccept-i686.md)). The signal code was not at fault. The controller called `tkill` with the tid of one of its children, which its own thread descriptor held, and `tkill` failed with ESRCH. A child's store after a fork had reached the parent's page through the swap cache. The fix is in `swap_fault` (`rach2/sys/mm/paging.c`).

## The trace

On the testing host on 20 December, under KVM, in memaccept's `guest.sh` guest with 3583 MiB, four processors, a 4 GiB swap partition and [`prep.sh`](stall-i686/prep.sh)'s settings, the issue's reproduction failed on the first run. A temporary trace in `sys_tkill` gave, for the controller, pid 68:

```
tkill: self 68/68 args 73 9 0 rc -3 pend 0 tgpend 0 blk 7ffbfeff
```

musl's `raise` passes `__pthread_self()->tid`, so the controller's descriptor read 73, its fifth part's tid. A second trace followed every fork, fault, swap-out and zap of the page that holds the descriptor's tid, 0x8059000 in this build, whose descriptor starts at 0x8058fec and so spans two pages. In a third run, with the controller as pid 58:

```
[29.308] fork: pid 58 va 8059000 swap fffc6200
[29.312] swapin: pid 58 ... pte fffc6200 phys 9928e000 major 1 alone 0 write 0 refs 2 cache 1 tid 58
[29.312] swapin: pid 63 ... pte fffc6200 phys 9928e000 major 0 alone 1 write 1 refs 2 cache 0 tid 58
[44.116] fork: pid 58 va 8059000 pte 9928e205 refs 2 tid 63
```

* The controller's page was in swap when it forked part 63, so both entries named one slot.
* The controller read the page back first. Another entry still named the slot, so the frame stayed in the swap cache and the controller mapped it copy-on-write.
* Part 63 then wrote its tid, as musl's `fork` does in the child. Its fault found the frame in the cache, and its entry was the slot's last, so `swap_take` took the frame out of the cache and `swap_fault` mapped it writable. The controller still mapped that frame: `refs 2`.
* From then on the controller's page held 63, and at the end it raised SIGKILL at 63, reaped long before.

So the loss needed the controller's descriptor page in swap at a fork, which the memory list's load made likely, and a read of it by the controller before the child's first write. The kernel's kill of a part was only the end of the run in which it showed. The page that held the tid followed the program's layout, which is why some builds of memload lost the signal and others did not.

## The fix

`swap_fault` maps a page writable on a write only when its entry was the slot's last and no other reference holds the frame (`frame_maps` is 1), as Linux's `do_swap_page` maps a page writable only when its swap entry was exclusive or the folio's count is its own. Otherwise the page is mapped copy-on-write, and the write's next try copies it (`cow_fault`). `cow_fault`, `page_private` and mprotect's change already judged by the frame's references, which count the swap cache's own.

## The forced load

`tests/musl/swapmusl` now forces the order: after the fill, the forked child reads every page back, and while it lives the parent writes every eighth page, the last chunk first; the child must still read the old pattern. In a guest of 1024 MiB with two processors and a 1 GiB swap partition:

| Kernel | Result |
|---|---|
| i686 without the fix | FAIL: `child: page 2 holds the parent's later write` |
| i686 with the fix | SWAPMUSL OK |
| x86-64 with the fix | SWAPMUSL OK |

## The proof

The issue's reproduction on the fixed kernel, in one boot of the trace's guest of 3583 MiB, each run `memload runaway 0` at oom_score_adj 0 built in the guest by its tcc:

| memload.c | Runs | Exit status | The kernel's kills of a part |
|---|---|---|---|
| 206dd73d4, `exit(1)` after `raise` | 10 | 137 in each, 65 to 74 s | 1 in each |
| 6cc7ac6ea, `pause` after `raise` | 10 | 137 in each, 61 to 72 s; none slept in `pause` | 1 in each |

The kernel gave its kills of the twenty parts as stall 10 times, out of memory 6 times and no progress 4 times. Its log had no kheap line, no EFAULT and no bad access, and `/proc/meminfo` read RmapStale 0 and RmapLost 0 after the last run.
