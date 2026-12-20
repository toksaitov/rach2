# The Lenovo's fresh install at the milestone head

Task 6662 prepared, at the milestone's head, task 6632's fresh install of the Lenovo, which runs once task 6628's cases have passed and the manager has said go. The step itself is one comment on task 6632's issue. The layout is in [lenovo-swap.md](lenovo-swap.md), and the record of the first rehearsal, run 13, joins it there when task 6632 merges.

## The build

On 20 December at 9a4e3922d, on the testing host, the release's build command of `tools/flow/release.sh` ran in a worktree: `ARCH=x86_64 make machine GNU_AGENTS=all GNU_APPS=all` with the host's Doom WAD, the check of the root's `/demo/doom1.wad`, `make native-assets`, `make nix-release` of `nix/system/lenovo.nix` and `nix/system/owner.nix` with the checks of `tests/system/installed-desktop/release.nix`, and the root's archive by `gzip -1`. The step store and the host's Nix store had every GNU step and the system, so `make machine` took 304 s and the rest 209 s.

The demo key stood in `krffs/machine_authorized_keys` and `krffs/recovery_authorized_keys` for the owner's, which this account cannot read, and the GNU root holds this clone's own demo and test keys, as every clone's does. So the recovery image, the GNU root and its archive, and the system's files differ from a release's build of the same commit in those keys' bytes; the kernels and bootctl do not.

| File | Bytes | SHA-256 |
|---|---|---|
| `rach2/kernel` | 4851632 | `1dace2c65539569fa69e2ede4f48abd36a6498bdade26808ac7e6416b2801910` |
| `rach2-recovery/kernel` | 4851632 | `7e1cb2cda37e7705734f32cf36a9785e5222234810dbb8b07ebf838057b22980` |
| `utils/sbin/bootctl` | | `e1ce9252f1b472ccd9b39f228aa2a47ee28e19d0c16bf48c391b23fe0cefe90d` |
| `images/rach2-recovery-with-key.krffs` | 11534336 | `f24ba032d0c645ed9688990e773c0d90d00822761eea436f8c3a6a2da16dca15` |
| `images/os-real-gnu.ext2` | 17179869184 | `2a690d5413404b8c6258b92f72f3990279d28be6fa0049a7e59f13016c49aab4` |
| `images/os-real-gnu.ext2.gz` | 6619018870 | `7f5557e6f6a8dfd6642ce4a05df7165ac806bbca206464d16f02b7e3bdcb005f` |
| `images/nixos-root.ext2.gz` | 18767640 | `2ee9f17093f91197a6dc67d4d7d19b4c0fb4a0a939f2263854eb0a48a61756d2` |
| `tests/native/prepared.tar.gz` | | `5db57467ce905719bbe83faa6167b0fc038a15074f1c140fd977b7532d45f9d1` |

The system is `/nix/store/hv6xg56881kd9pqp7pzz8mx0i08h6h1h-nixos-system-rach2-27.05pre-git`.

## The archive

Recovery's transfer puts the archive in its `/tmp`, a tmpfs of half the machine's frames ([tmpfs.Readme.md](../../rach2/sys/fs/tmpfs.Readme.md)), and `tools/flow/release.sh` needs the archive and 256 MiB free there before it sends it. The archive is 6619018870 bytes, 6.16 GiB, so the transfer needs 6726029 KiB, 56 KiB more than run 13's. Linux gives the Lenovo 16272964 kB ([memaccept-debian.md](memaccept-debian.md)), half of which is about 7.76 GiB. The archive is 1.3 GiB under the 7.5 GiB that the manager set as the limit.

## The rehearsal

[`lenovo-swap/datacheck.py`](lenovo-swap/datacheck.py) runs task 6632's `install.py`, of e92aadc47 on that task's branch, as it is, and adds between its round 0 and round 1 what the Lenovo's step 6 does: it reads that no trial and no recovery check is armed, boots recovery once with `rach2-bootctl trial recovery`, finds the disk by its serial, reads entry 6 at its sectors with nothing holding the disk, runs `e2fsck -fn` on entry 6, and boots back to the same generation with no trial armed.

It ran once on 20 December, from 14:07 to 14:51 (UTC+6), at 9a4e3922d with the script added. Its release installed the kernel, recovery kernel and image, and the GNU root of the build above, by their digests.

* Round 0 passed: the system before the memory list, joined to the test tailnet, with the owner's home of 3001 files and installcheck's list.
* The check from recovery passed. `e2fsck -fn` of entry 6 read 262738 of 2242560 inodes and 2842946 of 35850496 blocks and ended with status 0 in 23 s. The machine ran the same generation again, with no trial armed, 51 s after the first reboot.
* Round 1 passed: the release's whole install, from recovery to the GNU root's commit and record, then the system with `nix/memory`, its trial, native cases, workloads and commit. `rach2-install --update` took 7 minutes. All 19 of installcheck's checks passed after the install and again after a reboot, both tables kept entries 1 to 7 as the Lenovo's, swap was on all of entry 7 at priority 10, oomd and earlyoom were off, logind and the bus at -500, and no unit failed. 15 GiB of random bytes sent 2391787 pages to swap, where run 13 sent 680374, and the reboot after them kept the swap label and entry 5's bytes.
* Round 2 did not finish. `install.py` cut the machine during its recovery step, when the testing host's disk fell to 103 GiB free, under its floor of 116; it had 145 GiB free at the start. With 144 GiB free afterwards a second run would cross the floor again, and the manager had limited the rehearsal's scratch to about 24 GiB (task 6632), so it did not run again. Run 13 showed round 2 at the base.
* So the offline `e2fsck -fn` of entries 3 and 6, run 13's last check, did not run at the head. The Lenovo's step 11 runs it after the install, from recovery.

An earlier start stopped in round 0 at the release's step `system`, since this worktree had not built `build/tools/dev/native-deploy` and `native-hostpeer`, which the rehearsal's repository copies from the tree; `make` of the two mended it. The native cases' preparation also refuses a tree with an untracked file, so nothing may be added to the tree while the rehearsal builds.

## What the step changed

The step of task 6632's comment of 20 December, 06:20, changed in these ways:

* Step 2 reads entry 7 with `blkid` and no longer asks for swap on. The installed release, af6bf17e5, predates `nix/memory`, so it has no `/dev/disk/by-label/swap` and no swap area on (task 6590); the install brings both, and steps 10 and 11 check them.
* Step 2 also reads that no trial and no recovery check is armed, as the release's preflight asks.
* The copy of the owner's files goes to `/Volumes/storage` on MAC, measured with 20 GiB to spare, as the manager asked at 06:21.
* Before the lock, the archive is measured again only when the release's commit changes the GNU root's inputs.
* Step 6 boots recovery once and runs `e2fsck -fn` on entry 6, after the identity and the table are read and before the release's first write, as the manager asked at 10:06 and 10:11. A status other than 0 leaves the machine in recovery for the owner's decision.
* Step 11, the second boot, goes through recovery and runs `e2fsck -fn` on entries 3 and 6 before the system starts again, in place of the rehearsal's check of them at the head.
* installcheck runs from a worktree of the milestone's head, which master lacks, with the key of master's `tools/flow/machine_key.sh`.
