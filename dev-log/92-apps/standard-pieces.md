# The standard small pieces, proved in QEMU

The LENOVO's desktop gains Clipman's plugin and xfce4-notifyd's on the top panel, Seahorse, MenuLibre, Panel Profiles, MATE Calculator, Disk Usage Analyzer and guvcview, from `nix/desktop/standard.nix`. Proved on 2026-12-21 in QEMU under KVM on the testing host, on Rach2's x86_64 kernel from the milestone branch at 09cce4fbd, which the task does not change. Each step was done by keyboard and pointer through `tests/system/installed-desktop/run.sh`, with a picture of the screen; the pictures here are cut from those, by [crop.py](standard-pieces/crop.py).

## The systems

* The desk: `nix-build nix/system -A toplevel --arg modules "[ $PWD/nix/desktop/standard.nix $PWD/dev-log/92-apps/standard-pieces/battery.nix ]"`, whose [battery.nix](standard-pieces/battery.nix) sets the battery as `system/lenovo.nix` does, so that the panel has the LENOVO's order. `tests/system/systemd/mkdisk.sh` wrote its disk, and `test` logged in at the login window, a new account.
* The remote desk: `tests/system/rdp/clients/xfce.nix` and `standard.nix`, with the tools of `nix/rdp-server/package.nix` beside its disk, for [rdpclip.py](standard-pieces/rdpclip.py): `python3 rdpclip.py DIR tests/system/rdp/clients build/tmp`.

## The panels

Plugin 23 is Clipman, 6 the tray, 19 the volume, 22 the battery, 24 the bell and 20 the keyboard's mark. `panelWith` in `nix/desktop/default.nix` puts each plugin into the GNU root's default panel and fails the build unless it lands beside the plugin it follows or precedes.

| Panel | Top panel's plugins | Notes |
|---|---|---|
| The defaults, at the machine | 1 2 3 4 5 23 6 19 22 24 20 7 8 9 10 | a new account's, at its first login |
| The defaults, over the remote desktop | 1 2 3 4 5 23 6 19 24 20 7 8 9 10 | no battery |
| Made before: 22, 23 and 24 and their notes taken out, then a logout and a login | 1 2 3 4 5 23 6 19 22 24 20 7 8 9 10 | `panel-items` put each back and wrote `rach2-battery-item`, `rach2-clipboard-item` and `rach2-notifications-item` |
| The bell taken out by Remove in its menu, then a logout and a login | 1 2 3 4 5 23 6 19 22 20 7 8 9 10 | the removal holds |

The right end of the top panel, in the first, third and fourth rows' order:

![The panel of a new account, of an older one after panel-items, and after the bell's removal](standard-pieces/panels.png)

## Clipman

* Two lines copied in Mousepad: Clipman lists both.

  ![Clipman's menu with the two lines](standard-pieces/clipman.png)

* A file copied and pasted in Thunar, with Clipman running: the file was pasted, and Clipman listed its path. Under Wayland Clipman reads each text selection through wlr-data-control and then offers the text as the clipboard's owner; wlroots refuses that offer as older than the selection, so the program that copied keeps the clipboard with all its formats.
* A click on the older entry, then Ctrl+V in Mousepad: the older line was pasted.
* Disable, in the menu of a right click, checked, then a line copied: the icon dims, and the line is not in the history. The entry with the pointer's icon at the top of the menu is the primary selection, the text selected in Mousepad, which Clipman shows above a separator and outside the history (`panel-plugin/menu.c`).

  ![Clipman's menu while Disable is checked](standard-pieces/disabled.png)

* Clear history: a question, then History is empty.
* Clipman's settings show Remember history off. `/plugins/clipman/settings/save-on-quit` is false from the system's defaults, and the account has no `~/.cache/xfce4/clipman`.
* Over the remote desktop, `rdpclip.py`: Clipman's library was in the remote panel, text was copied both ways twice, the editor copied and pasted the client's text, and the clipboard's pictures and files passed as `check.py` has them, the 32 MiB picture and the lists of 10001 and 10002 files refused.

## The bell

* Do not disturb switched on in the bell's menu, then `gdbus call ... org.freedesktop.Notifications.Notify` with the summary "Lecture at ten": no popup, the bell crossed out, and the menu lists the notification, Held by Do Not Disturb. With Do not disturb off, the next showed as a popup.

  ![The bell's menu with the held notification](standard-pieces/held.png)

## The programs

Each started from the Whisker Menu by its name and Enter.

* Passwords and Keys: the Login keyring, unlocked.

  ![Seahorse](standard-pieces/seahorse.png)

* Menu Editor: MenuLibre opened with a warning that three entries were invalid, GTK's demonstrations, which the Xfce module's `gtk3.out` brings without their programs. `menulibre-menu-validate`, MenuLibre's check, run against the system's path, listed the three; with them taken out of the system's path it lists none.
* Panel Profiles: the panels saved as `mine`, Clipman removed, `mine` applied: plugin 23 was back, and the panel restarted.

  ![Panel Profiles with mine](standard-pieces/panel-profiles.png)

* MATE Calculator: 12 x 7 = 84.

  ![MATE Calculator](standard-pieces/calculator.png)

* Disk Usage Analyzer: it scanned the home directory.

  ![Disk Usage Analyzer](standard-pieces/baobab.png)

* guvcview: "no video device (/dev/video0) found", since QEMU has no camera. The camera is proved on the LENOVO's trial boot.

  ![guvcview without a camera](standard-pieces/guvcview.png)

* The Settings Manager lists Clipboard Manager Settings, Menu Editor, Notifications and Panel Profiles under Personal, and the menu's search for Clipboard finds Clipboard Manager Settings alone.

  ![The Settings Manager](standard-pieces/settings.png)

## On the LENOVO

The camera and the panel on the machine's own hardware wait for a trial root: `nix/system/lenovo.nix` with [trial.nix](standard-pieces/trial.nix), whose `test` and `desktop` have ids and homes of the trial's own under `/data/trial/6739`, booted once by `rach2-bootctl rootimage` with the installed kernel. `trial.sh PASSWORD login` of `tests/system/installed-desktop` logs `test` in at the login window, and [lenovo.sh](standard-pieces/lenovo.sh) checks, each step by what the machine counts and a picture: the panel's plugins, their libraries in the panel and the notes; two copies and Clipman's menu; a notification held under Do not disturb in the log and one shown after it kept out of it; guvcview with `/dev/video0` open and its windows; MenuLibre's check of the menu's entries; a window of each of Seahorse, MenuLibre, Panel Profiles, MATE Calculator and Disk Usage Analyzer; and no failed unit. Its rehearsal in QEMU, on the system of `standard.nix`, `no-sleep.nix`, `battery.nix` and `trial.nix` less its containers line, which only lenovo.nix's imports define, passed every step but the camera's, since QEMU has none. The menu of `xfce4-popup-clipman` takes no key of wtype's while it holds its grab, so the script closes it by Escape on the keyboard's event device, as `tests/native/xfce.sh` finds it.
