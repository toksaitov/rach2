# 92 everyday apps: what Docker measured

Docker's limits, store and networks on Rach2, with the same store measured on the Linux reference on native and on overlay snapshots, and the kernel faults the checks found. [The checks' Readme](../../tests/system/containers/docker/Readme.md) says what each case does and what each figure means. Card #6199 (92-34.2).

## The machines, 2026-12-16

* Rach2: the x86-64 kernel with the repairs below but ext2's, and the checks before the layers' case, in the console system with Docker's module and its fixture. QEMU with KVM on the testing host, 4 processors, 4 GiB. The store is `/data`, ext2 with blocks of 4 KiB, about 16 GiB, of which 13.2 GiB were free.
* The Linux reference: NixOS 27.05 on Linux 6.18.67, in QEMU with KVM on the same host, 8 processors, 8 GiB, through `nix/reference/run.sh start nix/containers/default.nix nix/containers/fixture.nix`. The store is the root, ext4, 63 GiB. The same `docker/guest.sh` ran there as root with `FILL=no`, with `D` set to the state directory, once on native snapshots and twice on overlay, by `rach2.containers.snapshotter = "overlayfs"` on a new disk.
* Docker 29.10.1, containerd 2.4.1, runc 1.6.0 on both.

Every check passed: on Rach2 those of both scripts with the fills, and e2fsck found the data file system clean after each run; on the reference the 35 checks of `docker/guest.sh` without the fills, in each of the three runs of the table below, and the 41 of it with the layers' case, below, once on native snapshots and once on overlay.

Both scripts passed on Rach2 again at `2c0bfd245`, with the layers' case and the ext2 repair below, on a generation that also carries its configuration and a source tree, 159,149 inodes in use on `/data` against 62,696. The store's figures were those of the table within 0.2%. The daemons' CPU was 0.6 to 2.7 times the table's, with the network check and a build of mine beside it on the host, so the table keeps the first run's.

## The store

Each step's KiB left in the store, the most it held at once, sampled every 100 ms, and the CPU time dockerd and containerd used. The fixture image is BusyBox alone, 2.3 MiB; the big image adds a layer of 192 MiB of random data to it. The overlay column gives its two runs.

| Step | Rach2, native | Linux, native | Linux, overlay |
|---|---|---|---|
| pull the fixture | 2340, 2340, 182 ms | 2388, 2388, 120 ms | 2328, 2328, 110 ms; 2200, 2200, 111 ms |
| a two-stage build | 4432, 4432, 1345 ms | 4424, 4424, 644 ms | 316, 324, 607 ms; 248, 248, 1382 ms |
| start and remove a container of it | 116, 3028, 950 ms | 116, 3012, 364 ms | 188, 288, 9776 ms; 0, 104, 155 ms |
| build the big image | 593372, 593388, 1925 ms | 592868, 592868, 1756 ms | 590104, 590112, 12569 ms; 590128, 590144, 6037 ms |
| start and remove a container of it | 128, 396628, 1658 ms | 4, 396104, 1240 ms | 4, 100, 1305 ms; 104, 192, 205 ms |
| remove it and its build cache | -596088, 209 ms | -595484, 139 ms | -590060, 1095 ms; -590068, 181 ms |
| load it from `docker save` | 395040, 395044, 1768 ms | 394644, 394644, 1361 ms | 393308, 393312, 1612 ms; 393312, 393316, 1288 ms |
| the store at the end, KiB and inodes | 948, 22 | 896, 38 | 900, 38; 416, 13 |

* Rach2's store takes what Linux's takes on the same snapshots, within 2% at each step and 0.2% at each step of the big image, and gives it all back at the end but about 1 MiB.
* On native snapshots a running container of the big image held 387 MiB, twice its 192 MiB layer, until it was removed; on overlay it held 0.1 to 0.2 MiB. The small build left 4.3 MiB on native and 0.2 to 0.3 MiB on overlay. That is what overlay saves: the copies at each container's start and at each step of a build.
* Overlay saves nothing on the big build, 576 to 580 MiB, three times its layer, or on a load, 384 to 386 MiB, twice its layer: the compressed content and the unpacked snapshot.
* The daemons' CPU on Rach2 was 1.1 to 2.6 times Linux's on the same snapshots, the most at the small build and start. On overlay it varied from run to run: 9.8 s and then 0.2 s for the small start, 12.6 s and then 6.0 s for the big build, against 1.8 s on native. The cause was not traced, since the choice below does not turn on it.

