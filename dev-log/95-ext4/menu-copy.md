# The boot menu's copy

`bootctl` wrote `/boot/boot.cfg` over the old text, sector by sector. A loss of power there could lose an entry that a person had put behind Rach2's own, or leave the rest of one, which GRUB ran at every start with no menu shown. Since #7289 the new menu is written whole beside the old one, and one write changes to it.

## What the loader and the disk allow

* GRUB finds the menu by its name: the stub does `source /boot/boot.cfg`, through the first FAT. So the name can lead to other clusters, and a disk installed before needs no new stub.
* A disk writes one sector of 512 bytes at once. A directory entry has 32 bytes, so the entries of `boot.cfg` and of a second file, `boot.bak`, can lie in one sector, and one write exchanges the clusters they name.
* The menu has 8 KiB, and the boot partition of 40 or 64 MiB has room for a second one.
* A volume without 16 free clusters whose entries lie in one sector of the FAT, or without a free entry in the menu's directory sector, has its menu written in place as before. When that write moves a person's text, `bootctl` says first that a loss of power can lose it.

## The writes

1. Once for a disk: the copy's data into free clusters, their sector of the second FAT and then of the first, the count of free clusters, and the directory sector with the new name. A loss of power before the last one leaves at most 16 clusters taken by no file. Between the two FATs' writes it leaves them different, which the next command that writes puts right; an older `bootctl` refuses the volume until then.
2. The new menu into the copy, its first sector last. Until then that sector says that the copy is not whole.
3. The directory sector, which exchanges the two files.
4. The same text into the other file, which is the kept copy from then on.

Each write is on the medium before the next begins, as before (`O_DSYNC`).

A menu that is damaged all the same, by an older `bootctl` or another program, is put back from a kept copy that is whole, at the next start of the installed system or by the next command that writes. Each line that the copy lacks is said on the console and in the kernel's log. When a start finds a whole menu that differs from the copy, the copy is made the same, so that a change by another program is kept too.

## What ran

On 2026-12-27:

* `bootmenu_hosttest` builds the volume again behind each write of an update and reads the menu by a reader of its own. With the old code and a full menu, 12 of the 14 states had neither the old menu nor the new one whole, and in 8 a person's entry was lost. With the new code every state has one of the two, on a small menu, a full one, one with a copy and one without, and the command run again ends with the new one.
* `machine.menu.staged` cuts the menu in a guest, on both architectures: GRUB reports the error and starts the machine from the stub, its system puts the menu back and says so, and the next start has both staged entries again. The kernel's vfat then reads both files with the same bytes.
