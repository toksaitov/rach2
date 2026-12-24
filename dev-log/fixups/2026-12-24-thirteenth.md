# Fix-up 2026-12-24-thirteenth

The thirteenth install of the fix-up of release 5abdd7f231 brings a kernel alone. A file copied with `cp` is whole on the disk before its source is removed, also when its name went out ahead of its last bytes. Files below an overlay, where Steam starts its programs, are read from memory. The calls on signals, ids and limits, and the network's netlink sockets, take no big lock. It follows the [twelfth install](2026-12-24-twelfth.md). Times are UTC+6 on 24 December 2026.

## Commits and digests

* BASE is `98295ec1a`, the twelfth install.
* `596069cf3`, the closed head of `later/thirteenth`, is the commit that was installed on the LENOVO at 05:45:39. Master takes no merge commits, so it has the same tree as `c69677924`.
* Its x86-64 kernel: `0838f347a7b258423e01498e6dbe064b971b2d14420ada7ff52cbed474863798`, 5,024,432 bytes. The i686 kernel, linked alone: `c8c0b5e48f8ef85df77894aa6c7c5ce18cf23bf35a5adaa99644f48389f4cb66`.
* Its system: `x2hpp7m5nla36ff4r0i11lvmdffwg07i`. The way back is `8hd7jxv24ij6084kj27wax9k4vkspqn4` with kernel `728ef883d329`; the records for `undo` are in `/data/nixos/fixup-5abdd7f231-13/`.
* The export of the new system is 10,941,000 bytes, SHA-256 `321fd434d1570d3f0353d83174e6d88911f2ed90ab85f66643f07bfee8add58e`. It has 5 new paths, which require 13,484 KiB and 1,084 inodes. No program differs.
* The installation's scripts are in [release-system](../92-apps/release-system/), with these values at `1cfe83ebd`; [release-system.md](../92-apps/release-system.md) describes them.

By the manager's comment on #6899 at 05:46, both volumes were clean after the install and all checks right.

## Changes

The install has 40 commits, and 19 merges that join their branches:

* **Files closed before a removal** (`later/twelfth-closed-bytes`): before the last name of a file goes, the files closed since the last such removal are written, each alone, and with more than eight of them the whole device. This is the one part that changes what is written to a disk, and when: it writes earlier.
* **Overlays** (`later/overlay-join`): names, pages and listings of an overlay come from memory. In a guest a `stat` below one took 939 ns in place of 5,038, and the start of a program 43 us in place of 91 (`dev-log/94-big-lock/overlay.md`, which comes with task 6921).
* **Signals, ids and limits** (`later/signals`): their delivery and their calls take no big lock, on x86-64, on i686 and for i386 programs ([signals.md](../94-big-lock/signals.md)).
* **Unix sockets** (`later/unix-calls`): a receive wakes the senders only when the queue was full.
* **Netlink** (`later/net-join-ports`): a socket is made, bound, read, polled and closed without the big lock.
* Two commits are tests and text: `1749d8663`, four host tests whose models were out of date, and `596069cf3`, the sentence of `nix/Readme.md` that gives the system a path of its own.

### On the LENOVO

Heads before the last joins ran there; the closed head's own times are not recorded.

* `1a37af15f`, by the manager's trial at 05:03: Steam below an overlay was drawn after 7.21 and 7.03 s. The seventh install took 11.25 and 11.48 s, Linux 7.28 and 7.40 s.
* `1749d8663`, by the manager's trial at 05:13, seconds until drawn. None is slower than on the twelfth:

| | First | Later |
|---|---:|---:|
| Steam | 10.36 | 7.89, 7.96, 7.88 |
| Firefox | 3.25 | 2.39, 2.35, 2.32 |
| Chromium | 2.73 | 1.38, 1.42, 1.45 |
| IDEA | 9.27 | 9.07, 8.68, 8.96 |
| VS Code | 4.34 | 3.94, 3.85, 3.85 |
| Blender | 2.20 | 1.34, 1.34, 1.36 |

## Older faults repaired

