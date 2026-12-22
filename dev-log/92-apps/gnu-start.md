# One start of the LENOVO's GNU root, and the way back

[Issue #6799](https://github.com/toksaitov/rach2/issues/6799) asked for two scripts for the whole native run of the release. The run needs the GNU root of partition 3 with the milestone's kernel in the candidate slot for some five and a half hours, while any restart that nobody planned must bring back the installed kernel with the old system. [armgnu.sh](gnu-start/armgnu.sh) arms the one start and [backgnu.sh](gnu-start/backgnu.sh) arms the return. [prove.py](gnu-start/prove.py) walked both through GRUB in QEMU on 2026-12-22, and every start took the kernel, the root and the record it should. Nothing was run on the LENOVO for this task.

## The two scripts

Each runs as root with the script on its stdin, restarts nothing, and ends with 1 and the reason before its first write when somebody is signed in, a digest differs, or the machine is not in the state it expects.

```
sh -s /data/trial/6628/7a4924ffd.kernel 7a4924ffd4ce78346ed38cc39da8d4ee3f482a32d4e80554561eb396ab32ff6d 63649415b5b3 NEW OLD < armgnu.sh
sh -s KERNEL SHA256 63649415b5b3 < backgnu.sh
```

NEW and OLD are the store paths of `hvzy0x0d` and `fj2cpdsn`. armgnu.sh wants them as the running and the fallback record, so the new system must have passed its checks first. It takes the boot line from `/proc/cmdline`, so the words of ramoops, netconsole and i915 are the machine's own, and it refuses a line that lacks one of them. The output shows that line, whose netconsole word has the machine's addresses: it is not for GitHub.

The menu slot, `boot.cfg`, gets two blocks that GRUB runs before its own menu:

* With `next_entry=candidate`: `/boot/kernel` on partition 3, without `rach2_candidate` and without the image. backgnu.sh's menu has the root image's own record here, the new system.
* With no `next_entry` and `rach2_generation=fallback`: `/boot/fallback` with the root image, through `rach2_candidate`, which empties `rach2_generation`, so that this happens once. The line has `rach2.slot=fallback`, which is the slot the kernel came from. rach2-generation(8) then records nothing, and the records stay as they were.

The writes go in this order: the menu, the fallback's record, then `bootctl kernel`, which sets `saved_entry=fallback`, writes the candidate slot and arms the start last. A reset after the first starts the new system with the kernel that the candidate slot held until then, and one after the second the old system with the installed kernel.

## GRUB's block at each start

`rach2_rootimage` names the image throughout and is left out here. GRUB changes the block at a start, before it loads the kernel, so a row of a start holds what the system that came up reads. The rows are QEMU's; before armgnu.sh the LENOVO can also have an empty `next_entry` from an earlier trial.

| When | `saved_entry` | `next_entry` | `rach2_generation` | `rach2_record` | `recordfail` |
|---|---|---|---|---|---|
| Before armgnu.sh | `candidate` | absent | absent | absent | absent |
| After armgnu.sh | `fallback` | `candidate` | `fallback` | `fallback` | absent |
| On the GNU root | `fallback` | empty | `fallback` | `fallback` | absent |
| After an unplanned restart, on the old system | `fallback` | empty | empty | `fallback` | `generation` |
| After a second one, on partition 3 with the installed kernel | `fallback` | empty | empty | `fallback` | `generation` |
| After backgnu.sh, on the GNU root | `fallback` | `candidate` | `fallback` | `fallback` | absent |
| On the new system, before and after its checks | `fallback` | empty | `fallback` | `fallback` | absent |
| After any restart of it, on the old system | `fallback` | empty | empty | `fallback` | `generation` |
| Committed, the menu emptied, restarted | `candidate` | empty | absent | absent | absent |

native-deploy wants `next_entry` empty or absent and the candidate slot's bytes to be the kernel's, and both hold on the GNU root.

## The other ways it can go

* A candidate kernel that does not load gives way to the old system in the same start, since the first block has emptied `next_entry` when GRUB comes to the second.
* After an unplanned restart, armgnu.sh runs on the old system as on the new one and arms the GNU root again.
* The second unplanned restart takes the menu's own default, partition 3 with the installed kernel, the pair that the last release installed.
* A reset can leave a volume with something for e2fsck, and the GNU root's init then arms recovery's check for the next restart (`rach2_fsck=armed-1`). The two blocks go before it, so it waits until they are used up.
* To keep the new system after backgnu.sh's start, once its checks have passed: `rach2-bootctl commit`, `rach2-bootctl generation none`, and `rach2-bootctl config` of a file with one comment line, in this order.

## How it was proved

prove.py uses the machine of `nix/boot/check.py`: the installer's test disk, whose GRUB, menu and slots are those that an install writes, with a small metal root on partition 3 in place of the GNU root, and a data partition with a root image and made-up systems in place of `fj2cpdsn` and `hvzy0x0d`. The trial kernel is the milestone's, 7a4924ffd4ce. The installed kernel is this branch's with another digit in its version, and the kernel given to backgnu.sh the milestone's with a third, so `uname -v` tells which one runs. Partition 3 has the `bootctl` of 1687f4b54, the release on the LENOVO's partition 3, which is older than the branch's.

```
python3 -I dev-log/92-apps/gnu-start/prove.py KERNEL BOOTCTL
```

The last run, at 13:31 (UTC+6), took 71 s and passed; [gnu-start/starts.txt](gnu-start/starts.txt) is its output, with `/proc/cmdline`, `bootctl status`, GRUB's block and the records at each start. armgnu.sh refused a login, a wrong digest and another kernel in the fallback slot, and left the block as it was; backgnu.sh refused a login and a wrong digest. The restarts were a reset by QEMU's monitor while partition 3 was being written, a power cut of the new system, and resets between the writes of both scripts.

Earlier runs failed by the proof's own faults: a file put in `/run`, which the metal root lacks, a line of the kernel's log amid a line that was compared, and a made-up `who` that BusyBox's shell passed over for its own.

What QEMU did not show: the real systems and the real GNU root, their network, and the LENOVO's own menu and boot line. The old system passed its checks on the LENOVO at 12:20 (UTC+6) on the same day, as #6796 records, with `rach2.slot=candidate` in its line. With `fallback` there, `rach2-generation healthy` records nothing and ends with 0, and nothing else under `nix/` that the installed system runs reads the word.
