# Wi-Fi on the installed system

The installed NixOS system joins Wi-Fi networks on `wlan0` with the networks the GNU root already knows, read in place from the GNU root's own file, and with networks added on this system. dhcpcd takes the address. The cable's route wins while the cable has a lease, and the Wi-Fi's takes over when the cable is pulled, without a restart. No unit waits for a network at boot.

## Use

`nix/system/lenovo.nix` imports the module, so a release installs it. A machine on an older release takes the file as it is: copy `default.nix` to `/etc/nixos/wifi.nix`, add `./wifi.nix` to the `imports` of `/etc/nixos/configuration.nix`, and switch as [the installed system](../Readme.md) says. Take that line and the file out again once the release has the module, since the two copies would define the service twice.

The service is `rach2-wifi`, which starts only where the kernel made `wlan0`, and its log is in `journalctl -u rach2-wifi`. As root, `wpa_cli -p /run/wpa_supplicant -i wlan0 status` shows the network joined. wifi(1) joins, lists and forgets networks through the same socket. The GNU root's own copy runs from the mount below, `/run/rach2-wifi/gnu/bin/wifi`, since it is a static program.

## Interfaces

* `/dev/disk0p3`, the GNU root's partition, is mounted read only, `nosuid` and `nodev`, at `/run/rach2-wifi/gnu`. `/run/rach2-wifi` is mode 0700, so only root reaches it. The mount is made when the service starts and removed when it stops.
* `/run/rach2-wifi/gnu/etc/wpa_supplicant/wlan0.conf` is the GNU root's file of networks. wpa_supplicant reads it with `-I`, marks each of its networks read only, and never writes one back (`wpa_supplicant/config_file.c` of 2.12). The file is not copied anywhere, the Nix store included, and nothing prints it.
* `/var/lib/rach2-wifi/wlan0.conf`, mode 0600, holds this system's own networks. It is wpa_supplicant's `-c` file, which `SAVE_CONFIG` rewrites, and it starts as `ctrl_interface=/run/wpa_supplicant` and `update_config=1`. A [root built in memory](../Readme.md#the-root-in-memory) keeps the directory.
* The control socket is `/run/wpa_supplicant/wlan0`. The GNU root's file names its directory `/var/run/wpa_supplicant`, which is the same directory here. NixOS's `wpa_cli` binds its own socket in `/run/wpa_supplicant/client`, which the service makes, and looks for the daemon's in `/run/wpa_supplicant/control` unless given `-p`.
* dhcpcd gives `eth0` metric 100 and `wlan0` metric 600. Rach2 takes, among routes of equal prefix, the lowest metric ([network](../../rach2/sys/network/Readme.md)), so a default route over the cable wins. When the cable loses carrier, dhcpcd drops its lease, and the Wi-Fi's default route is left. `networking.dhcpcd.wait` is `background`.

## Design

The service runs NixOS's `wpa_supplicant` from the pinned nixpkgs as `wpa_supplicant -D nl80211 -i wlan0 -c OWN -I THEIRS`. It does not use NixOS's `networking.wireless` for three reasons. That module waits for udev's device unit of `wlan0`, and the kernel creates `wlan0` itself at boot. It runs the daemon in a sandbox of bind mounts and system call filters. It also gives the file of networks added at run time mode 0664, which every user can read. When the partition is missing or does not mount, the service logs `rach2-wifi: ...: not readable` and runs with this system's networks alone. When the daemon ends, systemd starts it again 10 s later.

The radio is the Lenovo's QCA9565 under [Rach2's ath9k](../../rach2/sys/network/driver/ath9k/Readme.md), built into the kernel. The chip has no firmware and the kernel loads no regulatory database, so the system needs no firmware package.

NixOS's wpa_supplicant 2.12 is the GNU root's version, built with more of its options: P2P, AP, mesh, TDLS, fast transition, WNM, Hotspot 2.0, D-Bus and smart cards. Rach2's nl80211 offers a station alone, so wpa_supplicant leaves P2P, AP and mesh off. The kernel refuses three requests that wpa_supplicant makes and does without: the PMKSA flush, the signal monitor that bgscan asks for, so bgscan scans on its timer alone, and rekey offload.

## Limits

* `wifi status` cannot say why a join failed, since this system has no `/var/log/services`. `journalctl -u rach2-wifi` has wpa_supplicant's own messages.
* A network added here is not seen by the GNU root, and one added there is seen here only from the service's next start, such as `systemctl restart rach2-wifi`.

## Tests

The module was tried in QEMU on 2026-12-17. A Rach2 station with a `wsim` radio was relayed to the Linux AP guest of [tests/system/wifi](../../tests/system/wifi/Readme.md), and NixOS's own wpa_supplicant 2.12 ran there as the service runs it. It joined WPA2-PSK, and udhcpc took a lease over wlan0. A scan listed the three access points. `SAVE_CONFIG` left the networks read through `-I` out of the file it wrote. wifi(1) reported the network in use, and a disconnect and a reconnect joined again.
