# Fix-up 2026-12-24-nineteenth

The nineteenth install is the last of the fix-up of release 5abdd7f231. It brings a kernel without the one big lock: every call, interrupt and thread runs under locks of its own part, as in Linux. It also repairs older faults, some of which lose data on the installed system. It follows the eighteenth install. The seventeenth and the eighteenth have no record of their own, so this one covers all that changed since the [sixteenth](2026-12-24-sixteenth.md). Times are UTC+6 on 24 December 2026.

It is installed on the LENOVO since 21:47.

## Commits and digests

* BASE is `1772d1a36`, the eighteenth install. Master was `767e3375c`, the same tree.
* `7c843e1bb7`, the head of `later/lock-out`, is the commit that was installed. Master takes no merge commits, so it has the same tree as `06f1eddb7`, 379 commits after `767e3375c`.
* Its kernels, linked alone from the committed tree: x86-64 `51d73722785a127719faacb60b22df034d7d42f2d6cf776b7e657297676ea6bc`, 5,089,136 bytes, and i686 `3e5cdfdf2a36eb0485938139cea94e4d3ac214cdbdfffd061198d4a0efbf035e`. They name `7c843e1bb769`.
* Its system: `/nix/store/z3c1raabk9dqpi1n2382h5nan0kqhl4d-nixos-system-rach2-27.05pre-git`. It differs from the eighteenth's in 24 paths, which require 95,672 KiB and 20,108 inodes; labwc and the RDP server were built again with the same files. The export is 25,803,352 bytes, SHA-256 `d3fa62eb9927b903d88b889092935ddb1547f796820fa6a9f981b4f9a31b9ef0`.
* The way back is `847qziigfndb8k3ja6cvigjm2wcjcysb` with kernel `b0e315086792`; the records for `undo` are in `/data/nixos/fixup-5abdd7f231-19/`.

## The install

By the manager's comment on #6970 at 21:51. The head changed twice after the first trial.

| Time | Step | Result |
|---|---|---|
| 20:54 to 21:01 | trial of `8eb392dcc`, kernel `d9b13848b15e` | passed: all six programs, a stick in memory, the text console and back, two guests |
| 21:23 | trial of `9efd40750`, kernel `51cadebec943` | passed: both network cards beside three readers of their counts, a network namespace's own loopback; first starts of Chromium in 2.64 s and Steam in 9.86 s |
| 21:44 | short trial of `7c843e1bb` | no failed service, the log clean, pings; the three ping calls answered in the first network namespace and refused with `ENETUNREACH` in a new one |
| 21:45:06 to 21:47:53 | install | healthy, no failed service; stops of 0.6 to 1.6 s; `e2fsck -fn` with status 0 on partition 6 after 67 s and on partition 3 after 9 s |
| 21:50:22 to 21:50:58 | the graphics card given to a small guest once and taken back, by `tests/assign/trial/trial.sh` | `card: result: pass`; the screen was away for 33 s; 128 new lines in the log, none of a fault |

## The seventeenth and the eighteenth install

| | Seventeenth | Eighteenth |
|---|---|---|
| On the LENOVO since | 10:52 | 12:05:36 |
| Commit | `5c358cd65` | `1772d1a36` |
| On master, the same tree | `b2c8beb03` | `767e3375c` |
| Kernel, x86-64 | `26902403799b` | `b0e315086792` |
| System | `k5hvs62b` | `847qziig` |
| Commits, and merges beside them | 38, 8 | 66, 23 |

[release-system.md](../92-apps/release-system.md) has the whole digests, the exports and the walk of each installation in a guest. Their journals are [seventeenth.md](../94-big-lock/seventeenth.md) and [eighteenth.md](../94-big-lock/eighteenth.md). By the manager's comments on #6899 at 10:53 and 12:08, no unit failed after either install.

