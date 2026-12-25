# The starts of the installed system on ext4

Taken on 2026-12-25 on the testing PC in QEMU with KVM, by [`starts/starts.sh`](starts/starts.sh): 4 processors, 8 GiB, a disk in memory that moves 500 MB a second and takes 1 ms for a flush. The system is the installed one with Firefox, VS Code and IDEA, and in a second set of rounds with Chromium and Blender. In each round it boots once, the account `test` logs in for its first time, and each program starts once, so that every start finds an empty cache.

**The system starts faster on ext4, and no program starts slower.** From the kernel's start it is up in 4.25 s instead of 5.57, and a round writes 8.6 MiB instead of 22.6. No start waits for a flush in a way that shows.

## ext2 and ext4

One kernel, 75baaeb528, three rounds on each disk. On the ext4 disk both `/data` and the root image are ext4, so the image's journal stands on that of `/data`. Seconds are the middle (least to most); the reads' milliseconds, the writes and the MiB written are the middle ones.

| | ext2 | ext4 |
|---|---:|---:|
| boot, from the kernel's start | 5.57 (5.19 to 8.24) | 4.25 (3.67 to 4.54) |
| boot | 2.92 (2.51 to 4.88); 9144 reads in 124 ms, 1725 writes, 7.4 MiB | 3.25 (2.59 to 3.39); 8452 reads in 98 ms, 261 writes, 2.8 MiB |
| login | 1.26 (1.23 to 3.42); 3350 reads in 76 ms, 455 writes, 12.5 MiB | 1.25 (1.17 to 1.27); 2819 reads in 35 ms, 216 writes, 2.2 MiB |
| thunar | 0.31 (0.29 to 0.74); 173 reads in 0 ms, 0 writes, 0.0 MiB | 0.31 (0.29 to 0.31); 157 reads in 0 ms, 0 writes, 0.0 MiB |
| firefox | 0.97 (0.96 to 1.66); 2504 reads in 20 ms, 114 writes, 0.6 MiB | 0.90 (0.88 to 0.96); 2549 reads in 14 ms, 62 writes, 0.8 MiB |
| code | 1.45 (1.42 to 2.35); 3201 reads in 22 ms, 152 writes, 0.7 MiB | 1.32 (1.29 to 1.32); 3005 reads in 29 ms, 133 writes, 1.1 MiB |
| idea | 2.43 (2.35 to 4.40); 7985 reads in 181 ms, 86 writes, 1.5 MiB | 2.40 (2.31 to 2.50); 6724 reads in 67 ms, 48 writes, 1.7 MiB |

* **One round on ext2 was disturbed** by other work on the host and has every greatest value of its column: its reads took 1,568 ms in the boot and 1,953 in IDEA's start, ten times those of the other two.
* **The gain of the boot lies before systemd,** while NixOS's activation sets up `/etc`. On ext2 its many small changes go to the disk in order, some 1,700 writes in a boot; on ext4 they go into the journal together, 260 writes. From systemd's first step on, the row `boot`, ext4 took 0.3 s more at the middle, within the range of ext2.
* **The first login writes 12.5 MiB on ext2,** of which 8 are the zeros of the account's new journal file. On ext4 `fallocate` marks those blocks unwritten.
* **The outer `fsync` was the plan's suspect.** Its cost does not show. On ext4, earlier the same day, the boot took 3.06 to 4.07 s with a flush that takes no time, and in turn with it 3.13 to 3.67 s with one of 1 ms, four boots each. Twelve warm starts of Firefox each took 1.26 and 1.22 s at the middle.

## Chromium and Blender

The kernel is eb7b67a665, three rounds on each disk in turn. Chromium is the GNU root's, which the installed system runs from partition 3, and that partition is of the disk's type too. It has the 1.9 GiB of the GNU root that Chromium needs. Blender draws by the processor here.

