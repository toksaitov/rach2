# Steam

The module installs Valve's Steam launcher 1.0.0.87 from nixpkgs at the pin. The launcher runs in nixpkgs' FHS environment under bubblewrap. Its first start downloads the client, about 505 MB, and then the client keeps itself up to date. The client runs in Valve's own container, the Steam Linux Runtime 3, through pressure-vessel. Before the environment starts, a check refuses a Steam directory, or one in it that the client downloads to, whose links lead off the data partition and the games' partition at `/data/games`. It also refuses a first start with less than 6144 MiB free there.

## Use

Start Steam from Games, or type `steam`. A first start shows the updater's "Updating Steam..." window and its bar. Steam installs the download and starts again for a second update. Then it opens its sign-in window. Signing in and accepting Valve's agreement are left to the user. Closing the sign-in window ends Steam. The client and the games are kept in `~/.local/share/Steam`, on the data partition, or on the one at `/data/games` through a link there.

## Results

On Rach2, on the installed desktop in QEMU with 4 CPUs and 8 GiB, Steam's first start reached its sign-in window, and so did every later start. The table gives the stages of a first start, from its start. The first column is a run alone on the testing host. The other two ran at the same time on that host and shared its network and disk; the second update's window of that Rach2 run did not show (see Limits).

| Stage | Rach2 | Rach2, beside Linux | Linux, beside Rach2 |
|---|---|---|---|
| Start to the updater's window | 7 s | 10 s | 8 s |
| First download, 504,927 KB | 1 min 12 s | 2 min 41 s | 5 min 15 s |
| Its unpacking and installation | 2 min 14 s | 2 min 22 s | 21 s |
| Restart, with nothing on screen | 13 s | 11 s | 12 s |
| Second download, 483,489 KB | 2 min 1 s | 2 min 18 s | 1 min 33 s |
| Its installation | 2 min 39 s | 5 min 57 s | 6 s |
| Client's start, with nothing on screen | 25 to 36 s | 31 to 42 s | 11 to 22 s |
| Start to the sign-in window | 9 min | 14 min 15 s | 7 min 50 s |

Later starts reached the sign-in window in 20 and 23 s on Rach2, and in 53 s for the first start after an hour of other work. On Linux they took 11 to 13 s. Closing the sign-in window ends Steam on both. Nobody signed in and no agreement was accepted.

## Local changes

The environment gets the 32-bit libXrandr. The updater of Valve's bootstrap draws its window with the 32-bit libX11, libGLX and libXrandr. When one of them does not load, the updater prints its progress to its log, and the first download shows nothing on screen. nixpkgs gives the environment no 32-bit libXrandr, and the bootstrap brings none. [Upstream record](../../../dev-log/92-apps/upstream.md#nixpkgs-steam-leaves-out-the-32-bit-libxrandr-that-the-bootstraps-updater-needs-for-its-window)

The environment names the system's locale archive by its place in the store and has Valve's container share it (`LOCALE_ARCHIVE`, `PRESSURE_VESSEL_FILESYSTEMS_RO`). The session's own `LOCALE_ARCHIVE` is under `/run/current-system`, which the container does not have, so the container found no locale and compiled the user's at every start of the client and of a game. On the Lenovo a warm start to the sign-in window took 21.9 s and takes 18.3 s without that, and a cold one 24.1 s and 19.8 s.

Steam lists the tree's GE-Proton beside Valve's as Proton (Rach2) (`proton.nix`), under Compatibility in a game's properties. Its `user_settings.py` draws Direct3D 8 to 11 with WineD3D on OpenGL, since DXVK needs Vulkan 1.3 and the Lenovo's GPU has less, and it has the repairs of [Rach2's Proton](../games/Readme.md#local-changes), which an update of Valve's Proton cannot undo. A game's own launch options go before these settings.

## Limits

Installing an update takes minutes on Rach2 where Linux takes seconds. The installer writes each file and renames it into place. A rename on Rach2's ext2 returns only after its ordered metadata writes, and in QEMU it took 11.5 ms on average: 545 renames took 6.3 s of a 10 s sample of the installer.

Nothing is on screen for about 13 s while Steam restarts between its two updates, and for 25 to 40 s while the client starts before its sign-in window. Linux has the same two stretches, of 12 s and of 11 to 22 s.

Once, the second update's window did not show, and nothing was on screen for 9 minutes. Xwayland had quit 10 s after the first updater closed, and the second updater's connection started it again. labwc's X window manager managed the window, but labwc never drew it, and it was not in the panel. Thirteen starts of Xwayland made to repeat it showed their windows: a whole first start, Steam's updaters, and xlogo and xfce4-about at the same timing, with the same clients connected. The cause is not known.

Portal 2 starts on SDL's X11 driver, through Xwayland, which SDL 2 takes while `SDL_VIDEODRIVER` is unset, as the desktop leaves it at the machine and over the remote desktop. With `SDL_VIDEODRIVER=wayland`, in the session's environment or in the game's launch options, its OpenGL layer gets no extension list and the game ends on a read of address 0 before its menu. [Upstream record](../../../dev-log/92-apps/upstream.md#portal-2s-opengl-layer-reads-a-null-extension-list-under-sdls-wayland-driver)

## Tests

Build the desktop's disk with the module, boot it on Rach2 in QEMU and log in:

```sh
make ARCH=x86_64 nix-desktop NIX_DESKTOP_SIZE=24 NIX_MODULES="[ $PWD/nix/apps/steam ]"
t=tests/system/installed-desktop/run.sh
sh $t start
sh $t login
```

Start Steam from Games and take a picture with `sh $t shot FILE.png` every few seconds until the sign-in window shows. `journalctl -b _UID=1000` names the updater's stages: `Using update UI`, `Show window`, `Download Complete`, `Installing update`, `Update complete`. Close the sign-in window and start Steam again. Remove `~/.local/share/Steam` and `~/.steam` for another first start. Sign in to no account and accept no agreement.

`headless.sh` starts a native game of an account's library on a machine, as root, without a screen: on labwc's headless output with Xwayland, drawn by the processor as a remote session's desktop is, with its sound in a null sink. It runs the command Steam runs for a game of the scout runtime, through the Steam Linux Runtime's container, or with `-a` has Steam start the game, and keeps the game's output, a picture every 15 s, the kernel's lines and Steam's log of the run, and the crash dumps it left. `-t` traces every call of the game's processes with strace and prints how each ended; `-s` starts the account's Steam on that desktop for the run when none runs. Its header gives the rest. For Portal 2, at most 120 s, under a trace:

```sh
sh -s -- -t ACCOUNT 620 /data/trial/portal2 120 'Portal 2/portal2.sh' -game portal2 -steam < nix/apps/steam/headless.sh
```

The game needs a Steam of the account to get past its start; a Steam in another session of the account serves, and is left as it is.
