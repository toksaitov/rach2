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

One fault is open. In two of the 26 starts of these runs, one on a trial's kernel and one on the installed kernel, `rach2-gnu.service` failed; the second time its journal had `umount: /run/rach2-gnu: target is busy`. The unit unmounts partition 3 when it finds no GNU root there, as on the test's disk and not on the LENOVO. In the first failure another service was copying the mounts at that moment, which may be why the unmount was refused.

No walk ran on a real machine.

## The fix-up's install

[install.sh](release-system/install.sh) installs the fix-up of the release 5abdd7f231 (task 6842). The file has the values of the fourth install, below; at 561608981 it has those of the third, at 957fe30c0 those of the second and at 67603ad42 those of the first, which this section describes: from `jvx87vp0` with the kernel `5a2a9b70ff62` to `32cf2zjg` with `698c5e7fb443`, the system and the kernel of 58310f9c6. It runs on the computer that reaches the LENOVO and sends step.sh there. Its header says what each command does and what a power cut or a failed check at each leads to.

```
sh install.sh before KERNEL DAY     # KERNEL is the file on the machine, DAY the day the sign-ins were copied
sh install.sh install KERNEL DAY    # one trial, without rach2.noncq, and the restart into it; a third word, noncq, leaves it on
sh install.sh check trial
sh install.sh commit                # the word goes from the installed lines too, and the restart
sh install.sh check new
sh install.sh accept
sh install.sh volumes               # recovery's e2fsck -fn of the data partition and partition 3
sh install.sh undo                  # from any start: back; after its restart, once more
sh install.sh last                  # after a lost connection: what the last step said, and its end
```

What writes runs on the machine by itself. `install.sh` puts step.sh there, checks that it arrived whole, and has systemd run the step as a unit of its own, or `setsid` on partition 3 and in recovery, which have no systemd. The step writes what it says and its end to a file under `/data/nixos/fixup-5abdd7f231`, and the restart is its last act. The caller only reads the file, so the install does not depend on it: when it is lost, the step ends as if it were there, `last` shows how, and the next command follows. A lock refuses a second step meanwhile. One place waits for its caller, recovery between the restart into it and its e2fsck. Any restart there starts the new system. Recovery mounts no volume and so has not the step's file. When its start is the first to answer, `start` takes that for the end of the step that armed it, since a step that fails restarts nothing. The caller keeps the disk's name and the two entries, which `step.sh where` says before the restart. What `e2fsck` said is lost with recovery's memory: when nobody has read it before the next start, `volumes` fails and is run again.

`release.sh` installs the GNU root and its kernel first, copies that kernel to the fallback slot, and only then tries the new system with partition 3 behind it. Here partition 3's root is not touched, so the trial is the one of `step.sh try`, which has the installed system behind it with the installed kernel. A trial records nothing, so its commit is one more start, by the disk's own menu, whose checks make `32cf2zjg` the running record and `jvx87vp0` the fallback. The rest is in `release.sh`'s order: the kernel goes into the fallback slot only once the committed system has passed, and then the profile and the release's record name the new system. Until `accept`, partition 3 keeps the release's kernel.

### The word on the lines

The release gave the lines of `grub.cfg` that start the root the word `rach2.noncq`, twice. `commit` writes blanks over it, in place and through `/dev/bootpart`: the file's name, size and clusters stay, and a power cut between two sectors leaves a whole menu, each line with the word or without. Replacing the file by a rename, as `bootwords.sh` does from recovery, has a moment with no `grub.cfg`, after which the machine starts recovery. A word that crosses the end of a sector may leave a piece, `rach2.no` or `ncq`, which the kernel does not know and passes over. `commit` reads the file back against the copy that `install` kept and names each line and each word that is gone; `undo` puts every byte back. `check` compares each start's `/proc/cmdline` with the old one, word by word and in order.

### What it changes besides the system and the kernel

* `/etc/rach2/release` names the new system and its commit from `accept` on. The GNU root's digest in it stays.
* `/etc/static` points to the new system's `etc`, as its activation has it. Of the other files of `/etc` and `/var` outside the logs, the caches and `/var/tmp`, only the last start's console in `/var/lib/systemd/pstore` was another after the install in the guest.
* GRUB's environment block ends as it was: `saved_entry=candidate`, nothing armed, no `recordfail`. The menu slot ends empty.
* `grub.cfg` loses the word, as above.
* The system profile, `/nix/var/nix/profiles/system`, gets a new generation.
* `/data/nixos/fixup-5abdd7f231/` holds what `undo` needs: the release's kernel, its record, its `grub.cfg` and the words of its line. After `accept` this is the only copy of that kernel on the machine.
* `/nix/var/nix/gcroots/release-system/` pins the old system, the new one and the fallback, so that Nix's collector keeps them. Nothing removes the files of these two directories: whoever installs the next release does, once nobody wants to go back.

### In the guest

[installprove.py](release-system/installprove.py) walks install.sh by UEFI on tryprove.py's disk, with the two kernels, a `grub.cfg` that has the word twice on each line, once across the end of a sector, and a release's record. It reads the kernel of each start from the machine's memory, where its commit's name is.

On 2026-12-23, under KVM, with the kernel `698c5e7fb443` and bash 3.2.57 as the shell of install.sh, macOS's `/bin/sh`, all 77 walks passed. The last change to install.sh, in `last` and `restart`, came when some had run; those that use the two ran again after it:

* `forward`: the install to its end, `volumes` among it.
* `early`, `late`, `wayback`, `noncq`: undo before the trial's restart, on the trial, after the commit, and after `accept`, and the install once more after it; and the same with `rach2.noncq` left on the lines. Each undo brought back the slots, the environment block, the menu, `grub.cfg`, the profile and the release's record as they were, byte for byte. Only the fallback record is the new system's once it had been kept.
* `fails`, `refused`: a trial whose checks fail restarts by itself, and `check` and `commit` refuse it.
* `resets`, `lower`, `lowest`, `gone-third`: undo from partition 3, behind a trial and after the new system was kept. `third`: partition 3 on the new kernel.
* `gone`, `gone-trial`, `gone-back`, `gone-recovery`: `install.sh` and its ssh killed amid each step. The step went on to its end and its restart, `last` read it, and the next command followed.
* `cable-install`, `cable-commit`, `cable-accept`, `cable-undo`: no network for 75 s amid the step. The same `install.sh` went on by itself once it was back.
* `half`, `signed`, `struck`: a step.sh of which half arrived is not run, a second step is refused, a sign-in holds the restart back, and `last` says that a step which a power cut ended was cut off.
* `install-N`, `commit-N`, `accept-N`, `take-N`, `quit-N`, `undo-N`, `home-N`: the power cut before each write of each part. The `torn-` walks: a write of `grub.cfg`, the menu or a kernel slot of which only the first sectors arrived. Each time one of the two systems started, passed its checks, and undo, or `accept` run again, ended as it should.

The walks found three faults of the scripts, all repaired. `undo` on partition 3 ended before its first write, since that root has no `/run`. After a menu write cut halfway, `undo` left the rest of the trial's lines and said it was back. `last` took a machine that was restarting for a step that was cut off. Other failures were the walks' own, and each passed once repaired: single bytes written to `/dev/bootpart`, which refuses them; `undo` before the boot's checks had ended, which it refuses too; a sign-in by an account that the disk did not have; and two queues that ran `home-4` in one directory.

A lone run of the whole install, in seconds, and the LENOVO's as they are expected from its restarts of 22 s and its checks of 5 s:

| Part | Guest | LENOVO |
|---|---|---|
| `before` | 12 | under 60 |
| `install`, with `before` and the restart | 33 | 90 |
| `check trial` | 1 | 5 |
| `commit`, with the restart | 19 | 45 |
| `check new` | 2 | 5 |
| `accept` | 8 | 15 |
| `volumes`, two restarts and 70 s of e2fsck | 106 | 180 to 300 |
| the way back: `undo` with its restart, `check old`, `undo` | 42 | 90 |

### With the word left on

The first install went in with `rach2.noncq` left on the lines, by the third word of `install`. `RACH2_NONCQ=1` has installprove.py's `states` and `walk` do that everywhere: every start must then have the word twice, and `grub.cfg` must be the old one on the disk at a walk's end. On 2026-12-23, with install.sh and step.sh of 67603ad42 and dash as the shell, these walks passed, all but `sectors` by a copy of installprove.py's walks with the same changes, before the mode was in it:

