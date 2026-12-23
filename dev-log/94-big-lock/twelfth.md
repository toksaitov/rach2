# How the twelfth system is put together

The twelfth system is a kernel alone, over the eleventh, 216144a3e ([eleventh.md](eleventh.md)). It is `later/twelfth` and still open. A branch goes in when a second reader has said yes to it. Begun on 24 December 2026; times are UTC+6.

| Its parts, in the order of the merges | The reader's yes |
|---|---|
| `later/tenth-walk` e9744737b: one walk of a path in place of two ([one-walk.md](one-walk.md)) | 03:37 |
| One line in `arch_fill_words`: the fill's word stays out of the registers that change before its last read | 03:37, the reader's own remark |
| `later/ended-threads` e4332165b: a fork waits while ended threads hold a quarter of the heap | 03:57 |
| `later/net-join` 7617cafe4: packets beside each other in the stack; the ath9k card, the wireless stations and vhost-net without the big lock | 03:50 for the first part, 03:52 for the others |
| `later/net-cards-gone` ee57b12e2: the end of a tap's namespace waits for nothing | 04:03 |
| `later/net-cards-held` b3afc4b7a: an ended tap's descriptor goes before a ring takes another tap | 04:07 |
| `later/exec-commit` e5e9f426a: an `execve` commits without the big lock | 03:59 |
| `later/net-join` 0f47e4500: `bkl/tick` counts apart the calls that ran under the big lock | 03:59 |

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

The reader of these two found what a350e5c28 had left. The device kept the ended tap's descriptor, so it took none for the tap that a ring was given next. The program's close of that tap then gave its record to the next interface, under a frame that the thread still had in hand. b3afc4b7a lets the ended tap and its descriptor go before the new one is looked at. Its row of the host test `vhost_net` fails without it; the frame's part was found by reading.

ee57b12e2 is smaller. The thread gave the device's spinlock back only for a chain that held a frame, so a guest that offers chains too short for one kept interrupts off for a whole pass, by the code 128 chains of up to 1,024 descriptors.

## The commit of an execve without the big lock

Its author's record is in [processes.md](processes.md). The reader looked for whoever reads what the commit writes and counts on the big lock for it, and found nobody. The address space and the marks of the PI futexes change under the thread's own lock, credentials under RCU and `exec_update_lock`, POSIX timers under `timer_lock`, handlers and pending signals under `sig_lock`, the stack's limit under the list lock. The leader's id and alarm move in one hold of the big lock.

One fault beside it is older and stays for the later list. A request of io_uring remembers its thread by the address of the record (`owner` in `io/uring/async.c`), and only an `execve` cancels a thread's requests. When the thread has ended and a new one gets the same record, the new one's `execve` cancels the old one's request. Found by reading, not seen.

## Checks of the joined head

Each ran once on the head that has every row of the table above but b3afc4b7a, on four processors with the disks in memory. With b3afc4b7a, c1c3c670b, the first two rows ran once more.

| | x86-64 | i686 | Lock checker's, x86-64 |
|---|---|---|---|
| The kernel links | yes | yes | yes |
| 10,145 paths, asked beside renames and at rest | 0 wrong | 0 wrong | 0 wrong, no report |
| Names and mounts raced, 15 rows | right | right | right, no report |
| Names raced on ext2, then `e2fsck` | 0 failed, clean | not run | 0 failed, clean |
| Timers and sleeps raced | none lost | not run | none lost, no report |
| Writes and flushes of the two counted loads | 22 and 11, 4,996 and 2,186, as on the eleventh | not run | not run |
| 2,400 programs run beside readers of `/proc/PID` and a tracer | 0 bad | not run | 0 bad, no report |
| `execve` calls that fail after the guard | 810,013, 0 wrong | not run | 409,726, 0 wrong |

The host tests `bkltimer`, `proc_ref`, `fd` and `process_timer` link there and pass, and `tap` and `vhost_net` with b3afc4b7a. Not run: a real wireless card, vhost-net in a guest, a desktop, the suites.
