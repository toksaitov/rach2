# Games

The module gives the new system the GNU root's `rach2-game` ([rach2-game(1)](../../../man/man1/rach2-game.1)), which runs a Windows game through GE-Proton11-12 with WoW64 and WineD3D on OpenGL. The launcher is the root's own script, `vendor/gnu/games/rach2-game.sh`, unchanged, and Proton is the root's: the release archive the tree pins, with the same DirectInput rebuild. The launcher runs in a file system of the usual layout, through bubblewrap, whose `/opt` has that Proton alone at `/opt/proton`, the path the root keeps it at. A prefix made on the GNU root therefore keeps every link it has into Proton, and both systems can use the same prefix in turn. Steam is not involved, and nothing is downloaded when a game starts.

## Use

Run a Windows program as on the GNU root:

```sh
rach2-game --id 1 /data/games/example/Game.exe
```

The prefix is `~/.local/share/rach2/games/ID`, or the directory `--prefix` names. A home copied from the GNU root brings its prefixes with it; the account must keep its number, since Wine refuses a prefix that another account owns.

## Sources and license

`proton.nix` takes the release archive `GE-Proton11-12-x86_64.tar.gz` from the line `ge-proton` of `vendor/gnu/sources-extra.txt`, by the same URL and SHA-256, and checks the release's published SHA-512 beside it. The Wine, Wine Staging and GE archives of the DirectInput rebuild come from `vendor/gnu/proton/sources.txt`. The release keeps its licenses and notices.

## Local changes

`dinput.dll` and `dinput8.dll` are rebuilt for x86-64 and i386 with `vendor/gnu/proton/dinput-shutdown.patch`, as [the GNU root's Proton](../../../vendor/gnu/proton/Readme.md#local-changes) has them: the same source, the same patches by `prepare_dinput.py`, and Nix's clang 21 for Windows, unwrapped, with lld. The DLLs differ in their bytes from the root's, which another build of the same clang compiles.

## Design

Proton records its own path in the prefix. `config_info` names `/opt/proton/files/share/fonts/`, `/opt/proton/files/lib/` and `/opt/proton/files/share/default_pfx/`, beside the Steam directory under the home, and `pfx/drive_c/windows/system32`, `syswow64` and `Fonts` hold absolute links into `/opt/proton/files`: 1,322 of them in a new prefix. When any line of `config_info` differs from the running Proton's, Proton links the built-in DLLs and the fonts again into its own tree. With Proton at another path the GNU root and this system would each rewrite the prefix on its next start. At `/opt/proton` neither does.

The launcher is a `rach2.apps` program with `opt.proton`, which runs it in nixpkgs' bubblewrap file system. Beside the common libraries it has those that Proton's Wine links to or opens by name and the common set lacks: libudev, libXinerama, libXxf86vm, GnuTLS with libgcrypt and GMP, Kerberos, libusb and PC/SC. GE-Proton brings the rest, FFmpeg among them, in its own tree. WoW64 runs 32-bit Windows code through Wine's 64-bit side, so the file system has no 32-bit libraries. `/usr/bin/python3.13`, with GTK 3's bindings, runs Proton's script and the launcher's window for `--prefix-progress`; `GI_TYPELIB_PATH` names GTK 3's type libraries for it.

## Limits

`--umu` is absent: the system has no umu-launcher and no Steam Linux Runtime, and the launcher stops with `rach2-game: missing umu-run`, status 2. The program's `/opt` holds Proton alone.

The module adds 17 store paths, 1,668 MiB, to the Lenovo's generation: Proton's tree is 1,531 MiB and Python 3.13 129 MiB. A build also downloads the 541 MiB release archive and the three source archives, which the generation does not keep.
