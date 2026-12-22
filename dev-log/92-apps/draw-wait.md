# A draw beside a load that takes the machine's memory

Task 6793 let the i915 driver give back its one lock, the GEM lock, while a call waits in reclaim for a buffer's pages. Until then every other graphics call waited with it. This records what a second program's draws cost before and after, and the five faults found on the way.

## Results

`draw-wait/drawer.c` draws a batch of 8 bytes every 20 ms on two buffers it holds, with its own memory locked, beside a load. One draw in two gives its batch's length, as Mesa does, so that the command parser copies the batch to a shadow. The guest has 1 GiB, two processors and the kernel's fake chip. Before is the milestone without the task, after is with it, booted in turn, ten boots of each, thirty with no swap. A cell gives the draws over 20 ms, then the longest draw of the median boot and of the worst boot, in ms.

| State | No shadow, before | No shadow, after | Shadow, before | Shadow, after |
|---|---|---|---|---|
| gemforce, swap on a disk of 20 MB/s | 164 of 3066, 514, 1006 | 31 of 5032, 39, 94 | 291 of 3073, 746, 1646 | 32 of 5037, 56, 248 |
| gemforce, swap free | 86 of 3011, 94, 351 | 12 of 3163, 32, 106 | 92 of 3017, 123, 306 | 18 of 3168, 30, 89 |
| gemforce, swap full | 26 of 3162, 105, 227 | 8 of 3189, 25, 56 | 29 of 3165, 77, 134 | 14 of 3196, 24, 98 |
| buffers fill memory, 128 MiB of swap | 141 of 1627, 228, 321 | 75 of 1549, 100, 164 | 114 of 1630, 135, 338 | 139 of 1556, 99, 237 |
| buffers fill memory, no swap | 181 of 3684, 159, 392 | 195 of 4031, 90, 300 | 250 of 3698, 175, 470 | 282 of 4049, 75, 448 |

* No draw and no call of gemforce was refused in any boot. The program that fills memory with buffers was refused once a boot, which ends its row, before and after. With swap full the kernel ended two of the load's processes a boot, before and after; in the other states it ended none.
* The longest draw of the median boot and of the worst fell in every state. The count over 20 ms did not in three cells, where buffers alone fill memory: a draw there still waits its own turn for a page, some tenths of a second at most.
* In an earlier set, with the guests' memory not given at the start (below), one call of gemforce, a batch on a new buffer with swap full, took 2.1 s, once in 100 boots with the change. The longest without it was 0.83 s in 100 boots. In that boot the first victim came at 5.1 s, against about 2.5 s in most; 60 further boots of each kernel had such late victims with both, the latest at 6.4 and 6.5 s, and no call over 0.85 s. What that one call waited for was not traced.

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

## A hold that was the host's

With the change, SET_DOMAIN and EXECBUFFER2 still held the lock for tens of ms at times on the slow disk, 280 at most. A sample of the holder at each tick found it taking the pages of its new buffer, with ticks up to 18 ms late right after a page was zeroed, which needs a microsecond. The testing host finds a guest's page when the guest first touches it, and takes long over it when it is busy. Twelve guests at once, 24 boots each way: 660 holds of 12 ms or more, 23.9 s together, with the memory found at the first touch, and 15 holds, 0.6 s, with QEMU's `-mem-prealloc`, which `states.sh` now gives. A computer with no host under it has no such wait.

## Running it

`cc -O2 -static -I/usr/include/libdrm draw-wait/drawer.c`, then `./drawer SECONDS` beside the load. It ends at SIGTERM or after its seconds and prints each kind of call with its count, what was refused and the longest. `draw-wait/states.sh` boots the five states, with `draw-wait/run.sh` in the guest and `case1-probes/gemforce.c` as the load, and `draw-wait/table.py` prints the table.

`cc -O2 -static -I/usr/include/libdrm draw-wait/drawcheck.c`, then `./drawcheck SECONDS` beside the load, on a chip that draws. Its last line is `drawcheck: PASS` or `FAIL` with the pixels read, the wrong ones and the refused calls, and it exits 1 for either. On the fake chip as committed, which draws nothing, every pixel is wrong.

`draw-wait/proof.py` is the whole proof on a machine with a real GPU, over SSH: drawer and drawcheck beside gemforce, five desktop rounds of 90 s, and memory and swap both full. Its head gives the command, the programs it needs, what it judges and what it cannot see. The desktop shows the window of `draw-wait/pattern.c`, whose every pixel follows from the number and the size in its first cells, drawn by the blitter into a dma-buf four times a second and moved, resized and maximized, so that each picture of the screen can be judged alone. A line one pixel high of a wrong color, shown first on purpose, must be found.

