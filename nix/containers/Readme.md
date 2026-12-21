# Docker on the installed system

This module runs the pinned Docker Engine and containerd as systemd services. Docker uses containerd's image store, the native copying snapshotter, systemd cgroups, and nftables. The Linux reference and the installed system use the same module.

## Use

Import [default.nix](default.nix) in the system configuration. On the Linux reference, add it to the guest along with the ordinary-use fixture:

```sh
sh nix/reference/run.sh start nix/containers/default.nix nix/containers/fixture.nix
sh nix/reference/run.sh ssh sh /etc/rach2/docker-fixture/prove.sh
sh nix/reference/run.sh stop
```

Run that same script as root on a dedicated Rach2 test system built with both modules. It restarts Docker and needs the TEST-NET subnet `192.0.2.0/30` for an outside peer in its own network namespace. The image is made from the static BusyBox of the Nix pin. The script serves the image on loopback and pulls it by digest. The builds, network checks and restart use local fixtures.

For everyday use, log in as `test` and run `docker info`. Only that development account is added to the `docker` group, and on a real machine, whose system has no `test`, only its owner's account, which [../system/owner.nix](../system/owner.nix) adds. Membership grants the same authority as root. The root-owned Docker socket is group writable, and the daemons have no TCP control socket. See [rach2-containers(8)](../../man/man8/rach2-containers.8) for storage, cleanup, and port publishing.

## Results

On the Linux reference, Docker 29.10.1 and containerd 2.4.1 passed the fixture with native snapshots and cgroup v2. The second build reused both the RUN and COPY steps and gave the same image ID. The outside peer saw the source translated to the host's address. The container restarted after dockerd and read its saved volume. Removing the test networks removed their bridge interfaces and nftables rules.

On Rach2, [the engine check](../../tests/system/containers/runtime/Readme.md) runs containers through Docker and containerd on native snapshots, with no network: exec, the daemons' restarts, a named volume and a build. `prove.sh` passes there whole, and [the checks of limits, storage and networks](../../tests/system/containers/docker/Readme.md) pass beside it. `ARCH=x86_64 tests/run nix-containers` runs them all.

## Interfaces

| Option | Default |
| --- | --- |
| `rach2.containers.snapshotter` | `native`. Set to `overlayfs` when the kernel and backing file system support overlay mounts. |
| `rach2.containers.stateDirectory` | `/data/containers` on Rach2, `/var/lib/rach2-containers` on the reference |

The state directory holds `docker` and `containerd`. Keep both on persistent storage and reserve room for both. The native snapshotter copies a parent tree into each new snapshot. Budget for the downloaded layers, the expanded copies, temporary space for extraction and builds, writable container layers, and named volumes. Leave at least 5% of the backing file system and at least 1 GiB available, whichever is greater. The fixture checks for a further 64 MiB before it pulls. For other images the administrator checks available bytes and inodes before a pull or build. Docker provides no global space limit for the native snapshotter.

Inspect space with `docker system df -v` and `df -h` on the backing file system. Remove unneeded stopped containers with `docker rm NAME` before removing their images with `docker image rm IMAGE`. `docker image prune` removes dangling images and `docker builder prune` drops unused build cache. Keep named volumes until their data can be discarded. Changing snapshotters requires recreating containers and making their images available to the new snapshotter. Plan space for both stores until the old snapshots are removed.

## Design

Docker uses the system containerd at `/run/containerd/containerd.sock`. The NixOS modules supply service supervision and the Docker socket. The containerd CRI plugins are disabled. Docker starts after containerd, nftables and the forwarding sysctls. On Rach2 both daemons require `/data` to be mounted. NixOS sets IPv4 forwarding and this module sets IPv6 forwarding. The same nftables front end serves the host firewall and Docker's bridges. The service path includes the `nft` program for Docker's firewall backend.

The runtime keeps Docker's default seccomp filter, capability set and device policy. An ordinary container has private PID, mount, IPC, network and cgroup namespaces. Its root UID is the host's root UID, and its privileges are limited by the runtime's policy.
