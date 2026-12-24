# Fix-up 2026-12-24-fifteenth

The fifteenth install of the fix-up of release 5abdd7f231 brings a kernel alone, over the fourteenth. Memory is unmapped, protected and moved, and files are mapped, faulted, cut and unmapped, without the kernel's one big lock, and each file in memory has a lock of its own. A block that several changes waited for is written once, so a start of Steam writes 25.3 MiB up to its window in place of 36.9. It follows the [fourteenth install](2026-12-24-fourteenth.md). Times are UTC+6 on 24 December 2026.

## Commits and digests

* BASE is `9de589278`, the fourteenth install.
* `b3ce548b3`, the closed head of `later/fifteenth`, is the commit that was installed on the LENOVO at 07:52:24. Master takes no merge commits, so it has the same tree as `561583d1d`.
* Its x86-64 kernel: `e221e800f2f95772c46f0862bf80911fd5a670fd65cecbf3735efed76e3e41d3`, 5,049,296 bytes. The i686 kernel, linked alone: `6dc9a11cebaa1a6bba11f617554a7b7af65767da920df9537a945aece635db63`.
* Its system: `9dr4wm1ii78a52wyzd25j34xf7mzy5cs`. The way back is `khchrdbbbp4b25h8gw9kamg1bg337y9k` with kernel `b198c44c16b8`; the records for `undo` are in `/data/nixos/fixup-5abdd7f231-15/`.
* The export of the new system is 10,941,312 bytes, SHA-256 `458af4edcb18a9a87b6e21ae25c8dc7dedc29f7010d4a43cbdefeecb7bf92f4e`. It has 5 new paths, which require 13,484 KiB and 1,084 inodes. No program differs.
* The installation's scripts are in [release-system](../92-apps/release-system/), with these values at `54a29a443`; [release-system.md](../92-apps/release-system.md) describes them.

By the manager's comments on #6899 and #6929 at 07:52 and 07:53, both volumes were clean after the install, every stop took under 2 s, and the fallback of the machine's record is the fourteenth.

## Changes

The install has 30 commits, and 14 merges that join their branches. The journal, `dev-log/94-big-lock/fifteenth.md`, comes with task 6899.

* **Attributes and memory** (`later/file-attributes-read`): a file's mode, owner, times and size change without the big lock on ext2, and the memory of a process is unmapped, protected and moved without it.
* **One write for a block** (`later/newest-image-row`): a block that others waited for is written once, with its newest state. This changes what is written to a disk: fewer writes of the same bytes, in the same order of what a power cut may find.
* **Datagrams** (`later/dgram-edge`): the sender of a datagram is told of room when the message is freed, as on Linux.
* **Mappings** (`later/mappings`): files are mapped, faulted, cut and unmapped without the big lock.
* **Files in memory** (`later/memory-files`): each file and directory of a tmpfs has locks of its own.
* `b3ce548b3` is a sentence of `nix/Readme.md` that gives the system a path of its own.

### On the LENOVO

By the manager's comments of 07:49 to 07:53 on #6899, #6927 and #6929, on the installed kernel:

* Later starts of Steam were drawn after 7.37 to 7.65 s, where the fourteenth took 7.47 to 7.85. One wrote 25.3 MiB up to its window, and 35.0 MiB in 3,873 writes as a whole.
* In one later start `mmap`, `munmap`, `mprotect`, `brk` and the page faults took the big lock 0 times, in 27,848 calls. The whole start held it for 386 ms of its 7.6 s, in 60,536 holds, mostly for names and small files.
* 3,116 rounds of eight processes over files in memory found no wrong byte.

## Older faults repaired

* **A memfd could be sealed against writing while something could still write it:** a shared mapping of it, `bce6d2dc2`, or a mapping of a buffer made of its pages, `ebce47b86`.
* **A datagram's sender could wait for ever:** its edge-triggered epoll heard of room only after a full queue, and by a sender without a connection never, `bdbba0e64`.
* **A chown refused by a remount to read-only took the file's capabilities,** `8cf6b02b5`; and an exec beside a chown could read the old set-id mode with the new owner, `b09972e76`.

