# How the fourteenth system was put together

The fourteenth system is a kernel alone, over the thirteenth, 596069cf3 ([thirteenth.md](thirteenth.md)). It is `later/fourteenth`, closed at 9de589278 on 24 December 2026 at 06:51, after closes at 28883a4b9 at 05:50 and at 6f41557f5 at 06:19; times are UTC+6. The LENOVO runs it since 07:09. It got it from the twelfth, 98295ec1a, since the thirteenth was taken back there at 06:22. A branch goes in when a second reader has said yes to it.

| Its parts, in the order of the merges | The reader's yes |
|---|---|
| `later/sysfs-lists` d7bbb3b78: a list for each directory of `/sys`, and the answers of CPUID and the sizes of the BARs kept from the boot | 05:12 |
| `later/removals-alone-read` 46d3dbf83: the removal of a name waits in the cache | 05:33, with two repairs; the repairs, 05:41 |
| `later/move-between-volumes` 8d33c96b4: a removal waits for the files its session gave other volumes | 05:48 |

The last two change what is written to a disk, and when.

## A removal that waits

Until now the removal of a name that the disk has was written at once, before the file's lower count or its free. A start of Steam removes some thousands of names, and each cost a write of a directory's block. Now the removal waits in the cache and the count or the free is ordered behind it. An `fsync`, a free that cannot wait, a new name in the same block or the write-back puts it on the disk. One start of Steam up to its window, the disk in memory, by the author's count:

| | The thirteenth | With the removals kept |
|---|---:|---:|
| Writes | 14,581 | 6,561 |
| MiB | 68.5 | 37.2 |
| Flushes | 369 | 373 |

A removed file or an empty directory can so be back, whole, after a power cut, for up to 35 s or until any program syncs. Linux's file systems do the same. It is the one thing a power cut can do that it could not before, and the owner said yes to it at 05:38. The other half of the branch it was taken from, a sync that writes its own file alone, stays out: with it a copied file could be missing although another program had synced since.

The reader found two faults, and 46d3dbf83 repairs both:

* **An `fsync` could forget a removal.** The mount kept the mark of the last removal that waits, and an `fsync` cleared it at its end. A removal that finished on another processor meanwhile, with an older mark, went with it, and the next `fsync` found nothing to write. The mount counts the removals and the written ones now.
* **A new name could go ahead of older ones.** A directory lets removals wait in one block at a time, and a removal in a second block wrote the first. It did so even when the first block's removals were on the disk already and a newer name stood in it, which so passed the names given before it. The first block is now written only for a removal that still waits.

Two rows of the host test `ext2` force them, the first with a second processor that the test plays inside the `fsync`. Both fail without the repair. The second row passed there too in its first form, since its new name had gone into the directory's last block and not into the one the removal had left; it takes the blocks the other way round now.

## A file moved between two volumes

