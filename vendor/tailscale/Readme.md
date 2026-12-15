# Tailscale

Tailscale joins a person's machines into one private network, a tailnet, over encrypted WireGuard connections, whatever networks they are on. Rach2 stages the vendor's own static build of `tailscaled` and `tailscale`, unmodified, for i686 and x86-64, and runs it in userspace mode, which needs no network interface. A package here adds it to any image that runs from RAM, with a script that keeps the machine's identity on a USB stick, so that the owner reaches the machine by SSH from another network and finds the same machine after each reboot. The GNU root has the two programs. [tailscale(1)](../../man/man1/tailscale.1) and [tailscaled(8)](../../man/man8/tailscaled.8) describe them.

## Use

```
make ARCH=x86_64 rach2-tailscale-stick
```

builds `build/x86_64/images/rach2-tailscale-stick.img`, the metal system with Tailscale and an empty exFAT volume labelled `RACH2`. Write it to a whole stick, which loses what it held, and start the machine from the stick by BIOS or UEFI, with a cable in its network socket. `make rach2-tailscale-iso` builds the ISO alone; the volume may then be on another stick, FAT or exFAT, with that label.

The menu's entry has the start line `rach2.ip=none`, with which init takes an address by DHCP and then starts the node. Once the node is up, the console shows

```
tailscale: to let this machine in, open https://login.tailscale.com/a/...
```

Open the address on any machine, sign in and approve the new one. From then on `ssh root@rach2`, from a machine of the tailnet that its policy lets in, opens a shell, with the keys and passwords [dropbear(8)](../../man/man8/dropbear.8) takes. The metal image accepts the demonstration key of `krffs/`, which everyone has, so an image for a machine on a real network needs the owner's own in its place; [krffs/](../../krffs/Readme.md) says how the keys are made.

A machine that nobody sits at logs in with an auth key. Before its first start, put the key in the file `rach2/tailscale/authkey` of the volume; the node removes the file once it is in. `rach2/tailscale/node.conf` may name the machine, `hostname=dell`, or another control server, `login-server=https://...`, whose certificate goes in `ca.pem` if no public authority signed it.

What the machine needs:

* a processor with RDRAND or RDSEED, from which the kernel takes its entropy: `tailscaled` ends without it. In QEMU that is `-cpu max`.
* 512 MiB of memory, the least tried.
* TCP port 443 open to the outside. A UDP path makes the connection direct instead of relayed.
* on Wi-Fi alone, a call of `tailscale-node start` once the network is up, since only `ifup` makes it by itself.

### In another image

Append [`tailscale.manifest`](tailscale.manifest) to the image's manifest, under the name of the image's own, by which the set-id guard knows it, and make the image depend on `$(TAILSCALE_STAMP)`, as the rule of `rach2-tailscale.krffs` in [`mk/images.mk`](../../mk/images.mk) does. The image must have BusyBox, Dropbear and a writable `/etc/dropbear`, and grows by about 30 MiB. The programs unpacked take 68 to 76 MiB more of memory.

## Results

Measured on 2026-12-16 with version 1.106.5:

| | i686 | x86-64 |
| --- | --- | --- |
| `tailscaled` and `tailscale` | 68.1 MiB | 75.4 MiB |
| the same as `tailscale.tar.xz` | 27.7 MiB | 29.9 MiB |
| `rach2-metal.krffs`, without Tailscale | 16 MiB | 16 MiB |
| `rach2-tailscale.krffs`, with it | 48 MiB, 32.1 used | 48 MiB, 34.5 used |
| memory used, the node waiting for its login | 115 MiB | 98 MiB |

## Sources and license

`build_tailscale.sh` downloads `tailscale_1.106.5_386.tgz` or `tailscale_1.106.5_amd64.tgz` from <https://pkgs.tailscale.com/stable/> and checks it against its pinned SHA-256, which is the one that site publishes beside the archive:

* 386: `0dacbd54d72262a81bf6d153d737e717ef6fb42c0ab64df66b68aa4e26cfabbd`
* amd64: `260dac5f494b7cac5f15afcf52231295e225d7d4200d3cee5af8ba53bc6ccf60`

Tailscale is under the BSD 3-clause license in `LICENSE`, with the patent grant in `PATENTS`. The programs contain Go modules of other authors, which `third-party.txt` lists with their licenses. The archives carry none of the three, so they are kept here from the source of the same version, and every image with the programs has them under `/usr/share/tailscale/`. The CA bundle is the one [the GNU layer](../gnu/Readme.md) pins.

## Local changes

There are none. The kernel gained i386's older `fcntl`, call 55, which Go's runtime uses on i386.

## Design

The programs unpacked are larger than the 64 MiB of boot modules the kernel maps, so a RAM image has them as one xz archive, and `tailscale-node` unpacks it into a tmpfs at each boot. `/bin/tailscale` there is a script that runs the unpacked program, since KRFFS has no links.

`tailscale-node` is the whole of the integration; [tailscaled(8)](../../man/man8/tailscaled.8) gives its steps. init does not know of it: BusyBox's `ifup` runs `/etc/network/if-up.d/tailscale`, which calls it. It keeps three things that a RAM system would otherwise lose:

* The node's keys and Dropbear's host keys stay on the volume, so a reboot changes neither the node's address nor the key an SSH client knows.
* The clock starts no earlier than the day of the release, in the file `released`, or the last login, the time of the file `clock`. A machine with a dead clock battery would otherwise refuse the control server's certificate. ntpd then sets the time.
* The CA bundle is where Go looks for it, `/etc/ssl/certs/ca-certificates.crt`.

Each machine makes its own identity at its first start. No image and no file of the repository has a key, an address or a node's name.

## Building

`make tailscale` stages the programs, the archive and the notices under `build/vendor/tailscale/`, or `build/x86_64/vendor/tailscale/`. The downloads are kept in `vendor/gnu/downloads/`, which git ignores. `rach2-tailscale-image`, `rach2-tailscale-iso` and `rach2-tailscale-stick` build the image, its ISO and its stick, and os-real-gnu's build makes `tailscale` first.

## Updating

Change `VERSION`, `RELEASED` and both digests in `build_tailscale.sh`, and take `LICENSE`, `PATENTS` and `licenses/tailscale.md`, here `third-party.txt`, from the source at the version's tag. Move the test's `go.mod` to the same version and Go's pin in `build_tailnet.sh` to the one it names. Build both architectures, see that each image keeps its free space, and run the test on both.

## Limits

* Whoever holds the stick can read the node's keys, since FAT and exFAT keep no owners and the volume is not encrypted. Remove a lost stick's machine from the tailnet.
* In userspace mode the system's own programs reach a peer only through `tailscale nc` or the proxies on 127.0.0.1 port 1055, and Dropbear sees every peer as 127.0.0.1.
* Nothing starts the daemon on the GNU root, where it has not been run.
* The test's connections all go through a relay. A direct UDP path, a real tailnet and a real machine have not been tried.

## Tests

[`tests/system/tailscale/userspace/`](../../tests/system/tailscale/userspace/Readme.md) opens SSH to the RAM system through a tailnet of its own, on both architectures.
