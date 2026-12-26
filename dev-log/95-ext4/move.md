# The move of the LENOVO's volumes to ext4, step by step

What is done on the day, in its order: for each step what it does, what stops it, the way back from it, and its time and size. [The plan](plan.md#step-by-step) has the reasons, and [the tools' Readme](../../tools/lenovo/ext4move/Readme.md) the commands' arguments and their design. Nothing here has touched a real volume. Written on 26 December 2026 from the code and the records at 5f63925424; its owner names the time of the move once the machine and the rehearsal are ready. [What is still missing](#what-is-still-missing) is at the end.

## The three volumes

| Volume | Its length | Its type after this release | How it becomes ext4 |
|---|---:|---|---|
| `/data`, partition 6 | 137 GiB | ext2 | the steps below |
| The root image of the installed system, a file on `/data` | 4 GiB | ext2 | made anew in step 4 and moved inside `/data` |
| The GNU root, partition 3, the fallback | 48 GiB | ext2 | [not by these tools as they stand](#partition-3) |

* **The image keeps its name, `/nixos/root.ext2`.** The menu, `release.sh` and `nixstage.sh` ask for it, and the kernel goes by the superblock.
* **Both root images are still built as ext2,** by `GNU_ROOT_TYPE` in `mk/gnu-image.mk` and `NIX_ROOT_TYPE` in `nix/boot/mkroot.sh`. The next release after the move must build both as ext4. `rach2-install --update` writes partition 3 whole, so with `GNU_ROOT_TYPE` as it is that release would turn partition 3 back into ext2. The installed system's image is written once and stays, but a release that has to make a new one would make it ext2.

## Where the figures come from

* **R:** the rehearsal of `/data` at its full size on 25 December 2026, [Results](../../tools/lenovo/ext4move/Readme.md#results) in the tools' Readme: 137 GiB with 1,474,282 made-up names, 12.6 GiB in use before and 18.1 after, a root image of 4 GiB, all of it in memory, the machine in QEMU.
* **S:** the small rehearsal from the Mac on the same day, #7009: 6 GiB, with the guests by emulation, as the Mac must run them.
* **P:** a reading on the LENOVO itself, [Time and writes](plan.md#time-and-writes) in the plan.
* **Not measured:** nobody has a figure. A figure marked *reckoned* follows from a measured speed and a size.

The bytes in use on the LENOVO are several times R's, so every step that goes by them takes longer there. A step that goes by the partition's length or by its names is at its real size in R.

## Before the first step

| | What must hold | How it is seen | If it does not |
|---|---|---|---|
| a | The release's kernel is in both slots, the fallback and recovery. An older one refuses ext4 | `bootctl status`; `volmove boot` and `in` ask recovery's kernel alone, and nothing asks the other three | no step is begun |
| b | [One of the two answers about `e2fsck`](#e2fsck-started-by-hand) is installed | the record of the install that has it | no step is begun |
| c | The rehearsal has passed with the kernel and the programs of the move | [point 3](#what-is-still-missing) | no step is begun |
| d | `volpeer` and both guests are built from the installed commit and arrived with their sums; NOTES is new and empty but for them and `target` | `volmove look` shows the disk and the partition, which `target` must name | they are made again |
| e | Nobody is signed in, and no loop holds the LENOVO's lock. The lock is taken before step 1 and held to the end | the lock's own command. It lies on `/data`: recovery cannot read it, and other loops take that for held. The copy has it too, so its holder frees it after step 9 | the step waits |
| f | The installed system has been restarted once and has passed its checks. After a loss of power this is what mends its root image | the checks of the boot; `out` refuses an image that is not clean | the restart is done again |

Time: a restart of the installed system is 15 s in R, on a made-up small system. The LENOVO's own is not in these records.

## The steps for `/data`

OLD is the first copy of the old volume and COPY the second; ROOT and NEW are the new image and the new volume. Each command ends with 0 or the next is not given, and the same command goes on after a stop. Status 1 is a stop, 3 a refusal.

### 1. Recovery

* **Does:** `volmove boot recovery` on the installed system makes recovery the saved default and clears a pending entry; the machine is restarted; `volmove boot` sees that recovery runs, that every start leads to it and that its kernel reads ext4.
* **Stops it:** a recovery whose kernel does not read ext4; a boot block that does not read back.
* **Way back:** `bootctl env saved_entry candidate`, and a restart. Nothing was written but the boot block.
* **Time:** 15 s (R), 90 s by emulation (S). On the LENOVO not measured in these records.

### 2. Out, its seal and the second copy

* **Does:** `volmove out OLD` reads partition 6 whole into the first copy and reads it a second time on the machine, for its sum. `volmove seal old OLD` notes the sum of each piece and the blocks in use. `volmove copy OLD COPY` makes the second copy from the blocks in use and compares it with the seal.
* **Marks:** `out.record`, a line for each piece that is safe; `old.seal`; `copy.mark`, there only once the comparison has ended well. `in` asks for all three.
* **Stops it:** a volume or a root image that is not clean, a disk, a partition or a UUID that is not `target`'s, a system other than recovery, a second reading that differs, a full disk. A lost network does not: the piece is tried again, and after four minutes the program says so.
* **Way back:** as step 1. When `out` refused the volume or the image, the restart and the checks of (f) mend it.
* **Time:** `out` 1,868 s, of them 530 for the second reading; `seal` and `copy` together 42 s (R). R's speed was 88 MiB/s and the LENOVO's network gave 83 (P), so the first reading takes there some 28 minutes, reckoned. `seal` and `copy` go by the bytes in use: not measured at the LENOVO's size.
* **Size:** the first copy is as long as the partition, 137 GiB. The second has the blocks in use.

### 3. The list

* **Does:** `volmake list OLD` has a Linux without a network list every name with its rights, owner, times, attributes, flags and the SHA-256 of its bytes. The lists stay in NOTES and go nowhere else.
* **Stops it:** a guest whose tools do not show an attribute of each kind; a name that cannot be read.
* **Way back:** as step 1.
* **Time:** 172 s (R), 118 s for 6 GiB by emulation (S). The hashing goes by the bytes in use: not measured at the LENOVO's size.

### 4. The root image

* **Does:** `volmake root OLD ROOT` makes the image of the installed system anew as ext4, compares its list with the old image's and notes its sum in `lists/root.sum`.
* **Stops it:** a list that differs, or `e2fsck -fn` with a complaint.
* **Way back:** as step 1.
* **Time:** 2 s for the 240 names of R's made-up system. The LENOVO's image has more names: not measured.
* **Size:** 4 GiB, every block written, so that a write into it never needs room on `/data`.

### 5. The new volume

* **Does:** `volmake new OLD ROOT NEW` makes an ext4 volume of the partition's exact size with the old label and UUID, copies every file into it, puts ROOT there under the old name and compares the lists. `volmove seal new NEW` seals it.
* **Stops it:** a ROOT whose sum is not `lists/root.sum`; a name, a right, an attribute or a byte that differs; `e2fsck -fn` with a complaint.
* **Way back:** as step 1. NEW is made again.
* **Time:** `new` 464 s, of them 294 for the copying; `seal` 25 s (R). `new` reads, writes and lists the bytes in use: not measured at the LENOVO's size.
* **Size:** 137 GiB long. In R 5.5 GiB more were in use than before: the inode tables, the journal and the root image in full.

### 6. The starts in a guest

* **Does:** `volmake start OLD` starts the system from the old volume, which proves the way back before it is needed. `volmake ours NEW` has our own kernel write the list of the new volume. `volmake start NEW` starts the system from the new one. All on a layer that is thrown away, without a network.
* **Stops it:** a list of ours that is not Linux's; a boot whose checks do not end well; a warning of a file system or of the block cache.
* **Way back:** as step 1. Partition 6 is still unwritten.
* **Time:** 36 s and 35 s for the starts, 46 by emulation; `ours` 34 s, 459 by emulation (R).

### 7. In, and the first whole check

* **Does:** `volmove in NEW` first reads OLD, COPY and NEW against their seals and the partition against the sum of `out`. Then it makes the third sector zeros, writes every block in use, flushes, reads all of it back from the disk, and writes the third sector last. `e2fsck -fn` on the partition, in recovery, is the first whole check.
* **Marks:** `in.record`, with a line for each piece once it is on the disk and read back. From its first line on `out` is refused with these notes.
* **Stops it before the first write:** one of the three files missing or changed; a partition that changed since `out`; a disk or a partition that is not `target`'s; a saved default other than recovery; a kernel in recovery that does not read ext4; something mounted.
* **Stops it later:** a lost network or a cut. **The partition is no volume from the first write to the last,** and nothing takes it for one. The machine starts recovery by itself, and the same command goes on.
* **Way back, from the first write on:** `volmove back OLD`; or from the second copy `volmove uncopy COPY IMAGE` and `volmove back -u IMAGE`. The partition then has the old volume. After `back OLD` it has every byte it had.
* **Time:** `in` 863 s for 18.1 GiB, 36 MiB/s with the reading back, and `e2fsck -fn` 31 s (R). `back` 989 s (R). Both now read the files they judge first, which R did not: not measured. For the LENOVO's bytes in use the plan reckons 22 minutes for the sending alone: not measured.

### 8. The trial start

* **Does:** in recovery, `bootctl trial candidate && sync` and a restart. The installed system starts from the new volume once and has its checks. Recovery is still the saved default, so the next restart leads there.
* **What is looked at:** the login window, the checks of the boot, no complaint in the log, `/data` and `/` as ext4 in `/proc/mounts`.
* **Stops it:** a check that fails or a system that does not come up. A restart leads to recovery.
* **Way back:** as in step 7. The old volume lacks only what the trial wrote.
* **Time:** 29 s with the restart into recovery (R).

### 9. The second whole check and the normal start

* **Does:** in recovery `e2fsck -fn` runs once more on the partition, now that our kernel has written it, and on the root image in it. Then `bootctl env saved_entry candidate && sync` and a restart.
* **Stops it:** a complaint of `e2fsck`. The volume is then not mended by hand; the way back is taken, or the fault is read first with the machine in recovery.
* **Way back:** up to the restart as in step 7. **After the normal start a fault is mended and no longer undone,** since the old volume lacks what was done since. The fallback on partition 3 starts without `/data`'s system.
* **Time:** the normal start 15 s (R). The check is 31 s for the volume in R after step 7. In R nobody ran it at this place, and for the image nobody took its time: not measured.

The lock is freed when the system has passed its checks.

### All of it

* **R took 3,631 s for the nine steps,** 4,178 s for steps 1 to 7 with 20 stops, 989 s for the way back, and 57 s for a trial start with an upgrade of the system.
* **For the LENOVO the plan reckons two to two and a half hours** for `/data`. Not measured.

## Partition 3

The approved plan has it go first, by the same program and the same steps, in one to one and a half hours; that figure is a guess, and nobody has rehearsed it. Read in the code, `volmove` takes such a volume and `volmake` does not:

* `volmake new` needs ROOT, and refuses a volume that has no `/nixos/root.ext2`.
* `volmake start` boots by `rach2.rootimage=` and waits for the unit "Checks of this boot". The GNU root is no image and has no such unit.
* The rehearsal's machine had no volume of that kind.

There are two ways:

1. **The next release writes it.** With `GNU_ROOT_TYPE=ext4` its `rach2-install --update` writes partition 3 whole as ext4, and its mounts take all three types. It needs one word, no copies and no step of its own, and the fallback on ext4 has then been started by a release's own checks. Nobody has run `--update` with such an image. **This is the smaller one, and the one I advise.**
2. **`volmake` learns a volume without a root image,** with a start that judges the GNU root by something else, and a rehearsal of it.

The first changes the approved plan's order, so it is for the manager to take to the owner. With either, a fallback on ext4 beside `/data` on ext2, and the other way round, are among the starts that have been proven ([proof.md](proof.md#a-start-after-a-cut)).

## `e2fsck` started by hand

On ext4 a cut can leave a whole leaf of a large file's tree behind the file's size. The volume is sound. Our `e2fsck` takes it; nixpkgs' 1.47.4, which the installed system has, calls it a fault, and with `-y` takes blocks from the file ([upstream.md](upstream.md#e2fsck-clears-a-leaf-of-an-extent-tree-that-lies-behind-the-size)). Recovery has ours already. Two things end it, and one must be installed before the first volume moves:

* **Our patch in the installed system is the smaller to write:** one package by itself in `nix/system/rach2.nix`, nixpkgs' `e2fsprogs` with `vendor/e2fsprogs/patches/leaf-behind-size.patch` and a higher priority, that patch in the files that `nix/system/default.nix` takes along, and a sentence each in `nix/Readme.md` and `vendor/e2fsprogs/Readme.md`. It needs a new generation of the system. It helps only there: a Linux on a stick still stops at such a volume.
* **`later/size-with-mapping` has nothing left to write,** but is the larger change: `ext2_file.c`, `ext2_fresh.c`, `ext2_map.c`, `ext4_extents.c` and `ext4_extents.h` in `rach2/sys/fs`, their rows and documents. It must run first, and then goes into both slots, the fallback and recovery. It makes the volumes right for every `e2fsck`.

**The branch is the one to take,** since the patch covers the case that does no harm. On the installed system the ordinary kernel refuses every write to a disk's node ([disk(4)](../../man/man4/disk.4)), so `e2fsck -y` there can say something false and change nothing. The harm comes from another Linux, and only the branch helps against that. The patch is what remains if the branch's runs find something. Either way one more install lies between this release and the move.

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

1. **The runs of `later/size-with-mapping`,** 056d6774aa. The cases are written, the kernel links on both architectures, and the host tests and the fuzzers that take its files link; nothing has run. Owed are `ext2_write_hosttest`, `ext4_extents_hosttest`, `ext4cut` with its half rows and `writing`, `growing`, `naming` and `runs`, then `ext4cut` whole, and the timing with `writecost.c`. *Who:* a team loop. *Waits for:* the end of this release, and a quiet hour of the testing host for the timing.
2. **An install that has it,** in both slots, the fallback and recovery. *Who:* the manager. *Waits for:* point 1, and the plan of the next release or fix-up.
3. **One more rehearsal with the programs and the kernel of the move.** The full one ran on d360c7a642. Since then the tools have the repairs of #7046 and two later ones, whose cases have passed (`cuts.py` with 1,090 and `makes.py` with 19, #7054), and the driver has many. The small one at least; the full one takes two and a half hours, up to 27 GiB of memory and 13 for the second copy. *Who:* a team loop. *Waits for:* point 2's commit.
4. **The way of partition 3,** [one of two](#partition-3). *Who:* the manager proposes, the owner decides, since it changes the approved plan. *Waits for:* nothing.
5. **`GNU_ROOT_TYPE` and `NIX_ROOT_TYPE` as ext4** in the first release after the move, or in the one that writes partition 3. *Who:* a worker. *Waits for:* point 4.
6. **A release over volumes of ext4.** The rehearsal's upgrade was a switch of generations and not `release.sh`. By reading, `nixstage.sh` and `rach2-install` take all three types; master's `nixstage.sh` still mounts ext2 alone, until this release moves master. *Who:* a team loop, with `nix/boot/release_check.py` on a disk whose volumes are ext4. *Waits for:* point 5.
7. **The speed of an upload into the LENOVO's recovery.** Over a line with delay it was 0.46 MiB/s until Dropbear's window grew (5db0327a63), and 9 to 11 after it. On the LENOVO nobody has measured it, and `in` goes by it. *Who:* whoever has the LENOVO's lock with recovery running, in a minute, into memory. *Waits for:* a recovery with that commit, and a restart into it that is made anyway.
8. **The hours to give the owner.** `seal`, `copy`, `list`, `new` and `in` have no figure at the LENOVO's bytes in use. *Who:* the manager reckons them anew. *Waits for:* points 3 and 7.
9. **Steps 8 and 9 in the tools' Readme.** Its Use ends with `in` and the first check; the two starts are in `prove/rehearse.py` alone, and the second whole check is nowhere but here. *Who:* a worker, with point 3, whose rehearsal then takes the second check too. *Waits for:* nothing.
10. **NOTES for the day:** `volpeer` and both guests from the installed commit with their sums, and a new `target`. *Who:* the manager. *Waits for:* point 2.
11. **The Crysis save.** *Who:* a loop that reaches the LENOVO, under its lock. *Waits for:* a GNU root on the LENOVO that is started for the move, by the manager's word of 25 December. That start comes only if partition 3's way has one; otherwise the save needs its two boots by itself.
12. **Steam's start on ext4 and what it writes,** the open point of [proof.md](proof.md). *Who:* whoever looks at step 8 or at the system after step 9. *Waits for:* the move.
13. **The time of the move.** *Who:* the owner. *Waits for:* points 1 to 4, 7 and 8. Nobody asks for it sooner.