* The whole install, `accept` and `volumes` among it, and `undo` from the committed system and from the accepted one. `grub.cfg`, read from its sectors after each, was the old one byte for byte.
* `sectors`, which compares all 131,072 sectors of the boot partition around each step. `commit` changed 4 of the menu slot and 1 of `grubenv`; `accept` 8,833 of the fallback slot; `undo` the same number of a kernel slot and 1 of `grubenv`, before its restart and after it. No step changed `grub.cfg` or the file system.
* The power cuts at each write: 3 of `commit`, which has one fewer than with the word taken off, 3 of `accept`, and 10 of `undo`, 6 from the committed system and 4 from the trial. The writes and their order are otherwise the same. The other 19 cuts of `undo`, in its second run and before the trial's restart, did not run with the word on, since a reset of the testing host ended them; with the word taken off they had passed.

The lines that say so are `rach2.noncq is on them 8 times` in `before`, and `this boot's line against the installed one: no word differs` with `NCQ not used: rach2.noncq` in each `check`. `commit` prints no line about `grub.cfg` then.

Not checked: the script on a Mac, and anything on the LENOVO. The guest has its disk on AHCI, a virtio display and network card, and a partition 3 of 64 MiB, so the walks say nothing of the LENOVO's graphics, its network or the time of its e2fsck.

## The second install

Task 6866 made the system of the fix-up's second install, which brings VS Code's font caches and the reading ahead after a login beside the kernel with the faster starts. It is `/nix/store/lzng0ym9cnrg0fd02p85kiflmjdxmgi8-nixos-system-rach2-27.05pre-git`, of `nix/system/lenovo.nix` and `nix/system/owner.nix` at 26a331fd5 on `later/second-installation`, built by `make nix-release` with the four key files of `32cf2zjg`. Two commits under `nix/` part it from the first install's sources, besides a Readme that master changed: 7c9b91bc9 for the font caches, and 26a331fd5 for the reading ahead, which is what `later/start-read-tried` has under `nix/` and `man/` at b0b2a956c, in one commit.

Each part can be left out alone. Without the reading ahead the system is `/nix/store/ra9s49inxsw19ns72g15azn1rch4xsl8-nixos-system-rach2-27.05pre-git`, which 95ec8b117, the commit before 26a331fd5, builds.

| | `ra9s49in`, the font caches | `lzng0ym9`, the reading ahead too |
|---|---:|---:|
| Store paths that `32cf2zjg` lacks | 7 | 27 |
| Their export, bytes | 12,709,712 | 22,654,816 |
| On the data partition, KiB | 14,868 | 22,572 |
| Inodes | 1,154 | 20,047 |

Most of the inodes are links: the reader is one of the system's programs, so the directory that gathers those is made anew.

The kernel is `0333df75656bf87f0a75f9c61eb7f7e5f90987668be1c358f14fae49f6418a6b` of 95ec8b117, and names itself 4df9f3b51, the last commit that changed what it is built from. It is the same file with either system, since a commit under `nix/` or `dev-log/` changes nothing in it. Three earlier kernels were tried here and do not go in, each for a way in which its ext2 could lose data in a power cut:

| Kernel | Commit | The fault |
|---|---|---|
| `848a52a68ac0` | 7c9b91bc9 | the removal of a moved file's old name waited in the cache, and the file's only name could go |
| `1d0de7a41fe6` | 72c024d67 | the repair of that left a second way to such a loss |
| `7200f5bfda11` | 1c74d2048 | the removal is written at once again, but a directory renamed to a name just freed could leave two entries of that name |

`install.sh` has the values of this install at 957fe30c0, without `rach2.noncq`. The way back is `32cf2zjg` with `698c5e7fb443`, and what `undo` needs goes to `/data/nixos/fixup-5abdd7f231-2/`, beside the first install's directory. An install without the reading ahead changes `NEW` to `ra9s49in` and `COMMIT` to 95ec8b117.

A trial of the second system for a long run, before its install, is the first half of the same order: `before`, `install`, `check trial`. A plain restart leads back, and `undo` then puts the slot and the menu as they were; until it has run, `before` and `install` refuse. The step `keep` writes no sector of the boot partition. `try` writes 4 sectors of `boot.cfg`, 1 of `grubenv` and those of the kernel in the candidate slot, and `undo` the same ones back. The fallback slot, `grub.cfg` and partition 3 are not written.

In the UEFI guest, on 2026-12-23 and from the disk that the first install's walks had left, accepted with the word on:

* One trial of `lzng0ym9` with `0333df75656b` and one with `7200f5bfda11` by `step.sh try`, from the export that goes to the LENOVO: its seven health checks, `nixcheck.sh`'s `running`, `packages`, `docker`, `fuse` and `desktop`, and back to `32cf2zjg` with both slots, the menu and the records as before. After a login the reading ahead read the lists and its service ended with `success`. That disk has no GNU root and lacks the files of VS Code and IDEA, so those three lists were read in part. No unit failed but, with `7200f5bfda11`, the scope of one greeter's session: the check restarts the greeter at its end, and that session's process had ended before systemd made the scope.
* The same trial of `ra9s49in` with each of the first two kernels of the table, with no failed unit.
* The whole install of `lzng0ym9` with `0333df75656b` by `install.sh` to the end of `volumes`, both runs of `undo`, and `check old`. `commit` took the word from the 4 lines of `grub.cfg` that have it and changed no other byte, and at the end the file was the old one, read from the disk. Before that the same walk passed for `ra9s49in` with `848a52a68ac0`, once with the word left on and once with it taken off.
* `undo` from the trial and, after a second install, from the committed system.
* The trial start and the way back by a plain restart and by a reset, with what each step wrote. The commands that the manager was given for the LENOVO ran word for word, for `lzng0ym9` and for `ra9s49in`, both with `0333df75656b`.
* A power cut before each write of `try` after its first, of `commit` and `accept`, and of `undo` from the armed install, from its trial, from the committed system and from the accepted one after its restart: 39 walks with `lzng0ym9` and `0333df75656b`, the word taken off, all passed. After each the machine started by itself, a second `accept` ended the first, and `undo` led back from the others. They hold for `ra9s49in` by reading: its steps write the same files and sectors in the same order, with another path of the same length.
* A home that Code had used on `32cf2zjg`: the start of `ra9s49in` left all of its files as they were, and Code's use of it there left its font caches so. [first-start.md](first-start.md) has the times of first starts.

The LENOVO's `grub.cfg` has 6 lines with the word and the guest's 4. `step.sh`'s code for `commit` and `undo` ran on a FAT32 image whose `grub.cfg` has six and lies in two pieces: it took out the 12 words, 132 bytes in 9 sectors, and put every byte back.

On the LENOVO, as the manager reports, the trial of `lzng0ym9` with `0333df75656b` began at 09:43 (UTC+6) on 2026-12-23 by the same commands, which printed what they print in the guest but for the count of menu lines, and the long memory case passed on it. The install had not begun when this was written.

Not checked here: `nixcheck.sh`'s `apps` and the native cases, since that disk lacks the largest programs; `install.sh` by the shell of macOS with these values, though the first install's walks ran it with bash 3.2; the torn writes and the lost callers of the first install's walks, whose code has not changed; and `commit`, `accept` and `volumes` on the LENOVO. No suite ran.

## The third install

Task 6888 prepared the install that follows the second. It brings the kernel with the faster start of Steam, `SO_PEERPIDFD`, which the desktop's password dialog needs, and wlroots' two repairs of X11 windows that stayed off the screen. It begins at the second install's end, `lzng0ym9` with `0333df75656b`, and is built from 59faf49c1 on `task/6897`, one commit on ae3562d5b of `later/third-final`. That contains the second install's head, 26a331fd5, so that master can go to it by fast-forward.

| | |
|---|---|
| System | `/nix/store/md49iy0kz86wi12h71733ajc5r85dnx7-nixos-system-rach2-27.05pre-git` |
| Kernel, x86-64 | `a89b4f5356beca4a88d3ccce438819ab72c0b6e33d4576de2eea956bafc0ef06`, which names itself 59faf49c1888 |
| Kernel, i686, linked alone | `03cd3493bcbdcfe88c1b9a7249510d9ca0e84be62707c9f6f620f79716f7010f` |
| Store paths that `lzng0ym9` lacks | 25: an export of 28,020,936 bytes, 98,136 KiB and 20,247 inodes on the data partition |

The commands for the LENOVO gave `step.sh before` 28,504 KiB, which left out the block that ext2 gives each symbolic link of 60 characters or more. The partition had room for either.

The 25 paths take the place of 25. Compared file by file, with the hashes of the pairs made the same, two pairs differ. In wlroots it is `lib/libwlroots-0.20.so` alone. In the sources under `/etc/nixos/rach2` it is the two new files `nix/desktop/wlroots-first-buffer.patch` and `wlroots-queued-events.patch`, `nix/desktop/default.nix`, `nix/Readme.md` and `mk/host-fixtures.mk`. The other 23, labwc and the remote desktop's server among them, hold what they held and name a path of the 25.

