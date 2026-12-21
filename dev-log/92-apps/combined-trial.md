# The combined trial of the screen lock, the settings dialogs, removable media and the small pieces

Task 6751 puts the screen lock, the Settings Manager's dialogs of labwc, removable media and the standard desktop's small pieces on the milestone branch together, and builds one LENOVO trial root of that head, which the manager boots once from MAC over the LAN and checks with one script, [checks.sh](combined-trial/checks.sh). The trial keeps the installed release's network. Built and rehearsed on 2026-12-22 on the testing host, in QEMU under KVM; the trial on the LENOVO is the manager's.

## The merge

The four tasks went onto `milestone/92-apps-rdpfix` one after another, each replayed without its merges, built as the full LENOVO generation and pushed: the screen lock at 73a675f7e, the settings dialogs at 440f9d1d6, removable media at 516f849b5 and the small pieces at 2ab621cc3. Each met the one before it in the imports and the header of `nix/system/lenovo.nix` and in the paragraphs and the defaults of `nix/Readme.md`, where both sides stand. The panel's items of the small pieces met the screen lock's Lock Screen and the sleep states' setting in `nix/desktop/default.nix`, where all three stand.

## The network

The milestone's LENOVO system runs NetworkManager, whose safe switch from the release's `rach2-wifi` is not yet proved. The trial has the release's network by two modules of its own, which follow `nix/system/lenovo.nix` in `NIX_MODULES`:

* [wifi.nix](combined-trial/wifi.nix) is master's `nix/wifi/default.nix`, the release's `rach2-wifi` service and dhcpcd, with nixpkgs' `wpa_supplicant`, which the overlay of `nix/network` patches already.
* [trial.nix](combined-trial/trial.nix) turns NetworkManager off and dhcpcd on with `lib.mkForce` and hides the network applet's autostart entry. Its `test` and `desktop` have ids 19051 and 19052 and homes under `/data/trial/combined/home`, and Docker and containerd keep their state under `/data/trial/combined/containers`. It adds grim, Python, wl-clipboard, wlrctl and wtype for the checks.

The generation starts `rach2-wifi.service` and `dhcpcd.service` from `multi-user.target` and has no NetworkManager unit but the disabled `NetworkManager-wait-online.service`. The milestone's reachability check of a NetworkManager trial, `nix/activation/network-trial.nix`, applies only where NetworkManager is on.

## The root

On the testing host, in the clone of the team account toksaitov-d, with this task's changes on the milestone branch; the commit that adds this record evaluates to the same generation, as the task's last comment says.

```
make ARCH=x86_64 krffs/shadow krffs/test_authorized_keys
NIX_ROOT_ZONE=Asia/Bishkek make ARCH=x86_64 rach2 nix-root \
    NIX_SYSTEM=build/nix/combined-trial/system \
    NIX_ROOT_IMAGE=build/nix/combined-trial/root.ext2 \
    NIX_MODULES='[ ./nix/system/lenovo.nix ./dev-log/92-apps/combined-trial/wifi.nix ./dev-log/92-apps/combined-trial/trial.nix ]'
```

* Generation: `/nix/store/rah28ppqsb23wfzwxi8cprw1ba8hi29a-nixos-system-rach2-27.05pre-git`.
* Image: `/home/toksaitov-d/rach2/build/runs/6751-combined-trial/root.ext2.gz`, 4,197,387 bytes, a 4 GiB ext2 volume, whose uncompressed SHA-256 is `8a8626af5e690634dfbda388e90c653ab9b7cbcf5cb140b0dbad10c263d44cd2`.
* Beside it: `root.sha256`, `generation`, `commit`, a garbage collector's root `system` that keeps the generation's closure in the host's store, the four files of the checks, and the trial's root key `rach2_demo_ed25519` and test's password `rach2_test_password`, both mode 0600, which the image's `krffs` files were made from.

The trial takes the installed kernel, as the screen lock's trial did: none of the five changes touches the kernel or nix-init.

## The checks

[checks.sh](combined-trial/checks.sh) runs as root over SSH on the trial, at the login window. It logs `test` in by the keyboard, as `tests/system/installed-desktop/trial.sh login` does, and prints one line for each check, `PASS CHECK: WHAT` or `FAIL CHECK: WHY`, each naming the picture, by grim, that shows it. Each program a check starts it ends, and each setting it changes it puts back, but the windows' theme. [probe.py](combined-trial/probe.py) does what its shell and `tests/native/deskprobe.py` cannot: the keyboard's repeat and layouts and the workspaces as labwc gives them to a client, a tap on the touchpad's event device, a password typed from standard input, a short MP3 with a title, and labwc's settings changed by the dialogs' own code. To run it, make `/data/trial/combined/run` mode 0755 on the trial, put there mode 0644 `checks.sh`, `probe.py`, `tests/native/deskprobe.py` and `tests/system/installed-desktop/trial.sh`, and run

```
ssh -i rach2_demo_ed25519 root@TRIAL 'sh /data/trial/combined/run/checks.sh /data/trial/combined' < rach2_test_password
```