| | ext2 | ext4 |
|---|---:|---:|
| boot, from the kernel's start | 6.27 (6.10 to 6.61) | 4.70 (4.67 to 5.18) |
| boot | 3.44 (3.44 to 3.71); 9217 reads in 97 ms, 1674 writes, 7.2 MiB | 3.55 (3.52 to 4.07); 8410 reads in 131 ms, 271 writes, 2.8 MiB |
| login | 1.37 (1.09 to 1.43); 3353 reads in 41 ms, 394 writes, 12.4 MiB | 1.38 (1.36 to 1.41); 2823 reads in 40 ms, 191 writes, 2.1 MiB |
| chromium | 1.55 (1.04 to 1.58); 5876 reads in 90 ms, 233 writes, 4.8 MiB | 1.34 (1.20 to 1.40); 5291 reads in 47 ms, 110 writes, 1.0 MiB |
| blender | 1.87 (1.81 to 2.05); 3518 reads in 7 ms, 0 writes, 0.0 MiB | 1.75 (1.65 to 1.79); 3141 reads in 8 ms, 0 writes, 0.0 MiB |

* **Neither starts slower on ext4.** Chromium's fastest start of the six was one on ext2, 1.04 s; the other two there took 1.55 and 1.58.
* **Chromium writes a fifth as much,** 1.0 MiB instead of 4.8, while it opens its profile.
* **Its first start, with a new profile,** took 1.92 s on ext4 and 2.13 on ext2, and Blender's 3.60 and 3.78, once each.

## This kernel and the last release's

Before that, be513a747a and 7c843e1bb7 on one ext2 disk, three rounds each in turn. The account had logged in before, so the login writes less.

| | 7c843e1bb7 | be513a747a |
|---|---:|---:|
| boot | 3.38 (3.29 to 3.42) | 3.29 (2.91 to 3.46) |
| login | 1.03 (0.94 to 1.12) | 1.03 (0.98 to 1.12) |
| thunar | 0.37 (0.33 to 0.39) | 0.34 (0.30 to 0.40) |
| firefox | 1.02 (0.99 to 1.03) | 1.13 (0.98 to 1.17) |
| code | 1.50 (1.39 to 1.71) | 1.45 (1.32 to 1.54) |
| idea | 2.50 (2.44 to 2.79) | 2.62 (2.34 to 2.83) |

The disk read the same. The programs of ext2 have not become slower by the journal's code.

## A full `/data`

The root image was made with holes, and a write into a hole needs a block of `/data`. With `/data` full it failed, the root went read-only, and the next removal of a file by the same session answered EIO, once, since it waits for what that session wrote on the other volume (`vfs_given_write`). It is so with an image of either type; on ext4 it came within seconds, as the image's journal had never been written. `machine.nix-generations`' `nocache` met it. The image is now written in full where it is put on a machine (2a295ab6da), and then:

* **The system goes on** with `/data` full to the last block root may take: the root is written and synced, the log too, and once a file is removed everything works as before.
* **A program is told** `No space left on device`. The file manager's status line shows 0 bytes free. Firefox, whose profile cannot be made, says that the profile is missing.
* **Nothing else tells the user.** The desktop shows no notice, and neither the kernel nor a service logs a line.

## Again

`python3 -I tests/fixtures/user-test/disk.py DIR` makes the ext4 disk. For the ext2 one, `main` in it gives `build_disk` the type `ext2`, and `debugfs -w -R "fallocate /nixos/root.ext2 0 1048575"` on the data partition gives the image its blocks. Then `starts.sh prepare` and `starts.sh turns`, whose head says the rest, and `table.py` for the table. A round takes 50 s. For Chromium and Blender, `PROGRAMS="chromium blender"` goes before both, partition 3 of the disk is made 3 GiB (`RACH2_DISK_EXT2_MB` in `disk.py`'s `menu`), and once the system is installed a volume of the GNU root is written over it, or of its part: `/bin`, `/etc`, `/lib`, `/lib64`, `/sbin`, `/var`, `/usr/bin`, the libraries of `/usr/lib` and `/usr/lib/x86_64-linux-gnu`, `/usr/lib/chromium`, and of `/usr/share` the fonts, icons, themes and tables.
