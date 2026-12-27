# nix-init: the first program of a NixOS root

nix-init is process 1 of a NixOS system on Rach2. The system's root is a small ext2 image on the data partition, which the kernel boots with `rach2.rootimage=SPEC:/PATH` and under which it leaves the partition mounted at `/data` ([disk(7)](../../man/man7/disk.7)). nix-init is that image's `/sbin/init`. It reads the record that names the generation to start, makes a root in memory when that generation asks for one, makes the early mounts a NixOS generation expects, binds the store and the homes from the data partition, and executes the generation's `init` in its own place, so that NixOS's stage 2 runs as process 1. When the image, the record, the store or the generation is missing or damaged, it says so in one line on the console and restarts the machine. It never starts a shell. [nix-init(8)](../../man/man8/nix-init.8) is its page.

## Use

The data partition holds the store under `nix/`, with `nix/store` and `nix/var` in it, and the homes under `home/`. The root image holds nix-init as `/sbin/init`, the record as `/etc/rach2/generation`, and a `/data` directory for the kernel to mount the partition on. Run as process 1, nix-init does these steps in order, and any of them that fails ends in a restart:

* It checks that the root is mounted writable, since the kernel mounts an image read-only when its check at the mount met a fault.
* It reads and checks the record ([The records](#the-records)) that the boot line's `rach2.generation=` names, or the image's own without that word.
* It checks that `/data/nix/store` is a directory, and binds `/data/nix` on `/nix`.
* It checks the generation: a directory, reached through `/nix`, whose `init` is an executable regular file and which has no `prepare-root`.
* It makes the root in memory, when the generation has the file `rach2-root` ([The root in memory](#the-root-in-memory)).
* It mounts a tmpfs on `/run` with `nosuid`, `nodev`, `strictatime` and `mode=755,size=25%`, and another on `/run/keys` with `nosuid`, `nodev` and `mode=750`, making each mount point that is missing.
* It binds `/data/home` on `/home`.
* It removes `/dev/log`, the kernel's link to where BusyBox's `syslogd` listens, since systemd keeps a link it finds there and its journal listens elsewhere. A failure is the line `nix-init: /dev/log stays: ERROR` and no more.
* It says `nix-init: starting PATH/init` and executes `PATH/init`, with that path as its first argument, its own further arguments after it, and the environment the kernel gave it.

Run as any other process, nix-init changes nothing, says `nix-init: not process 1; it is the first program of a NixOS root` and exits with status 2.

## Interfaces

### The records

`/etc/rach2/generation`, on the root image, names the generation to start. `generation.candidate` and `generation.fallback` beside it name the two that a boot line may ask for with `rach2.generation=candidate` or `rach2.generation=fallback`; [rach2-generation(8)](../../man/man8/rach2-generation.8) writes all three. A record:

* is exactly one line, the generation's store path and a newline, with no other byte: no space, no carriage return and no second line.
* has a store path of the form `/nix/store/HASH-NAME`. HASH is 32 characters of Nix's base-32 alphabet, `0123456789abcdfghijklmnpqrsvwxyz`. NAME is 1 to 211 letters, digits and `+-._?=` that does not begin with a dot, as Nix allows a store path's name. So the file has at most 256 bytes.
* names a generation's top level, the path a link of the system profile names: `readlink /nix/var/nix/profiles/system-N-link` prints it.

Whatever writes the record:

* names a generation built with `boot.initrd.enable = false`, since this boot runs no initrd. Built with an initrd, a generation's `init` is systemd itself and its stage 2 is `prepare-root`, which the initrd runs (`nixos/modules/system/activation/top-level.nix`), and nix-init refuses it;
* writes the line to a new file in `/etc/rach2`, flushes it, renames it over the record and flushes the directory, so that a power cut leaves either the old record or the new one. A record cut short lacks its newline, and nix-init refuses it;
* keeps the generation from Nix's garbage collector for as long as the record names it, as a link of the system profile does. The record is not a root of the collector.

### The root in memory

A generation whose top level has the file `rach2-root` gets a root that is built again at every boot, which the module [nix/immutable](../../nix/immutable/default.nix) asks for. The file has less than 8192 bytes. Its first line is `size=N`, a number and `K`, `M`, `G` or `%`, the most memory the root may take. Each other line is `dir PATH` or `file PATH`, a path kept on the image: absolute, shorter than 256 bytes, with no empty, `.` or `..` part. nix-init judges every line before it mounts anything.

It mounts a tmpfs of that size, binds the kernel's `/proc`, `/sys` and `/dev` and the partition at `/data` into it, and makes it the root with pivot_root(2), which leaves the image at `/image`. Then it binds `/etc/rach2` and each path of the file from the same path of the image, making there what is missing. A kept file is a mount, so a program must write it in place and cannot rename another over it.

### Messages

All go to the console, on standard error. A quiet boot keeps them off the screen until it shows the console's output, five seconds after a fault's line at the latest, half of the pause before the restart ([console(4)](../../man/man4/console.4), Quiet boot).

* `nix-init: starting PATH/init` is the progress line, written just before the generation starts, and `nix-init: root in memory, size=N; the image is at /image` comes before it for a root in memory.
* `nix-init: REASON: DETAIL; restarting` is a fault. Ten seconds later nix-init restarts the machine with reboot(2). REASON and DETAIL are one of:
  * `no root`: `/: ERROR`, the image is mounted read-only.
  * `no record`: `/etc/rach2/generation: ERROR`, with the name of the record this boot takes, which cannot be opened or read; `/proc/cmdline: ERROR`; or `/proc/cmdline: not a whole line`, when the boot line has nothing before its newline or lacks it, so that the record it asks for is not known.
  * `bad record`: `/etc/rach2/generation:` and `empty`, `longer than a store path`, `no newline at its end`, `more than one line` or `not a store path`; or `rach2.generation= names neither candidate nor fallback`.
  * `no store`: `/data/nix/store: ERROR`, not there or not a directory, as when the boot did not come through `rach2.rootimage=`, or its partition has no store.
  * `cannot mount`: `TARGET: ERROR` for a tmpfs or a mount point that cannot be made, and `SOURCE on TARGET: ERROR` for a bind.
  * `no generation`: `PATH: ERROR` or `PATH/init: ERROR`, the generation or its `init` is not there, is not a directory or a regular file, or cannot be executed.
  * `bad generation`: `PATH: built for an initrd, so its init is systemd`, or `PATH/rach2-root:` and `empty, cut short or too long` or the line that is wrong.
  * `cannot start`: `PATH/init: ERROR`, execve(2) failed, as it does when the interpreter on the script's first line is not in the store.
* `nix-init: restart: ERROR` says that the kernel refused the restart. nix-init asks again after the same pause, and never exits, since process 1 may not.

## Design

Rach2's kernel starts `/sbin/init` from the root as an ELF program (`boot_init_process` in `rach2/kernel.c`). A NixOS generation built with no initrd has its stage 2 as `init`, a shell script (`nixos/modules/system/boot/stage-2-init.sh`) that makes NixOS's early mounts only when `/proc/1` is absent, as it is when a Linux kernel starts it with no stage 1. Rach2's kernel has mounted `/proc` before any program runs, so the script skips them. A program has to make those mounts and bind the store where the script will look for it, then give way to the script as the same process.

The kernel mounts `/proc`, `/sys`, `/dev`, `/dev/shm` and `/dev/pts` ([vfs.Readme.md](../../rach2/sys/fs/vfs.Readme.md)). nix-init mounts `/run` and `/run/keys`, both as tmpfs. Stage 2's activation uses `boot.specialFileSystems` to remount them with the configuration's options. The Rach2 system definition leaves `/dev` to the kernel and gives `/run/keys` the type tmpfs. systemd mounts `/run/wrappers` later through its own mount unit (`nixos/modules/security/wrappers/default.nix`).

The kernel has mounted the data partition at `/data` to read the root image through it, so `/nix` and `/home` are binds of its directories, not second mounts of the partition. Stage 2 itself remounts the store with the options the configuration gives it, read-only by default.

The root, the record and the store are checked before anything is mounted, so the commonest faults are named before anything changes. The generation is checked after the store's bind, through `/nix`, which is the way stage 2 will reach it, and before the rest, since its file decides what the root is. The store's bind is let go of and made again in the root in memory. The record names a store path, as a NixOS boot entry names its generation by `init=PATH/init`, so that one file names one generation with nothing else to resolve, and a record cut short shows by its missing newline. It lies on the root image, so that the image and the generation it starts are copied and replaced as one file.

A fault restarts the machine, as the kernel restarts one whose root image it cannot mount, so that the boot loader chooses again: the menu's entry has marked the boot as failed, and takes the image's own record after another one's boot and the fallback system after its own ([bootctl(8)](../../man/man8/bootctl.8)). The pause lets a person at the screen read the line; nothing waits for a key. No shell is offered: one there would be root's, with no password asked of whoever is at the keyboard.

## Building

`make ARCH=x86_64 nix-init` builds `build/x86_64/nix-init/nix-init`, a static program linked against the ported musl, as the programs of `utils/` are ([../Readme.md](../Readme.md)). It is built for x86-64 alone, since the generations it starts are `x86_64-linux`, and its makefile refuses another `ARCH`. No image of this tree stages it; a NixOS root image carries it as `/sbin/init`.

## Limits

* The boot menu offers no choice of generation. Three are recorded, and going back to an older one than the fallback is publishing its path.
* A root in memory holds at most its size, and a program that fills it gets ENOSPC until the next boot.
* Of the generation, only `init` and `prepare-root` are checked. A damaged store path that stage 2 needs fails later, in stage 2.
* The line goes to standard error alone, which is the console. nix-init does not write it to `/dev/kmsg`, and it does not outlast the restart.
* A generation built with `system.nixos-init.enable` and an initrd has systemd as `init` and no `prepare-root`, so nix-init starts it and its activation never runs. Only the profile `bashless.nix` turns that option on.

## Tests

`tests/run nix-init` boots, for each case of [`machine.nix-init.json`](../../tests/cases/machine.nix-init.json), a disk whose one partition is a data partition holding the root image, a made-up generation and a home. [`nixinit_disk.sh`](../../tests/system/nixinit_disk.sh) builds the disks and says what is wrong with each; [`nixinit_scenario.c`](../../tests/cases/machine/nixinit_scenario.c) judges the console. The generation's `init` is a BusyBox script that prints its process ID, its arguments and the mounts, then powers the machine off. The cases are the generation started as process 1 with `/run`, `/run/keys`, `/nix` and `/home` mounted, whose power off must unmount the root and the volume of its image; a restart and a power off after the generation has left the image for a root in memory and unmounted both, as systemd's last stage does; a restart after it has left the image but not unmounted it, where the shutdown must unmount the image and then its volume; and one line and a restart for each of no record, a record cut short, no store, a generation that is not there, a bind that fails, a generation built for an initrd and an interpreter that is not there. The other records, the root in memory and the read-only image are in the cases of [nix/boot/check.py](../../nix/boot/check.py), which boots through GRUB.
