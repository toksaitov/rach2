# SSH to an installed Tailscale node

The cases boot a disposable installed NixOS generation in QEMU and enrol it with [the isolated control server](../userspace/Readme.md). They use the vendor's daemon and the installed OpenSSH service. Each case makes its own SSH client key and checks the server's host key by the console before using it.

## Running

On the Linux testing host, from the top of the tree:

```sh
make ARCH=x86_64 rach2 nix-init build/x86_64/vendor/e2fsprogs/e2fsck \
    build/x86_64/images/installer-test.disk build/tests/system/tailscale/tailnet
python3 -B -I tests/system/tailscale/installed/check.py relay
python3 -B -I tests/system/tailscale/installed/check.py direct
```

The relay case restricts QEMU's network, checks the rejection of a denied peer, and reads the firewall's count after a tailnet source arrives on a separate site link. The direct case closes the relay before SSH and checks the peer's direct endpoint. Both check `tailscale0`, table 52 and the policy rules of both address families, the marked route, site DNS and MagicDNS, and the node and SSH identities after a lost lease, daemon restart and reboot. The resolver's UDP error queues are checked before enrolment. Stopping the daemon must remove its link, routing rules and resolver settings. The guest powers off after the case.

The GNU case needs the GNU test disk and boots an overlay of it. It checks init's service switch and the resolver when a lease renews with the same or changed DNS data and when the daemon stops.

```sh
make ARCH=x86_64 build/x86_64/images/gnu-test.disk
python3 -B -I tests/system/tailscale/installed/check.py gnu
```

## Results

The relay, direct UDP and GNU cases passed with QEMU's TCG on the Linux testing host on December 16, 2026. The NixOS cases kept the enrolled node and OpenSSH host key across a daemon restart and reboot. The GNU case kept MagicDNS on an unchanged lease, used the changed site settings and restored them on stop.

The isolated cases used a test tailnet. The Lenovo's real tailnet session belongs to the owner's sitting and starts with the owner's approval.
