# The reading ahead's rule for waiting

[Issue #6887](https://github.com/toksaitov/rach2/issues/6887), 23 December 2026. The reader on `later/second-installation` at 26a331fd53 gave way more than 110 times and ended at its two-minute limit after an ordinary program had been started and closed on the LENOVO. With no program started it read all six lists in about 20 s. Those figures are loop m1's, from #6858. The rule had two faults. It took a few small writes for another program's work, which 9a73b4b5b repaired and the first half of this record measures. And it took a read that the kernel had started for the reader itself for another program's, which was the LENOVO's case; the second half has its cause, forced in a guest, and its repair.

## The guest of the small writes

On the MAC, x86-64 QEMU with four processors, 2 GiB of memory, a KRFFS RAM root and a scratch 640 MiB ext2 volume of 4 KiB blocks on virtio, limited to 100 MiB/s of reads. The guest kernel's source head was 96b352961bac. The top-level build refused its disk-space preflight (22 GiB available against 40 GiB), but its concurrent kernel build linked and passed the kernel check. Both readers were compiled statically against the ported musl with the x86-64 cross compiler, with `-O2 -Wall -Wextra -Werror`. The process ran with SCHED_IDLE, set by the guest's system call.

The volume held 120 files of 3 MiB each, filled with the same nonzero byte sequence and named in the list in order, with a separate file of 200 MiB. Before the reader started, a process opened each list file with POSIX_FADV_RANDOM and read 4 KiB at offsets 64 KiB, 320 KiB, and every 256 KiB thereafter. This put some of the file's pages and the first indirect block in memory before the reader opened it. Each row began in a new guest with the same volume in a private QEMU overlay. The reader's list names all 768 pages of each file. The initial half-second rest is outside its list's time.

Two sparse lists were tried first, with runs of 104, 17, 32, 8, 15, 32 and 22 pages across each file, and with twelve isolated pages from each file. Both completed without a pause (107 and 5 MiB read). For isolated pages after the first, the counts showed eight sectors for a 4 KiB read, with no writes or other sectors. The block map's allowance was sufficient in these cases. The ext2 read path does not change the access time on this kernel.

## The writes and the reads

For the writers' row a second process began 750 ms after the reader was started, wrote and fsynced 4 KiB at offset zero of another file, slept 100 ms, and repeated this 100 times. For the readers' row a second process began at the same time and read the separate 200 MiB file in 128 KiB calls. The latter also ran twice for each rule.

The traced original reader is c424f3cd0d. Its first pause beside the writer had one request in progress, 256 sectors read against 256 allowed, zero written, eight other sectors accumulated, and no lateness. All twenty unsuccessful rests then had no outstanding request and no lateness. Each half second registered 32 to 48 sectors read and 64 to 112 written, 96 to 160 in total. The old rule combined reads and writes and required a sum of at most 64, so even this writer of some 40 KiB/s of file data prevented the reader from resuming until the writer ended.

The new rule counts the two separately, permitting 64 read sectors in excess of the reader's own allowance and 256 write sectors within each half-second window. It resets the accounting each half second, so small transfers spread over many seconds cannot add up to a pause. A request in progress alone calls for an immediate 20 ms rest; if there is still activity at its end, the reader uses the longer rest. The 20 ms lateness rule is retained. The new summary counts pauses after opening a file as well as those after reading a chunk.

| Load | Rule | Read (MiB) | List (ms) | Pauses | Resting (ms) | Other process (ms) |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| Partial cache | Old | 360 | 3448 | 0 | 0 | |
| Partial cache | New | 360 | 3450 | 0 | 0 | |
| Small writes | Old | 360 | 13896 | 1 | 10547 | 10273 |
| Small writes | New | 360 | 3449 | 21 | 454 | 10303 |
| 200 MiB read | Old | 360 | 5865 | 1 | * | 2002 |
| 200 MiB read | New | 360 | 5887 | 1 | 2534 | 2002 |
| 200 MiB read, repeat | Old | 360 | 5863 | 1 | 2511 | 2003 |
| 200 MiB read, repeat | New | 360 | 5884 | 1 | 2532 | 2003 |

The asterisk marks the old summary's missed pause at the file open. Its trace had four unsuccessful half-second rests with about 100,000 sectors read and zero written. In the new rule's two 200 MiB rows, the first pause was at the end of a chunk, with one request outstanding, 256 read sectors against 256 allowed, no writes and no lateness. The short rests detected 4,352 and 4,864 sectors of the other process, followed by four unsuccessful half-second rests each. The 200 MiB reader's time was the same to the millisecond in each pair.

In the new writer row all 21 pauses were for a request in progress, with no lateness and at most eight accumulated other read sectors and 56 write sectors; none required a longer rest. The pauses were 21 out of 2,880 chunks. Both processes completed with status zero in all rows. All guests powered off. No suite ran and no kernel, file system or installed system was changed.

## The reader's own request

Loop m1 then ran the traced readers on the LENOVO beside Chromium, and its figures are on the issue. In Chromium's list the rule of c424f3cd0d gave way 117 times and did not finish, and that of 9a73b4b5b5 gave way 147 times and took 68.6 s. 111 of the 117 pauses and 138 of the 147 found one request in progress and not a sector read or written since the last look, and in 44 and 47 of the rests that followed the disk read exactly 256 sectors.

That request is the kernel's reading ahead for the reader. A program that reads a file through an ordinary descriptor leaves a mark on the first page of the last window read ahead. `POSIX_FADV_RANDOM` stops the reading ahead at a page that memory lacks (`fc_sync_ra`, rach2/sys/mm/filecache.c) and not at a marked page in memory (`fc_get`, `fc_async_ra`): a read that meets the mark starts the next 32 pages and marks the first of them. The reader's next piece is those 32 pages, found in memory, with a mark, and so on to the end of the file. By its source Linux does the same, since `page_cache_async_ra` does not ask for the random mode, so the kernel stays as it is.

[guest.c](read-ahead-rule/guest.c) and [run.sh](read-ahead-rule/run.sh) force it on the testing host: x86-64 QEMU under KVM, 4 processors, 4 GiB of memory, the kernel of 0202ecb6f, and an ext2 volume on virtio held to 100 MiB of reads a second. An ordinary descriptor reads the first MiB of each file and is closed; then the reader reads the files whole. Nothing else uses the disk.

| The files | Rule | Read in the time | List (ms) | Pauses | Of them one request in progress, nothing read |
| --- | --- | ---: | ---: | ---: | ---: |
| One of 360 MiB | c424f3cd0d | 176 MiB | 119823, stopped | 120 | 114 |
| One of 360 MiB | 9a73b4b5b5 | 30 MiB | 119900, stopped | 232 | 225 |
| One of 360 MiB | new | 360 MiB | 9770 | 4 | 0 |
| 120 of 3 MiB | c424f3cd0d | 23 MiB | 119136, stopped | 119 | 119 |
| 120 of 3 MiB | 9a73b4b5b5 | 46 MiB | 119858, stopped | 230 | 230 |
| 120 of 3 MiB | new | 360 MiB | 6794 | 4 | 0 |
| 120 of 3 MiB, read 4 KiB at a time to 0 to 31 pages past the MiB | c424f3cd0d | 25 MiB | 119632, stopped | 125 | 125 |
| The same | 9a73b4b5b5 | 49 MiB | 119307, stopped | 241 | 237 |
| The same | new | 360 MiB | 7389 | 5 | 0 |

Of the rests of the older rules, 1,028 of 1,035 saw exactly 256 sectors read and no request in progress, which is the signature of the LENOVO's.

## The new rule

After a read of its own that finds a request in progress, or more sectors read than it asked for, the reader looks again each millisecond until one has passed with no request in progress. Until the request ends, 256 sectors beyond what it asked for count as its own, and after that none do, since the reader asks for nothing meanwhile. It rests for half a second at a time, as before, when the others' sectors pass the allowances, when a request is still in progress after 20 ms, or when a read or a sleep ends 20 ms late. This took the place of the 20 ms rest of 9a73b4b5b5, whose end saw the reader's own 256 sectors.

The first look alone cannot tell the reader's request from another's, so the credit alone would have hidden a program that reads no more than the reader does. The millisecond without a request is what shows such a program.

All the pauses left in the new rule's rows above, and in those of runs with no marks, are of the lateness rule: the testing host's load was 23 to 53, and a guest's thread of the idle class then ends a read or a sleep late. In eight guests alone, over whole files, sparse runs, runs of 1 to 16 pages and pages touched through a mapping, 28 of 28 pauses were late ones. The wait for its own request costs the reader 2.6 ms for each 128 KiB of a marked file, 7.3 s for the one of 360 MiB.

Two wider forms were tried and left out: 512 sectors for a short run, which can start two windows, and the block of the file's map that a window reaches before the reader does. Neither changed a pause in the guest.

## Beside another program

The other program begins 200 ms after the reader's first read, and the reader reads the 120 files whole. The last column is what the disk read for others than that program while it ran, less the same count in a guest without the reader: what the reader read beside it.

| The other program | Rule | Its time (ms) | Without the reader (ms) | The reader read beside it (MiB) |
| --- | --- | ---: | ---: | ---: |
| 200 MiB from start to end | c424f3cd0d | 2039 | 1935 | 0.1 |
| | 9a73b4b5b5 | 2245 | 1935 | 0.1 |
| | new | 2004 | 1903 | 0.1 |
| | new, marked files | 1964 | 1903 | 0.0 |
| 1 GiB from start to end | new | 10200 | 10150 | 0.1 |
| | new, marked files | 10150 | 10150 | 0.0 |
| 128 KiB at 800 places, 2 ms apart | c424f3cd0d | 2576 | 2695 | 0.1 |
| | 9a73b4b5b5 | 2423 | 2695 | 0.1 |
| | new | 2130 | 2318 | 1.7 |
| | new, marked files | 2146 | 2318 | 0.7 |
| 4 KiB at 4,000 places, 1 ms apart | c424f3cd0d | 6480 | 6299 | 0.0 |
| | 9a73b4b5b5 | 6249 | 6299 | 0.0 |
| | new | 5604 | 5622 | 0.5 |
| | new, marked files | 5538 | 5622 | 0.3 |
| 4 KiB written and synced 100 times, 100 ms apart | c424f3cd0d | 10355 | 10477 | 0.0 |
| | 9a73b4b5b5 | 10479 | 10477 | 332.9 |
| | new | 10226 | 10180 | 331.0 |
| | new, marked files | 10246 | 10180 | 214.5 |

* A program that reads from start to end stops the reader within one piece of 128 KiB, with marks and without.
* One that reads a piece, computes and reads the next can pass for the reader's own request for some pieces: 0.7 to 1.7 MiB of the reader's, up to fourteen pieces, went between its 800. It was no slower.
* The guests of a load ran at the same time, one of them without the reader. The new rule's rows are of its last form and ran some minutes after the older rules', so they have a guest without the reader of their own.

An earlier form of the guest showed the writer 1.5 s slower beside marked files. That was the guest's: its init printed the reader's trace to the serial console while the writer still ran. While the reader read, each write took the 1 to 3 ms that it takes alone. The guest now prints when both have ended.

## Not checked

* The LENOVO with the new rule: one traced login beside Chromium is asked for on the issue.
* Linux: its part in this record is its source.
* A volume in fragments, a SATA disk's queue, and i686.
* No suite ran, and no kernel, file system or installed system was changed.