In QEMU, with four processors, 4 GiB and 3 GiB of swap, all of it takes 14 and a half minutes:

| Part | Seen | Wrong |
|---|---|---|
| clients, on the fake chip that draws | 734 million pixels read back by two of drawcheck, no call refused | 0 |
| rounds, beside gemforce | 293 pictures | 0 |
| rounds, beside memload, with no i915 | 287 pictures | 0 |
| full, beside gemforce, until swap was nearly full and the load was ended for memory three times | 107 pictures | 0 |

A picture has some 550 cells. The compositor stayed the same process in every run, no page was refused, and nothing but the load was ended for memory.

* QEMU has no Intel GPU that a compositor can use. So the pattern was drawn by the processor there (`-s`), and its blitter half was compared alone, on the fake chip that draws: 19.6 million pixels in 40 buffers of five sizes, none wrong, and every pixel of the wrong lines found. The compositor's use of its dma-buf ran first on the LENOVO.
* The script fails when it should: on the fake chip as committed, which draws nothing, drawcheck's pixels fail the run. A sign-in during the load ended it, and the machine was clean 5 s later. A key pressed on the guest's own keyboard ends it too, since 23 December. With somebody signed in at the start it touched nothing.

## On the LENOVO

The whole of `proof.py` passed there on 22 December, 14:44 to 14:59 (UTC+6), on the kernel 5322eaeb9721 with 16 GB of memory and 16 GB of swap. The GPU drew the window and the compositor took its buffer.

| Part | Seen | Wrong |
|---|---|---|
| clients, two of drawcheck beside gemforce | 359 million pixels read back | 0 |
| rounds, five beside 4 GiB in a tmpfs and gemforce | 233 pictures | 0 |
| full, 160 s, 1.7 GB of swap left at the least | 24 pictures | 0 |

* No call was refused, the compositor stayed the same process, and only processes of the load were ended for memory. The wrong line shown on purpose was found in 3 of 10 pictures.
* While one call of gemforce waited 3.05 s for the pages of its new buffer, the longest of drawer's 2996 draws took 39.4 ms, and 16.4 ms with a shadow. gemforce's own longest call, 3.6 s, is as long as before the change, 3.55 s: a call still waits for its own pages.

## Known fault

**The remote desktop's picture stands still for seconds while a load takes the machine's memory.** The load is gemforce, whose four processes touch 2 GiB more than is available, beside 4 GiB in a tmpfs, or 17 GiB more than is available, which fills swap too. Task 6802 repaired a part of it. On the LENOVO, before in the run above and after on the kernel fb5712b9756a, on the same day from 16:21 to 16:35:

| Beside | Time | Gaps between new pictures over 1, 2, 5 s, before | After | Longest, before | After |
|---|---|---|---|---|---|
| no load | 8 s | 0, 0, 0 | 0, 0, 0 | 0.26 s | 0.26 s |
| the five rounds | 450 s | 92, 31, 3 | 79, 30, 0 | 5.39 s | 4.07 s |
| memory and swap full | 160 s | 41, 39, 2 | 53, 38, 0 | 5.35 s | 4.80 s |

* **The part repaired.** The driver took a page for a buffer only while the free count was above the min watermark. The faults of programs take frames below it, down to the reserve, so under such a load the free count stays at the mark, and a new buffer waited for a moment above it. In a slowed guest 1397 such waits took over a quarter second, and in every one the free count was above the reserve. After a batch of reclaim that made progress the driver may now take up to 32 pages at or below the mark, and none at the reserve. In that guest the longest wait of a buffer of 64 pages fell from 3.0 to 0.35 s in the median round.
* On the LENOVO the longest wait of gemforce for a new buffer's pages fell from 3.4 to 1.2 s in the rounds, and from 3.6 to 2.1 s with swap full. The longest gap fell in each round, to between 3.0 and 4.1 s from between 4.6 and 5.4 s. With swap full it is one run against one, and the difference may be chance.
* **The part left.** Gaps over 2 s are as many as before, most of them under 3 s, so the picture waits for something else as well. The driver's lock is not it: gemforce's batches on buffers it holds, which take the same lock, took 42 ms at most in 193,000 calls of the five rounds. Task 6804 found it in QEMU, below.
* A batch can still wait for seconds. Beside gemforce one of drawer's 1475 draws with a shadow took 1.0 s, where the longest was 16.4 ms before, and one batch of gemforce on a new buffer 2.4 s, where the longest in the rounds was 3.1 s before.
* In the rounds of both runs every gap over 2 s began in the first half minute, while gemforce took its memory. The picture then comes again by itself: in both runs no connection ended by itself, no call was refused, nothing drawn was wrong, and the compositor lived.
* The second run's verdict is FAIL, for its first look at the desktop alone, which saw no picture. The script ended that client after 4 s, and the desktop's wallpaper and panel began 4.3 s after the session opened. `proof.py` now waits 15 s there.
* Task 6793 neither brought the fault nor ended it. On the same morning, on the kernel without its change, two connections in a row had no new picture for over 5 s beside gemforce.
* The test asks more of memory than a program usually does: `pattern.c` draws each picture into a new buffer of 280 pages or more, so that every picture waits for new pages.

