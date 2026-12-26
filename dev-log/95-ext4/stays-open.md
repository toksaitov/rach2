# What stays open with ext4's release

The release takes the commit `5f63925424`; the installed version is `c6294dd20f`. The first table has the faults of the installed version that the release repairs, 134 lines, and the second what stays open with it, 77. The tests that did not run, or that nobody could judge, are at the end. A line names the first commit of its repair. The others are in [the plan](plan.md#faults-of-the-installed-system), and the faults of other projects in [upstream.md](upstream.md).

How to read the tables:

* **Order.** What can lose or damage a file stands first in each table. "What was not yet written" means what programs had saved in the last seconds before the fault, or could not save after it.
* **By reading.** The code of `c6294dd20f` was read for each line. "Yes, by reading" means that it has the fault, whether or not a test of this branch forced it. "Met on this branch" adds that a system of this milestone showed it in use or in its suites.
* **Seen.** The fault came up on the kernel of `c6294dd20f` itself, in a virtual machine. No fault here is known to have been met on the LENOVO.
* **Lines that say nothing.** A fault that a program could use on purpose is not described here: 18 lines at the end of the first table and 2 at the end of the second, whatever they put at risk. Their text is with the manager.

## Repaired in this release

| What a user would see | Are files at risk | Does the installed version have it | Repaired or left, and why |
|---|---|---|---|
| After the card in a USB reader was changed, data meant for the old card was written over the new one's | Yes, the new card's | Yes, by reading | Repaired in `fc1cfed813`: a changed card takes no more writes and comes as a new disk |
| `fsync` said that data was safe though the USB stick had lost it | Yes, what was just saved | Yes, by reading | Repaired in `59849e1ed5`: the program gets the error, and the stick comes as a new disk |
| The first `fsync` on a USB stick that refuses to say whether it is write-protected counted as done though the stick had not done it | Yes, what was just saved | Yes, by reading | Repaired in `8cd88e4fe9`: a flush counts as done only by its own answer |
| A USB hard disk that had stopped its motor failed each request, and its volume became read-only | Yes, what was not yet written | Yes, by reading | Repaired in `8cd88e4fe9`: the disk is started and waited for, up to 30 seconds |
| The first `fsync` failed on a USB stick that has no cache and counts short answers wrongly, and its volume became read-only | Yes, what was not yet written | Yes, by reading | Repaired in `5de6772912`: the stick's answer counts by the length it gives itself, as on Linux |
| A USB stick that needed more than ten seconds for one write was given up, and its volume became read-only | Yes, what was not yet written | Yes, by reading | Repaired in `1d63352ba8`: a read or a write has 30 seconds and a flush 60, as on Linux |
| A write that a USB stick had done, after it mended an error by itself, was answered as failed, and the volume could become read-only | Yes, what was not yet written | Yes, by reading | Repaired in `c145b829cf`: the write is good when all its bytes have moved |
| The end of an image written to a USB stick from recovery could be missing after an `fsync`, or after a power off without one | Yes, the end of the image | Yes, by reading | Repaired in `549bb2a56b`: both wait until the stick has the data |
| A loss of power while a partition on a USB stick grew, or while a kernel or a boot loader was replaced there, could leave no partition table or half a boot loader | Yes, the whole stick can be out of reach | Yes, by reading | Repaired in `8c288150b0`: each such write is on the stick before the next one begins |
| A stick of ext2 mounted with `sync` or `dirsync` and pulled after a change passed for one that was unmounted, and was not checked at the next mount | Yes, damage stayed unseen | Yes, by reading | Repaired in `b256dbe317`: the mark that it is in use is on the stick before the first change |
| `rach2-install --data`, given a second time, could make the data partition anew | Yes, all of `/data` | Yes, by reading | Repaired in `fd6605368b`: the volume there is checked and mended, and the run ends with nothing written when that fails |
| After one error of its link, or a slow return from a reset, a SATA disk was lost until the next start, and an `fsync` could be answered with nothing flushed | Yes, what was not yet written | Yes, by reading | Repaired in `8b67e67132`: the disk is looked for during a minute and a half, and what waits for it runs once it is back |
| When a disk had not answered for minutes, older data could come back over newer, in a file or in the memory of a program that was swapped out | Yes | Yes, by reading | Repaired in `ff9b43a79f`: the place of a write without an answer takes no other write until the disk has answered |
| After a SATA disk lost one command, every later write to it could fail until the next start, and its volume became read-only | Yes, what was not yet written | Yes, by reading | Repaired in `ddc82d46bd`: the disk's port is reset, and what was under way runs again |
| After a command that was given up while a SATA disk still worked on it, the next one could move the wrong data | Yes | Yes, by reading | Repaired in `dc8f0a665e`: the disk's link is reset before the next command |
| The whole system stopped when the port of a SATA disk did not come to a stop after an error | Yes, what was not yet written | Yes, by reading | Repaired in `3af48b2553`: the link is reset, or that disk alone is switched off |
| The whole system stopped when an NVMe disk did not come to a stop, or was gone from the machine | Yes, what was not yet written | Yes, by reading | Repaired in `4a0399703c`: that disk alone is switched off |
| A sound SATA disk that was slow could have a write or a flush failed by a program's page that had to be read at that moment, and its volume became read-only | Yes, what was not yet written | Yes, by reading | Repaired in `1646b50cec`: the write runs again; only the read of the page can fail |
| After the host of a virtual machine had slept, the machine's root could be read-only until its next start | Yes, what was not yet written | Yes, by reading | Repaired in `c33dc9a01d`: the sleep counts as a small part of the time a disk is given |
| In a virtual machine whose disk had stopped answering, a page of one program could be written over after another had been given it | Yes, whatever the page held | Yes, by reading | Repaired in `a52714afa6`: a request that is given up returns only once the disk is stopped |
| A disk on the old ATA driver that had paused for half a minute could put the next write at the place of the one before it, and that write was answered as good | Yes | Yes, by reading | Repaired in `145de8428b`: the command given up is ended in the drive too |
| `sync` could be answered as good though a disk on the old ATA driver had failed to write out its cache | Yes, what was just saved | Yes, by reading | Repaired in `28aeccbff8`: the failure reaches the `sync` |
| A write to a disk on the old ATA driver that was gone, or a read of its last sector, could be answered as done | Yes | Yes, by reading | Repaired in `bc67585646`: only a disk that says it is ready has ended a command well |
| A write to a disk on the old ATA driver that started again by itself in the middle of it, after a dip of its power, say, could be answered as done | Yes | Yes, by reading | Repaired in `477f036417`: the controller must confirm the transfer too, or the write fails |
| On an old computer whose processor moves the disk's data, a sector could be moved before the disk was ready for it | Yes | Yes, by reading | Repaired in `477f036417`: the disk has its time after each sector |
| A good write on the old ATA driver could be answered as failed when a read of a bad place failed in the same moment, and the volume became read-only | Yes, what was not yet written | Yes, by reading | Repaired in `4952dea807`: each command is judged by its own end |
| What a program still wrote to a loop device after its file was detached, or its stick pulled, could go into the file attached there next | Yes, the next file | Yes, by reading | Repaired in `903e2c0837`: the device is given to no other file before its last close |
| When a stick was pulled under a loop device and another file attached to it at once, an old block could be written into the new file | Yes, rare | Yes, by reading | Repaired in `f41ce8e8fe`: the device is given to nothing else until the last such write has ended |
| When a volume that had stopped at an error was unmounted and mounted again at once, an older block could be written over what the new mount had mended | Yes, rare | Yes, by reading | Repaired in `622c4cbf9b`: the unmount ends only once every write has ended |
| After a mount that failed at a write of its own, its older blocks stayed in memory and could be written later over another volume's | Yes, rare | Yes, by reading | Repaired in `c886e441ae`: what a refused mount leaves is written or dropped, as at an unmount |
| Files written to a volume in a loop device just after its mount could be gone at the next mount | Yes | Yes, by reading | Repaired in `e18e63ca7d`: a refused mount has let go of the device before another can begin |
| After a loss of power a file that grew later could show old bytes of its own where zeros belong | Yes, that part of the file | Yes, by reading | Repaired in `3e7099074b`: the end of the last block is made zeros before the file grows |
| A file that grew could take in what a program had stored behind its old end through a mapping, where zeros belong | Yes, that part of the file | Yes, by reading | Repaired in `908b5ce181`: the rest of the last page is made zeros before the file grows |
| A file closed for the last time while its volume was shut down or made read-only could miss its last size, blocks or times | Yes, that file | Yes, by reading | Repaired in `3b2b624818`: the last closes wait for the volume's writes, or are stored with them |
| On a damaged disk from elsewhere, a file that was cut could lose blocks it was to keep | Yes, that file | Yes, by reading | Repaired in `43312e5850`: the blocks to keep are counted right for every size |
| After a loss of power a name removed before an `fsync` could be back, or a file moved into a new directory could be without a name | Yes, the moved file's name | Yes, by reading | Repaired in `f3e04198c5`: both stay noted until the disk has them |
| After a loss of power a removed file was gone though a name given just before was not on the disk yet: a branch that `git gc` had packed, say | Yes | Yes, by reading | Repaired in `e8f67a6cd8`: a removal waits for those names and the directories above them |
| After a loss of power a file just removed or replaced could still have its name, with zeros past its first 48 KiB | Yes, the file that was replaced | Yes, by reading | Repaired in `6ddb2b808d`: the removal is on the disk before the file's blocks are cleared |
| After a loss of power a name just removed or replaced could lead to a file already freed, or a file could count fewer names than it had | Yes | Yes, by reading | Repaired in `ea4de482e9`: the removal is on the disk before the lower count |
| After a rename that failed half way at a block the disk could not read, the removal of the old name and a loss of power could leave the file without any | Yes, the name; the check puts the file into `lost+found` | Yes, by reading | Repaired in `4ae18218d0`: the new name is on the disk before the old one goes |
| After a failed read of the disk and a later loss of power, a file could show what the disk had held there before | Yes, that part of the file | Yes, by reading | Repaired in `c3f0bbac5c`: the file's size and blocks wait for its data, as any other file's do |
| On a volume without a journal mounted with `sync`, a write was answered while its bytes were in memory alone | Yes, at a loss of power | Yes, by reading | Repaired in `3292b0955e`: the write waits for the disk |
| The same for a write to a loop device whose file is on a volume mounted with `sync` | Yes, at a loss of power | Yes, by reading | Repaired in `3dbf58ad27`: the write waits for the disk |
| On a volume mounted with `sync`, a program that crashed was reported as ended while its core file was in memory alone | Yes, the core file, at a loss of power | Yes, by reading | Repaired in `c2d9730ca4`: the core file is on the disk first |
| With a swap file, not a partition, on ext2 with blocks of 1 or 2 KiB, old bytes could come back in a program's memory | Yes, whatever the memory held | Yes, by reading | Repaired in `785c615c47`: each page of the swap file has blocks of its own |
| Mousepad emptied the text when it was saved on a full disk | Yes, that text | Yes, by reading; seen on Linux too, since the fault is GLib's | Repaired in `7eeb502224`: the file stays as it was. Other programs are in the second table |
| A rename that failed part of the way on FAT32 or exFAT, at a bad block, could leave the file without a name, and the one it was to replace too | Yes | Yes, by reading | Repaired in `098a7e3f11`: both keep their names and bytes, or the rename is done |
| After a rename on FAT32 whose last write failed, an open file could be stored later over the entry of another | Yes, the other file | Yes, by reading | Repaired in `dd6048971e`: the open file goes with its new entry |
| After a removal on FAT32 or exFAT that failed part of the way, an open file could be stored later over the entry of another | Yes, the other file | Yes, by reading | Repaired in `098a7e3f11`: the name is back, or the open file counts as removed |
| When a stick was pulled, or the power went, while a file on FAT32 or exFAT was renamed over another, the name could lead to neither | Yes | Yes, by reading | Repaired in `403e1a165e`: the name leads to one of the two at every moment. An exFAT name with another system's own entries can still be gone between two writes; the bytes are kept for the check |
| A rename over an empty exFAT directory removed an entry there that only another system knows | Yes, that entry | Yes, by reading | Repaired in `8ed3c9065f`: the rename is refused, as the removal of the directory is |
| `syncfs` could say that a KRFFS volume was saved though it had stopped at an error | Yes, what was just saved | Yes, by reading | Repaired in `a6db07138d`: it answers with the error |
| A volume in a file of a FUSE mount could be damaged with no error, when the program that serves the mount had failed a write | Yes | Yes, by reading | Repaired in `fa18b7d5bc`: the next flush of the volume answers with the error |
| Through a FUSE mount that passes files through to files below, an append could go over another program's, a write could be undone by an older page, and an `fsync` could be answered with nothing on the disk | Yes | Yes, by reading | Repaired in `bf379cd01e`: each goes to the file below as if it were written there |
| After a FUSE mount's program had refused bytes kept for it, the `fsync` of their file could be answered as good, and that of another file fail | Yes, what was just saved | Yes, by reading | Repaired in `4d64be3fe4`: the error stays with its file, and each program that has it open hears of it once |
| On a FUSE mount that keeps writes in memory, a file looked up while another program closed it could keep an older size, and an append went over its end | Yes, the end of the file | Yes, by reading | Repaired in `bcf43c4ad5`: the size is asked for again |
| On a FUSE mount, a program that looked at a file while another cut it, changed its mode or gave it a link could bring the old state back, and an append went to the old end | Yes, the end of the file | Yes, by reading | Repaired in `b754a86c9b`: what the change left stays |
| After a read across 16 TiB in a file of a FUSE mount, bytes from there could be read as the file's first ones, and be written there | Yes, only in a file of that size | Yes, by reading | Repaired in `4e296a96cc`: nothing past 16 TiB is kept in memory |
| A file on a FUSE mount that was renamed to its own name could be removed, when the mount's program renames by a copy and a removal | Yes, that file | Yes, by reading | Repaired in `dcf175fb37`: the program hears nothing of such a rename |
| A package shared with a virtual machine could be deleted by Nix's collector while the machine used it | Only the package, which Nix can fetch again | Yes, by reading; seen on the testing host | Repaired in `bb7d8551fd`: a path that the collector does not see as in use is not shared |
| After a loss of power while a directory above 48 KiB grew, the check at a start stopped, and `/data` was read-only until a person ran `e2fsck` from recovery | No, no name is lost | Yes, by reading | Repaired in `e4f7756df7`: the new block is on the disk before anything names it |
| After a removal on a volume whose count of free blocks was already wrong, no later mount took the volume until `e2fsck` had run | No, but out of reach until then | Yes, by reading | Repaired in `0782a2fe6f`: the count stops at what the group has, and the volume asks for `e2fsck` |
| A volume whose check in recovery was cut short, for want of memory, say, was passed over from then on as one that only a person can mend | No | Yes, by reading | Repaired in `5befeaea48`: the next restarts try again, three times at most |
| After a loss of power while the boot menu was written, every start could go to recovery or to a trial, with no menu shown | No | Yes, by reading | Repaired in `bfdcf39809`: the disk has the old menu or the new one, whole or cut short, and nothing of a cut one runs |
| After such a loss of power, a check of a damaged volume or a trial that was armed later did not run | No | Yes, by reading | Repaired in `a368c198b1`: the cut piece is taken out before another is put in |
| An entry that a person had put into the boot menu could be gone after the next check was armed or trial made, and with Windows line ends a trial could start the image of the one before | Only that entry of the menu | Yes, by reading | Repaired in `9a5446e85e`: only Rach2's own block goes, whatever the line ends are |
| With a boot menu of the user's own whose last line ends in a backslash, the machine could go to recovery's check at every start | No | Yes, by reading | Repaired in `5271d58340`: such a line is taken out before a block is put behind it |
| With a boot menu of 4 MiB, where 8 KiB are usual, `bootctl` could write past its own memory | Not known; only root can give it such a menu | Yes, by reading | Repaired in `be63f09328`: the menu is refused as too long |
| When a menu of the user's own did not end in a newline, GRUB could drop its last entry | Only that entry of the menu | Yes, by reading | Repaired in `13d081ef6f`: the last line gets its newline |
| When a new system was staged from another one, the links by which the data partition finds its present system could be replaced | No, only those links | Yes, by reading | Repaired in `c1a1c34640`: links that are there stay, also where they lead nowhere at that moment |
| A loop device over a volume that had failed could not be detached, so the volume stayed mounted until the next start | No | Yes, by reading | Repaired in `a33968a81b`: the detach goes on, and the failure is in the log |
| After a stick was pulled, its volume could stay mounted though the loop device on it was no longer used | No | Yes, by reading | Repaired in `56cb9d6bcf`: the last unmount lets go of it |
| `fsync` through an overlay could report an old error again at each call | No | Yes, by reading | Repaired in `0f548411b2`: each open file hears of an error once |
| After a move on exFAT whose last write failed, `..` of the moved directory could lead to the one it had left | No | Yes, by reading | Repaired in `83bdd350ad`: it leads to where the directory is found |
| A file or a directory that could not be made on FAT32 or exFAT could have its name there later all the same, or keep space taken | No | Yes, by reading | Repaired in `403e1a165e`: no name is left and the space is free, unless the disk took neither write |
| A removed file on FAT32 or exFAT that was still open could have the number of a file made after it | Not known | Yes, by reading | Repaired in `403e1a165e`: it has a number of its own |
| Large writes to FAT32 and exFAT were slow, since each 64 KiB were flushed to the disk by themselves | No | Yes, by reading | Repaired in `aeb8b66e1e`: a piece has up to 1 MiB |
| A volume could be made read-only while a program still wrote a file there through an overlay or a FUSE mount, whose next write was refused | No, the program hears of the error | Yes, by reading | Repaired in `a141bbd00a`: `mount` says that the volume is busy |
| When a volume was made read-only while an overlay copied a file to it, the open of that file failed, and the copied part kept its space | No | Yes, by reading | Repaired in `ea2ae3ad08`: `mount` says that the volume is busy |
| A file removed through an overlay could keep its space for a while, and the volume was marked for a check at a shutdown | No | Yes, by reading | Repaired in `d3f2c67893`: the space is free when the removal returns |
| A program that watched a file heard nothing of what was read and written there through a FUSE mount that passes files through | No | Yes, by reading | Repaired in `5d32f82d5a`: it hears of both |
| On a FUSE mount, a signal could end the making of a file with an error though the file was made | No | Yes, by reading | Repaired in `cbb6a451d2`: the open succeeds |
| After a direct read or write on a FUSE mount had reported refused bytes, `close` reported them again | No | Yes, by reading | Repaired in `3655cd0f4d`: they are reported once |
| A long write at 16 TiB or past it could fail on a FUSE mount that keeps writes in memory | No, the program hears of the error | Yes, by reading | Repaired in `57eb875688`: it goes to the mount's program in pieces |
| Programs were ended for want of memory while pages of large mapped files stayed in memory unused | No, only what the program had not saved | Yes, by reading | Repaired in `65a78a1e66`: such pages are given back while the file is mapped |
| A program could be ended for want of memory while a large mapped file was written to the disk | No, only what the program had not saved | Yes, by reading | Repaired in `1a0a99914b`: the writing rests now and then, and the pages are given back |
| A removal through an overlay could wait for ever while root remounted the volume below | No | Yes, by reading | Repaired in `7cc77256f8`: the removal waits outside the volume |
| Taking the Intel graphics card from its driver could wait until a restart, and a device given to a virtual machine could stay held | No | Yes, by reading | Repaired in `76c5f8a830`: both end |
| After a USB device was pulled in the middle of a request, the devices plugged in after it could be refused until the next start | No | Yes, by reading | Repaired in `854d73e6a2`: each device begins anew, whatever the one before it left |
| No container of `runc`, and so of Docker, started | No | Yes, by reading; met on this branch | Repaired in `6c0097247a`: they start; a wrong lookup below `/proc` was the cause |
| On a FUSE mount, a directory looked up while another program renamed it could lose its place, and `..` failed in it | No | Yes, by reading | Repaired in `14c588f435`: it stays where it was found |
| The same after a rename to another case of the same name, on a FUSE mount that takes no regard of case | No | Yes, by reading | Repaired in `e6567395fb`: the directory keeps its place |
| A build by Nix could end as failed though it had been made | No | Yes, by reading; met on this branch | Repaired in `e4e46dc132`: a group of processes that reads empty can be removed |
| A semaphore could have a wrong value after a program that had asked for its changes to be undone | No | Yes, by reading | Repaired in `927e790ed2`: the undo is the sum of the changes |
| A program that had another's table of mounts open could not read it any more once that one had ended | No | Yes, seen | Repaired in `b7309d2c48`: the table is read on |
| A 32-bit program that listed a directory could get an error in place of the names | No | Yes, seen | Repaired in `15a1d57bfc`: it gets the names that fit |
| A program that had just been written could fail to start, since its file stayed open for a moment | No | Yes, seen | Repaired in `0046972252`: the close ends the file's use at once |
| On a machine of 32 MiB a volume could be refused at its mount for lack of memory though the memory was there | No | Yes, by reading; met on this branch | Repaired in `a80563b6d6`: the mount asks again once memory was given back |
| Recovery on a machine of 32 MiB could not grow a volume: `resize2fs` was ended for lack of memory | No | Yes, seen | Repaired in `2d4155b6aa`: the kernel takes less memory there |
| On machines with less than 2 GiB the kernel kept up to 640 KiB too much for names | No | Yes, by reading | Repaired in `4d4ff9c7f0`: the table goes by the memory |
| After a grow of a volume that was cut short, the check at the mount called sound blocks lost | No | Yes, by reading; met on this branch | Repaired in `e43615f5b1`: they are counted for what they are |
| A service, a container or a terminal session could get as little as half of its share of a busy processor | No | Yes, by reading; met on this branch | Repaired in `bf08d998cb`: each gets its share |
| QEMU could keep a processor busy without end. This is the likely cause of the two virtual machines that stopped on the testing host on 23 December, which is not proved | No | Yes, by reading | Repaired in `4ebafe753e`: the wait that QEMU asked for is answered |
| A virtual machine that was told to power off could run on without it | No | Yes, by reading; seen on Rach2, the version not noted | Repaired in `034b4941ec`: QEMU has a patch |
| In the kernel's debug shell, `poweroff`, `reboot` and the commands that write a file could wait for ever | No, but the machine then has to be switched off | Yes, by reading | Repaired in `28ea759de0`: they end |
| `eject` from a 32-bit program failed | No | Yes, by reading | Repaired in `4dd4a9ca62`: the stick is ejected |
| The eject button of the file manager unmounted a USB disk and then showed an error | No | Yes, by reading; met on this branch | Repaired in `7bdf536e32`: the button succeeds |
| A USB stick that was pulled without an eject did not open when it was plugged in again | No | Yes, by reading; met on this branch | Repaired in `60562e6a5e`: the stick opens |
| TinyCC built some programs wrongly. The installed version has this TinyCC in its small second system; its kernel is built by GCC | No | Yes, by reading | Repaired in `5f7377b5c6`: TinyCC has a patch |
| A program heard nothing of urgent data on a TCP connection | No | Yes, by reading | Repaired in `75e99173d4`: it works as on Linux |
| Attributes that Linux had set on pipes, devices and links were listed and could not be read | No | Yes, by reading | Repaired in `c6d418e99f`: they are read and set as on Linux |
| A program that watched a directory was told of its unmount without the mark that it is a directory | No | Yes, by reading | Repaired in `8a72a4fa7c`: the mark is there |
| The log named a volume that had stopped once for each of its mounts, or as `/` though it was not the root | No | Yes, by reading | Repaired in `ad402043cc`: it is named once, by its place |
| Recovery's greeting named the check of the root alone, and `e2fsck` typed by its name was not found | No | Yes, by reading | Repaired in `cc07a0aad8`: it names the check of the data partition too |
| An upload into recovery over a line with some delay ran at a twentieth of the line's speed | No | Yes, by reading | Repaired in `5db0327a63`: it uses the line |
| The manual page of `mount` said that `/proc/mounts` leaves out a volume's own options | No | Yes, by reading | Repaired in `c0b680ba89`: the page has what is shown |
| a fault repaired in this release | - | - | - |
| a fault repaired in this release | - | - | - |
| a fault repaired in this release | - | - | - |
| a fault repaired in this release | - | - | - |
| a fault repaired in this release | - | - | - |
| a fault repaired in this release | - | - | - |
| a fault repaired in this release | - | - | - |
| a fault repaired in this release | - | - | - |
| a fault repaired in this release | - | - | - |
| a fault repaired in this release | - | - | - |
| a fault repaired in this release | - | - | - |
| a fault repaired in this release | - | - | - |
| a fault repaired in this release | - | - | - |
| a fault repaired in this release | - | - | - |
| a fault repaired in this release | - | - | - |
| a fault repaired in this release | - | - | - |
| a fault repaired in this release | - | - | - |
| a fault repaired in this release | - | - | - |

The release also repairs faults that the installed version does not have. Most came with the work on ext4 and were found by its review. One could stop the 32-bit kernel, and the installed one is the 64-bit kernel. Two repairs are of comments alone.

## What stays

| What a user would see | Are files at risk | Does the installed version have it | Repaired or left, and why |
|---|---|---|---|
| `e2fsck`, run by a person on the file of an ext2 image that is mounted to read, is undone in part when that mount is then made writable | Yes | Yes, by reading | Left: Linux does the same harm, and only a person's own command reaches it. The Readme of ext2 warns of it |
| After a loss of power while a file of very many pieces grew on ext4, `e2fsck` of NixOS or of another Linux stops at that file, and with `-y` takes blocks from it. Rach2's own takes it as it is | Yes, only by the other `e2fsck -y` | No, it has no ext4 | Left: the change is on `later/size-with-mapping`, 78bb09d345, and has not run |
| When the power goes while a file is cut on ext4, `e2fsck` of NixOS or of another Linux can give the file its old length or old bytes, take its attributes, or count its blocks wrongly; it gives up on a superblock that is half written | Yes, that file, only by the other `e2fsck` | No, it has no ext4 | Left: these are faults of e2fsprogs. Ours has patches, and it is what recovery runs at a start |
| A disk on the old ATA driver that starts again by itself in the middle of a flush has the flush answered as done, though its cache is gone | Yes, what was just saved | Yes, by reading | Left: a disk does not say so, and Linux tells nothing either |
| Other programs that save through GLib can empty a file on a full disk, as Mousepad did | Yes, that file | Yes, by reading | Left: the fault is GLib's, repaired in its 2.91.1; a patch now would rebuild most of the system |
| After a loss of power `git` can miss what it has just written, when a program syncs the file it renames and not the others that it names | Yes, that work | Yes, by reading | Left: the program does not ask for the others to be saved. Whether a volume with a journal has it too is not known |
| TinyCC on a full disk leaves a program cut short and says that it succeeded | Yes, the program it was building | Yes, by reading | Left: a fault of TinyCC's own |
| When the card in a USB reader is changed and the reader's reason for a refusal arrives in part, the next write goes to the card that is in it | Yes, the new card's | Yes, by reading, there for every reader | Left: no common reader is known to do it |
| After a loss of power, a file that was being written has only what was on the disk some seconds before | Yes, the last seconds of a file nobody synced | Yes, by reading | On purpose, as on Linux |
| One write of a file's data that the disk refuses makes an ext3 or ext4 volume read-only, where Linux goes on | Yes, what was not yet written | No, it has no journal | On purpose: nothing more is written to a disk that failed |
| A write that waited more than half a minute behind others, and that a SATA disk then loses, is given up just before it would have been sent again | No, the program hears of the error | Yes, and there the whole fault of the first table | Left: rare, and with an error |
| A command that an NVMe disk never answers is given up after two minutes, and the disk is not reset for it, as Linux does after 30 seconds | No, the program hears of the error | Yes, by reading | Left: that reset would be of every disk on the controller |
| One passing error of a SATA link or of a stick fails the request, where Linux tries again | No, the program hears of the error | Yes, by reading | Left; for a stick on purpose, since the lost answer may have said that the card was changed |
| At an error of a SATA disk that does not stop, the machine stands still for up to 3 seconds, or up to 14 when several commands were under way | No | It stops for good there | Left: Linux sleeps meanwhile |
| A SATA disk that is away after a reset is not looked for again at an early point of the start, or with a controller that has no interrupt | No, the program hears of the error | It never looks for the disk there | Left: only where the driver has to poll |
| A SATA disk that needs more than 29 seconds to come back is reset again, and given up at the third time, where Linux waits 35 | No, the program hears of the error | It gives such a disk up after 5 seconds | Left: rare |
| A SATA disk that fails its commands just as it takes one more, and then needs some seconds, holds the machine for up to 7 seconds, once | No, the program hears of the error | Up to 10 seconds there | Left: rare |
| After a USB stick was reset, one more request can fail | No, the program hears of the error | Yes, by reading | Left: the repair needs a real stick to prove it |
| A USB stick that counts the bytes it moved wrongly has its reads and writes failed | No, the program hears of the error | Yes, by reading | Left: Linux learns such sticks by their answers, which Rach2 does not yet |
| The time that a request to a USB stick has, two minutes, begins when it is taken and not when it is sent | No, the program hears of the error | Yes, by reading | Left: only a very long queue shows it |
| A dead disk with data still to write holds up a restart for some minutes | No more than the dead disk has lost | Yes, by reading | Left: the wait ends by itself |
| A power off does not wait for another processor that is stopping a virtual machine's disk | No, the disk was told to stop by then | Yes, by reading | Left: nothing is known to go wrong by it |
| On ext4, a directory in very many pieces whose move fails at a block that cannot be read can keep a wrong `..` | No, it has its old name, and `e2fsck` mends it | No, it has no ext4 | Left: it needs a failing disk |
| After a grow of a volume that was cut at one step, `growroot` does not grow it when it is run again; `e2fsck -fy` by hand mends that. `e2fsck -n` finds the fault and still ends as if there were none | No | Yes, by reading | Left: Linux's tools do the same |
| A piece of the boot menu that a loss of power left there earlier can start one image at every start with no menu shown, until `bootctl config` puts a menu in | No | Yes, by reading | Left: nothing tells it from an entry of the user's own. This release leaves no such piece |
| An entry that a person has put behind one of Rach2's blocks in the boot menu can be lost when the power goes while that block is replaced | Only that entry of the menu | Yes, and there the menus can be mixed | Left: the menu in front of it stays |
| In a boot menu that an older `bootctl` left with a line ending in a backslash before its block, each start can go to recovery until the block is replaced | No | Yes, by reading | Left: only a menu written earlier has it |
| With Windows line ends in the boot menu, `bootctl status` can print a stray character | No | Yes, by reading | Left: only the print is wrong |
| The installer says that it erases everything on the disk, but a data volume there that is sound is kept with its files | No, they stay; who gives the computer away must erase it | Yes, by reading | Left: keeping it is on purpose, and the text says more than the installer does |
| `/data` can fill up, and nothing on the desktop says so before a save fails | No, the program hears of the error | Yes, by reading | Left: it needs a small program in the session |
| On a volume without a journal, a write that lacks room for all its bytes writes nothing, where Linux writes what fits | No, the program hears of the error | Yes, by reading | Left; a volume with a journal does as Linux does |
| The first removal after a failed write on another volume can be answered with an error, once | No | Yes, by reading | On purpose: it says that a copy there may not be whole |
| The space of a removed file that was still mapped can come back some seconds late | No | Yes, by reading | Left: the next pass of the kernel gives it back |
| A program that watches a directory is told of a move when a file is renamed to itself, where Linux tells nothing | No | Yes, by reading | Left for later: a difference from Linux that loses nothing |
| On FAT32 and exFAT, a program that watches a file can be told of what is done to another one, after a rename or a removal | No | Yes, by reading | Left for later: a difference from Linux that loses nothing |
| Volumes with some rare features of ext4 are refused by name: `meta_bg`, `mmp`, `ea_inode`, `inline_data`, `large_dir`, `casefold`, `encrypt`. So are those above 64 TiB | No | No, it has no ext4 | Left: `mkfs.ext4` sets none of them by itself on a usual disk |
| Volumes with `uninit_bg`, `bigalloc`, `quota`, `project` or `verity`, and ext4 without a journal, are read and not written. Older versions of `mkfs.ext4` set `uninit_bg` | No | No, it has no ext4 | Left for later: such volumes can be read |
| A volume that asks for another way of keeping its data than `ordered` is mounted as `ordered`, with a line in the log | No | No, it has no journal | Left: `ordered` is Linux's default |
| A copy of a file with holes takes its full size, since a program cannot ask where the holes are | No, the copy is right | Yes, by reading | Left for later: a difference from Linux that loses nothing |
| No program is told when a file was created, though ext4 keeps it | No | Yes, by reading | Left for later: a difference from Linux that loses nothing |
| A program that asks for a signal when a file has input gets none | No | Yes, by reading | Left for later: a difference from Linux that loses nothing |
| ext2 with blocks of 1 or 2 KiB is slow | No | Yes, by reading | Left: a repair is large. ext3 and ext4 are not slow there |
| On ext3 an `fsync` beside a large copy takes about 98 ms, on ext4 13 | No | No, it has no journal | Left: a file of ext3 cannot mark a block as not yet written, which is what saves ext4 the wait |
| The unmount of ext2 on a slow disk takes long, since its blocks go one after another: two minutes for 2,000 blocks of 52 ms each | No | Yes, by reading | Left for later: it is only slow |
| On the 32-bit kernel a message names a block past 16 TiB by the wrong number | No, only the message | No, its kernel is the 64-bit one | Left for later: the checks use the right number |
| A core file in `/dev/shm` stops at 16 TiB, and nothing says so | No, only a core file of that size | Yes, by reading | Left: no larger file fits there |
| A damaged list of removed files on ext4 is not judged when the volume is mounted to read, where Linux refuses it | No, a mount to write refuses it | No, it has no ext4 | Left for later: a difference from Linux that loses nothing |
| A file whose size is past the largest that its volume can have still opens | No, a write there fails | Not known | Left: so the file can be cut |
| On ext4, a block that two files name has its checksum judged for the first alone | No, both can be read, and `e2fsck` finds it | No, it has no ext4 | Left for later: `e2fsck` finds it |
| On a full ext4 volume of files in very many pieces, a write into reserved space can still find no room | No, the program hears of the error | No, it has no ext4 | Left for later: it is rare, and with an error |
| On ext3 and ext4, space taken and given back in one step is free only a moment later | No | No, it has no journal | Left: it comes back by itself |
| When the power goes while a range is cut out of an ext4 file of very many pieces, or put in, the file can have it done in part | Not known; Linux does it in steps too | No, it has no ext4 | Left: Linux does the same |
| The second system on the disk and the root image stay ext2, and `rach2-install --update` writes ext2 there | No | Yes, all its volumes are ext2 | On purpose, until the release after the volumes have moved to ext4 |
| The file manager stays in the folder of a disk that was pulled out, and says `Permission denied` | No | Yes, by reading | Left: Thunar does the same on Linux |
| `findmnt --verify` warns of a line in `/etc/fstab` that is right | No | No, its table names one type for each volume | Left: a fault of util-linux |
| `debugfs` drops an attribute without a word on a volume that lacks the feature | Only the attribute that a person sets with it | Yes, by reading | Left: a fault of e2fsprogs |
| When memory is short beside a large write, the kernel can stop looking for memory early in a round | No | No, it has no such round | Left: the next round goes on |
| A limit on the memory of a group does not take back the pages of mapped files that no program uses | No | Yes, by reading | Left for later: a difference from Linux that loses nothing |
| A program that goes through a mapped file larger than the memory, piece by piece, is slow on ext2: 11.6 seconds for 320 MiB | No | Yes; 12.7 seconds before this branch's change | Left for later: it is only slow |
| When memory is short, an unmount just after a program let go of a mapped file can find the volume busy | No | Yes, by reading | Left: a second try succeeds |
| On a FUSE mount whose program gives a new file the number of one still in use, each look at the new one fails until the old one is closed | No | Yes, by reading | Left: Linux keeps the two apart |
| On a FUSE mount, a file with two names of which one is removed can fail to tell the next open that bytes kept for it were refused | No more than the mount's program refused; `close` tells it | It never tells the next open | Left for later: `close` tells it |
| The kernel for tests of locks reports a fault for one FUSE mount upon another where there is none | No | Its source has it, its kernel is built without the report | Left: no lock is wrong |
| A store into a very large mapped file can wait when memory is in small pieces | No | Yes, by reading | Left for later: a difference from Linux that loses nothing |
| A program that writes a file in memory is told that the disk is full, where Linux says that memory is short | No, the program hears of the error | Yes, by reading | Left for later: a difference from Linux that loses nothing |
| On a FUSE mount, a signal that a program handles can end a call with an error, where Linux goes on | No | Yes, by reading | Left for later: a difference from Linux that loses nothing |
| A program is ended when swap is 90% full and memory is short in the same second, where systemd's rule asks for full memory too | No, only what the program had not saved | Yes, by reading | Left: the limit is the one of systemd |
| The kernel takes more memory than it needs for its list of evicted pages: 128 KiB in place of 64 on a machine of 32 MiB, 32 MiB in place of 16 at 4 GiB | No | Yes, by reading | Left: the change is on `later/shadow-by-frames`, ab7876d3bf, and waits for a measure |
| A 32-bit program on the 64-bit kernel cannot read or set the processor's registers in groups, and no program can ask a disk for one old setting of its read-ahead | No | Yes, by reading | Left for later: a difference from Linux that loses nothing |
| The current directory in a `/proc` that is mounted nowhere is shown as if it were mounted, where Linux says `(unreachable)` | No | Yes, by reading | Left for later: a difference from Linux that loses nothing |
| When Rach2 is itself a virtual machine on a PC whose processors' clocks disagree, the clock of a virtual machine inside it can run back by half a microsecond | No | Yes, by reading, but it is no virtual machine | Left: Linux does the same |
| In the kernel's debug shell, `exec` ends at once for a program that needs shared libraries | No | Yes, by reading | Left: a static program runs and can start any other |
| A program that lists a directory into memory it may not write in part gets an error, where Linux gives the first names | No | Yes, by reading | Left for later: a difference from Linux that loses nothing |
| A TCP connection that its program has closed keeps the socket's number in `/proc/net/tcp`, where Linux shows 0 | No | Yes, seen | Left for later: a difference from Linux that loses nothing |
| A process that is ending is listed in its group a moment longer than on Linux | No | No, it hides it too early (first table) | On purpose: a group that reads empty can be removed |
| a fault that stays | - | - | - |
| a fault that stays | - | - | - |

[upstream.md](upstream.md) has three faults more that no user of Rach2 meets: two of Linux's own driver for ext3 and ext4, and one of QEMU that only our tests of a loss of power met. No fault of another project has been reported yet; a report needs the owner's yes.

## Tests that did not run or were not judged

As of 09:00 (UTC+6) on 26 December 2026. The preparation of the release and the last group of suites were still running.

Not run:

* `games/crysis.load`: there is no saved game for it to load (#6820).
* No suite runs on Windows or on the Mac for this release, by the owner's rule.
* The release's own steps on the LENOVO, its install and its native cases, come with the release. There `gpu/igt-kms.6` runs once more if it fails by one late frame (#6815). One trial start, of `9ce98a809b`, passed on 25 December.

Not judged yet. They wait for an hour in which the testing PC does nothing else:

* The clock cases of KVM: `unit-tests`, `unit-tests-nested`, `unit-subset-nested`, `selftests` and `selftests-nested`. The clocks of that PC's processors disagree by about half a microsecond, and `kvmclock_test`, `hyperv_clock`, `tsc_scaling_sync` and `kvm_clock_test` measure less than that. If no quiet hour comes, these four stay not judged; the other tests of the five cases count.
* `webgl.firefox-webgl1-02` and `virgl.webgl-firefox-webgl2-07`: some of their pages are too slow beside other work.
* `d3dvenus.wine-proton-d3d9-device`: a limit of 5 seconds in DXVK passed beside other work.

Not judged at this commit:

* `host.host.tests` failed at `35378eaafe` in `timerfd` and `timerfd250` alone. The fault was the test's, repaired in `5f63925424`, and the preparation judges it.
* `browser`, `webgpu`, `obs` and `video` run now, at `35378eaafe`.
* Most suites ran once, at `defdfe1a0b`, and what failed ran again at `35378eaafe`. They do not run again at `5f63925424`.

Not tried at all:

* A real SATA or NVMe disk that fails, a real card reader or stick that does, and an old computer with the old ATA driver. Those faults were forced in tests or read.
* A loss of power inside a block of 4 KiB, as a disk with sectors of 512 bytes allows, and with it an ext4 superblock torn between its two sectors.
* On the 32-bit kernel, each protection of ext4 taken out by itself, to see its test fail. That was done on the 64-bit kernel; on the 32-bit one only for the order of the locks.
* The start of Steam on ext4 was not timed, and what it writes was not counted.
* The user test was in QEMU, and its last round was at `a2ce296344`. It did not see what came later.

One fault of the tools for tests stays: a full run that is stopped copies the disks of its failed cases a second time.
