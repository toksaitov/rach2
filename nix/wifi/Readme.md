# Wi-Fi on the installed system

The installed NixOS system joins Wi-Fi networks on `wlan0` with the networks the GNU root already knows, read in place from the GNU root's own file, and with networks added on this system. dhcpcd takes the address. The cable's route wins while the cable has a lease, and the Wi-Fi's takes over when the cable is pulled, without a restart. No unit waits for a network at boot. The GNU root's Wi-Fi window, which [window.nix](window.nix) adds, lets an account at the machine's own screen join and forget networks with no password of root's.

## Use

`nix/system/lenovo.nix` imports the module, so a release installs it. A machine on an older release takes the file as it is: copy `default.nix` to `/etc/nixos/wifi.nix`, add `./wifi.nix` to the `imports` of `/etc/nixos/configuration.nix`, and switch as [the installed system](../Readme.md) says. Take that line and the file out again once the release has the module, since the two copies would define the service twice.

The service is `rach2-wifi`, which starts only where the kernel made `wlan0`, and its log is in `journalctl -u rach2-wifi`. As root, `wpa_cli -p /run/wpa_supplicant -i wlan0 status` shows the network joined. As root, [wifi(1)](../../man/man1/wifi.1), which window.nix puts on every account's path, joins, lists and forgets networks through the same socket; so does the GNU root's own copy, a static program, from the mount below, `/run/rach2-wifi/gnu/bin/wifi`.

[first-start.sh](first-start.sh), run as root on the machine, for one over SSH as `ssh root@LENOVO sh -s < nix/wifi/first-start.sh`, checks the module at a first start. It prints `ok` or `not ok` with the reason for each of five checks: the radio is there with its driver up; wpa_supplicant has joined a known network by itself and wlan0 has an address, which it waits 90 seconds for (`RACH2_WIFI_WAIT`); the cable's default route has the lowest metric (`RACH2_WIFI_CABLE`, `eth0` by default); the window's helper returns the window's list; and the helper refuses the ordinary account `test` outside the screen. It reads no passphrase, prints no network's name or address, withholding any line that would, and always ends with status 0. The window asks as the account at the screen, which the helper serves only from the active local session on seat0; over SSH there is none, so the check asks as root, which the helper serves as it always does, and changes neither the helper nor its policy.

The Wi-Fi window, [rach2-wifi(1)](../../man/man1/rach2-wifi.1), opens from the top panel's Wi-Fi button, before the keyboard's mark, and from the Settings Manager. It lists the networks in range with their signal and protection, marks the one in use and the known ones, joins the one chosen, asking the passphrase of a new one, says why a join failed, as a passphrase the network refused, and forgets a known network; it speaks the session's English, Russian or Kyrgyz. Any account logged in at the machine's own screen uses it; a session over SSH or the remote desktop cannot, and the remote desktop's panel has no Wi-Fi button. A new enterprise network is joined once from a terminal, as root, with `wifi connect`, which asks the identity and the trust of the server's certificate; the window then joins it as any known one.

## Interfaces

* `/dev/disk0p3`, the GNU root's partition, is mounted read only, `nosuid` and `nodev`, at `/run/rach2-wifi/gnu`. `/run/rach2-wifi` is mode 0700, so only root reaches it. The mount is made when the service starts and removed when it stops.
* `/run/rach2-wifi/gnu/etc/wpa_supplicant/wlan0.conf` is the GNU root's file of networks. wpa_supplicant reads it with `-I`, marks each of its networks read only, and never writes one back (`wpa_supplicant/config_file.c` of 2.12). The file is not copied anywhere, the Nix store included, and nothing prints it.
* `/var/lib/rach2-wifi/wlan0.conf`, mode 0600, holds this system's own networks. It is wpa_supplicant's `-c` file, which `SAVE_CONFIG` rewrites, and it starts as `ctrl_interface=/run/wpa_supplicant` and `update_config=1`. A [root built in memory](../Readme.md#the-root-in-memory) keeps the directory.
* The control socket is `/run/wpa_supplicant/wlan0`. The GNU root's file names its directory `/var/run/wpa_supplicant`, which is the same directory here. NixOS's `wpa_cli` binds its own socket in `/run/wpa_supplicant/client`, which the service makes, and looks for the daemon's in `/run/wpa_supplicant/control` unless given `-p`.
* `org.rach2.Desktop` on the system bus, the GNU root's name, serves the interface `org.rach2.Desktop.Wifi` at `/org/rach2/Desktop`: `Scan`, `List`, `Status`, `Connect(name, passphrase)` and `Forget(name)`, each of which returns whether wifi(1) succeeded and what it printed. [org.rach2.Desktop.conf](org.rach2.Desktop.conf) lets any account call the interface and only root own the name; the bus starts `rach2-wifi-helper.service` to own it at the first call.
* dhcpcd gives `eth0` metric 100 and `wlan0` metric 600. Rach2 takes, among routes of equal prefix, the lowest metric ([network](../../rach2/sys/network/Readme.md)), so a default route over the cable wins. When the cable loses carrier, dhcpcd drops its lease, and the Wi-Fi's default route is left. `networking.dhcpcd.wait` is `background`.

## Design

The service runs `wpa_supplicant` from the pinned nixpkgs as `wpa_supplicant -D nl80211 -i wlan0 -c OWN -I THEIRS`. It does not use NixOS's `networking.wireless` for three reasons. That module waits for udev's device unit of `wlan0`, and the kernel creates `wlan0` itself at boot. It runs the daemon in a sandbox of bind mounts and system call filters. It also gives the file of networks added at run time mode 0664, which every user can read. When the partition is missing or does not mount, the service logs `rach2-wifi: ...: not readable` and runs with this system's networks alone. When the daemon ends, systemd starts it again 10 s later.

The radio is the Lenovo's QCA9565 under [Rach2's ath9k](../../rach2/sys/network/driver/ath9k/Readme.md), built into the kernel. The chip has no firmware and the kernel loads no regulatory database, so the system needs no firmware package.

