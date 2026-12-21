# The Settings Manager's dialogs of labwc

Task 6737, item 2 of the audit of a standard desktop, gives the LENOVO's Settings Manager Keyboard, Mouse and Touchpad, Window Manager and Workspaces, which write the account's `rc.xml` and `environment` that labwc reads and have labwc read them again. [nix/desktop/labwc-settings](../../nix/desktop/labwc-settings) holds the program and its entries, [rach2-labwc-settings(1)](../../man/man1/rach2-labwc-settings.1) its page, and nix/Readme.md says how it works. The panel's layout mark now takes its names from the keymap that labwc sends, so that it follows a change of the layouts ([nix/desktop/keyboard.c](../../nix/desktop/keyboard.c)).

labwc-tweaks 0.1.0, which nixpkgs has, was read and set aside: it has no workspaces, no buttons of the title bar, no shortcuts that run a command and one page for the mouse and the touchpad together, draws with Qt's Fusion outside the Xfce theme, and has 4 of its 196 strings in Russian. Raspberry Pi OS likewise wrote its own control centre for labwc.

Proved on 21 December 2026 in QEMU on the testing host, on Rach2's x86-64 kernel, with the system of `make ARCH=x86_64 nix-desktop NIX_MODULES='[ TREE/nix/desktop/labwc-settings ]'`, module.nix's desktop with the dialogs, built at c874759a3. The proof found three faults, below; their fix, 235989f4a, ran from a copy of the program in the guest through the account's own menu entries, and the copy's SHA-256 was the committed file's. Each dialog was opened from the menu or the Settings Manager, and each setting was changed with the pointer and the keyboard, as a user does.

## The settings

| Setting | Changed | What took effect |
|---|---|---|
| Repeat | delay 600 to 192 ms, speed 25 to 50 a second | A held for 2 s in the test area gave 31 letters before, and more than the field shows after |
| Shortcut | Add, `xfce4-taskmanager`, the keys Ctrl+Alt+M | Ctrl+Alt+M opened Task Manager |
| Layouts | Add, German, found by typing its name | three Alt+Shift showed DE on the panel's mark, and the keys Y and Z typed z and y |
| Keys that change the layout | Caps Lock in place of Alt+Shift | Caps Lock moved EN to RU |
| Mouse buttons | Left-handed | the left button opened the desktop's menu; the right button chose Right-handed again |
| Mouse scrolling | natural scrolling on | the wheel turned up scrolled the menu's Settings list down to its end |
| Mouse speed | acceleration off, speed 0, then 1 | a move of 100 down from Home ended on File System at 0 and on Trash at 1 |
| Touchpad | tap to click off, natural scrolling on, scrolling along the edge | `rc.xml` has a `touchpad` device of its own beside the mouse's; QEMU has no touchpad |
| Theme | Greybird | a terminal's frame was Greybird's |
| Title bar | buttons on the left, Minimize off, Shade on | the terminal had close, maximize and shade on the left and its icon on the right |
| Focus | follows the mouse and raises | pointing at the terminal raised it and gave it the focus |
| Workspaces | six, the first named Web; then three, from the Workspaces entry | the pager showed Web 2 3 4 5 6, then Web 2 3 |
| The next login | logged out from the menu and in again | Greybird, the buttons, Web 2 3, the four layouts and Caps Lock were as set |

labwc's journal had no message about `rc.xml` or `environment`.

## Faults found and fixed

* The Command column of the shortcuts was four letters wide: PyGObject takes a keyword argument of `Gtk.TreeViewColumn()` for an attribute of the cell, so `expand=True` never reached the column. The workspaces' Name column had the same fault.
* A frame that holds a list stood in the middle of its page, with empty space above it, since a frame was packed without filling the space that its expanding list gives it.
* xkeyboard-config's layout `custom`, which is empty until the user writes its symbols, headed the list of Add.

## Pictures

In [labwc-settings/](labwc-settings/), cropped and reduced to 128 colours. All 38 pictures of the proof, whole, are in build/proof/6737 of the main clone, account toksaitov-v on the testing host.

| Picture | What it shows |
|---|---|
| `settings-manager.png` | Window Manager and Workspaces under Personal, Keyboard and Mouse and Touchpad under Hardware |
| `repeat-before.png`, `repeat-after.png` | A held for 2 s before and after the change of the repeat |
| `shortcut-added.png`, `shortcut-runs.png` | the new shortcut in the list, and Task Manager that it opened |
| `layout-german.png` | DE on the panel's mark and z y typed by the keys Y Z |
| `layout-caps-lock.png` | Caps Lock chosen, and RU on the mark after one press |
| `left-handed.png` | the desktop's menu opened by the left button |
| `natural-scrolling.png` | the menu's list scrolled to its end by the wheel turned up |
| `speed-0.png`, `speed-fast.png` | the same move ending on File System and on Trash |
| `touchpad.png` | the Touchpad page |
| `theme-greybird.png`, `buttons-left.png` | the terminal's frame in Greybird, and its buttons on the left |
| `focus-follows-mouse.png` | the terminal raised by the pointer alone |
| `workspaces.png` | six workspaces, the first named Web, on the pager |
| `next-login.png` | the desktop after the next login |

