# The GNU root's command-line tools

The module gives the installed system the programs of the GNU root's `PATH` that a teacher and developer runs from a terminal and that the system otherwise lacks: nixpkgs' builds of the same programs from the pinned revision, as [packages.nix](packages.nix) lists them, and the agents layer's coding agents, Claude Code, Codex, OpenCode, Antigravity CLI and Muse Code, from the GNU root by [its launcher](../gnu). GCC, GNU make, CMake, Ninja and GDB come from [clion](../clion/Readme.md), Git, gh, Git LFS and Git's programs for SSH from [git](../git/Readme.md), and htop from [htop](../htop/Readme.md).

## Use

Each command runs by its name from a terminal, with the arguments it takes on the GNU root:

| Package | Commands |
|---|---|
| Autoconf 2.73 | `autoconf`, `autoheader`, `autom4te`, `autoreconf`, `autoscan`, `autoupdate`, `ifnames` |
| Automake 1.19 | `automake`, `aclocal`, and the two with `-1.19` |
| Bison 3.8.2 | `bison`, `yacc` |
| flex 2.6.4 | `flex`, `flex++`, `lex` |
| GNU M4 1.4.21 | `m4` |
| pkg-config 0.29.2, pkgconf 3.0.10 | `pkg-config`, `pkgconf` |
| TinyCC 0.9.27 of 2026-09-22 | `tcc`, and its cross compilers such as `i386-tcc` and `x86_64-win32-tcc` |
| GCC 16.2.0, the system's `gcc` | `gcc-ar`, `gcc-nm`, `gcc-ranlib`, `gcov`, `gcov-dump`, `gcov-tool`, `lto-dump` |
| CMake 4.5.0, the system's `cmake` | `ccmake` |
| Node.js 26.15.0 | `node`, `npm`, `npx` |
| QEMU 11.1.2 for x86 hosts | `qemu-system-x86_64`, `qemu-system-i386`, `qemu-kvm`, `qemu-img`, `qemu-io`, `qemu-nbd` and QEMU's helpers |
| Vim 9.2 | `vim`, `vi`, `view`, `ex`, `vimdiff`, `vimtutor`, `rview`, `rvim`, `xxd` |
| GNU ed 1.22.6 | `ed`, `red` |
| hexedit 1.6 | `hexedit` |
| dos2unix 7.5.7 | `dos2unix`, `unix2dos`, `mac2unix`, `unix2mac` |
| file 5.48 | `file` |
| tree 2.3.2 | `tree` |
| Info-ZIP's Zip 3.0 and UnZip 6.0 | `zip`, `zipcloak`, `zipnote`, `zipsplit`, `unzip`, `funzip`, `unzipsfx`, `zipgrep`, `zipinfo` |
| jq 1.8.2 | `jq` |
| ripgrep 16.0.0 | `rg` |
| fd 10.5.2 | `fd` |
| ShellCheck 0.11.0 | `shellcheck` |
| GNU bc 1.08.2 | `bc`, `dc` |
| SQLite 3.54.1 | `sqlite3` |
| ascii 3.33 | `ascii` |
| GnuPG 2.4.9 | `gpg`, `gpgv`, `gpgsm`, `gpg-agent`, `gpgconf`, `dirmngr` and GnuPG's other programs |
| FFmpeg 9.0.2 | `ffmpeg`, `ffprobe`, `ffplay` |
| GNU Wget 1.25.0 | `wget` |
| BIND 9.20.31 | `dig`, `delv`, `nslookup`, `nsupdate` |
| whois 5.6.6 | `whois` |
| traceroute 2.1.6 | `traceroute` |
| socat 1.8.1.3 | `socat`, `filan`, `procan` and its scripts |
| GNU inetutils 2.7 | `telnet` |
| net-tools 2.10 | `netstat` |
| lsof 4.99.7 | `lsof` |
| psmisc 23.7 | `killall`, `pstree`, `fuser`, `peekfd`, `prtstat`, `pslog` |
| sysstat 12.8.1 | `iostat`, `mpstat`, `pidstat`, `sar`, `sadf`, `cifsiostat`, `tapestat` |
| pciutils 3.15.0 | `lspci`, `setpci`, `pcilmr` |
| usbutils 019 | `lsusb`, `usb-devices`, `usbhid-dump`, `usbreset` |
| tmux 3.8 | `tmux` |
| GNU Screen 5.0.3 | `screen` |
| Claude Code 2.1.296, the GNU root's | `claude` ([claude(1)](../../../man/man1/claude.1)) |
| Codex 0.162.1, the GNU root's | `codex` ([codex(1)](../../../man/man1/codex.1)) |
| OpenCode 2.2.5, the GNU root's | `opencode` ([opencode(1)](../../../man/man1/opencode.1)) |
| Antigravity CLI 1.4.0, the GNU root's | `agy` ([agy(1)](../../../man/man1/agy.1)) |
| Muse Code 1.4.10, the GNU root's | `muse` ([muse(1)](../../../man/man1/muse.1)) |

