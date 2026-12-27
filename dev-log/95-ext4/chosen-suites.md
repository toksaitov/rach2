# The suites that run what changed on 27 December

The branch `milestone/96-ext4-move` took 103 commits in 367 files after e5f180439a, the head of the full run of 26 December, and the release runs again only what those commits reach. This is the list of those suites, with the reason for each and for what is left out, as it was read at b2ed4c9b4f: 103 suites, 254 words with the architectures, of the 176 suites and 394 words of a full run. [`chosen-suites/entries`](chosen-suites/entries) holds the words in steps, and [`chosen-suites/run.sh`](chosen-suites/run.sh) runs them. The manager took the list on #7293 and gives the word for each step.

## What each changed part is run by

A suite is on i686 and x86-64 unless the table says otherwise; `ia32` is the i386 programs on the x86-64 kernel.

* **TCP's buffers, timestamps, joined segments, the accept queue, the window's growth, the checksum** (`network/tcp`, `ip`, `socket`): `default` with the new cases `tcpgrowmusl` and `listenfullmusl` and the changed `tcpreadymusl`, `sockoptmusl`, `unixmusl` and `ipcmusl`; `socket`, `load`, `addressed`, `netconsole`, `ssh`, `gnu` (OpenSSH, each port's fetches), `tailscale`, `installed-tailscale`; the host tests `tcp`, `tcpbuf`, `tcpjoin`, `tcp_icmp`, `tcp_reset`, `socket_wake` in `host.host.tests`.
* **Packets kept in their block, fragments, neighbours, bridge, TAP, TUN, vhost, netlink notices, uevents:** `dgram`, `packet`, `frag6`, `ping`, `netif`, `dhcp`, `e1000`, `virtionet`, `netconsole-e1000`, `containers` (veth, bridge and NAT in namespaces), `nix-containers` (Docker's bridge), `netguest` (TAP, vhost-net, bridge; x86-64), `tailscale` (TUN); host tests `packet`, `netif`, `genetlink`, `tap`, `vhost_net`, `virtio_net`, `e1000`, `rtl8139`, `rtl8168`. The RTL8168's ring has no card in QEMU: its host test and the LENOVO's native cases are all that run it.
* **Dropbear's ChaCha20 with SSE2** (x86-64 alone): `ssh`, whose case names the cipher since this list was made (below), and `nix-release`, whose manifest names Dropbear.
* **ext2, ext3, ext4, the journal, the buffer cache, writeback, sync and syncfs, removed and cut files:** `ext2`, `ext2stop`, `ext2cut`, `ext4cut` (x86-64), `punch`, `large`, `diskfull`, `parts`, `persist`, `cred-persist`, `fdlock`, `selfbuild-ext2`, `mount`; host tests `ext2*`, `ext4*`, `jbd2*`, `bcache*`, `filemap`, `pagecache`; the fuzz corpora in `host.host.fuzz` (`ext2`, `ext2_mount`, `ext2_orphan`, `ext4_extents`, `ext4_htree`, `exfat`, `elf`, `elf64`).
* **FAT32 and exFAT, the remount:** `fatwrite`, `exfat`, `usbdisk`, `mount`; host tests `fat32`, `exfat`.
* **Paths, handles, removed directories, inotify, mounts and their tables, containers:** `default` (`inotifymusl`, `mountinfomusl`, `mountpropmusl`, `proclinkmusl`, `vfsprobe`), `mount`, `containers`, `overlay`, `fuse`, `virtiofs`, `textbusy` (x86-64), `procfiles`, `krffsmount`, `nix-systemd` (systemd's mounts), `nix-containers`; host tests `open`, `procfs`, `synthfs`, `tmpfs`.
* **Memory: i686's temporary mappings, populate and locked memory, mapped files' sync, swap, zswap, the memory group, shmat:** `memory`, `mempressure`, `stall`, `cgroup2`, `pools`, `maprace`, `uring`, `limits`, `bigmem` (x86-64), `dmabuf` (shmem), `smp`, `stress`, `fault`, `ia32`, `selfbuild` (the widest load on all of it); host tests `kmap`, `paging`, `mm`, `swap`, `filecache`.
* **The loop device, SATA, USB storage, the request queue:** `loopdev`, `ahcisafe`, `stress-ahci`, `disk-q35`, `diskrate`, `diskpolicy`, `diskdiag`, `usb`, `usbdisk`, `bus`, `queue`, `vblk`; host tests `loop_attach`, `ahci`, `request`, `msc`, `usb`, `xhci`, `hub`.
* **The virtio console, ACPICA's requests, execve, pstore:** `hvc`, `conload`, `console`, `acpi`, `acpid`, `shutdown`, `crash`, `panic`; host tests `virtio_console`, `virtio_bus`, `elf`, `uimage`, `corefile`.
* **The boot menu:** `menu`, `grub`, `bootorder`, `seabios`, `termconsole`, `nix-boot` (x86-64), `metal`.
* **Install and update with partition 3 as ext4, growroot and the patched e2fsck:** `installer`, `installer-repair`, `installer-rehearse`, `install`, `datapart`, `sealed` with `machine.sealed.fault` for #7289, `grow`, `drill`, `uefi`, `imagerace`; `nix-boot`'s new `update-ext2` and `update-ext4`.
* **The release check:** `nix-release` with the new `oldroot` (x86-64); `flow_release` and the other scripts' cases in `host`; `style`, since 22 manual pages, the Readmes and `sizes.reasons` changed; `man`.
* **The GNU root and the NixOS images as ext4, Git's settings:** `gnu` (72 cases on that root, `git` among them), `nix-init`, `nix-systemd`, `nix-generations`, `nix-packages`, `nix-containers`, `installed-tailscale`.

`drm/i915/i915_gem.c` reads and writes a buffer through the new `kmap_to_user` and `kmap_from_user`, so `i915fake` is in, on x86-64, with the four i915 host tests; no other graphics file changed. The camera's cases go through `usb/core.c` and `usb/xhci.c`, which changed by 270 and 207 lines, but `camera` is out by the manager's word: `usb`, `usbdisk` and the LENOVO's own cases run the two files, and its disk is a copy of the GNU root, 12 GiB more in memory.

## The entries

Times are `cases: seconds of all cases / the longest case`, from etude's records of the full run of 21 December (`/tmp/full-run-log/tests/results/history`), which are the last with a time for each case: the logs of 26 December in `/tmp/full-records/runs` give 78 suites a time and no case. Where both have a suite, 26 December is as fast or faster (`netguest` 501 s, `tailscale` 492 and 365, `uefi` 488 and 491, `loopdev` 133 and 81). `*` marks a suite that had a failed case then, whose time is that of the failure. `new` has no record: `ext4cut`, 115 cases, takes loop d's 4 minutes a case, `maprace` a minute, `bigmem` the 10 minutes of its group's share; the five new cases of the day take 5 minutes each. Memory is the registry's figure for the suite's machines at once, in MiB; Disk the largest disk a case may write, in GiB, sparse. Way is the accelerator `tools/ci/run.sh` gives it by `tools/ci/kvm-suites`, whatever `.bashrc` says.

| Part | Suite | Way | i686 | x86-64 | ia32 | Memory | Disk | Step |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| network | `default` | KVM | 163: 585 / 106 | 163: 859 / 300* | 163: 585 / 106 | 128 | 0.0 | network |
| network | `socket` | KVM | 2: 2 / 1 | 2: 2 / 1 | 2: 2 / 1 | 128 | 0.0 | network |
| network | `dgram` | KVM | 1: 1 / 1 | 1: 1 / 1 | 1: 1 / 1 | 128 | 0.0 | network |
| network | `packet` | KVM | 1: 2 / 2 | 1: 2 / 2 | 1: 2 / 2 | 128 | 0.0 | network |
| network | `frag6` | KVM | 1: 2 / 2 | 1: 2 / 2 | 1: 2 / 2 | 128 | 0.0 | network |
| network | `ping` | KVM | 1: 10 / 10 | 1: 10 / 10 | 1: 10 / 10 | 128 | 0.0 | network |
| network | `load` | KVM | 2: 3 / 2 | 2: 3 / 1 | 2: 3 / 2 | 128 | 0.0 | network |
| network | `addressed` | KVM | 1: 9 / 9 | 1: 9 / 9 | 1: 9 / 9 | 128 | 0.0 | network |
| network | `netif` | KVM | 5: 37 / 10 | 5: 37 / 10 | 5: 37 / 10 | 128 | 0.0 | network |
| network | `dhcp` | KVM | 10: 75 / 21 | 10: 75 / 21 | 10: 75 / 21 | 128 | 0.1 | network |
| network | `e1000` | KVM | 3: 6 / 3 | 3: 9 / 5 | 3: 6 / 3 | 128 | 0.1 | network |
| network | `virtionet` | KVM | 8: 37 / 5 | 8: 36 / 5 | - | 128 | 0.1 | network |
| network | `netconsole` | KVM | 3: 13 / 9 | 3: 11 / 6 | 3: 13 / 9 | 128 | 0.1 | network |
| network | `netconsole-e1000` | KVM | 1: 2 / 2 | 1: 2 / 2 | 1: 2 / 2 | 128 | 0.1 | network |
| network | `containers` | KVM | 1: 11 / 11 | 1: 11 / 11 | 1: 11 / 11 | 512 | 0.1 | network |
| network | `netguest` | KVM | - | 6: 2971 / 828 | - | 6144 | 8.0 | network |
| network | `tailscale` | KVM | 2: 664 / 624 | 2: 589 / 551 | - | 1024 | 4.1 | network |
| network | `installed-tailscale` | KVM | - | 3: 353 / 230* | - | 4096 | 4.0 | network |
| network | `nix-containers` | KVM | - | 4: 451 / 279 | - | 4096 | 32.0 | network |
| ssh | `ssh` | KVM | 1: 25 / 25 | 1: 25 / 25 | 1: 25 / 25 | 128 | 4.1 | network |
| ssh | `gnu` | KVM | 70: 1652 / 445* | 72: 1675 / 415 | - | 4096 | 5.0 | gnu |
| file systems | `ext2` | KVM | 23: 141 / 56 | 23: 140 / 55 | 23: 141 / 56 | 384 | 0.4 | kernel |
| file systems | `ext2stop` | KVM | 5: 222 / 89 | 5: 219 / 90 | 5: 222 / 89 | 256 | 0.4 | kernel |
| file systems | `ext2cut` | KVM | 1: 144 / 144 | 20: 8114 / 2925 | - | 1024 | 1.0 | kernel |
| file systems | `ext4cut` | KVM | - | new | - | 1024 | 0.5 | kernel |
| file systems | `punch` | KVM | 1: 1774 / 1774 | 1: 1725 / 1725 | - | 512 | 4.0 | kernel |
| file systems | `large` | KVM | 4: 325 / 183 | 4: 282 / 170 | 4: 325 / 183 | 1536 | 31.0 | disks |
| file systems | `diskfull` | TCG | 1: 2 / 2 | 1: 2 / 2 | 1: 2 / 2 | 128 | 0.0 | kernel |
| file systems | `parts` | KVM | 13: 21 / 7 | 13: 21 / 7 | 13: 21 / 7 | 128 | 0.2 | kernel |
| file systems | `persist` | KVM | 1: 2 / 2 | 1: 2 / 2 | 1: 2 / 2 | 128 | 0.1 | kernel |
| file systems | `cred-persist` | KVM | 1: 3 / 3 | 1: 8 / 8 | 1: 3 / 3 | 128 | 0.2 | kernel |
| file systems | `fdlock` | KVM | 2: 66 / 63 | 2: 65 / 62 | 2: 66 / 63 | 128 | 0.2 | kernel |
| file systems | `fatwrite` | KVM | 2: 39 / 20 | 2: 39 / 20 | 2: 39 / 20 | 128 | 13.1 | disks |
| file systems | `exfat` | KVM | 3: 53 / 33 | 3: 62 / 37 | 3: 53 / 33 | 128 | 13.0 | disks |
| file systems | `selfbuild-ext2` | KVM | 2: 680 / 679 | 2: 640 / 639 | 2: 680 / 679 | 128 | 0.5 | kernel |
| file systems | `krffsmount` | KVM | 9: 46 / 32 | 9: 47 / 33 | 9: 46 / 32 | 128 | 0.1 | kernel |
| file systems | `procfiles` | KVM | 4: 13 / 7 | 4: 11 / 5 | 4: 13 / 7 | 128 | 0.2 | kernel |
| paths and watches | `mount` | TCG | 16: 1050 / 900* | 16: 1051 / 900* | 16: 1050 / 900* | 128 | 0.1 | kernel |
| paths and watches | `overlay` | KVM | 2: 4 / 3 | 2: 5 / 4 | - | 256 | 0.0 | kernel |
| paths and watches | `fuse` | KVM | 4: 5 / 2* | 4: 5 / 2* | 4: 5 / 2* | 128 | 0.0 | kernel |
| paths and watches | `virtiofs` | KVM | 2: 14 / 10 | 3: 35 / 22 | - | 512 | 0.2 | kernel |
| paths and watches | `textbusy` | KVM | - | 2: 4 / 2 | - | 128 | 0.0 | kernel |
| paths and watches | `nix-systemd` | KVM | - | 8: 175 / 40 | - | 4096 | 4.0 | nix |
| memory | `memory` | TCG | 12: 54 / 23 | 11: 28 / 13 | 12: 54 / 23 | 4096 | 0.0 | kernel |
| memory | `mempressure` | KVM | 4: 116 / 53 | 4: 123 / 70 | - | 512 | 0.3 | kernel |
| memory | `stall` | KVM | 5: 590 / 132 | 5: 551 / 119 | - | 1024 | 1.8 | kernel |
| memory | `cgroup2` | KVM | 4: 44 / 35* | 4: 44 / 34* | 4: 44 / 35* | 128 | 0.1 | kernel |
| memory | `pools` | KVM | 2: 4 / 2 | 2: 3 / 2 | 2: 4 / 2 | 1024 | 0.5 | kernel |
| memory | `maprace` | KVM | new | new | - | 256 | 0.1 | kernel |
| memory | `uring` | KVM | 1: 1 / 1 | 1: 1 / 1 | - | 256 | 0.0 | kernel |
| memory | `limits` | TCG | 1: 2 / 2 | 1: 3 / 3 | 1: 2 / 2 | 128 | 0.0 | kernel |
| memory | `bigmem` | KVM | - | new | - | 8320 | 0.0 | kernel |
| memory | `dmabuf` | KVM | 4: 22 / 11 | 4: 16 / 7 | 4: 22 / 11 | 512 | 0.0 | kernel |
| memory | `smp` | TCG | 12: 154 / 91 | 12: 153 / 91 | 12: 154 / 91 | 640 | 0.1 | kernel |
| memory | `stress` | KVM | 1: 35 / 35 | 1: 32 / 32 | 1: 35 / 35 | 128 | 0.1 | kernel |
| memory | `fault` | TCG | 2: 4 / 2 | 2: 4 / 2 | 2: 4 / 2 | 128 | 0.0 | kernel |
| memory | `ia32` | KVM | 3: 11 / 7 | 2: 7 / 5 | 3: 11 / 7 | 128 | 0.0 | kernel |
| storage | `loopdev` | TCG | 6: 188 / 137 | 6: 182 / 131 | 6: 188 / 137 | 128 | 0.2 | kernel |
| storage | `ahcisafe` | KVM | 4: 29 / 11 | 4: 23 / 11 | - | 256 | 0.2 | kernel |
| storage | `stress-ahci` | KVM | 1: 45 / 45 | 1: 32 / 32 | 1: 45 / 45 | 128 | 0.1 | kernel |
| storage | `disk-q35` | KVM | 1: 5 / 5 | 1: 5 / 5 | 1: 5 / 5 | 128 | 0.1 | kernel |
| storage | `diskrate` | TCG | 1: 307 / 307 | 1: 282 / 282 | 1: 307 / 307 | 512 | 1.0 | kernel |
| storage | `diskpolicy` | KVM | 2: 17 / 15 | 2: 20 / 16 | 2: 17 / 15 | 128 | 12.0 | disks |
| storage | `diskdiag` | KVM | 1: 27 / 27 | 1: 12 / 12 | 1: 27 / 27 | 128 | 4.1 | disks |
| storage | `usb` | KVM | 30: 53 / 5 | 29: 61 / 6 | 29: 53 / 5 | 128 | 0.2 | kernel |
| storage | `usbdisk` | KVM | 13: 52 / 18 | 12: 36 / 6 | 12: 52 / 18 | 128 | 0.3 | kernel |
| storage | `bus` | KVM | 4: 29 / 12 | 4: 29 / 12 | 4: 29 / 12 | 128 | 0.2 | kernel |
| storage | `queue` | KVM | 2: 6 / 5 | 2: 6 / 4 | 2: 6 / 5 | 128 | 0.1 | kernel |
| storage | `vblk` | TCG | 3: 6 / 3 | 3: 6 / 3 | - | 128 | 0.0 | kernel |
| consoles and ACPI | `hvc` | TCG | 5: 10 / 4 | 5: 11 / 4 | - | 128 | 0.0 | kernel |
| consoles and ACPI | `conload` | TCG | 1: 7 / 7 | 1: 6 / 6 | 1: 7 / 7 | 128 | 0.0 | kernel |
| consoles and ACPI | `console` | KVM | 2: 2 / 1 | 2: 2 / 1 | 2: 2 / 1 | 128 | 0.0 | kernel |
| consoles and ACPI | `acpi` | KVM | 4: 4 / 1 | 4: 4 / 1 | 4: 4 / 1 | 128 | 0.0 | kernel |
| consoles and ACPI | `acpid` | KVM | 1: 18 / 18 | 1: 18 / 18 | 1: 18 / 18 | 128 | 0.1 | kernel |
| consoles and ACPI | `shutdown` | KVM | 7: 16 / 5 | 7: 24 / 11 | 7: 16 / 5 | 128 | 0.1 | kernel |
| consoles and ACPI | `crash` | KVM | 1: 1 / 1 | 1: 1 / 1 | 1: 1 / 1 | 128 | 0.1 | kernel |
| consoles and ACPI | `panic` | TCG | 8: 41 / 6 | 9: 56 / 15 | 8: 41 / 6 | 128 | 0.2 | kernel |
| consoles and ACPI | `i915fake` | KVM | - | 5: 638 / 607* | - | 2048 | 5.0 | disks |
| boot menu | `menu` | KVM | 1: 77 / 77 | 1: 81 / 81 | - | 128 | 0.2 | kernel |
| boot menu | `grub` | KVM | 1: 46 / 46 | 1: 54 / 54 | - | 128 | 0.2 | kernel |
| boot menu | `bootorder` | KVM | 1: 5 / 5 | 1: 7 / 7 | - | 128 | 0.2 | kernel |
| boot menu | `seabios` | KVM | 1: 29 / 29 | 1: 20 / 20 | - | 256 | 0.2 | kernel |
| boot menu | `termconsole` | KVM | 2: 45 / 31 | 2: 33 / 21 | - | 512 | 0.2 | kernel |
| boot menu | `nix-boot` | KVM | - | 24: 2415 / 488 | - | 1280 | 1.0 | kernel |
| boot menu | `metal` | TCG | 8: 340 / 175 | 6: 198 / 164 | 6: 208 / 175 | 128 | 12.0 | disks |
| install and update | `installer` | KVM | 6: 895 / 549 | 6: 910 / 553 | 6: 895 / 549 | 512 | 6.0 | disks |
| install and update | `installer-repair` | KVM | 5: 1285 / 636 | 5: 1156 / 632 | - | 128 | 5.0 | disks |
| install and update | `installer-rehearse` | KVM | 1: 55 / 55 | 2: 3138 / 3085 | - | 512 | 16.0 | kernel |
| install and update | `install` | KVM | 1: 154 / 154 | 1: 168 / 168 | - | 128 | 0.2 | kernel |
| install and update | `datapart` | KVM | 1: 108 / 108 | 1: 110 / 110 | - | 128 | 1.6 | kernel |
| install and update | `sealed`, with `machine.sealed.fault` on both | TCG | 1: 578 / 578 | 1: 553 / 553 | - | 128 | 6.0 | disks |
| install and update | `grow` | KVM | 13: 1822 / 405 | 7: 1343 / 398 | - | 512 | 12.0 | disks |
| install and update | `drill` | KVM | 2: 232 / 194 | 2: 151 / 113 | 2: 232 / 194 | 128 | 4.2 | disks |
| install and update | `uefi` | KVM | 8: 365 / 146 | 8: 413 / 190 | 8: 365 / 146 | 512 | 48.0 | disks |
| install and update | `imagerace` | KVM | 5: 234 / 125 | 1: 128 / 128 | - | 128 | 12.0 | disks |
| release check | `nix-release` | KVM | - | 24: 2524 / 390* | - | 1280 | 2.0 | kernel |
| release check | `host` | KVM | 11: 2908 / 1027 | 8: 2497 / 984 | - | 384 | 14.0 | prepared |
| release check | `style` | KVM | 20: 65 / 14 | 5: 30 / 14 | - | 128 | 0.0 | prepared |
| release check | `man` | KVM | 2: 11 / 10 | 2: 10 / 9 | 2: 11 / 10 | 128 | 0.1 | kernel |
| roots on ext4 | `nix-init` | KVM | - | 8: 89 / 18 | - | 512 | 0.1 | kernel |
| roots on ext4 | `nix-generations` | KVM | - | 13: 4482 / 2291* | - | 4096 | 8.0 | nix |
| roots on ext4 | `nix-packages` | KVM | - | 11: 376 / 116 | - | 6144 | 8.0 | nix |
| roots on ext4 | `selfbuild` | KVM | 3: 2499 / 2346 | 3: 1691 / 1508* | - | 128 | 0.3 | kernel |

`machine.sealed.fault` runs on both architectures for the changed step of #7289. A step is what its words need built: `kernel` the in-house build alone, `disks` the GNU root as `gnu-test.disk`, `nix` the NixOS disks, `network` the head that has the last changes of TCP, `gnu` the same head, after `network`, and `prepared` nothing, since `release.sh -p` runs `style` and `host` itself.

## Left out

Nothing of the 103 commits reaches these.

* **Graphics:** `webgl`, `video`, `igt`, `modetest`, `piglit`, `glmark2`, `venus`, `virgl`, `vkpresent`, `webgpu`, `d3d`, `d3d-wine`, `d3d-vkd3d`, `d3dvenus`, `vgpu`, `gpucompat`, `desktop`, `desktops`, `screen`, `installed-desktop`, `installed-rdp`, `rdp`, `esctest2`. No file of DRM, virtio-gpu, the frame buffer or the terminal changed but `i915_gem.c`, which `i915fake` runs. Their root is the GNU image, ext4 now; what they do with it, read programs and write profiles, `gnu`'s 72 cases do on the same image.
* **Sound:** `audio`. No file of the sound drivers or of OSS changed.
* **Games:** `doom`, `games-native`, `games-wine`, `games-wm`, `games-umu`, `save-update`, `steam`. No file of theirs changed; they draw and play.
* **The test bed and KVM:** `bed-vtest`, `bed-forward`, `bed-shm`, `kvm`, `assign`, `clock`, `kvmclock`. No file of KVM, VT-d or the clocks changed. The TAP and vhost-net that changed are in `netguest`.
* **Wi-Fi:** `wifi`, `wifi-gnu`. No file of the driver or of 802.11 changed. Its frames enter the stack by the changed Ethernet input, which `e1000`, `virtionet` and `netif` run.
* **Applications and agents:** `zoom`, `obs`, `browser`, `agents`, `agentsaccept`, `codexapi`, `museapi`, `fakeapi`. They are programs on the GNU root that use TCP, which `gnu` and `ssh` run.
* **Small suites of unchanged code:** `fpu`, `vdso`, `noentropy`, `raw`, `authority`, `account`, `login`, `watchdog`, `wakelat`, `sched4`, `pure64`, `bootline`, `bootpart`, `exitline`, `subset`, `servicelog`, `reset`, `keyboard`, `input`, `etudeexec`, `krffscheck`, `devbpf`, `tcc`, `make`: the FPU, the vDSO, entropy, accounts, the scheduler's latencies, the boot line, PS/2 input, the device filter and the compilers.
* **The camera:** `camera`, as said above.

## The two that had never run on the new code

* **The update to its end with the whole GNU root.** No suite does it. `nix-boot`'s `update-ext2` and `update-ext4` and the release check use the small root `installer-root.ext4`, and the run by hand of 27 December had 5.4 GiB in use ([move.md](move.md), "Not run"). `python3 -I nix/boot/release_check.py --real` would do it, and wants Nix, `make machine GNU_AGENTS=all GNU_APPS=all` and 120 GiB of disk, where `/dev/shm` holds 112 GiB in all. So it is not in the script: it runs by hand, once, alone, after the last step or where the room allows it, with the commands of #7285's plan.
* **Dropbear's new cipher against another program's ssh.** `ssh` left the cipher to the two programs, so it ran the new code only while OpenSSH offered `chacha20-poly1305@openssh.com` first; no case named the cipher, compared the bytes of a large transfer or had `dbclient` as an end. `machine.ssh.logins` now has two steps for it, on both architectures, since i686 runs the same case on the plain loop. By the OpenSSH of the case's client machine, with `-c chacha20-poly1305@openssh.com` alone: 64 MiB sent and summed by the server, 64 MiB made by the server and summed by the client, and eleven lengths from 1 byte to 40001 sent and returned through the server's `cat`. By `dbclient` in the guest, to the guest's own server: 64 MiB and the same lengths sent and returned. Both ends make the bytes by themselves, the lines of `seq` cut at the length, and each transfer is judged by its SHA-256. The lengths give packets of 248, 256, 264, 320, 512 and 520 bytes under the cipher, about the 256 that the code of four blocks takes at a time. The transfers by OpenSSH show that Dropbear's bytes are right, since OpenSSH's code is another's; those by `dbclient` show that the client takes the cipher and that the two ends agree, and no more, since both run the same code.

## The plan

One tree, whose disks are in memory, one step after another, since a tree has one run lock. The minutes are those of the cases of 21 December on 20 workers, without the preparation of each set, which took 4 minutes then, and without the build of both kernels, 10 minutes before the first.

| Step | Words | Needs built | Guests, GiB | Files in memory, GiB | Minutes of its sets |
|---|---|---|---|---|---|
| `kernel` | 120 | the in-house build of both architectures | 40 | about 15 | 5 TCG, 56 KVM, 10 `bigmem` |
| `kernel-ia32` | 37 | the same | 40 | the same | 5 TCG, 11 KVM |
| `disks` | 27 | `gnu-test.disk` of both, from the store | 35 | 36, and 6 while disks are made (loop d's figures for these suites) | 10 TCG, 11 KVM |
| `disks-ia32` | 9 | the same | 35 | the same | 3 TCG, 9 KVM |
| `nix` | 3 | the NixOS disks, from the store | 30 | about 38 | 38 KVM |
| `network` | 37 | both kinds of disk, at the head with the last changes of TCP | 35 | 40, and 6 | 15 KVM |
| `network-ia32` | 15 | the same | 35 | the same | 2 KVM |
| `gnu` | 2 | `gnu-test.disk` of both | 35 | 36, and 6 | 7 KVM |
| `prepared` | 4 | | | | 17: `style` and `host` on both, which `release.sh -p` runs itself; the script leaves them out unless it is told `-p` |

* `kernel` and `kernel-ia32` need no GNU root and no Nix, so they start beside the preparation. `disks` and `nix` start once the preparation has put the new GNU root and the NixOS system into the store; before that they would build them a second time.
* `network` waits for the head that has #7291 and #7294, and `gnu` runs after it, once, since every case of `gnu` signs in over the network.
* With `kernel` started at 17:15 and `network` at a head of 18:30 or later, the steps end at about 18:50, 19:10, 19:40, 20:00, 20:40, 21:05, 21:10 and 21:25, on a host that runs nothing else. Loops that build beside it make it longer.
* A step needs its files' room in `/dev/shm` with 15 GiB to spare, and the script waits up to an hour for it and says so. After a step it removes the step's disks from `build`, all but `gnu-test.disk`, as loop d's `full.sh` does, so that the steps' files do not add up.
* The disks of failed cases go to `/tmp`, which is memory; the record itself, logs alone, is on the SSD, a few MB.

## The script

`bash dev-log/95-ext4/chosen-suites/run.sh [-n] [-p] [-s STEP] -g COMMIT /ABSOLUTE/OUT` runs the steps of `entries` in their order at the top of a clean tree whose head is COMMIT, the commit the manager gives the word for, and keeps its record in OUT.

* `-n` prints the plan and the room and starts nothing. `-s STEP`, which may be given more than once, limits the run to those steps. `-p` takes the step `prepared` too.
* A step is one `tools/ci/run.sh full` with its words in `SUITES`, in a directory of its own, `OUT/STEP`, which holds the commit it ran at, so a later step may run at a later head with the same OUT.
* `OUT/ended` has a line for each word that has a result: the word, PASS, FAIL or INCOMPLETE, its seconds, the directory and the commit. A word with a line there is never started again, whatever the result, so the same command goes on after a stop with what is left. A cancelled word has no line.
* Each failure is printed as its line appears in the step's output, with the time, and kept in `OUT/failures`: a failed case, its evidence, a suite's verdict and a failed build.
* `kill` of the process in `OUT/pid` stops it: the step in progress is cancelled, and the last line says to look that its claims have left the ledger.
* `AGAIN=OUT0` with a new OUT runs again only the words that did not pass in OUT0. `ROOM=GUESTS:FILES:VOL`, `CPUS` and `WORKERS` give the figures of a run of a few words, and `ENTRIES` another list.
* It exits 0 only when every word it was to run has passed.