The last commit came once ae3562d5b, with the kernel `a7daa46ab9a1`, had passed all that is below. It shows an Intel processor's lowest and highest rate in `/sys/devices/system/cpu/cpufreq` and changes nothing else in the kernel. The system built from it is the same, and so is its export, byte for byte. A guest states no such rates, so the walks run that commit's code only as far as the test for a guest.

A new kernel does not give the system another path by itself: with an earlier state of the join the system built was `lzng0ym9` again. Such an install cannot be made, since `rach2-generation publish` of the system that runs arms nothing: there would be no candidate to judge and no generation behind it. `install.sh before` ends with status 2 on such values, without a reason but before anything of the boot is written. A sentence in `nix/Readme.md`, which is among the system's sources, says so and gives a kernel alone a system of another path.

`install.sh` has its values in one place. A new kernel changes `NEW_KERNEL` and `COMMIT`, a new program of the system `NEW` and `COMMIT`; the other four are the second install's end. The commands are 957fe30c0's. One of them is repaired: `check old` waits for the checks of its start before it reads the fallback's record, which they write after an `undo` of the kept system. The second install's `check old` reads it as soon as the machine answers, so right after that restart it may refuse a good start with `the fallback is` and the new system's path; run again, it passes.

What is different from the second install:

* The way back is `lzng0ym9` with `0333df75656b`, and what `undo` needs goes to `/data/nixos/fixup-5abdd7f231-3/`.
* `32cf2zjg` is the fallback until the new system has passed its first start after `commit`, and `lzng0ym9` from then on. Until then `undo` leaves the records as they were, and the second install's `undo` still leads on to `32cf2zjg` with `698c5e7fb443`. Afterwards it does not, even once the third install was undone, since the fallback record is then the third system: the second install's `undo` refuses and writes nothing. `32cf2zjg` then comes back by an install in the other direction, with its values as `NEW`. Its files stay: `before` pins it as the fallback of that moment, and `/data/nixos/fixup-5abdd7f231-2/` has its kernel.
* The second install took `rach2.noncq` off the lines, so no line changes any more: each `check` says `no word differs`, and `commit` finds every byte of `grub.cfg` as installed and writes none.

In 22 of the second install's 39 power cuts the power goes while the old system runs: the 3 of `try`, the 9 of `undo` before the trial's restart, and the 10 of `undo` after its own. After 20 of them the old system starts again, and they hold for any new kernel. After the first two of `undo` before the trial's restart the trial is still armed and starts, so these two ran again with `a7daa46ab9a1`. The other 17 go while the new kernel runs: 4 of `undo` on the trial, 4 of `commit`, 6 of `undo` on the committed system and 3 of `accept`. No cut depends on the system's value but for the text of its path, whose length is always the same; that is by reading.

In the UEFI guest, on 2026-12-23, with `md49iy0k` and `a7daa46ab9a1` where no other is named, all passed:

* The second install by its own `install.sh` from the first one's end to the end of `volumes`. Its disk is where the third begins.
* The whole install to the end of `volumes`, both runs of `undo`, and `check old`; `undo` from the trial and from the committed system, and after the latter the second install's `undo`, which refused; the trial start and the way back by a plain restart and by a reset; and the second install's `undo` after a trial that was undone, which led to `32cf2zjg` with `698c5e7fb443`.
* On a trial: the seven health checks, `nixcheck.sh`'s `running`, `packages`, `docker`, `fuse` and `desktop`, no failed unit but the one below, the new wlroots and no other in labwc after a login, and the reading ahead. That disk lacks some of the files of Chromium, VS Code and IDEA, so their lists were read in part.
* The 19 power cuts that the new kernel has a part in. The 20 others, with `555d2638179c` and `f50zhca9`, built from b812b93df, a state of the join. After each the machine started by itself, a second `accept` ended the first, and `undo` led back from the others.
* The commands that the manager gets for the LENOVO, word for word: the install to the end of `volumes`, and back.
* With `a89b4f5356be`: the whole install and back, the trial start and the way back by a plain restart and by a reset, and those commands. The cuts did not run again.
* `check old` the moment that the restart of `undo` answers: the second install's refused the good start and passed when run again, the repaired one passed. Both ran from the end of an install of `91br6i8q`, below.
* `before` and `install` with the running system as `NEW`, which refused, with an earlier state of the join.

The second install was also prepared with the window repairs, as `91br6i8qhagw0vsqvzr92j6fin02wwlp` from 55e8516b6 with `0333df75656b`, by the second install's `install.sh` with another `NEW` and `COMMIT`. Begun where a trial of `lzng0ym9` had been undone, it passed the checks, the whole install and each way back, without the cuts. It was not installed on the LENOVO. Its programs are the third system's: the two differ in `nix/Readme.md` and `mk/host-fixtures.mk` alone.

On this computer's Linux, `x11-lost-window/check.sh` with the labwc of each system, windows lost of 4:

| | Nothing forced | X socket read 20 ms late | Events left in libxcb's queue | New Xwayland for each client |
|---|---:|---:|---:|---:|
| `lzng0ym9` | 0 | 4 | 3 | 3 |
| `md49iy0k` and `91br6i8q`, the same labwc | 0 | 0 | 0 | 0 |

After 2 of the first 4 rounds of `nixcheck.sh`'s checks one unit was failed, the scope of a session of the login window, as in the second install's trials. systemd makes that scope once the account's manager has started, and `desktop` ended with a restart of the window that did not wait for it. In a guest 5 of 8 such restarts right after the session began left a failed scope, and none of 8 that waited. `desktop` now waits, and four more rounds left no failed unit. On a trial such a unit has `check trial` and `commit` refuse a good start.

Not checked here: the processor's rates, which the LENOVO shows; the power cuts with `a89b4f5356be`; `nixcheck.sh`'s `apps` and the native cases; `install.sh` by the shell of macOS with these values; and anything on the LENOVO. No suite ran.

## The fourth install

Task 6900 prepared the install that follows the third. It brings a kernel alone, with the repairs that shorten the start of programs and one of data safety: `close_range` had answered 0 and left a file open when another thread closed a number at the same moment. It begins at the third install's end, `md49iy0k` with `a89b4f5356be`, and is built from f35a12855 on `later/fourth`, 28 commits on the third's 59faf49c1, so that master can go to it by fast-forward.

| | |
|---|---|
| System | `/nix/store/szmi5121x9687p65yczfp4455sinp3az-nixos-system-rach2-27.05pre-git` |
| Kernel, x86-64 | `98bd50d29fc803f9f1cf7871bffa373f625a14af3cf7087c4741a6b414aee82a`, which names itself f35a128555c4 |
| Kernel, i686, linked alone | `3402016d3158fdb995790f36bc1aba57602775fe7f14f20067f82b2935e251d1` |
| Store paths that `md49iy0k` lacks | 5: an export of 10,932,672 bytes, 13,472 KiB and 1,084 inodes on the data partition |

No program of the system changes. `nix/Readme.md`, which is among the system's sources, has one sentence more, which says that a change of the file gives the system another path; so this install has one. The five paths are those sources, `etc`, `system.nix`, `release.nix` and the system.

[run.sh](release-system/run.sh) carries it out in three commands, by install.sh and step.sh beside it:

```
sh run.sh load         # the five paths and the kernel, from the testing host, each compared with its digest
sh run.sh trial DAY    # before, install, check trial
sh run.sh commit       # commit, check new, accept, volumes
sh run.sh back         # from the trial or any later start: undo and check old, twice
```

What is different from the third install:

* The way back is `md49iy0k` with `a89b4f5356be`, and what `undo` needs goes to `/data/nixos/fixup-5abdd7f231-4/`.
* `lzng0ym9` is the fallback until the new system has passed its first start after `commit`, and `md49iy0k` from then on.
* A trial of a kernel alone by [trykernel.sh](release-system/trykernel.sh) begins on `md49iy0k`, so it belongs before this install. `load` and `before` refuse while such a trial runs. After this install such a trial needs new values and a system of its own path.

Three of the 28 commits change what ext2 writes or when. 94dd2528d removes a name that the device has never had from the cache alone, 2f727a030 keeps the order of a removal behind two links that crossed on two processors, and f35a12855 ends the mark of 94dd2528d on every block of a request that failed.

On 2026-12-23 each repair's case ran once in a guest on `98bd50d29fc8`, x86-64, and passed: `runtime` of `ext2cut` with 6,245 cuts; `--links-crossed-only` and `--new-names-only` of `ext2_hosttest`; the 19 rows of `missing-pages`; `closeheldmusl`, `pollmusl`; USB input, a stick at rest, plugged and pulled, and 32 MiB over the network; names, descriptors, mounts and `chroot` beside changes, and with memory short; 20,000 names in the cache with memory short; and `mprotect` beside three threads that store.