Two faults of the new code were found by its second reader and repaired before the join: a child made by a fork kept reading pages cut from a file, `f0c08c49d`, and an `openat2` with `RESOLVE_BENEATH` could leave its directory on a tmpfs, `c78199ceb`.

## Checked

In QEMU on the testing host, with the disks in memory, each once.

* On `1f04446ee`, over which the installed head changes one sentence of a Readme: the kernels for x86-64 and i686 link, and the lock checker's for x86-64. 10,145 paths asked beside renames, and names, mounts, timers and sleeps raced: 0 wrong, none lost, no report. `runtime` of ext2cut passes, 6,151 power cuts. A cut of a file during a fork, 20 rounds: no page read past the end. `ofdprobe` passes. Nine host tests pass: `mm`, `mmnotify`, `corefile`, `pipe_copy`, `pin`, `lockdep`, `unix`, `ext2_reserve` and `wait_queue`.
* On `b3ce548b3`, eight more host tests, mended after the head was closed: `open`, `procfs`, `i915_gem`, `devmap`, `zapspaces` and `paging` pass. `filemap` and `tmpfs` failed in 13 checks that expected what the kernel did before, and pass with these brought to it at `5280ee8f8`; the journal has each.
* On the installed kernel, by loop v's comment on #6897 at 07:49: eight processes store through shared mappings of one ext2 file beside `msync`, `fsync`, unmaps and changes of its end, while reclaim takes its pages. 5,713 power cuts, no fault. Each of three faults put into a throwaway kernel, a flush left out, a page not written and a page left writable, fails the case.
* The walk of the installation by UEFI in a guest, with the kernel that was installed, from the fourteenth with the twelfth as the fallback: `load` 2 s, `trial` 25 s, `commit` 113 s, `back` 26 s. Four stops of a whole system took 0.8 to 0.9 s each, and 20,000 opens each of seven kinds of file kept none of the kernel's memory.
* On the LENOVO, a trial of `b365e23ec`, the head before the mappings and the files in memory, by the manager's comment on #6899 at 07:26: later starts of Steam were drawn after 7.51 to 7.59 s.

A second reader read each part, by the comments of 24 December on #6899, #6897, #6926 and #6927:

| Part | Second reader |
|---|---|
| `later/file-attributes-read`, `8cf6b02b5` | loop s, 05:55, with one repair |
| `later/newest-image-row`, `f0189beeb` | loop d, 06:24 |
| `later/dgram-edge`, `bdbba0e64` | loop s, 07:02 |
| `later/mappings`, `f0c08c49d` | loop s, 07:14 |
| `later/memory-files`, `ebce47b86` | loop s, 07:14 |

`c78199ceb`, a repair of loop s's, was read by the manager, 07:39.

## Not checked, owed to the next end

* The suites as a whole, the whole host tests, `tests/run style` and the review by Codex. None ran, by the rule for a fix-up.
* The 19 power cuts of the installation, by the owner's order.
* `try` and `untry` with these values.

What the [fourteenth install](2026-12-24-fourteenth.md) owed is still owed.

## Found and not repaired here

* `linkat` of a descriptor with `AT_EMPTY_PATH` looks the descriptor up twice, once for the check of its opener and once for the link, so a `dup2` between the two links another file than the one checked, found by reading (loop s, #6927 at 07:29). It is older than this install; loop m has the repair for the next one.
* Threads that make and remove files on a tmpfs can outrun the one thread that frees them, until the kernel's heap is full and calls that need it fail, also on the kernels before (loop m, #6929 at 07:50). `8e7b0905f` repairs it for the next install.
* A program's private copy of a page past a file's new end stays readable when the file has no page in memory, and a `write` to an overlay can answer 0 when its buffer's first page is swapped out in that instant (loop a, #6927 at 07:46).
* What the fourteenth's record says of sizes changed without a pause still holds.
