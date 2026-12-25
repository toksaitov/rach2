# Fix-up 2026-12-23-leftovers

This fix-up of the release 5abdd7f231 repaired what the release had left over, brought the starts of programs near Linux's, and took the one big lock out of the kernel. It reached the LENOVO in eighteen installs on 23 and 24 December 2026, numbered to the nineteenth, since the sixth was never installed, and in one more on 25 December, the twenty-first, since the twentieth was built and not installed. This file is the record of the whole: what changed, what was tested and what was not. Each install has a record with its whole digests, its checks and who read it, and each piece of the lock's removal has a page in [94-big-lock](../94-big-lock/plan.md). Times are UTC+6.

No suite and no review has run on any of it, by the rule for a fix-up. The section [Not checked](#not-checked-owed-to-the-next-end) is what the next end owes.

## The installs

BASE is `c3f9fc4215`, master after the release. From there to `7c843e1bb7` there are 1,092 commits, and 347 merges that join their branches. Master takes no merge commits, so from the seventh install on it has another commit with the same tree, and the whole in 1,166 commits. This record names a commit as it is on `later/lock-out`. From the seventh install on master has it with the same message and another hash, but for 16 whose content came in with others.

| Install | On the LENOVO since | Commit | On master | Kernel, x86-64 | System |
|---|---|---|---|---|---|
| [first](2026-12-23-first.md) | 23 December, 07:30 | `58310f9c65` | the same | `698c5e7fb443` | `32cf2zjg` |
| [second](2026-12-23-second.md) | 13:01 | `26a331fd53` | the same | `0333df75656b` | `lzng0ym9` |
| [third](2026-12-23-third.md) | 13:33 | `59faf49c18` | the same | `a89b4f5356be` | `md49iy0k` |
| [fourth](2026-12-23-fourth.md) | 14:53 | `f35a128555` | the same | `98bd50d29fc8` | `szmi5121` |
| [fifth](2026-12-23-fifth.md) | 17:22 | `12771561b7` | the same | `9c1c0ef648a9` | `pihwm8jr` |
| [seventh](2026-12-23-seventh.md) | 21:19 | `39723e0307` | `3cf6fcb4d6` | `aacdccc15c52` | `907qqb4l` |
| [eighth](2026-12-23-eighth.md) | 23:20 | `220d4bf83b` | `c27f7deaed` | `528b88b02789` | `1f96md79` |
| [ninth](2026-12-24-ninth.md) | 24 December, 01:44 | `f8c7f71975` | `8f829f7eca` | `755168249ecd` | `c46jn32c` |
| [tenth](2026-12-24-tenth.md) | 03:15 | `3fb7b98779` | `8321cade3c` | `3828a0844238` | `aj5smx47` |
| [eleventh](2026-12-24-eleventh.md) | 04:02 | `216144a3e5` | `e7eac31e9f` | `b914ef089133` | `428cjjvv` |
| [twelfth](2026-12-24-twelfth.md) | 04:49 | `98295ec1ae` | `a0bd6005d7` | `728ef883d329` | `8hd7jxv2` |
| [thirteenth](2026-12-24-thirteenth.md) | 05:45, taken back at 06:22 | `596069cf32` | `c696779243` | `0838f347a7b2` | `x2hpp7m5` |
| [fourteenth](2026-12-24-fourteenth.md) | 07:09 | `9de5892780` | `b7f758c06c` | `b198c44c16b8` | `khchrdbb` |
| [fifteenth](2026-12-24-fifteenth.md) | 07:52 | `b3ce548b30` | `561583d1d2` | `e221e800f2f9` | `9dr4wm1i` |
| [sixteenth](2026-12-24-sixteenth.md) | 08:38 | `095674e075` | `b21c4c1097` | `cff6cd1908d6` | `j94qqmww` |
| [seventeenth](2026-12-24-nineteenth.md#the-seventeenth-and-the-eighteenth-install) | 10:52 | `5c358cd652` | `b2c8beb03d` | `26902403799b` | `k5hvs62b` |
| [eighteenth](2026-12-24-nineteenth.md#the-seventeenth-and-the-eighteenth-install) | 12:05 | `1772d1a360` | `767e3375c2` | `b0e315086792` | `847qziig` |
| [nineteenth](2026-12-24-nineteenth.md) | 21:47 | `7c843e1bb7` | `06f1eddb77` | `51d73722785a` | `z3c1raab` |
| [twenty-first](#the-second-round) | 25 December, 14:21 | `c6294dd20f` | the same | `57689818e194` | `ryz3106h` |

* The sixth was a kernel tried for one start.
* The fourth and every later part is a kernel alone, but for one program, `rach2-read-ahead`, in the eighth.
* The thirteenth was taken back to the twelfth, since a connection of the bus could stand still. The fourteenth has its changes without the one that did it.
* The scripts of an install, its walk in a guest and the way back are in [release-system.md](../92-apps/release-system.md). How the ninth to the eighteenth were put together, and what their joins found, is in their journals: [ninth](../94-big-lock/ninth.md), [tenth](../94-big-lock/tenth.md), [eleventh](../94-big-lock/eleventh.md), [twelfth](../94-big-lock/twelfth.md), [thirteenth](../94-big-lock/thirteenth.md), [fourteenth](../94-big-lock/fourteenth.md), [fifteenth](../94-big-lock/fifteenth.md), [sixteenth](../94-big-lock/sixteenth.md), [seventeenth](../94-big-lock/seventeenth.md) and [eighteenth](../94-big-lock/eighteenth.md).

## What a user meets

Seconds until a program is drawn on the LENOVO, in a later start and in the first after a restart:

| Program | Third install, later | `8eb392dcc`, later | Linux, later | `8eb392dcc`, first | Linux, first |
|---|---:|---:|---:|---:|---:|
| Steam | 12.05 | 7.45 | 7.28, 7.40 | 9.21 | 11.6 to 11.8 |
| IDEA | 9.94 | 8.75 | 9.0 | 9.22 | 9.7 |
| VS Code | 4.42 | 3.73 | 3.9 | 4.34 | 4.6 |
| Firefox | 2.87 | 2.34 | 2.49, 2.14 | 2.97 | 3.0 to 3.1 |
| Chromium | 1.70 | 1.63, 1.56, 1.44, 1.40 | 1.35, 1.20 | 2.96 | 2.9 to 3.0 |
| Blender | 1.54 | 1.33 | 1.4 | 2.19 | 2.3 |

`8eb392dcc` is the last head but for a network card's counts, three calls of the network and the files of a check. Its figures and Linux's are the manager's on #6971. The third install's are medians taken beside a program that samples the waits, which costs some tenths of a second, so that column shows the size of the change and not its exact amount. One first start each at `9efd40750c` took 9.86 s for Steam and 2.64 s for Chromium. Linux had its disk read only and kept what it wrote in memory; Rach2 had the home on the SSD. Linux also ran with its guards against processor faults, which Rach2 has none of and whose cost there was not measured. [starts-beside-linux.md](../94-big-lock/starts-beside-linux.md) says what still parts the two.

The rest that a user can see:

* A volume key no longer stops the sound: labwc starts its programs with vfork, `49a99166ed` (first).
* X11 windows whose first picture comes before their pairing are drawn, `55e8516b63` (third).
* The desktop asks for a password where a program needs one, `b6eb8d2fd0` (third).
* The files of the six large programs are read ahead after a login, `26a331fd53` (second) and `417a044cf` (eighth). VS Code's font caches are made when the system is built, `7c9b91bc9b` (second).
* A USB stick pulled while it is written no longer stops the machine, `f9b24f2dd` and `03cfecf4c` (fifth).
* A file below an overlay, where Steam starts its programs, costs what it costs without one: Steam is drawn there after 7.21 and 7.03 s, on Linux after 7.28 and 7.40 ([overlay.md](../94-big-lock/overlay.md), thirteenth).
* One start of Steam writes 25.3 MiB up to its window, where the thirteenth wrote 68 (fourteenth and fifteenth).
* An idle machine takes few interrupts: the i915's 0.8 a second at the login window in place of 60 (eighth), the wired card's 2.5 in place of 131 (ninth).

## The big lock

Until this fix-up one lock guarded all kernel code that nobody had converted: 222 of 321 system calls took it at their entry, and so did every kernel thread, most interrupts and most of `/proc`, `/sys` and `/dev`. Now each part has locks of its own, by Linux's scheme, and the lock is gone from the code. [plan.md](../94-big-lock/plan.md) has the design and [the-lock.md](../94-big-lock/the-lock.md) the end of it.

| Install | What left the big lock |
|---|---|
| seventh | the walk of a path; names and files of ext2 and tmpfs; the services of the tick; USB's thread |
| eighth | the list of processes and their rights; the copy and the end of an address space; the image of an `execve`; timers; input |
| ninth | sockets; terminals; open files; sleeps; the end of a process; the heap |
| tenth | `fork` and `clone`; the last closes of files in memory |
| eleventh | the rights that an `execve` chooses; the texts of the mounts |
| twelfth | the second walk of a path; packets beside each other; the wireless card; the commit of an `execve` |
| thirteenth | signals, ids and limits; the reads of an overlay; netlink |
| fourteenth | the lists of `/sys` |
| fifteenth | attributes and sizes of files; mappings; files in memory |
| sixteenth | `msync`; `O_TMPFILE`; a Unix socket's bind and connect by a path |
| seventeenth | mounts and namespaces; the files of `/proc`, `/sys`, `/dev` and the control groups |
| eighteenth | the kernel's threads and interrupts; `openat2`; the network's interfaces; the lists of free pages, now one for each processor |
| nineteenth | everything else, in the 21 parts of [its table](2026-12-24-nineteenth.md#changes), and the lock itself |

* **How a part was proved.** Its writer forced each race once with the new protection and once without, by a kernel that waits in the window, on x86-64, i686 and the kernel with the lock checker. The programs that do it lie beside each page. A second loop or the manager read the part.
* **What the removal gave.** Under a shortage of memory with swap the lock had been held for 3.4 s of 4. A start of the desktop in a guest took it 66,558 times early in the last part's work, and 197 times just before the end. A start of Steam on the LENOVO held it for 0.39 s of 7.6 at the fifteenth and for 0.18 s at the seventeenth.
* **What is left of the plan** is step 94-11: `sched_lock` is one lock for the run queues of all processors.

## What reaches a disk otherwise than on the release

The format did not change, and neither did the drivers of the built-in disks in what they send, recovery, the installer's writes or the choice of what boots. In the last part the requests of ext2, FAT32, exFAT and KRFFS were recorded on the old and the new kernel and are the same, but for what the last row and [its record](2026-12-24-nineteenth.md#what-reaches-a-disk) name.

| Install | What changed | Commit |
|---|---|---|
| second | the removal of a moved file's old name is written before the move goes on, as before 19 December; a moved directory's change time is stored before its new name | `1c74d20482`, `4df9f3b51e` |
| fourth | a name that the disk never had is removed from memory alone; the last of two names waits for the newer one; a failed request ends the mark of a new block for each of its blocks | `94dd2528d`, `2f727a030`, `f35a12855` |
| seventh | one `sync` may write its blocks in another order between the same two flushes; the blocks of a removed file that was mapped are freed, where they stayed taken; [its table](2026-12-23-seventh.md#what-reaches-a-disk-otherwise-than-on-the-fifth) has seven more | `5a7f91e76`, `874d40723`, `4b329d0b2` |
| tenth | a rename over a file, by a file whose changes no `fsync` has covered, first writes every older change | `071940eec` |
| twelfth | before a file's last name goes, the names by which alone the disk could find another file's bytes are written | `627fc7e09`, `f6925118e` |
| thirteenth | so are the files closed since the last such removal | `8afabb1be` |
| fourteenth | the removal of a name waits in memory for up to 35 s, so that a power cut may bring a removed file back whole; the source of a move to another volume stays until the copy is on that one's medium | `later/removals-alone-read`, `a2a60d531` |
| fifteenth | a block that several changes waited for is written once, with its newest state | `f4e7fc2ba7` |
| seventeenth, eighteenth | a `sync` and a power off wait for a mount that is being unmounted, and `umount` answers once the disk is written | `9a5f39c04`, `139556c83` to `445258f5e` |
| nineteenth | a lazy unmount writes the volume before it answers; a power off waits 0.1 s at most for a file just removed and then marks the volume clean | `b4d1eca6c`, `5bfda669f`, `c9464d556` |

## Faults repaired

The faults a user or an administrator could meet. The records and pages have the rest. A star marks one that is known to have come with an earlier install of this fix-up.

Memory, files and disks:

| What could happen | Repaired by | Install |
|---|---|---|
| A store to memory was lost beside reclaim, `munmap`, `mprotect`, `mremap` or `fork`, in four ways | `8e610f44da`, `de3741f024`, `5954a61730`, `bd073c4071` | first |
| A file with two names lost its remaining name at a power cut | `2f727a030` | fourth |
| A stick put in after a pulled one was given the old one's blocks, and its files damaged | `12771561b` | fifth |
| A power cut soon after `git commit` left the branch naming a commit that was not on the disk | `071940eec` | tenth |
| A power cut soon after `cp` and `rm`, or `git gc`, took both files, or the branch | `627fc7e09`, `f6925118e`, `8afabb1be` | twelfth, thirteenth |
| A power cut took a file just moved to another volume | `a2a60d531` | fourteenth |
| `umount` answered 0 with a file still open on the disk or with the disk not yet written | `ed488e602`, `5c358cd65`, `139556c83` to `445258f5e`, `b4d1eca6c`, `5bfda669f` | seventeenth to nineteenth |
| A `sync` or a power off passed over a mount that was being unmounted | `9a5f39c04` | seventeenth |
| * A block kept the mark of a write that had failed on another device, so that a removed file's last name could leave the disk before its new one was there. The fifteenth to the seventeenth have it | `e4901946d` | eighteenth |
| A store into a file mapped shared, beside reclaim, gave away another program's page | `1f8db6002` | nineteenth |
| On FAT32 a `chmod` of a directory reached by a child's `..` wrote over the child's entries | `13f021083` | nineteenth |
| A disk had two writers, or a new stick took the place of one pulled from under a swap area | `609971b2f` | nineteenth |

Rights:

| What could happen | Repaired by | Install |
|---|---|---|
| A set-user-ID program ran as root under a filter of system calls that an ordinary user had chosen | `006d62ad6` | eighth |
| Any user dropped a group and opened a file whose mode shuts that group out | `77c4dbf79` | eleventh |
| A file of `/proc/PID` was judged by the rights before an `execve` and showed the process after it | `79d20cb5e` | eleventh |
| A memfd was sealed against writing while something could still write it | `bce6d2dc2`, `ebce47b86` | fifteenth |
| `linkat` gave a name to a file that a process had only been handed | `a7e28d260` | sixteenth |
| A user ran a set-id program although a `chmod` had just kept that user out | `b55ff241f` | nineteenth |
| The former owner of a device changed its mode after root had given it away, and a `chown` in a user namespace gave a file to a third user | `ba416b5fc`, `f701835d9` | nineteenth |
| A file of `/proc/PID` kept open showed the next process with that number | `337790e25` | nineteenth |
| A user in a network namespace of their own sent echo requests out by the machine's own cards and read the answers, by Rach2's own ping calls | `7c843e1bb` | nineteenth |

Stops and waits without an end:

| What could happen | Repaired by | Install |
|---|---|---|
| Two renames of directories at once locked each other out until a restart | `5eda8a9004`, `88e887f373` | second |
| A pulled stick stopped the machine | `f9b24f2dd`, `03cfecf4c` | fifth |
| An embedded controller that did not answer held every program up for half a second | `afdb46250` | fifth |
| A client of a TCP listener that was opened again waited for ever | `12d28935b` | ninth |
| `strace -f -p` of a thread that was ending stopped the kernel | `b16d77947` | tenth |
| A signal to a process was lost while another of its threads ran a new program | `de5411d66`, `a30f05c8a` | eleventh |
| A program that starts and ends threads quickly got `ENOMEM` from `clone` | `715057d47` | twelfth |
| * Each open of a device or of a file of `/sys` lost 512 bytes of the heap, until the machine hung. The twelfth and the thirteenth have it | `6db14d872` | fourteenth |
| * A connection of the bus stood still, and a restart took 175 s. The thirteenth alone has it | `18bd2ac75` | fourteenth |
| * Each end of a child of a process with a `chroot` damaged the kernel's heap. The twelfth to the eighteenth have it, by reading | `cd84e70f9` | nineteenth |
| A thread that waits for a child, a shared futex whose page had been to swap, and the waiter of an io_uring whose thread had ended slept for ever | `06d8873ce`, `10e838c7a`, `5289095f2` | nineteenth |
| A release of the graphics card beside the close of a buffer stopped the kernel; forced on the fake card, not met | `8eb392dcc` | nineteenth |
| * A read of a wired card's counts beside its unbind called address 0. The eighteenth has it | `c24fe8b716` | nineteenth |
| A power off waited for ever for a lock that a stopped processor held; forced, not met | `b043fff30b` | nineteenth |

## The second round

The twenty-first install, on 25 December, repairs most of what the nineteenth left open, and adds three things a user meets. It is `aa7334cee3..c6294dd20f` of master, 50 commits. Its values, its walk and its way back, the nineteenth's system, are in [release-system.md](../92-apps/release-system.md#the-twenty-first-install).

New for a user:

* Unity lists VS Code and Rider as its external editors: `b989950d1f`.
* The lock screen shows the desktop's wallpaper: `d6d403622a`. A display without a setting of its own shows Rach2's: `66e0dac390`.
* A USB camera that streams over a bulk endpoint goes on: `ce923ba135`.

Repaired, of what the nineteenth's list named:

| What could happen | Repaired by |
|---|---|
| A record of `/dev/vhost-net` was used after it was freed | `b9723a76e9` |
| A disk was let go of only at the next change of the mounts, and a `sync` that waited for a FUSE server held an unmount for good | `ab4ed3aa6d`, `2ffaef86b7` |
| A `creat`, `sync` or `fsync` waited for seconds beside a program that changes sizes without a pause | `5afbd05912`, `4471eac228`, `4517eae38d` |
| A name below a bind mount was not found, or `getcwd` gave the old path, after a rename above it | `a193e343ca`, `2ad2b55444`, `ce3b342e5e` |
| A link whose text ends in a slash opened a plain file | `68f223174a` |
| The record of a boot in pstore was left garbled or empty | `2d32056634` |
| A timer aimed at a thread that had ended signalled the process | `d18a8b74b9` |
| `PTRACE_INTERRUPT` of an ended thread answered `ESRCH`, and `epoll_wait` with no time to wait missed ready events | `1799c2504b`, `fdb4416819` |
| `ping` failed in a container, since raw, ping and packet sockets did not go by their own network namespace | `588b52f9ef`, `5eee5c8078` |
| A page directory walked the table of frames three times | `49dd0a22cf` |
| The record of a CONNECT was freed twice, a reset of the ath9k was lost, and two rare faults of the i915's batches | `e2ec784029`, `88978e8e91`, `5b4083fc32`, `e99b966993` |

The end review of milestone 95 reads this fix-up too, and found faults in memory that a program or a file could lose data by. These went into the kernel before the install:

| What could happen | Repaired by |
|---|---|
| Reclaim, with swap on, kept a page that its owner had freed, which another program could have by then. The nineteenth has it, and the eighteenth has not | `ff8d026b0a`, `c6294dd20f` |
| A page came back from swap with older bytes | `4ff1f0e49d` |
| A merged fence, or a part of one, was used after it was freed | `b69d5df55a`, `01b3e15fcd` |
| The removal of a directory on a FUSE mount damaged the kernel's memory, and a partial write there brought old bytes back | `2518d5da10`, `7aa8ce3818`, `6511a1ef22` |

Checked:

* The host tests of `swap.c` and of the fences have rows that fail without these repairs and pass with them. The kernels for x86-64, i686 and the lock checker link.
* The installation was walked whole by UEFI in a guest with this kernel, and `e2fsck` found nothing on either volume.
* The repairs of swap had a second reader each. The first of them was found wanting so, and `c6294dd20f` completes it.
* On the LENOVO, by the manager: the trial start, the start after the install and the last one passed all checks of `rach2-health`, `e2fsck -fn` found nothing on `/data` and the root's volume, no unit failed, and the root image has no hole.

Not checked: the suites; the desktop of the installed system after a sign-in, its lock screen among it; `try` and `untry`; the 19 power cuts of the install; and any long load on the LENOVO, swap under a shortage of memory among them.

### Open in the installed system

As of `c6294dd20f`. A commit named here is on `milestone/95-ext4` and goes out with that milestone.

Files and disks:

* **Two cases of `git` and a power cut** stay as the list [below](#found-and-not-repaired-here) has them, and so does the deleted file above 48 KiB that may be back cut short.
* **A directory above 48 KiB that grows just before a power cut** can keep a block of zeros past its end. No name is lost. The check at the start after next then stops, `/data` is mounted read-only, and `e2fsck -f -y` from recovery mends it. By reading; repaired by `1eada00b51`.
* **A file closed for the last time while its volume is shut down or remounted read-only** can miss its last times, size or blocks. By reading; `79a745261d`.
* **A swap file on ext2,** not a swap partition, can have old bytes put over a page when the file's blocks are smaller than a page; `7e6ba102a3`.
* **Access lists (ACLs) on ext2 are ignored,** and `setfacl` fails: a list that Linux gave a file does not shut out whom it names; `9435b305b1`.
* **A full `/data` can make the root read-only** where the root image has holes. The LENOVO's has none; `2a295ab6da`, `ded0472ed8`.
* **A damaged disk from elsewhere** that gives a file an impossible size can lose blocks when the file is cut; `06eb762e17`, `66632a39a1`.
* **An `fsync` through an overlay** can report again an error that was reported before, and the record of a FUSE mount can go too early at its unmount; `3a6271e7dc`, `85996306fb`.

Waits and stops, none of which mixes or damages a file:

* A removal through an overlay while root remounts the volume below it can wait for ever; `debb39fbce`.
* In rare moments a listing of `/dev`, a wait on an epoll set and a close by io_uring's worker can hold up other programs or the machine, and two mounts can stay busy; `4d894b2247`, `651e6e3ae6`, `ca48dd457c`, `86e595d724`, `6737d36304`.
* Taking the Intel card from its driver, which only root does, can wait until a restart, and a VFIO device can stay held after its last close; `b927d40e18`, `033a132d0d`, `4d15dc0e8d`.
* Two faults of the threads' records need a processor that stands still at one place, as a virtual machine's may; `85751fca2a`, `51fe25682f`.
* A core dump of a program with a very large mapping holds a processor for minutes; `be513a747a`.
* QEMU's poll of a signalfd by io_uring is refused, so that it asks again without end; `d67612a557`. This is the likely cause of the two guests that stopped on 23 December (#6923), which is not proved.

Memory and the rest:

* In a rare case a page that many share can be written for all of them, or be given back too early; `499604ecd5`.
* The undo of several operations of one `semop` on one semaphore can come out wrong; `b5024dcf2e`.
* TCP does not report urgent data.

## Checked

This section and the two after it are of the nineteenth install. What the second round changed of them is [above](#the-second-round).

On the last head, `7c843e1bb7`, and those just below it. Between `334f344b5` and it only `i915_handoff.c`, `netdev.c`, `syscall_net.c`, tests and text change.

* The kernels for x86-64, i686 and the lock checker link.
* `runtime` of ext2cut passes at `334f344b5`, 6,010 power cuts.
* The lock checker's kernel gives no report over the installed desktop with its usual programs on x86-64, and over the small system on i686, each with 15 types of file system.
* The two faults found last, in the release of the graphics card and in a wired card's counts, were forced with the repair and without on the three kernels.
* 251 of the 376 host tests that build on the testing host pass, at heads from `12991c9c5` on. All 376 link.
* The installation was walked whole by UEFI in a guest: `load`, `trial`, `commit` and `back`, and `e2fsck` found nothing on either volume.
* The check of virtual machines passes in a guest, nested on an AMD processor, and the hand-over of a graphics card with the fake chip.
* On the LENOVO, by the manager: `8eb392dcc` was tried whole for seven minutes, with all six programs, a stick in memory, the text console and two guests; `9efd40750c` with both network cards beside three readers of their counts; `7c843e1bb7` shortly, with the ping calls. After the install the graphics card was given to a guest once and came back, with the screen away for 33 s. No service failed and the log names no fault.

Over the whole fix-up:

* **Power cuts.** `runtime` of ext2cut passed for every install from the fourth to the nineteenth but the eighth, which changed no write: 6,010 to 6,295 cuts each. The second had 865,772 cuts of all its cases on its kernels, the third 243,869, and the fourteenth's joins 30,291 and 25,783. `mapped`, stores through shared mappings, passed on the fifteenth to the seventeenth.
* **Races.** From the ninth to the seventeenth each closed head, or the one just below it, ran 10,145 paths asked beside renames, and from the twelfth on names, mounts, timers and sleeps raced too: 0 wrong and none lost.
* **The installation.** It was walked in a UEFI guest for each part before the part was installed. The power cuts at its writes ran for the first, the third, the fourth and the fifth, 19 of them on the fifth's kernel. The scripts have since changed in their values and in what is copied, not in the order of the writes that decide what boots.
* **On the LENOVO.** Up to the ninth the system of each part had a trial start before its install, and from the tenth on an earlier head of it, where its record names one. After the first, the third, the fourth, the ninth to the eleventh and the seventeenth to the nineteenth no unit had failed, and `e2fsck` found both volumes clean after the first, the third to the fifth, the seventh to the eleventh and the nineteenth; the other records do not say.

## Not checked, owed to the next end

* **The suites, `tests/run style` and the review by Codex,** for all of `c3f9fc4215..7c843e1bb7`: 1,317 files, with 146,687 lines added and 78,002 removed, of which `rach2/` has 678 files.
* **125 of the 376 host tests** on the last head. One pass takes about two minutes, by loop d's estimate.
* **The LENOVO with the last head,** beyond the short trials, the install and the one hand-over of the graphics card. No load ran there for long without the big lock, and of virtual machines on its Intel processor there were the two guests of a trial and the one of the hand-over.
* **Memory on the LENOVO.** The long case last passed on the second install's kernel, and so did cases 2 to 5. `mm/` has been rewritten in part since. A limit of a memory group (`memory.high`, `memory.max`) was not loaded with the new reclaim, and no swap area was tried on a disk that fails.
* **ext2cut's other cases.** Of its 23 cases only `runtime` ran on the last head, and `mapped` ran last on the seventeenth.
* **i686** beyond its races and one pass of the small system under the lock checker.
* **Real devices on the LENOVO:** a USB stick at all, and one pulled while it is written; the PS/2 keyboard's reconnect; the wireless card under load; the volume keys beside a game's sound; a right and a wrong password in the password dialog, which passed in a guest.
* **The installation:** its 19 power cuts on any kernel after the fifth's, `try` and `untry` with the values of the seventh and later parts, and `nixcheck.sh` with its `apps` on any system after the second's.
* **virtiofs,** which is only compiled.
* **A second reader** for the overlay's changes, FUSE and the table of the disks. The manager and the chat read what lies on the way to a disk. System V, the message queues and io_uring, which the nineteenth's record first named here, were read on #6969.
* **Long loads.** Those of 20 minutes on names, inotify and tmpfs ran last on the third install's join. Later parts ran short ones.

## Found and not repaired here

As of `7c843e1bb7`. The first four matter most. The second round repaired all but the guests that stopped, the two cases of `git`, the file above 48 KiB and TCP's urgent data.

* **A record of `/dev/vhost-net` can be used after it is freed,** which can stop the kernel. A local program can reach it; no ordinary use of virtual machines does. Found by reading (loop v, #6975) and forced on the three kernels, wrong without the repair and right with it: `00668ee605` on `later/tap-gone`, the first commit of the next version.
* **A guest on the testing host stopped twice on 23 December,** at 19:20 and 21:47, and nobody knows why (#6923). The likelier cause is QEMU, which can sleep over a request of its guest; that is not proved. The one hang found in the kernel, at a power off, was forced and is repaired by `b043fff30b`, but neither guest could well reach it ([power-off-stop.md](../94-big-lock/power-off-stop.md)).
* **A power cut can still take what `git` has just written** in two cases: a program syncs the file it renames and not the others that it names; and a commit after `git gc` or `git pack-refs`, in 24 of 3,680 cuts, all of them while the disk was written (#6926). `later/rename-after-names` repairs the second. It was left out, since each rename to a free name then costs a flush.
* **A USB camera that streams over a bulk endpoint** stops at its start or after a few frames ([graphics.md](../94-big-lock/graphics.md)).

Files and mounts:

* After an unmount that answered 0 beside a program's long operation, the disk is let go of only at the next change of the mounts. A `sync` asleep in a FUSE mount whose server is gone holds a plain `umount` of it for good ([places.md](../94-big-lock/places.md#known-corners)).
* While one program changes the sizes of files without a pause, some 100,000 times a second, a `creat`, `sync` or `fsync` on the same volume can wait for seconds.
* The last name of a file above 48 KiB, removed just before a power cut, may be back on a file cut short (#6897 on 23 December).
* An unlink of the console's file in pstore beside a record of the log can leave that boot's record garbled or empty (#6956).
* A name below a bind mount is not found through an open directory while a directory above its source has another name, and `getcwd` gives the old path after a rename above it (#6881 at 13:02).
* A link whose text ends in a slash opens the plain file it names. Linux says `ENOTDIR`. Seen again on the last kernel.

Processes and memory:

* A POSIX timer aimed at one thread signals the process once that thread has ended. Linux sends nothing.
* `PTRACE_INTERRUPT` of a traced thread that has ended answers `ESRCH`, on Linux 0. Seen again on the last kernel.
* `epoll_wait` with a timeout of 0 can answer 0 while another thread of the same set has the ready list in hand (#6969).
* A page directory that finds no pair of free frames walks the table of frames three times before it takes one (#6936).

Network and drivers:

* A raw or ping socket of another network namespace does not reach that namespace's own cards, so `ping` fails in a container (#6968). TCP does not report urgent data.
* `nl80211`: a radio removed right after its CONNECT has run frees a record twice. Only a software radio that root made goes away so (#6967).
* By reading alone, none seen: a batch of the i915 with `I915_EXEC_FENCE_SUBMIT` can leave the requests behind it waiting; a second program's batch right after the boot can start from an empty state; a reset of the ath9k asked for in the last moment of another is lost, and the card hears nothing until the next check, some 5 s later while it is connected (#6963, #6974).

Each page of [94-big-lock](../94-big-lock/plan.md) ends with the smaller differences from Linux that no program has asked about. Faults of other projects are in [its upstream.md](../94-big-lock/upstream.md).

## Repairs and tests that wait on a branch

None of these is in `later/lock-out`.

| Branch or commit | What it has |
|---|---|
| `later/fourth-tests`, `b30b622d7e` to `182789a36d` | four sets of ext2cut cases, on backups, replaced directories, deep directories and saved names, and the random operations on names in the host test of ext2. Its other test commit, the limit of `places`, is in |
| `later/failed-mark`, `cb99b20d5` | the host test's row that forces the loss by the mark of a failed write |
| `later/umount-busy`, `c4da59bcf6` | `rach2-gnu` unmounts partition 3 lazily, since a service may hold its copy of the mount for a moment |
| `later/rename-after-names`, `978ace838` | the repair of a commit after `git gc`, with the ext2cut case `packs` |
| `later/sync-own-file`, `a6c8fa180` | a `sync` of one file writes that file alone; measured and left out |
| `later/cuts-in-memory`, `ea42135de` | the sweep looks into `/dev/shm` too. It is a process file, which a fix-up does not change. The branch's other commit, by which ext2cut works in memory, is in since the fourteenth |
| `later/volume-study`, `3bc590d78` | `nixcheck.sh` waits for the login window's session before it restarts the window, a process file as well |
