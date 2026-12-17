# 92 everyday apps: a Windows game's prefix on the new system

Whether a Wine prefix made on the GNU root by `rach2-game` runs on the new system once its home is copied there, with the module [`nix/apps/games`](../../nix/apps/games/Readme.md). Card #6438, 2026-12-17.

## The prefix

Nobody connected to the Lenovo. The prefix was made on the testing host by the GNU root's own launcher, `vendor/gnu/games/rach2-game.sh`, with the root's staged GE-Proton11-12, DirectInput rebuild included, bound at `/opt/proton` by bubblewrap, and with the home bound at `/home/test`, the account's path in the guest below. Xvfb gave it a display: without one Proton's Wine cannot start its desktop process, and `wineboot -u` waited for it for 10 minutes before it was stopped.

```sh
rach2-game --id 1 -- 'c:\windows\system32\cmd.exe' /c ver
```

It made `~/.local/share/rach2/games/1` in 12 s, with status 0. What in it names the system it was made on:

* `version`: `11.0-100`, Proton's prefix version.
* `config_info`: that version, `/opt/proton/files/share/fonts/`, `/opt/proton/files/lib/`, `/opt/proton/files/share/default_pfx/`, the Steam directory `/home/test/.local/share/rach2/games/steam`, the file time of `default_pfx/system.reg` and the choice of NVAPI.
* 1,335 links under `pfx`: 1,322 into `/opt/proton/files`, the built-in DLLs of `system32` and `syswow64` and the fonts; in `dosdevices`, `c:` to `../drive_c`, `z:` to `/` and `com1` to `com8` to `/dev/ttyS0` to `/dev/ttyS7`; and three in `drive_c/users/steamuser` to its own directories.
* `pfx/.update-timestamp`: the file time of Proton's `wine.inf`, 1793686972.
* No registry file names `/opt/proton` or the home. The Windows user is `steamuser`.

## The runs

The desktop's disk with the module alone, `make ARCH=x86_64 nix-desktop NIX_DESKTOP_SIZE=20 NIX_MODULES="[ $PWD/nix/apps/games ]"`, on Rach2 in QEMU with KVM on the testing host, 8 GiB, logged in as `test`. The prefix was copied into its home by root and given to `test`. The program is the games suite's `d3d9probe.c`, built here by Nix's MinGW 16.2 for x86-64: it draws a triangle with Direct3D 9 into a render target, reads it back and checks the corner and the centre. Each run was `rach2-game --id 1 /home/test/win/d3d9probe64.exe` in the account's desktop.

| Run | From start to the probe's verdict | Probe | Links under `pfx` |
|---|---|---|---|
| First in the copied prefix | 24 s | `draw OK`, `D3D9 OK`, crc32 b2c0c4e2 | 1,335, the same targets |
| Second | 5 s | the same | the same |

On another boot of an earlier build of the same module the two runs took 22 s and 5 s. The adapter was llvmpipe from LLVM 21.1.8, through WineD3D's OpenGL renderer.

The first run is longer because Wine updates the prefix once. The store gives every file the time 1, so `wine.inf` there is older than the prefix's `.update-timestamp`, and Wine runs its update from `wine.inf`. Proton also finds `config_info` changed in its file-time line and links the built-in DLLs again, to the same targets. Wine's update logged 171 `copy error 5` lines: it could not overwrite copies of the same Proton files that the prefix holds read-only, as the staged tree is. The second run logged none, and nothing in the prefix moved but `config_info`'s file-time line and `.update-timestamp`. On the GNU root the same update runs once on the next start, since the times differ the other way.

`window.exe` ([window.c](../../nix/apps/games/window.c)), which the Lenovo's proof runs, draws the same triangle in a titled window and presents it for 20 s. In the same prefix, as `test`, `rach2-game --id 1 window.exe` printed `window: draw OK` after 10 s. Then `window.sh`, as root over SSH, ran it as `test` in a fresh copy of the prefix, on a headless labwc of its own with Xwayland, which no screen shows: 57 s from the start of the 239 MiB copy to the end, and 85 s on a fresh boot, `window: draw OK`, `centre 64 128 64 corner 0 0 128`, rach2-game's status 0, and a picture of that desktop with the window on it. Its home was empty before and after. Given `/tmp` as the prefix, or root as the account, it stopped with status 1 before it made anything.

The prefix's NVAPI line differs too: the testing host's `/proc/modules` names no NVIDIA driver, so Proton turned NVAPI off there, while Rach2 has no `/proc/modules` and Proton keeps NVAPI on. On the Lenovo both systems run on Rach2, so that line agrees.

## Pictures

`window.exe` in `test`'s desktop, its frame stretched to the window's 320 by 320 pixels:

![window.exe's triangle in its window on the new system](games/d3d9-window.png)

`window.sh`'s picture of its own desktop, 1280 by 720 pixels, with no panel:

![window.exe on window.sh's headless desktop](games/window-headless.png)

`--prefix-progress Example` on a new prefix, `--id 2`, four seconds after the start; the probe passed 18 s later:

![Proton's window while a new prefix is made](games/prefix-progress.png)

`rach2-game --print` printed the root's settings, and `--umu` stopped with `rach2-game: missing umu-run`, status 2.
