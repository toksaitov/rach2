# Logins over 3 s with the disk's command queue

Task 6875 asked why the memory acceptance's case 1 failed twice on the LENOVO without `rach2.noncq`, by one login each, 3.06 s and 3.25 s where 3 s is the limit, and passed with it, 963 logins of at most 2.20 s.

**It is not the disk's order of service, and the word does not prevent it.** In a guest made to match, with a drive that serves strictly in order, the worst case for the queue, 14 of 196 logins took over 3 s with the queue once memory ran short, and 16 of 173 with the word. What a login waits for then is a processor and the big lock, since the kernel's own work takes nearly all four processors, and the LENOVO's record of each second says the same. The LENOVO's own counts, one or two logins beside none, are within chance. No change of the block layer or the driver came out of this.

## The LENOVO's records

Three runs of 23 December, all times UTC+6: the first and the second with the queue, the fourth with `rach2.noncq`; the third's records were not read.

* **The counts do not tell the two ways apart.** One login of 959 over 3 s beside none of 963 comes by chance in 50 of 100 cases, and two of 1,826, with both timers of the second run, in 43. None in 963 still allows a true share of 0.31%, three logins a run.
* **3.25 s, the second run.** It began 11 minutes into the case, before the filler. The disk did 4 reads in it, nothing had gone to swap since the boot, and 4 GB were free. 30 to 38 threads were ready on the 4 processors, which were idle for 0.01 s together. Two machines timed logins in that run and more recorders ran.
* **3.06 s, the first run.** It is the last login of the first minute in which reclaim wrote to swap. That minute is slow in both ways: the median login took 1.99 s with the queue, of 30, and 1.52 s with the word, of 22, where it had taken 1.34 and 1.24 s from the filler to the first write and took 1.20 and 1.19 s after. The first run also began 14 minutes after its boot, after three kills and 7.4 million pages sent to swap, and the fourth on a fresh boot. No record of each second exists for the first run.

The fourth run has one, of the processors, in hundredths a second of the four's 400, and of the disk:

| Part | User | System | Idle | Threads ready | Reads, writes a second | Login, median |
|---|---|---|---|---|---|---|
| before the filler | 114 | 265 | 20 | 29 | 124, 232 | 0.73 s |
| the filler, to the first write to swap | 48 | 349 | 3 | 26 | 56, 26 | 1.24 s |
| the minute of the first writes | 49 | 351 | 0 | 30 | 110, 178 | 1.52 s |
| after it | 95 | 304 | 1 | 28 | 87, 74 | 1.19 s |

Over the 483 logins from the filler on, a login's time goes with the system time in it, correlation 0.57, and with the threads ready, 0.33, and not with the disk's reads, -0.19.

The `busy` milliseconds of the disk in these records are each caller's whole wait added up, its wait for a processor included, and do not say how busy the disk was.

## The guests