A move to another volume is a copy and a removal. Each volume wrote when it liked, so the removal could reach its disk half a minute before the copy reached the other, and a power cut between them left neither. The removal of a file with bytes now waits until the other ext2 volumes have written what programs of the same session gave them. [vfs.Readme.md](../../rach2/sys/fs/vfs.Readme.md#moves-between-volumes) has the rule and [link(2)](../../man/man2/link.2) the caller's side.

The reader's questions were two:

* **Is anything learned before the wait used after it?** No. The removal lets go of every lock, waits, and then locks, looks up and judges everything again. Only the directory is kept, and the walk holds it.
* **Can the wait miss its wake, or an unmount wait for the removal?** No. An unmount that may still be refused is entered, and the removal writes there itself. One that has decided cannot turn back; it wakes the queue when its slot is empty, and nobody is left inside it.

Six moves between two ext2 volumes, three each way, were cut at once, 10 s later and after another program's sync. Each left the file whole on one of the two. The thirteenth lost it.

Every removal looks through the table of mounts for a volume that was given files. With many containers that is a long table under one lock; a count of such volumes would save the look. It stays for later.

## The bus that stood still

The fourteenth was closed at 28883a4b9 and opened again, since a restart of the thirteenth could take 175 s in place of 2: `systemd-logind` and the compositor did not end. The kernel of the hung guest, read from outside 8 s after `systemctl poweroff`, had its four processors idle and the big lock free. `systemd-logind` slept in `ppoll` for the answer to a D-Bus call, `dbus-broker` and PID 1 slept in `epoll_wait` with nothing on their ready lists, and no Unix socket in the system had an unread byte. So the message was in the broker.

`dbus-broker` sends one message with descriptors to a connection at a time. It asks `SIOCOUTQ` whether the receiver has read it, and else waits for the next `EPOLLOUT` of an edge-triggered epoll. Linux gives that edge whenever a message is freed (`unix_write_space`). c47c26293, in the thirteenth, gave it only at a receive that found the queue full, which one small message never makes. The connection then waited until its program itself sent something. Loop d found the place by reading, and showed with one message of 100 bytes that no edge came on any kernel with that change; Linux and the twelfth give it.

c47c26293 says that nobody waits for room at a queue that is not full, its rows in the host test check just that, and both of its readers let it pass. That holds for a thread asleep in a send, and not for a program at an edge-triggered epoll, which may wait until the queue is empty.

18bd2ac75 takes the change back whole. The same guest, each kernel once:

| Kernel | `systemctl poweroff` |
|---|---|
| `0838f347a7b2`, the thirteenth | over 120 s, in both of two runs |
| `21dc1c6c0460`, of 28883a4b9 | hung in the same place, stopped after it was read |
| 28883a4b9 with `unix.c` of 18bd2ac75 | 1.3 s |
| `later/unix-room-edge`, 953806c09 | 1.4 s |

The last is loop d's narrower form: each message that goes wakes the sender's pollers, and only a queue found full wakes the threads asleep in a send. It is right, and it joins no version: measured again on a quieter host it saves nothing against the change taken back, 12.5 us for a request and its answer in place of 12.3 (loop d, #6926 at 06:28).

## The record that nobody gave back

The third close is for a leak. An open walks without the big lock, and the walk leaves a record of the name it found, 512 bytes of the kernel's heap that also count their mount. `open_cached_file` gives the record to the description of an ordinary file. A device or a file of `/sys` is opened under the big lock by a walk of its own, and the first walk's record stayed where it was. So each open of `/dev/null` lost one, on the twelfth, the thirteenth and the fourteenth as closed at 6f41557f5, and none of their readers saw it. In a guest of 512 MiB the heap was full after some 500,000 opens, and the guest hung. On the LENOVO 2,000 opens took 1,140,832 bytes.

Loop a found it by counting `HeapUsed` in `/proc/meminfo` around the calls, and 6db14d872 gives the record back, in one line. The row `heap-tables` of `ofdprobe` checks it, and fails on the kernel before. Then loop a counted 76 kinds of call that take a path, on 51 paths: no other loses memory. Since then a walk of an install opens seven paths 20,000 times each and compares `HeapUsed` before and after.

## Checks

Each ran once in guests of four processors with their disks in memory.

| | c453e2e2b, before the moves | 3d21df68f, with the moves |
|---|---|---|
| Three kernels link | yes | yes |
| 10,145 paths, asked beside renames and at rest, on x86-64, i686 and the lock checker's | 0 wrong | 0 wrong |
| Names and mounts raced, 15 rows, on the three; names on ext2, on two | right; 0 failed | right; 0 failed |
| Timers and sleeps raced, on two | none lost, no report | none lost, no report |
| Writes and flushes of the two counted loads | 22 and 11; 4,668 and 2,193 | the same |
| `runtime` of ext2cut, seed 6315 | passes, 6,236 power cuts | passes, 6,200 power cuts |
| The host tests `ext2`, `open`, `ext2_reserve` and `corefile` | not run | pass |

The writer of both parts, loop d, ran power cuts besides: on 46d3dbf83 saves beside a large copy, moves, trees, names given again and many names, 30,291 cuts; on a join with the same tree as 3d21df68f Steam's container, `git commit`, moves and Steam's update, 25,783 cuts, and 4,000 files moved beside unmounts. None was wrong and none lost.

Two loops made the last join at the same time, and the two trees were the same to the byte.

## The kernel and the system

The kernels of the closed head: x86-64 `b198c44c16b8bf4f3b605acbb9101fd7ff77db41538d3205912e795d74f97c9f`, i686 `5fb3770ca8bb82ba86563081f96f44eafe8ba39bbf095b9d9c3453ab3cadad73`. The checks above ran on 3d21df68f, whose file system code is the same. `unix-hosttest` passes at 6f41557f5, and `ofdprobe` and the walk of the install at the closed head. [release-system.md](../92-apps/release-system.md) has the system and its twin.

`link(2)` changed, and yet the system came out with the thirteenth's path, since of the manual pages only those that `nix/system/default.nix` lists are among its sources. The sentence in `nix/Readme.md` that says so gives it a path of its own.

The branch of the removals had brought a change of `tools/flow/sweep.sh` along. A fix-up changes no process file, so 0523f38bc and 334e56790 take it out again.
