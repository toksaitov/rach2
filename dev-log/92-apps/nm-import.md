# The saved Wi-Fi networks in NetworkManager, proved on the reference

The import of `nix/network/nm-import.nix`, which gives NetworkManager the networks of the GNU root's and this system's files of wpa_supplicant, and the patch of NetworkManager that keeps a certificate's pin in its keyfiles. Proved on 2026-12-21 on the reference, NixOS's Linux in QEMU on the testing host, with NetworkManager 1.58.1 and wpa_supplicant 2.12 on D-Bus, while the kernel's half of the port, NetworkManager on Rach2's kernel, was being written beside it. Every name, passphrase, key and certificate in the proof is made up.

## The guest

[nm-import/check.nix](nm-import/check.nix) adds to the reference NetworkManager, the import, and five of Linux's simulated radios: wlan0 for the station, and four access points in a network namespace of their own, so that the station's DHCP goes over the air. dnsmasq gives each access point's stations an address.

| SSID | Protection | Server's certificate | File it is saved in |
|---|---|---|---|
| rach2-net | WPA2-PSK; the file asks WPA-PSK, WPA-PSK-SHA256 and SAE, as `wifi connect` writes it | | the GNU root's |
| rach2-cafe | open | | this system's |
| rach2-uni | WPA2-Enterprise, PEAP or TTLS with MSCHAPv2, an identity in hex and an anonymous one | self-signed, pinned by its SHA-256 as `wifi connect` pins the owner's university's | the GNU root's |
| rach2-ttls | WPA2-Enterprise, TTLS with PAP | signed by a test CA, which the file names by a link in the GNU root | the GNU root's |
| rach2-wep | WEP, with no access point | | the GNU root's |

The GNU root is an ext2 volume of 8 MiB, the guest's second disk, which [nm-import/check.sh](nm-import/check.sh) names `/dev/disk0p3` by a node of its own, so that `/proc/mounts` names it as on Rach2. NixOS's `qemu-vm.nix` turns off wpa_supplicant in every guest, so check.nix turns it on again; the installed system needs no such line.

## Results

`check.sh`, run in the guest as root at the commit that added it, imported the networks twice from nothing, once with the GNU root unmounted, which the import mounted, and once with it mounted at `/run/rach2-gnu`, as rach2-gnu mounts it, which the import bound:

```
ok - unmounted: nm-import: result: 4 imported, 0 imported before, 1 not imported
ok - unmounted: the import left no mount of its own
ok - mounted: nm-import: result: 4 imported, 0 imported before, 1 not imported
ok - mounted: the import left no mount of its own
ok - mounted: rach2-gnu's mount stays
nm-import: not imported: network 4 of /etc/wpa_supplicant/wlan0.conf in /run/rach2-wifi-import/gnu: it needs WEP
ok - loaded: lo:loopback rach2-cafe:802-11-wireless rach2-net:802-11-wireless rach2-ttls:802-11-wireless rach2-uni:802-11-wireless Wired connection 1:802-3-ethernet
ok - rach2-cafe: rach2-cafe.nmconnection, 600 root root
ok - rach2-net: rach2-net.nmconnection, 600 root root
ok - rach2-ttls: rach2-ttls.nmconnection, 600 root root
ok - rach2-uni: rach2-uni.nmconnection, 600 root root
ok - rach2-uni: ca-cert is the pin of the server's certificate
ok - rach2-ttls: ca-cert /etc/NetworkManager/certs/4347c761-bee0-5ef4-ba5a-265738698520-ca.pem, the test CA, 644 root
ok - rach2-net: no 802-1x
ok - rach2-cafe: no 802-1x
ok - rach2-net: joined: rach2-net 192.168.71.18/24
ok - rach2-cafe: joined: rach2-cafe 192.168.72.18/24
ok - rach2-uni: joined: rach2-uni 192.168.73.18/24
ok - rach2-ttls: joined: rach2-ttls 192.168.74.18/24
ok - rach2-uni: refused with a pin of another certificate: Server certificate mismatch
ok - rach2-uni: a change saved by NetworkManager keeps the pin, and it joins
ok - second run: nothing changed in 17 lines; nm-import: result: 0 imported, 4 imported before, 1 not imported
ok - removed: rach2-cafe stays removed; nm-import: result: 0 imported, 4 imported before, 1 not imported
ok - quiet: no secret in the journal, /var/log, /run or /tmp
check: 0 failed
```

The second run compared each file of the keyfiles, the CA copies and the record by name, size, time, mode, owner and contents. The network removed with `nmcli connection delete` stayed away through a run of the import and a restart of NetworkManager, which runs it again. The secrets were looked for in the journal of the boot and in every file of `/var/log`, `/run` and `/tmp`, but for the GNU root's own file in rach2-gnu's mount.

Before the import ran in a guest, nm-import.py was run on files in scratch on the host, with more forms than the guest's: a `P"..."` SSID with a tab, a raw PSK of 64 hex digits, a disabled network, an SSID of digits alone, SAE alone, a password in hex, comments after a value, a blob's block, and the same network in both files with two passphrases, which this system's file gave. `nmcli --offline` of NetworkManager 1.58.1 read every keyfile it wrote with the fields it was given.

The check ran again with the import in `nix/network/` and the system's NetworkManager module beside it, `sh nix/reference/run.sh start dev-log/92-apps/nm-import/check.nix nix/network/default.nix`, the way `nix/system/lenovo.nix` combines them. Every case passed as above; the connections loaded also held the cable's, `Wired connection 1`, which that module makes.

## What the proof changed

* The first copy of a CA file went to `/var/lib/rach2-wifi`, mode 0600, and the TTLS network failed with `tls_connection_ca_cert - Failed to load root certificates ... No such file or directory`: NixOS's wpa_supplicant runs as its own user in a root that holds only the store and `/etc`. The copies are now in `/etc/NetworkManager/certs`, mode 0644.
* `nmcli connection modify` of the pinned network, which has the daemon save the keyfile, wrote its `ca-cert` back without `file://`, and the daemon then read it as `/etc/NetworkManager/system-connections/HASH`; the network asked for secrets and did not join. The fault is NetworkManager's, recorded in [upstream.md](upstream.md#networkmanagers-daemon-saves-a-relative-certificate-path-that-it-reads-back-as-another), and `nix/network/networkmanager-keyfile-path.patch` mends it, which the case "a change saved by NetworkManager" proves.

## On the LENOVO

The import runs on the LENOVO in the plan's one trial of the NetworkManager system. There, as root, read only the import's report and the keyfiles' modes and fields that are not secrets, and keep the names of the networks off the card:

```
journalctl -b -u rach2-wifi-import -o cat
cd /etc/NetworkManager/system-connections && for f in *; do
    stat -c '%a %U %G' "$f"
    grep -E '^(\[|type=|key-mgmt=|eap=|phase2-auth=|autoconnect=|hidden=|pmf=)' "$f"
    sed -n 's|^ca-cert=file://hash://server/sha256/.*|ca-cert: a pin|p; s|^ca-cert=.*|ca-cert: a file|p' "$f"
done
ls -l /etc/NetworkManager/certs /var/lib/rach2-wifi/networkmanager
```

The university's network should show `key-mgmt=wpa-eap`, `eap=peap;ttls;` and `ca-cert: a pin`, and join on its campus.

## Repeating it

```
sh nix/reference/run.sh start dev-log/92-apps/nm-import/check.nix
sh nix/reference/run.sh ssh sh -s < dev-log/92-apps/nm-import/check.sh
sh nix/reference/run.sh stop
```

The first start builds NetworkManager with the patch, about two minutes on the testing host; the check takes about four.
