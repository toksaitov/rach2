# What the journal costs a write

A volume with a journal leaves the batch of file writes out, and its commit writes the new data of every file in the transaction. Both were timed on 25 December 2026 in a guest whose disk moves 500 MB a second and takes 1 ms for a flush, with the kernel before ext4, 7c843e1bb7, on ext2, and that of 9fb401c78e on ext3, in turn with each other and with Linux 6.12.107 of the suite's guest. `write-cost/run.sh` boots one of them; `write-cost/writecost.c` says what each case does.

**Small writes are not slower as a whole.** Means of two rounds:

| Case | 7c843e1bb7, ext2 | with a journal, ext3 | Linux, ext3 | Linux, ext4 |
|---|---:|---:|---:|---:|
| 100,000 appends of 100 bytes: one write | 0.79 us | 0.94 us | 1.30 us | 0.66 us |
| the same with the sync | 108 ms | 111 ms | 137 ms | 75 ms |
| 4,000 new files of 3,000 bytes with the sync | 126 ms | 92 ms | 103 ms | 140 ms |
| 20,000 writes of 4 KiB over a file, with the sync | 812 ms | 534 ms | 70 ms | 81 ms |
| an append of 100 bytes with its `fsync` | 3.6 ms | 3.5 ms | 2.9 ms | 2.9 ms |

**A small append beside another file's `fsync` costs that commit one block.** The commit waits for the bytes of a file that grew inside its last block, which Linux's does not. For 300 appends of 100 bytes to one file, each before an append and `fsync` of another:

| | Writes for each | KiB for each | Median |
|---|---:|---:|---:|
| the `fsync` alone | 3.0 | 16 | 3.0 to 3.2 ms |
| beside the append, whose bytes the commit waits for | 4.0 | 20 | 3.1 to 3.6 ms |
| beside it, the bytes left to the write-back | 3.1 | 17 | 3.1 to 3.3 ms |
| the same on Linux, ext4 | 3.0 | 16 | 3.1 ms |

**An `fsync` beside a copy of 4 GiB waits longer.** It waits for the data the copy wrote since the last commit:

| | Median | Nine of ten within | The longest | The copy |
|---|---:|---:|---:|---:|
| 7c843e1bb7, ext2 | 8 ms | 10 ms | 15 ms | 7.6 s |
| with a journal, ext3 | 98 ms | 104 ms | 112 ms | 7.6 s |
| Linux, ext4 | 32 ms | 745 ms | 776 ms | 6.7 s |

The copy is as fast as before. Linux's ext4, which chooses a file's blocks only when its data goes out, has a shorter median than ours and by far the longer waits.