[`queue-logins/`](queue-logins) holds them. `turns.py` boots one guest at a time, in turn with the queue and without it, on one disk image with the installed system and 8 GiB of swap behind it, both on one AHCI disk as on the LENOVO. The guest has 4 GiB and four processors, held together to 1.3 of the testing host's so that a login takes about what it takes on the LENOVO. `slowdisk.c` serves the disk with the times of a drive: a read takes 0.16 ms and its bytes at 500 MB/s, a write 0.05 ms and its bytes at 100 MB/s, after the LENOVO's own 94 MiB/s written and 175 MiB/s read by four readers (task 6703's soak). It has two orders of service:

* `pass` runs up to eight reads at once beside the write.
* `fifo` runs one command at a time in the order they came, the worst a queue can do to a read: one that meets swap's write waits for all of it, up to 10 ms for 1 MiB.

The LENOVO's drive lies between them; which is nearer was not measured.

A round makes a login every 2 s for 70 s, `true` as root by SSH, while 36 threads compute and change their maps and four threads fault in pages of the system's files. After 10 s a program sweeps 1.5 GiB that do not fit, and the writes to swap begin. `trace.patch`, task 6704's brought to this tree and for a trial build alone, gives each login's processes and what they waited for.

The run of 08:05 to 08:32 made four boots of two rounds each way, on the drive that serves in order, with the testing host's load at 26 to 46. No login failed. Each pair is before the first write to swap and from it on.

| | Queue | `rach2.noncq` |
|---|---|---|
| Logins | 68, 196 | 84, 173 |
| Median | 0.68, 1.61 s | 0.77, 1.81 s |
| 99% | 1.63, 4.55 s | 3.25, 4.91 s |
| Longest | 1.63, 5.06 s | 3.25, 5.01 s |
| Over 1 s | 14, 155 | 23, 162 |
| Over 2 s | 0, 63 | 2, 67 |
| Over 3 s | 0, 14 | 1, 16 |
| Median of each round with memory short, s | 1.20 to 2.73 | 1.45 to 4.27 |
| System time, 1/100 s a second of the 130 it may use | 61, 103 | 67, 109 |
| Waits for the big lock, all processors, ms a second | 1063, 1874 | 1246, 1964 |
| Threads ready | 41, 47 | 42, 48 |

With memory short:

| | Queue | `rach2.noncq` |
|---|---|---|
| kswapd, 1/100 s a second | 24.7 | 29.3 |
| Pages written to swap a second | 2363 | 1404 |
| Swap's writes, KiB each | 479 | 165 |
| A file read's wait, mean | 6.5 ms | 10.6 ms |
| of it in the driver's queue | 0.02 ms | 6.4 ms |
| of it at the drive, behind a write | 0.3 ms | none |
| Processes of logins that waited for the disk at all | 51 of 968 | 107 of 861 |
| the longest of them, in all | 0.29 s | 0.83 s |

* **The two ways differ by no more than chance.** The logins of one round share the host's load, so whole rounds are judged: dealt anew, their medians lie as far apart in 26 of 100 cases, and here the word is the slower.
* **A login slows once the writes begin, either way, and not by the disk.** Its median goes from 0.7 to 1.6 s and from 0.8 to 1.8 s, as on the LENOVO in the same minute. The median process of a login waited for no read. An sshd-auth lived 268 ms before and 576 ms after with the queue; its wait for a processor went from 51 to 116 ms and for the big lock from 18 to 50 ms, and the rest is its wait for the login's other processes, which are held up alike.
* **Reads wait less with the queue.** With the word a read waits in the driver for the write before it, 6.4 ms on average. With the queue it goes to the drive at once, and even a drive that serves in order held it for 0.3 ms on average behind a write. The 6 ms left are the guest's own, from the drive's answer until the reader's processor has run.
* **The queue lets reclaim write more.** Swap took 1.7 times the pages a second. On the LENOVO it was half as much again. kswapd took no more time for it here, so the LENOVO's 26 hundredths beside 16 to 19 are not explained.

## What Linux does

Read in 6.18.67:

* A SATA disk has one hardware queue, so it gets the mq-deadline scheduler (`elevator_set_default`, block/elevator.c:744-760). Reads that wait there go before writes, which wait for at most two turns of reads (`writes_starved`, block/mq-deadline.c:37). That orders what has not been sent. What the drive holds, the drive orders.
* Writeback throttling cuts the writes in flight when no read of a window ends within 2 ms on a drive without a spindle (`latency_exceeded` and `wbt_default_latency_nsec`, block/blk-wbt.c). Swap's writes are exempt from its lower limit for background writes: `REQ_SWAP` takes the full depth (`get_limit`, lines 533-551). So Rach2's 128 KiB pieces follow Linux's aim and not what Linux does for swap.
* Rach2 gives the drive less to put before a read than Linux does. The swap writer has one request in flight, of at most 1 MiB, and a read waits in the driver only when all eight tags are taken, when it shares a sector with a write in flight, or behind a flush, which both systems send alone.

So no read needs a turn it does not get. Swap's writes in pieces of 128 KiB on a queued disk too, the smallest change that could shorten a read's wait, could win back at most the 0.3 ms above, on the worst drive. It was built and not measured, and there is no branch `later/queue-logins`.

## Cold starts

`starts.py` boots the same system on the drive that runs up to eight reads at once, where the queue can gain most, six times each way in turn, on the kernel of 8f015e035 without the trace. After each boot it starts three programs of which nothing had been read. thunar and mousepad only load their libraries and end; Firefox draws a page into a picture.

| | Queue: median, range | Reads, sent beside another | `rach2.noncq`: median, range |
|---|---|---|---|
| Boot, init to systemd's end | 12.2 s, 8.9 to 12.4 | 5616, 1828 | 10.0 s, 8.4 to 12.8 |
| thunar | 0.39 s, 0.29 to 0.53 | 352, 44 | 0.35 s, 0.30 to 0.42 |
| mousepad | 0.05 s, 0.04 to 0.09 | 30, 0 | 0.05 s, 0.04 to 0.10 |
| Firefox | 7.8 s, 6.0 to 9.8 | 2886, 690 | 8.4 s, 6.5 to 10.5 |

No gain shows; each pair is within chance. A start reads one thing after another: of Firefox's reads 24% had another beside them, of thunar's 13%, of mousepad's none. A read that runs beside another saves at most the other's time, some 0.2 to 0.3 ms, so the queue could save Firefox at most 0.2 s of 8. What the queue is worth is the shorter wait of reads beside swap's writes, above, and the rate of many readers at once (task 6663).

## Limits

* The guests' times are the guests'. Holding the processors also stops one that has a lock, so the waits for the big lock are longer than on the LENOVO, and only the comparison counts.
* The load is a stand-in, and the disk a model.
