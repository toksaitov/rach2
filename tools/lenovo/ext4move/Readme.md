# The move of an installed volume to ext4

These programs make a volume of an installed machine anew as ext4 on another disk, prove it there, and only then move it into the volume's own partition. The machine runs its recovery system the whole time and is reached over ssh; the other computer, the Mac, holds the disk with the images and the notes. `volmove` moves a volume between the partition and a file, piece by piece, and goes on after any cut; `volmake` lists the old volume and makes the new one, in a small Linux in QEMU that has no network. Until the new volume is whole and has the old one's list, the partition is only read, and after that the old volume's image leads back to it at any moment.

The LENOVO's `/data` was moved with them on 27 December 2026. [Results](#results) has that move, and the rehearsal on a made-up volume of the same size before it.

## Use

The testing PC makes the two things that the Mac cannot, and the Mac takes them from there with their sums:

    make ARCH=x86_64 rach2 busybox rach2-recovery-image
    sh tools/lenovo/ext4move/mkpeer.sh build/tmp/volpeer
    python3 tools/lenovo/ext4move/guest/mkguest aarch64-linux build/tmp/guest
    python3 tools/lenovo/ext4move/guest/mkguest rach2 build/tmp/guest-ours build/x86_64

The Mac runs the programs from a checkout of the tree: `volmake` starts its guests through `tests/system/guest_limit.py`, which a copy of `tools/lenovo/ext4move` alone does not have.

NOTES is a directory on the Mac's own disk with `volpeer`, `guest/`, `guest-ours/` and the file `target`, whose other lines `volmove look` helps to write once it has the first, by showing `/proc/disk` there:

    ssh = ssh -o BatchMode=yes -o ConnectTimeout=10 -o ServerAliveInterval=15 root@LENOVO
    model = the model of `disk N`, as it stands there
    serial = the serial of `identity N`
    part = 6
    start = the partition's first sector
    sectors = its length
    guid = its GUID
    uuid = the volume's own UUID

Before the first line, restart the installed system once and let it pass its checks, whatever state it is in. After a loss of power the system runs on and arms recovery's check of its root image for the next restart, which mends what the loss left there; without that restart `out` refuses the image.

OLD, ROOT and NEW are files on the external disk, COPY one on the Mac's. Each line below ends with 0 or is not followed by the next. The same command goes on after a stop.

    volmove -n NOTES boot recovery        # on the installed system; then restart it
    volmove -n NOTES boot                 # recovery runs, and its kernel reads ext4
    volmove -n NOTES out OLD
    volmove -n NOTES seal old OLD
    volmove -n NOTES copy OLD COPY
    volmake -n NOTES list OLD
    volmake -n NOTES root OLD ROOT
    volmake -n NOTES new OLD ROOT NEW
    volmove -n NOTES seal new NEW
    volmake -n NOTES start OLD
    volmake -n NOTES ours NEW NOTES/lists/new.list
    volmake -n NOTES start NEW
    volmove -n NOTES in NEW

`start OLD` proves the way back before it is needed, `start NEW` the new volume before anything is written. `out` refuses a volume that is not clean, as after a loss of power, and one whose root image is not, which `e2fsck` of the volume does not show. Set the saved default back then with `bootctl env saved_entry candidate`, let the system start and pass its checks, and begin again with the restart before the first line, since the armed check does not run while recovery is the saved default. Once `in` has begun, `out` is refused with these notes, since OLD is then the old volume and the partition is not; another move has a NOTES and files of its own.

`in` begins only when the old volume is whole in two files: OLD, sealed with the sum of `out`, and COPY, compared with that seal. It reads the blocks in use of both from their disks, and those of NEW, before it writes, so both must lie where `copy` was given them; when one has moved, give `copy` again with the new names. Once it has begun it asks for neither, and `back` needs one of them.

`copy` is refused unless COPY's disk has room for the old volume's blocks in use as they are, and 1 GiB more. When it has less, `copy -s BYTES OLD COPY` asks for BYTES in their place, the length they have squeezed, measured before by zlib's level 1. When that was too little, the disk fills, `copy` stops, and the same command goes on once there is room.

