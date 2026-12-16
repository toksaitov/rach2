# Tailscale on an installed machine

The installed NixOS and GNU systems can run the vendor's static Tailscale daemon on the kernel's `tailscale0` interface. Programs reach a peer by address or name with their own sockets. A peer reaches the system's OpenSSH server through the tailnet policy and the system's normal SSH authentication.

## Use

On the NixOS system, set `rach2.tailscale.enable = true;` in a module and build and activate the generation as described in [the installed system](../Readme.md). systemd starts `tailscaled` without waiting for a lease or a sign-in. Its log is in `journalctl -u tailscaled`.

On the installed GNU system, run `touch /etc/rach2/tailscaled.enable` as root. init starts and supervises the daemon. Its log is in `/var/log/services`. Remove the file and run `killall -TERM tailscaled` to stop the service.

Run `tailscale up` as root at the console. The owner opens the address it prints and approves the device. Use `tailscale status` to see the peers and `tailscale ping PEER` to see the transport. After enrolment, `tailscale wait` returns when the node and its interface are ready. `tailscale down` disconnects the node while keeping its enrolment. `tailscale logout` removes its enrolment and requires another approval. On NixOS, `systemctl stop tailscaled` also stops the daemon, and `systemctl start tailscaled` starts it again.

Before approving a machine on a real tailnet, install the owner's SSH keys and remove the development keys from the accounts that will be reachable. [The installed system](../Readme.md) describes the development login. Tailscale enrolment and OpenSSH host and user keys have separate lifetimes.

## Interfaces

`/var/lib/tailscale` is root's private state directory. It survives a daemon restart and a reboot, including a [root built in memory](../Readme.md#the-root-in-memory). The local control socket is `/var/run/tailscale/tailscaled.sock`. The daemon listens on UDP port 41641 and uses nftables for its own filtering.

The NixOS daemon uses the system's resolver configuration. With openresolv it reads the site servers from the other sources and removes its own contribution on stop. On the GNU system the DHCP and router scripts merge the site servers into `/etc/resolv.conf`. While Tailscale has installed its DNS stub, the merge leaves a renewal with the same DNS data alone. A change gives the daemon the new site file to keep and use for site lookups. When the daemon stops it restores the site file.

## Sources and license

The two programs are the same static amd64 binaries [the GNU system stages](../../vendor/tailscale/Readme.md#sources-and-license). Keep the archive pin in `package.nix` with the vendor recipe's amd64 pin. The package installs the BSD license, patent notice and the bundled packages' licenses in `share/tailscale`.

## Tests

[The installed-network cases](../../tests/system/tailscale/installed/Readme.md) run in QEMU against an isolated control server. They need no sign-in to the owner's tailnet.