In the UEFI guest, on the same day, from the third install's end, all passed:

* `run.sh`: `load` with the five paths and the kernel's file deleted first, `trial`, `back`, `trial`, `commit`, `back`.
* The whole install to the end of `volumes`, both runs of `undo`, and `check old`.
* The trial start and the way back by a plain restart and by a reset, and `before` again.
* The power cut before each write that decides what boots: 4 in `commit`, 3 in `accept`, 4 in `accept`'s last part, 6 in `undo` and 2 in the taking back of a trial, 19 in all. Each start after a cut was one of the two systems, and the commands that followed ended the install or undid it.
* The trial of a kernel alone, `trykernelprove.py`'s `disk` and `walk`, from the third install's end, in 146 s.

A further row of `ext2_hosttest`, for a request of blocks that fails, passes on f35a12855 and fails on 2f727a030, by the report of the loop that wrote it.

Not checked here: the LENOVO; `run.sh` by the shell of macOS; `nixcheck.sh` on this system; i686 beyond the link. No suite ran. The lock checker ran in another loop's guests, on five loads, and made one report, which the third install's kernel makes as well: the USB thread takes a lock that may sleep with interrupts off when a stick is pulled.

## The fifth install

Task 6900 prepared the install that follows the fourth. It brings a kernel alone. A USB stick pulled while it is written no longer stops the kernel, nor leaves a block that the next stick is read; and waits for a serial port that is not there, for a pulled stick and for the embedded controller no longer hold up the other calls. It begins at the fourth install's end, `szmi5121` with `98bd50d29fc8`, and is built from 12771561b on `later/fifth-2`, 14 commits on the fourth's f35a12855. The walk of names without the big lock is not in it.

| | |
|---|---|
| System | `/nix/store/pihwm8jrsqsl2wc6x0ll0wcxls2h73kp-nixos-system-rach2-27.05pre-git` |
| Kernel, x86-64 | `9c1c0ef648a998fb64f9b76182f376f1fd034b8803839354558f678c62838e20`, which names itself 12771561b723 |
| Kernel, i686, linked alone | `8031ff3a39b2205a43db173aa119cb074cca1a78863b2a7590b778755dc202b9` |
| Store paths that `szmi5121` lacks | 5: an export of 10,932,784 bytes, 13,472 KiB and 1,084 inodes on the data partition |

No program of the system changes. The five paths are again the sources, whose `nix/Readme.md` has one sentence more, `etc`, `system.nix`, `release.nix` and the system.

[run.sh](release-system/run.sh) carries it out, by install.sh, trykernel.sh and step.sh beside it:

```
sh run.sh try DAY      # the new kernel alone, for one start, on szmi5121 under another path
sh run.sh untry        # from that trial back to the installed system and kernel
sh run.sh load         # the five paths and the kernel, from the testing host, each compared with its digest
sh run.sh trial DAY    # before, install, check trial
sh run.sh commit       # commit, check new, accept, volumes
sh run.sh back         # from the trial or any later start: undo and check old, twice
```

What is different from the fourth install:

* The way back is `szmi5121` with `98bd50d29fc8`, and what `undo` needs goes to `/data/nixos/fixup-5abdd7f231-5/`.
* `md49iy0k` is the fallback until the new system has passed its first start after `commit`, and `szmi5121` from then on.
* `try` and `untry` are new. They need `szmi5121` under a path of its own, `/nix/store/cbg3bsqy8pnw9dw2ccqkns31s16x5qjn-nixos-system-rach2-27.05pre-git`, built from f35a12855 with an empty line more at the end of `nix/Readme.md`: 5 paths, an export of 10,932,672 bytes, 13,472 KiB and 1,084 inodes. `try` loads it.

No commit changes what is written to a disk that stays, or when. Three change the buffer cache where a device goes during a write: f9b24f2dd and 03cfecf4c look a block up again after a write that slept, and 12771561b empties the block of a gone device when its write lets it go. The first two repair a stop of the kernel, the third a wrong block: without it a file of the next stick could take the place of a file of the pulled one, and a write to it went there. The fourth install has all three faults.

On 2026-12-23 each check ran once in a guest on 12771561b, x86-64 where nothing else is said, and passed:

* The stick pulled during a try in part, and as it answers a write that another block waits for, each forced by a test kernel that holds the write: the kernel stopped at 10 of 10 pulls without the repairs and at none of 10 with them. 60 pulls that nothing forced: no stop.
* Another stick in the pulled one's place, with other contents at the same blocks: without the repair a block of the old one was read in 3 of 3 runs and `e2fsck` found blocks claimed twice; with it in none of 3, and `e2fsck` was clean.
* `runtime` of `ext2cut` with 6,234 cuts; names, inodes, descriptors and mounts beside changes, the inodes on i686 too, and with memory short; USB input, a stick at rest, plugged and pulled, and 32 MiB over the network.
* The lock checker's kernel under the same loads of names, inodes and pulls: no report. The fourth install's kernel makes one when a stick is pulled.
* The writes of one set-up beside f35a12855: 3,377 writes of 43,560 sectors on both; and in the log of another, the first 4,968 entries with 1,572 flushes are the same. The rest differs between two runs of f35a12855 too.

In the UEFI guest, on the same day, from the fourth install's end, all passed. The system starts there as on the LENOVO, from an image file on the data partition, which has a `/home`, a `/nix`, an `/etc`, a `/var` and a `/srv` of its own. At each start a file of each name was compared by its content: `/etc`, `/var` and `/srv` were the image's, and `/home` and `/nix` the partition's.

* `run.sh`: `try` with the kernel's file deleted first, `untry`, `load` with the five paths deleted first, `trial`, `back`, `trial`, `commit`, `back`, in 509 s.
* The whole install to the end of `volumes`, both runs of `undo`, and `check old`, in 305 s.
* The trial start and the way back by a plain restart and by a reset, and `before` again, in 350 s.
* The power cut before each write that decides what boots, the fourth install's 19. Each start after a cut was one of the two systems, and the commands that followed ended the install or undid it.

The LENOVO has it since 17:22 on 2026-12-23; the [record of the install](../fixups/2026-12-23-fifth.md) has the steps and what is owed. Not checked here: `run.sh` by the shell of macOS; `nixcheck.sh` on this system. No suite ran.

## The trial of the sixth kernel

Task 6900 prepared one start of the kernel of 50164a188 of `later/sixth` on the fifth install. It was a trial alone: no system was built for it, and the install came with a later head, the seventh's below, whose values the scripts hold now. It ran on the LENOVO from 19:47 on 2026-12-23 and passed.

| | |
|---|---|
| Kernel, x86-64 | `b0c9e5127e71a56d8738b4e51cee8b8d77c25640c260c150febd6ba0b12dc8c4` |
| `pihwm8jr` under a path of its own | `/nix/store/d5yk9mz3m1j7mp4g7ydfqmklifpdy6zh-nixos-system-rach2-27.05pre-git`, built from 12771561b with an empty line more at the end of `nix/Readme.md` |
| Its export | 10,932,784 bytes, `8d07cada27d989412a132c63eeaa5c233bb3dfb37111cc4026c0f15f7a57a6e1` |
| What it takes on the data partition | 5 paths, 13,472 KiB and 1,084 inodes |

```
sh run.sh try DAY      # the new kernel, for one start, on pihwm8jr under another path
sh run.sh untry        # from that trial back to pihwm8jr with 9c1c0ef648a9
```

The files are in the testing host's `/tmp/rach2-6900-sixth`, in memory, and are lost when that host restarts. What `undo` needs goes to `/data/nixos/trykernel-pihwm8jr/` on the LENOVO.

On 2026-12-23 the same tree built 12771561b to `9c1c0ef648a9`, the installed kernel. The new one ran once in a guest with 6 processors, a USB keyboard, mouse and stick on xHCI and a load of 16 processes for 5 s: it came up, found the three devices and powered off, with no fault. Not checked: the trial's steps with these values, which are the fifth install's but for the digests and paths; the kernel under the NixOS desktop; i686.

## The seventh install

Task 6900 built the system of 39723e030 of `later/seventh`, with the fifth install as what it replaces. The [record of the install](../fixups/2026-12-23-seventh.md) has its commits, its digests, what it changes on a disk and what is owed.

| | |
|---|---|
| System | `/nix/store/907qqb4lil05hk238vhhqchzbca2fm1i-nixos-system-rach2-27.05pre-git` |
| Kernel, x86-64 | `aacdccc15c52a02d60fc53fc3fb5bea5ba78601d3f82b828404b08d66eb2c16a` |
| Store paths that `pihwm8jr` lacks | 20: an export of 24,901,352 bytes, 94,236 KiB and 19,941 inodes on the data partition |

