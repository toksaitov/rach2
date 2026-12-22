# A draw beside a load that takes the machine's memory

Task 6793 let the i915 driver give back its one lock, the GEM lock, while a call waits in reclaim for a buffer's pages. Until then every other graphics call waited with it. This records what a second program's draws cost before and after, and the five faults found on the way.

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
5. **A sleeping device woken by reclaim.** With shadows left at the park, the pool is no longer empty when the device goes to sleep, and reclaim, which leaves a sleeping device's buffers alone, would have dropped them: their unbind wakes the device, inside reclaim and under the lock. Reclaim now leaves them until the device wakes, 1 MiB at most.

## Bounds

* **The pool.** In the five states it held 3 pages at most, 12 KiB. By the code it holds 256 pages of idle shadows after a pass of the shrinker or a park, beside the shadows of batches that run.
* **A wait.** With nothing left to reclaim one wait ends within 0.45 s, a quarter second and up to two batches of 0.1 s, so two end within 0.9 s; the longest traced took 0.71 s. When reclaim runs but gains nothing, 16 batches of 0.1 s make 1.6 s, and 3.2 s for two. While reclaim gains pages the wait has no bound, as before.
* **SIGKILL.** It ends the batch's sleep, in either wait. The call returns EINTR, the pages taken stay with the buffer until its free, and the other callers go on.

## The open windows

With the lock let go, every other call can reach the buffer whose pages the first one still takes. Reclaim opens such a window seldom, so a scratch kernel, not committed, let the lock go for 4 to 12 ms at every page in every one of its places. It poisoned each freed buffer and binding, kept the last 4096 to see that nobody wrote to them, checked the pin counts, and taught the fake chip, which draws nothing, to run the blitter's fills and copies through the GPU's page tables. Two processes of threads drew, wrote, copied and read back buffers in colors of their own, while others called on the same buffers: close, unmap under an access, madvise away and back, tiling, caching, a framebuffer and a cursor made and dropped, PREAD, PWRITE, SET_DOMAIN, a dma-buf's access, a GTT fault, and EXECBUFFER2 with one buffer in several calls at once. Three boots of 40 s for each architecture, on four processors:

| Window | x86-64: opened, met by another thread, by a call on the same buffer | i686 |
|---|---|---|
| SET_DOMAIN | 48284, 46335, 15892 | 47489, 45801, 15578 |
| EXECBUFFER2's buffers | 135142, 130204, 27257 | 126112, 122135, 24755 |
| EXECBUFFER2's shadow, which no program can name | 11192, 10836, 0 | 10618, 10336, 0 |
| PREAD | 39329, 37704, 11417 | 37775, 36488, 10893 |
| PWRITE | 24789, 23523, 5034 | 26835, 25783, 5723 |
| the display's pin, for a cursor | 4823, 4605, 1357 | 4240, 4103, 1144 |
| PRIME's processor access | 20116, 19351, 5105 | 19577, 18978, 4858 |
| the GTT fault | 7667, 7353, 1647 | 7080, 6878, 1483 |

* No pixel was wrong, of 136 million read on x86-64 and 132 million on i686. No freed record was written or used, of 202037 and 193733.
* Every refused call was one the test provokes: EFAULT for a buffer another thread had marked DONTNEED and for a map being unmapped, EBUSY for the tiling of a buffer with a framebuffer, EINVAL for a framebuffer or cursor of a tiled buffer, ENOENT and, for its map, EACCES for a handle another thread had closed. SET_CACHING and the cursor returned EAGAIN 116 times and passed when called again, as libdrm calls them.
* The test finds faults. With one bit of a drawn pixel in a million turned, it reports the wrong pixels, on a kernel without the change too, where it finds none otherwise. A kernel that puts its reference to the buffer before the window, and one that does not look whether another caller took the pages meanwhile, both fail within 2 s.

`draw-wait/drawcheck.c` reads back what the blitter drew on any kernel. Two of them beside gemforce, with the drawing fake chip and nothing forced, in 12 boots over a free swap, one of 128 MiB that fills, and the slow disk: 1547 million pixels, none wrong, no call refused. Reclaim let the lock go 9420 times in those boots and another thread was inside the driver in 4875 of them.

## Not changed

SET_DOMAIN and EXECBUFFER2 still hold the lock for 12 ms or more at times. On the disk of 20 MB/s SET_DOMAIN did so 371 times in ten boots, 34 ms on average and 228 at most, and EXECBUFFER2 354 times, 37 and 672, and the remaining long draws there waited for it. The holder did not sleep, was not preempted and did not wait for the big lock, so this is no read from swap, whose buffers are new here; what it does meanwhile is not settled.

## Running it

`cc -O2 -static -I/usr/include/libdrm draw-wait/drawer.c`, then `./drawer SECONDS` beside the load. It ends at SIGTERM or after its seconds and prints each kind of call with its count, what was refused and the longest. `draw-wait/states.sh` boots the five states, with `draw-wait/run.sh` in the guest and `case1-probes/gemforce.c` as the load, and `draw-wait/table.py` prints the table.

`cc -O2 -static -I/usr/include/libdrm draw-wait/drawcheck.c`, then `./drawcheck SECONDS` beside the load, on a chip that draws. Its last line is `drawcheck: PASS` or `FAIL` with the pixels read, the wrong ones and the refused calls, and it exits 1 for either. On the fake chip as committed, which draws nothing, every pixel is wrong.