Then the first whole check and the trial start, typed in recovery; N is the disk's number, which `look` shows, and the partition is the target's:

    e2fsck -fn /dev/diskNp6
    bootctl trial candidate && sync       # then restart it

The installed system starts from the new volume once. It is right when it shows its login window, `rach2-generation status` names it as healthy, the kernel's log has no complaint of a file system, and `/proc/mounts` has `/data` and `/` as ext4. Recovery is still the saved default, so a restart leads back there, for the second whole check, now that our kernel has written the volume, and for the first of the root image in it:

    e2fsck -fn /dev/diskNp6
    mkdir -p /tmp/v && mount -o ro /dev/diskNp6 /tmp/v
    e2fsck -fn /tmp/v/nixos/root.ext2
    umount /tmp/v
    bootctl env saved_entry candidate && sync    # then restart it

Each `e2fsck` finds nothing and ends with 0, or the last line is not typed and the way back is taken. The last restart is the normal start; from there on the old volume lacks what the system writes.

At any point from the first write on, `volmove -n NOTES back OLD` gives the partition the bytes it had. When the external disk is lost, the second copy is the way back:

    volmove -n NOTES uncopy COPY IMAGE
    volmove -n NOTES back -u IMAGE

IMAGE has every used block of the old volume and zeros in the free ones, so without `-u` the last step, which compares those too, is refused; the volume is whole on the partition by then.

`volmove` keeps the Mac awake while it runs. When four minutes pass without a piece it says so and goes on trying; `-g SECONDS` has it give up. Each program's usage has the rest.

## Results

The rehearsal of `/data` at its full size and with the LENOVO's bytes in use, on 27 December 2026, with the kernel, recovery and programs of e5f180439a: 137 GiB with 111.7 in use, 1,475,867 names, 1.40 of 2.24 million inodes and a root image of 4 GiB. The machine is in QEMU on a testing PC, and every disk in its memory.

| Step | Seconds | What decides it |
|---|---:|---|
| 1, the restart into recovery | 22 | the system |
| 2, `out` | 1,889 | the partition's length, twice: 87 MiB/s over ssh, and the second read on the machine 272 s |
| 2, `seal` | 40 | the partition's length |
| 2, `copy` | 113 | the bytes in use, squeezed and then read back; real bytes squeeze slower than these |
| 3, `list` | 179 | the names, twice, and the bytes in use |
| 4, `root` | 24 | the root image's length, for its sum; it has 238 names here |
| 5, `new` | 518 | the names and the bytes in use: a copy of 344 s, a list and `e2fsck` |
| 5, `seal` | 35 | the bytes in use |
| 6, `start OLD` and `start NEW` | 35 each | the system; 46 by emulation here, 80 on the Mac |
| 6, `ours` | 34 | the names; 459 by emulation here, and 101 with `-b`, which reads every byte too |
| 7, `in` | 1,502 | the bytes in use of the three files read first, 156 s; the partition's length, 261; the sending of 117 GiB at 142 MiB/s, 854; and all of it read back, 232 |
| 7, the first whole check | 30 | the inodes |
| 8, the trial start, and recovery again | 28 | the system |
| 9, the second whole check | 28 | the inodes; the root image 0.1 s of it |
| 9, the normal start | 10 | the system |
| **All nine** | **4,522** | |
| the way back | 1,434 | the volume whole on the partition after 639 s: the bytes in use read in OLD, 26, and there, 235, the 1,387 of 7,284 pieces that differed sent, 156, and all read back, 222. The free blocks after it: the bytes in use once more, the length twice, and 390 pieces |

