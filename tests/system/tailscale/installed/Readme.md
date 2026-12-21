# SSH to an installed Tailscale node

The cases boot a disposable installed NixOS generation in QEMU and enrol it with [the isolated control server](../userspace/Readme.md). They use the vendor's daemon and the installed OpenSSH service. Each case makes its own SSH client key and checks the server's host key by the console before using it.

## Running

On the Linux testing host, from the top of the tree:

```sh
ARCH=x86_64 tests/run installed-tailscale
make ARCH=x86_64 nix-tailscale-check
```

The suite's cases, `relay`, `direct`, `gnu` and `network-trial`, are those of [`host.installed-tailscale.json`](../../../cases/host.installed-tailscale.json), each a case of `check.py`. Its preparation has Nix build the two generations of `default.nix` and writes the installed disk, in `build/nix/tailscale`, and does so again only when one of them changes. `nix-tailscale-check` runs `relay` and `direct` by hand, or the case `NIX_CASES` names. A case that fails names the directory it keeps, with the console in `console` and the control server's log in `tailnet.log`.

The relay case restricts QEMU's network, checks the rejection of a denied peer, and reads the firewall's count after a tailnet source arrives on a separate site link. The direct case closes the relay before SSH and checks the peer's direct endpoint. Both check `tailscale0`, table 52 and the policy rules of both address families, the marked route, site DNS and MagicDNS, and the node and SSH identities after a lost lease, daemon restart and reboot. The site's one name server is dnsmasq on loopback: Tailscale's forwarder asks every site server at once and passes on the first answer, and QEMU's server, which the lease names, would answer `site.test` NXDOMAIN from the host's resolver, so the guest drops what it sends to that server, as the relay case's restricted network does. The resolver's UDP error queues are checked before enrolment. Stopping the daemon must remove its link, routing rules and resolver settings. The guest powers off after the case.

The GNU case boots an overlay of the GNU test disk. It checks init's service switch and the resolver when a lease renews with the same or changed DNS data and when the daemon stops.

The network-trial case enrols the old generation, then publishes a NetworkManager generation with its service disabled. The health check must cause an unattended return to the old generation, whose tailnet still answers. It publishes the same candidate again with NetworkManager enabled and waits for replies from the QEMU LAN gateway and the isolated tailnet peer before checking that the candidate has been adopted.

## Results

The relay, direct UDP and GNU cases passed with QEMU's TCG on the Linux testing host on December 16, 2026, and through `tests/run` under KVM in 122 s. The NixOS cases kept the enrolled node and OpenSSH host key across a daemon restart and reboot. The GNU case kept MagicDNS on an unchanged lease, used the changed site settings and restored them on stop.

The isolated cases used a test tailnet. The Lenovo's real tailnet session belongs to the owner's sitting and starts with the owner's approval.
