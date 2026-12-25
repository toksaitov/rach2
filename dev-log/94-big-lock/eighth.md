# How the eighth system was put together

The eighth system is a kernel alone, over the seventh, 39723e030. It has two heads, so that the second could wait. Written on 23 December 2026, before either was installed.

| Head | Its parts, over the one before |
|---|---|
| A, 602dba9eb on `later/eighth` | `later/timer-lists` 7c5becf93 with `later/sleepers`; `later/input-lock` ec317bb3f; the reading ahead's rule; `later/host-lists` 9c21bc573; `later/exec-filter` 006d62ad6 |
| B, 220d4bf83 on `later/eighth-b` | `later/process-list` 4cd839c72; `later/address-spaces` f3b6918a8; `later/execve` 9ad6742ae |

**Neither changes what is written to a disk, when or in what order.** The list of writes of a small file (22 writes, 272 sectors, 11 flushes) and of a set-up (4,750, 44,704 and 2,088) is the seventh's to the last line on both.

## What the merge of head B had to decide

`later/process-list` had grown beside the seventh and met it in 21 files.

* **The lock checker's look at the read sections of RCU** was written on both sides. The seventh's stays: a section is counted with the checker on or off, and may end on another processor. `lockdep_assert_rcu_or_held` came from the other side, with a report of its own.
* **The random generator's lock** was too. The seventh's stays, which lets it go after each 256 bytes.
* **The timers of a process's record** are set before the record is on the process list (`process_alloc`), since `free_process` cancels them, whether or not the process ever slept.
* **`kmmput`** keeps its list under a lock of its own, since a walk without the big lock may leave a space to it. A walk that waits for a space's regions holds the record alone (`mm_hold`).
* **`setpriority` and `getpriority` of one process** look it up by its number, as the seventh does, and now under the list lock.

## A guest that stopped, once

At 21:47:34 a guest of head B began `timer-races.c`'s last row but two, which sets the real-time clock beside a timer, in 2,500 rounds. The work takes 11 s. After 60 s the guest had not ended, and it was killed. Its console went with it, and its registers were not read. **The likely cause is QEMU, which sleeps over a request of its guest; it is not shown** ([power-off-stop.md](power-off-stop.md)).

* **By number:** the same program ended 173 times after it on the same kernel, and some 900 other guests of head B did.
* **By force:** kernels of both heads that wait 200 us at 13 places of that path (`eighth/hold.py`), each a thousand times a run. All 25 guests ended, and no timer was lost.
* **The host:** eight other guests ran within that minute, each in its usual time, the last until 21:47:52. The one that stopped should have ended at 21:47:45. So the host did not stop them all. Whether it stopped one is not known.
* **By reading:** the manager found no fault in the clock's setting, nor I in `apictimer.c` and the idle loop. An idle processor keeps a time for the watchdog, 4 s at most, and that pass serves every timer that is due, so one lost timer costs seconds and not a minute.
* **Loop v's run of 19:20** (`writes.md`, chapter 2) stopped the same way on a kernel without these timers.
* **The stop of the other processors at the power off** can hang this kernel when it is forced, but this guest could hardly reach it (`power-off-stop.md`).

`tests/system/guest_limit.py` runs a guest so that the next stop tells more. `eighth/stopped.py` did so before it.

## Faults of the probe

`timer-races.c` counted three stalls of the host as faults of the kernel, and no longer does:

* **An alarm set anew** was lost when the old setting's signal was still pending as the new one's came, since two signals of one number are one. On a kernel that waits, 153 of 8,000 rounds.
* **An alarm over an exec** was lost when the other thread's exec came before the alarm was set.
* **A timer on real time** was early when it had expired before the clock was set back, for which a round leaves 60 us.

With waits of 200 us the two rows that count intervals of 130 us end up to five intervals behind, and say wrong. That is the wait before the last reading, as it does not grow with the rounds.