No program changes, and still there are 20 paths where the fifth had five: `mk/host-fixtures.mk` is among the sources of the RDP server, so a change of that file for the host tests gives the server, and each list of programs and services that names it, a path of its own.

The verbs of run.sh are the fifth install's. The way back is `pihwm8jr` with `9c1c0ef648a9`, and what `undo` needs goes to `/data/nixos/fixup-5abdd7f231-7/`. `try` and `untry` use `d5yk9mz3`, the sixth trial's.

On 2026-12-23 `run.sh` ran once in the UEFI guest, from the fifth install's end, all in memory, and passed: `load` with the 20 paths deleted first in 9 s, `trial` in 31 s, `commit` in 121 s and `back` in 24 s. At the four starts that were compared, the files were the image's and the partition's as in the fifth install's walk. After `back` the slots, the menu, the profile and the record were as before. The 19 power cuts did not run, since neither the scripts nor the choice of what boots changed, nor did `try` and `untry` with this kernel.

The LENOVO has it since 21:19 on 2026-12-23.

## The eighth install

Task 6900 built the system of 220d4bf83 of `later/eighth-b`, with the seventh install as what it replaces. The [record of the install](../fixups/2026-12-23-eighth.md) has its commits, its digests and what is owed.

| | |
|---|---|
| System | `/nix/store/1f96md79s509x9zqbnjvcdj2k0xq35x5-nixos-system-rach2-27.05pre-git` |
| Kernel, x86-64 | `528b88b027892ef36072d7c5567eb78857b431ee8cee2322d281b764d5a49b7c` |
| Store paths that `907qqb4l` lacks | 22: an export of 24,953,296 bytes, 94,316 KiB and 19,949 inodes on the data partition |

One program changes, `rach2-read-ahead`. The verbs of run.sh are the seventh install's. The way back is `907qqb4l` with `aacdccc15c52`, and what `undo` needs goes to `/data/nixos/fixup-5abdd7f231-8/`.

`try` and `untry` are for a kernel alone on the eighth system. They use its twin, `/nix/store/pkakf3601g9mx0lfj2yird9kicsvqy0j-nixos-system-rach2-27.05pre-git`, built from 220d4bf83 with an empty line more at the end of `nix/Readme.md`: 5 paths, an export of 10,939,808 bytes, 13,480 KiB and 1,084 inodes. The kernel is named by its digest, and its file is `k-` with the first twelve digits of it, beside the export:

```
sh run.sh try DAY SHA256
sh run.sh untry SHA256
```

On 2026-12-23 `run.sh` ran once in the UEFI guest, from the seventh install's end, all in memory, and passed: `load` with the 22 paths deleted first in 7 s, `trial` in 25 s, `commit` in 113 s and `back` in 42 s. The files at the four starts that were compared, and the slots, the menu, the profile and the record after `back`, were as in the seventh install's walk. The 19 power cuts and `try` and `untry` with these values did not run.

The LENOVO has it since 23:20 on 2026-12-23. `volumes` did not end there: it waited ten minutes for the first line of a step whose machine was in recovery already, and `e2fsck` was run by hand. `start` and `volumes` are changed since. A stand-in for the machine forced the restart before the first line, the loss of what `e2fsck` said, and a volume that is not clean: the first passes now, where the old script waited its time out, and the others fail with the next command named. The changed script has not run on the LENOVO.

## The ninth install

Task 6900 built the system of f8c7f7197, the head of `later/ninth`, with the eighth install as what it replaces. The LENOVO runs it since 01:44 on 24 December 2026 (UTC+6); the record is [2026-12-24-ninth.md](../fixups/2026-12-24-ninth.md).

| | |
|---|---|
| System | `/nix/store/c46jn32cf7klsaqq138ml8z97qspmhij-nixos-system-rach2-27.05pre-git` |
| Kernel, x86-64 | `755168249ecd7a48bdd488b57e9cb8ca435153c7f3fc6208380a99be79389b8e` |
| Store paths that `1f96md79` lacks | 20: an export of 24,908,384 bytes, 94,252 KiB and 19,941 inodes on the data partition |

No program changes. The verbs of run.sh are the seventh install's. The way back is `1f96md79` with `528b88b02789`, and what `undo` needs goes to `/data/nixos/fixup-5abdd7f231-9/`.

`try` and `untry` are for a kernel alone on the ninth system, as those of the eighth were on the eighth. They use its twin, `/nix/store/mzm55zm8i423x18zw5b4kanbr4pxs28y-nixos-system-rach2-27.05pre-git`, built from f8c7f7197 in the same way: 5 paths, an export of 10,940,512 bytes, 13,484 KiB and 1,084 inodes.

On 2026-12-24 `run.sh` ran once in the UEFI guest, from the eighth install's end, all in memory, and passed: `load` with the 20 paths deleted first in 9 s, `trial` in 32 s, `commit` in 151 s and `back` in 33 s. `commit` ended with `volumes` by the script changed after the eighth install, and `e2fsck` found nothing on either volume. The files at the four starts, and the slots, the menu, the profile and the record after `back`, were as in the eighth's walk. The 19 power cuts and `try` and `untry` with these values did not run.

## The tenth install

Task 6900 built the system of 3fb7b9877, `later/tenth-system`, with the ninth install as what it replaces. The LENOVO runs it since 03:15 on 24 December 2026 (UTC+6); the record is [2026-12-24-tenth.md](../fixups/2026-12-24-tenth.md). That commit is one sentence of `nix/Readme.md` over 82a20f064, the closed head of `later/tenth`, whose changes are the kernel's alone: without it the system would have the ninth's path, and `rach2-generation publish` arms nothing for a system that runs already.

| | |
|---|---|
| System | `/nix/store/aj5smx47a5rm3av40i2b3nqb8da69s35-nixos-system-rach2-27.05pre-git` |
| Kernel, x86-64 | `3828a08442388f3968300c7083fe11d7266ddf26acbac15adce52d41a0ba16cd`, the same from either commit |
| Store paths that `c46jn32c` lacks | 5: an export of 10,940,680 bytes, 13,484 KiB and 1,084 inodes on the data partition |

No program changes. The verbs of run.sh are the seventh install's. The way back is `c46jn32c` with `755168249ecd`, and what `undo` needs goes to `/data/nixos/fixup-5abdd7f231-10/`.

`try` and `untry` are for a kernel alone on the tenth system, as those of the ninth were on the ninth. They use its twin, `/nix/store/zg1y6bdl8ra485p6ga1bdg64bi35946b-nixos-system-rach2-27.05pre-git`, built from 3fb7b9877 in the same way: 5 paths, an export of 10,940,680 bytes, 13,484 KiB and 1,084 inodes.

On 2026-12-24 `run.sh` ran once in the UEFI guest, from the ninth install's end, all in memory, and passed: `load` with the 5 paths deleted first in 3 s, `trial` in 28 s, `commit` in 141 s and `back` in 34 s. `commit` ended with `volumes`, and `e2fsck` found nothing on either volume. The 19 power cuts and `try` and `untry` with these values did not run.

## The eleventh install

Task 6900 built the system of 216144a3e, the closed head of `later/eleventh`, with the tenth install as what it replaces. The LENOVO runs it since 04:02 on 24 December 2026 (UTC+6); the record is [2026-12-24-eleventh.md](../fixups/2026-12-24-eleventh.md). Its changes are the kernel's alone, but for one sentence of `nix/Readme.md` in it, which gives the system a path of its own.

| | |
|---|---|
| System | `/nix/store/428cjjvvmw5n9h57rcvhipav6s0k74yg-nixos-system-rach2-27.05pre-git` |
| Kernel, x86-64 | `b914ef089133f9382cde1e4dfefe1a4f58f4b5e1a1a1a91364d22eb95b15aa7b` |
| Store paths that `aj5smx47` lacks | 5: an export of 10,940,808 bytes, 13,484 KiB and 1,084 inodes on the data partition |

No program changes. The verbs of run.sh are the seventh install's. The way back is `aj5smx47` with `3828a0844238`, and what `undo` needs goes to `/data/nixos/fixup-5abdd7f231-11/`.

`try` and `untry` are for a kernel alone on the eleventh system. They use its twin, `/nix/store/ygmzy1gzydvq3ysclg23nhg0q6n7jn62-nixos-system-rach2-27.05pre-git`, built with one empty line more in `nix/Readme.md`: 5 paths, an export of 10,940,808 bytes, 13,484 KiB and 1,084 inodes.

