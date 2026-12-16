# SSH to a RAM system over Tailscale

`tests/run tailscale` boots the `rach2-tailscale` image in QEMU and opens SSH to it through its userspace [Tailscale](../../../../vendor/tailscale/Readme.md) node, on a tailnet that exists only for the run. It needs no account and reaches nothing outside the host. The case is [`machine.tailscale.json`](../../../cases/machine.tailscale.json), which lists its steps and what each assertion checks, and its scenario is [`tailscale_scenario.c`](../../../cases/machine/tailscale_scenario.c). This directory has the tailnet.

## Running

```sh
ARCH=x86_64 tests/run tailscale
ARCH=i686 tests/run tailscale
```

The build makes the image, the stick and the tailnet's program. The i686 stick needs mtools' `mformat`. `build_tailnet.sh` downloads the pinned Go toolchain and modules into `build/cache/go/` once.

## Results

The case passed on both architectures on 2026-12-16, on the testing host with QEMU's TCG and 512 MiB, in 266 seconds on x86-64 and 289 on i686, with the copy of 16 MiB each way.

## Design

`tailnet/main.go` is one host process with the control server, a relay and two peers, `allowed` and `denied`, made of Tailscale's own packages at the version the image has. The control server is the one of Tailscale's integration tests, less its map stream, which allows every connection; this one sends a policy that lets `allowed` alone reach port 22. The same program asks the running one what the case wants to know, with `tailnet ask`, and carries the guest's connections to it, with `tailnet pipe`.

The guest's network is QEMU's restricted one. Two forwards lead from it to the control server and the relay, so the guest cannot reach Tailscale's servers even when the test is wrong. The scenario sets the guest up through a third, from the host to Dropbear, and no assertion takes a connection made that way for a pass.

The denied peer is refused by the guest's own filter, and an assertion requires the line in which its daemon says so, since a connection that fails for another reason proves nothing.

The x86-64 stick is exFAT and the i686 one FAT32, so that both file systems keep a node's identity.

## Limits

* Every connection goes through the relay, over TCP: a direct UDP path is not tried, so the copy does not reach `UDP_SEGMENT`, whose refusal `sockoptmusl` checks.
* The case loses the clock by setting it to 2001 and starting the node again, since the runner's machines have no choice of their clock's time.
