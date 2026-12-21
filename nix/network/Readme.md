# The network of the installed system

NetworkManager manages the cable, `eth0`, and the Wi-Fi, `wlan0`, of the installed NixOS system, with wpa_supplicant for Wi-Fi, which it drives over D-Bus. The cable takes an address by DHCP as soon as it has a link, the Wi-Fi joins the best known network in range, and the cable's default route wins while the cable is connected. An account at the machine's screen joins and forgets networks with the network applet in the panel's tray, and edits a connection in the connection editor, which the menu and the Settings Manager list; root does the same with `nmcli`. Before NetworkManager starts, `rach2-wifi-import` gives it, as its connections, the Wi-Fi networks known before it, each once. No unit waits for a network at boot.

## Use

`nix/system/lenovo.nix` imports the module, so a release installs it.

The applet, `nm-applet`, is the network's icon in the top panel's tray, before the volume, which shows the connection in use, wired or Wi-Fi with its signal. A click opens its menu, which lists the cable and each Wi-Fi network in range, the known ones marked, and joins the one chosen, asking the passphrase of a new one; Edit Connections opens the editor. Advanced Network Configuration, under Settings in the menu and under Hardware in the Settings Manager, is the same editor, `nm-connection-editor`, in which a connection's addresses, DNS, routes, Wi-Fi security, enterprise identity and CA certificate are set. A session over the remote desktop has no applet; the editor opens there too.

The owner's account is in the group `networkmanager`, which polkit lets do everything NetworkManager offers, with no password asked: join, forget and change any network, the machine's among them. Any other account at the machine's screen joins a network for itself alone without a password, and is asked an administrator's password, by polkit's agent in its session, to change a connection of the machine's.

As root:

```sh
nmcli device status                         # eth0, wlan0 and what they joined
nmcli device wifi list                      # the networks in range
nmcli device wifi connect NAME --ask        # join one, asking its passphrase
nmcli connection show                       # the known networks
nmcli connection delete NAME                # forget one
journalctl -u NetworkManager -u wpa_supplicant
```

A connection is a keyfile in `/etc/NetworkManager/system-connections`, mode 0600, which only root reads. The system has neither the GNU root's [wifi(1)](../../man/man1/wifi.1), which would change wpa_supplicant's networks behind NetworkManager, nor its Wi-Fi window, [rach2-wifi(1)](../../man/man1/rach2-wifi.1).

[nm-import.nix](nm-import.nix), which `nix/system/lenovo.nix` imports, gives NetworkManager the networks that the GNU root's `wifi connect` and Wi-Fi window and the generations before NetworkManager saved, the university's with its certificate's pin among them, which NetworkManager then joins with nothing entered again, as [below](#the-import-of-wpa_supplicants-networks). It runs before each start of NetworkManager and writes only a network that it has not written before. `journalctl -u rach2-wifi-import` has its report: the count of networks imported, imported before and not imported, and, for each of the last, its place in its file and the reason.

## Interfaces