On 2026-12-24 `run.sh` ran once in the UEFI guest, from the tenth install's end, and passed: `load` with the 5 paths deleted first in 2 s, `trial` in 31 s, `commit` in 146 s and `back` in 29 s. `commit` ended with `volumes`, and `e2fsck` found nothing on either volume. The 19 power cuts and `try` and `untry` with these values did not run.

## The twelfth install

Task 6921 built the system of 98295ec1a, the closed head of `later/twelfth`, with the eleventh install as what it replaces. The LENOVO ran it from 04:49 on 24 December 2026 (UTC+6) until the thirteenth; the record is [2026-12-24-twelfth.md](../fixups/2026-12-24-twelfth.md). Its changes are the kernel's alone. A line of `mk/host-fixtures.mk`, which is among the sources of the RDP server, gives the server and the system paths of their own; the server's files are the same.

| | |
|---|---|
| System | `/nix/store/8hd7jxv24ij6084kj27wax9k4vkspqn4-nixos-system-rach2-27.05pre-git` |
| Kernel, x86-64 | `728ef883d32911b9953b4dd95a7e08a293e1862c132c41060db1cffebfd983b3` |
| Store paths that `428cjjvv` lacks | 20: an export of 24,908,704 bytes, 94,248 KiB and 19,941 inodes on the data partition |

No program changes. The verbs of run.sh are the seventh install's. The way back is `428cjjvv` with `b914ef089133`, and what `undo` needs goes to `/data/nixos/fixup-5abdd7f231-12/`.

`try` and `untry` are for a kernel alone on the twelfth system. They use its twin, `/nix/store/ndxmhhcs6g36sd0d1jxjg5kqs56p3vy6-nixos-system-rach2-27.05pre-git`, built with one empty line more in `nix/Readme.md`: 5 paths, an export of 10,940,832 bytes, 13,484 KiB and 1,084 inodes.

A kernel carries the number of the commit it was built from. A build of the same tree under another commit has another digest, so the values are taken from a build of the closed head itself.

On 2026-12-24 `run.sh` ran once in the UEFI guest, from the eleventh install's end, all in memory, and passed: `load` with the 20 paths deleted first in 7 s, `trial` in 27 s, `commit` in 128 s and `back` in 29 s. `commit` ended with `volumes`, and `e2fsck` found nothing on either volume. The 19 power cuts and `try` and `untry` with these values did not run.

## The thirteenth install

Task 6899 built the system of 596069cf3, the closed head of `later/thirteenth`, with the twelfth install as what it replaces. The LENOVO ran it from 05:45 on 24 December 2026 (UTC+6) until the manager's order of 06:22 to take it back to the twelfth's, since a connection to the bus could stand still; the record is [2026-12-24-thirteenth.md](../fixups/2026-12-24-thirteenth.md). Its changes are the kernel's alone, but for one sentence of `nix/Readme.md`, which gives the system a path of its own: 433fd7458, the head below it, gives the twelfth's.

| | |
|---|---|
| System | `/nix/store/x2hpp7m5nla36ff4r0i11lvmdffwg07i-nixos-system-rach2-27.05pre-git` |
| Kernel, x86-64 | `0838f347a7b258423e01498e6dbe064b971b2d14420ada7ff52cbed474863798`, the same from either head |
| Store paths that `8hd7jxv2` lacks | 5: an export of 10,941,000 bytes, 13,484 KiB and 1,084 inodes on the data partition |

No program changes. The verbs of run.sh are the seventh install's. The way back is `8hd7jxv2` with `728ef883d329`, and what `undo` needs goes to `/data/nixos/fixup-5abdd7f231-13/`.

`try` and `untry` are for a kernel alone on the thirteenth system. They use its twin, `/nix/store/vb3hcbzgxxi0j9gz2xagybj2fz4r6iyc-nixos-system-rach2-27.05pre-git`, built with one empty line more in `nix/Readme.md`: 5 paths, an export of 10,941,000 bytes, 13,484 KiB and 1,084 inodes.

The build was checked against the twelfth's: the tree of 98295ec1a with the four files of `krffs/` from the twelfth's own sources gives `8hd7jxv2` again. In both exports each path comes after those it names. The manager walked `run.sh` in the UEFI guest and then ran it on the LENOVO.

## The fourteenth install

Task 6899 built the system of 9de589278, the closed head of `later/fourteenth`, with the twelfth install as what it replaces, since the thirteenth's was taken back. The LENOVO runs it since 07:09 on 24 December 2026 (UTC+6); the record is [2026-12-24-fourteenth.md](../fixups/2026-12-24-fourteenth.md). Its changes are the kernel's and one manual page of a system call, which is not among the system's sources, so one sentence of `nix/Readme.md` gives it a path of its own: 334e56790, the head below it, gives the thirteenth's.

| | |
|---|---|
| System | `/nix/store/khchrdbbbp4b25h8gw9kamg1bg337y9k-nixos-system-rach2-27.05pre-git` |
| Kernel, x86-64 | `b198c44c16b8bf4f3b605acbb9101fd7ff77db41538d3205912e795d74f97c9f` |
| Store paths that `8hd7jxv2` lacks | 5: an export of 10,941,152 bytes, 13,484 KiB and 1,084 inodes on the data partition |

No program changes. The verbs of run.sh are the seventh install's. The way back is `8hd7jxv2` with `728ef883d329`, and what `undo` needs goes to `/data/nixos/fixup-5abdd7f231-14/`.

`try` and `untry` are for a kernel alone on the fourteenth system. They use its twin, `/nix/store/bwcp858l5ix00mfqi3c494ldzk8vx9p9-nixos-system-rach2-27.05pre-git`, built with one empty line more in `nix/Readme.md`: 5 paths, an export of 10,941,152 bytes, 13,484 KiB and 1,084 inodes.

The build was checked against the thirteenth's: the tree of 596069cf3 with the four files of `krffs/` from the twelfth's own sources gives `x2hpp7m5` again. In both exports each path comes after those it names.

On 2026-12-24 `run.sh` ran in the UEFI guest, all in memory, and passed, with the twelfth's system running and the thirteenth's, `x2hpp7m5`, as the fallback of the record, as the way back from the thirteenth leaves the LENOVO: `load` in 2 s, `trial` in 26 s, `commit` in 108 s and `back` in 24 s. Two walks before it passed too, with `4df55670bc51`, the kernel of 6f41557f5, which lost 512 bytes of its heap at each open of a device or of a file of `/sys`. The first of them had the eleventh's system as the fallback, and its values would have been refused on the LENOVO, since the first check of `trial` takes no other fallback than `PREVIOUS`. In all three, `commit` ended with `volumes`, `e2fsck` found nothing on either volume, and after `back` the slots, the menu, the profile and the record were as before.

Four of a walk's five restarts stop a whole system. From the first unit stopped to the end these took 0.8 to 1.0 s in all three walks, and none waited for a unit. The fifth, out of recovery, was not timed alone. What passes between the command and the first unit is not in these figures, but the steps as wholes took about what they took in the twelfth's walk: 27, 128 and 29 s for `trial`, `commit` and `back`. The 19 power cuts and `try` and `untry` with these values did not run. The manager ran `run.sh` with them on the LENOVO.

## The fifteenth install

Task 6899 built the system of b3ce548b3, the closed head of `later/fifteenth`, with the fourteenth install as what it replaces. The LENOVO has it since 07:52 on 24 December 2026, as [its record](../fixups/2026-12-24-fifteenth.md) says. Its changes are the kernel's and one manual page of a device, which is not among the system's sources, so one sentence of `nix/Readme.md` gives it a path of its own: 1f04446ee, the head below it, gives the fourteenth's.

| | |
|---|---|
| System | `/nix/store/9dr4wm1ii78a52wyzd25j34xf7mzy5cs-nixos-system-rach2-27.05pre-git` |
| Kernel, x86-64 | `e221e800f2f95772c46f0862bf80911fd5a670fd65cecbf3735efed76e3e41d3` |
| Store paths that `khchrdbb` lacks | 5: an export of 10,941,312 bytes, 13,484 KiB and 1,084 inodes on the data partition |

No program changes. The verbs of run.sh are the seventh install's. The way back is `khchrdbb` with `b198c44c16b8`, and what `undo` needs goes to `/data/nixos/fixup-5abdd7f231-15/`. The first check of `trial` expects the twelfth's system, `8hd7jxv2`, as the fallback of the record.

`try` and `untry` are for a kernel alone on the fifteenth system. They use its twin, `/nix/store/w6s3bjl2igp3i2x18cg26fqsv84ismcg-nixos-system-rach2-27.05pre-git`, built with one empty line more in `nix/Readme.md`: 5 paths, an export of 10,941,312 bytes, 13,484 KiB and 1,084 inodes.