## On the LENOVO

The step is the card's trial boot under the LENOVO's lock, after the manager's go and the chat's word that the owner is not at the seat. It boots [labwc-settings/trial.nix](labwc-settings/trial.nix) beside lenovo.nix as a trial root, with the installed kernel, since the change is the userland's. That root has no Tailscale state, so a loop on MAC runs the step over the MAC's network. It takes the screen for two reboots, a login and the dialogs, and plays no sound.

The trial's files are on the testing host, account toksaitov-v, in `/home/toksaitov-v/rach2/build/trial/6737`: `root.ext2.gz`, whose image has the SHA-256 `8c568e905e3c1162257b27ca95fd0c8444f6994278f461be3fde9495332abdcd`; `generation`, `/nix/store/96hhf9c53r0nnk50nh0rcjwbair38q97-nixos-system-rach2-27.05pre-git`, which `system` keeps from the collector; `key`, root's SSH key of the trial root; and `password`, the account test's. They were built from 61da759da with `make krffs/shadow` and

```sh
NIX_ROOT_ZONE=Asia/Bishkek make ARCH=x86_64 rach2 nix-root \
    NIX_SYSTEM=build/nix/settings-trial/system \
    NIX_ROOT_IMAGE=build/nix/settings-trial/root.ext2 \
    NIX_MODULES="[ $PWD/nix/system/lenovo.nix $PWD/dev-log/92-apps/labwc-settings/trial.nix ]"
```

1. On the go, post the Lenovo notice on the issue and wait ten minutes; take `sh tools/flow/lenovo_lock.sh take '#6737'`. Before each command, and on a short clock through a long one, read `loginctl list-sessions --no-legend`, and stop as the manager's go says, keeping the lock. Read the installed release, both slots' digests against its record and that nothing is armed, as the machine skill says, and have MAC's netconsole listener run.
2. Fetch the four files to MAC, each by `ssh testing 'MSYS_NO_PATHCONV=1 wsl.exe -u toksaitov-v -- bash -s'` fed `base64 /home/toksaitov-v/rach2/build/trial/6737/FILE`, with CR and NUL stripped before the decoding; the key and the password at mode 0600, and neither written in a comment or a log. Pull the closure with `python3 tools/nix/cache.py pull -p GENERATION`. On the LENOVO, make `/data/trial/6737`, stage the closure with `nix-store --realise GENERATION --add-root /data/trial/6737/system --indirect`, send the image to `/data/trial/6737/root.ext2.gz`, write `gzip -dc` of it to `/data/trial/6737/SHA` with `dd conv=sparse`, check its SHA-256, sync, and arm `rach2-bootctl rootimage SPEC:/trial/6737/SHA` with the data partition's device path for SPEC. Check that the menu's default and the permanent root image are as before, and reboot. Commit nothing.
3. Over SSH with the trial's key, read `rach2.slot=trialroot` and the image in `/proc/cmdline`, the generation and the kernel; set `mixer vol 1` and the backlight to 1. Find the keyboard's event node by `keyboard()` of `tests/native/xfce.sh`, copy `tests/native/deskprobe.py` to `/data/trial/6737`, and at the login window type `test` and its password with `deskprobe.py keys`, as `tests/system/installed-desktop/trial.sh login` does. Read that test's UID is 19037 and its home `/data/trial/6737/home`. Run the session's commands with `deskprobe.py run PANEL_PID ...`: `grim` for the pictures, `wlrctl pointer` to move and click.
4. From the menu open the Settings Manager and its four entries, with a picture of each. In Keyboard, add German on the Layout page and require DE on the panel's mark after three Alt+Shift; choose Caps Lock and require the mark to move on Caps Lock. In Mouse and Touchpad, on the Touchpad page, read that `rc.xml` gains a `touchpad` device for tap to click, the pause while typing, natural scrolling and the speed. Find the touchpad's event node by `ID_INPUT_TOUCHPAD=1`; with the pointer on the menu's button, write one tap to that node (one finger down and up within 100 ms, as `ABS_MT_SLOT`, `ABS_MT_TRACKING_ID`, `ABS_MT_POSITION_X/Y`, `BTN_TOUCH` and `BTN_TOOL_FINGER` with `SYN_REPORT`): with tap to click on, the menu opens, and with it off, it does not. If the node refuses the write, record that and leave the tap to the owner's sitting. In Window Manager choose Greybird and the buttons on the left, and require a terminal's frame to follow; set four workspaces to three and require the pager to follow. Log out and in again and require the same. Keep the pictures, `rc.xml`, `environment` and the session's journal.
5. Copy the evidence to MAC. Reboot to the committed system, and read the release record, a new boot ID, both slots' digests, the permanent root image and nothing armed, and the normal login window. Remove `/data/trial/6737`, its pin with it, and leave the store paths to Nix's collector. Stop the netconsole listener, free `'#6737'`, record the outcome on the issue, and finish the task by its rebase, compile and merge.
