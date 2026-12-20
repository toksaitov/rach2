# The request pool in case 2's hang

[Issue #6647](https://github.com/toksaitov/rach2/issues/6647), the block layer's share of [#6646](https://github.com/toksaitov/rach2/issues/6646): in task 6628's case 2 on the Lenovo, SSH stopped answering while the kernel logged `block: request pool: waiting for a slot: the device holds its share` several times in 50 ms for 50 minutes, beside every user page refused at the reserve. The question was whether the pool's slots drain when memory is at the reserve, or whether a request that holds a slot waits for memory that reclaim waits for the pool to free.

They drain. Nothing between a request's issue and its answer takes memory, no request stayed at the disk for a deadline's period on the Lenovo, and in the same case in QEMU the oldest request in flight was never older than 2 ms. The disk holds its share because a queue of short requests keeps it full. The hang is the memory side's, which #6646 holds. The wait line is now written at most once in five seconds, with the waits it stands for and the pool's state.

## The code

On AHCI, the Lenovo's disk (`ahci: found: 8086:9C03`, `nvme: none`):

* `req_take` takes the request's record and buffer before the request holds a slot: a frame of the DMA pool for a page, heap pages for more, or a copy of the frames' list for a read into frames. A refusal halves the request, down to a page, and a page takes the pool's one kept-back request, or waits for it with the line `no memory, and the reserved request is in use`.
* `ahci_submit` queues the request under the port's lock and starts it when the port is idle. The port uses one command slot; the interrupt finishes the active command (`ahci_finish_active`), reports it with `block_request_complete` and starts the next. A piece above 4 GiB on a controller without 64-bit addressing moves through a page of the DMA pool, taken once for its table entry and kept.
* `block_request_complete` marks the request done under the pool's lock, which frees its slot at once, before its caller runs, and wakes the caller and the pool's waiters. A read started without a waiter calls its completion there, which takes nothing.
* The swap writer copies a run into its own buffer, encrypted, and `block_request_flags` copies it again into the request's buffer. That second buffer is memory a write needs before it can free memory; the writer's requests may take from the reserve (`reclaiming`), and the kept-back request covers a page when even that is refused.
* Only a polled claim of the port (`ahci_claim`) stops the queue, until its command ends.

## The Lenovo's log

`/var/tmp/6628-case2/netconsole.log` on the testing host, the trial's boot from line 21423: 11,477 lines say the device holds its share, 11 that the pool is full, and none that the kept-back request is in use. No `request overdue` line appears, so every request was answered within 30 s. The lines ran from 2440 s to the log's end at 3030 s, 4,784 of them between 2700 and 2800 s.

## The reproduction

On the testing host on 20 December, 07:50 to 08:20 UTC+6, under KVM. The guest is task 6634's dry-run system ([memaccept-trial.md](memaccept-trial.md)) with the Lenovo's memory and disk: 16 GiB, four processors, the system disk on QEMU's AHCI controller in place of virtio, and a 16 GiB swap partition on that same disk, so that swap and `/data` share one device's share of the pool as `disk0p6` and `disk0p7` do on the Lenovo. Swap came on as `/dev/disk0p2, 16777212 KiB, priority 10, 1 runs, encrypted`, with zswap LZ4 at 20%.

* `dryrun.sh build` made `build/nix/memaccept.disk`. A sparse copy was grown to 32 GiB, `sfdisk --relocate gpt-bak-std` moved the backup table, `sfdisk --append` added a 16 GiB partition of type swap, and `mkswap -L swap -o OFFSET` made it an area.
* Copies of `dryrun.sh` and `tests/system/installed-desktop/run.sh` named that disk, the kernel under test and QEMU's gdb stub, and gave the disk as `-drive if=none,id=d0 -device ahci,id=ahci0 -device ide-hd,drive=d0,bus=ahci0.0`.
* `dryrun.sh in sh tools/lenovo/memaccept/accept.sh run -x rdp -c 2 -s 6 -k KEY -o OUT 10.77.0.2` ran case 2, and `dryrun.sh reboot` gave the second kernel.
* The pool's state was read through the gdb stub with `kernel.debug`: the live requests with their state and age, the port's active request and queue, and the pool's wait queue.

Run 1 is task/6647 at 438fd3afc, which has the new line; run 2 is the milestone head a27df1f89, which has the old one.

| | Run 1, 438fd3afc | Run 2, a27df1f89 |
|---|---|---|
| Case 2 | FAIL: no worker died, no kill; least touches of a worker in 5 s 934 | FAIL: no worker died, no kill; least touches 316 |
| SSH probes | 70 of 123 failed, the longest 10.03 s | 61 of 86 failed, the longest 10.04 s |
| PSI full | 258.8 s of 405 | 199.3 s of 363 |
| Wait lines | 16 in the 85 s of the stall's touching, standing for 116,617 waits, 1,365 a second | 52,894 in its 92 s, 575 a second and 773 in the busiest second |
| Answers | 6,703 a second, never fewer than 6,376 in a line's window | not counted |
| Longest wait for a slot | 113 ms; 1 to 43 ms in most windows | not counted |
| Oldest request in flight at a line | 2 ms | 0 ticks at the gdb sample |

* Both runs reproduce the Lenovo's hang as #6646 describes it: SSH timed out in the banner exchange, `tcp: accept: the backlog of port 22 is full` was logged, every user page was refused at the reserve, kheap was refused cache pages, and nothing was killed. Both machines came back when the load ended.
* The waits began with the load's touching, at 291 s in run 1, and ended with it: every line from then to the end says the device holds 8, all 8 in flight.
* Run 1's four gdb samples in the fill, from 201 to 253 s, found 1 to 4 live requests, each taken at most a tick before and the port's queue empty. At the first, three processors spun for the big lock, in reclaim and in a fault, while the fourth issued the swap writer's page. Three samples in the touching, at 361 to 371 s, found nobody asleep on the pool's wait queue.
* Run 2's sample in the touching, at 324 s, found 8 requests in flight, each taken in that tick, more in the port's queue behind the active one, and one processor in the serial port's transmit wait, writing a wait line.
* Neither run, nor the Lenovo, logged `no memory, and the reserved request is in use`, `request overdue` or a quarantine.

The figures are QEMU's, on a host other loops share, and one run of each kernel. The workers' least touches, 934 against 316 pages in the worst 5 s, are too few runs to credit to the line.

## What changed

`req_take` counts each wait for a slot and writes its line only when none was written in the last five seconds, as Linux's `printk_ratelimited` limits a message (`wait_log_due` in `rach2/sys/block/request.c`). The line gives the waits and the answers since the last line, the longest wait that ended in that time, and the waiting device's requests held, in flight and the age of the oldest, so that a disk that answers slowly can be told from one that does not answer:

    block: request pool: waiting for a slot: the device holds its share; 10264 waits and 33107 answers in 5036 ms, the longest wait 29 ms; the device holds 8, 8 in flight, the oldest taken 0 ms ago

## Left as it is

The AHCI driver uses one command slot, so the disk serves one request at a time, where Linux queues up to 32 on a disk with native command queueing. Under case 2's load in QEMU that held the device at its share for the whole touching; it bounds the rate of swap and file reads, and it does not stop a request from ending.