In both exports each path comes after those it names.

On 2026-12-24 `run.sh` ran in the UEFI guest, all in memory, and passed, from the fourteenth's system with the twelfth's as the fallback of the record: `load` in 2 s, `trial` in 25 s, `commit` in 113 s and `back` in 26 s. `commit` ended with `volumes`, `e2fsck` found nothing on either volume, and after `back` the slots, the menu, the profile and the record were as before.

From this install on a walk checks two things more, and fails on either:

* **A stop of a whole system that takes over 10 s.** The four that are timed took 0.8 to 0.9 s, and none waited for a unit. The restart out of recovery is not timed alone.
* **Opens that keep the kernel's memory:** `HeapUsed` in `/proc/meminfo`, before and after 20,000 opens each of `/dev/null`, a file of `/sys`, one of `/proc`, `/etc/os-release`, a file of `/tmp`, one of `/dev/shm` and a missing name of `/dev`, may not grow by more than 1 MiB. It grew at none of the seven.

The 19 power cuts and `try` and `untry` with these values did not run. The manager ran `run.sh` with them on the LENOVO.

## The sixteenth install

Task 6899 built the system of 095674e07, the closed head of `later/sixteenth`, with the fifteenth install as what it replaces. The LENOVO has it since 08:38 on 24 December 2026, as [its record](../fixups/2026-12-24-sixteenth.md) says. Its changes are the kernel's and the pages of three system calls, which are not among the system's sources, so one sentence of `nix/Readme.md` gives it a path of its own: c82012160, the head below it, gives the fifteenth's.

| | |
|---|---|
| System | `/nix/store/j94qqmww0yahdr3lsh36pf499yya9y9c-nixos-system-rach2-27.05pre-git` |
| Kernel, x86-64 | `cff6cd1908d6b6f0b893b8a964daed379ba60bc05da444a2d1a908437e0a6a13` |
| Store paths that `9dr4wm1i` lacks | 5: an export of 10,941,448 bytes, 13,488 KiB and 1,084 inodes on the data partition |

No program changes. The verbs of run.sh are the seventh install's. The way back is `9dr4wm1i` with `e221e800f2f9`, and what `undo` needs goes to `/data/nixos/fixup-5abdd7f231-16/`. The first check of `trial` expects the fourteenth's system, `khchrdbb`, as the fallback of the record.

`try` and `untry` are for a kernel alone on the sixteenth system. They use its twin, `/nix/store/f7vrb2figvxn7lwhcazwjlqy3pjjq7ic-nixos-system-rach2-27.05pre-git`, built with one empty line more in `nix/Readme.md`: 5 paths, an export of 10,941,448 bytes, 13,488 KiB and 1,084 inodes.

In both exports each path comes after those it names.

On 2026-12-24 `run.sh` ran in the UEFI guest, all in memory, and passed, from the fifteenth's system with the fourteenth's as the fallback of the record: `load` in 3 s, `trial` in 40 s, `commit` in 164 s and `back` in 31 s. Power cuts ran on the same host beside it, so these are not the install's own times: 40 s of the 51 that `commit` took more than in the fifteenth's walk are one `e2fsck` in the guest. `commit` ended with `volumes`, `e2fsck` found nothing on either volume, and after `back` the slots, the menu, the profile and the record were as before. The four stops that are timed took 0.8 to 1.1 s, and none waited for a unit. 20,000 opens each of seven paths left at most 256 bytes more of the kernel's heap in use.

The 19 power cuts and `try` and `untry` with these values did not run. The manager ran `run.sh` with them on the LENOVO.

## The seventeenth install

Task 6899 built the system of 5c358cd65, the closed head of `later/seventeenth`, with the sixteenth install as what it replaces. Its changes are the kernel's and pages of system calls, which are not among the system's sources, so one phrase of `nix/Readme.md` gives it a path of its own: 7a1407dea, the head before that phrase, gives the sixteenth's.

| | |
|---|---|
| System | `/nix/store/k5hvs62b78gw4f33f1pfq4ishxm00q2f-nixos-system-rach2-27.05pre-git` |
| Kernel, x86-64 | `26902403799b9f82886b4d70666627cd440e03dfc7939de84f7151ed26e933d9` |
| Store paths that `j94qqmww` lacks | 5: an export of 10,941,488 bytes, 13,488 KiB and 1,084 inodes on the data partition |

No program changes. The verbs of run.sh are the seventh install's. The way back is `j94qqmww` with `cff6cd1908d6`, and what `undo` needs goes to `/data/nixos/fixup-5abdd7f231-17/`. The first check of `trial` expects the fifteenth's system, `9dr4wm1i`, as the fallback of the record.

`try` and `untry` are for a kernel alone on the seventeenth system. They use its twin, `/nix/store/g98m3q7h4f1wjp0ialgirnzgf5hasskh-nixos-system-rach2-27.05pre-git`, built with one empty line more in `nix/Readme.md`: 5 paths, an export of 10,941,488 bytes, 13,488 KiB and 1,084 inodes.

In both exports each path comes after those it names.

On 2026-12-24 `run.sh` ran in the UEFI guest, all in memory, and passed, from the sixteenth's system with the fifteenth's as the fallback of the record: `load` in 2 s, `trial` in 25 s, `commit` in 116 s and `back` in 28 s. No power cuts ran beside it, but builds and other guests did. `commit` ended with `volumes`, `e2fsck` found nothing on either volume, and after `back` the slots, the block, the menu, the profile and the record were as before, and `grub.cfg` was the old one byte for byte. The four stops that are timed took 0.9 to 1.1 s, and none waited for a unit. 20,000 opens each of seven paths left no more of the kernel's heap in use than before them.

The 19 power cuts and `try` and `untry` with these values did not run, nor `run.sh` on the LENOVO.

## The eighteenth install

Task 6899 built the system of 1772d1a36, the closed head of `later/eighteenth`, with the seventeenth install as what it replaces. Its changes are the kernel's, host tests and pages of the manual. One of them, `mk/host-fixtures.mk`, is among the files the remote desktop's server is built with, so the system has a path of its own with no change made for that.

| | |
|---|---|
| System | `/nix/store/847qziigfndb8k3ja6cvigjm2wcjcysb-nixos-system-rach2-27.05pre-git` |
| Kernel, x86-64 | `b0e3150867926fbd4b6fdb624ad2f49efea931025ee6ce465ecd8da3d3f62280` |
| Store paths that `k5hvs62b` lacks | 20: an export of 24,909,808 bytes, 94,252 KiB and 19,941 inodes on the data partition |

No program changes: `rach2-rdp` has a new path with the old one's files, byte for byte, and what names it has a new path for that. The verbs of run.sh are the seventh install's. The way back is `k5hvs62b` with `26902403799b`, and what `undo` needs goes to `/data/nixos/fixup-5abdd7f231-18/`. The first check of `trial` expects the sixteenth's system, `j94qqmww`, as the fallback of the record.

`try` and `untry` are for a kernel alone on the eighteenth system. They use its twin, `/nix/store/sf8pj2nwvw5y920d0hi7jgrvqdai6drg-nixos-system-rach2-27.05pre-git`, built with one empty line more in `nix/Readme.md`: 5 paths that `847qziig` lacks, an export of 10,941,936 bytes, 13,488 KiB and 1,084 inodes.

In both exports each path comes after those it names.

On 2026-12-24 `run.sh` ran in the UEFI guest, all in memory, and passed, from the seventeenth's system with the sixteenth's as the fallback of the record: `load` in 5 s, `trial` in 29 s, `commit` in 105 s and `back` in 23 s. No power cuts ran beside it, but other guests did. `commit` ended with `volumes`, `e2fsck` found nothing on either volume, and after `back` the slots, the block, the menu, the profile and the record were as before, and `grub.cfg` was the old one byte for byte. The four stops that are timed took 0.7 to 0.9 s, and none waited for a unit. 20,000 opens each of seven paths left no more of the kernel's heap in use than before them.

The 19 power cuts and `try` and `untry` with these values did not run, nor `run.sh` on the LENOVO.

## The nineteenth install

Task 6966 built the system of 7c843e1bb, the closed head of `later/lock-out`, whose kernel has no big lock, with the eighteenth install as what it replaces. Two changes outside the kernel give it a path of its own: `mk/host-fixtures.mk`, which is among the files the remote desktop's server is built with, and the text at the head of `nix/desktop/labwc-vfork.patch`, from which labwc is built.

| | |
|---|---|
| System | `/nix/store/z3c1raabk9dqpi1n2382h5nan0kqhl4d-nixos-system-rach2-27.05pre-git` |
| Kernel, x86-64 | `51d73722785a127719faacb60b22df034d7d42f2d6cf776b7e657297676ea6bc` |
| Store paths that `847qziig` lacks | 24: an export of 25,803,352 bytes, 95,672 KiB and 20,108 inodes on the data partition |

