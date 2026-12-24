# Fix-up 2026-12-24-sixteenth

The sixteenth install of the fix-up of release 5abdd7f231 brings a kernel alone, over the fifteenth. It closes a hole by which a process could give a name to a file that it had only been handed. `msync`, `O_TMPFILE`, and the bind and connect of a Unix socket by a path run without the kernel's one big lock. It follows the [fifteenth install](2026-12-24-fifteenth.md). Times are UTC+6 on 24 December 2026.

## Commits and digests

* BASE is `b3ce548b3`, the fifteenth install.
* `095674e07`, the closed head of `later/sixteenth`, is the commit that was installed on the LENOVO at 08:38:31. Master takes no merge commits, so it has the same tree as `b21c4c109`.
* Its x86-64 kernel: `cff6cd1908d6b6f0b893b8a964daed379ba60bc05da444a2d1a908437e0a6a13`, 5,049,296 bytes. The i686 kernel, linked alone: `e75f58d7867b27bcf3a7871d74a45f9a00c844ba2118b91c6985db9d1725c5f3`.
* Its system: `j94qqmww0yahdr3lsh36pf499yya9y9c`. The way back is `9dr4wm1ii78a52wyzd25j34xf7mzy5cs` with kernel `e221e800f2f9`; the records for `undo` are in `/data/nixos/fixup-5abdd7f231-16/`.
* The export of the new system is 10,941,448 bytes, SHA-256 `a766b2c1d023a416d77d936e01944dc42c326d6415b9bc20da2d9ec940e09705`. It has 5 new paths, which require 13,488 KiB and 1,084 inodes. No program differs.
* The installation's scripts are in [release-system](../92-apps/release-system/), with these values at `4895d2e93`; [release-system.md](../92-apps/release-system.md) describes them.

By the manager's comment on #6899 at 08:38, both volumes were clean after the install, and every stop took 0.8 to 0.9 s.

## Changes

The install has 14 commits, and 9 merges that join their branches. The journal, `dev-log/94-big-lock/sixteenth.md`, comes with task 6899. Nothing here changes what is written to a disk, or when.

* **`msync`** (`later/mappings`, `f33b3454d`) runs without the big lock.
* **Files in memory** (`later/memory-files`): `O_TMPFILE`, `linkat` by a descriptor, the bind and connect of a Unix socket by a path, and what inotify is told of a tmpfs's directories.
* **A thread that makes and removes files faster than their memory is freed** waits for a grace period when it returns to user mode, `8e7b0905f`.
* Tests and pages: the host tests brought to the present kernel, and the power cuts on stores through shared mappings.
* `095674e07` is a sentence of `nix/Readme.md` that gives the system a path of its own.

## Older faults repaired

* **`linkat` with `AT_EMPTY_PATH` could link another file than the one it had checked,** when another thread called `dup2` between the two, so that a process gave a name to a file it had only been handed, `a7e28d260`. On the LENOVO, by the manager's comment at 08:38: 29 of 102,936 links on the fifteenth, 0 of 81,190 on this one.
* **Threads that make and remove files on a tmpfs could fill the kernel's heap,** `8e7b0905f`.

## Checked

In QEMU on the testing host, with the disks in memory, each once, on `c82012160`, over which the installed head changes one sentence of a Readme.

* The kernels for x86-64 and i686 link, and the lock checker's for x86-64.
* 10,145 paths asked beside renames, and names, mounts, timers and sleeps raced: 0 wrong, none lost, no report.
* Power cuts by ext2cut: `runtime` passes, 6,144 cuts, and `mapped`, 5,340, while reclaim took 723 pages that had been stored to.
* A cut of a file during a fork, 20 rounds: no page read past the end. `ofdprobe` passes.
* The host tests `tmpfs`, `filemap`, `open`, `procfs`, `i915_gem`, `devmap`, `zapspaces`, `paging`, `leave`, `rcu` and `unix` pass.
* The race of `linkat`, by loop m, on the three kernels: tens of thousands of wrong links before, none after.
* The walk of the installation by UEFI in a guest, with the kernel that was installed, from the fifteenth with the fourteenth as the fallback, passes. Four stops of a whole system took 0.8 to 1.1 s each.

Loop s read each part as its second reader, by the comments of 24 December on #6899 and #6927 at 07:29, 07:59 and 08:08.

## Not checked, owed to the next end

* The suites as a whole, the whole host tests, `tests/run style` and the review by Codex. None ran, by the rule for a fix-up.
* The 19 power cuts of the installation, by the owner's order.
* `try` and `untry` with these values.

What the [fifteenth install](2026-12-24-fifteenth.md) owed is still owed.

## Found and not repaired here

The fifteenth's record has them: a private copy of a page past a file's new end, and a `write` to an overlay that can answer 0. The first is a step of #6933.
