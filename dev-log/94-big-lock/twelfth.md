# How the twelfth system is put together

The twelfth system is a kernel alone, over the eleventh, 216144a3e ([eleventh.md](eleventh.md)). It is `later/twelfth` and still open. A branch goes in when a second reader has said yes to it. Begun on 24 December 2026; times are UTC+6.

| Its parts, in the order of the merges | The reader's yes |
|---|---|
| `later/tenth-walk` e9744737b: one walk of a path in place of two ([one-walk.md](one-walk.md)) | 03:37 |
| One line in `arch_fill_words`: the fill's word stays out of the registers that change before its last read | 03:37, the reader's own remark |
| `later/ended-threads`: a fork waits while ended threads hold a quarter of the heap | asked for |
| `later/net-join` 7617cafe4: packets beside each other in the stack; the ath9k card, the wireless stations and vhost-net without the big lock | 03:50 for the first part, 03:52 for the others |
| `later/net-cards-gone`: the end of a tap's namespace waits for nothing | asked for |

## The walk's answers beside the tenth's

The reader of the one walk had one program ask 22 calls about each of 2,729 paths, on a tmpfs and on ext2, as root, as a user, in a closed directory, in a bind, in a mount and in a `chroot`. Of 60,050 answers on each, 72 differ from the tenth's. All are `stat`, `lstat` and `access` of a `..` after something that is no directory, such as `/dev/null/..`. The tenth answered with the directory. The walk answers `ENOTDIR` or `ENOENT`, as Linux 6.18.67 did in the same run.

Two differences from Linux are older than the walk and stay for the later list: `open`, `chdir`, `statfs` and `openat2` of `/dev/null/..` answer with the directory, and a link whose text ends in a slash opens the plain file it names. Linux says `ENOTDIR` to both.

## Ended threads fill the heap

The eleventh's journal has the fault: `clone` answers `ENOMEM` on a small guest with half of memory free. The record and the kernel stack of an ended thread wait for a grace period, and one kernel thread frees them all. A program that starts and ends threads faster than that thread frees them fills the heap's region, 256 MiB on a guest of 512. Linux's allocator sleeps in this place; this heap answers at once.

715057d47 counts the records that wait. A fork waits first, before it takes any memory, while they may hold more than a quarter of the region. The region is an eighth of memory above 2 GiB, so on a PC of 16 GiB some thousands of threads would have to wait at once before a fork does.

[eleventh/early-tid.c](eleventh/early-tid.c), with a note of `/proc/meminfo` every 200 ms, for 8 s at most on 512 MiB and four processors, once each:

| | Threads made | Most that waited | |
|---|---:|---:|---|
| The eleventh, x86-64 | 17,388 in 0.8 s | 4,582 | `ENOMEM` |
| With the bound alone, x86-64 | 234,981 | 1,026 | |
| On the twelfth, x86-64 | 197,946 | 944 | |
| On the twelfth, i686 | 151,468 | 2,002 | |
| On the twelfth, lock checker's | 135,983 | 1,012 | no report |

No signal was lost in the four runs with the bound.

## A wait inside the end of a namespace

A tap that a vhost-net device has tells the device when its network namespace ends. 2b6259c86 had that call wait for the turn of vhost-net's thread, and the wait gives the big lock up. The end of the namespace runs under the big lock because that lock keeps the device and the tap's record; in the wait neither was kept. A close of the vhost descriptor could then free the device while the wait still used its mutex. Or it gave the tap's record back, and the end of the namespace withdrew the interface again, or the next one made in that record.

a350e5c28 takes the wait out. The tap is marked before its interface is withdrawn, and a frame that the thread still has in hand meets the mark under `net_lock` and is refused with `EBADFD`. The device waits for the thread's turn where it lets the tap's descriptor go, and that descriptor keeps the record. The fault was found by reading. Rows in the host tests `tap` and `vhost_net` force both halves of it: two fail in each on 56f19c3de, and none with the repair.

ee57b12e2 is smaller. The thread gave the device's spinlock back only for a chain that held a frame, so a guest that offers chains too short for one kept interrupts off for a whole pass, by the code 128 chains of up to 1,024 descriptors.
