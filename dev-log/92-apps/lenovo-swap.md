# The Lenovo's swap partition

The Lenovo's installed root, GPT entry 3, shrinks from 64 GiB to 48 GiB, and the 16 GiB it gives up become entry 7, a swap area labelled `swap`, which `nix/memory` names. Entries 5 and 6 stay as they are. Debian on entry 5 does the disk work, as for 76-15c ([lenovo-storage.md](../76-display/lenovo-storage.md)), with [`lenovo-swap/swappart.sh`](lenovo-swap/swappart.sh); the step's commands are on task 6590's issue.

| Entry | Name | Sectors before | Sectors after |
|---|---|---|---|
| 3 | Rach2 root | 266240 to 134483967, 134217728 sectors (64 GiB) | 266240 to 100929535, 100663296 sectors (48 GiB) |
| 7 | swap | none | 100929536 to 134483967, 33554432 sectors (16 GiB) |
| 6 | Rach2 data | 134483968 to 421287935 | the same |
| 5 | Debian | 421287936 to 488396799 | the same |

## Rehearsal

On 19 December, on the testing host:

* The disk: a sparse file of the Lenovo's 488397168 sectors, with the disk GUID, entry 3's and entry 5's GUIDs and the six entries of the table 76-15c left, an ext2 file system of 64 GiB on entry 3 holding a copy of `/etc` and a 1 GiB file of random bytes, and one of 136.8 GiB on entry 6 holding an 8 MiB file of random bytes.
* The reference, Linux in QEMU, with the file on a loop device and swap off: `SWAPPART_DISK=/dev/loop0 sh swappart.sh` ran in 5 s and exited 0. It shrank entry 3's file system to 12582912 blocks of 4096, wrote the table with entry 3 at 100663296 sectors and entry 7 at 100929536, 33554432 sectors, type Linux swap, name `swap`, and made the swap area, `LABEL=swap`. The diff of the table was entry 3's size and entry 7's line. A second run did nothing and exited 0. Both files read back with their SHA-256, and the SHA-256 of entry 6's whole device was unchanged.
* Rach2 in QEMU, the console system with `nix/memory` and this disk as its third: `/proc/partitions` had `disk2p7` at 16777216 KiB, `/dev/disk/by-label/swap` led to it, `/proc/swaps` had it at priority 10, no unit failed, and the boot took 29.5 s of user space.

On 20 December, on the testing host, the check between the shrink and the table: `e2fsck -fn` on entry 3 once `resize2fs` has run, which stops the script with "nothing in the table changed: tell the manager" when it finds a fault, so that the table is never written over a file system the shrink damaged.

* The disk: as above, its table written by `sfdisk` and its file systems made with Rach2's `mke2fs` defaults. Entry 3 held a copy of `/etc`, a 1 GiB file of random bytes and 64 top-level directories with a 24 MiB file of random bytes each, 24 of which began past the 48 GiB end, so that the shrink moved them; entry 6 held an 8 MiB file. Two qcow2 overlays of it were virtio disks of a Debian 13 guest with the kernel and e2fsprogs the Lenovo's Debian has, 6.12.115+deb13.1 and 1.47.2.
* With a `resize2fs` that ran the real one and then cleared one file's inode with `debugfs`, the script stopped after 5 s with exit 1 at the new check, whose report in `/root/swappart/e2fsck-p3-shrunk.txt` named the cleared inode, and the table read byte for byte as found. A second run stopped at the same check.
* With the real `resize2fs`, the script exited 0 after 7 s, the new check clean at 12582912 blocks; the table's diff was entry 3's size and entry 7's line, and a second run did nothing and exited 0. The 690 files on entry 3 and the file on entry 6 read back with their SHA-256, and both file systems checked clean.

What the rehearsal does not show: how long `resize2fs` takes on the Lenovo's root, which holds the GNU system; and Debian's refusal to re-read a table while entry 5 is mounted, after which the script tells the kernel the new entries through `partx`, as 76-15c's did.

## On the Lenovo

On 20 December, from the Mac, in one Debian boot that #6630's reference run shared, under the Lenovo's lock for task 6590:

* Before the boot, the owner's home, `/var/lib/tailscale` and `/var/lib/rdp` were copied to the Mac with a tar, 40 GB of 203198 files, which `build/runs/6590-keep` of the main checkout keeps beside the SHA-256 of each file as read on the machine. Every file unpacked with its hash but one: the Mac's file system, which ignores case, wrote a Python runtime's `terminfo/e/eterm` over its `E/Eterm`, which the tar holds with the machine's hash.
* Debian's root took only the key the repository once published, `rach2-root`, and none of the Mac's. The step signed in with it once and replaced it with the Mac's own key, `tools/flow/machine_key.sh -p`, which every later Debian session uses.
* The table read as the script expects. `swappart.sh` exited 0 after 42 s. `e2fsck -f -p` found entry 3 clean at 4925315 of 16777216 blocks used; `resize2fs -P` gave 4734627 blocks, within the 12582912 that 48 GiB gives; the shrink and the new check after it took 17 s, clean. `sfdisk` wrote the table, and the kernel learnt the new entries through `partx`. The diff of the table was entry 3's size and entry 7's line, entry 7 with partition UUID 55D1C2EF-D7FC-4DC0-996C-A63E4F2C00B5, and `mkswap` made the area with UUID be5cac85-61ef-460a-b6a1-b47625e92b25. Entries 3 and 6 then checked clean with `e2fsck -fn`.
* Debian's `swapon` took entry 7 as one area of 16777212 KiB.
