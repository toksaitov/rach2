# The runs of #6631

[../reclaim-lock.md](../reclaim-lock.md#the-holds-this-issue-began-from) gives the sets and what they show. A row is one run of a case, in the order the runs of its set and kernel ended. Times are in ms. Reclaim and swap are the longest holds of `mem_lock`'s rows, reclaim's with the site of its longest interval; running time is the longest running time of a hold of any row, with its site, and over the most holds of one row whose running time reached 16 ms; any hold is `bkl_hold_max_us` with its entry where the run raised it past the boot's, about 320 ms; flush waits counts the waits of [flush-waits.txt](flush-waits.txt). 3651b4cb3 has no `mem_lock`, and a27e1cb86c's gives no running time.

| Set, kernel | Case | Reclaim | Swap | Running time | Over | Any hold | Flush waits |
|---|---|---|---|---|---|---|---|
| 1, head | bursts | 4.0 (outside) | - | 2.0 (memory.high) | 0 | - | - |
| 1, head | capacity-swap | 25.6 (lru) | 25.6 | 16.5 (lru) | 1 | - | - |
| 1, head | capacity-swap | 1537.0 (flush) | 3.3 | 1537.0 (lru) | 1 | 1537.0 (0 -1) | - |
| 1, head | capacity-swap | 15.7 (fc_lock) | 6.9 | 15.7 (direct) | 0 | - | - |
| 1, head | bursts | 966.8 (flush) | - | 4.4 (high-filecache) | 0 | 966.8 (0 -1) | - |
| 1, head | bursts | 4.0 (outside) | - | 3.8 (memory.high) | 0 | 367.9 (take 1) | - |
| 1, head | capacity-swap | 22.2 (lru) | 1.7 | 15.3 (direct) | 0 | - | - |
| 1, head | capacity-swap | 289.2 (flush) | 289.2 | 15.3 (lru) | 0 | - | - |
| 1, head | bursts | 996.2 (flush) | - | 9.9 (memory.high) | 0 | 996.2 (0 -1) | - |
| 1, head | bursts | 5.2 (high-lru) | - | 5.2 (memory.high) | 0 | - | - |
| 1, 3651b4cb3 | bursts | no mem_lock | no mem_lock | no mem_lock |  | - | - |
| 1, 3651b4cb3 | capacity-swap | no mem_lock | no mem_lock | no mem_lock |  | - | - |
| 1, 3651b4cb3 | capacity-swap | no mem_lock | no mem_lock | no mem_lock |  | - | - |
| 1, 3651b4cb3 | capacity-swap | no mem_lock | no mem_lock | no mem_lock |  | - | - |
| 1, 3651b4cb3 | bursts | no mem_lock | no mem_lock | no mem_lock |  | - | - |
| 1, 3651b4cb3 | bursts | no mem_lock | no mem_lock | no mem_lock |  | - | - |
| 1, 3651b4cb3 | capacity-swap | no mem_lock | no mem_lock | no mem_lock |  | - | - |
| 1, 3651b4cb3 | capacity-swap | no mem_lock | no mem_lock | no mem_lock |  | 1000.3 (take 1) | - |
| 1, 3651b4cb3 | bursts | no mem_lock | no mem_lock | no mem_lock |  | - | - |
| 1, 3651b4cb3 | bursts | no mem_lock | no mem_lock | no mem_lock |  | - | - |
| 2, head, traced | bursts | 218.0 (flush) | - | 7.2 (memory.high) | 0 | - | 1, longest 229.5 |
| 2, head, traced | bursts | 356.5 (flush) | - | 7.5 (memory.high) | 0 | 356.5 (0 -1) | 3, longest 356.9 |
| 2, head, traced | bursts | 4.5 (memory.high) | - | 4.5 (high-filecache) | 0 | - | 3, longest 298.0 |
| 2, head, traced | capacity-swap | 273.0 (flush) | 44.1 | 27.6 (direct) | 1 | - | 8, longest 467.3 |
| 2, head, traced | capacity-swap | 55.2 (filecache) | 54.6 | 16.0 (lru) | 0 | - | 1, longest 120.9 |
| 2, head, traced | bursts | 3.6 (outside) | - | 2.6 (memory.high) | 0 | 2657.6 (128 54) | 2, longest 2657.1 |
| 2, head, traced | bursts | 3.6 (outside) | - | 3.1 (memory.high) | 0 | - | 0 |
| 2, head, traced | capacity-swap | 10.5 (fc_lock) | 2.0 | 10.5 (direct) | 0 | 341.0 (take 1) | 3, longest 854.5 |
| 2, head, traced | capacity-swap | 17.5 (lru) | 17.5 | 10.8 (direct) | 0 | - | 0 |
| 2, head, traced | capacity-swap | 50.3 (fc_lock) | 50.3 | 31.9 (direct) | 1 | - | 1, longest 839.2 |
| 2, 3651b4cb3 | bursts | no mem_lock | no mem_lock | no mem_lock |  | - | - |
| 2, 3651b4cb3 | bursts | no mem_lock | no mem_lock | no mem_lock |  | - | - |
| 2, 3651b4cb3 | bursts | no mem_lock | no mem_lock | no mem_lock |  | - | - |
| 2, 3651b4cb3 | capacity-swap | no mem_lock | no mem_lock | no mem_lock |  | - | - |
| 2, 3651b4cb3 | bursts | no mem_lock | no mem_lock | no mem_lock |  | - | - |
| 2, 3651b4cb3 | capacity-swap | no mem_lock | no mem_lock | no mem_lock |  | 2772.2 (take 1) | - |
| 2, 3651b4cb3 | bursts | no mem_lock | no mem_lock | no mem_lock |  | - | - |
| 2, 3651b4cb3 | capacity-swap | no mem_lock | no mem_lock | no mem_lock |  | - | - |
| 2, 3651b4cb3 | capacity-swap | no mem_lock | no mem_lock | no mem_lock |  | - | - |
| 2, 3651b4cb3 | capacity-swap | no mem_lock | no mem_lock | no mem_lock |  | - | - |
| 3, a27e1cb86c, traced | bursts | 9.4 (memory.high) | - | no bound |  | - | 7, longest 2516.4 |
| 3, a27e1cb86c, traced | capacity-swap | 57.1 (outside) | 57.1 | no bound |  | 471.2 (128 54) | 3, longest 1444.4 |
| 3, a27e1cb86c, traced | capacity-swap | 6.3 (lru) | 6.3 | no bound |  | - | 3, longest 139.0 |
| 3, a27e1cb86c, traced | capacity-swap | 2106.8 (memory.high) | 2106.8 | no bound |  | 2106.8 (0 -1) | 7, longest 2213.4 |
| 3, a27e1cb86c, traced | capacity-swap | 1625.7 (bcache) | 618.6 | no bound |  | 1625.7 (14 -1) | 15, longest 1929.7 |
| 3, a27e1cb86c, traced | bursts | 596.2 (memory.high) | - | no bound |  | 596.2 (0 -1) | 7, longest 3304.7 |
| 3, a27e1cb86c, traced | bursts | 3.0 (outside) | - | no bound |  | - | 0 |
| 3, a27e1cb86c, traced | bursts | 6.8 (outside) | - | no bound |  | - | 0 |
| 3, a27e1cb86c, traced | bursts | 3.0 (outside) | - | no bound |  | 1054.2 (128 54) | 7, longest 1952.6 |
| 3, a27e1cb86c, traced | capacity-swap | 10.8 (outside) | 4.9 | no bound |  | - | 8, longest 980.0 |
| 3, head x86_64, traced | bursts | 39.1 (memory.high) | - | 11.1 (memory.high) | 0 | - | 0 |
| 3, head x86_64, traced | capacity-swap | 39.5 (outside) | 23.2 | 14.9 (lru) | 0 | - | 0 |
| 3, head x86_64, traced | capacity-swap | 25.3 (kswapd) | 10.6 | 16.2 (bcache) | 1 | - | 0 |
| 3, head x86_64, traced | capacity-swap | 41.2 (lru) | 25.4 | 16.3 (lru) | 1 | - | 0 |
| 3, head x86_64, traced | capacity-swap | 88.1 (filecache) | 82.2 | 16.5 (fc_lock) | 1 | - | 0 |
| 3, head x86_64, traced | bursts | 31.1 (high-lru) | - | 13.6 (high-filecache) | 0 | - | 0 |
| 3, head x86_64, traced | bursts | 3.1 (outside) | - | 3.0 (memory.high) | 0 | - | 0 |
| 3, head x86_64, traced | bursts | 7.3 (memory.high) | - | 7.3 (high-filecache) | 0 | - | 0 |
| 3, head x86_64, traced | bursts | 50.7 (memory.high) | - | 5.3 (memory.high) | 0 | - | 0 |
| 3, head x86_64, traced | capacity-swap | 16.8 (lru) | 16.8 | 14.3 (memory.high) | 0 | - | 0 |
| 4, head, traced | bursts | 49.7 (flush) | - | 14.0 (high-filecache) | 0 | - | 3, longest 276.7 |
| 4, head, traced | capacity-swap | 280.8 (flush) | 14.5 | 14.5 (lru) | 0 | - | 6, longest 467.6 |
| 4, head, traced | bursts | 4.7 (high-lru) | - | 4.7 (memory.high) | 0 | - | 1, longest 209.8 |
| 4, head, traced | capacity-swap | 19.9 (fc_lock) | 19.9 | 12.3 (direct) | 0 | - | 1, longest 544.8 |
| 4, head, traced | bursts | 6.4 (high-filecache) | - | 6.4 (memory.high) | 0 | - | 2, longest 579.1 |
| 4, head, traced | capacity-swap | 127.5 (flush) | 16.4 | 31.4 (direct) | 1 | - | 1, longest 127.3 |
| 4, head, traced | capacity-swap | 19.6 (outside) | 5.4 | 10.6 (fc_lock) | 0 | 432.7 (128 54) | 3, longest 470.8 |
| 4, head, traced | bursts | 19.9 (unmap-file) | - | 4.4 (memory.high) | 0 | - | 2, longest 939.7 |
| 4, head, traced | capacity-swap | 22.7 (unmap-file) | 17.5 | 14.1 (direct) | 0 | - | 2, longest 346.5 |
| 4, head, traced | bursts | 441.6 (flush) | - | 11.0 (memory.high) | 0 | 441.6 (0 -1) | 4, longest 444.0 |
| 4, head, traced, APIC IPI | bursts | 443.7 (flush) | - | 10.1 (memory.high) | 0 | 443.7 (0 -1) | 5, longest 1320.3 |
| 4, head, traced, APIC IPI | capacity-swap | 420.1 (flush) | 420.1 | 420.1 (lru) | 1 | 420.1 (0 -1) | 2, longest 498.2 |
| 4, head, traced, APIC IPI | bursts | 5.6 (memory.high) | - | 5.6 (high-filecache) | 0 | - | 3, longest 213.6 |
| 4, head, traced, APIC IPI | capacity-swap | 33.1 (fc_lock) | 6.0 | 20.9 (direct) | 1 | - | 3, longest 727.9 |
| 4, head, traced, APIC IPI | bursts | 665.5 (flush) | - | 12.6 (memory.high) | 0 | 665.5 (0 -1) | 3, longest 1544.5 |
| 4, head, traced, APIC IPI | capacity-swap | 54.8 (fc_lock) | 16.6 | 10.1 (lru) | 0 | - | 1, longest 185.0 |
| 4, head, traced, APIC IPI | capacity-swap | 19.5 (lru) | 19.5 | 15.9 (fc_lock) | 0 | - | 4, longest 870.3 |
| 4, head, traced, APIC IPI | bursts | 3.6 (outside) | - | 3.4 (high-filecache) | 0 | - | 0 |
| 4, head, traced, APIC IPI | capacity-swap | 44.9 (outside) | 12.5 | 12.5 (direct) | 0 | - | 1, longest 50.0 |
| 4, head, traced, APIC IPI | bursts | 59.7 (flush) | - | 5.1 (memory.high) | 0 | - | 1, longest 53.8 |