* **Every step ended as it should.** The new volume in its partition is clean and has the old one's list. Our kernel sees in it every name that Linux does. Its system starts from the image and from the partition, with `/` and `/data` as ext4, and leaves both volumes clean, by recovery's `e2fsck` and by Linux's. The way back leaves the partition with the sum of `out`, and the old system starts from it by the same steps.
* **`back` sends only the pieces that differ,** which here were few, since the large files of both volumes are zeros. On a real volume nearly all differ, and the sending takes as long as that of `in`.
* **The 20 stops and the upgrade** passed on the same day with the same programs on a volume of 6 GiB, and at the full length on 25 December, on d360c7a642 with 12.6 GiB in use.
* **What the real move adds** is the external disk, which each step from 2 to 7 reads or writes, the Mac's emulation of our kernel, and the LENOVO's network. The small run from the Mac read the external disk at 307 MiB/s, took 2.7 times this PC's time for the names of `list` and `new`, and 3.7 times its emulation for `ours`. By these the LENOVO's `/data` was reckoned at three to three and a half hours; the move below took a quarter of an hour more.
* **99 GiB of the bytes are zeros** in files of 64 MiB, which take no memory. A sum, a cipher and a copy take as long over them as over others; the compression of `copy` does not. By itself it took 5,250 MiB/s of zeros, 810 of programs and 460 of random bytes.

