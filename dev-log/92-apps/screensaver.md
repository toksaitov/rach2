# Xfce's screen locker

Task 6736 builds Xfce Screensaver 4.20.2 with Wayland support for the Lenovo's desktop. Nixpkgs makes its X11 build, since Wayland support is disabled by default in the program's Meson options. The new build takes its idle events and locks the session through the compositor, and authenticates the account by the NixOS PAM service. Xfce's session and power managers use the locker through its D-Bus interface. The settings entry and its defaults are the program's own.

## QEMU

On 21 December the Wayland build and the generation of `nix/system/lenovo.nix` at e3c0f6d703 both built on WSL. The kernel at d4fe89daa1, then the milestone head, and a smaller desktop generation with the same screensaver module booted in QEMU. `tests/system/installed-desktop/run.sh` drove the account's desktop by the keyboard and pointer. The test account's password was set with chpasswd in the disposable guest, since the fresh build copy had no krffs/shadow when its first disk was made.

* [Settings Manager](screensaver/settings.png) showed Xfce Screensaver. The saver was enabled, with five minutes of idle and lock on activation.
* In its dialog the idle time was changed to one minute. At 22:41:09 and 22:41:39 (UTC+6) the command `xfce4-screensaver-command --query` said inactive. At 22:42:15 it said active. A key brought up [the password prompt](screensaver/locked.png). A wrong password left the locker active and the correct one made it inactive.
* The lock icon in the Whisker Menu locked the desktop. The correct password unlocked it again.
* The [Power Manager's System tab](screensaver/power.png) showed the sleep-lock setting. Clearing and setting it changed both Xfce's `/lock/sleep-activation` and Power Manager's `/xfce4-power-manager/lock-screen-suspend-hibernate` to false and then true.
* The dialog's idle time was changed to two minutes. At 22:44:17 and 22:45:23 the locker was inactive. At 22:46:23 it was active. The password restored the desktop.
* `systemctl suspend` froze the guest. A key ended the freeze, as the kernel's log and systemd-suspend.service recorded. The screensaver was active and [asked for the password](screensaver/resume.png). A second boot repeated the suspend and key wake, then accepted the account password and made the saver inactive. Both QEMU boots ended with the guest powering off.

The pictures of every step and the serial log are kept in `build/lock-proof` of the testing host's task build copy. The trial on the Lenovo passed on 22 December at 22:22 (UTC+6), on a trial boot of the kernel `5a2a9b70ff62` with the release's system, by `release-system/lockcheck.py`: its six steps took 29 s, the prompt came 1.0 and 1.1 s after a client of another size began, and a wrong password was refused. It locked a remote desktop of the check's own account; the laptop's own screen was not part of it.