* `networking.networkmanager` of NixOS, with `dhcp=internal`: NetworkManager's own DHCP client, on the cable and the Wi-Fi.
* `keep-configuration=no` under `[device]`: NetworkManager applies its own connection, DHCP among it, to each card it manages, whatever the card had when it started. Rach2 brings each card up as it probes it, for netconsole, so the card already has its IPv6 link-local address, which NetworkManager would otherwise take as a setup made outside it and leave alone.
* Wi-Fi's backend is wpa_supplicant 2.12, as NixOS's `networking.wireless` runs it for NetworkManager: `wpa_supplicant.service`, which D-Bus also starts as `fi.w1.wpa_supplicant1`, with no interface of its own, so that NetworkManager alone adds `wlan0` to it and says what it joins.
* MAC addresses are the cards' own: `wifi.scan-rand-mac-address=false`, and `preserve` for the address of a Wi-Fi or a wired connection.
* `tailscale0`, `docker0`, `br-*`, `veth*` and `lo` are unmanaged, and stay with Tailscale, Docker and the kernel.
* The default route's metric is 100 on `eth0` and 600 on `wlan0`, by `[connection-eth0]` and `[connection-wlan0]` of `NetworkManager.conf`, for every connection on the card that sets no metric of its own. Rach2 takes, among routes of equal prefix, the lowest metric ([network](../../rach2/sys/network/Readme.md)), so a default route over the cable wins, and the Wi-Fi's is left once NetworkManager takes the cable's address away after the cable is pulled.
* DNS goes through openresolv: NetworkManager gives `resolvconf(8)` its servers as the interface `NetworkManager` (`rc-manager=resolvconf`). tailscaled adds its own as `tailscale0` with `-x`, which hides the others while it runs, and reads NetworkManager's as the servers for names outside the tailnet ([Tailscale](../tailscale/Readme.md)).
* `NetworkManager-wait-online.service` is masked, so `network-online.target`, which Docker's unit wants, is reached at once. ModemManager does not run.
* `/etc/xdg/rach2-xfce/autostart/nm-applet.desktop` starts `nm-applet --indicator` in each Xfce session at the machine, in place of the package's entry of that name in `/etc/xdg/autostart`. `/etc/xdg/rach2-xfce-remote/autostart/nm-applet.desktop`, which the remote desktop's session reads first, hides it there.
* The module sets `rach2.desktop.networkTray`, by which the [desktop](../Readme.md#languages-and-keyboards) gives a panel made before it the tray in place of the Wi-Fi window's button.
* A root in memory keeps `/etc/NetworkManager/system-connections` and `/var/lib/NetworkManager`, the leases and the state of the Wi-Fi switch ([immutable](../immutable/default.nix)).
* `rach2-wifi-import` reads the GNU root's `/etc/wpa_supplicant/wlan0.conf`, from its partition, and this system's `/var/lib/rach2-wifi/wlan0.conf`, both in wpa_supplicant's format. It writes a keyfile in `/etc/NetworkManager/system-connections` for each network, root's and mode 0600, named after its SSID; a copy of each CA file that a network named as `/etc/NetworkManager/certs/UUID-ca.pem`, root's and mode 0644; and the UUID of each network that it has written in `/var/lib/rach2-wifi/networkmanager`, one to a line. A root in memory keeps `/etc/NetworkManager/certs` and `/var/lib/rach2-wifi` too.
* The import's report names a network by its place in its file, never by its SSID, and holds no secret.
* The system's NetworkManager is nixpkgs' 1.58.1 with [networkmanager-keyfile-path.patch](networkmanager-keyfile-path.patch), which nm-import.nix sets as `networking.networkmanager.package`, for the reason [below](#the-import-of-wpa_supplicants-networks).

## Design

The applet runs as a status notifier item, which the panel's tray shows under Wayland. Without `--indicator` it draws an X11 tray icon, which no panel of a labwc session shows. The session at the machine reads `/etc/xdg/rach2-xfce` before the system's directories, and the remote desktop's `/etc/xdg/rach2-xfce-remote` before both, so one entry of each name starts the applet at the machine and hides it remotely. The polkit agent is NixOS's Xfce one, polkit-gnome's, which `/etc/xdg/autostart` starts in a session at the machine.

The Settings Manager lists only the entries of its own categories. The module gives the editor's entry `X-XFCE-SettingsDialog` and `X-XFCE-HardwareSettings` beside the package's categories, in a package of higher priority, whose file takes the package's place in the system's `share/applications`.

The module changes one condition of nixpkgs' wpa_supplicant 2.12, by an overlay, which would otherwise stop trying when it selects again the access point that just failed; [vendor/hostap](../../vendor/hostap/Readme.md#local-changes) has the reason and the same change as a patch. No other package of the system depends on wpa_supplicant, so the overlay rebuilds nothing else.

The radio is the Lenovo's QCA9565 under [Rach2's ath9k](../../rach2/sys/network/driver/ath9k/Readme.md), built into the kernel. The chip has no firmware and the kernel loads no regulatory database, so the system needs no firmware package. Rach2's nl80211 offers a station alone, so wpa_supplicant leaves P2P, AP and mesh off.

### The import of wpa_supplicant's networks

`rach2-wifi-import`, which NetworkManager wants, runs before each start of NetworkManager and after `rach2-gnu`. It mounts the GNU root's partition read only at `/run/rach2-wifi-import/gnu`, which only root reaches, or, since Rach2 mounts a partition once, binds a mount of it that is already there, and unmounts it when it is done. [nm-import.py](nm-import.py) reads this system's file and then the GNU root's, with wpa_supplicant's own rules for lines, comments and values, quoted, `P"..."` or hex, and writes each network as a keyfile through a hidden file that is renamed into place: its SSID, its protection, open, WPA-PSK, which NetworkManager also offers as SAE, SAE, OWE or WPA-EAP with PEAP, TTLS or PWD, its passphrase or its identity, anonymous identity, password, inner method, CA and server's name, its priority, management frame protection, and whether it is hidden and joins by itself. A keyfile names no route metric, so the metrics that NetworkManager gives each card apply.

A network's UUID is made from its SSID and its kind of protection, so a network in both files is written once, from this system's. The UUID goes to the record once the keyfile is on the disk, and a network whose UUID is in the record or in a keyfile is not written again: a second run changes nothing, a network removed in NetworkManager stays removed, and one that the GNU root joins later is imported at NetworkManager's next start.

`wifi connect` pins an enterprise network's server certificate, the university's among them, by its SHA-256 alone, as `ca_cert="hash://server/sha256/HASH"`; no file holds the certificate. NetworkManager has no form of its own for a pin, but gives wpa_supplicant a CA file's path as it is, so the keyfile's `ca-cert=file://hash://server/sha256/HASH` reaches wpa_supplicant as the pin, which refuses every other certificate as before. NetworkManager's daemon wrote such a relative path back without `file://`, and its reader then took it as a file in the directory of keyfiles, so the first change saved to the connection, a new password among them, broke the pin. nm-import.nix therefore gives the system NetworkManager with networkmanager-keyfile-path.patch, by which the daemon writes a relative path with `file://`, as it reads it. A CA file named by its path is read in the tree of the file that names it, a link in the GNU root followed inside that root, and copied to `/etc/NetworkManager/certs`: the GNU root's partition is mounted only for the import, and NixOS's wpa_supplicant runs as a user of its own in a root that has only the store and `/etc`.

A network that NetworkManager could join only with less protection than it had is not imported, and the report says why: WEP, a client's certificate or key, a smart card, a password kept as a hash or elsewhere, a certificate never trusted (`probe://`), or an inner method that NetworkManager does not take.

## Limits

* A connection that nm-applet makes for an account outside `networkmanager` belongs to that account alone (`permissions=user:NAME`), and is not joined at boot before the account logs in at the machine.

## Tests

The module was tried on 21 December 2026 in the reference, on NixOS's Linux kernel, with Linux's simulated radios of [hwsim.nix](hwsim.nix): three radios, the station's wlan0 and two access points, `rach2-net`, WPA2 with the passphrase `rach2-net-psk`, and `rach2-cafe`, open, each with dnsmasq's DHCP. NixOS's `qemu-vm.nix` takes wpa_supplicant out of every guest, so hwsim.nix gives it back. `sh nix/reference/run.sh start nix/network/default.nix nix/network/hwsim.nix`, then `ssh`, `click` and `shot`:

* NetworkManager took `eth0` by DHCP at metric 100, left `lo`, `wlan1` and `wlan2` unmanaged, and listed both networks. `nmcli device wifi connect` saved `rach2-net` as a keyfile of root's, mode 0600, and at each boot after NetworkManager joined it by itself, with DHCP's address and the default route at metric 600. wlan0 kept its own MAC address through the scans and joins.
* With the cable's link cut by QEMU's `set_link`, the cable's route was marked down within 4 s and gone within 14 s, leaving the Wi-Fi's; with the link back, the cable's default route returned at 100 beside the Wi-Fi's 600.
* `resolv.conf` had NetworkManager's server through openresolv. tailscaled's own call, `resolvconf -m 0 -x -a tailscale0` with `100.100.100.100`, left only that server, which a reapply of NetworkManager's connection kept, and NetworkManager's came back when `tailscale0` was deleted.
* The panel showed the applet's icon before the volume; its menu listed the cable, `rach2-net` in use, `rach2-cafe` under Available networks and the access points' radios unmanaged, and joined `rach2-cafe` for the account `desktop`. Edit Connections opened the editor, and the Settings Manager listed Advanced Network Configuration under Hardware, as the menu's search did.
* `desktop`, outside `networkmanager`, deleting the machine's `rach2-net` in the editor got polkit-gnome's password dialog; in `networkmanager`, the same delete needed none.
* The remote desktop's launcher `rdp-xfce`, run as `desktop` beside its session at the machine, started labwc, xfce4-session and the panel with no `nm-applet`, while the session at the machine kept its one.

On Rach2 the module was tried the same day on the x86-64 kernel with the network stack's changes for NetworkManager: generic netlink's notify group, RTM_DELLINK, PACKET_AUXDATA and a raw IPv6 send of family 0. The system was the default one with the module, the remote desktop and Tailscale, on a disk of `tests/system/systemd/mkdisk.sh`, booted by `tests/system/installed-desktop/run.sh` with `rach2.wsim=1`:

* NetworkManager took `eth0` by DHCP at metric 100, left `lo` and `tailscale0` unmanaged, and no unit failed. It managed `wlan0`, wsim's radio, through wpa_supplicant, to which it gave the interface over D-Bus. A scan ran and found nothing, since nothing carried the radio's frames, and `wlan0` kept its own address.
* The applet's icon was in the tray before the volume. Its menu listed the cable's connection, and Edit Connections opened the editor. The Settings Manager listed Advanced Network Configuration under Hardware.
* Joined to the Tailscale cases' own tailnet ([userspace](../../tests/system/tailscale/userspace/Readme.md)), the machine resolved `allowed.tailnet.test`, `allowed` and names outside through `100.100.100.100`, the one server of `resolv.conf`, which tailscaled forwarded to NetworkManager's. Names still resolved after a reapply of the cable's connection and after its link came back.
* The remote desktop's launcher, run as the account beside its session at the machine, started a panel with no `nm-applet`.
* Rach2 answers neither `SIOCETHTOOL` nor `SIOCGMIIPHY`, by which NetworkManager tells whether a card detects carrier, so it takes `eth0` as always having one. With the cable's link cut by QEMU's `set_link`, it kept the connection, restarted DHCP, and dropped the address and routes 15 s later. With the link back, the default route returned at the DHCP client's next try, 18 s later.

The import was proved on 2026-12-21 in the reference, with NetworkManager and four access points on Linux's simulated radios, WPA2-PSK, open, PEAP with a pinned self-signed certificate and TTLS with a test CA, and a made-up GNU root on a second disk: `sh nix/reference/run.sh start dev-log/92-apps/nm-import/check.nix`, then `sh nix/reference/run.sh ssh sh -s < dev-log/92-apps/nm-import/check.sh`. Each network became a keyfile that NetworkManager loaded and joined from, another certificate than the pinned one was refused, the pin lasted through a change that NetworkManager saved, a second run changed nothing, a network removed in NetworkManager stayed removed, and no secret reached a log; [dev-log/92-apps/nm-import.md](../../dev-log/92-apps/nm-import.md) has the results.
