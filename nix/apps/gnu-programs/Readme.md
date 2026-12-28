# The demo system's desktop programs

The module gives the installed system's desktop the programs of the demo system's menu that its own modules lack, each with its menu entry: Chromium, SuperTuxKart, glmark2 and vkcube, nixpkgs' builds at the pinned revision; 0 A.D., Wildfire Games' own AppImage, since nixpkgs has removed the game; and `crysis.sh`, the launcher of an installed copy of Crysis. A program finds the settings that the demo system's build of it left in the home.

## Use

Open a program from the menu: Chromium under Internet, SuperTuxKart, 0 A.D. and Crysis under Games, glmark2 under System, vkcube under Graphics. From a shell, each runs by its name: `chromium`, `supertuxkart`, `0ad`, `crysis.sh`, `glmark2-wayland` and `vkcube`.

Crysis plays the copy installed at `/data/crysis`, which `crysis.sh install` makes ([rach2-game(1)](../../../man/man1/rach2-game.1)); without it the menu's entry shows its error window.

## Design

The AppImage is unpacked when the system is built and runs in nixpkgs' `appimageTools` environment, so it needs no FUSE. `crysis.sh` is the GNU root's script, unchanged but for the path of the Python that shows its error window; it finds the game's checksums beside itself and starts the game through [rach2-game](../games/Readme.md).

## Limits

* Chromium, ended by a signal, offers to restore its pages at its next start, as it does after any end it did not make itself.
