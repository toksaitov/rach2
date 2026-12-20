# The NCQ driver's trial on the LENOVO

Task 6703 prepares the trial of task 6663's queued AHCI commands on the LENOVO, for the manager to run in the window of the owner's next update, which installs the milestone head and boots it with `rach2.noncq`. The trial boots the same kernel once without that word, checks that the driver queues commands and that what it writes reads back whole, and returns to the committed system, whose volumes recovery then checks with `e2fsck -fn`. The step is [`ncq-trial/step.sh`](ncq-trial/step.sh), run on MAC from a worktree of the milestone head; it sends [`ncq-trial/machine.sh`](ncq-trial/machine.sh) and [`ncq-trial/ncqcheck.py`](ncq-trial/ncqcheck.py) to the machine on ssh's standard input. [`ncq-trial/qemu.sh`](ncq-trial/qemu.sh) gives the stand-in on which the whole step was proved.

## The trial boot and its way back

* `arm` stages, in the boot partition's menu slot (`rach2-bootctl config`), a block that runs only when `next_entry` is `candidate`. It empties `next_entry`, saves it, and boots `/boot/kernel` with the committed boot's `/proc/cmdline` less `rach2.noncq`, the one-boot `rach2.generation=` word and GRUB's path, and with a `netconsole=` word to MAC. Then `rach2-bootctl trial candidate` arms one boot of it. The kernel and the root image are those of the committed boot.
* The block sets no `recordfail`, and `next_entry` is empty once it has run, so every boot after the trial takes the saved default, the committed candidate with `rach2.noncq`: the step's own `reboot rach2.noncq`; a panic's reset, 30 s after the panic; a reset or power cycle by hand; and the reboot that `rach2-health` makes of a boot that failed its checks while nobody is signed in.
* A hang with no panic waits for a power cycle. The TCO watchdog is not armed, since its expiry leaves this LENOVO off, not reset (78-23).
* The block stays in the slot until `back` takes it out, and a later `rach2-bootctl trial candidate` would boot it again. So `back` runs before anything else arms a trial, and `show` refuses a slot that already boots something.
* Recovery boots its own kernel, `/boot/recovery`, from a menu line that takes none of the release's words: `tools/flow/bootwords.sh` gives them to the root's candidate and fallback lines alone. Recovery at the milestone head therefore queues commands whatever the root's lines say. That covers the update itself, whose installer writes the kernel and the GNU root from recovery, and this step's `e2fsck -fn`, which writes nothing. The stand-in's recovery boots logged `ahci: port 0: NCQ, 8 commands at once`.

## The checks

ahcisafe's four cases (`tests/system/ahcisafe`) cannot run on a live machine: they abort and stall commands through QEMU's blkdebug, reset the guest with QMP's `system_reset` and kill QEMU. `ncqcheck.py` keeps what of them a live machine can run, and adds the soak:

* `write` runs ahcisafe's load: 8 writers, 256 blocks of 512 bytes each, 4000 writes a writer, each block stamped with its writer, block, slot and write number and a CRC-32. The even writers write through the buffer cache and `fdatasync` every 8 writes; the odd ones write with `O_DIRECT` and read each block back at once. Every writer must end whole, with no error.
* `verify` reads every block of every writer twice with `O_DIRECT` and judges each against the last write to it, by ahcisafe's rules. Rach2 has no `drop_caches`; an `O_DIRECT` read on ext2 drops the clean copies it read through, so the second pass reads the medium.
* `soak` writes 4 GiB in 4 files of 1 GiB, one process each, every 512-byte sector stamped with the run, the process and its own index, `fdatasync`s them, and reads them back twice with `O_DIRECT`, the second pass checking every byte. In each MiB that differs it names the first bad sector and what it holds. The files are removed on every exit path, a signal's among them. It needs its size and 4 GiB more free on `/data`.
* All three work under `/data/trial/6703` and nowhere else. `write` and `soak` stop with status 3 within 5 s of the owner signing in; `verify` takes a second or two, and the step looks for the owner before it.
* `ncq`, `safe` and `soak` then read `/proc/disk`'s counters, and fail on any line of the kernel's log that tells of a fault of the disk: a failed or refused command, a link slowed, an overdue or quarantined request, a stalled device or request pool, a dropped or late completion, a lockup or a hung task.

## The step

