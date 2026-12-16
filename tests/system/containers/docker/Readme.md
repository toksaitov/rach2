# Docker's limits, storage and networks

Two checks run Docker on Rach2, in the console system of [systemd](../../systemd/check.py) with the [Docker module](../../../../nix/containers/Readme.md) and its fixture, and judge what the daemons, the containers and the kernel count. `docker/guest.sh` drives the limits and the store: memory, process and CPU limits, a pause, the refusals of devices and privileges, a two-stage build and its cache, the layers' removals, renames, links, owners and modes and a container's writes over them, a load killed while it unpacks, and the store filled to its reserve and past it, and it measures what each step costs the store. `network/guest.sh` drives the networks: ports published to the host and to a peer outside, the bridge's DNS, outgoing NAT, isolation between networks and of an internal one, a restart of dockerd, and removal that leaves the host's routes, rules and tables as they were, beside a tailnet's. `check.py` boots the disk for either, runs the script, powers the machine off from its shell and has e2fsck read the data file system it left.

## Running

```sh
sh tests/system/containers/docker/run.sh [--keep]
sh tests/system/containers/network/run.sh [--keep]
```

from the top of the tree. Each needs Nix and runs on x86-64 alone: it builds the kernel, nix-init and the generation, writes `build/nix/containers.disk` with the systemd check's `mkdisk.sh` when the generation changed, and boots an overlay of it under `build/tmp` through `docker/check.py`, which takes the script's name, `docker` or `network`, and the disk. It prints the script's `measure:` lines, then `docker: pass` or `network: pass`, or `fail:` with the `bad:` lines, an e2fsck fault or the script's stop, and the directory kept with the console. QEMU uses KVM where the host has it; `RACH2_QEMU_ACCEL=kvm` makes a run fail at once rather than fall back to TCG, which is ten times slower. The storage check writes some 13 GiB to the overlay, which it removes at the end.

## Results

Measured on 2026-12-16 with Docker 29.10.1 and containerd 2.4.1 on native snapshots: every check of both scripts passes, and e2fsck finds the data file system clean after each. An image of 192 MiB takes 395 MiB of the store once loaded, its compressed content and its unpacked snapshot; its build leaves 593 MiB with the build cache, and each start of a container copies the image, so that the store holds 396 MiB more while it runs. Removal and `docker image prune` give back all but a few KiB, and the killed and the failed load leave nothing once pruned. A container under `--cpus 0.25` used 488 ms of 20 periods of 100 ms.

## Design

`docker/guest.sh` serves the fixture's pinned image from its registry on loopback and checks, in order:

* memory: a container past `--memory 32m` is killed with status 137 and `OOMKilled`, and a process `docker exec` starts past the limit is killed while the container goes on, its `memory.events` counting the kill.
* processes: under `--pids-limit 12` the forks stop at the limit, which `pids.events` counts.
* CPU: under `--cpus 0.25` a busy container is throttled in each period and uses a quarter of a processor's time, within a fifth, judged over 20 periods by `cpu.stat`, since runc starts before it writes `cpu.max`; `docker pause` freezes its cgroup, whose time then stands still, and `docker unpause` thaws it.
* devices and privileges: a container makes a node of `/dev/mem`'s number and cannot open it, cannot mount, set its host name or change a link, and runs under seccomp; `--cap-add SYS_ADMIN`, `--cap-add NET_ADMIN`, `--device` and `--device-cgroup-rule` grant those; `--cap-drop MKNOD`, `--read-only` with a tmpfs, `--user` and `no-new-privileges` take away what each names.
* build: a two-stage build, and the same build again from the cache of its `RUN` and `COPY`, with the same image; a named volume with a MiB of random data.
* layers: an image whose second layer removes a file, empties a directory and fills it again, renames a file and changes a file's owner and a setuid mode, over two hard links of the first, which a container sees as the second layer leaves them, as built and again once extracted from `docker save` with no build cache left; a container that writes, removes and renames the image's files and sets a `user.` extended attribute, which `docker diff` lists and the image does not take. A layer carries no `user.` attribute, on Linux either, and a write in a later layer through one of two hard links splits them on overlay, as on Linux, so neither is judged in the image.
* store: an image of 192 MiB built, started, saved, removed and loaded; a load killed with both daemons while it unpacks, after which the earlier image and the volume are whole, what the load left runs whole or is absent, the load succeeds again and `docker image prune` frees what it left; the store filled to its reserve, 5% of the file system or 1 GiB, where a load succeeds; and past it, with 288 MiB left that root may write, where a load keeps the image's content and reports that it cannot unpack it for want of space, the daemons answer, the volume is whole, and once the room is back the earlier image and the volume are whole, the image the load kept unpacks and runs whole, the prune frees what was left and the load succeeds.

Each step of the store measures, by `df` and the cgroups of dockerd and containerd, the KiB it left, the most it held at once, sampled every 100 ms, the inodes and the daemons' CPU time.

`network/guest.sh` makes a peer outside the machine, in a namespace behind a veth pair at 192.0.2.0/30, which reports the source address of a request, and a tailnet's TUN device, routes in table 52, rule and nftables table, as Tailscale makes them. It then checks a port published on loopback and one on every address, reached from the host's own address and from the peer; a container and an alias named by the bridge's DNS, also at 127.0.0.11; a connection out translated to the host's address; the tailnet's route kept; another network that cannot reach the container or name it until the container joins it, and not after it leaves; an internal network that reaches its own containers, has no default route and reaches nothing outside; the published port again after dockerd's restart; a stopped container's port closed, its translation and proxy gone; and, once the containers and networks are removed, no bridge, veth, rule or network namespace of Docker's left, and the host's routes, rules and tables as they were.

## Limits

The Docker storage and network checks run on x86-64 in QEMU with native snapshots. The [standalone overlay check](../../../../rach2/sys/fs/overlay/Readme.md#tests) uses the same fixture disk to compare containerd's native and overlayfs snapshotters. A refusal across networks is judged after five seconds of the client's wait, since Docker drops what it refuses. Neither network path pings, since a container's raw sockets reach nothing ([rach2-containers(8)](../../../../man/man8/rach2-containers.8)).
