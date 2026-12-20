# The GNU root's desktop programs

The module gives the installed system's desktop the programs of the demo system's menu that its own modules lack, each run from the GNU root by [the GNU root's launcher](../gnu), with its menu entry: Chromium, SuperTuxKart, 0 A.D., Crysis's `crysis.sh`, glmark2 and vkcube. They are the builds the GNU root installs, which wrote the owner's settings on the demo system, so a program finds its settings in the home as that system left them. The terminal programs of the root's `/opt`, htop and Vim come from other modules.

## Use

Open a program from the menu, where its entry is in the same place as on the GNU root's Xfce: Chromium under Internet, SuperTuxKart, 0 A.D. and Crysis under Games, glmark2 under System, vkcube under Graphics. From a shell, each runs by the name above with the same arguments as on the GNU root, such as `crysis.sh verify`.

A program runs only while the GNU root is mounted at `/run/rach2-gnu`; otherwise its launcher says so in a notice and exits. Crysis plays the copy installed at `/data/crysis`, which `crysis.sh install` makes ([rach2-game(1)](../../../man/man1/rach2-game.1)); without it the menu's entry shows its error window.

## Design

Each entry of `rach2.apps` names the program's path in the GNU root, `/usr/bin/NAME` or `/usr/games/NAME`, and `rach2.gnu.program` makes its launcher. A menu entry is the GNU root's own, with its name, categories and types; its icon is the file of the root's icon theme, by its path under `/run/rach2-gnu`, since the system's theme has none of them.

## Limits

* A program runs in the GNU root's file system as the user alone, so it sees root and every other account as `nobody`.
* The menu shows a program's icon only while the GNU root is mounted.
* Chromium, ended by a signal, offers to restore its pages at its next start, as it does after any end it did not make itself.