* quiet, system, network: backlight and volume at 1, the trial's slot, generation and account, the keyboard and the touchpad found, dhcpcd running, the default route and no NetworkManager.
* login, settings-manager: the login by the keyboard; the Settings Manager with its six dialogs.
* lock-settings, lock-idle, lock-wrong, lock-right, lock-menu: the screen saver's dialog; a lock after a minute idle, inactive at 30 s; a wrong password leaves the screen locked; the right one unlocks it; Lock Screen of the menu, `xflock4`, locks, and the password unlocks it.
* keyboard, mouse, windows, workspaces: a change in each dialog reaches labwc: the repeat and a German layout, shown on the panel's mark; tap to click on and off on the touchpad; the Greybird theme and the buttons on the left, with labwc reconfigured and not restarted; the workspaces renamed and back.
* volman, protected, usb, archive, audio-tags: thunar-volman's settings; the internal disk and Rach2's own drives hidden from udisks2; an ordinary USB drive mounted read only, read and unmounted only when one is plugged in already, or else udisks2's list of drives; Create Archive and Extract Here of Thunar; the Audio tab of an MP3's properties.
* panel, clipboard, do-not-disturb: the panel's plugins with Clipman, the battery and the bell loaded and no sleep state anywhere; two copies in Clipman's history; a notification held under Do not disturb and one shown after it.
* seahorse, menulibre, xfce4-panel-profiles, mate-calc, baobab, guvcview: each started from the Whisker Menu's search, guvcview with the camera open; camera.png shows the room and stays off the repository.
* healthy: no failed unit and no window left open.

## The rehearsal in QEMU

The checks ran in QEMU under KVM on the testing host, on a generation of `nix/desktop`'s `labwc-settings`, `no-sleep.nix`, `removable-media.nix`, `screensaver.nix` and `standard.nix` with `trial.nix` less its containers line, which only `lenovo.nix`'s imports define, at the head before the last rebase, whose `nix` was the same. 27 lines passed; `mouse` failed for want of a touchpad and `guvcview` for want of a camera, which QEMU lacks. prompt.png shows the unlock dialog, layout.png DE on the panel's mark and clipman.png Clipman's menu with the two lines.

## The screen saver's end under the lock

The first rehearsal left the screen locked by the script's own mistake, and its later checks ran under the lock. At the clipboard's check the screen saver ended, with "Error reading events from display: Invalid argument", and the screen stayed locked and black, with no dialog, until a reboot. It ended again on two more boots, the second under `WAYLAND_DEBUG=1`, each time under the lock after an unlock dialog that ended, a second dialog with a wrong password, and copies by `wl-copy`. The saver's last lines in the trace were

```
discarded [unknown]#74.[event 0](0 fd, 12 byte)
discarded [unknown]#4278190093.[event 0](0 fd, 24 byte)
...
discarded [unknown]#74.[event 5](0 fd, 12 byte)
Gdk-Message: 23:57:17.605: Error reading events from display: Invalid argument
```

Device 74 was the data device that libwlembed, the compositor inside the saver that shows its unlock dialog, had opened in labwc for the first dialog. When that dialog ended, libwlembed freed it without `release`, so labwc went on sending it each new selection, a new offer and its types. libwayland drops the events of an unknown object, the new offer's id among them, and once the dropped id was the next of the server's range, the saver's next new object failed. The fault is in [upstream.md](upstream.md#libwlembed-leaves-an-ended-clients-data-device-open-in-the-compositor). `nix/desktop/libwlembed-release-data-device.patch` has libwlembed send `release`; with it, under the trace, a first dialog ended by Escape, six copies, a second dialog with a wrong password and six more copies: the saver sent `wl_data_device#74.release()` when the first dialog ended, no event reached a dead device, and the saver lived through every copy.

## The trial on the LENOVO

Run by the manager from MAC over the LAN on 2026-12-22, 02:46 to 03:00 (UTC+6), on the installed release 1687f4b54 and its kernel. The 123 store paths of the generation that the LENOVO lacked, 109 MB, were imported with `nix-store --import` from the testing host's store and pinned at `/data/trial/combined/system`; `nix-store --verify-path` passed for the whole closure. The image's SHA-256 was checked after the copy, and `bootctl rootimage /dev/disk0p6:/trial/combined/SHA` armed it for one boot. The trial booted with `rach2.slot=trialroot` and the generation above.

28 of the 29 lines passed, `healthy` among them. `guvcview` failed by the check alone: guvcview showed the camera's picture at 30.01 frames a second (camera.png, kept on MAC), but the check looked for a process named `guvcview` with `pgrep -x`, and Nix's wrapper runs it as `.guvcview-wrapped`, as menulibre's line shows for its own program. The check now finds it with `pgrep -f`. No USB drive was plugged in, so `usb` read udisks2's list, as the checks say.

The next boot returned to the installed root: a new boot ID, `rach2.slot=candidate`, the release 1687f4b54, the permanent root image as before, nothing armed, no failed unit and the login window. `/data/trial/combined` and its pin were removed; the imported paths are left to Nix's collector.
