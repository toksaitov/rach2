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

[disk.py](release-system/disk.py) makes a QEMU disk with one LENOVO system installed, without the 28 GB of programs that only their menu entries start, and [prove.py](release-system/prove.py) takes it to another system by the same step and back.

## A trial that keeps nothing

`publish` lets a system that passes its checks take the running one's place, and the old fallback then loses its record. For a trial after which the installed system, its fallback and its kernel must be what they were, task 6828 gave step.sh three more verbs. RUNNING, FALLBACK and NEW are store paths, and INSTALLED is the digest of the installed kernel:

```
ssh LENOVO "sh -s try NEW KERNEL SHA256 INSTALLED [WORD...]" < step.sh    # then restart: NEW, once
ssh LENOVO "sh -s tried NEW RUNNING FALLBACK" < step.sh                   # its checks and the records
ssh LENOVO "sh -s try NEW KERNEL SHA256 INSTALLED" < step.sh              # on the trial: once more
ssh LENOVO "sh -s judge RUNNING FALLBACK" < step.sh                       # after a plain restart
ssh LENOVO "sh -s untry INSTALLED" < step.sh                              # the slots and the menu as before
```

`try` writes two blocks in the menu slot. The first starts NEW from the candidate slot with `rach2.generation=candidate` and `rach2.slot=trialroot`, for which `rach2-generation healthy` records nothing. The second is there because the first alone leaves the wrong system behind it: a kernel gets into the boot partition only by `bootctl kernel`, which makes the previous kernel's entry the saved default, and that entry starts partition 3. The second block starts the root image's own record with the installed kernel, from the fallback slot, at every boot until `untry`.

Three things bind whoever uses it:

* A trial whose checks fail restarts after three minutes only when nobody is signed in, and an SSH session of root's counts.
* A trial cannot write another kernel, since `bootctl kernel` refuses on a boot of `trialroot`. A plain restart comes first.
* `bootctl commit` before `untry` would keep the trial's kernel.

[tryprove.py](release-system/tryprove.py) walks this in QEMU, from `jvx87vp0` with `hvzy0x0d` as its fallback to `32cf2zjg`. The trial's kernel is the branch's at 7df124cbc, and the installed one is the same with another digit in its version, so that each start shows its kernel. On 2026-12-23, under KVM, each walk passed:

* `plain`: `try`, the trial, `try` from the trial, the trial again, a plain restart, `untry`, a restart by the disk's own menu. Both trials passed their seven checks with no failed unit. The two records were the same at every start. After `untry` the slots, the environment block and the menu were as before the first `try`.
* `reset`: a reset one second after the trial's nix-init, and one while the trial wrote to `/home` and `/root`. `jvx87vp0` came back on the installed kernel, dropped the candidate's record and left no `recordfail`.
* `fails`: a trial with `systemd.mask=nix-daemon.socket`. Its checks failed after 180 s, it restarted by itself, and `jvx87vp0` came back in the same way.
* `load`: a candidate slot whose first 16 KiB are zeros. GRUB went on to `jvx87vp0` in the same start.
* `cut`: a reset before each of the writes of `try` but the first. `jvx87vp0` started each time, and `try` worked after it.
* `single`: the first block alone. The restart after the trial started partition 3, not `jvx87vp0`.

`cut` failed twice before it passed, both times by a fault of the script: it put its stop in `publish` instead of `try`, and it reset the machine before the trial's kernel was on the disk. `step.sh` did not change between the walks.

The LENOVO starts by UEFI, and those walks started by BIOS. `tryprove.py uefi` runs the same walks on OVMF, from a disk with the table and the first two partitions of the image that `rach2-install` writes, whose first partition holds `vendor/grub/bootx64.efi` as `\EFI\BOOT\BOOTX64.EFI`. Each start must say in its own log that GRUB started the kernel `by multiboot2 on UEFI` and that the console is on the framebuffer. On 2026-12-23, with the kernel of 0912c0d9c as the trial's, all six walks passed and `step.sh` did not change.

The resets of these walks also showed what `try` does when `bootctl` has armed recovery's `e2fsck`. A reset that cuts a write leaves lost blocks, and the system that starts next arms the check. An armed trial goes before it. The restart after the trial starts recovery, which mends the data partition and the root image and restarts, and then the second block starts `jvx87vp0`. The check took 3 min 15 s in QEMU. Whoever resets a trial waits for it and does not press reset again.

`tryprove.py kernels` tries kernels one by one in the same way. The three built for the LENOVO's trial, `76c530bd8850`, `d77a535a69ae` and `99a3c88cdf7b`, each started `32cf2zjg` to the login window with its checks passed. QEMU has no Intel graphics, so this says nothing of their i915 changes.

