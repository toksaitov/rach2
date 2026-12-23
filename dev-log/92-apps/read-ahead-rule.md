# The reading ahead's rule for waiting

[Issue #6887](https://github.com/toksaitov/rach2/issues/6887), 23 December 2026. The reader on `later/second-installation` at 26a331fd53 gave way more than 110 times and ended at its two-minute limit after an ordinary program had been started and closed on the LENOVO. With no program started it read all six lists in about 20 s. Those figures are loop m1's, from #6858. The cause of that run awaits a trace from the machine.

## The guest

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

## What remains

The guest forced the small-write stall and the competing read. It did not reproduce the succession of roughly one-second pauses after the program had closed on the LENOVO. The trace of the old rule, with RACH2_READ_AHEAD_TRACE set and its output in tmpfs, is requested from loop m1 on the issue. The repair is proved for the guest load above; its effect on that machine's particular fault remains to be measured.
