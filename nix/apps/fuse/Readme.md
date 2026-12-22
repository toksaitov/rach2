# FUSE for programs built on the machine

The module gives a program that an account builds in its session FUSE's libraries, headers and pkg-config files: FUSE 2.9.9, for programs written for `FUSE_USE_VERSION` 26 such as older course projects, and the system's FUSE 3.18.2, for those written for 30 and later. The compiler, the linker and pkg-config find both, from a terminal of the desktop and over SSH, with no `nix-shell`, as a distribution's `/usr/include` and `/usr/lib` give them. GCC and make come from [clion](../clion/Readme.md), pkg-config and pkgconf from [tools](../tools/Readme.md), and the set-user-ID helper that mounts as the user from [compat](../../Readme.md#programs-of-other-distributions).

## Use

| | FUSE 2 | FUSE 3 |
|---|---|---|
| pkg-config | `pkg-config --cflags --libs fuse` | `pkg-config --cflags --libs fuse3` |
| Header | `<fuse.h>`, with `-D_FILE_OFFSET_BITS=64` | `<fuse3/fuse.h>`, or `<fuse.h>` with pkg-config's flags |
| Library | `-lfuse`, `libfuse.so.2` | `-lfuse3`, `libfuse3.so.4` |
| Unmount | `fusermount -u DIR` | `fusermount3 -u DIR` |

```sh
gcc -Wall hello.c $(pkg-config --cflags --libs fuse) -o hello    # FUSE_USE_VERSION 26
./hello ~/mnt && cat ~/mnt/hello && fusermount -u ~/mnt
```

A program so built runs with no `LD_LIBRARY_PATH`.

## Results

On 21 December 2026, in QEMU on the testing host, on the branch's kernel, a system built with this module as 2a51d8159 has it and the LENOVO's GCC, make, pkg-config and pkgconf: the account `test` logged in at the window, and its panel's environment, which the panel's launchers give a terminal, held the four variables below. [prove.sh](prove.sh), run in that session, found `fuse` 2.9.9 and `fuse3` 3.18.2 with pkg-config, and GCC 16.2.0 built libfuse 2.9.9's hello with `pkg-config fuse` and with `<fuse.h>` and `-lfuse`, and libfuse 3's with `pkg-config fuse3` and with `<fuse3/fuse.h>` and `-lfuse3`, with no warning. Each of the four mounted itself on a directory in the home, gave `Hello World!` from its file `hello`, and unmounted, FUSE 2's with `fusermount -u` and FUSE 3's with `fusermount3 -u`; afterwards nothing of the script was mounted or running, and its directory was gone. The LENOVO's system, `lenovo.nix`, evaluates to the same FUSE 2 build and the same variables.

On 22 December 2026, on the LENOVO with 5abdd7f231 installed: `prove.sh`, run as the owner's account in a new login shell with its scratch directory in `/tmp`, passed, with the same versions, the same four programs built, mounted, read and unmounted, and nothing left mounted or on the disk.

## Design

nixpkgs has removed FUSE 2 at the pin, as having reached its end of life. [fuse2.nix](fuse2.nix) builds libfuse 2.9.9 from libfuse's tag with the pin's toolchain, as nixpkgs built it before, and builds the library alone: `--disable-util` leaves out FUSE 2's own `fusermount`, `mount.fuse` and `ulockmgr_server`. libfuse 2 runs `/run/wrappers/bin/fusermount`, which compat makes from FUSE 3's `fusermount3`; that helper takes FUSE 2's options and hands the open device back over the same socket, so FUSE 2 needs no helper of its own. The other source, nixos-25.11's fuse 2.9.9 by a second pin of nixpkgs, would bring that release's C library into the system beside the pin's, for one library that the pin's GCC links into programs built against the pin's C library, and nix/lock is the project's one pin.

The module sets four variables in `/etc/set-environment`, which every login shell reads, and so the desktop's session, its terminals and SSH: `C_INCLUDE_PATH` and `CPLUS_INCLUDE_PATH`, which GCC searches as `-isystem` directories after those its command line names, `LIBRARY_PATH`, which it searches after `-L`, and `PKG_CONFIG_LIBDIR`, which pkg-config searches after `PKG_CONFIG_PATH` in place of its own default. A `nix-shell` names its packages in `NIX_CFLAGS_COMPILE`, `NIX_LDFLAGS` and `PKG_CONFIG_PATH`, so its own FUSE comes before the system's. Each variable holds FUSE's two directories alone, so no other library of the system comes into a build. The library directories are store paths, and nixpkgs' linker wrapper writes each store directory from which it took a library into the program's run path, which it does not for a path through `/run/current-system`.

The two FUSEs do not shadow each other: FUSE 2's headers are `fuse.h`, `ulockmgr.h` and `fuse/`, FUSE 3's `fuse3/`; `fuse.pc` is FUSE 2's and `fuse3.pc` FUSE 3's; and the libraries have different names.

## Limits

* A program built here keeps the store paths of this generation's FUSE in its run path, and stops starting once the store's collector has removed every generation that holds them; build it again after such an update.
* A session that started before the switch that brought the module has none of the variables, and nor have the terminals it opens, until the account logs in again; a new SSH login has them.

## Tests

`nix-build nix/apps/fuse/examples.nix` gives libfuse 2.9.9's and libfuse 3's hello examples as `hello2.c` and `hello3.c`. [prove.sh](prove.sh), run as the account with their directory, builds each with pkg-config and without it, mounts it on a directory of a scratch directory made in the home, or in the directory its second argument names, reads its file `hello`, unmounts it with `fusermount -u` or `fusermount3 -u`, and removes the scratch directory:

```sh
sh nix/apps/fuse/prove.sh DIR [PLACE]
```