## What the pictures still waited for

Task 6804 looked for the part left in desktop guests of 8 GiB whose compositor draws with Mesa's crocus on the kernel's fake chip, as on the LENOVO on the real one. The pictures are blank there and every buffer is real. The guests had three processors' worth of time and a disk that writes 20 MB/s.

For each picture it sends, the remote desktop has the compositor copy the screen to a buffer of 1280 pages and read it through a map. Mesa releases that buffer and takes it again for the next picture. Two things made each picture wait:

1. **The buffer was purged between two pictures.** A released buffer is marked DONTNEED, and the first page any program lacked had the driver purge every one. The next picture took 1280 new pages, 32 after each batch of reclaim. In a round of 30 s the compositor waited 9 to 12 s so, and every buffer purged had been marked less than a second before.
2. **The map took a fault for each page.** The driver mapped one page a fault, and a fault reclaims first while memory is short, though the page is there already. That was another 9 to 13 s of a round. Linux's i915 maps the whole buffer in one fault.

The shrinker now leaves the buffers marked in the last 3 s, up to 1/512 of memory, to its last pass, and a map's first touch takes and maps the whole buffer. Three guests with the change beside three without, in the same minutes, two rounds of 30 s each:

| Kernel | Pictures in a round | Gaps over 1 s, six rounds | Over 2 s | Longest |
|---|---|---|---|---|
| without | 41 to 64 | 64 | 8 | 7.0 s |
| with | 78 to 94 | 7 | 3 | 3.7 s |

* The first two pairs ran before the change also covered a sleeping GPU and a map of a buffer without pages. The third pair had all of it.
* Leaving the buffers does most of it, since a buffer kept is mapped already. The whole map alone did about half. A turn larger than 32 pages gave fewer pictures, 31 against 126 in two rounds, and is not in the change.
* **What is left** comes once in a loaded round, in its first seconds, while the load takes the last free pages. Every program then sleeps in reclaim at its faults. In the gap of 3.7 s the desktop's connection to the client, a process that had just begun, slept some 2.4 s so, and the driver's waits were 0.7 s. In one of the three gaps over 2 s the free count was also at the reserve, below which neither a buffer nor a fault gets a page until writes to swap end; in the other two it was not.
* On the LENOVO both runs have eight times at the reserve in their logs, so task 6802 did not bring them. In four of the five rounds of the second run the longest gap holds one. The draw of 1.0 s above ran while the log has the free count there: a draw with a shadow needs a page when its shadow has gone. For gemforce's batch of 2.4 s the log has no time.
* **Again on the fix-up's branch,** `later/volume-study` from 953f8c600, in the night of 23 December, one guest beside one, four rounds of 30 s: 49 to 54 pictures in a round with the change and 31 to 38 without, 8 gaps over 1 s against 18. The compositor was found waiting in reclaim in 22 samples of a round with it and in 865 without.
* That night both guests also had two gaps of 5 s or more in every round, up to 8.9 s with the change and 12.1 s without, which the afternoon's rounds had not. The afternoon's own kernel had them too, 50 pictures beside 52 in the same minute, and its own scripts found them on the new kernels, so the branch did not bring them. The testing host ran up to eleven other guests that night; what of it made the gaps was not looked for. With the change the compositor and the connection were idle in them, and the pattern's program waited for the pages of its own new buffer.
* None of this has run on the LENOVO. `proof.py` on a trial boot would show it: the gaps of 2 to 3 s that follow each other in a round should go, and one pause a round stay.

`draw-wait/slow.sh` boots the guests and its verb `pictures` runs the rounds, with `gaps.py`. `trace.py` adds the kernel's log lines to a scratch tree, and `waits.py` reads from them what each picture waited for.