* **A power cut after `cp` and `rm` could take both files:** the end of a copy whose name had gone out before it, and bytes added to an older file, were still in memory when the source's removal reached the disk, `8afabb1be`.
* A SIGCONT between the take of a stop signal and the stop was lost, and the job stayed stopped, `cf6132603`.
* A handler with `SA_RESETHAND` could run for two threads, `118b1fcb6`.
* `setitimer` and `alarm` could report time left for a timer whose signal was sent, or none for one whose signal was not, `8d25d8935`.
* `getpgid` of a child that was being reaped answered 0 in a PID namespace, `66c73146f`.
* `rm -r` below an overlay left names behind, `761e35c15`, and a listing left out a name copied up since it began, `405fe0a8a`.
* A change of an extended attribute below an overlay did not take the upper file's lock, `d13ca4054`, and a fault of a private mapping there waited for the disk with interrupts off, `86adf7966`.
* A device's event in one container reached the `udevd` of another, `e331319e6`.

## Checked

In QEMU on the testing host, with the disks in memory, each once. The closed head's kernel is that of `433fd7458`, the head below it.

* On `433fd7458`: the kernels for x86-64 and i686 link, and the lock checker's for both. 10,145 paths asked beside renames, and names, mounts, timers and sleeps raced: 0 wrong, none lost, no report. `runtime` of ext2cut passes, 6,288 cuts. The programs of the signals on the lock checker's kernel for i686, and eight of the network's and the name spaces' calls on four kernels: pass, no report.
* On `1749d8663`: the programs of the signals, 32 runs each, on x86-64, i686, with i386 programs on x86-64 and on the lock checker's kernel: pass, no report.
* On `1a37af15f`: `runtime` passes, 6,218 cuts. The overlay's 33 guests and its two forced faults pass (loop m).
* On the LENOVO, with `1749d8663`: Ctrl-C and Ctrl-Z in a terminal are right, 300 programs ended by three signals in turn with none missed, and a timer of 10 ms gave 200 of 200 signals.
* The manager walked the installation by UEFI in a guest before the trial. Its times are not recorded.

A second reader read each part, by the comments of 24 December on #6899, #6897, #6921 and #6926:

| Part | Second reader |
|---|---|
| `later/twelfth-closed-bytes`, `0aa9d06ea` | loop v, 04:33, whose moved line `0610df846` loop d read, 04:47 |
| `later/overlay-join`, `715e12591` | loop m, whose two repairs loop s read, 04:22 |
| `later/unix-calls`, `c47c26293` | loops m and a, 04:28 |
| `later/signals`, `958060fe0` | loop s, 04:55 |
| `later/net-join-ports`, `e331319e6`, and the join of the signals, `029423934` | the manager, 05:11 |

## Not checked, owed to the next end

* The suites as a whole, the whole host tests, `tests/run style` and the review by Codex. None ran, by the rule for a fix-up.
* The 19 power cuts of the installation, by the owner's order.
* `try` and `untry` with these values.

What the [twelfth install](2026-12-24-twelfth.md) owed is still owed.

## Found and not repaired here

* **A restart or a power-off can take 175 s in place of 2,** and a sign-in can stand still. Since `c47c26293` a sender's epoll is no longer told of a message received, which `dbus-broker` waits for ([unix-sockets.md](../94-big-lock/unix-sockets.md)). A guest of this system hung at each power-off, three in a row, of which the one left to end took 136 s. At 06:22 the manager ordered the LENOVO back to the twelfth system. The fourteenth takes the commit back.
* **Each open of a device or of a file of `/sys` lost 512 bytes of the kernel's heap** and a count of its mount, as on the twelfth. 2,000 opens of `/dev/null` took 1,140,832 bytes on the LENOVO (the manager). A long run fills the heap and hangs. The fourteenth repairs it, `6db14d872`.
* **A file moved to another volume could be lost by a power cut,** since the removal could reach its disk half a minute before the copy reached the other. The fourteenth repairs it.
* One start of Steam writes 68 MiB until its window, where Linux's ext4 with its journal writes 12 (loop v, #6897 at 05:41). The fourteenth takes it to 37.
* `open`, `chdir`, `statfs` and `openat2` of `/dev/null/..` answer with the directory, and a link whose text ends in a slash opens the plain file it names. Linux says `ENOTDIR` to both.
* `PTRACE_INTERRUPT` of a traced thread that has ended answers `ESRCH`, on Linux 0.
* A request of io_uring remembers its thread by an address, which a later thread may have.
