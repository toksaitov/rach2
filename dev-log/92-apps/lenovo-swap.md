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

What the rehearsal does not show: how long `resize2fs` takes on the Lenovo's root, which holds the GNU system; and Debian's refusal to re-read a table while entry 5 is mounted, after which the script tells the kernel the new entries through `partx`, as 76-15c's did.