No program changes. labwc and `rach2-rdp` were built again, and what names them has a new path for that. Each of the 24 paths was compared with the eighteenth's of the same name, with the changed store paths in the files taken as equal: only `source`, the copy of the tree, differs, in five files, which are the two above, `nix/Readme.md`, and `Readme.md` and `switch.py` of `tests/fixtures/user-test`. The verbs of run.sh are the seventh install's. The way back is `847qziig` with `b0e315086792`, and what `undo` needs goes to `/data/nixos/fixup-5abdd7f231-19/`. The first check of `trial` expects the seventeenth's system, `k5hvs62b`, as the fallback of the record.

`try` and `untry` are for a kernel alone on the nineteenth system. They use its twin, `/nix/store/a7hrw51apa6khkfphrilvjmlq0cla0kp-nixos-system-rach2-27.05pre-git`, built with one empty line more in `nix/Readme.md`: 5 paths that `z3c1raab` lacks, an export of 10,931,392 bytes, 13,476 KiB and 1,084 inodes.

In both exports each path comes after those it names.

On 2026-12-24 `run.sh` ran in the UEFI guest, all in memory, and passed, from the eighteenth's system with the seventeenth's as the fallback of the record: `load` in 4 s, `trial` in 23 s, `commit` in 108 s and `back` in 23 s. Other loops worked on the host beside it. Two walks before it passed too, with kernels that are not to be installed: `d9b13848b15e` of 8eb392dcc, which lacks the repair of a network card's counts, and `51cadebec943` of 9efd40750, whose own ping calls leave a network namespace. `commit` ended with `volumes`, `e2fsck` found nothing on either volume, and after `back` the slots, the block, the menu, the profile and the record were as before, and `grub.cfg` was the old one byte for byte. The four stops that are timed took 0.7 to 0.9 s each, and none waited for a unit. 20,000 opens each of seven paths left at most 704 bytes more of the kernel's heap in use than before them.

The 19 power cuts and `try` and `untry` with these values did not run, nor `run.sh` on the LENOVO.

## The twentieth install

Task 6993 built the system of 4517eae38, the head of `later/next`, with the nineteenth install as what it replaces. Packages change this time, and not the kernel alone.

| | |
|---|---|
| System | `/nix/store/ryz3106hidcks2cijd8pka3wg8i9s9k8-nixos-system-rach2-27.05pre-git` |
| Kernel, x86-64 | `d3534a9bbe34203fb9dd7f7fe411f2224423e4679bdf62df6f8773dbe77d07ce` |
| Store paths that `z3c1raab` lacks | 32: an export of 32,039,432 bytes, 103,008 KiB and 20,519 inodes on the data partition |

28 of the 32 paths have one of the same name in the nineteenth system, and were compared with it file by file, with the changed store paths in the files taken as equal. What differs:

* `xfce4-screensaver`: the saver and its dialog, by d6d403622, which shows the desktop's wallpaper on the lock screen.
* `rach2-xfdesktop`: its two programs, by 66e0dac39, whose own default is Rach2's wallpaper.
* `code-launcher`, `rider-launcher` and `rach2-containers-manual`: one manual page each. The launchers themselves are the same.
* `tmpfiles.d` and `etc`: `rach2-vscode.conf` and `rach2-rider.conf`, which make the links `/usr/local/bin/code` and `/snap/rider/current`, by b989950d1.
* `source`, the copy of the tree.

The four without such a path are these two files and the trees behind the two links, `code-usr-local` and `rider-snap`. The other 20 have new paths for the names in them, `rach2-rdp` among them, which was built again with the same files. VS Code and Rider themselves are the installed ones. `unity-editors` is a guest's program and is not in this system.

The verbs of run.sh are the seventh install's. The way back is `z3c1raab` with `51d73722785a`, and what `undo` needs goes to `/data/nixos/fixup-7c843e1bb7-20/`, beside the nineteenth's own directory. The first check of `trial` expects the eighteenth's system, `847qziig`, as the fallback of the record. After `back` the two links stay, since nothing of the old system removes them; they lead to the new system's paths until Nix's collector takes those.

step.sh has one more verb, `added`, which only reads and starts none of the programs. It ends with 1 unless each of the two links is the one that the new system names, with the version, the program and Rider's plugins behind it that Unity's packages read, and unless the saver tells its dialog the wallpaper's place and the default pictures are there. `install.sh check` runs it on the new system: on the trial, so that a fault shows before the commit, and again before `accept` writes. The guest's disk leaves VS Code and Rider out, so disk.py keeps the few files of theirs that the look reads.

`try` and `untry` are for a kernel alone on the twentieth system. They use its twin, `/nix/store/d5rps4vbqangdvb8r4sc16kvf2spw1lv-nixos-system-rach2-27.05pre-git`, built with one empty line more in `nix/Readme.md`: 5 paths that `ryz3106h` lacks, an export of 10,961,328 bytes, 13,520 KiB and 1,090 inodes.

On 2026-12-25 `run.sh` ran in the UEFI guest, all in memory, and passed, from the nineteenth's system with the eighteenth's as the fallback of the record: `load` in 7 s, `trial` in 74 s, `commit` in 144 s and `back` in 25 s. Other loops worked on the host beside it, whose load was 14 to 23 on 10 processors. `commit` ended with `volumes`, `e2fsck` found nothing on either volume, and after `back` the slots, the block, the menu, the profile and the record were as before, and `grub.cfg` was the old one byte for byte. The four stops that are timed took 0.9 to 1.5 s each, and none waited for a unit. `added` passed on the trial and on the committed system. With the link of Rider led elsewhere, with Code's removed and with the pictures moved away it ended with 1 each time and named the fault, and it passed again after each was put back. In a second guest, on the trial, 20,000 opens each of seven paths left no more of the kernel's heap in use than before them.

A walk before that one stood still in recovery, which refused the login: the guest's recovery image had an older key of the clone's. With the key added at its console it passed too, and the walk above has an image with the right key and no hand in it.

The 19 power cuts and `try` and `untry` with these values did not run, nor `run.sh` on the LENOVO.

## The twenty-first install

Task 7042 took seven repairs of 2026-12-25, and an eighth that a second reading of them asked for, onto `later/next` after the twentieth system was built, which was not installed. This install has its place: the system is the same, and the kernel is that of c6294dd20.

| | |
|---|---|
| System | `/nix/store/ryz3106hidcks2cijd8pka3wg8i9s9k8-nixos-system-rach2-27.05pre-git` |
| Kernel, x86-64 | `57689818e1948e45d2ed91996da63cc19d330827b8c77771a715929951a0ff07` |
| Store paths that `z3c1raab` lacks | 32: the twentieth's export, byte for byte |

The repairs, all in the kernel:

* FUSE, 2518d5da1, 7aa8ce381 and 6511a1ef2: the holds of a directory at its removal and at a daemon's notification, and the page of a partial write.
* Merged fences, b69d5df55 and 01b3e15fc: a reference for each callback, and one for each leaf until the merge has its own.
* Swap, ff8d026b0, c6294dd20 and 4ff1f0e49: reclaim leaves alone a frame that its owner has freed, whether it is free or given out again, and a swap entry's fault maps a frame only while the swap cache has it for that slot.

7cd2689cf beside them moves a count out of a `for`, whose comma operator the push check refuses, and changes nothing that runs.

The way back is the nineteenth's system, `z3c1raab` with `51d73722785a`, as for the twentieth, and what `undo` needs goes to `/data/nixos/fixup-7c843e1bb7-21/`. The twin for `try` and `untry` is the twentieth's, `d5rps4vb`. No script changed but in its values.

The host test of `swap.c` fails in 6 rows without ff8d026b0 and in one without c6294dd20, and passes with them.

On 2026-12-25 `run.sh` ran in the UEFI guest, all in memory, and passed, from the nineteenth's system with the eighteenth's as the fallback of the record: `load` in 6 s, `trial` in 28 s, `commit` in 124 s and `back` in 24 s. `commit` ended with `volumes`, `e2fsck` found nothing on either volume, and after `back` the slots, the block, the menu, the profile and the record were as before, and `grub.cfg` was the old one byte for byte. The four stops that are timed took 0.8 to 1.1 s each. The same walk passed before it on the kernel without c6294dd20, and on that one alone, in a second guest, 20,000 opens each of seven paths left no more of the kernel's heap in use than before them.

`added` passed on the trial and on the committed system; its three forced faults, the 19 power cuts, and `try` and `untry` with these values did not run, nor `run.sh` on the LENOVO.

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