In two of the 26 starts of these runs, one on a trial's kernel and one on the installed kernel, `rach2-gnu.service` failed; the second time its journal had `umount: /run/rach2-gnu: target is busy`. The unit unmounts partition 3 when it finds no GNU root there, as on the test's disk and not on the LENOVO.

The kernel is right to refuse. A service with a file system of its own starts in a copy of the mount namespace, whose mounts are slaves of the first's, and systemd 262 opens each of them with `O_PATH` before it makes it read-only (`mount_nofollow`). An unmount takes the copies too, and it is busy while a descriptor is open on one, on Linux as here (`propagate_mount_busy`, fs/pnode.c in 6.12.115). A copy that nothing holds refuses nothing. [heldcopy.c](release-system/heldcopy.c) prints the answer for a peer, a slave and a private copy, held or not: the same six rows on Linux 6.18 and on the kernel of 5abdd7f231 for i686 and x86-64. The kernel did not change.

The repair on `later/umount-busy` (`c4da59bcf6`) has the unit unmount lazily, and has `rach2-wifi-import.service`, which hid the refusal and left the partition mounted, do the same. A lazy unmount is never refused for this hold. The repair is outside the fourth installation. The partition itself stays in use until the descriptor is closed. On 2026-12-23, in QEMU on the kernel of 5abdd7f231, the unit's text ran again and again beside a process in a slave namespace that kept opening its copy: the old one failed in 582 starts of 582 and left the partition mounted, the new one in none of 570. Beside services with `PrivateTmp`, `ProtectSystem=strict`, `ProtectHome` and `PrivateDevices`, a loop of the same mount and unmount was refused 4 times in 1,430 rounds with a trace in the kernel, which named systemd's descriptor for the holder where it showed one.

No walk ran on a real machine.

## The lock's trial

[lockcheck.py](release-system/lockcheck.py) locks a remote desktop on a machine reached by SSH, in an account and by a listener that it makes and removes, and has clients of other sizes see the prompt. Its header has the steps and the status of each end. On the LENOVO, just before the release, it is one command from the testing host, which makes the client, takes the LENOVO's lock and starts only on the kernel and the system that the script names:

```
python3 -I dev-log/92-apps/release-system/lockcheck.py --lenovo DIR
```

[lockguard.sh](release-system/lockguard.sh) is its half on the machine. It makes the account and the listener, watches for a login and for the machine's own keyboard and pointer, and removes everything on every way out, also when the testing host's half is killed or its connection is lost.

## What ran

* In QEMU under KVM, from `dcy8i68m` to the new system: the import, the publish, the start as the candidate, whose seven checks passed and which was kept, and the wired card under NetworkManager, connected, disconnected and connected again, with a page fetched before and after. `extra_network` passed for want of a peers file, so it tested nothing there.
* The manager stopped that machine then, since one start of the LENOVO was to carry the rest. So `prove.py` has not run its login at the window, its lock or its return.
* `lockcheck.py` passed on the system of `tests/system/rdp/clients/lock.nix` in QEMU, which has the same saver and server: the prompt 0.4 s after a client of 1280x720 began to connect, then for 1600x900 made 1024x768 and for 800x1400, with the saver the same process, a wrong password refused and the right one taken. The account, the listener and the directory were gone after it.
* On the LENOVO, at 12:56 (UTC+6), on the kernel `7a4924ffd4ce`, `lockcheck.py` as it was then passed in 24 s: the prompt 1.1 s after a client of 1280x720 began to connect. It took the bar under a wrong password for its refusal, which has the same colour while the prompt still checks one; `lock.py` did too. Both now wait for PAM's refusal in the journal.
* The trial's command, in QEMU at 17:55 (UTC+6) on the new system and the release's last kernel, `fb5712b9756a`, started from the candidate slot: passed in 26 s and again in 22 s, with the prompt 0.3 s after the start of the clients of 1280x720 and 1600x900. The four files of accounts were the same before and after it. With known passwords in place of random ones, neither the journal, the machine's files nor the pictures' directory had one.
* The ways out, in QEMU: a key at the machine, a login of another account, TERM, KILL of the testing host's half, and the time limit. Each ended the session and left nothing. A saver ended behind the check failed its step 3, and a password changed behind it its step 5. Another kernel and a lock held by another ended it before it made anything.
* On the LENOVO, from the release's system `fj2cpdsn`, at 12:50 (UTC+6): the 27 paths took 96,084 KiB of the 31,830,356 KiB free on the data partition, the root image had 2,847,028 KiB free, each path hashed as the build's, and the system was published. The kernel slots, `boot.cfg`, `saved_entry` and `next_entry` were not written, and the machine was not restarted.
