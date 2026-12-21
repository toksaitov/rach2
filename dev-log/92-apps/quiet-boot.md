# The quiet boot in QEMU

[Issue #6724](https://github.com/toksaitov/rach2/issues/6724) carries the owner's order of 21 December: boot the Lenovo's system quietly, with the progress bar alone until the login window, and the log only when a boot word or a menu entry asks for it. The agreed plan put the policy in the kernel, where it covers every writer to the screen: the kernel's warnings, nix-init, NixOS stage 2, systemd's status lines and console-getty. [console(4)](../../man/man4/console.4), under Quiet boot, says what the kernel does; this note records the boots that showed it.

On 481123072, every case behaved as planned. An ordinary boot through the real GRUB menu showed the menu, then the bar alone, moving, from 4.5 s to 12.5 s, then the login window at 14.5 s; the warning the kernel logs on this machine stayed off the screen and is in `dmesg` and the journal. `rach2.loglevel=6`, typed in GRUB's editor, showed the log from the first record to the login window. The console entry looked as before. Esc, a bad generation, a login window that never starts and a panic each brought the log or the panic's report to the screen.

## How it ran

* The testing host, 32 processors, WSL 2's kernel 6.18.58.1, QEMU 10.2.1 under KVM, a load average of 33 to 36 from other loops' work, on 2026-12-21 from 22:20 to 22:50 UTC+6.
* The kernel: x86-64 `rach2` of 481123072 on `task/6724`. The disk: `tests/fixtures/user-test/disk.py` with the base system, `nix-build nix/system -A toplevel` with no modules, `34nxhii0...-nixos-system-rach2-27.05pre-git`, installed and committed on the data partition as `nix/Readme.md` tells, and the kernel written to both slots of the boot partition with `mcopy -o`, padded to the slot's 16 MiB. The Lenovo's own system was not used: `disk.py` signs in as `test`, which `nix/system/owner.nix` removes, and the change is in the kernel alone, which boots either system the same way.
* [quiet-boot/boot.sh](quiet-boot/boot.sh) starts the disk with `tests/system/installed-desktop/run.sh`, through its own GRUB, at 1366 by 768 on virtio-vga, and works GRUB's menu and editor by QMP keys, one key every 0.3 s, since the editor dropped keys and repeated one when they came at once. [quiet-boot/sample.py](quiet-boot/sample.py) took the screen every half second beside it and judged each picture: blank, the bar alone, text, or a picture. Times below are from QEMU's start; kernel times are the records' own.

## Results

| Case | How | What the screen showed | What ended the quiet boot |
| --- | --- | --- | --- |
| Ordinary | The menu's first entry by its countdown | The menu, then the bar alone from 4.5 to 12.5 s, blank at 14.0 s as the compositor took the display, the login window at 14.5 s ([1](quiet-boot/1-menu.png), [2](quiet-boot/2-bar.png), [3](quiet-boot/3-login-window.png)) | `a DRM master took the screen, at step 503 of 1000`, at 8.10 s |
| Esc | Esc at 9 s, during the bar | The warning, nix-init's line and stage 2's at once, and the log after it ([4](quiet-boot/4-esc.png)) | `Esc, at step 110 of 1000`, at 4.62 s |
| Verbose | `e` at the menu, ` rach2.loglevel=6` at the end of the `multiboot2` line, Ctrl-X ([5](quiet-boot/5-editor.png)) | The log from the first record to the login window at 43 s, no frame of the bar alone ([6](quiet-boot/6-verbose.png)) | none: no quiet boot |
| Console entry | The menu's second entry | The bar until init, then systemd's lines and `rach2 login:`, as before ([7](quiet-boot/7-console.png)) | none: no quiet boot |
| No login window | `systemd.mask=desktop-greeter.service` added in the editor | The bar alone from 23 to 40 s, then the log, with `[FAILED] Failed to start Login window or automatic login at boot` and `rach2 login:` ([8](quiet-boot/8-no-login-window.png)) | `no output or work for 5 seconds, at step 518 of 1000`, at 17.30 s |
| Bad generation | `rach2.generation=bogus` added in the editor | The bar alone from 18 to 24.5 s, then the warning and `nix-init: bad record: ...; restarting` from 25 s ([9](quiet-boot/9-bad-generation.png)); the restart came 3.9 s later and GRUB took the fallback, as nix-init(8) says | `no output or work for 5 seconds, at step 103 of 1000`, at 7.10 s, 5 s after nix-init's line |
| Panic | `rach2.stackoverrun=fork` added in the editor | The panic's picture and report ([10](quiet-boot/10-panic.png)) | the panic, at 0.04 s, before the bar was drawn |

The kernel logs `pci: msi: 0:4.0 has no msi capability` at the warning level on this machine, which drew a brown line above the bar before. On the ordinary boot it stayed off the screen; `dmesg` had it at 0.56 s and the journal had it, with the quiet boot's end, read over SSH once the machine was up.

The bar counted 497 to 518 steps up to the login window in these boots, about half of its 1000. The Lenovo's system starts many more services, so its count is to be read from its own boot before the figure changes.

At 6d32c418e, the task merged with the milestone's 16 newer commits, the ordinary boot ran four times more, from 22:47 to 22:57 UTC+6. Each quiet boot ended at the compositor, at kernel times of 56.6, 9.3, 17.0 and 6.6 s and steps 491 to 514. In the first, the machine stood still 43 s after the login window's service started, with nothing on the console and the bar on the screen; in the third, the login window came 28 s after the handover. A sampler of QEMU's own processor time on the host, in the third and fourth, found 2 to 4 processors in the host's kernel on QEMU's behalf for 18 s and then all four of the guest's busy for 12 s in the third, and nothing of the kind in the fourth. The host then ran a suite of the testing account, seven guests and more, at a load of 30 to 36 on its 32 processors. From 23:00 to 23:10, at a load of 16 to 27, three boots each of 481123072's kernel and of 6d32c418e's, in turns, handed over at 6.7 to 11.6 s and at 6.9 to 10.4 s, at steps 491 to 519: the merged commits did not slow the boot, and what held the first and third is not traced further.

## The stall rule

The first version ended a quiet boot after 10 s with no record and no byte to the console. In QEMU, systemd wrote nothing for 6.5 s after `starting systemd...`, from 2.4 s to its first line at 8.96 s, while it loaded; the Lenovo's larger system can take longer, and a rule close to that gap would show the log in the middle of an ordinary boot. The kernel now also counts the processors' time: a second in which they were busy for 100 ms or more, `sched_busy_ticks`, is work, and 5 s with no output and no work end the quiet boot. A login window that never starts, a boot that hangs and nix-init's 10 s pause before its restart all leave the processors idle, and the rows above show the rule ending the first and the last at 5 s. The same version took out a 5 s hold of the screen in `reboot(2)`, which the stall rule makes unneeded for nix-init and which cost every restart of a machine the suites drive over its serial console 5 s.

## Seen beside it

* console-getty's start leaves `e=service` on the console's screen before the welcome line, on the console entry as on the others: the tail of systemd's OSC 3008 sequence, which the console's escape parser does not take whole. It was so before this change.

## On the Lenovo

[quiet-boot/trial.sh](quiet-boot/trial.sh) staged, booted, judged and restored two trial boots on 2026-12-22 from 00:18 to 00:26 UTC+6, with the manager's go of 23:13. The kernel was x86-64 `rach2` of task/6724 merged with the milestone at 64615a078, SHA-256 `b3abd3e2...`, booted once in QEMU through the user test's installed disk before, where its quiet boot ended at the compositor at step 496. Each boot used the release's own line, with the installed root image and `rach2.desktop=xfce`, through a menu block that `candidate.sh` staged.

* Ordinary: `console: quiet boot: ended: a DRM master took the screen, at step 571 of 1000`, at 11.27 s, once in `dmesg` and once in the journal. The login window ran on seat0. The machine answered SSH some 30 s after the reboot was asked for.
* `rach2.loglevel=6`: no quiet boot, in `dmesg` or the journal, and the login window ran.

The kernel logged no warning or error of its own on either boot. Three lines of user space came to the log at the warning level, which the quiet boot held off the screen and `dmesg -l warn,err` and the journal kept: nix-init's `booting system configuration ...`, systemd's `Failed to find module 'autofs4'` and systemd-getty-generator's `Failed to get active kernel consoles, ignoring`.

The Lenovo's system took 571 steps to the login window, against QEMU's 491 to 519, so QUIET_STEPS stays 1000. After the trials the release's kernel `63649415...` was booted as the candidate, committed and copied to the fallback, both slots were read back, and `/data/trial/6724` was removed.