* **The seventeenth** takes the mounts, the namespaces and the files of `/proc`, `/sys`, `/dev` and the control groups out of the big lock ([mounts.md](../94-big-lock/mounts.md), [proc-files.md](../94-big-lock/proc-files.md)).
* **The eighteenth** does the same for the kernel's threads, the timers, `openat2` and the network's interfaces, and gives each processor its own lists of free pages ([kernel-threads.md](../94-big-lock/kernel-threads.md), [net-devices.md](../94-big-lock/net-devices.md), [page-lists.md](../94-big-lock/page-lists.md)).

Older faults that they repaired. The sixteenth has all five, and the seventeenth still has the last three:

* **`umount` answered 0 with a file still open on the disk,** which stayed mounted out of sight, above all where a service had a copy of the mount, `ed488e602` and `5c358cd65`.
* **A `sync` or a power off passed over a mount that was being unmounted,** `9a5f39c04`.
* **`umount` answered 0 before the disk was written,** when the flusher or another program still wrote to it, `139556c83` to `445258f5e`.
* **A block kept the mark of a write that had failed on another device,** so that a removed file's last name could leave the disk before its new name arrived, `e4901946d`. It takes a failed write and then the loss of that device in the same boot.
* **A `fork` sought its page directories past every free page below them,** and took ten times as long in a guest with 1 GiB of single free pages, `510e05a4c`.

On the LENOVO, by the manager's comments of 10:25 to 11:16 on #6899 and #6936:

| | Before | With the parts of the eighteenth |
|---|---:|---:|
| Big lock held in a later start of VS Code, ms | 218 | 70 |
| The same for IDEA | 56 | 18 |
| The same for Steam | 179 | 156 |
| Four processes that map, touch and unmap 16 pages at once, us a turn | 81.0 | 55.5 |
| Four that `fork`, end and wait at once, us a turn | 247 | 248 |

The first three rows compare the seventeenth with `8fabc7a4a`, the last two the sixteenth with `f60dd7523`.

## Changes

From the eighteenth to `7c843e1bb` there are 341 commits, and 133 merges that join their branches. The figure of races in the table is of those that were forced, once with the protection and once without. Where nothing else is said they ran on x86-64, i686 and the lock checker's kernel.

| Part | Card | Page | Races |
|---|---|---|---|
| Names, places, opens and watches | #6934 | [places.md](../94-big-lock/places.md) | on the page |
| System V, message queues, scheduling, io_uring | #6938 | [last-reads.md](../94-big-lock/last-reads.md) | 35; 26 of 28 protections fail when left out |
| FAT, exFAT, the overlay, FUSE | #6939 | [other-volumes.md](../94-big-lock/other-volumes.md) | 17 |
| Reclaim, swap, memory policies | #6940 | [reclaim.md](../94-big-lock/reclaim.md) | 13 |
| Graphics and cameras | #6941 | [graphics.md](../94-big-lock/graphics.md) | 13; none on the Intel chip |
| KVM, VFIO, vhost | #6942 | [virtual-machines.md](../94-big-lock/virtual-machines.md) | 22; 3 of them on i686 |
| Processes, `/proc`, PCI functions, `reboot` | #6943 | [last-places.md](../94-big-lock/last-places.md) | 51 protections |
| KRFFS | #6945 | [krffs.md](../94-big-lock/krffs.md) | 24 |
| Extended attributes, file handles | #6946 | [xattrs.md](../94-big-lock/xattrs.md) | 13 |
| The syncs and the flusher | #6947 | [syncs.md](../94-big-lock/syncs.md) | 9 protections |
| The table of the disks | #6948 | [disks.md](../94-big-lock/disks.md) | 14 |
| Copies and the page cache's calls | #6949 | [copies.md](../94-big-lock/copies.md) | 8 |
| Terminals, console, input | #6950 | [terminals-input.md](../94-big-lock/terminals-input.md) | 32 |
| seccomp and eBPF | #6951 | [filters.md](../94-big-lock/filters.md) | 13 |
| Futexes with priority inheritance | #6952 | [futexes.md](../94-big-lock/futexes.md) | 12 |
| Small devices, ACPI | #6953 | [small-devices.md](../94-big-lock/small-devices.md) | 13 protections |
| Mounts, remounts and unmounts of volumes | #6954 | [volumes.md](../94-big-lock/volumes.md) | 18 |
| virtio's console and disks | #6955 | [virtio-locks.md](../94-big-lock/virtio-locks.md) | 22 protections |
| The last uses | #6958, #6959 | [last-calls.md](../94-big-lock/last-calls.md), [last-uses.md](../94-big-lock/last-uses.md) | 6 and 2 |
| The kernel's own shell | #6960 | [shell-end.md](../94-big-lock/shell-end.md) | 5 repairs |
| The lock itself, its counters and its marks | #6944 | [the-lock.md](../94-big-lock/the-lock.md) | 2 |

