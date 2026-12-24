# The reading ahead's rule for waiting

[Issue #6887](https://github.com/toksaitov/rach2/issues/6887), 23 December 2026. The reader on `later/second-installation` at 26a331fd53 gave way more than 110 times and ended at its two-minute limit after an ordinary program had been started and closed on the LENOVO. With no program started it read all six lists in about 20 s. Those figures are loop m1's, from #6858. The rule had two faults. It took a few small writes for another program's work, which 9a73b4b5b repaired and the first part of this record measures. And it took a read that the kernel had started for the reader itself for another program's, which was the LENOVO's case; the second part has its cause, forced in a guest. The first repair of that, fa2b85f7ed, hid the reads of a program that makes one every few milliseconds, as loop a found, and was not installed. The reader that took its place asks for its pages and reads none, so that nothing is read for it that it has not asked for; it is in the last part, from "What that rule hid" on.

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

[guest.c](read-ahead-rule/guest.c) and [run.sh](read-ahead-rule/run.sh) force it on the testing host: x86-64 QEMU under KVM, 4 processors, 4 GiB of memory, the kernel of 0202ecb6f, and an ext2 volume on virtio held to 100 MiB of reads a second. An ordinary descriptor reads the first MiB of each file and is closed; then the reader reads the files whole. Nothing else uses the disk. "New" is the rule of fa2b85f7ed here and in the next two sections.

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

## The rule of fa2b85f7ed

After a read of its own that found a request in progress, or more sectors read than it asked for, the reader looked again each millisecond until one had passed with no request in progress. Until the request ended, 256 sectors beyond what it asked for counted as its own, and after that none did, since the reader asked for nothing meanwhile. It rested for half a second at a time, as before, when the others' sectors passed the allowances, when a request was still in progress after 20 ms, or when a read or a sleep ended 20 ms late. This took the place of the 20 ms rest of 9a73b4b5b5, whose end saw the reader's own 256 sectors.

The first look alone cannot tell the reader's request from another's, so the credit alone would have hidden a program that reads no more than the reader does. The millisecond without a request was to show such a program, and does not when the program rests longer than that between two reads.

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

## What that rule hid

Loop a put a harder load beside the reader: a program that reads 128 or 48 KiB at places of a file whose map is in memory and rests 10 or 20 ms after each, and one that faults as often on a mapping of such a file. Each has one request at a time, of at most 256 sectors, which is over long before the next. A look that found it took it for the reading ahead that a mark starts, and a look that did not found nothing, so the reader never stopped. The same guest, with the kernel of 5abdd7f231, the 120 files whole and none of them in memory:

| The other program | The reader read beside it (MiB) | Pauses | A mean call (ms) | The same without the reader (ms) |
| --- | ---: | ---: | ---: | ---: |
| 128 KiB, 20 ms apart, 250 times | 276.1 | 1 | 1.26 | 0.46 |
| 48 KiB, 10 ms apart, 500 times | 83.7 | 1 | 0.59 | 0.38 |
| Faults, 20 ms apart, 250 times | 330.0, the list to its end | 0 | 1.44 | 0.39 |

An allowance cannot tell the two apart, since a program's read and a window that a mark starts are the same request to the disk. The reader has to leave the marks alone instead.

## The rule that only asks

The reader asks for each piece with `POSIX_FADV_WILLNEED` and reads no page itself. `filecache_willneed` (rach2/sys/mm/filecache.c) starts the reads of the pages that memory lacks, follows no mark and leaves none, as `force_page_cache_ra` does on Linux (mm/readahead.c). The call does not wait for the file's data, so the reader looks at the disk counts, and sleeps 100 us between two looks, until no request is in progress, and makes its next request then. Whatever the disks read beyond the last request is another program's. The allowances, the half-second rests and the 20 ms are as before.

Two facts of the kernel shape the count:

* A request leaves the number of those in progress just before its sectors are counted (`block_request_flags` and `req_end_async`, rach2/sys/block/request.c). When a look finds no request and fewer sectors than the reader asked for, it looks once more before it believes that memory had the others.
* A block of a file's map is 8 sectors, and 256 only when it follows the block read last (`fill_run`, rach2/sys/fs/bcache.c), as the first block of the map's second level does. The earlier rules allowed 256 for each, which hid a read of another program's at every 4 MiB of a file.

These ways were looked at in the source and set aside:

* An allowance that a later request pays back, which was loop a's idea. What a mark brings into a hole of a list is never asked for, and the six lists have 2,634 holes, so the allowance would need a limit in time again.
* Reading each run backwards, which meets a mark only at the run's end. Half of the 5,990 runs end at a hole or before the file's end, where the window that starts is in no list.
* The faults of a mapping. A fault reads the 128 KiB around it, and counts as a miss of the file (`misses`, rach2/sys/mm/filemap.c), after 100 of which no program's fault reads around in it.
* Asking what memory has. `cachestat` refuses a file that the account neither owns nor may write, as on Linux; `mincore` tells here which pages the process has mapped; and `preadv2` refuses `RWF_NOWAIT`.

With nothing else on the disk no list had a pause, in one guest each with that kernel:

| The files | Read of each before | Asked for (MiB) | List (ms) | The same with fa2b85f7ed (ms) |
| --- | --- | ---: | ---: | ---: |
| 120 of 3 MiB, whole | nothing | 360 | 3504 | |
| | the first MiB | 360 | 2150 | 6794 |
| | the first MiB and 0 to 31 pages, 4 KiB at a time | 360 | 2005 | 7389 |
| One of 360 MiB, whole | the first MiB | 360 | 3492 | 9770 |
| 120 of 3 MiB, seven runs of 8 to 104 pages | the first MiB | 107 | 260 | |
| | a page at some places of a mapping | 107 | 726 | |
| 120 of 3 MiB, runs of 1 to 16 pages | the first MiB and 0 to 31 pages, 4 KiB at a time | 87 | 391 | |

Beside another program, which begins 200 ms after the reader's first request, the reader gave way in every row but the last two, at the other's first request, or after 72 sectors of the one that reads 4 KiB, and went on once the other had ended. The times are those of the other program: the whole, a mean call and the longest, with the reader and without it.

| The other program | With the reader (ms) | Without (ms) | The reader read beside it (MiB) |
| --- | ---: | ---: | ---: |
| 128 KiB, 1 ms apart, 1,500 times | 2012, 0.24, 3.0 | 2232, 0.35, 5.3 | 0.1 |
| 128 KiB, 2 ms apart, 800 times | 1877, 0.24, 3.9 | 2021, 0.38, 5.7 | 0.1 |
| 128 KiB, 5 ms apart, 400 times | 2144, 0.25, 3.8 | 2267, 0.49, 15.6 | 0.2 |
| 128 KiB, 10 ms apart, 300 times | 3152, 0.36, 7.8 | 3168, 0.42, 2.2 | 0.2 |
| 128 KiB, 20 ms apart, 250 times | 5123, 0.35, 7.0 | 5158, 0.46, 8.2 | 0.1 |
| 48 KiB, 10 ms apart, 500 times | 5213, 0.29, 4.3 | 5262, 0.38, 2.7 | 0.1 |
| Faults, 10 ms apart, 400 times | 4194, 0.34, 4.3 | 4194, 0.34, 0.6 | 0.1 |
| Faults, 20 ms apart, 250 times | 5127, 0.35, 3.9 | 5141, 0.39, 2.5 | 0.1 |
| 128 KiB in the file's order, 10 ms apart, 300 times | 3093, 0.16, 4.9 | 3073, 0.10, 1.8 | 0.1 |
| 200 MiB from start to end | 2004, 1.25, 19.8 | 1904, 1.19, 5.3 | 0.1 |
| 4 KiB at 4,000 places, 1 ms apart | 5334, 0.20, 3.1 | 5323, 0.20, 4.2 | 0.9 |
| 128 KiB at 800 places, 2 ms apart, the map not in memory | 2011, 0.38, 22.5 | 1952, 0.33, 6.4 | 0.1 |
| 128 KiB, 20 ms apart, marked files | 5133, 0.38, 2.5 | 5158, 0.46, 8.2 | 0.1 |
| 128 KiB, 20 ms apart, the list of seven runs | 5118, 0.33, 1.6 | 5158, 0.46, 8.2 | 0.0 |
| 128 KiB, 10 ms apart, the list of runs of 1 to 16 pages | 3114, 0.27, 0.4 | 3168, 0.42, 2.2 | 0.0 |
| 4 KiB written and synced 100 times, 100 ms apart | 10172, 1.56, 6.6 | 10135, 1.14, 5.1 | 330.0 |
| The same, marked files | 10158, 1.42, 6.6 | 10135, 1.14, 5.1 | 194.7 |

* The last two rows are the small writes that the allowance of 9a73b4b5b lets pass, and the reader ended its list beside them without a pause.
* What still hides another's reads: as many sectors of a piece as memory had, the open of a file, whose reads count for nobody, and 64 sectors in each half second.
* In guests that timed the calls, a request took 63 to 183 us, the wait for a block of the map included, a look 14 to 19 us and a sleep of 100 us 168 to 170. `posix_fadvise` runs under the big lock, which a read of an ext2 file does not. How much of its time holds the lock was not measured.
* While the testing host was busy, two of those three guests had one pause of the lateness rule each. The rows above had none.

## On the LENOVO

23 December, 19:57 to 20:01 (UTC+6), on a trial of the kernel of 50164a188. `login.py` of [the start measurement](start-profile.md) logged its test account in with the service held back and every file of the lists out of memory, and ran the reader by hand with its trace: once alone, and twice with Chromium started one second after it. All six lists, 1.92 GiB, ended in each run.

| | The lists (s) | Pauses | Resting (s) | Chromium's window (s) | Drawn (s) |
| --- | ---: | ---: | ---: | ---: | ---: |
| The reader alone | 11.4 | 2 | 3.0 | | |
| Beside Chromium | 15.9 | 3 | 8.5 | 2.57 | not known |
| Beside Chromium, again | 14.8 | 4 | 7.0 | 2.51 | 2.86 |
| Chromium with no reader | | | | 2.71 | 3.02 |

* The reader gave way at Chromium's first reads, after 264 sectors of them and after 184, and went on when they had ended. At each of the nine pauses others had passed an allowance, and none was late.
* In the first run beside Chromium the network applet's password dialog came up over the finished window and stayed, and the picture taken for the finished one had it. The last two rows were run with the applet held back.
* By `bkl/calls` the reader's 18,900 requests held the big lock for 0.70 s when it was alone and for 0.68 s beside Chromium, 37 us each, and waited 0.6 and 7 ms for it. Chromium alone makes 149 such calls, of 0.8 ms in all. The longest hold was not read.

## Not checked

* Linux: its part in this record is its source.
* A volume in fragments, a SATA disk's queue, and i686, for which the program was only compiled.
* No suite ran, and no kernel, file system or installed system was changed.
