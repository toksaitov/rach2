# The release's kernel and system started in QEMU

[Issue #6800](https://github.com/toksaitov/rach2/issues/6800) asked for one start of the release's candidate, cceff9d80, before the LENOVO gets it: the files that the release's own command built, installed on a QEMU disk by the release's own step. [boot.py](release-boot/boot.py) does it, and everything passed on 2026-12-22. Nothing was run on the LENOVO.

## The files

They are a copy of the release's build, made by the manager, and each has the digest that `release.sha256` lists, the GNU root's after gzip.

* The kernel is b0a20d36c839. A build of the same commit in another clone has the same bytes.
* The system is `/nix/store/jvx87vp03v8algjvdy6wwx55i4mmgjni-nixos-system-rach2-27.05pre-git`. The later head 6f30d4634 gives the same path, with the release copy's four key files in `krffs/`, and the same commit in the kernel, 33739816bcd8.

## The machine

The disk has GRUB with the menu that `mkdisk_grub.sh` writes for a root with Xfce, the kernel in both slots, the release's GNU root on partition 3, the data partition with the store, the homes and the root image, and a swap partition. It is on AHCI, with 8 GB of memory, a virtio network card and display, a USB keyboard and tablet and a silent sound card.

Two machines ran, each on an overlay of that disk:

* `kept` is the LENOVO's case. The system that the LENOVO runs, `hvzy0x0d`, starts from its root image, passes and is committed. Then the GNU root runs `nixstage.sh` with the release's files, which keeps the image and makes the new system its candidate.
* `new` has no root image, so the release's own, `nixos-root.ext2.gz`, is put there and starts.

## What passed

[walks.txt](release-boot/walks.txt) has each start's boot line, checks and records.

* The seven health checks passed at each of the ten starts of a system that was not reset, eight on `kept` and two on `new`, and `rach2-generation` recorded the system. No unit failed at any of them.
* NetworkManager had `eth0` connected on both machines, with an address and a gateway.
* The login window showed, an account made for the test signed in at it by keyboard and pointer, and Firefox drew a page that it fetched from the host.
* The new system was tried as the candidate, committed, and came back the same way after each ordinary restart, with `hvzy0x0d` as its fallback record.
* A reset one second after the new system's process 1 began left `recordfail=1`, and the next start was the fallback: partition 3's GNU root with the kernel of the fallback slot. `bootctl trial candidate` there brought the new system back, whose checks cleared the mark.
* `rach2-generation rollback` started `hvzy0x0d` on this kernel, healthy, and a second one the new system again.

## Against the system that the LENOVO runs

`jvx87vp0` and `hvzy0x0d` have 2,081 store paths each, 20 of them different. Four source files make the difference, all under `/etc/nixos/rach2`:

* `krffs/authorized_keys`, `krffs/test_authorized_keys` and `krffs/shadow`, the keys and the password that each clone makes for itself. The release's copy has its own, and `hvzy0x0d` was built with the preparation copy's. Of these the system takes the test account's keys and root's first password, which NixOS gives an account only when it makes it: the LENOVO's root image is kept, and so is root's password there. A new image has the release copy's.
* `mk/host-fixtures.mk`, by 33739816b, a list for the host tests. The remote desktop's server is built with `mk/` among its sources, so it has another path, with every file in it the same.

With the store's hashes taken out, the other paths are the same, byte for byte.

## What this does not show

* The LENOVO's hardware: its Intel GPU and its video engine, the wired and the wireless card, the battery, the panel's light, the camera and the real sound card. The desktop was drawn by the processor.
* The words of ramoops, netconsole and i915 in the LENOVO's boot line, its firmware, and the state that its own root image has gathered.
* The 28 GB of vendors' programs that LEFT_OUT of [disk.py](release-system/disk.py) names, which were not on the disk, so the closure's list went to the machine without them. The LENOVO's install checks them there.
* The release's recovery image. The disk had this clone's, whose kernel is the release's.
* The native cases and the workloads that the release runs on its trial boot.

The clone's key was added to root's keys on both roots, for SSH. Neither system was changed.

## Two faults of the proof

* debugfs's `mkdir` of a directory that is there leaks an inode, which `mkdisk_grub.sh` found by its check of the root.
* GNU tar without `-P` replaces each absolute link at the end of an archive. The copy of the 29 paths took more than two minutes so, and seconds with it, as `release.sh` has it.
