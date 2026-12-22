# The kernel heap's region on 4 GiB

On a guest of 4 GiB the first start of a large program that installs itself filled the kernel heap's region, 508 MiB, with 1.2 GiB of memory free, and the heap refused socket buffers and connections: the buffer cache held half the region and gave nothing back. kswapd now takes clean buffers back while less than a sixteenth of the region is free, until an eighth is, down to half the cache's limit or, when that is more, the dirty buffers and an eighth of the limit.

[heap.py](heap.py) makes the fault certain: it fills the buffer cache by writing a file, then the heap by making empty files in a tmpfs, whose nodes the heap holds. On the guest of 4 GiB, whose region is 130,048 pages with 4,096 kept as a reserve:

| Load of 250,000 files | Before the change | After it |
|---|---|---|
| Buffers, pages | 65,024 throughout | 65,024 at the start, 43,134 at the end |
| Heap taken, pages | 125,844 at the first refusal | 117,739 at most in the readings |
| Files made before the first refusal | between 100,000 and 150,000 | all, and 90,000 more |
| Requests refused | more than 760 | 0 |
| Memory free | 3.1 GiB | 3.1 GiB |

* The longest hold of the big lock while kswapd took 32,630 buffers back was 123 us, in 2,068 holds (`/sys/kernel/debug/mem_lock`), and the passes took 51 ms in all.
* With the region short and the cache down to what it keeps, kswapd used 0.07 s of processor time in a minute, and 0.19 s in a second run.
* With `vm.dirty_ratio` at 95 and the flusher off, so that 51,381 of 65,024 buffers were dirty, kswapd took 5,636 clean ones and left 59,388. The minute after took 0.01 s of its processor time. Its longest run under the big lock in the kernel was 81 us; the longest hold by the clock, 2.9 ms, was the host's, which had the processor for 2.8 ms of it.
* On i686 with 1 GiB, a build of `utils` and of the kernel on Rach2 itself left the cache at 13,340 buffers with either kernel, and a file of 300 MB written after it at 30,933. The heap was never short, so the change took nothing.
* A cache with nothing to give wakes kswapd no more. On a guest of 1 GiB with 224 MiB of tmpfs nodes in the heap, no buffers, 100 file pages in use and the free count 40 frames above the low watermark, kswapd took 100 turns in 10 s, one for each wake, threw out 21,500 file pages and saw 21,200 read back, on i686 and x86-64 alike. Without the heap's change, and with the wake kept to a cache that has buffers to give, each count is 0. The rules that choose a victim read those counts.

The first versions let kswapd cut the cache to 16 buffers. With 500,000 files in the tmpfs all that was left was dirty and belonged to the loop device under the root image. Each miss wrote one back, which takes the lock of the image's file, whose holder waited for a buffer, and systemd, the journal's writer and the write-back thread hung for more than 120 s. The cache now keeps half its limit, above the fifth of it that may be dirty by default. That alone hung in the same way with 200 MiB dirty under a `vm.dirty_ratio` of 95, where kswapd took every clean buffer, so the dirty ones are counted. With that load and three writers, the writers finished one round each in 170 s before the repair, and 37 each in 200 s after it. With the dirty buffers counted too they finished 20 each in 200 s and nothing hung; one run of each does not say whether the second is slower.

What this leaves open: the cache keeps a quarter of the region or more, so with the rest held by others the heap still refuses requests, whatever memory is free, as it does past 340,000 files here.