#6956 brought the tests, the tools, the Readmes and the manual to it. In debugfs `bkl/` is gone, and `calls` and `profile` are what is left of it.

**What it gave,** in guests: a start of the desktop took the lock 66,558 times at `cb4c4828b`, early in this work. At `d2eb39ca8`, just before the end, it took it 197 times, and now there is none. Under a shortage of memory with swap the lock had been held for 3.4 s of 4 (#6940). The [record of the whole fix-up](2026-12-23-leftovers.md#what-a-user-meets) has the starts of programs on the LENOVO beside Linux's.

### What reaches a disk

The requests to the disk, by kind, place and length in order, were recorded on the old and the new kernel and are the same for ext2, FAT32, exFAT and KRFFS: for the mounts at `7b64937f1`, for the syncs at `fcd68afc9`, for FAT and exFAT with their data at `691a40aad`, and for KRFFS on [its page](../94-big-lock/krffs.md). After those heads they were not recorded again; the commits that followed were read for it. These do differ:

* **A lazy unmount** writes the volume before it answers, also where a mount on it is still held or waits for a server, `b4d1eca6c` and `5bfda669f`.
* **A power off** waits 0.1 s at most for the last hold on a file just removed, and then marks the ext2 volume clean, `c9464d556`.
* **A volume whose write failed** stays read-only when a remount is under way, `24d9aea88`.
* **The buffer cache** looks for a clean buffer first in every case. A dirty block that the start of the system, or a fault on a disk's own device file, would have written at once can go with the next sync, `67c875f44`.
* **FAT and exFAT** let a directory be removed while a program holds it, as on Linux. Its clusters go at the last close.
* **A KRFFS root on a disk** keeps writers out before it is marked clean, and stays marked in use when a write does not end within 10 s, `c106b7a10` and `c0f38404d`. The bytes and their order are the same. An installed system does not start from one.

## Faults repaired

The installed eighteenth has these, by the pages and the comments of the cards. Forced means that the old code was seen to fail.

Data and files:

* **`umount` answered 0 with the disk unwritten** when a mount on that disk had been taken off lazily and was still held, or its FUSE server never answered: forced, 4 MiB lost in 6 of 6 for the second, `b4d1eca6c` and `5bfda669f`.
* **A store into a file mapped shared, beside reclaim, could give away another program's page:** forced on the eighteenth's code, wrong pages in 4 of 5 runs, `1f8db6002`. It takes a shortage of memory.
* **Each end of a child of a process with a `chroot` damaged the kernel's heap:** forced, a panic within 0.5 s of such children, `cd84e70f9`. The twelfth brought it, by the text of the closed heads: from `418411b5d` on the free of a name looks for a head before it, and the tenth's copy of a child's directories, `98c8669d4`, made none. `later/eighteenth-heap` has this repair and the one before it over the eighteenth. #6966 names the eighteenth's own kernel as the installed one, so that branch was not installed.
* **On FAT32 a `chmod` or `utimensat` of a directory reached by a child's `..` wrote 32 bytes over the child's entries,** `13f021083`.
* **A disk could have two writers, and a new stick could take the place of one pulled from under a swap area,** `609971b2f`.
* **A core file had holes where the program's pages were in swap,** and a forced read of such a page gave zeros, `1f8db6002`.
* **A `write` to a file of an overlay could answer 0,** `c81f89e10`.

Rights:

* **A user could run a set-id program with its rights although a `chmod` had just kept that user out,** `b55ff241f`.
* **The former owner of a device could still change its mode or ACL** just after root had given it to somebody else, `ba416b5fc`; and a `chown` in a user namespace could give the file to a third user, `f701835d9`.
* **A file of `/proc/PID` kept open showed the next process with that number,** `337790e25`.
* **A user in a network namespace of their own could ping out of it** by Rach2's own three ping calls, which asked nothing about the namespace: forced, the frames read on the wire on i686 and by both entries of x86-64, `7c843e1bb` (loop a, #6972). They answer `ENETUNREACH` there now, as a raw socket does.

Programs that wait or stop:

* **A thread that waits for a child could sleep for ever** beside another that waits too, `06d8873ce`.
* **A shared futex missed its wake once its page had been to swap,** `10e838c7a`.
* **A request of an io_uring outlived its thread,** and its waiter stood for ever, `5289095f2`.
* **`umount` or a remount was refused as busy for a file nobody had open,** `19c61ca8c`.
* **The release of the graphics card could write through a map that was gone,** which stops the kernel, `8eb392dcc`: forced on the fake card alone.
* **A read of a wired card's counts beside its unbind called address 0,** `c24fe8b71`: forced, the three kernels stop within 0.5 s without it, and with it none does in 200 rounds each ([net-devices.md](../94-big-lock/net-devices.md)). The eighteenth brought this one, with `3f5abbbb6`, and master `767e3375c` has it.

Each page has the rest under its faults. Those of the new code that its readers found before the join are there too.

## Checked

In QEMU on the testing host, with the disks in memory, each once unless a line says otherwise.

* **`7c843e1bb`:** the kernels for x86-64, i686 and the lock checker link. The installation was walked whole by UEFI in a guest, from the eighteenth's system: `load` 4 s, `trial` 23 s, `commit` 108 s, `back` 23 s. `e2fsck` found nothing on either volume, and after `back` the slots, the menu, the profile, the record and `grub.cfg` were as before. The check that gives the graphics card to a small guest once and takes it back passed with the fake chip at `9efd40750` (loops s and d, #6966 and #6965).
* **`8eb392dcc`:** the release of the graphics card beside a `GEM_CLOSE`, on the fake card: a page fault in the kernel without the repair, none with it, on the three kernels.
* **`334f344b5`,** over which `8eb392dcc` changes `i915_handoff.c`, one Readme and three host tests:
  * `runtime` of ext2cut, x86-64: passes, 6,010 power cuts, 1,252 of them after each write.
  * The lock checker's kernel over the whole system: 0 reports. On x86-64 the installed desktop with a login, its usual programs, 15 types of file system, three KVM programs and a power off; on i686 the small system with a login on the console and over SSH, TinyCC, some 30 programs and the same types.
* **Host tests:** all 376 that build on the testing host link. 251 ran at heads from `12991c9c5` on, and pass. The host tests `drm_prime`, `drm_vblank` and `i915_handoff` were brought to the present order of the locks.
* **Each part:** its races, its loads and the answers of its calls, as its page says, at the head it was merged from.
* **Virtual machines:** `tests/kvm/trial/trial.sh` passes, nested, on the plain kernel and the lock checker's at `84bf11d56` (loop s, #6957).
* **The LENOVO:** a trial start of `0bad72d9e` passed, by the manager's comment on #6950 at 16:11. It has the disks' table, FAT, exFAT, the overlay, FUSE, reclaim, graphics and the terminals. The trials of the last heads are under [The install](#the-install).

Second readers of the last part, by eye:

| What | Who |
|---|---|
| The scheduler, the entries, the timers | loop m, no fault, #6961 |
| `mm/`, `procfs.c`, `ahci.c` | loop s, no fault, #6962 |
| The drivers | loop v, one fault, repaired in `8eb392dcc`, #6963 |
| `netdev.c`, rtl8168, ath9k and the wireless stack, most files whole | loop m, one fault, repaired in `c24fe8b71`, #6967 |
| The rest of ath9k, and the rate and region code | loop s, no fault that stops the kernel, #6974 |
| The network calls and the network below them, `netconsole.c` and the packet programs' maps and interpreter | loop a, no fault that stops the kernel, #6968 and #6973 |
| `ipc/` and `io/`, io_uring among them | loop v, no fault, #6969 |
| `tap.c`, `vhost_net.c`, `virtio_net.c`, `e1000.c` and `rtl8139.c` | loop v, one fault, not repaired in this install, #6975 |
| The commits on the way to a disk | the manager and the chat, by the comments on #6934, #6944, #6947 and #6954 |

## Not checked, owed to the next end

* The suites as a whole, `tests/run style` and the review by Codex. None ran, by the rule for a fix-up.
* 125 of the 376 host tests. Loop d gives one pass of them two minutes and advises it before the trial (#6956 at 20:49).
* **More of this head on the LENOVO** than [The install](#the-install) has: virtual machines beyond the two guests of the trial and the one hand-over, the screen and the camera by [lenovo.sh](../94-big-lock/graphics/lenovo.sh), of which no comment names a run, and any long load.
* A real stick, a real swap area on a disk that fails, and virtiofs, which is only compiled.
* A second reader for the table of the disks, the overlay and FUSE.
* `mapped` of ext2cut on the eighteenth and on this head.
* The 19 power cuts of the installation, and `try` and `untry` with the values of the seventeenth, the eighteenth and this one.

What the [sixteenth install](2026-12-24-sixteenth.md) owed is still owed.

## Found and not repaired here

* **A record of `/dev/vhost-net` can be used after it is freed,** which can stop the kernel. A local program can reach it; no ordinary use of virtual machines does. Found by reading (loop v, #6975) and forced on the three kernels, wrong without the repair and right with it: `00668ee605` on `later/tap-gone`, the first commit of the next version.
* **A guest on the testing host stopped twice on 23 December,** and nobody knows why, #6923. Neither the hang of the kernel's own shell (#6960) nor the one at a power off that `b043fff30` repairs ([power-off-stop.md](../94-big-lock/power-off-stop.md)) explains it.
* **A USB camera that streams over a bulk endpoint stops** at its start or after a few frames, on the kernels before too ([graphics.md](../94-big-lock/graphics.md)).
* **After an unmount that answered 0 beside a program's long operation,** the disk is let go of only at the next change of the mounts. A `sync` asleep in a FUSE mount whose server is gone holds a plain `umount` of it for good ([places.md](../94-big-lock/places.md), Known corners).
* **An unlink of the console's file in pstore beside a record of the log** can leave that boot's record garbled or empty (loop d, #6956 at 20:49).
* **An append to a passthrough file of FUSE** goes to the size the server answers, where Linux takes the end of the file itself (#6948).
* **By reading alone, none seen:** four places in the drivers (#6963), a periodic calibration of the ath9k that can stay off after one that failed (#6974), last lines of the console over the network that can wait for the next record (#6973), a record freed twice when a software radio of root's goes during its CONNECT (#6967), and an `epoll_wait` with a timeout of 0 that can answer 0 beside another thread (#6969).
* **`sched_lock` is one lock for the run queues of all processors.** It is step 94-11 of the [plan](../94-big-lock/plan.md).
