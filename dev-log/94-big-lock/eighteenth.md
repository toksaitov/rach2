# How the eighteenth system was put together

The eighteenth system is a kernel alone, over the seventeenth, 5c358cd65 ([seventeenth.md](seventeenth.md)). It is `later/eighteenth`, closed at 1772d1a36 on 24 December 2026 at 11:59; times are UTC+6. The studies it names are on `later/volume-study`.

| Its parts | The reader's yes |
|---|---|
| the kernel's threads, timers and interrupts without the big lock, `later/kernel-threads` 3a43d169e, by loop m (`kernel-threads.md`) | loop s, 10:28 |
| `/proc/net` and `fdinfo`, `later/proc-files` aff4213b9, by loop a | loop s, 10:28 |
| `openat2` by its rules, `chdir`, `fchdir` and `chroot`, `later/names-left` 7b1e9a5fb, by loop d | loop s, 10:47; the manager for the disk, 10:54 |
| the network's interfaces and their configuration, `later/net-devices` e3c1040af, by loop v (`net-devices.md`) | loop s, 11:02 |
| an unmount that answers only once the disk is written, `later/umount-wait` 139556c83 to c8403d599, by loop d | loop s, 10:46 and 11:02; the manager for the disk, 10:39 |
| two unmounts of one disk, 445258f5e, by loop s | the manager, with the whole, 11:38 |
| a program's lasting operation is a use of the mount, db89c1dbd, by loop d, and 61931746b over it | the manager, 11:30 and 11:38; loop s, 11:36 |
| lists of free pages, charges and callbacks of RCU for each processor, `later/page-lists` f60dd7523, by loops v and a (`page-lists.md`) | loop m, 11:18; the manager, 11:34 |
| host tests, among them two of the graphics driver that had never ended, 209bcd1c3, by loop a | the manager, 11:38 |
| the block cache's mark of a failed write, cleared with the buffer, e4901946d, by loop a | the manager, 11:57; loop s, 11:59 |

The fourth door of the unmount, a mount taken off lazily and still held, stayed out: its first form let a rename stop the kernel, and its second was ready for reading at 11:41, when the head was closing.

## What the joins found

Each of these came from two parts that were right alone, or from the question who else waits.

| Found by | What went wrong | |
|---|---|---|
| the join of the interfaces with the kernel's threads | the uevent of an interface's end waited for the next change of a device, since nobody woke `kueventd` | read |
| the reader of the unmount's wait | of two unmounts of one disk the first answered 0 with the disk unwritten | forced, x86-64 and i686 |
| the same | `umount2` with `MNT_DETACH` waited for good for a rename into a FUSE mount whose server was gone, where the seventeenth answered after a second | forced |
| the same | a rename beside an unmount read a parent that the unmount had just taken away: a page fault in the kernel within a second; only in the fourth door | forced |
| the manager | the end of a wait wiped the number of a later unmount of the same disk | read |
| the host test `ext2` | a buffer kept the mark of a failed write after its device was gone, and took it into the next block it held; `names_commit` then took a dirty block for a written one, so the removal of a last name could reach the disk before the new name. The sixteenth and the seventeenth have it, since f4e7fc2ba | forced by loop a: of 22 states a power cut may leave, one has neither the file nor its copy |
| the LENOVO, before the join | a `fork` took nearly twice its time with the first lists of pages, since each page directory's pair of frames was sought past every single free frame | measured there, then forced in a guest |

The second was first said to be impossible. The program that asked had tried only a dead FUSE mount on the disk itself, and the answer "never" was drawn from seven rows that all lay on one side. The next row, a mount elsewhere, showed the wait. A claim that something never happens needs the list of the ways it could, and that list is what a second reader should be given.

Two loops also wrote the same repair for a quarter of an hour, since one had not read the other's message. The manager ended it.

## Checks

Each once, in guests with their disks in memory, unless a row says otherwise.

| At bdadfd8c1, kernel `814fb83e9719` | |
|---|---|
| Three kernels link | yes |
| The flusher, a `sync` and another thread's end held on the disk for 3 s, and a `sync` on a mount in view, plain and lazy; two unmounts of one disk; the guest killed at the answer | 24 of 24 whole and clean, on x86-64 and i686 |
| Fourteen unmounts beside a program that sleeps for good | none waits, on x86-64 and i686 |
| Unmounts beside opens, without and with a copy in another namespace, on x86-64, i686 and the lock checker's | 468 answered 0, none with the disk in use; no path lost; no report |

| Before it; what came between sets variables and changes no answer | |
|---|---|
| `runtime` of ext2cut, seed 6315, at a4971bd27 | passes, 6,166 power cuts |
| Files on ext2 under a shortage of memory beside forks (loop a), at 8bac70856, on the three | no wrong page, `e2fsck` clean |
| The six races of the lists and 100,000 turns (loop a), at b4e1d76eb, on the three | right; each race wrong without its protection |
| The host tests that take in a changed file (loop a), at 209bcd1c3 | 62 link and 60 pass; `exfat` needs a volume that another machine makes, and `ext2` failed one row for the mark of a failed write |
| `vfs_unmount`, and `open`, `filemap`, `procfs`, `corefile`, `ns_limits`, `rcu`, `paging`, `i915_ctx` and `i915_reset`, at a4971bd27 | pass |

| At 1772d1a36, kernel `b0e315086792`, by loop a | |
|---|---|
| `runtime` of ext2cut, x86-64 | passes, 6,123 power cuts |
| The mark of a failed write, forced: cb99b20d5 on `later/failed-mark`, a row of the host test `ext2` | 22 of 22 states have the file or its copy; without the repair one has neither |
| The host test `ext2`, whole, with that row | passes |

The holds, `block` and the unmounts beside opens did not run again on 1772d1a36, whose code differs from theirs by e4901946d alone. In a run where no write fails that commit changes nothing.

The three commits before the last, 07ca803c2, 41e9b10fb and bdadfd8c1, answer the check of a push to a milestone branch, which had 23 findings from 5c358cd65 to the head. None was a fault in the kernel: ten variables that are read only after the call that sets them has answered 0 are now set where they are declared, and three lines of `cppcheck.suppress` name what is right as it is. One was a real break, older than the eighteenth: the fuzzer of the display stack's ioctls had not linked since 15e418510. The whole check passes on bdadfd8c1, and on the commit after it.

The walk of the install with `b0e315086792`, from the seventeenth's system, passed. [release-system.md](../92-apps/release-system.md) has its times, and the system with its twin.

**Not run on it:** `mapped`, the 19 power cuts of the install, and the suites.

## The kernels

Linked from 1772d1a36: x86-64 `b0e3150867926fbd4b6fdb624ad2f49efea931025ee6ce465ecd8da3d3f62280`, 5,106,864 bytes, i686 `65b151ba21f8278cc0deaa946128d6f5531b86886a8edfa964dacda2274d6654`, 4,569,204 bytes. A kernel names the last commit that changed its sources, here the head.

`814fb83e9719`, of bdadfd8c1, lacks e4901946d. `452970bce594` came before it, and neither is to be installed. Loop s linked the older one while 07ca803c2 was not yet committed, so it names `a4971bd271b2+`, a commit and a change without a number, and called it ready before anything had read that. The walk in the guest reads the name first and stopped there. A kernel to be named is linked after its commit, and its name is read before its digest is told.
