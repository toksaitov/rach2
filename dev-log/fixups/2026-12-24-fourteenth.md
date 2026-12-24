# Fix-up 2026-12-24-fourteenth

The fourteenth install of the fix-up of release 5abdd7f231 brings a kernel alone. It replaces the twelfth, since the thirteenth was taken back at 06:22 for a connection of the bus that could stand still, so it brings the thirteenth's changes too, without the one that did it. An open of a device no longer keeps 512 bytes of the kernel's memory for ever, as on both. The removal of a name waits in memory, so that a start of Steam writes half as much, and a file moved to another volume is whole on it before its source is gone. The directories of `/sys` are read from lists. It follows the [twelfth install](2026-12-24-twelfth.md) and the [thirteenth](2026-12-24-thirteenth.md). Times are UTC+6 on 24 December 2026.

## Commits and digests

* BASE is `98295ec1a`, the twelfth install.
* `9de589278`, the closed head of `later/fourteenth`, is the commit that was installed on the LENOVO at 07:09:24. Master takes no merge commits, so it has the same tree as `b7f758c06`.
* Its x86-64 kernel: `b198c44c16b8bf4f3b605acbb9101fd7ff77db41538d3205912e795d74f97c9f`, 5,032,624 bytes. The i686 kernel, linked alone: `5fb3770ca8bb82ba86563081f96f44eafe8ba39bbf095b9d9c3453ab3cadad73`.
* Its system: `khchrdbbbp4b25h8gw9kamg1bg337y9k`. The way back is `8hd7jxv24ij6084kj27wax9k4vkspqn4` with kernel `728ef883d329`; the records for `undo` are in `/data/nixos/fixup-5abdd7f231-14/`.
* The export of the new system is 10,941,152 bytes, SHA-256 `6b4068185d7020273a1b6b1d3ff848729226f25bd5f7290534a17eb0d823abdd`. It has 5 new paths, which require 13,484 KiB and 1,084 inodes. No program differs.
* The installation's scripts are in [release-system](../92-apps/release-system/), with these values at `bcf1c71ce`; [release-system.md](../92-apps/release-system.md) describes them.

By the manager's comment on #6899 at 07:10, both volumes were clean after the install, and the fallback of the machine's record is the twelfth.

## Changes

The install has 53 commits, and 24 merges that join their branches. Of these, 13 and 5 came after the thirteenth, whose record has the others, and of its changes the wake for room only at a full queue, `c47c26293`, is taken back. The journal, `dev-log/94-big-lock/fourteenth.md`, comes with task 6899.

* **The bus** (`18bd2ac75`): a receive on a Unix socket wakes the sender for room each time again, and not only at a full queue.
* **The record of a name** (`6db14d872`): an open of a device or of a file of `/sys` gives it back.
* **Removals** (`later/removals-alone-read`): the removal of a name waits in the cache until an `fsync`, a free that needs it on the disk or the write-back. This changes what is written to a disk, and when: it writes later. After a power cut a removed file may be back, whole, for up to 35 s after its removal. The owner said yes to it at 05:38.
* **Moves between volumes** (`later/move-between-volumes`): the removal of the source waits until the files its session put on another volume are on that one's medium. This writes earlier.
* **`/sys`** (`later/sysfs-lists`): each directory has a list of its entries, and the answers of CPUID and the sizes of the cards' memory are kept from the start.
* `28883a4b9` is a sentence of `nix/Readme.md` that gives the system a path of its own. Four commits put process files back to master's, or are tests and text.

### On the LENOVO

After the install, by the manager's comment on #6899 at 07:10: eleven stops took 0.8 to 1.9 s. Twelve later starts of Steam were drawn after 7.47 to 7.85 s. 120,000 opens of `/dev/null` left nothing in the kernel's heap.

## Older faults repaired

* **A connection to the bus could stand still,** in the thirteenth alone: a restart took 175 s, and a sign-in waited, `18bd2ac75`.
* **Each open of a device or of a file of `/sys` lost 512 bytes of the kernel's heap** and a count of its mount, on the twelfth and the thirteenth, until the heap was full and the machine hung, `6db14d872`.
* **A power cut could take a file moved to another volume,** on every system before: its removal could reach the disk half a minute before the copy reached the other, `a2a60d531`.

## Checked

In QEMU on the testing host, with the disks in memory, each once.

* On `9de589278`: the kernels for x86-64 and i686 link, and the lock checker's for x86-64. `ofdprobe` passes, and its new row, `heap-tables`, fails on `4df55670bc51`, the kernel before the repair.
* On `6f41557f5`: the kernels for x86-64 and i686 link, and the lock checker's for x86-64. The host test of the Unix sockets passes, and its new row fails with the thirteenth's code. A guest whose power-off took over 120 s on the thirteenth takes 1.3 s.
* On `3d21df68f`, whose file system code is the same: 10,145 paths asked beside renames, and names, mounts, timers and sleeps raced: 0 wrong, none lost, no report. Four host tests of the file system pass. `runtime` of ext2cut passes, 6,200 power cuts. Six moves between two volumes, the power cut at once or later: each file whole on one of them.
* On the twelfth with the repair, by loop a: 76 kinds of call that take a path, on 51 paths, 200 turns of each, on x86-64 and i686. No kind but the opens above lost memory, and with the repair none does.
* On joins with the same file system code, by loop d: 30,291 and 25,783 power cuts, 0 wrong and none lost.
* The walk of the installation by UEFI in a guest, by loop s, with the kernel that was installed, from the twelfth with the thirteenth as the fallback: `load` 2 s, `trial` 26 s, `commit` 108 s, `back` 24 s. Four stops of a whole system took 0.9 s each. Two walks with the kernel of `6f41557f5` passed too.

A second reader read each part, by the comments of 24 December on #6899, #6897 and #6926:

| Part | Second reader |
|---|---|
| `later/sysfs-lists`, `d7bbb3b78` | loop s, 05:12 |
| `later/removals-alone-read`, `46d3dbf83` | loop s, 05:33, who repaired two faults in it; loop d read the repairs, 05:41 |
| `later/move-between-volumes`, `8d33c96b4` | loop s, 05:48 |
| the bus, `18bd2ac75` | loop s took the change back that loop d and the manager had each traced it to, 06:12 and 06:15 |
| the record of a name, `6db14d872` | the manager, 06:49, and loop s, 06:57 |

## Not checked, owed to the next end

* The suites as a whole, the whole host tests, `tests/run style` and the review by Codex. None ran, by the rule for a fix-up.
* The 19 power cuts of the installation, by the owner's order.
* `try` and `untry` with these values.

What the [thirteenth install](2026-12-24-thirteenth.md) owed is still owed.

## Found and not repaired here

* While one program changes the sizes of files without any pause, some 100,000 times a second, a `creat`, `sync` or `fsync` on the same volume can wait for seconds, also on the thirteenth (loop d, #6899 at 06:00).
* A datagram socket gives its sender's edge-triggered epoll no event when a message is read, on any Rach2 kernel; Linux does. No program is known to wait for it (loop d, #6926 at 06:17).
* One start of Steam still writes 37 MiB until its window, where Linux's ext4 with its journal writes 12 (loop v, #6897 at 06:04).