The move of the LENOVO's `/data` itself, on 27 December 2026, from the Mac with the volumes on the external disk over USB: 137 GiB with 1,303,674 names. The figures are the manager's, from its record of the move (#7293). The volume is ext4 since 16:12 (UTC+6), and the installed system started normally from it at 16:17.

| Step | Seconds | What |
|---|---:|---|
| 2, `out` | 3,283 | with the second reading, whose sum was the same |
| 2, `seal` of the old | 417 | |
| 2, `copy` | 398 | 50,758,946,953 bytes, compared |
| 3, `list` | 1,309 | |
| 4, `root` | 25 | 2,447 names |
| 5, `new` | 2,289 | |
| 5, `seal` of the new | 340 | |
| 6, `start OLD`, `ours NEW`, `start NEW` | 110, 387, 111 | |
| 7, `in` | 4,560 | the comparison of OLD, COPY and NEW with their seals, 27 minutes; the writing at 55 MiB/s, some 36; the reading back at 152 MiB/s |
| 7, the first whole check | 52 | nothing found |
| 9, the second whole check | 58 | with the root image and the restart |
| the two starts and the way to recovery | 25 to 26 each | |

* **The steps add up to 3 hours 44 minutes,** 13,415 s, where the rehearsal took 75 minutes and three to three and a half hours were reckoned. `out`, `list` and `in` took longer than reckoned, and the starts in a guest less.
* **The upload into recovery went at 53 to 57 MiB/s,** where the rehearsal sent at 142 and 83 were reckoned from the network. Dropbear's cipher on the one processor of a session bounds it; `eth0` dropped no packet.
* **The second `e2fsck` prints the numbers of files and blocks of the first,** since the system writes inside its root image. The dates of the volume show that it wrote.

## Interfaces

* **Exit status** of `volmove` and `volmake`: 0 done; 1 stopped, after which the same command goes on, as when the second copy that `copy` has just written reads back wrong; 2 usage; 3 refused.
* **`out.record`, `in.record`, `back.record`:** a head that names the direction, the source's sum, the disk's serial, the partition's GUID, first sector and length and the number of pieces; then a line for each piece with its sum, once it is on its disk and has been read back, and a mark for each step around them. Every line ends with a sum over all before it, so a torn end, which is 4,096 bytes at most, the length of one flush, is dropped, and a changed line before it is refused.
* **`copy.mark`:** a JSON object, there once the comparison has ended well: `seal`, the sum of the `old.seal` with which the second copy was compared, and `image` and `copy`, the full names of the two files, which `in` reads again.
* **`old.seal`, `new.seal`:** what an image is: the sum of each piece, the runs of blocks in use, by the volume's own bitmaps, the sum of those, and the third sector.
* **`lists/`:** `old.list`, `new.list`, `root-old.list` and `root-new.list`, in `vollist`'s form, one line for each name. They hold every name of the volume and stay in NOTES. `root.sum` beside them is the SHA-256 of ROOT as `root` made it.
* **`volpeer`** reads requests on its standard input and answers on its output; its head comment has the form.

## Design

* **A piece is noted once it is safe.** `out` writes a piece to its file, flushes, reads it back and compares, and then notes it. `in` and `back` send a piece; `volpeer` checks the sum, writes, flushes, reads the disk again and answers with the sum of what it read. A start that goes on reads every noted piece again before it skips one.
* **Two bytes make a volume.** ext2 and ext4 are known by the magic at byte 1080, in the third sector. `in` and `back` make that sector zeros first, flush and read it back, and write it last, after everything else has been flushed, read back and compared. Between the two nothing takes the partition for a volume, and nobody runs `e2fsck` on it, which would look for a second superblock.
* **A volume from the second copy** is made under the name IMAGE`.making`, and its third sector names the copy until the end, so that a start that goes on knows its own file. It reads each piece back and writes those that differ.
* **What is written is what the bitmaps say.** Every block in use goes in, a zero one too, since the partition has old bytes there. Free blocks are not sent, but by `back`, which also restores those that differ, so that the partition has the sum it had at `out`; `-u` leaves them.
* **Before the first write** every used block of the image that goes in must be on its disk as it was sealed, for `back` too, since a wrong one found later would leave the partition no volume; the old volume must be whole in two files, both read again then, the machine must run recovery and start nothing else, the disk's model and serial and the partition's place, length and GUID must be the target's, nothing of the disk may be mounted, and the whole partition must still have the sum of `out`.
* **One receiver at a time.** A new `volpeer` ends the last and waits until it is gone, so that no write of an old connection lands after a new one's.
* **The new volume** is made with each feature named, with one inode for 32 KiB and the old volume's label, UUID, reserved share and answer to errors. `rsync` copies the files in two passes, first those with holes and then the rest without looking for any, so that a file that had none, a swap file or an image, gets none. The times of reading and then the flags come last, from the list, since a file with the flag `i` or `a` takes no other change, and may have two names.
* **The root image** is a volume of its own and is made by the same steps. It goes into the new volume under its old name with every block written, and `new` refuses a ROOT whose sum is not the one that `root` noted.
* **The list decides.** `vollist` writes for each name its type, rights, owner, size, times of change and of reading, link text or device number, flags, every extended attribute with its bytes, how many names the file has and which, whether it has holes, and the SHA-256 of its bytes. `volmake` compares the lists of the old and the new volume. Before it lists, the guest makes a small volume with an attribute of each kind, mounts it again and reads them, so that a kernel or a tool that does not show them ends the step.
* **Our own kernel has the last word before `in`.** `ours` starts it in a guest from a small root of its own, mounts the volume read-only by the type given and has it write the same list, which must be Linux's. `start` starts the installed system from the root image inside the volume, by its own command line, without a network and on a layer that is thrown away, and waits until the unit that checks each boot has ended well. A complaint of a file system or the block cache at the level of a warning fails it.
* **The guest** is the pinned nixpkgs' kernel, BusyBox, Python, e2fsprogs and rsync in RAM, for the PC that runs it: arm64 on the Mac, x86-64 on the testing PC. It sees the images as disks by their serials, the old one read-only, and shares only `lists/`.

## Limits

* Volumes have blocks of 4 KiB. An ext2 or ext4 volume with a journal to replay, orphans, or a feature that is not known here is refused.
* A copy of files does not keep a file's inode number and generation, its times of birth and of its last change of state, nor which of its zeros are holes. The list leaves them out.
* Nothing that remembers inode numbers was found. The attributes on an installed system are systemd's alone, `user.crtime_usec` on a journal and `user.random-seed-creditable`, and are copied. Rach2's overlay marks opaque directories and whiteouts and writes no `origin`; the containers here keep their layers as plain directories; the database of Nix knows paths and sums. git and ccache keep a file's number beside its times, see that it changed, and read the file once more. No mail store, no file index and no backup program that keeps numbers is part of the system.
* A directory's size is its file system's own and is not compared.
* A flag that ext4 does not let a user set would be in the old list and not in the new, and `new` then fails; ext2 volumes of Rach2 have none.
* The installed kernels, in both slots and the fallback's, must read ext4 before `in`. `boot` and `in` ask recovery's alone, and `ours` and `start` try the one in `guest-ours`.

## Tests

All of them run on made-up volumes, in memory, and remove what they make. They need `/dev/kvm` to be quick, `gcc`, `mke2fs` and `e2fsck`; the guest is `mkguest x86_64-linux build/tmp/guest`.

    python3 tools/lenovo/ext4move/prove/cuts.py -j 3 build/tmp/cuts
    python3 tools/lenovo/ext4move/prove/fuzz.py -t 60
    python3 tools/lenovo/ext4move/prove/makes.py build/tmp/guest build/tmp/makes
    python3 tools/lenovo/ext4move/prove/rehearse.py -g 6 -f 20000 build/tmp/guest \
        build/tmp/rehearsal volume machine out in back stops back upgrade

* `cuts.py` moves a volume of 256 MiB with 2,400 files in and back, with `volpeer` on a disk that keeps its writes in a cache until a flush, and starts anew after each cut: the power gone at each of the 294 writes and flushes, the network lost at each of the 754 messages, the other way taken after a cut, the external disk gone in each step, a wrong byte in the image before the first write and after it, in the record and on the disk, the first step on the installed system, `out` given again after `in`, and after a way back that stopped before its first write, a second copy that is missing, damaged, another's, wrong when it has just been written or too long for its disk, an image of the old volume that is, the way back from the second copy alone, and each refusal. The end is always the same bytes, and between the first write and the last nothing on the partition has the magic. `-p K/N` runs a part and `-k WORD` the cases with WORD in their name.
* `fuzz.py` changes the superblock, the descriptors and the bitmaps of small volumes, makes their checksums right again, and has `extfs.py` judge them: each is refused or gives runs inside the volume, within a bounded time.
* `makes.py` makes up a volume with every kind of name, type, right, owner, time, attribute, flag, link and hole, and has `volmake` list and make it. It then spoils one thing of each kind on a copy, 17 in all, and the comparison must name each and nothing else. A bit of ROOT that changed after `root` must be refused. Last, each disk goes away at several places of each step, and `volmake` is killed: no file may have its final name, and the same command must then end well.
* `rehearse.py` does the whole move with a machine in QEMU: an installed disk with the real loader, recovery and a small NixOS on Rach2, whose data partition it fills with made-up files. `volume` makes the disk with its files, on which no kernel of ours has worked, so that it can be made before the kernel is final, and `machine` gives it the loader, the kernels, recovery and the fallback of the tree and installs the system. The rest takes the steps in their order, the first by `volmove boot recovery` to the installed system, the last two with both whole checks, then the way back with the same trial start, checks and normal start, then the steps again with 20 stops, and last an upgrade of the system. The stops are the power gone at the end of step 1, before the first piece and at the last one, on both sides of the third sector's two writes, and with a byte of the disk changed meanwhile; `volmove` and `volmake` killed; the network and the external disk gone; a wrong byte in the new volume's file; a partition that changed after `out`, and one that is not clean. After each loss of power the machine starts recovery by itself. It needs `tests/system/generations`' inputs, a recovery that lets the tree's key in, which `make recovery-key` before the build gives it, and `guest-ours` beside the guest, and keeps its state and each step's seconds in the directory, which is yours to remove. `-g`, `-f` and `-m` set the partition's size, the number of files and their mean size, `-b` the GiB of large files of zeros beside them, `-r` the root image's size and `-i` the KiB of the partition for each inode; `-4` has our kernel read ext4 too, and starts the system from the new volume, in its file and in the partition.

The full shape, 137 GiB with 1.26 million made-up files of 8 GiB beside the system's own, 99 GiB in large files of zeros and a root image of 4 GiB, which [Results](#results) has, is

    python3 tools/lenovo/ext4move/prove/rehearse.py -4 -z 75 -b 99 -r 4 -i 64 -l 10 \
        build/tmp/guest /dev/shm/rehearsal volume machine out in back stops upgrade

It takes up to 30 GiB of `/dev/shm`, the second copy among them, and 4 GiB for each guest. `volume` to `in` run for an hour and a half, and `back` for half an hour more; `stops` go through steps 1 to 7 once more. `-z 75` makes the files of 75 directories in a hundred zeros, which take no memory and are listed, copied and sent as the others are, and `-l 10` ends the run when the computer has less than 10 GiB left. A phase that failed is given again once its fault is mended; the phases before it are not.
