# SSH to a RAM system over Tailscale

`tests/run tailscale` boots the `rach2-tailscale` image in QEMU and opens SSH to it through its userspace [Tailscale](../../../../vendor/tailscale/Readme.md) node on a tailnet of its own. It needs no account. [`machine.tailscale.json`](../../../cases/machine.tailscale.json) lists the relay and direct UDP cases and their assertions. [`tailscale_scenario.c`](../../../cases/machine/tailscale_scenario.c) drives both.

## Running

```sh
ARCH=x86_64 tests/run tailscale
ARCH=i686 tests/run tailscale
```

The build makes the image, the stick and the tailnet's program. The i686 stick needs mtools' `mformat`. `build_tailnet.sh` downloads the pinned Go toolchain and modules into `build/cache/go/` once.

## Results

The relay case passed on both architectures on 2026-12-16, on the testing host with QEMU's TCG and 512 MiB, in 266 seconds on x86-64 and 289 on i686, with the copy of 16 MiB each way.

## Design

`tailnet/main.go` is one host process with the control server, a relay and two peers, `allowed` and `denied`, made of Tailscale's own packages at the version the image has. The control server is the one of Tailscale's integration tests, less its map stream, which allows every connection; this one sends a policy that lets `allowed` alone reach port 22. The same program asks the running one what the case wants to know, with `tailnet ask`, and carries the guest's connections to it, with `tailnet pipe`.

Both cases forward the guest's TCP connections to the test control server and the relay. Another forward, from the host to Dropbear, is for setup and measurements. The relay case uses QEMU's restricted network, which drops outbound UDP.

The direct case gives the RAM guest a static IPv4 address without a default route and disables IPv6 before starting Tailscale. The control server tells the guest the allowed peer's UDP address at QEMU's host loopback alias. The peer learns the guest's address from discovery traffic. After enrolment and the first SSH login the fixture closes the relay and publishes an empty relay map. The guest checks the endpoint with `tailscale ping` before the SSH copy and with `tailscale status` afterwards. Both ends compare SHA-256 digests of 16 MiB each way. The guest's Tailscale counters must show direct WireGuard data packets carrying at least that many bytes each way and no increase in DERP data packets during the copy.

The denied peer is refused by the guest's own filter, and an assertion requires the line in which its daemon says so, since a connection that fails for another reason proves nothing.

The x86-64 stick is exFAT and the i686 one FAT32, so that both file systems keep a node's identity.

## Limits

* The case loses the clock by setting it to 2001 and starting the node again, since the runner's machines have no choice of their clock's time.