An account gives itself one of them without the module from the system's catalogue, as [packages(7)](../../../man/man7/packages.7) says, such as `nix profile add nixpkgs#jq`.

## Results

On 21 December 2026, on the LENOVO's installed system of 6b767654d, with these packages in the owner's profile, 60 of the commands above, at least one of each package, ran as the owner from a login shell's `PATH`, in a scratch directory with its own home, and printed their versions, or `hexedit` its usage, since it has no option for its version. `tcc -run` ran a C program; `gcov` gave 100% of the lines of one that `gcc --coverage` built; `autoconf` made a `configure` that ran; a `flex` scanner built with `gcc` copied its input; `jq`, `bc`, `sqlite3`, `node`, `xxd`, `zip` and `unzip`, `tree` and `file` gave their expected output; `ffmpeg` wrote a second of a sine tone that `ffprobe` measured at 1.000000 s; `qemu-img` made a 16 MiB qcow2 image; `tmux` started a session and ended it; `netstat -s`, `pstree`, `lsof` and `lspci` read the kernel's tables.

On the same day, on the testing host, the LENOVO's system, `lenovo.nix` with `owner.nix`, built with this module, and every command above was in its `sw/bin`, with `gh` and `git-lfs` of [git](../git/Readme.md). With a GNU root image of the agents layer mounted at `RACH2_GNU_ROOT`, each agent's launcher printed the version above, as did those of `gh` and `git-lfs`, and `rg`, `fd` and `shellcheck` read a scratch directory.

On 25 December 2026, in the installed desktop in QEMU on the testing host, this QEMU's idle main loop took no processor time, and the guest of [bare.sh](../../../dev-log/94-big-lock/power-off-stop/bare.sh) stopped and started its disk 300 times under TCG and 100 times under Rach2's KVM, with no wake-up lost.

## Design

The programs are nixpkgs', which run as programs of the system, and not the GNU root's through its launcher: many of the root's, such as `tree`, `wget` and `netstat`, are BusyBox's applets, which nixpkgs' full programs replace with the same options and more, and in bubblewrap's user namespace every account but the user's own shows as `nobody`, which `pstree`, `lsof` and `killall` would show. Node.js is 26, the GNU root's major version, whose native modules have the ABI of the ones `npm` built there. QEMU is nixpkgs' build for the host's processors, which has both of Rach2's architectures, with [qemu-submit-rearm.patch](qemu-submit-rearm.patch) ([qemu.nix](qemu.nix)): its main loop waits on io_uring, on Rach2 too, and without the patch loses its wake-up when a processor's thread polls for it, so that a machine that was told to power off runs on ([upstream.md](../../../dev-log/92-apps/upstream.md#qemus-main-loop-on-io_uring-loses-its-wake-up-when-a-processor-thread-polls)).

Four packages give only some of their programs, by links in a package of their own with the programs' pages: GCC's own `gcc` and `g++` would take the place of the system's, which nixpkgs wraps with the paths of the C library; `ccmake` comes from CMake built with curses, whose `cmake` would take the place of the system's build of the same version; inetutils, whose `telnet` this is, has a `hostname`, a `ping` and a `logger`, and net-tools, whose `netstat` this is, a `hostname`, that would take the place of the system's. `dig` comes without BIND's server and without its `host`, which the system has. The build of a link package fails when its package lacks one of the programs.

The coding agents run from the GNU root, the builds of the agents layer that the owner signs in to there, so that each keeps its sign-in where the root's keeps it, as its page says, and finds the root's `git`, `rg` and shell. nixpkgs packages neither Muse Code nor Antigravity CLI, and its Claude Code, Codex and OpenCode are other versions.

## Limits

* `lsusb` lists no device and exits 1, since Rach2 has no `/dev/bus/usb`, and `lsusb -t` stops at an interface's `bNumEndpoints`, which Rach2's sysfs lacks; `/sys/bus/usb/devices` lists the devices.
* `iostat` with no device named shows none, since it reads `/sys/block/DEV/stat`, which Rach2's sysfs lacks; `iostat -p ALL`, which reads `/proc/diskstats`, shows each disk and partition.
* `pkg-config` and `pkgconf` find only the libraries that `PKG_CONFIG_PATH` names, such as those of a `nix-shell`, and FUSE's, which [fuse](../fuse/Readme.md) gives.
