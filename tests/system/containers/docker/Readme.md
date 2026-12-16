# Docker's limits, storage and networks

Two checks run Docker on Rach2, in the console system of [systemd](../../systemd/check.py) with the [Docker module](../../../../nix/containers/Readme.md) and its fixture, and judge what the daemons, the containers and the kernel count. `docker/guest.sh` drives the limits and the store: memory, process and CPU limits, a pause, the refusals of devices and privileges, a two-stage build and its cache, the layers' removals, renames, links, owners and modes and a container's writes over them, a load killed while it unpacks, and the store filled to its reserve and past it, and it measures what each step costs the store. `network/guest.sh` drives the networks: ports published to the host and to a peer outside, the bridge's DNS, outgoing NAT, isolation between networks and of an internal one, a restart of dockerd, and removal that leaves the host's routes, rules and tables as they were, beside a tailnet's. [`check.py`](../check.py) boots the disk for either, runs the script, powers the machine off from its shell and has e2fsck read the data file system it left.

## Running

They are the cases `docker` and `network` of `tests/run nix-containers`. By hand, from the top of the tree:

```sh
make ARCH=x86_64 nix-containers-check NIX_CASES=docker
make ARCH=x86_64 nix-containers-check NIX_CASES=network
```

It needs Nix and runs on x86-64 alone: the rule builds the kernel, nix-init and the generation, and writes `build/nix/containers.disk` with the systemd check's `mkdisk.sh` when the generation changed. `check.py` boots an overlay of the disk under `TMPDIR`, prints the script's `measure:` lines, then `containers: CASE: pass`, or `containers: CASE: fail:` with the `bad:` lines, an e2fsck fault or the script's stop, and the directory kept with the console. QEMU uses KVM where the host has it; `RACH2_QEMU_ACCEL=kvm` makes a run fail at once rather than fall back to TCG, which is ten times slower. The storage check writes some 13 GiB to the overlay, which is removed at the end.

## Design

`docker/guest.sh` serves the fixture's pinned image from its registry on loopback and checks, in order:

* memory: a container past `--memory 32m` is killed with status 137 and `OOMKilled`, and a process `docker exec` starts past the limit is killed while the container goes on, its `memory.events` counting the kill.
* processes: under `--pids-limit 12` the forks stop at the limit, which `pids.events` counts.
* CPU: under `--cpus 0.25` a busy container is throttled in its periods and uses a quarter of a processor's time, each within a fifth, judged by the changes of `cpu.stat`'s periods, throttled periods and usage over at least 20 periods, since runc starts before it writes `cpu.max`; `docker pause` freezes its cgroup, whose time then stands still, and `docker unpause` thaws it.
* devices and privileges: a container makes a node of `/dev/mem`'s number and cannot open it, cannot mount, set its host name or change a link, and runs under seccomp; `--cap-add SYS_ADMIN`, `--cap-add NET_ADMIN`, `--device` and `--device-cgroup-rule` grant those; `--cap-drop MKNOD`, `--read-only` with a tmpfs, `--user` and `no-new-privileges` take away what each names.
* build: a two-stage build, and the same build again, which succeeds from the cache of its `RUN` and `COPY` with the same image; a named volume with a MiB of random data.
* layers: an image whose second layer removes a file, empties a directory and fills it again, renames a file and changes a file's owner and a setuid mode, over two hard links of the first, which a container sees as the second layer leaves them, as built and again once extracted from `docker save`, after a removal and a prune of the build cache that each succeed and leave no image of the tag, by a load that succeeds; a container that writes, removes and renames the image's files and sets a `user.` extended attribute, which `docker diff` lists and the image does not take. A layer carries no `user.` attribute, on Linux either, and a write in a later layer through one of two hard links splits them on overlay, as on Linux, so neither is judged in the image.
* store: an image of 192 MiB built, started, saved, removed and loaded; a load of an absent image past 220 MiB of the store, cut short by SIGKILL to both daemons, which die, and failing with them, after which the earlier image and the volume are whole, what the load left runs whole or is absent, the load succeeds again and its image runs whole, and `docker image prune` frees what it left; the store filled to its reserve, 5% of the file system or 1 GiB, where a load succeeds; and past it, with 288 MiB left that root may write, where a load keeps the image's content and reports that it cannot unpack it for want of space, the daemons answer, the volume is whole, and once the room is back the earlier image and the volume are whole, the image the load kept unpacks and runs whole, the prune frees what was left and the load succeeds.

Each step of the store measures, by `df` and the cgroups of dockerd and containerd, the KiB it left, the most it held at once, sampled every 100 ms, the inodes and the daemons' CPU time.

`network/guest.sh` makes a peer outside the machine, in a namespace behind a veth pair at 192.0.2.0/30, which reports the source address of a request, and a tailnet's TUN device, routes in table 52, rule and nftables table, as Tailscale makes them. It then checks a port published on loopback and one on every address, reached from the host's own address and from the peer; a container and an alias named by the bridge's DNS, also at 127.0.0.11; a connection out translated to the host's address; the tailnet's route kept; another network that cannot reach the container or name it until the container joins it, and not after it leaves; an internal network that reaches its own containers, has its own route and no default route and reaches nothing outside; the published port again after dockerd's restart, which systemd reports done with a new invocation, and the container started again by its restart policy; a stopped container's port closed, its translation and proxy gone; and, once the containers and networks are removed, no bridge, veth, rule or network namespace of Docker's left, and the host's routes, rules and tables as they were.

A connection or name that a network refuses counts only when its client container ran and wget said why it failed: a time-out, or a connection refused or unreachable, for an address; a bad address for a name. A client that did not start, or another complaint, fails the check.

## Limits

The Docker storage and network checks run on x86-64 in QEMU with native snapshots. The suite's case [`overlay`](../../../../rach2/sys/fs/overlay/Readme.md#tests) uses the same disk to compare containerd's native and overlayfs snapshotters. A refusal across networks is judged after five seconds of the client's wait, since Docker drops what it refuses. Neither network path pings, since a container's raw sockets reach nothing ([rach2-containers(8)](../../../../man/man8/rach2-containers.8)).
