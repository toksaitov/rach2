# A draw beside a load that takes the machine's memory

Task 6793 let the i915 driver give back its one lock, the GEM lock, while a call waits in reclaim for a buffer's pages. Until then every other graphics call waited with it. This records what a second program's draws cost before and after, and the four faults the measurement found.

## Results

`draw-wait/drawer.c` draws a batch of 8 bytes every 20 ms on two buffers it holds, with its own memory locked, beside a load. One draw in two gives its batch's length, as Mesa does, so that the command parser copies the batch to a shadow. The guest has 1 GiB, two processors and the kernel's fake chip. Before is the milestone without the task, after is with it, booted in turn, ten boots of each, thirty with no swap. A cell gives the draws over 20 ms, then the longest draw of the median boot and of the worst boot, in ms.

| State | No shadow, before | No shadow, after | Shadow, before | Shadow, after |
|---|---|---|---|---|
| gemforce, swap on a disk of 20 MB/s | 153 of 3399, 506, 776 | 10 of 5085, 30, 255 | 280 of 3404, 590, 1447 | 14 of 5090, 22, 341 |
| gemforce, swap free | 20 of 3141, 52, 128 | 6 of 3176, 9, 179 | 38 of 3141, 69, 220 | 11 of 3181, 35, 332 |
| gemforce, swap full | 13 of 3132, 64, 146 | 5 of 3096, 9, 69 | 24 of 3138, 99, 254 | 14 of 3099, 30, 412 |
| buffers fill memory, 128 MiB of swap | 114 of 1120, 285, 524 | 68 of 1146, 59, 133 | 54 of 1122, 62, 684 | 70 of 1152, 60, 608 |
| buffers fill memory, no swap | 171 of 3382, 94, 1186 | 218 of 3608, 61, 517 | 288 of 3396, 286, 1280 | 174 of 3624, 62, 570 |

* No draw and no call of gemforce was refused in any boot. The program that fills memory with buffers was refused once a boot, which ends its row, before and after. With swap full the kernel ended two of the load's processes a boot, before and after; in the other states it ended none.
* A median boot's longest draw fell in every state. The worst boot's did not in three cells, swap free in both kinds and swap full with a shadow, and the count over 20 ms rose in two, 128 MiB of swap with a shadow and no swap without one: a single draw can still wait some tenths of a second.
* One call of gemforce, a batch on a new buffer with swap full, took 2.1 s, once in 100 boots with the change. The longest without it was 0.83 s in 100 boots. In that boot the first victim came at 5.1 s, against about 2.5 s in most; 60 further boots of each kernel had such late victims with both, the latest at 6.4 and 6.5 s, and no call over 0.85 s. What that one call waited for was not traced.

## The faults found on the way

1. **A draw refused.** With no swap, 3 boots of 64 refused a draw with ENOMEM. A caller waits a quarter second with nothing left to reclaim. With the lock let go, the draw and the program that filled memory waited side by side, and both quarters ended in one tick, since a batch of reclaim sleeps 0.1 s. A caller that begins to wait beside another now waits twice.
2. **A shadow dropped at each shortage.** The shrinker took every idle shadow, so that nearly every draw waited in reclaim for a new one. It now leaves those used within the last second, up to 1 MiB.
3. **A shadow kept from who needs it.** Those go too, as reclaim's last pass: before a page of a buffer is refused, and before a victim is chosen. A victim is spared so once in ten seconds at most, and not when the machine stalls or swap is full. A spared victim cost 4 to 16 ms in 20 boots.
4. **A shadow dropped at the GT's park.** Two clients that paused for some milliseconds let the GT park, which dropped both shadows; the next draws waited for new ones. The park now leaves what the shrinker leaves. On the slow disk the draws with a shadow over 20 ms fell from 41 to 23 of 4500, as few as those without one.

## Bounds

* **The pool.** In the five states it held 3 pages at most, 12 KiB. By the code it holds 256 pages of idle shadows after a pass of the shrinker or a park, beside the shadows of batches that run.
* **A wait.** With nothing left to reclaim one wait ends within 0.45 s, a quarter second and up to two batches of 0.1 s, so two end within 0.9 s; the longest traced took 0.71 s. When reclaim runs but gains nothing, 16 batches of 0.1 s make 1.6 s, and 3.2 s for two. While reclaim gains pages the wait has no bound, as before.
* **SIGKILL.** It ends the batch's sleep, in either wait. The call returns EINTR, the pages taken stay with the buffer until its free, and the other callers go on.

## Not changed

The GEM lock is still held while a large buffer's own pages are read back from swap. On the disk of 20 MB/s SET_DOMAIN held it 371 times for 12 ms or more in ten boots, 34 ms on average and 228 at most, and EXECBUFFER2 354 times, 37 and 672. This is what the remaining long draws on the slow disk waited for, and the time falls with the disk's speed. Letting it go there needs a lock of each buffer's own, as Linux has, since the shrinker frees a purged buffer's table under the GEM lock and shmem does not guard a table against that.

## Running it

`cc -O2 -static -I/usr/include/libdrm draw-wait/drawer.c`, then `./drawer SECONDS` beside the load. It ends at SIGTERM or after its seconds and prints each kind of call with its count, what was refused and the longest. `draw-wait/states.sh` boots the five states, with `draw-wait/run.sh` in the guest and `case1-probes/gemforce.c` as the load, and `draw-wait/table.py` prints the table.