The module changes one condition of nixpkgs' wpa_supplicant 2.12, which would otherwise stop trying when it selects again the access point that just failed; [vendor/hostap](../../vendor/hostap/Readme.md#local-changes) has the reason and the same change as a patch.

NixOS's wpa_supplicant 2.12 is the GNU root's version, built with more of its options: P2P, AP, mesh, TDLS, fast transition, WNM, Hotspot 2.0, D-Bus and smart cards. Rach2's nl80211 offers a station alone, so wpa_supplicant leaves P2P, AP and mesh off. The kernel refuses three requests that wpa_supplicant makes and does without: the PMKSA flush, the signal monitor that bgscan asks for, so bgscan scans on its timer alone, and rekey offload.

### The window

The window is the GNU root's, `vendor/gnu/desktop/root/usr/bin/rach2-wifi`, run by the store's Python with GTK's libraries. It runs no command itself: it calls `org.rach2.Desktop.Wifi`, as on the GNU root, and shows in its own words what wifi(1) answers. The name's owner is `rach2-wifi-helper`, [helper.py](helper.py), which stays once started. It answers root, and an account whose process is at the screen: the logind session of the process, or, for a process outside any session, such as a service of the user's, the account's graphical session, as polkit takes it, must be the active one on seat0, local, of class `user` and the caller's own. A login over SSH, a `su` from it and a remote desktop's session are in sessions with no seat, and are refused, which the helper's journal records. The helper runs `wifi` with the command's words, a passphrase on its standard input alone, and returns what it printed; nothing it is given goes to a log. `wifi` is Rach2's `utils/wifi.c` built against glibc; it reads no log of wpa_supplicant's.

window.nix sets `rach2.desktop.wifi`, by which the [desktop](../Readme.md#languages-and-keyboards) puts the Wi-Fi button on the panel of a session at the machine.

## Limits

* `wifi status` cannot say why a join failed, since this system has no `/var/log/services`. `journalctl -u rach2-wifi` has wpa_supplicant's own messages.
* The window joins a new enterprise network only once root has joined it with `wifi connect`.
* A network of the GNU root's file that the window forgets is forgotten until the service's next start, which reads that file again.
* A network added here is not seen by the GNU root, and one added there is seen here only from the service's next start, such as `systemctl restart rach2-wifi`.

## Tests

The module was tried in QEMU on 2026-12-17. A Rach2 station with a `wsim` radio was relayed to the Linux AP guest of [tests/system/wifi](../../tests/system/wifi/Readme.md), and NixOS's own wpa_supplicant 2.12 ran there as the service runs it. It joined WPA2-PSK, and udhcpc took a lease over wlan0. A scan listed the three access points. `SAVE_CONFIG` left the networks read through `-I` out of the file it wrote. wifi(1) reported the network in use, and a disconnect and a reconnect joined again.

The window was tried on 2026-12-17 in the reference, on Linux's simulated radios of [hwsim.nix](hwsim.nix): three radios, the station's wlan0 and two access points, `rach2-net`, WPA2 with the passphrase `rach2-net-psk`, and `rach2-cafe`, open. The reference has no `rach2.root`, so it takes a copy of default.nix without its `rach2.root.keep`: `sh nix/reference/run.sh start nix/wifi/hwsim.nix nix/wifi/window.nix COPY`, then `click` on the panel's Wi-Fi button, `type` a passphrase and `shot`, and `ssh` to call the helper as root and, through `su`, as an account that it must refuse. The window joined both networks, in English, Russian and Kyrgyz, reported a wrong passphrase as refused, forgot a network, and rejoined the one kept after a restart; no passphrase was in the journal, `/var/log`, `/run` or `/tmp`. On the Rach2 kernel in QEMU, with no radio, the panel's button opened the window for the account at the screen, which the helper served, and refused the same account through `su` from SSH.
