# The move of the LENOVO's volumes to ext4, step by step

What is done on the day, in its order: for each step what it does, what stops it, the way back from it, and its time and size. [The plan](plan.md#step-by-step) has the reasons, and [the tools' Readme](../../tools/lenovo/ext4move/Readme.md) the commands' arguments and their design. Nothing here has touched a real volume. Written on 26 December 2026 and brought up to the release, e5f180439a, on 27 December, after a rehearsal with its kernel, recovery and programs. The owner names the time of the move once the machine and the rehearsal are ready. [What is still missing](#what-is-still-missing) is at the end.

## The three volumes

| Volume | Its length | Its type now | How it becomes ext4 |
|---|---:|---|---|
| `/data`, partition 6 | 137 GiB | ext2 | the steps below |
| The root image of the installed system, a file on `/data` | 4 GiB | ext2 | made anew in step 4 and moved inside `/data` |
| The GNU root, partition 3, the fallback | 48 GiB | ext2 | [the next release writes it whole](#partition-3) |

* **The image keeps its name, `/nixos/root.ext2`.** The menu, `release.sh` and `nixstage.sh` ask for it, and the kernel goes by the superblock.
* **Both root images are built as ext4** since #7285, by `GNU_ROOT_TYPE` in `mk/gnu-image.mk` and `NIX_ROOT_TYPE` in `nix/boot/mkroot.sh`. `rach2-install --update` writes partition 3 whole, so the next release makes it ext4 whatever it was. The installed system's image is written once and stays, so a release does not change its type, and step 4 does.

## Where the figures come from

* **R:** the rehearsal of `/data` at its full size and with the LENOVO's bytes in use on 27 December 2026, [Results](../../tools/lenovo/ext4move/Readme.md#results) in the tools' Readme: 137 GiB with 1,475,867 made-up names, 111.7 GiB in use before and 117.1 after, a root image of 4 GiB, the released kernel, recovery and programs, all of it in memory, the machine in QEMU.
* **S:** the small rehearsal from the Mac on 25 December, #7009: 6 GiB with 182,584 names, the volumes on the external disk, our kernel by emulation, as the Mac must run it.
* **P:** a reading on the LENOVO itself, [Time and writes](plan.md#time-and-writes) in the plan.
* **M:** the move of the LENOVO's `/data` itself on 27 December 2026, the second table of [Results](../../tools/lenovo/ext4move/Readme.md#results): 137 GiB with 1,303,674 names, from the Mac with the volumes on the external disk over USB. The figures are the manager's (#7293).
* **Not measured:** nobody has a figure.
* **L:** reckoned for the LENOVO from these. The network gives 83 MiB/s (P). The external disk reads 307 MiB/s (S, 6 GiB in 20 s). For the names of `list` and `new` the Mac takes 2.7 times R's PC, and for `ours` 3.7 times its emulation (S beside the same volume there). Where a step has two figures, the lower is right when the disk is read while the names are worked on, and the higher when one waits for the other.

## Before the first step

| | What must hold | How it is seen | If it does not |
|---|---|---|---|
| a | The release's kernel is in both slots, the fallback and recovery. An older one refuses ext4 | `bootctl status`; `volmove boot` and `in` ask recovery's kernel alone, and nothing asks the other three | no step is begun |
| b | [The two answers about `e2fsck`](#e2fsck-started-by-hand) are installed. The release has both | the installed commit is e5f180439a or a later one | no step is begun |
| c | The rehearsal has passed with the kernel and the programs of the move. It has with e5f180439a | [Results](../../tools/lenovo/ext4move/Readme.md#results) in the tools' Readme | no step is begun |
| d | `volpeer` and both guests are built from the installed commit and arrived with their sums; NOTES is new and empty but for them and `target` | `volmove look` shows the disk and the partition, which `target` must name | they are made again |
| e | Nobody is signed in, and no loop holds the LENOVO's lock. The lock is taken before step 1 and held to the end | the lock's own command. It lies on `/data`: recovery cannot read it, and other loops take that for held. The copy has it too, so its holder frees it after step 9 | the step waits |
| f | The installed system has been restarted once and has passed its checks. After a loss of power this is what mends its root image | the checks of the boot; `out` refuses an image that is not clean | the restart is done again |

Time: a restart of the installed system is 10 s in R, on a made-up small system. The LENOVO's own is not in these records.

## The steps for `/data`

OLD is the first copy of the old volume and COPY the second; ROOT and NEW are the new image and the new volume. Each command ends with 0 or the next is not given, and the same command goes on after a stop. Status 1 is a stop, 3 a refusal.

### 1. Recovery

* **Does:** `volmove boot recovery` on the installed system makes recovery the saved default and clears a pending entry; the machine is restarted; `volmove boot` sees that recovery runs, that every start leads to it and that its kernel reads ext4.
* **Stops it:** a recovery whose kernel does not read ext4; a boot block that does not read back.
* **Way back:** `bootctl env saved_entry candidate`, and a restart. Nothing was written but the boot block.
* **Time:** 22 s (R), 90 s by emulation (S), 25 to 26 s on the LENOVO (M).

### 2. Out, its seal and the second copy

* **Does:** `volmove out OLD` reads partition 6 whole into the first copy and reads it a second time on the machine, for its sum. `volmove seal old OLD` notes the sum of each piece and the blocks in use. `volmove copy OLD COPY` makes the second copy from the blocks in use and compares it with the seal.
* **Marks:** `out.record`, a line for each piece that is safe; `old.seal`; `copy.mark`, there only once the comparison has ended well. `in` asks for all three.
* **Stops it:** a volume or a root image that is not clean, a disk, a partition or a UUID that is not `target`'s, a system other than recovery, a second reading that differs, a full disk. A lost network does not: the piece is tried again, and after four minutes the program says so.
* **Way back:** as step 1. When `out` refused the volume or the image, the restart and the checks of (f) mend it.
* **Time:** `out` 1,889 s, of them 272 for the second reading, `seal` 40 s, `copy` 113 s (R). L: 28 minutes for the first reading; 5 to 9 for the second, which goes by the machine's own disk and took 9 on 25 December; 8 for `seal`, which reads the file at its whole length; 8 for `copy`.
* **Size:** the first copy is as long as the partition, 137 GiB. The second has the blocks in use, compressed, and is refused unless the Mac's own disk has 113 GiB free, or with `copy -s BYTES` room for the length measured before.

### 3. The list

* **Does:** `volmake list OLD` has a Linux without a network list every name with its rights, owner, times, attributes, flags and the SHA-256 of its bytes. The lists stay in NOTES and go nowhere else.
* **Stops it:** a guest whose tools do not show an attribute of each kind; a name that cannot be read.
* **Way back:** as step 1.
* **Time:** 179 s (R), 118 s for 6 GiB (S). L: 8 to 14 minutes.

### 4. The root image

* **Does:** `volmake root OLD ROOT` makes the image of the installed system anew as ext4, compares its list with the old image's and notes its sum in `lists/root.sum`.
* **Stops it:** a list that differs, or `e2fsck -fn` with a complaint.
* **Way back:** as step 1.
* **Time:** 24 s, of them 20 for the sum of its 4 GiB (R). R's image has 238 names. The LENOVO's has 2,447 and took 25 s (M).
* **Size:** 4 GiB, every block written, so that a write into it never needs room on `/data`.

### 5. The new volume

* **Does:** `volmake new OLD ROOT NEW` makes an ext4 volume of the partition's exact size with the old label and UUID, copies every file into it, puts ROOT there under the old name and compares the lists. `volmove seal new NEW` seals it.
* **Stops it:** a ROOT whose sum is not `lists/root.sum`; a name, a right, an attribute or a byte that differs; `e2fsck -fn` with a complaint.
* **Way back:** as step 1. NEW is made again.
* **Time:** `new` 518 s, of them 344 for the copying; `seal` 35 s (R). L: 24 to 43 minutes for `new`, which passes the bytes in use three times, and 7 for `seal`.
* **Size:** 137 GiB long, and refused unless the external disk has 120 GiB free beside OLD and ROOT. In R 5.4 GiB more were in use than before: the inode tables, the journal and the root image in full.

### 6. The starts in a guest

* **Does:** `volmake start OLD` starts the system from the old volume, which proves the way back before it is needed. `volmake ours NEW` has our own kernel write the list of the new volume. `volmake start NEW` starts the system from the new one. All on a layer that is thrown away, without a network.
* **Stops it:** a list of ours that is not Linux's; a boot whose checks do not end well; a warning of a file system or of the block cache.
* **Way back:** as step 1. Partition 6 is still unwritten.
* **Time:** 35 s for each start and 34 s for `ours` (R); 78 and 82 s, and 371 for 182,584 names (S). L: 3 minutes for both starts and 28 for `ours`, which by emulation took 459 s on R's PC.

### 7. In, and the first whole check

* **Does:** `volmove in NEW` first reads OLD, COPY and NEW against their seals and the partition against the sum of `out`. Then it makes the third sector zeros, writes every block in use, flushes, reads all of it back from the disk, and writes the third sector last. `e2fsck -fn` on the partition, in recovery, is the first whole check.
* **Marks:** `in.record`, with a line for each piece once it is on the disk and read back. From its first line on `out` is refused with these notes.
* **Stops it before the first write:** one of the three files missing or changed; a partition that changed since `out`; a disk or a partition that is not `target`'s; a saved default other than recovery; a kernel in recovery that does not read ext4; something mounted.
* **Stops it later:** a lost network or a cut. **The partition is no volume from the first write to the last,** and nothing takes it for one. The machine starts recovery by itself, and the same command goes on.
* **Way back, from the first write on:** `volmove back OLD`; or from the second copy `volmove uncopy COPY IMAGE` and `volmove back -u IMAGE`. The partition then has the old volume. After `back OLD` it has every byte it had.
* **Time:** `in` 1,502 s (R): 156 for the three files, 261 for the partition, 854 for the sending of 117 GiB at 142 MiB/s, 232 for the reading back. `e2fsck -fn` 30 s. L: 6 minutes for OLD, 2 for COPY and 7 for NEW, 5 to 9 for the partition, 24 for the sending if an upload is as fast as the download that P measured, 4 to 9 for the reading back.
* **Time of the way back:** `back OLD` 1,434 s, of them 639 until the partition was the old volume again, and the rest for the free blocks (R). It sent only the 1,387 of 7,284 pieces that differed, since R's large files are zeros in both volumes. L: all pieces differ, so 37 to 44 minutes until the volume is whole, and 18 to 30 more for the free blocks, which `-u` leaves out.

### 8. The trial start

* **Does:** in recovery, `bootctl trial candidate && sync` and a restart. The installed system starts from the new volume once and has its checks. Recovery is still the saved default, so the next restart leads there.
* **What is looked at:** the login window, the checks of the boot, no complaint in the log, `/data` and `/` as ext4 in `/proc/mounts`.
* **Stops it:** a check that fails or a system that does not come up. A restart leads to recovery.
* **Way back:** as in step 7. The old volume lacks only what the trial wrote.
* **Time:** 28 s with the restart into recovery (R).

### 9. The second whole check and the normal start

* **Does:** in recovery `e2fsck -fn` runs once more on the partition, now that our kernel has written it, and on the root image in it. Then `bootctl env saved_entry candidate && sync` and a restart.
* **Stops it:** a complaint of `e2fsck`. The volume is then not mended by hand; the way back is taken, or the fault is read first with the machine in recovery.
* **Way back:** up to the restart as in step 7. **After the normal start a fault is mended and no longer undone,** since the old volume lacks what was done since. The fallback on partition 3 starts without `/data`'s system.
* **Time:** the check 28 s for the volume and 0.1 s for the image, the normal start 10 s (R).

The lock is freed when the system has passed its checks.

### All of it

* **R took 4,522 s for the nine steps,** 75 minutes, every one with the end it should have.
* **For the LENOVO `/data` takes three to three and a half hours (L),** and the machine is needed for all of it. By their steps, in minutes:

| Step | From | To |
|---|---:|---:|
| 1 | 1 | 2 |
| 2 | 49 | 53 |
| 3 | 8 | 14 |
| 4 | 1 | 3 |
| 5 | 31 | 50 |
| 6 | 31 | 31 |
| 7 | 49 | 58 |
| 8 and 9 | 3 | 5 |
| **All** | **173** | **216** |

* **The move took 3 hours 44 minutes of steps (M),** 13,415 s. By their steps, in minutes: step 2, 68; step 3, 22; step 4, under 1; step 5, 44; step 6, 10; step 7, 77; steps 8 and 9, 3. Steps 2, 3 and 7 took longer than L: the external disk over USB gave `out` its two readings in 55 minutes, the names of `list` took 22, and `in` sent at 55 MiB/s where L reckoned with 83. Step 6 took a third of L.
* **Until step 7 the partition is only read.** The time in which it is no volume is that of the sending and the reading back, some half an hour. From there the way back takes 37 to 44 minutes until the old volume is whole, and then the trial and the normal start.
* **What can change it most** is the speed of an upload into recovery, [point 1](#what-is-still-missing), and the speed of the external disk.

## Partition 3

**The next release writes it whole as ext4,** and nothing of the steps above touches it. The approved plan had it go first, by the program and the steps of `/data`. `volmove` takes such a volume, but `volmake` does not: it needs a root image, and starts a system that the GNU root is not. An update by `rach2-install --update` writes the partition whole in any case, so since #7285 it writes ext4, with no copy on the Mac and no time of the machine beyond the release's. Until then the fallback is ext2 beside `/data` on ext4, which is among the starts that have been proven ([proof.md](proof.md#a-start-after-a-cut)).

* **Does:** in recovery `rach2-install --update` keeps the machine's accounts, keys and policy on partition 6, makes recovery the saved default, writes the image over partition 3, reads it back, grows it to the partition's length, gives it the accounts and arms it for one trial start.
* **Stops it:** an image that is not its sum, and bytes that do not read back as they were written.
* **After a loss of power in the write** partition 3 is no volume, and nothing takes it for one. Recovery starts by itself, the installed system starts from its image when it is asked for, and the same command goes on from the copy it kept.
* **Needs:** a kernel that reads ext4 in recovery and in both slots, as e5f180439a's does. A release writes recovery's and the candidate's before the root, and the fallback's once the trial has passed.
* **Size:** the GNU root with every agent and application leaves some 570 MiB of its 16 GiB free, with a journal of 128 MiB. On the partition it grows to 48 GiB.

What has been run, all in QEMU:

* **The update over ext2 and over ext4,** `host.nix-boot.update-ext2` and `update-ext4`: a small root, the power cut in the middle of the write and, over ext2, once more before the root is grown. The new root starts as the trial and then as the fallback, and `e2fsck -fn` has no complaint.
* **The same at the LENOVO's lengths,** once by hand on 27 December: a root of 16 GiB with 5.4 in use, the GNU root without its games, browsers and `/opt`, onto a partition of 48 GiB, first over a small ext2 root and then over itself. With the power cut at half of the write, recovery was there 5 s later and the installed system 4 to 5 s after that. The update run again took some 4 minutes, half of them for the sum of the image before the write and half for the write and the reading back, all in memory. The root then had its 48 GiB, started in 9 to 10 s, and Git and GCC worked in it. `e2fsck -fn` had no complaint at the end.
* **The whole GNU root of the next release,** once by hand on 27 December (#7295), built at 4700718092: 15.4 of its 16 GiB in use, 6.6 GB compressed, onto a partition of 48 GiB. It was written to its end over a small ext2 root and once more over the ext4 root that left. On a second disk the power was cut at half of the write over ext2: recovery was there 7 s later, the installed system 5 s after the next restart, and the update run again ended. An update took 13 to 14 minutes, all in memory: five for the length and the sum of the image, over five for the write and two and a half for the reading back. Each time the root had its 48 GiB, 30 of them free, was at its prompt 12 s after the restart, and Git and GCC answered; `e2fsck -fn` had no complaint, Rach2's 1.47.4 or Ubuntu's 1.47.2. The compressed image was read from a second disk, where a release has it in recovery's memory.
* **A release over volumes of ext4,** `nix/boot/release_check.py` on x86-64, from the first release of the installed system through two later ones that fail and leave the machine as it was to one that passes: once with all three volumes ext4, and once, `oldroot`, with partition 3 still ext2, as the LENOVO stands between the move and the next release. The system there is a made-up small one.

Not run: anything of this on the LENOVO.

## `e2fsck` started by hand

A cut could leave a whole leaf of a large file's tree behind the file's size. Such a volume is sound, but the `e2fsck` of another Linux calls it a fault and with `-y` takes blocks from the file ([upstream.md](upstream.md#e2fsck-clears-a-leaf-of-an-extent-tree-that-lies-behind-the-size)). The release ended this in two ways, and both are installed:

* **The driver leaves no such leaf** (#7177, 170e249006 to 668a172096). A new leaf goes to the disk only together with the file's size, so every `e2fsck` takes the volumes, but where a program reserved space behind a file's end by `FALLOC_FL_KEEP_SIZE`, as on Linux. Of 400 cuts of the load that shows the fault, at least 6 were bad before on x86-64 and none after.
* **The installed system's own `e2fsck` takes one all the same** (#7185), as recovery's did before.

No install lies between now and the move for it.

## What runs after the normal start

The LENOVO's checks that read or write `/data`:

* `display/kept`, `video/decode`, `video/browsers`, and `video/hang` last, since it hangs the GPU. The move copies their files, so nothing has to be put back; `tests/native/keptcopy.sh` only compares.
* The cases of `lenovo system-cases` in `tools/flow/machines`, whose workspaces lie in `/data/native`. Of these `loopdevprobe.ext2back` mounts a volume in a file there, which then has `/data`'s journal under it.
* The release's workloads of the installed system, `lenovo system-checks`: packages, Docker, FUSE, the programs and the desktop, all of which write `/data`.
* `games/crysis.flyby-umu` and `games/crysis.flyby-direct`, with the game on `/data`.
* `games/crysis.load`, **once its save is made anew** (#6820). `tests/native/kept.sha256` names no save, and the case fails and says so until it does. The save needs two boots of the GNU root with [`crysis-save/step.sh`](../92-apps/crysis-save.md): `ready` and `save`, the two lines into `kept.sha256`, `keep`; then `ready` and `load`; `clean` at the end. The game runs some five minutes in each boot, by the figures of its first save, and takes the screen, so it is announced ten minutes before.
* `memaccept` and the acceptance, `tests/system/accept/metal_accept.sh`, which take any of the three types.

The other native cases have nothing to do with the volumes. Whether they run is for the plan of that day. How long this list takes on the LENOVO is not measured as a list.

## What is still missing

Done since the first writing: the runs of the change that keeps leaves inside the size, and its install (#7177, e5f180439a); the rehearsal with the released kernel and programs at the LENOVO's bytes in use, with the second whole check in its place, and the hours (#7272); steps 8 and 9 in the tools' Readme; the way of partition 3, both root images as ext4, and a release over volumes of ext4 (#7285); the update of partition 3 with the whole GNU root (#7295).

1. **The speed of an upload into the LENOVO's recovery** is measured: 53 to 57 MiB/s in the move (M), bounded by Dropbear's cipher on the one processor of a session, with no packet dropped on `eth0`. Over a line with delay it was 0.46 MiB/s until Dropbear's window grew (5db0327a63), and 9 to 11 after it.
2. **NOTES for the day:** `volpeer` and both guests from the installed commit with their sums, and a new `target`. *Who:* the manager. *Waits for:* nothing; a later install before the move has them made again.
3. **The Crysis save.** *Who:* a loop that reaches the LENOVO, under its lock. *Waits for:* nothing. The move starts no GNU root, so the save takes its two boots by itself.
4. **Steam's start on ext4 and what it writes,** the open point of [proof.md](proof.md). *Who:* whoever looks at step 8 or at the system after step 9. *Waits for:* the move.
5. **The time of the move** is past: `/data` was moved on 27 December 2026, is ext4 since 16:12 (UTC+6), and the installed system started normally from it at 16:17.
