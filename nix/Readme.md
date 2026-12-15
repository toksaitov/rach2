# The installed system

The system that Rach2 installs is a NixOS system without its Linux kernel: its programs, systemd and configuration come from one pinned revision of nixpkgs and the modules here. The same modules make the reference, a NixOS guest in QEMU on NixOS's own Linux kernel, where a service or a program is made to work before it meets Rach2, so that a failure on Rach2 points at its kernel.

## Use

The reference needs Nix, `/dev/kvm` and python3, which the testing host has. From the top of a clone there:

```sh
sh nix/reference/run.sh start            # build the guest and boot it
sh nix/reference/run.sh ssh              # a root shell in it
sh nix/reference/run.sh app foot         # a program in its graphical session
sh nix/reference/run.sh shot screen.png  # a picture of its screen
sh nix/reference/run.sh stop             # shut it down, its disk kept
```

`start` returns in about 20 seconds once the store holds the guest's closure, which the first build fetches in three minutes. The header of [run.sh](reference/run.sh) describes the other commands, the state directory and two guests side by side. The guest has 8 processors and 8 GiB of memory, unless a module sets `virtualisation.cores` and `virtualisation.memorySize`.

A vendor's own Linux build runs as it comes. Unpack it in `build/reference/shared`, which is `/tmp/shared` in the guest, and start it:

```sh
sh nix/reference/run.sh app /tmp/shared/Telegram/Telegram
sh nix/reference/run.sh ssh journalctl -b _UID=1001   # what it printed
```

To try a module without adding it to the system, name it: `sh nix/reference/run.sh start nix/apps/NAME.nix`.

From the Mac, start the guest in a shell of the testing host, as `tools/dev/testing.sh sh` opens: `testing.sh run` stops what its command leaves running, the guest with it.

`nix-build nix/system -A toplevel` builds the system for Rach2.

## Interfaces

| File | What it gives |
|---|---|
| `lock/` | the one revision of nixpkgs |
| `system/module.nix` | what Rach2 and the reference share; a part that both run is imported here |
| `system/rach2.nix` | what only Rach2 has: no Linux kernel, initrd, module loading or boot loader |
| `system/default.nix` | the system for Rach2, `toplevel`, with `modules` to add to it |
| `reference/module.nix` | the reference's guest: its machine, its disk, the host's store |
| `reference/session.nix` | the reference's graphical session |
| `reference/hide-vt.nix` | NixOS's kernel with its virtual terminals hidden |
| `reference/kernel-novt.nix` | that kernel built without them |
| `reference/default.nix` | the guests `vm` and `vm-novt`, with `modules` to add to them |

`system.build.installBootLoader` is the program that a switch of generations runs to choose what boots next. It does nothing until a boot module sets it.

## Design

NixOS has an option for a system in a container, which also has no kernel, but it turns udev and the hardware's services off too. `rach2.nix` sets the parts one by one, so that udev, Bluetooth or sound are chosen by their ordinary options.

The guest reads the host's `/nix/store` through virtiofs and lays a writable directory of its own disk over it, so that nothing is copied to start it and what it installs stays on its disk. Every package it names is in NixOS's signed cache at the pin. A start that compiles one has left the pin or changed the package.

`auto-optimise-store` stays off. It keeps a link to each file of the store in one directory, over 100,000 entries, and ext2 reads a directory from its start.

### No virtual terminals

Rach2 has no virtual terminals, and the reference has none either. `hide-vt.nix` hides them from udev and logind: before either starts it removes `/dev/tty0` to `/dev/tty63` and `/dev/vcs*` and covers their entries in `/sys`. This keeps NixOS's own kernel, which the cache has. `vm-novt` is the check on it, a kernel built with `CONFIG_VT` off, which takes the testing host 36 minutes to compile.

Both kernels gave the same answers, with systemd 262.2 on Linux 6.18.67:

* logind makes `seat0` with `CanTTY` false, and with `CanGraphical` and `CanMultiSession` true.
* A login that names `seat0` and no terminal is accepted. Its session has `VTNr` 0 and is active at once.
* The session's compositor takes control through logind and is given the card and the input devices. udev's rules give the session's user the card and the sound device.
* A second session on the seat becomes the active one, and `loginctl activate` returns to the first. When a session ends and another starts, the new one is active.

So logind needs nothing in the place of virtual terminals. A login must leave `XDG_VTNR` unset, and a greeter must not ask for a terminal: NixOS's greetd module fixes terminal 1.

### Programs of other distributions

nix-ld stands at `/lib64/ld-linux-x86-64.so.2`, which a program built elsewhere names as its loader, and runs it with the libraries of `programs.nix-ld.libraries`. A program that carries its own copy of a library may also look for that library's data under `/usr/share`. The reference supplies the keymaps at `/usr/share/X11/xkb`, without which Telegram 7.5.3 ends on a null pointer as its window opens.

## Limits

* The guest draws in software, with llvmpipe, and its sound goes nowhere.
* Its Nix knows only the guest's own closure. Another path of the host's store can be read in `/nix/store` there, but is not installed.
* The session is a plain one, labwc with a terminal, and stands in for no desktop.