The Docker module uses native snapshots by default. Native costs the image's size twice for each running container and a few MiB for each build step. [rach2-containers(8)](../../man/man8/rach2-containers.8) says what room to keep. The table measures Docker's limits and store on that configuration.

## Containerd's overlay snapshotter on Rach2

On 2026-12-16, the standalone overlay check imported one Docker archive through containerd 2.4.1 on native and on overlayfs in x86-64 QEMU with KVM and a 4 KiB ext2 data partition. A container saw the whiteout and the opaque directory from the archive's second layer on both snapshotters. Containerd reported 33.4 MiB and 11 inodes in the writable native snapshot, and 20.0 KiB and 5 inodes in the writable overlay snapshot, before either wrote the 32 MiB payload.

The test killed the overlay writer after observing 3 MiB of its copy in the work directory. The upper had no published payload. Containerd restarted, the visible file's SHA-256 matched the original, and a new write-open copied the whole file. The running container renamed a lower file and the original image still had the old name in a fresh container. The harness powered off and e2fsck accepted the data file system. This check drives containerd through `ctr`; the Docker figures above use the daemon's native configuration.

## The layers

An image whose second layer removes a file, empties a directory and fills it again, renames a file and changes an owner and a setuid mode, over two hard links of its first, shows a container the second layer over the first on Rach2 and on both of Linux's snapshotters: as built, and again once extracted from `docker save` with no build cache left. A container's writes, a removal, a rename and a `user.` attribute on the image's files stay in the container, `docker diff` lists them, and the image keeps its own.

* The build left 6176 KiB on Rach2 and 6120 KiB on Linux's native snapshots, and 416 to 544 KiB on overlay.
* A layer carries no `user.` extended attribute, on Linux either: the tar of a RUN that set one held none for the file. The case sets one in a container instead.
* On overlay, a write in the second layer through one of two hard links made in the first split them: the image held two files, one with the write. Native snapshots kept them one file. Linux's overlay does so with `index=off`, which containerd mounts, so the case writes through neither.
* Shared mappings are not tried: the image has no program that maps a file. On native snapshots a container's file is a file of the store's ext2.

## A load cut short and a store out of room, on Rach2

* A load killed with both daemons once it had written 220 MiB left 226 MiB (231480 KiB). After the restart the earlier image and the volume were whole, the load succeeded again, and `docker image prune -f` freed what the killed one left, all but 16 KiB. containerd keeps what a load writes under a lease that expires after 8 hours, which the prune ends. On Linux the same kill left 239 to 285 MiB, by where it fell, and the prune freed all of it.
* Filled to the reserve that rach2-containers(8) asks for, 1 GiB on this store, so that 1012 MiB were left to users and 1832 MiB to root, the big image loaded, 386 MiB, and ran whole.
* Filled past it, with 288 MiB left to root, the load printed `Loaded image` and `Error unpacking image ...: no space left on device`, and exited 0, which is Docker's way; 32 KiB were left. The daemons answered and the volume's data was whole. With the room back and the daemons restarted, the earlier image and the volume were whole, the image the load kept unpacked at its first run and ran whole, the prune freed all but 16 KiB, and the load succeeded.

## Limits, on Rach2