Everything runs on MAC, since recovery answers only on MAC's network. The update's notice names the trial too: four more reboots after the update's, the boot text on the panel, no sound. The step's defaults are MAC's: the LENOVO at its address on MAC's network, root's key `~/.ssh/rach2-machine` as `tools/flow/machine_key.sh` gives it, the data partition entry 6 and the GNU root entry 3. Each command but the listener runs in the foreground. Every verb that reaches the machine first ends with status 3 when a session of the owner's is open; then stop, keep the lock and tell the chat.

In the main checkout, with the update committed and its own netconsole listener ended:

```
sh tools/flow/lenovo_lock.sh read       # the update's; else: sh tools/flow/lenovo_lock.sh take '#6703'
nc -lu 6666 > build/runs/netconsole-6703-$(date +%Y%m%dT%H%M).log    # in the background, with the tool's notice
git fetch -q origin && git worktree add build/worktrees/6703-step origin/milestone/92-apps-rdpfix
cd build/worktrees/6703-step
T() { sh dev-log/92-apps/ncq-trial/step.sh "$@"; echo "step.sh $*: status $?"; }
```

Then, each after the one before has ended with status 0:

| Command | What it must show | QEMU | LENOVO, estimated |
|---|---|---|---|
| `T show` | the lock's holder; the release and the line, with `rach2.noncq` and `rach2.slot=candidate`; `saved_entry: candidate`, `next_entry` empty or absent, `booted: candidate`, `recordfail: absent`; both slots with one SHA-256; `ahci: port 0: NCQ not used: rach2.noncq`; `/data` on `/dev/disk0p6` with 8 GiB free; the identity and entries 6 and 3; the menu slot with no `multiboot`; the running generation; `step: the committed system is as the update left it` | 5 s | 10 s |
| `T arm` | `bootctl: armed: the next boot tries candidate once`, the trial's line without `rach2.noncq`, `next_entry: candidate`, `saved_entry: candidate` | 1 s | 5 s |
| `T reboot` | `answered at`, then `the boot ended` after systemd's state and its failed units, `the backlight is at 1`, `the volume is at 1` | 31 s | 1 to 2 min |
| `T ncq` | `ahci: port 0: NCQ, D commands at once`, D at most 8 (`AHCI_TAGS`); `disk-queued` above 0, `disk-queued-errors 0`, `disk-quarantines 0`; `no fault of the disk in the kernel's log`; `step: the trial queues commands` | 1 s | 5 s |
| `T safe` | 8 lines `writer W acked 4000 tried 4000 err 0`; `verified 2048 blocks twice, each the last write to it`; `disk-queued-errors 0`, `disk-quarantines 0`; no fault | 31 s | under 1 min |
| `T soak` | the write and both reads with their MiB/s; `soak passed`; `soak files removed`; the counters; no fault | 197 s | 2 to 5 min |
| `T back` | the menu slot as `show` read it; `step: the menu is as it was; the next boot takes the committed system` | 1 s | 5 s |
| `T reboot rach2.noncq` | as `reboot`, on a line with `rach2.noncq` | 32 s | 1 to 2 min |
| `T after` | the boot passed its checks; `NCQ not used: rach2.noncq`; `verified 2048 blocks twice`; no fault | 1 s | up to 3 min |
| `T fsck` | `recovery answered`; one disk with the update's serial, `free`, entries 6 and 3 where they were, nothing mounted; `e2fsck -fn` of entries 6 and 3, each `status 0`; `back on the committed system` | 81 s | 3 to 5 min |
| `T final` | both slots as `show` read them; the committed system with nothing armed; `NCQ not used`; the menu and the generation as before; `/data/trial/6703` removed, and `/data/trial` when the step made it; `step: the step is over` | 5 s | 10 s |

Then stop the listener, `sh ../../../tools/flow/lenovo_lock.sh free '#6703'` when the step took the lock, `cd ../../.. && git worktree remove build/worktrees/6703-step`, and post on #6663 the output of `ncq`, `safe`, `soak` and `fsck` and the times. The machine is away from the owner from `T reboot` to the end of `T final`: 6 min 20 s in QEMU, and 8 to 19 minutes on the LENOVO by the estimates above.

The LENOVO's figures are estimates. Its trial kernels answered ssh 32 to 40 s after their reboots (rtl8168-poll.md, mouse-hub.md); the installed system's units take longer to start. It filled swap at about 58 MB/s one command at a time (ncq.md), and a soak write at that rate takes 74 s; a read at the stand-in's rate takes about 100 s a pass. Its entry 6 holds 831,170 files and entry 3 187,846 (task 6632's `e2fsck -fn`), where the stand-in's check of entry 6 with 262,738 files took 23 s (lenovo-install.md).

When a check fails:

* `T reboot` with no answer in 10 minutes: the trial hung. Keep the lock and tell the chat, who pushes it to the owner: the machine waits for a power cycle, which starts the committed system. Then `T back`, `T after`, `T fsck` and `T final`, and the netconsole log goes on #6663.
* `T ncq` says the line has `rach2.noncq`: the trial panicked or failed its checks and the machine came back by itself. The panic is in the netconsole log and in `/sys/fs/pstore`; then `T back`, `T after`, `T fsck`, `T final`.
* `T ncq`, `T safe` or `T soak` fails on the trial boot: keep its output, then `T back`, `T reboot rach2.noncq`, `T after`, `T fsck` and `T final`. A sector or block that read back wrong is a data-safety fault of the driver, which holds the release.
* `T after` fails `verify`: what the trial wrote does not read back on the committed system. Leave `/data/trial/6703` as the evidence, run `T fsck`, and tell the chat.
* `T fsck` with a status other than 0 leaves the machine in recovery, which writes nothing, with the output in `build/tmp/6703-step/e2fsck-TIME`: keep the lock and tell the chat; a repair of the owner's `/data` is the owner's decision.
* `T clean` removes `/data/trial/6703` from any boot of the installed system, should a step stop before `final`.

## The proof in QEMU

`qemu.sh` stands in for the LENOVO with the user test's installed machine, `tests/fixtures/user-test/disk.py`: GRUB on a GPT disk with the boot partition, recovery, a GNU root on entry 3, a BIOS boot entry and NixOS's root image on a 17.5 GiB data partition, entry 5, committed through `rach2-generation`. `tests/system/installed-desktop/run.sh` boots it under KVM with 8 GiB, its disk on QEMU's AHCI and an overlay over the image, through its own GRUB, so that a reboot or a reset goes back to GRUB's menu. `qemu.sh noncq` gives the root's lines `rach2.noncq` from recovery with `tools/flow/bootwords.sh`, as the update does. The driver then took `ahci: port 0: NCQ, 8 commands at once` without the word and `NCQ not used: rach2.noncq` with it.

On 21 December from 04:09 (UTC+6), the step's scripts as committed here, but for a later comment for shellcheck in `qemu.sh`, ran on the kernel built at the milestone's 5307583df, SHA-256 035374b24fe2, in both slots, with the guest's address, port and key, `DATA=5` and a holder file in place of the lock's. The stand-in has no `/etc/rach2/release`, which a release writes, and no seat, so its login window failed and systemd called each boot `degraded`.

* **The failure on purpose.** `T arm rach2.stackoverrun=boot` armed a trial whose kernel overruns its stack before its first program. The console showed `panic: stopped: double fault: a kernel stack ran out` and `panic: rebooting in 30 seconds..`, then GRUB's menu at its default, the committed candidate, and `ahci: port 0: NCQ not used: rach2.noncq`. `T reboot rach2.noncq` found the committed system 46 s after its reboot. `T back` put the menu back and `T show` passed again.
* **The whole step**, from `T arm` at 04:11:51 to the end of `T final` at 04:18:12:
  * `T reboot`: the trial answered 30 s after its reboot.
  * `T ncq`: `ahci: port 0: NCQ, 8 commands at once`, `next_entry: empty (a trial was consumed)`, 8,099 commands queued by then, at most 4 at once.
  * `T safe`: 32,000 writes in 29.5 s, every one acked, in 68,233 commands, 48,143 of them queued and 33,775 sent while others were in flight, at most 8 at once, with 20,090 flushes; every block read back twice.
  * `T soak`: 4096 MiB written and `fdatasync`'d in 16.4 s, 249 MiB/s; read in 89.3 and 88.1 s, 46 and 47 MiB/s, the second pass checked byte for byte; 1,506,761 commands queued, 1,110,592 of them beside others, at most 8; passed, and its files removed.
  * `T after`: the committed system, 32 s after the reboot, took `NCQ not used: rach2.noncq` and read every block back twice, queueing nothing.
  * `T fsck`: recovery answered 30 s after its reboot, with `identity 0 512 fixed free QM00005`. `e2fsck -fn` of entry 5, `Rach2_data: 239848/1146880 files (0.1% non-contiguous), 1845724/4587520 blocks`, and of entry 3, `rach2: 2199/2736 files`, each `status 0`, 51 s after the reboot; the committed system again 81 s after it.
  * `T final`: both slots held 035374b24fe2, nothing armed, the menu and the generation as before, and `/data/trial` removed.
  * No check found a queued command that failed, a quarantined request or a fault line in the kernel's log.
