# Games

The module gives the new system the GNU root's `rach2-game` ([rach2-game(1)](../../../man/man1/rach2-game.1)), which runs a Windows game through GE-Proton11-20 with WoW64 and WineD3D on OpenGL. The launcher is the root's own script, `vendor/gnu/games/rach2-game.sh`, unchanged, and Proton is the root's: the release archive the tree pins, with the same DirectInput rebuild. The launcher runs in a file system of the usual layout, through bubblewrap, whose `/opt` has that Proton alone at `/opt/proton`, the path the root keeps it at. A prefix made on the GNU root therefore keeps every link it has into Proton, and both systems can use the same prefix in turn. Steam is not involved, and nothing is downloaded when a game starts.

## Use

Run a Windows program as on the GNU root:

```sh
rach2-game --id 1 /data/games/example/Game.exe
```

The prefix is `~/.local/share/rach2/games/ID`, or the directory `--prefix` names. A home copied from the GNU root brings its prefixes with it; the account must keep its number, since Wine refuses a prefix that another account owns.

## Results

A prefix made by the GNU root's launcher and Proton, copied into an account's home on this system, ran the games suite's Direct3D 9 probe through `rach2-game`, on Rach2 in QEMU: the probe drew its triangle with WineD3D on llvmpipe and read it back correct. The first start took 24 s, with Wine's one update of the prefix (see Limits), and the next 5 s. The prefix's 1,335 links were the same after each. `window.exe` drew the same triangle in a window of its own in the account's desktop, and `window.sh` ran it as that account in a copy of the prefix, on a desktop of its own, in 57 to 85 s with the copy. [The record](../../../dev-log/92-apps/games-results.md) has the prefix's contents, the runs and pictures of the window.

## Sources and license

`proton.nix` takes the release archive `GE-Proton11-20-x86_64.tar.gz` from the line `ge-proton` of `vendor/gnu/sources-extra.txt`, by the same URL and SHA-256, and checks the release's published SHA-512 beside it. The Wine, Wine Staging and GE archives of the DirectInput rebuild come from `vendor/gnu/proton/sources.txt`. The release keeps its licenses and notices.

## Local changes

`dinput.dll` and `dinput8.dll` are rebuilt for x86-64 and i386 with `vendor/gnu/proton/dinput-shutdown.patch`, as [the GNU root's Proton](../../../vendor/gnu/proton/Readme.md#local-changes) has them: the same source, the same patches by `prepare_dinput.py`, and Nix's clang 21 for Windows, unwrapped, with lld. The DLLs differ in their bytes from the root's, which another build of the same clang compiles.

`wined3d.dll` is rebuilt for both with two patches, in this system's Proton alone. [`wined3d-constant-table.patch`](../../../vendor/gnu/proton/wined3d-constant-table.patch) lets a shader carry a table of constants as large as Direct3D allows, 4096 rows of four values. WineD3D took 4096 values, a quarter of that, and made no shader of one with more, so that the draws or compute steps that used it did nothing; a game whose indirect light is such a compute shader showed everything in shadow black. The second is [`wined3d-depth-range.patch`](../../../vendor/gnu/proton/wined3d-depth-range.patch). WineD3D widens a depth range narrower than 0.001 to 0.001, for old games that ask for an empty one and expect the whole; Direct3D 10 and 11 draw what they are asked. A game with a reversed depth buffer draws its sky at the depth range 0 to 0, and the widened range put the sky before the mountains. That patch keeps the rule below feature level 10. The source is Wine's with Staging's and GE's patches, as GE's script `protonprep-valve-staging.sh` applies them, and the build links it to the release's own vkd3d DLLs and ends when its imports of DLLs and of vkd3d and Direct3D functions differ from the release's `wined3d.dll`.

## Design

Proton records its own path in the prefix. `config_info` names `/opt/proton/files/share/fonts/`, `/opt/proton/files/lib/` and `/opt/proton/files/share/default_pfx/`, beside the Steam directory under the home, and `pfx/drive_c/windows/system32`, `syswow64` and `Fonts` hold absolute links into `/opt/proton/files`: 1,322 of them in a new prefix. When any line of `config_info` differs from the running Proton's, Proton links the built-in DLLs and the fonts again into its own tree. At `/opt/proton` the links of a prefix made on either system are the other's too, and none is rewritten.

The launcher is a `rach2.apps` program with `opt.proton`, which runs it in nixpkgs' bubblewrap file system. Beside the common libraries it has those that Proton's Wine links to or opens by name and the common set lacks: libudev, libXinerama, libXxf86vm, GnuTLS with libgcrypt and GMP, Kerberos, libusb and PC/SC. GE-Proton brings the rest, FFmpeg among them, in its own tree. WoW64 runs 32-bit Windows code through Wine's 64-bit side, so the file system has no 32-bit libraries. `/usr/bin/python3.13`, with GTK 3's bindings, runs Proton's script and the launcher's window for `--prefix-progress`; `GI_TYPELIB_PATH` names GTK 3's type libraries for it.

## Limits

The first start after a prefix was used on the other system runs Wine's update of the prefix once, 17 to 19 s in QEMU. The store gives every file the time 1, and the GNU root keeps the release's times, so the time of Proton's `wine.inf` differs from the one the prefix keeps in `pfx/.update-timestamp`, and so does the time of `default_pfx/system.reg` that `config_info` keeps. The update kept every link of the prefix as it was. It logs `copy error 5` for each of the prefix's read-only copies of Proton's files, which already hold the same bytes.

`--umu` is absent: the system has no umu-launcher and no Steam Linux Runtime, and the launcher stops with `rach2-game: missing umu-run`, status 2. The program's `/opt` holds Proton alone.

The module adds 17 store paths, 1,668 MiB, to the Lenovo's generation: Proton's tree is 1,531 MiB and Python 3.13 129 MiB. It also replaces 15 of the generation's own paths, 18 MiB, among them `etc`, `system-path` and the units that name them. A build also downloads the 541 MiB release archive and the three source archives, which the generation does not keep.

## Tests

Build the desktop's disk with the module, boot it on Rach2 in QEMU and log in:

```sh
make ARCH=x86_64 nix-desktop NIX_DESKTOP_SIZE=20 NIX_MODULES="[ $PWD/nix/apps/games ]"
t=tests/system/installed-desktop/run.sh
sh $t start
sh $t login
```

Copy a prefix into `/home/test/.local/share/rach2/games/1` with `sh $t ssh` as root, give it to `test`, and start a Windows program with `sh $t app rach2-game --id 1 PROGRAM`. The games suite's probes, `tests/system/games/*probe.c`, print their verdict to the file `PROBE_OUT` names.

`window.exe`, from `window.c`, is the small Windows program of the proof on a machine. `nix-build nix/apps/games/window.nix` builds it with nixpkgs' MinGW for x86-64, as a GUI program, so that Wine opens no console for it. It draws a triangle with Direct3D 9, reads it back, prints `window: draw OK` or `window: draw WRONG`, and shows the frame in its window for 20 s; `window.exe SECONDS OUTPUT` sets the time and writes the lines to OUTPUT, a Windows path. `window.sh` runs it as an account, in a copy of a prefix, on a headless labwc of its own, and keeps the verdict and a picture of that desktop; its header gives the usage. On a machine, as root:

```sh
sh -s test PREFIX /nix/store/...-rach2-window/window.exe /tmp/window < nix/apps/games/window.sh
```