* Memory, `--memory 32m --memory-swap 32m`: a container past its limit ends with 137 and Docker reports `OOMKilled`; in a running container, a process past it is killed, `memory.events` counts one `oom_kill` and the container goes on.
* Processes, `--pids-limit 12`: a shell that starts 30 leaves the group at no more than 12, and `pids.events` counts the forks refused.
* CPU, `--cpus 0.25`: `cpu.max` is `25000 100000`. Over 20 periods a busy loop used 487654 us, 24.4 ms of each 100 ms, and 25 of the 26 periods it had run in were throttled. Linux gave 500496 us, and 25 of 26. Before `cpu.max` held, the container's group had used about 1 s, while runc started it.
* `docker pause` freezes the group, which then uses no CPU, and `docker unpause` thaws it.
* Devices and privileges: by default a container makes a node of `/dev/mem`'s number and cannot open it, cannot mount, set its host name or change a link, and runs under seccomp. `--cap-add`, `--device` and `--device-cgroup-rule` grant those, and `--cap-drop MKNOD`, `--read-only` and `--user` with `no-new-privileges` take away what each names, as on Linux.

## Networks, on Rach2

`network/guest.sh` passed twice, with a peer at 192.0.2.0/30 in a namespace of its own and a tailnet made as Tailscale makes it. A port published on loopback and one on every address answer from the host's address and from the peer. The bridge's DNS names a container and an alias, also at 127.0.0.11. A connection out reaches the peer from the host's address. Another network reaches the container only while it is joined to it, and an internal network reaches nothing outside. The published port answers again after dockerd's restart. Once the containers and networks are removed, the host's links, routes, rules and nftables tables are as they were, the tailnet's among them.

## Kernel faults the checks found

Each was traced on Rach2 to the call that failed, where the same use worked on the Linux reference, and is on `milestone/92-apps` by the commit named.

* `8a6262fa4`: a network namespace bound to a file ended with its last process, and a tree attached under a shared bind of a directory onto itself was copied into itself, which doubled the path of every mount under it. Namespaces now have a file system of their own, as Linux's nsfs, and an attached tree gets no copy of itself.
* `397dd253c`: a netlink `sendmsg` in any namespace but the first was refused with ENETUNREACH, so nft's batch in a container's namespace was never carried out.
* `c6d327eb8`: `SO_ATTACH_FILTER` on a TCP socket was refused with ENOPROTOOPT, so Docker could not keep a published port, which it holds behind a filter that drops everything until its rules stand. TCP now runs the filter on each segment, and an accepted connection gets a copy of its listener's.
* `4b20827cd`: TCP judged a segment's source address in the namespace of whatever sent it, not in its connection's, so every segment a container sent from its own address was refused. TCP between a container and anything over its veth hung; loopback worked. The base kernel failed alike.
* `658ebde92`: a rule delete that names a table and no chain, which `nft flush table` sends, was refused with EOPNOTSUPP, so Docker deleted and made its tables again at each start. It now removes the rules of every chain of the table.
* `9e8ebd2df`: `cpu.stat` held only `usage_usec`. It now gives `nr_periods`, `nr_throttled` and `throttled_usec` as Linux does, with `nr_bursts` and `burst_usec` at 0.
* `dae6dacde`: ext2 found a regular file's path by walking the volume from its root, about 6 s on a data partition that holds the Nix store, and runc reads the path of a descriptor three times for each of a container's binds, so each start took a minute once the generation carried a source tree. A file's node now keeps the directory that last named it, which is looked in first; the walk is left for a file that directory no longer names.

## Differences from Linux left for later

None of these stops a check or a program the milestone targets.

* `ip netns add` and `ip netns list` print `RTNETLINK answers: Operation not supported`, since namespace IDs are not served; the namespaces work.
* `ip link delete` of a TUN device is refused; `ip tuntap del` removes it.
* Raw and packet sockets in any namespace but the first reach nothing, so `ping` from a container fails and no unsolicited ARP goes out.
* A namespace has IPv4 alone, so Docker's IPv6 networks are not tried.
* There is no cpuset or io controller, and `cpu.stat` has no `user_usec` or `system_usec`.
* `/sys/class/net/BRIDGE/bridge/stp_state` and a port's `brif` state are absent, and so are `/proc/sys/net/ipv4/ip_local_reserved_ports`, `kernel/threads-max` and `kernel/keys/root_maxkeys`.
* `ss` on the host lists the sockets of containers, and `/proc/net/tcp` read in a container's namespace is empty.
* dhcpcd gives Docker's veths and bridges an IPv4 link-local address. That is NixOS's configuration, and Linux does the same.
