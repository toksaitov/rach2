# The LENOVO's system for the release

Task 6796 builds the NixOS system that the release installs on the LENOVO, since the one its trials ran, `dcy8i68m`, was built before the repairs of the screen saver's lock and of the remote desktop's encoder. Built, tried in part in QEMU, and published on the LENOVO as the next start's candidate on 2026-12-22.

## The system

`/nix/store/hvzy0x0dhl5c0nfddsg7p7gfcgvacc1k-nixos-system-rach2-27.05pre-git`, of `nix/system/lenovo.nix` and `nix/system/owner.nix` at 9e5a6cbd9:

```
nix-build nix/system -A toplevel --arg modules "[ $PWD/nix/system/lenovo.nix $PWD/nix/system/owner.nix ]"
```

The path depends on the four files `authorized_keys`, `test_authorized_keys`, `machine_authorized_keys` and `shadow` of `krffs/`, which are outside version control. The build took those of `dcy8i68m`, from its own sources in the store, where the preparation copy that built it had put them; with others the path is another.

It has 2,081 store paths, 27 of them not in `dcy8i68m`, 26,017,360 bytes. Each difference has its commits:

* `xfce4-screensaver`: 24c063bfd, the lock follows the output's size, and 6943647bc, a due lock is not put off.
* `rach2-rdp`, `rdp-xfce`, `rdp-xfce-session`: d4677e4d6, the encoder's fallback, fb0e07fc0, a new client sees the prompt, and 7143dcdba, a case beside the server.
* `rach2-bootctl`, its manual, and `rach2-generation`, `rach2-health` and `publish-generation`, which name it: 6adefa954 and d64dac030.
* The sources, `/etc/nixos/rach2`: those commits, and 43e8034ad, 57aed0cde, 790775141, 153144448, 08f0de11f and 30f6a9b41, which change documents, tests, make's rules and the runner of Unity's editor.
* `system-path`, `etc`, the units, D-Bus's configuration, `system.nix` and `release.nix` name the paths above and differ in nothing else.

One difference had no commit. The sources of `dcy8i68m` have `nix/boot/__pycache__/check.cpython-314.pyc`, which a check left in the preparation's copy, so that the same commit had one path there and another in a clean clone. 9e5a6cbd9 leaves Python's cache out.

## What changes the path

The kernel is not part of it, nor is nix-init, which is in the root image: a change under `rach2/` leaves the path as it is, but for `rach2/sys/bootline.h`, which `bootctl` includes. What does change it is any file that `nix/system/default.nix` lists: all of `nix/`, its Readme too, `utils/`, `rdp/` and what the remote desktop's server is built with, the pages of `man/` that it names, `tests/fixtures/user-test`, the `.nix` files of the tests it names, and the desktops of `vendor/gnu`. `dev-log/` and `tools/flow/` do not.

## The step

[step.sh](release-system/step.sh) runs on the machine, as its header says: `before` checks the records, the logins and the room and pins the systems, `whole` hashes the imported paths, `publish` makes the new system the candidate, `judge` reads a boot's checks and records, and `back` arms the return. Between `before` and `whole` the paths that the machine lacks go there by `nix-store --export` and `nix-store --import`.

[disk.py](release-system/disk.py) makes a QEMU disk with one LENOVO system installed, without the 28 GB of programs that only their menu entries start, and [prove.py](release-system/prove.py) takes it to another system by the same step and back. [lockcheck.py](release-system/lockcheck.py) locks a remote desktop on a machine reached by SSH, in an account and by a listener that it makes and removes, and has clients of other sizes see the prompt.

## What ran

* In QEMU under KVM, from `dcy8i68m` to the new system: the import, the publish, the start as the candidate, whose seven checks passed and which was kept, and the wired card under NetworkManager, connected, disconnected and connected again, with a page fetched before and after. `extra_network` passed for want of a peers file, so it tested nothing there.
* The manager stopped that machine then, since one start of the LENOVO was to carry the rest. So `prove.py` has not run its login at the window, its lock or its return.
* `lockcheck.py` passed on the system of `tests/system/rdp/clients/lock.nix` in QEMU, which has the same saver and server: the prompt 0.4 s after a client of 1280x720 began to connect, then for 1600x900 made 1024x768 and for 800x1400, with the saver the same process, a wrong password refused and the right one taken. The account, the listener and the directory were gone after it.
* On the LENOVO, from the release's system `fj2cpdsn`, at 12:50 (UTC+6): the 27 paths took 96,084 KiB of the 31,830,356 KiB free on the data partition, the root image had 2,847,028 KiB free, each path hashed as the build's, and the system was published. The kernel slots, `boot.cfg`, `saved_entry` and `next_entry` were not written, and the machine was not restarted.
