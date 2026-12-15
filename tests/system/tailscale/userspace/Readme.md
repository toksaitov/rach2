# SSH to a RAM system over Tailscale

`ram_ssh.sh` boots the `rach2-tailscale` image in QEMU and opens SSH to it through its userspace [Tailscale](../../../../vendor/tailscale/Readme.md) node, on a tailnet that exists only for the run. It needs no account and reaches nothing outside the host.

## Running

```sh
make ARCH=x86_64 rach2-tailscale-image
sh tests/system/tailscale/userspace/build_tailnet.sh
RACH2_ARCH=x86_64 sh tests/system/tailscale/userspace/ram_ssh.sh
```

It needs QEMU, ssh, curl and, for i686, mtools' `mformat`. `build_tailnet.sh` downloads the pinned Go toolchain and modules into `build/cache/go/` once. A row that holds prints `ram-ssh: ok:`, the end is `ram-ssh: PASS: ARCH`, and a failure keeps its directory under `build/tmp/` and names it. The script's comment lists the rows.

## Results

All seven rows passed on both architectures on 2026-12-16, on the Mac with QEMU's TCG and 512 MiB, x86-64 with an exFAT stick and i686 with a FAT32 one, in two to three minutes each.

## Design

`tailnet/main.go` is one host process with the control server, a relay and two peers, `allowed` and `denied`, made of Tailscale's own packages at the version the image has. The control server is the one of Tailscale's integration tests, less its map stream, which allows every connection; this one sends a policy that lets `allowed` alone reach port 22.

The guest's network is QEMU's restricted one. Two forwards lead from it to the control server and the relay, so the guest cannot reach Tailscale's servers even when the test is wrong. The script sets the guest up through a third, from the host to Dropbear, and no row counts a connection made that way as a pass.

The denied peer is refused by the guest's own filter, and the row requires the line in which its daemon says so, since a connection that fails for another reason proves nothing.

## Limits

* Every connection goes through the relay, over TCP: a direct UDP path is not tried.
* The script runs by hand. It is in no suite of `tests/registry`.
