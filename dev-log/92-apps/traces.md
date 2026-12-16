# What the services ask of Linux

Systemd, udev, logind, the Nix daemon, containerd, runc, Docker, Tailscale and a FUSE daemon were traced on the Linux reference, each from its start through ordinary use to its stop. This file lists every call they made, with its options and the errors they met, beside what Rach2 does with it, by file and line, and the card that owns the file. It is the work of card #6106 (92-11).

Four sections matter most to whoever writes the kernel: what stops a service, what Rach2 accepts and ignores, the answer on nftables and the answer on udev and logind. The call tables are for looking things up.

The lines of Rach2's code are those of commit `35031d5a2b`, and a path with no directory is under `rach2/sys/`. "none" in a card column means that no card of the final plan owns the file. The service names in the tables are short: "docker" is dockerd, containerd, its shim, runc and docker-proxy; "udev" is udevd, its workers and `udevadm`; "nix" is the daemon and the process it becomes a builder in; "fuse" is sshfs and `fusermount3`.

## How it was traced

The guest is the reference system of `nix/reference/` with a module of its own for each trace: NixOS 27.05 on Linux 6.18.67 in QEMU with KVM. The versions are systemd 262.2, dbus-broker 37, polkit 128, Docker 29.10.1, containerd 2.4.1, runc 1.6.0, Tailscale 1.106.5 against a headscale 0.29.8 in the same guest, nft 1.1.7, iptables 1.8.13, Nix 2.35.6, fuse3 3.18.2, sshfs 3.7.7 and strace 7.3.

* A daemon is started by `strace -D -ff -yy -s 300 -o FILE PROGRAM` in its unit. `-D` makes strace the child, so that the daemon keeps the process number systemd expects.
* The boot is traced from process 1. The initial RAM disk's `switch-root` starts a script in place of systemd, and the script runs systemd under strace. The trace has a login, a graphical session, hardened units, a socket, a timer, a reload, a re-execution, restarts of logind, journald and udevd, a trigger, a freeze, a user's manager, and a USB device added and removed.
* The shutdown cannot be traced by strace to its end, since systemd stops every process first. Its last part is from the kernel's own record of system calls, printed to the console.
* A missing call is imitated by `strace --inject=CALLS:error=ENOSYS`. A refused option is imitated by a seccomp filter that process 1 gets before systemd and every process inherits. The filter answers as Rach2 answers.

What these methods do not show:
* A call that does nothing and reports success looks the same as one that works. Those places were found by reading Rach2's code, and have a section of their own.
* A filter cannot change what a call returns in memory. The absence of `STATX_ATTR_MOUNT_ROOT`, of cgroup events and of sysfs entries is read from the code and was not tried alone.
* The reference hides the kernel's virtual terminals, as Rach2 has none.
* Bulk transfer over Tailscale was not measured.

## What stops a service

Each row was tried alone on the reference, with the rest of Linux as it is, but for the last two.

| Refused or missing | What happens | Rach2 | Card |
|---|---|---|---|
| `prctl(PR_SET_SECUREBITS)` | Nearly every unit fails, journald, udevd, logind and sshd among them. No login. | EINVAL, `syscall_proc.c:11903`. `task/6099` adds it. | #6099 |
| `prctl(PR_SET_KEEPCAPS)` | nsncd, polkit and systemd-oomd fail at the step USER. | EINVAL, `syscall_proc.c:11903`. `task/6099` adds it. | #6099 |
| `umount2` with `UMOUNT_NOFOLLOW` | journald fails at the step CREDENTIALS, then the D-Bus broker fails, so there is no bus. | EINVAL, `syscall_fs.c:6080` | #6098 |
| `mount` with `MS_MOVE` | The D-Bus broker, dhcpcd and systemd-oomd fail at the step NAMESPACE, when their private `/dev` is moved into place. | EINVAL, `fs/vfs.c:7773` | #6098 |
| `fsopen`, `fsconfig`, `fsmount`, `fspick`, `move_mount`, `open_tree`, `mount_setattr`, all missing | No login; units fail at the step CREDENTIALS. | ENOSYS | #6098 |
| `bpf`, missing | No container and no build step starts: runc stops at `bpf_prog_query(BPF_CGROUP_DEVICE)`. Systemd starts everything, and `DeviceAllow=` and `DevicePolicy=` are silently not enforced. | ENOSYS | #6104 |
| `TUNSETIFF` with `IFF_VNET_HDR` | Tailscale cannot open its interface: it asks again without a second queue, never without the header. Read in its source, not tried. | EINVAL, `network/driver/tap.c:365` | #6101, #6197 |
| `/sys/class/tty` without the serial port | Systemd waits 90 seconds for `dev-ttyS0.device`, and the serial login fails. Seen when udevd could not start; the same wait follows from a missing directory. | absent, `fs/sysfs.c` | #6103 |

What was refused alone and cost no service:
* `MS_NOSYMFOLLOW`: one warning at the start.
* `PIDFD_*` requests, `SO_PEERPIDFD`, `SO_PASSPIDFD`, `SO_PEERGROUPS`, `SO_PASSRIGHTS`. Without `SO_COOKIE` journald logs a line for each stream.
* `PR_SET_MM`, `PR_SET_MDWE`, `PR_SET_VMA`, and seccomp's `NEW_LISTENER`.
* `name_to_handle_at` with `AT_HANDLE_MNT_ID_UNIQUE`, `F_DUPFD_QUERY`, `reboot(CAD_ON)`.
* `AF_VSOCK`, raw packet sockets, the audit and xfrm netlink protocols, MPTCP.
* The disk and terminal requests that Rach2 lacks, with `FS_IOC_FSGETXATTR` and `FS_IOC_FIEMAP`. udevd logs an error for each empty loop device.
* Every extended attribute call: systemd says nothing, and udevd logs each access list it could not set. A unit that puts file capabilities on a program fails, but Rach2 keeps `security.capability` on ext2 and tmpfs.
* `keyctl`, `add_key`, `quotactl`, the `*xattrat` calls, `finit_module`, all missing together.
* Docker and Tailscale ran with the mount calls, `keyctl` and the rest missing, as long as `bpf` was there.

## What Rach2 accepts and ignores

None of these shows in a trace. Each is a success that did nothing.

| Call | Accepted and ignored | Who relies on it | Place | Card |
|---|---|---|---|---|
| `mount` | `MS_SHARED`, `MS_PRIVATE`, `MS_SLAVE`, with or without `MS_REC` | Systemd, runc, dockerd and Nix, to keep a service's mounts from the host | `syscall_fs.c:5986` | #6098 |
| `mount` | What is past 128 bytes of data, 64 of source and 16 of type | containerd's overlay, whose data was 400 bytes with two lower layers and longer with more, and Docker's source paths of 103 | `syscall_fs.c:5978` | #6098 |
| `inotify_add_watch` | A watch of a node of `/dev`, `/proc` or `/sys` | udevd on every disk; systemd on `cgroup.events`, `memory.events` | `syscall_fs.c:14412` | #6098, #6103 |
| `setsockopt` at `SOL_SOCKET` | `SO_MARK` | Tailscale, for its own packets past its own routes | `syscall_net.c:2791` | #6102 |
| | `SO_ATTACH_FILTER`, `SO_DETACH_FILTER`, `SO_LOCK_FILTER` | dockerd, which holds a published port with a filter that drops everything until its rules stand; dhcpcd; systemd and logind on the uevent socket, which check each message again | `syscall_net.c:2791` | #6102 |
| | `SO_REUSEPORT`, `SO_RXQ_OVFL`, `SO_SNDBUF`, `SO_RCVBUFFORCE`, `SO_SNDBUFFORCE`, `SO_PRIORITY`, `SO_SNDTIMEO` | Tailscale, dockerd, udevd | `syscall_net.c:2791` | #6102 |
| `setsockopt` at `SOL_IP`, `SOL_TCP`, `SOL_UDP` | `IP_PKTINFO`, `IP_TOS`, `IP_RECVERR`, `TCP_NODELAY`, `UDP_GRO` | docker-proxy needs the address `IP_PKTINFO` gives; Tailscale joins packets by `UDP_GRO`; glibc's resolver sets `IP_RECVERR` in Nix; sshd sets `IP_TOS` | `syscall_net.c:2913` | #6102 |
| `getsockopt` | An unknown option reads as 0 with success; `SO_RCVTIMEO` and `SO_SNDTIMEO` read as 0 | Tailscale asks for `UDP_SEGMENT`, takes the success as support and then sends joined packets | `syscall_net.c:3178` | #6102 |
| `sendmsg` | Control data on an IPv4 socket, `IP_PKTINFO` and `UDP_SEGMENT` among it | dockerd, docker-proxy, Tailscale | `syscall_net.c:4136` | #6102 |
| netlink `setsockopt` | `NETLINK_PKTINFO`, `NETLINK_GET_STRICT_CHK`, `NETLINK_BROADCAST_ERROR` | systemd, udevd, Tailscale. A dump with a filter then answers with everything | `network/socket/netlink.c:509` | #6101 |
| Unix `setsockopt` | `SO_REUSEADDR`, `SO_KEEPALIVE`, `SO_BROADCAST`, `SO_RCVLOWAT`, `SO_SNDLOWAT`, `SO_LINGER` | dockerd and systemd set `SO_REUSEADDR`, which has no effect there on Linux either | `ipc/unix.c:2027` | none |
| `epoll_ctl` | `EPOLLWAKEUP` | nobody here | `io/epoll.c:982` | none |
| `DeviceAllow=` in a unit | Systemd itself, when `bpf` is missing | every unit with `PrivateDevices=` or `DevicePolicy=` | no `bpf` | #6104 |

## Does one firewall interface serve both Docker and Tailscale?

Yes, nftables alone. `x_tables`, `ip_tables`, `ip6_tables`, `ebtables` and `nft_compat` were kept from loading, nothing asked for them, and everything worked: Docker's pull, two-stage build, published ports, user-defined and internal networks, names between containers, an IPv6 network and its limits; Tailscale's login, names, SSH port, shields, netfilter off and on, restart and stop.

What the configuration must say:
* Docker: `firewall-backend` is `nftables`, and the service's path holds `nft`, by `virtualisation.docker.extraPackages`. IPv6 forwarding must be on for an IPv6 network.
* Tailscale: `TS_DEBUG_FIREWALL_MODE=nftables`.
* NixOS's firewall: `networking.nftables.enable = true`.

Both daemons run `iptables` and `ip6tables` at their start to remove an older mode's rules. NixOS's speak nftables' netlink, and their failure is ignored.

| From | What the kernel receives over `NETLINK_NETFILTER` |
|---|---|
| nft, run by Docker as `nft -f -` | `GETGEN`, dumps of `GETTABLE` and `GETSET`, then one batch with no acknowledgement asked: `NEWTABLE`, `NEWCHAIN`, `NEWRULE` with `APPEND`, `NEWSET`, `NEWSETELEM`, `DELRULE`, `DELCHAIN`, `DELSETELEM` |
| tailscaled's own client | The same changes, each in a batch with `ACK`, and each `NEWRULE` with `ECHO`, whose reply carries the rule's handle. `NEWRULE` without `APPEND` inserts at the front. Dumps of tables, chains and rules |
| iptables | `GETGEN`, `GETCHAIN` of one name, which must fail with ENOENT, `NEWCHAIN` with `EXCL`, `DELCHAIN` with `NONREC`, dumps |
| dockerd | ctnetlink's `CT_GET` dump and `CT_DELETE`, for both families |

| Part | What the two programs and the firewall use |
|---|---|
| Chains | `filter` at prerouting -300, -150 and -140, input 0, forward 0, output -150; `nat` at prerouting -100, output -100, postrouting 100 |
| Loads | `meta` nfproto, l4proto, iifname, oifname, mark; `payload` of the network and transport headers; `ct` state and mark; `fib daddr type`; `fib saddr . mark oif present` |
| Writes | `meta mark`, `ct mark` |
| Tests | `cmp`, `bitwise`, `lookup` in a set, its inverse and a verdict map, `counter`, `immediate` |
| Translation | `masq`; destination address and port; source port alone |
| Sets | verdict maps keyed by an interface's name of 16 bytes, constant sets, one named set of a concatenation with intervals |
| Not used | limit, log, reject, queue, goto, set timeouts, flow tables, stateful objects, the `route` chain type |

Docker sets rules inside each container on a user-defined network, so the tables belong to the network namespace. Tailscale also adds five routing rules, by the mark 0x80000 under the mask 0xff0000, and routes in table 52. The rules whole are at the end of this file.

## What do udev and logind need?

Logind works with no virtual terminals. What Rach2 lacks is in `/sys`.

Needed for a boot without a wait:
* `/sys/class/tty` with `console/active`, `tty0/active` and a directory for each serial port, with `dev`, `uevent` and `subsystem`, and their uevents. Process 1 reads `console/active` ten times in a boot.
* Uevents for disks, partitions, loop devices and network interfaces when they are added, changed and removed. Their `uevent` files exist, and nothing is sent. Sound, rtc, mem and misc devices need them too.
* `IN_CLOSE_WRITE` on a block node. udevd watches every disk, and on that event writes `change` to the disk's `uevent`.

Needed for what a session gets:
* `/sys/class/sound`, and `/sys/class/misc` for `fuse`, `rfkill`, `kvm`, `uinput`, `tun` and `loop-control`. udevd sets the group, mode and links of a node only when its device is in `/sys`.
* `/sys/dev/char/M:N` and `/sys/dev/block/M:N` for each device logind gives. Rach2 has them for graphics, input, video and udmabuf, and for disks.
* The properties behind the tags logind looks for: `master-of-seat` on the graphics card and its connectors, `power-switch` on the power button's input, `uaccess`, `seat`. Systemd itself looks for the tag `systemd`, on serial terminals, disks, interfaces, the modules fuse and configfs, and `dmi/id`.

Read, and may be absent: `/sys/module/*/initstate`, `/sys/class/leds`, `/sys/class/mem`, `/sys/bus/*/drivers`, `/sys/firmware/dmi`, `/sys/class/dmi/id/uevent`, USB's `descriptors`, `/sys/bus/pci/slots`.

How udevd works on a device:
* It receives uevents on a netlink socket with a buffer of 128 MiB, asked for by `SO_RCVBUFFORCE`, and passes each to a worker in the group `workers` of its own cgroup. It stops the workers by `cgroup.kill`.
* It opens every path by its parts, with `O_PATH`, and asks `statx` of each. One boot made 123,000 such calls.
* On a node it calls `fchownat` and `fchmodat2` with `AT_EMPTY_PATH`, `utimensat`, and for `uaccess` reads and sets `system.posix_acl_access` by `/proc/self/fd/N`. Rach2 has access lists on ext2 alone, so an account needs the groups `audio`, `video`, `input` and `render`.
* It makes the links `/dev/disk/by-*`, `/dev/input/by-*`, `/dev/dri/by-path` and `/dev/snd/by-path`, writes `auto` to `power/control`, and keeps its records in `/run/udev/{data,links,tags,watch}`.

At the start `udevadm trigger --type=all --action=add` writes `add` to every `uevent` file, in the order module, block, tpmrm, net, tty, input: 717 writes on the reference. Every such file must take the write.

Logind opens `/dev/input/event*` and the graphics card, uses `EVIOCREVOKE`, `EVIOCGSW`, `EVIOCGKEY`, `EVIOCSMASK` and the DRM master requests, all of which Rach2 has, makes its records in `/run/systemd/{seats,sessions,users}` with `O_TMPFILE` and `linkat`, and reads `/proc/N/{cgroup,comm,environ,sessionid,stat,status}`.

## Systemd, from process 1 to the shutdown

Process 1 makes each service in three steps that a kernel sees apart: `clone3` with `CLONE_VM`, `CLONE_VFORK`, `CLONE_PIDFD`, `CLONE_CLEAR_SIGHAND` and `CLONE_INTO_CGROUP`, then `systemd-executor`, then the program. The executor does the work: it sets the limits, joins a new session keyring, makes the mounts in `/run/systemd/mount-rootfs`, moves them into place by `pivot_root(".", ".")` and `umount2(".", MNT_DETACH)`, drops capabilities one by one, loads the seccomp filters and calls `execve`.

Credentials are a file system of their own for each unit: `fsopen("tmpfs")`, `fsconfig` with `noswap`, `size`, `nr_inodes` and `mode`, `fsmount`, then a remount read-only and `umount2` with `UMOUNT_NOFOLLOW`. `ProtectProc=` and `ProcSubset=` are `fsopen("proc")` with `hidepid` and `subset`. Systemd tests whether the kernel names a wrong option by `fsconfig(FSCONFIG_SET_FD, "adefinitelynotexistingmountoption")`, which must be EINVAL.

What it uses of a cgroup, all of it in version 2:
* Writes: `cgroup.subtree_control` (`+cpu +io +memory +pids`, `-cpuset`), `cgroup.procs`, `cgroup.freeze`, `cgroup.kill`, `cpu.idle`, `cpu.max`, `cpu.weight`, `io.weight`, `memory.{min,low,high,max,oom.group,swap.max,zswap.max,zswap.writeback}`, `pids.max`, and a threshold to `{cpu,io,memory}.pressure`. `io.bfq.weight` may be absent.
* Reads: `cgroup.controllers`, `cgroup.procs`, `cpu.stat`, `io.stat`, `memory.{current,peak,events,swap.current,swap.peak,zswap.current}`, `pids.current`.
* Watches: `IN_MODIFY` on `cgroup.events`, which tells it that a service has ended, and on `memory.events`. Rach2 takes the watch and reports nothing.
* Extended attributes: `trusted.invocation_id`, `user.invocation_id`, `trusted.delegate`, `user.delegate`, `user.oomd_*`, `user.coredump_receive`, `user.journald_log_filter_patterns`, `user.survive_final_kill_signal`. It goes on without them.

It mounts cgroup2, bpf, pstore, securityfs, debugfs, tracefs, configfs, hugetlbfs, mqueue and fusectl, and skips one that the kernel does not name in `/proc/filesystems`. It reads `/proc/sys/kernel/{pid_max,threads-max,cap_last_cap,ngroups_max,osrelease,overflowuid,overflowgid,printk_devkmsg,random/boot_id}`, `/proc/sys/fs/{nr_open,file-max}`, `/proc/sys/net/unix/max_dgram_qlen`, `/proc/{devices,swaps,meminfo,cpuinfo,cmdline}`, `/proc/pressure/*`, and `/proc/self/{mountinfo,status,coredump_filter,oom_score_adj,uid_map,gid_map}`, and writes `/proc/sys/kernel/core_pattern`.

The shutdown, in order:
* `mlockall(MCL_CURRENT)` and `mlockall(MCL_FUTURE | MCL_ONFAULT)`, `reboot(CAD_ON)`, `sync`.
* `kill(-1, SIGSTOP)`, `kill(-1, SIGTERM)`, `kill(-1, SIGCONT)`, a wait, and the same with SIGKILL. It looks at each process that stays with `pidfd_open` and `PIDFD_GET_INFO`.
* Unmounts, each in a child process so that one that hangs does not hold the rest; then swap, loop devices, MD and device mapper.
* `mount` with `MS_REC | MS_PRIVATE` on `/`, binds of `/dev`, `/proc`, `/sys` and `/run`, `pivot_root` into `/run/initramfs`, and `execve` of the program there, which unmounts the old root.
* `reboot(POWER_OFF)`.

## The Nix daemon's sandbox

The sandbox passed on the reference with one ID and with many, for a build, a check that builds twice, a failing build, two builds at once, a C program and the removal of a path.

The daemon makes the builder by `clone` with `CLONE_PARENT | CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET`, from a child of its own. Then:
* The daemon writes `uid_map`, `setgroups` and `gid_map`. With one ID the map has one line for user 1000 and one for group 100, and `setgroups` is `deny`. With many IDs, by `requiredSystemFeatures = [ "uid-range" ]`, the map is `0 872415232 65536`, `setgroups` is `allow`, and the builder is root in its namespace. Many IDs need `auto-allocate-uids` and the features `auto-allocate-uids` and `cgroups`.
* `MS_REC | MS_PRIVATE` on `/`, a bind of the new root on itself, a bind of the store with `MS_SHARED`, then each input by `open_tree(OPEN_TREE_CLONE | AT_RECURSIVE | AT_EMPTY_PATH)` and `move_mount` between descriptors. Without these calls it uses `mount(MS_BIND | MS_REC)` between `/proc/self/fd/N` paths, and everything passed so.
* New mounts of proc, tmpfs on `/dev/shm` with `size=50%`, and devpts with `newinstance,mode=0620`. With many IDs also sysfs on `/sys`.
* `pivot_root(".", "real-root")`, `chroot(".")`, `umount2("real-root", MNT_DETACH)`.
* A Landlock rule with `LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET`, from version 6 on. Without Landlock the build runs the same.
* A seccomp filter of 66 instructions that refuses a set-user-ID mode and extended attributes, `PR_SET_NO_NEW_PRIVS`, `personality`, and `setuid`, `setgid`, `setgroups`.
* At the end `kill(-1, SIGKILL)` as the build's user, and the files' times set to 1.

Linux refuses the new sysfs with EPERM when any part of the visible `/sys` is covered by another mount. The reference covers its virtual terminals, so there the build with many IDs fails with "mounting /sys: Operation not permitted" until that is taken away. On Rach2 nothing should cover `/sys`, and the same check should not be copied without need.

The rest of the daemon's work is ordinary: SQLite's record locks by `fcntl(F_SETLK)`, `flock` on the store's locks, a pseudo-terminal for each builder's output, whose end is EIO on the master, and `openat2` with `RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS` to unpack an archive.

## A FUSE daemon

sshfs, run by an ordinary user, passed a mount, listing, reading and writing, rename, links, truncation, modes, times, `statfs`, 4 MB of data each way, `flock` and an unmount.

* The daemon first calls `mount` itself and must get EPERM. It then runs the set-user-ID `fusermount3` with a Unix socket in `_FUSE_COMMFD`.
* `fusermount3` changes its file-system user and group by `setfsuid` and `setfsgid`, opens `/dev/fuse`, checks the place of the mount as the user, and mounts on `.`: `mount(SOURCE, ".", "fuse.sshfs", MS_NOSUID | MS_NODEV, "fd=4,rootmode=40000,user_id=1001,group_id=100")`, with `allow_other,default_permissions` in front when asked for. It sends the descriptor back by `SCM_RIGHTS`.
* The type has a subtype after the dot, which `task/6100` does not take yet. `/proc/self/mountinfo` must show `fuse.sshfs`, the source and `rw,user_id=1001,group_id=100`.
* It unmounts with `umount2("m", UMOUNT_NOFOLLOW)`, and with `MNT_DETACH` for `-z`.
* The daemon reads requests with a buffer of 1,052,672 bytes and answers by `writev`, from several threads. `task/6100` takes no vector yet. INIT asks for version 7.45 and gets the flags `0x73fffffb`, with `0x5ff` in the second word.
* The requests seen: LOOKUP, FORGET, GETATTR, SETATTR, READLINK, SYMLINK, MKDIR, UNLINK, RMDIR, RENAME2, LINK, CREATE, OPEN, READ, WRITE, STATFS, RELEASE, FLUSH, OPENDIR, READDIRPLUS, RELEASEDIR, GETXATTR, SETXATTR, LISTXATTR, COPY_FILE_RANGE and COPY_FILE_RANGE_64. The daemon answers ENOSYS to OPENDIR, the attribute calls and the copies, and the kernel then does not ask again. `task/6100` sends READDIR in place of READDIRPLUS, which libfuse takes.

| Event | What a program sees |
|---|---|
| The daemon is killed | ENOTCONN from every call on the mount, "Transport endpoint is not connected", and `fusermount3 -u` still unmounts it |
| The daemon is killed, mounted with `auto_unmount` | The helper's socket closes and it unmounts by itself |
| SIGTERM to the daemon | It unmounts and ends |
| An unmount while a file is open | EBUSY |
| The connection's end | `read` of `/dev/fuse` gives ENODEV |
| Another user, root among them, without `allow_other` | EACCES |

## containerd, runc and Docker

* Device rules: runc asks `BPF_PROG_QUERY` for the programs on the group, gets each by `BPF_PROG_GET_FD_BY_ID`, loads one of the type `BPF_PROG_TYPE_CGROUP_DEVICE` with the license "MIT", tries `BPF_PROG_ATTACH` with a bad descriptor and `BPF_F_REPLACE`, which must be EBADF, and attaches with `BPF_F_ALLOW_MULTI`. The programs had 2, 64, 69 and 74 instructions: `LDX` of a word from the context, `AND`, `RSH`, `MOV`, `JNE` and `EXIT`, with no map and no helper.
* Storage: containerd's overlay is mounted by `mount` with `workdir`, `upperdir`, `lowerdir` and `index=off`. runc mounts a small overlay over its own program by `fsopen` with `lowerdir` and `xino`, and goes on without it.
* Namespaces: `clone` with `CLONE_PARENT`, `setns` with `CLONE_NEWNET` and `CLONE_NEWNS`, and `pivot_root(".", ".")`.
* Limits: `memory.max`, `memory.swap.max`, `cpu.max`, `cpu.weight`, `pids.max`, `cgroup.freeze` for a pause, and `memory.events` to learn of a kill for lack of memory. The shim watches it by inotify.
* Network: veth pairs, a bridge and addresses by `NETLINK_ROUTE`, with `IFLA_NET_NS_FD`, `IFLA_MASTER`, `IFLA_TXQLEN` and `IFLA_MTU`. Docker answers names inside the container on 127.0.0.11, by two translations in the container's own tables.
* An unpacked layer is written with `fchownat`, `fchmodat`, `utimensat` and `mknodat`, and the overlay's whiteouts are character devices 0,0.
* Docker's seccomp filter answers ENOSYS to `clone3` in a container, and the C library then uses `clone`.

## Tailscale

* The TUN device: `TUNSETIFF` with `IFF_TUN | IFF_MULTI_QUEUE | IFF_NO_PI | IFF_VNET_HDR`, `TUNGETIFF`, which must give the same flags back, `TUNGETVNETHDRSZ`, which must give 10, `TUNGETVNETBE` and `TUNGETVNETLE`, and `TUNSETOFFLOAD`.
* What it can do without is in its source, `tun/tun_linux.go` of Tailscale's wireguard-go at 5d2f71d36889. On EINVAL it asks again without `IFF_MULTI_QUEUE`, and it goes on when the UDP bits of `TUNSETOFFLOAD` are refused. It never asks again without `IFF_VNET_HDR`, and it stops when `TUNSETOFFLOAD` refuses `TUN_F_CSUM | TUN_F_TSO4 | TUN_F_TSO6`.
* So Rach2 needs the header of 10 bytes before each packet, both ways, and must take what Tailscale then writes: a packet whose checksum is not finished, and a TCP packet larger than the MTU to be cut. It need not send such packets to Tailscale.
* With `IFF_MULTI_QUEUE` Tailscale also counts the directories `rx-N` and `tx-N` in `/sys/class/net/tailscale0/queues`. A device with one queue, which refuses the flag, needs none.
* Interfaces, addresses, routes in table 52 and the routing rules 5210, 5230, 5250 and 5270 by `NETLINK_ROUTE`, and a listener for their changes.
* The marks 0x80000 under 0xff0000 by `SO_MARK`, and `/proc/sys/net/ipv4/conf/all/src_valid_mark`.
* UDP sockets with `SO_REUSEPORT`, `SO_RXQ_OVFL`, `UDP_GRO`, `recvmmsg` and `sendmmsg`, and `UDP_SEGMENT` in a control message once `getsockopt` says that it is there.
* It watches `/etc/resolv.conf` through NixOS's resolvconf and gives the names back at its stop.

## Socket options

| Level and option | Set or asked by | Rach2 |
|---|---|---|
| Unix: `SO_PASSCRED`, `SO_PEERCRED`, `SO_TIMESTAMP`, `SO_PRIORITY`, `SO_SNDBUF`, `SO_RCVBUF` and their `FORCE` forms, `SO_SNDTIMEO`, `SO_TYPE`, `SO_DOMAIN`, `SO_ACCEPTCONN` | systemd, udev, logind, docker | Served, `ipc/unix.c:1960` |
| Unix: `getsockopt(SO_LINGER)` | docker | ENOPROTOOPT, `ipc/unix.c:2126`; Docker's use of it was not tried alone |
| Unix: `SO_PEERPIDFD`, `SO_PASSPIDFD`, `SO_PEERGROUPS`, `SO_PEERSEC`, `SO_COOKIE`, `SO_PASSRIGHTS`, `SO_PASSSEC` | systemd, udev, logind | ENOPROTOOPT, `ipc/unix.c:2034`, `2126`. `SO_PEERSEC` fails the same on the reference |
| Netlink: `SO_PASSCRED`, `NETLINK_ADD_MEMBERSHIP`, `NETLINK_EXT_ACK`, `NETLINK_LIST_MEMBERSHIPS`, `SO_RCVBUF`, `SO_TYPE` | systemd, udev, logind, tailscale | Served, `network/socket/netlink.c:509` |
| Netlink: `getsockopt(SO_PROTOCOL)` | systemd, udev | Reads as 0 with success, which is right for `NETLINK_ROUTE` alone, `syscall_net.c:3178` |
| Netlink: `NETLINK_PKTINFO`, `NETLINK_GET_STRICT_CHK`, `NETLINK_BROADCAST_ERROR`, `SO_ATTACH_FILTER`, `SO_RCVBUFFORCE`, `SO_SNDTIMEO`, `SO_RCVTIMEO` | systemd, udev, logind, tailscale | Accepted and ignored |
| TCP: `SO_REUSEADDR`, `SO_KEEPALIVE`, `TCP_KEEPIDLE`, `TCP_KEEPINTVL`, `TCP_KEEPCNT`, `IPV6_V6ONLY`, `SO_ERROR` | nix, docker, tailscale | Served, `syscall_net.c:2913` |
| TCP: `TCP_NODELAY`, `SO_MARK`, `SO_ATTACH_FILTER` | nix, docker, tailscale | Accepted and ignored |
| UDP: `IP_PKTINFO`, `IP_RECVERR`, `SO_MARK`, `SO_REUSEPORT`, `SO_RXQ_OVFL`, `UDP_GRO`, `SO_SNDBUFFORCE`, `SO_RCVBUFFORCE`, `SO_ATTACH_FILTER` | docker, nix, tailscale | Accepted and ignored |
| UDP: `IPV6_RECVPKTINFO` | docker | Served |
| `SO_BINDTODEVICE` | tailscale | Served, `syscall_net.c:2837` |

## Device requests

| Request | Asked by | Rach2 |
|---|---|---|
| `BLKGETSIZE64`, `BLKSSZGET` | systemd, udev | Served, `fs/devfs.c:181` |
| `BLKGETDISKSEQ`, `BLKIOMIN`, `BLKIOOPT`, `BLKGETZONESZ`, `CDROM_GET_CAPABILITY`, `CDROM_LAST_WRITTEN`, `FDGETFDCSTAT` | systemd, udev | ENOTTY. Linux too refuses the last three on a disk. #6103 |
| `LOOP_GET_STATUS64` | systemd, udev | Served; ENXIO for a loop device with no file |
| `EVIOCGABS`, `EVIOCGBIT`, `EVIOCGKEY`, `EVIOCGNAME`, `EVIOCGSW`, `EVIOCREVOKE`, `EVIOCSMASK` | udev, logind | Served |
| `DRM_IOCTL_SET_MASTER`, `DRM_IOCTL_DROP_MASTER` | logind | Served |
| `TCGETS`, `TCGETS2`, `TCSETS2`, `TCFLSH`, `TIOCGWINSZ`, `TIOCGPGRP`, `TIOCSPGRP`, `TIOCSCTTY`, `TIOCNOTTY`, `TIOCGPTN`, `TIOCSPTLCK` | all | Served, `syscall.c:2529` |
| `TIOCNXCL`, `TIOCVHANGUP`, `KDSIGACCEPT` | systemd | ENOTTY; systemd goes on. `kd.c:610`, #6103 |
| `KDSETMODE`, `KDSKBMODE` | systemd, of a serial line | ENOTTY on Linux too |
| `FS_IOC_GETFLAGS`, `FS_IOC_SETFLAGS`, `FICLONE` | systemd | Served |
| `FS_IOC_FSGETXATTR`, `FS_IOC_ENABLE_VERITY` | systemd, docker | ENOTTY; both go on |
| `PIDFD_GET_INFO`, `PIDFD_GET_MNT_NAMESPACE`, `PIDFD_GET_USER_NAMESPACE` | systemd, udev, logind | ENOTTY; systemd reads `/proc` in their place. `proc/pidfd.c` |
| `NS_GET_NSTYPE` | systemd | Served, `proc/ns.c:1718` |
| `SIOCGIFINDEX`, `SIOCGIFMTU`, `SIOCSIFMTU`, `SIOCSIFFLAGS` | nix, tailscale | Served |
| `SIOCETHTOOL` | udev | ENOTTY, `network/netif.c:739`. udevd went on from EOPNOTSUPP, Linux's answer where a driver lacks it. #6101 |
| `TUNSETIFF` with `IFF_VNET_HDR` | tailscale | EINVAL, `network/driver/tap.c:365`, and Tailscale stops. #6101 |
| `TUNGETVNETHDRSZ`, `TUNGETVNETLE`, `TUNGETVNETBE` | tailscale | EINVAL, `tap.c:902`. The size must be 10; EINVAL for the other two is taken as the machine's byte order. #6101 |
| `TUNSETOFFLOAD` | tailscale | Only 0 is taken, else EINVAL, `tap.c:930`. #6101 |
| `TUNGETIFF` | tailscale | Served |

## Every call

A call is in these tables when one of the traced services made it. "Served" means that Rach2 has it and that nothing in the code refuses the options listed. An errno under "Errors met" was met on Linux, and the caller went on.

### Files and mounts

| Call | Options | Errors met | Made by | Rach2 | Where | Card |
|---|---|---|---|---|---|---|
| `access` | `F_OK` `R_OK` `W_OK` `X_OK` | ENOENT | systemd, udev, logind, nix, docker, tailscale, fuse | Served. | `syscall_fs.c:14384` | #6098 |
| `close` |  | EBADF | systemd, udev, logind, nix, docker, tailscale, fuse | Served. | `syscall_fs.c:7455` | #6098 |
| `close_range` | `CLOSE_RANGE_UNSHARE` `CLOSE_RANGE_CLOEXEC` |  | systemd, udev, nix, docker, fuse | Served, `CLOSE_RANGE_UNSHARE` too. | `syscall_fs.c:7430` | #6098 |
| `copy_file_range` |  | EXDEV EINVAL | systemd, docker | Served. | `syscall_fs.c:18959` | #6098 |
| `dup3` | `O_CLOEXEC` |  | systemd, udev, docker, tailscale | Served. | `syscall_fs.c:23078` | #6098 |
| `faccessat` | `F_OK` `W_OK` | ENOENT | docker, tailscale | Served. | `syscall_fs.c:14670` | #6098 |
| `faccessat2` | `F_OK` `AT_SYMLINK_NOFOLLOW` `X_OK` `AT_EMPTY_PATH` `AT_EACCESS` `R_OK` `W_OK` | ENOENT | systemd, udev, logind, docker, tailscale | Served. | `syscall_fs.c:14681` | #6098 |
| `fadvise64` | `POSIX_FADV_RANDOM` |  | systemd, udev | Served. | `syscall_fs.c:7722` | #6098 |
| `fchmodat2` | `AT_EMPTY_PATH` `AT_SYMLINK_NOFOLLOW` |  | systemd, udev, nix | Served. | `syscall_fs.c:15452` | #6098 |
| `fchownat` | `AT_EMPTY_PATH` `AT_SYMLINK_NOFOLLOW` |  | systemd, udev, docker | Served. | `syscall_fs.c:15740` | #6098 |
| `fcntl` | `F_GETFL` `F_GETFD` `F_SETFD` `F_DUPFD_CLOEXEC` `F_DUPFD_QUERY` `FD_CLOEXEC` `F_ADD_SEALS` `F_SETFL` `F_SETLKW` `F_UNLCK` `F_DUPFD` `F_WRLCK` `F_SETLK` `F_RDLCK` `F_OFD_SETLKW` `F_GETLK` `F_GET_SEALS` `F_SETPIPE_SZ` `F_OFD_GETLK` | EAGAIN EBADF EINVAL | systemd, udev, logind, nix, docker, tailscale, fuse | `F_DUPFD_QUERY` is EINVAL, and systemd compares another way. Record locks, open file description locks, seals and pipe sizes are served. | `syscall_fs.c:19569` | #6098 |
| `fgetxattr` |  | ENODATA | systemd, udev, logind | As `setxattr`. | `syscall_fs.c:7960` |  |
| `flistxattr` |  | EOPNOTSUPP | systemd | Served. | `syscall_fs.c:8055` | #6098 |
| `flock` | `LOCK_EX` `LOCK_SH` `LOCK_NB` `LOCK_UN` | EAGAIN | systemd, udev, nix, docker, fuse | Served. | `syscall_fs.c:19402` | #6098 |
| `fsconfig` | `FSCONFIG_SET_STRING` `FSCONFIG_SET_FLAG` `FSCONFIG_CMD_CREATE` `FSCONFIG_CMD_RECONFIGURE` `FSCONFIG_SET_FD` | EINVAL | systemd, docker | ENOSYS. |  | #6098 |
| `fsetxattr` |  | EPERM | systemd, udev, logind | As `setxattr`. | `syscall_fs.c:7960` |  |
| `fsmount` | `FSMOUNT_CLOEXEC` `MOUNT_ATTR_NOSYMFOLLOW` `MOUNT_ATTR_NOSUID` `MOUNT_ATTR_NODEV` `MOUNT_ATTR_NOEXEC` `MOUNT_ATTR_RDONLY` |  | systemd, docker | ENOSYS. |  | #6098 |
| `fsopen` | `FSOPEN_CLOEXEC` |  | systemd, docker | ENOSYS. |  | #6098 |
| `getxattr` |  | ENODATA | systemd, udev, logind, fuse | As `setxattr`. | `syscall_fs.c:7960` | #6103, #6104 |
| `inotify_add_watch` | `IN_MODIFY` `IN_MOVED_TO` `IN_CREATE` `IN_MOVE_SELF` `IN_DELETE_SELF` `IN_DONT_FOLLOW` `IN_ATTRIB` `IN_CLOSE_WRITE` `IN_DELETE` `IN_ONLYDIR` `IN_CLOSE_NOWRITE` `IN_MOVED_FROM` | ENOENT | systemd, udev, logind, docker | A watch of a node of `/dev`, `/proc` or `/sys` succeeds and reports nothing. `task/6098` reports opens and closes of device nodes. `cgroup.events` and `memory.events` need the cgroup file system to report changes. | `syscall_fs.c:14412` | #6098, #6103 |
| `inotify_init1` | `IN_NONBLOCK` `IN_CLOEXEC` |  | systemd, udev, logind, docker | Served. | `io/inotify.c:540` | #6103 |
| `lgetxattr` |  | ENODATA | systemd, docker | Served. | `syscall_fs.c:8031` | #6098 |
| `linkat` | `AT_EMPTY_PATH` | EEXIST | systemd, logind, docker | Served. | `syscall_fs.c:16677` | #6098 |
| `listmount` | `LSMT_ROOT` |  | fuse | ENOSYS; `fusermount3` goes on. |  | #6098 |
| `lseek` | `SEEK_CUR` `SEEK_END` | ESPIPE ENODEV | systemd, udev, logind, nix, docker, tailscale, fuse | Served. | `syscall_fs.c:8598` | #6098 |
| `memfd_create` | `MFD_CLOEXEC` `MFD_NOEXEC_SEAL` `MFD_ALLOW_SEALING` |  | systemd, udev | Served. | `syscall_fs.c:19226` | #6098 |
| `mkdir` |  | EEXIST | systemd, udev, nix, docker | Served. | `syscall_fs.c:20361` | #6098 |
| `mkdirat` |  | EEXIST | systemd, udev, logind, nix, docker, tailscale | Served. | `syscall_fs.c:20382` | #6098 |
| `mknodat` |  | EEXIST EPERM | systemd, docker | Goes past the device policy; `task/6098` asks it. | `syscall_fs.c:20534` | #6098 |
| `mount` | `MS_BIND` `MS_REMOUNT` `MS_RDONLY` `MS_NOSUID` `MS_NODEV` `MS_NOEXEC` `MS_REC` `MS_SLAVE` `MS_SHARED` `MS_STRICTATIME` `MS_MOVE` `MS_NOSYMFOLLOW` `MS_PRIVATE` `MS_RELATIME` | EPERM | systemd, udev, nix, docker, fuse | Type at most 16 bytes, source 64 and data 128, cut off without an error (`:5978`). `MS_SHARED`, `MS_PRIVATE` and `MS_SLAVE` succeed and do nothing (`:5986`). `MS_MOVE` and `MS_NOSYMFOLLOW` are EINVAL (`fs/vfs.c:7773`). | `syscall_fs.c:5975` | #6098 |
| `mount_setattr` | `MOUNT_ATTR_NOSUID` `AT_SYMLINK_NOFOLLOW` `AT_RECURSIVE` `AT_EMPTY_PATH` `MOUNT_ATTR_NODEV` `MOUNT_ATTR_NOEXEC` `MOUNT_ATTR_RDONLY` `MOUNT_ATTR_IDMAP` | EINVAL | systemd, udev, docker | ENOSYS. runc and Docker fall back to a remount. |  | #6098 |
| `move_mount` | `MOVE_MOUNT_F_EMPTY_PATH` `MOVE_MOUNT_BENEATH` `MOVE_MOUNT_T_EMPTY_PATH` |  | systemd, nix | ENOSYS. |  | #6098 |
| `name_to_handle_at` | `AT_EMPTY_PATH` `AT_HANDLE_MNT_ID_UNIQUE` `AT_HANDLE_FID` `AT_SYMLINK_FOLLOW` |  | systemd, udev, logind | `AT_HANDLE_MNT_ID_UNIQUE` is EINVAL; systemd asks again without it. | `syscall_fs.c:13735` | #6098 |
| `newfstatat` | `AT_SYMLINK_NOFOLLOW` `AT_EMPTY_PATH` | ENOENT | systemd, udev, logind, nix, docker, tailscale, fuse | Served. | `syscall_fs.c:13516` | #6098 |
| `open` | `O_RDONLY` |  | nix | Served. | `syscall_fs.c:6702` | #6098 |
| `open_tree` | `OPEN_TREE_CLOEXEC` `AT_SYMLINK_NOFOLLOW` `OPEN_TREE_CLONE` `AT_EMPTY_PATH` `AT_RECURSIVE` | ENOENT | systemd, udev, nix, docker | ENOSYS. |  | #6098 |
| `open_tree_attr` | `OPEN_TREE_CLOEXEC` `OPEN_TREE_CLONE` `AT_RECURSIVE` `MS_PRIVATE` `AT_NO_AUTOMOUNT` `MOUNT_ATTR_IDMAP` `MOUNT_ATTR_NOSUID` `MOUNT_ATTR_NODEV` `MOUNT_ATTR_NOEXEC` |  | systemd | ENOSYS; systemd then uses `open_tree` and `mount_setattr`. |  | #6098 |
| `openat` | `O_CLOEXEC` `O_RDONLY` `O_PATH` `O_NOFOLLOW` `O_DIRECTORY` `O_NOCTTY` `O_NONBLOCK` `O_WRONLY` `O_CREAT` `O_TRUNC` `O_RDWR` `O_NOATIME` `O_EXCL` `O_TMPFILE` `O_SYNC` `O_APPEND` | ENOENT EACCES ELOOP ENOTDIR ENXIO ESRCH EEXIST | systemd, udev, logind, nix, docker, tailscale, fuse | Served. | `syscall_fs.c:6718` | #6098 |
| `openat2` | `O_PATH` `O_RDONLY` `O_CLOEXEC` `RESOLVE_IN_ROOT` `O_NOFOLLOW` `O_DIRECTORY` `RESOLVE_NO_SYMLINKS` `RESOLVE_BENEATH` `O_EXCL` `O_WRONLY` `O_CREAT` `O_TRUNC` `RESOLVE_NO_XDEV` `RESOLVE_NO_MAGICLINKS` `O_RDWR` | ENOENT EXDEV | systemd, udev, nix, docker | Every RESOLVE flag is served. A scoped walk gives up with EAGAIN when renames disturb it (card 92-2). | `syscall_fs.c:7128` | #6098 |
| `pipe2` | `O_CLOEXEC` `O_NONBLOCK` |  | systemd, udev, nix, docker, tailscale, fuse | Served. | `ipc/pipe.c:2262` | none |
| `pivot_root` |  |  | systemd, udev, nix, docker | Served, `pivot_root(".", ".")` too. | `syscall_fs.c:6189` | #6098 |
| `quotactl` | `Q_XGETQSTAT` | ENOSYS | docker | ENOSYS, as on the reference. |  |  |
| `quotactl_fd` | `Q_GETQUOTA` | ENOSYS | systemd | ENOSYS, as on the reference. |  |  |
| `read` |  | EAGAIN ESRCH EOPNOTSUPP ECONNRESET ENODEV EIO | systemd, udev, logind, nix, docker, tailscale, fuse | Served. | `syscall_fs.c:9192` | #6098 |
| `readlink` |  | EINVAL ENOENT | systemd, udev, nix, fuse | Served. | `syscall_fs.c:12327` | #6098 |
| `readlinkat` |  | ENOENT EINVAL | systemd, udev, logind, nix, docker, tailscale | Served. | `syscall_fs.c:12346` | #6098 |
| `removexattr` |  | ENODATA | systemd | Served. | `syscall_fs.c:8061` | #6098 |
| `renameat` |  | ENOENT | systemd, udev, logind, docker, tailscale | Served. | `syscall_fs.c:21238` | #6098 |
| `rmdir` |  | ENOENT ENOTEMPTY | systemd, udev, nix | Served. | `syscall_fs.c:20716` | #6098 |
| `sendfile` |  | EINVAL | systemd, docker | Served. | `syscall_fs.c:18912` | #6098 |
| `setxattr` |  |  | systemd, udev, logind | EOPNOTSUPP on a cgroup and on a device node. `system.posix_acl_access` is kept on ext2 alone. | `syscall_fs.c:7960` | #6103, #6104 |
| `setxattrat` | `AT_SYMLINK_NOFOLLOW` | EPERM | systemd | ENOSYS; systemd uses `setxattr`. |  |  |
| `splice` | `SPLICE_F_NONBLOCK` | EAGAIN | docker | From a socket it is EINVAL; `task/6098` adds it. | `syscall_fs.c:18524` | #6098 |
| `statfs` |  | ENOENT | systemd, udev, nix, docker, fuse | Served. | `syscall_fs.c:12754` | #6098 |
| `statmount` | `STATMOUNT_FS_TYPE` |  | fuse | ENOSYS; `fusermount3` goes on. |  | #6098 |
| `statx` | `STATX_MNT_ID` `STATX_TYPE` `STATX_INO` `STATX_UID` `AT_EMPTY_PATH` `STATX_MNT_ID_UNIQUE` `STATX_MODE` `STATX_ATIME` `STATX_GID` `STATX_BLOCKS` `STATX_SIZE` `STATX_NLINK` `STATX_BASIC_STATS` `AT_STATX_DONT_SYNC` `AT_NO_AUTOMOUNT` `AT_SYMLINK_NOFOLLOW` | ENOENT | systemd, udev, logind, docker, fuse | The basic fields and `STATX_MNT_ID`. No attribute is reported (`stx_attributes_mask` is 0, so no `STATX_ATTR_MOUNT_ROOT`), no birth time, and no `STATX_MNT_ID_UNIQUE`. | `syscall_fs.c:13658` | #6098 |
| `symlink` |  | EEXIST | systemd, udev, nix | Served. | `syscall_fs.c:16573` | #6098 |
| `symlinkat` |  | EEXIST | systemd, udev, nix, docker | Served. | `syscall_fs.c:16589` | #6098 |
| `umount2` | `UMOUNT_NOFOLLOW` `MNT_DETACH` | ENOENT EINVAL EBUSY | systemd, udev, nix, docker, fuse | `MNT_DETACH` alone; any other flag is EINVAL, `UMOUNT_NOFOLLOW` among them. | `syscall_fs.c:6080` | #6098 |
| `unlink` |  | ENOENT | systemd, udev, logind, nix, docker, fuse | Served. | `syscall_fs.c:20084` | #6098 |
| `unlinkat` | `AT_REMOVEDIR` | ENOTEMPTY EBUSY ENOENT EISDIR | systemd, udev, nix, docker, tailscale | Served. | `syscall_fs.c:20743` | #6098 |
| `utimensat` | `AT_EMPTY_PATH` `AT_SYMLINK_NOFOLLOW` |  | systemd, udev, nix, docker | Served. | `syscall_fs.c:21699` | #6098 |
| `write` |  | EBADF EPIPE EAGAIN EINVAL | systemd, udev, logind, nix, docker, tailscale, fuse | Served. | `syscall_fs.c:1836` | #6098 |

Served, with no option and no error to note: `chdir` (`syscall_fs.c:10179`), `chmod` (`syscall_fs.c:15396`), `chown` (`syscall_fs.c:15716`), `chroot` (`syscall_fs.c:10463`), `dup` (`syscall_fs.c:9589`), `dup2` (`syscall_fs.c:9691`), `fallocate` (`syscall_fs.c:19169`), `fchdir` (`syscall_fs.c:10220`), `fchmod` (`syscall_fs.c:15538`), `fchmodat` (`syscall_fs.c:15422`), `fchown` (`syscall_fs.c:15793`), `fdatasync` (`syscall_fs.c:7551`), `fremovexattr` (`syscall_fs.c:8073`), `fstat` (`syscall_fs.c:13308`), `fstatfs` (`syscall_fs.c:12765`), `fsync` (`syscall_fs.c:7544`), `ftruncate` (`syscall_fs.c:1826`), `getcwd` (`syscall_fs.c:10511`), `getdents64` (`syscall_fs.c:23056`), `inotify_rm_watch` (`io/inotify.c:473`), `lchown` (`syscall_fs.c:15725`), `llistxattr` (`syscall_fs.c:8049`), `pread64` (`syscall_fs.c:17184`), `pwrite64` (`syscall_fs.c:17191`), `pwritev` (`syscall_fs.c:17321`), `readv` (`syscall_fs.c:9568`), `rename` (`syscall_fs.c:21222`), `syncfs` (`syscall_fs.c:7610`), `umask` (`syscall_proc.c:7585`), `writev` (`syscall_fs.c:2187`).

### Processes, rights and namespaces

| Call | Options | Errors met | Made by | Rach2 | Where | Card |
|---|---|---|---|---|---|---|
| `add_key` | `KEY_SPEC_SESSION_KEYRING` |  | systemd, udev | ENOSYS; systemd logs it and goes on. |  |  |
| `arch_prctl` | `ARCH_SET_FS` |  | systemd, udev, logind, nix, docker, tailscale, fuse | Served. | `arch/x86_64/tls.c:40` | none |
| `bpf` | `BPF_CGROUP_INET_INGRESS` `BPF_MAP_LOOKUP_ELEM` `BPF_PROG_LOAD` `KERNEL_VERSION` `BPF_PROG_ATTACH` `BPF_F_ALLOW_MULTI` `BPF_PROG_TYPE_CGROUP_SKB` `BPF_CGROUP_INET_EGRESS` `BPF_MAP_CREATE` `BPF_MAP_TYPE_ARRAY` `BPF_PROG_DETACH` `BPF_MAP_DELETE_ELEM` `BPF_MAP_UPDATE_ELEM` `BPF_CGROUP_DEVICE` `BPF_BTF_LOAD` `BPF_PROG_TYPE_CGROUP_DEVICE` `BPF_PROG_TYPE_SOCKET_FILTER` `BPF_PROG_BIND_MAP` `BPF_TOKEN_CREATE` `BPF_LINK_CREATE` `BPF_F_MMAPABLE` `BPF_CGROUP_INET_SOCK_CREATE` `BPF_CGROUP_INET4_BIND` `BPF_PROG_TYPE_CGROUP_SOCK_ADDR` `BPF_F_RDONLY_PROG` `BPF_MAP_FREEZE` and more | ENOENT EBADF EOPNOTSUPP EPERM E2BIG | systemd, docker | ENOSYS. runc then starts no container, and systemd does not enforce `DeviceAllow=`. |  | #6104 |
| `clone` | `CLONE_FILES` `CLONE_CHILD_CLEARTID` `CLONE_CHILD_SETTID` `CLONE_NEWUSER` `CLONE_SIGHAND` `CLONE_FS` `CLONE_PARENT_SETTID` `CLONE_SETTLS` `CLONE_THREAD` `CLONE_SYSVSEM` `CLONE_VM` `CLONE_NEWNS` `CLONE_NEWPID` `CLONE_PARENT` `CLONE_NEWUTS` `CLONE_NEWNET` `CLONE_NEWIPC` `CLONE_VFORK` `CLONE_PIDFD` |  | systemd, udev, logind, nix, docker, tailscale, fuse | Served, with `CLONE_PARENT`. No `CLONE_NEWTIME`, which is a signal bit here. | `syscall_proc.c:3418` | #6099 |
| `clone3` | `CLONE_VM` `CLONE_PIDFD` `CLONE_VFORK` `CLONE_INTO_CGROUP` `CLONE_CLEAR_SIGHAND` `CLONE_SIGHAND` `CLONE_FS` `CLONE_PARENT_SETTID` `CLONE_SETTLS` `CLONE_THREAD` `CLONE_SYSVSEM` `CLONE_CHILD_CLEARTID` `CLONE_FILES` | ENOSYS | systemd, nix, docker, fuse | Served, with `CLONE_CLEAR_SIGHAND` and `CLONE_INTO_CGROUP` (`:3575`). Docker's filter answers ENOSYS inside a container, and the C library uses `clone`. | `syscall_proc.c:3560` | #6099 |
| `execve` |  | ENOENT ENOEXEC | systemd, udev, logind, nix, docker, tailscale, fuse | Served. | `syscall_proc.c:2652` | #6099 |
| `finit_module` | `MODULE_INIT_COMPRESSED_FILE` | ENODEV | systemd, udev | ENOSYS; udev and systemd log it and go on. |  |  |
| `getpriority` | `PRIO_PROCESS` |  | systemd | Served. | `syscall_proc.c:10389` | #6099 |
| `getrlimit` | `RLIMIT_NOFILE` |  | docker | Served. | `syscall_proc.c:8176` | #6099 |
| `ioprio_get` | `IOPRIO_WHO_PROCESS` |  | systemd | Served. | `syscall_proc.c:10554` | #6099 |
| `keyctl` | `KEYCTL_JOIN_SESSION_KEYRING` `KEYCTL_SETPERM` `KEY_SPEC_USER_KEYRING` `KEY_SPEC_SESSION_KEYRING` `KEYCTL_LINK` |  | systemd, udev | ENOSYS; systemd and runc go on. |  |  |
| `kill` |  | ESRCH EPERM | systemd, nix, docker | Served. | `syscall_proc.c:5912` | #6099 |
| `landlock_create_ruleset` | `LANDLOCK_CREATE_RULESET_VERSION` `LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET` |  | nix | ENOSYS; Nix builds without the rule. |  |  |
| `landlock_restrict_self` |  |  | nix | ENOSYS; not reached. |  |  |
| `personality` | `ADDR_NO_RANDOMIZE` `PER_LINUX` |  | systemd, udev, nix | Served, `ADDR_NO_RANDOMIZE` too. | `syscall_proc.c:11558` | #6099 |
| `pidfd_open` |  |  | systemd, udev, logind, docker, tailscale | Served. The descriptor has no `PIDFD_*` requests. | `proc/pidfd.c:297` | none |
| `pidfd_send_signal` |  |  | systemd, udev, docker, tailscale | Served. | `syscall_proc.c:6113` | #6099 |
| `prctl` | `PR_CAP_AMBIENT_IS_SET` `PR_SET_NAME` `PR_CAPBSET_DROP` `PR_SET_MM` `PR_SET_MM_ARG_END` `PR_SET_PDEATHSIG` `PR_SET_MM_ARG_START` `PR_GET_SECUREBITS` `PR_GET_NAME` `PR_GET_DUMPABLE` `PR_GET_TIMERSLACK` `PR_CAPBSET_READ` `PR_CAP_AMBIENT_RAISE` `PR_SET_SECUREBITS` `PR_GET_SECCOMP` `SECCOMP_MODE_FILTER` `PR_SET_SECCOMP` `PR_SET_NO_NEW_PRIVS` `PR_SET_KEEPCAPS` `PR_SET_MDWE` `PR_MDWE_REFUSE_EXEC_GAIN` `PR_CAP_AMBIENT_LOWER` `SECBIT_KEEP_CAPS` `PR_GET_CHILD_SUBREAPER` `PR_SET_CHILD_SUBREAPER` `PR_SET_VMA_ANON_NAME` and more | EPERM EFAULT EINVAL | systemd, udev, logind, nix, docker, tailscale, fuse | `PR_SET_KEEPCAPS`, `PR_GET_SECUREBITS` and `PR_SET_SECUREBITS` are EINVAL; `task/6099` adds them. `PR_SET_MM`, `PR_SET_MDWE` and `PR_SET_VMA` are EINVAL, and the callers go on. | `syscall_proc.c:11820` | #6099 |
| `prlimit64` | `RLIMIT_STACK` `RLIMIT_NOFILE` `RLIMIT_MEMLOCK` `RLIMIT_RTPRIO` `RLIMIT_CORE` `RLIMIT_CPU` `RLIMIT_FSIZE` `RLIMIT_DATA` `RLIMIT_RSS` `RLIMIT_NPROC` `RLIMIT_AS` `RLIMIT_LOCKS` `RLIMIT_SIGPENDING` `RLIMIT_MSGQUEUE` `RLIMIT_NICE` `RLIMIT_RTTIME` | EPERM | systemd, udev, logind, nix, docker, tailscale, fuse | Served. | `syscall_proc.c:8266` | #6099 |
| `reboot` | `LINUX_REBOOT_CMD_CAD_OFF` `LINUX_REBOOT_CMD_CAD_ON` |  | systemd | `CAD_OFF` and the ways to stop; `CAD_ON` is EINVAL, which systemd ignores. | `syscall.c:399` | none |
| `restart_syscall` |  | EAGAIN | nix, docker, tailscale | Served. | `syscall.c:3734` | none |
| `rt_sigaction` | `SA_RESTART` `SA_SIGINFO` `SA_NODEFER` `SA_NOCLDSTOP` `SA_ONSTACK` |  | systemd, udev, logind, nix, docker, tailscale, fuse | Served. | `syscall_proc.c:6352` | #6099 |
| `rt_sigreturn` |  | EINTR EAGAIN ENOENT ECHILD ENODATA EINPROGRESS ETIMEDOUT EPERM | nix, docker, tailscale | Served. | `syscall_proc.c:6473` | #6099 |
| `sched_get_priority_max` | `SCHED_OTHER` |  | systemd | Served. | `syscall_proc.c:11191` | #6099 |
| `sched_get_priority_min` | `SCHED_OTHER` |  | systemd | Served. | `syscall_proc.c:11197` | #6099 |
| `seccomp` | `SECCOMP_SET_MODE_FILTER` `SECCOMP_GET_ACTION_AVAIL` `SECCOMP_FILTER_FLAG_NEW_LISTENER` `SECCOMP_SET_MODE_STRICT` `SECCOMP_FILTER_FLAG_TSYNC` `SECCOMP_FILTER_FLAG_LOG` `SECCOMP_FILTER_FLAG_SPEC_ALLOW` `SECCOMP_GET_NOTIF_SIZES` `SECCOMP_FILTER_FLAG_TSYNC_ESRCH` `SECCOMP_FILTER_FLAG_WAIT_KILLABLE_RECV` | EFAULT EINVAL | systemd, udev, nix, docker | `TSYNC`, `LOG`, `SPEC_ALLOW` and `TSYNC_ESRCH`. `NEW_LISTENER` and `WAIT_KILLABLE_RECV` are EINVAL, where Linux answers EFAULT to a null filter; libseccomp then knows that the flag is missing. | `proc/seccomp.c:746` | #6099 |
| `setns` | `CLONE_NEWNS` `CLONE_NEWNET` |  | systemd, docker | By a namespace file or a pidfd, with every type but `CLONE_NEWTIME`. | `proc/ns.c:2078` | #6099 |
| `setpriority` | `PRIO_PROCESS` |  | systemd | Served. | `syscall_proc.c:10426` | #6099 |
| `setsid` |  | EPERM | systemd, udev, nix, docker, fuse | Served. | `syscall_proc.c:7423` | #6099 |
| `unshare` | `CLONE_NEWNS` `CLONE_NEWUTS` `CLONE_NEWNET` `CLONE_NEWUSER` `CLONE_FS` `CLONE_NEWCGROUP` |  | systemd, udev, nix, docker | `CLONE_NEWTIME` is EINVAL. | `proc/ns.c:1638` | #6099 |
| `wait4` |  | ECHILD | systemd, logind, nix, docker, fuse | Served. | `syscall_proc.c:4383` | #6099 |
| `waitid` | `P_ALL` `P_PID` `P_PIDFD` | ECHILD EBADF | systemd, udev, docker, tailscale | Served, `P_PIDFD` too. | `syscall_proc.c:4451` | #6099 |

Served, with no option and no error to note: `capget` (`syscall_proc.c:11974`), `capset` (`syscall_proc.c:12033`), `getegid` (`syscall_proc.c:4715`), `geteuid` (`syscall_proc.c:4701`), `getgid` (`syscall_proc.c:4708`), `getgroups` (`syscall_proc.c:8015`), `getpgrp` (`syscall_proc.c:7534`), `getpid` (`syscall_proc.c:7354`), `getppid` (`syscall_proc.c:7571`), `getresgid` (`syscall_proc.c:7958`), `getresuid` (`syscall_proc.c:7943`), `getsid` (`syscall_proc.c:7548`), `gettid` (`syscall_proc.c:7368`), `getuid` (`syscall_proc.c:4694`), `rseq` (`proc/rseq.c:299`), `rt_sigprocmask` (`syscall_proc.c:6393`), `rt_sigtimedwait` (`syscall_proc.c:7138`), `sched_getaffinity` (`syscall_proc.c:11241`), `sched_getparam` (`syscall_proc.c:11147`), `sched_getscheduler` (`syscall_proc.c:11126`), `sched_setaffinity` (`syscall_proc.c:11587`), `sched_yield` (`syscall_proc.c:10667`), `set_robust_list` (`proc/futex.c:2127`), `set_tid_address` (`syscall.c:3350`), `setdomainname` (`syscall.c:3634`), `setfsgid` (`syscall_proc.c:7921`), `setfsuid` (`syscall_proc.c:7914`), `setgid` (`syscall_proc.c:7638`), `setgroups` (`syscall_proc.c:7979`), `sethostname` (`syscall.c:3628`), `setpgid` (`syscall_proc.c:7454`), `setregid` (`syscall_proc.c:7713`), `setresgid` (`syscall_proc.c:7804`), `setresuid` (`syscall_proc.c:7756`), `setreuid` (`syscall_proc.c:7673`), `setuid` (`syscall_proc.c:7606`), `sigaltstack` (`syscall_proc.c:6542`), `sysinfo` (`syscall.c:3290`), `tgkill` (`syscall_proc.c:5933`), `uname` (`syscall.c:3578`).

### Memory, time and waiting

| Call | Options | Errors met | Made by | Rach2 | Where | Card |
|---|---|---|---|---|---|---|
| `clock_nanosleep` | `CLOCK_REALTIME` |  | nix | Served. | `syscall.c:2017` | none |
| `epoll_create1` | `EPOLL_CLOEXEC` |  | systemd, udev, logind, docker, tailscale | Served. | `io/epoll.c:901` | none |
| `epoll_ctl` | `EPOLL_CTL_MOD` `EPOLL_CTL_ADD` `EPOLL_CTL_DEL` | EPERM ENOENT | systemd, udev, logind, docker, tailscale | `EPOLLWAKEUP` is dropped (`:982`). EPERM for a plain file, which all callers expect. | `io/epoll.c:1118` | none |
| `epoll_pwait` |  | EINTR | docker, tailscale | Served. | `io/epoll.c:1216` | none |
| `epoll_wait` |  | EINTR | systemd, udev, logind | Served. | `io/epoll.c:1208` | none |
| `eventfd2` | `EFD_CLOEXEC` `EFD_NONBLOCK` |  | systemd, nix, docker, tailscale | Served. | `io/eventfd.c:346` | none |
| `futex` | `FUTEX_WAKE_PRIVATE` `FUTEX_BITSET_MATCH_ANY` `FUTEX_WAIT_BITSET` `FUTEX_CLOCK_REALTIME` `FUTEX_WAIT_PRIVATE` `FUTEX_WAIT_BITSET_PRIVATE` `FUTEX_WAIT` `FUTEX_WAKE` | EAGAIN ETIMEDOUT | systemd, udev, logind, nix, docker, tailscale, fuse | Served. | `proc/futex.c:2227` | none |
| `getrandom` | `GRND_NONBLOCK` |  | systemd, udev, logind, nix, docker, tailscale, fuse | Served. | `syscall.c:2251` | none |
| `madvise` | `MADV_DONTNEED` `MADV_GUARD_INSTALL` `MADV_HUGEPAGE` `MADV_NOHUGEPAGE` `MADV_RANDOM` |  | systemd, nix, docker, tailscale, fuse | Served, `MADV_GUARD_INSTALL` too. | `syscall_proc.c:10098` | #6099 |
| `mlockall` | `MCL_ONFAULT` `MCL_FUTURE` `MCL_CURRENT` |  | systemd | Served. | `syscall_proc.c:11439` | #6099 |
| `mmap` | `PROT_READ` `MAP_PRIVATE` `MAP_DENYWRITE` `MAP_FIXED` `PROT_WRITE` `PROT_EXEC` `MAP_ANONYMOUS` `MAP_STACK` `MAP_DROPPABLE` `MAP_SHARED` `PROT_NONE` `MAP_NORESERVE` |  | systemd, udev, logind, nix, docker, tailscale, fuse | `MAP_DROPPABLE` is EINVAL. glibc asks for it only for the vDSO's `getrandom`, which Rach2's vDSO does not have. | `syscall_proc.c:9085` | #6099 |
| `mprotect` | `PROT_READ` `PROT_NONE` `PROT_WRITE` |  | systemd, udev, logind, nix, docker, tailscale, fuse | Served. | `syscall_proc.c:9511` | #6099 |
| `mremap` | `MREMAP_MAYMOVE` |  | systemd | Served. | `syscall_proc.c:9731` | #6099 |
| `signalfd4` | `SFD_CLOEXEC` `SFD_NONBLOCK` |  | systemd, udev, logind | Served. | `syscall_proc.c:7343` | #6099 |
| `timerfd_create` | `TFD_CLOEXEC` `TFD_NONBLOCK` `CLOCK_MONOTONIC` `CLOCK_REALTIME` `CLOCK_BOOTTIME` |  | systemd, udev, logind | Served. | `io/timerfd.c:1243` | none |
| `timerfd_settime` | `TFD_TIMER_ABSTIME` `TFD_TIMER_CANCEL_ON_SET` |  | systemd, udev, logind | Served, the cancel of a changed clock too. | `io/timerfd.c:1730` | none |

Served, with no option and no error to note: `alarm` (`syscall.c:2208`), `brk` (`syscall_proc.c:8422`), `epoll_pwait2` (`io/epoll.c:1232`), `munmap` (`syscall_proc.c:9316`), `nanosleep` (`syscall.c:1928`), `poll` (`io/poll.c:841`), `ppoll` (`io/poll.c:908`), `settimeofday` (`syscall.c:1216`).

### Sockets and devices

| Call | Options | Errors met | Made by | Rach2 | Where | Card |
|---|---|---|---|---|---|---|
| `accept` | `AF_UNIX` |  | nix | Served. | `arch/x86_64/systab.c:111` | none |
| `accept4` | `SOCK_NONBLOCK` `SOCK_CLOEXEC` `AF_UNIX` `AF_INET` `AF_INET6` | EAGAIN | systemd, logind, docker, tailscale | Served. | `syscall_net.c:4745` | #6102 |
| `bind` | `AF_UNIX` `AF_NETLINK` `AF_INET` `AF_INET6` | EADDRINUSE | systemd, udev, logind, nix, docker, tailscale | Served. | `syscall_net.c:4727` | #6102 |
| `connect` | `AF_UNIX` `AF_INET` `AF_INET6` | ECONNREFUSED ENOENT EINPROGRESS | systemd, udev, logind, nix, docker, tailscale, fuse | Served. | `syscall_net.c:4733` | #6102 |
| `getpeername` | `AF_UNIX` `AF_INET` `AF_INET6` | ENOTCONN | systemd, logind, docker, tailscale | Served. | `syscall_net.c:4769` | #6102 |
| `getsockname` | `AF_UNIX` `AF_NETLINK` `AF_INET` `AF_INET6` |  | systemd, udev, logind, nix, docker, tailscale | Served. | `syscall_net.c:4763` | #6102 |
| `getsockopt` |  | ENOPROTOOPT EOPNOTSUPP | systemd, udev, logind, nix, docker, tailscale | The options are below. | `syscall_net.c:3178` | #6102 |
| `ioctl` |  | ENOTTY EOPNOTSUPP EXDEV EINVAL ENXIO ESRCH | systemd, udev, logind, nix, docker, tailscale, fuse | The requests are below. | `syscall.c` | below |
| `recvfrom` | `MSG_DONTWAIT` `MSG_PEEK` `AF_NETLINK` `MSG_TRUNC` `AF_INET` `AF_INET6` | EAGAIN | systemd, udev, logind, nix, docker, tailscale | Served. | `syscall_net.c:4787` | #6102 |
| `recvmmsg` | `AF_INET` | EAGAIN | tailscale | Served. | `syscall_net.c:4805` | #6102 |
| `recvmsg` | `MSG_DONTWAIT` `SCM_CREDENTIALS` `SO_TIMESTAMP_OLD` `SCM_PIDFD` `AF_NETLINK` `SCM_RIGHTS` `MSG_PEEK` `MSG_TRUNC` `AF_INET` `AF_INET6` `AF_UNIX` `IP_PKTINFO` `GENL_CMD_CAP_DO` `GENL_CMD_CAP_HASPOL` `GENL_CMD_CAP_DUMP` `GENL_UNS_ADMIN_PERM` | EAGAIN ECONNRESET | systemd, udev, logind, nix, docker, tailscale, fuse | `SCM_CREDENTIALS` and `SCM_RIGHTS` on a Unix socket; never `SCM_PIDFD`. | `ipc/unix.c:3068` | none |
| `sendmmsg` | `AF_INET` |  | tailscale | Served. | `syscall_net.c:4825` | #6102 |
| `sendmsg` | `MSG_NOSIGNAL` `MSG_DONTWAIT` `SCM_RIGHTS` `AF_UNIX` `AF_NETLINK` `SCM_CREDENTIALS` `IP_PKTINFO` `AF_INET` `AF_INET6` | EPIPE | systemd, udev, logind, docker, tailscale, fuse | The control data of an IPv4 socket is ignored, `IP_PKTINFO` among it (`:4136`). On IPv6 the address, hop limit and class are used (`:3579`). More than 8 buffers on a datagram socket is EMSGSIZE (`:4152`). | `syscall_net.c:4136` | #6102 |
| `sendto` | `MSG_NOSIGNAL` `MSG_DONTWAIT` `AF_NETLINK` `AF_INET` `AF_INET6` `AF_PACKET` | EPIPE | systemd, udev, logind, nix, docker, tailscale, fuse | Served. | `syscall_net.c:4775` | #6102 |
| `setsockopt` |  | EPERM ENOPROTOOPT | systemd, udev, logind, nix, docker, tailscale | The options are below. | `syscall_net.c:2913` | #6102 |
| `shutdown` | `SHUT_WR` `SHUT_RD` | ENOTCONN | systemd, udev, docker | Served. | `syscall_net.c:4799` | #6102 |
| `socket` | `AF_UNIX` `SOCK_CLOEXEC` `SOCK_STREAM` `SOCK_NONBLOCK` `SOCK_DGRAM` `AF_NETLINK` `SOCK_RAW` `NETLINK_AUDIT` `NETLINK_ROUTE` `NETLINK_KOBJECT_UEVENT` `AF_VSOCK` `SOCK_SEQPACKET` `IPPROTO_IP` `AF_INET` `AF_INET6` `IPPROTO_TCP` `AF_PACKET` `IPPROTO_MPTCP` `NETLINK_XFRM` `NETLINK_NETFILTER` `IPPROTO_ICMPV6` `IPPROTO_UDP` `NETLINK_GENERIC` |  | systemd, udev, logind, nix, docker, tailscale, fuse | `AF_VSOCK` is EAFNOSUPPORT; a raw `AF_PACKET` socket ESOCKTNOSUPPORT; `NETLINK_AUDIT` and `NETLINK_XFRM` and MPTCP are EPROTONOSUPPORT. Every caller goes on without them. | `syscall_net.c:640` | #6101, #6102 |
| `socketpair` | `AF_UNIX` `SOCK_CLOEXEC` `SOCK_DGRAM` `SOCK_SEQPACKET` `SOCK_STREAM` `SOCK_NONBLOCK` |  | systemd, docker, fuse | Served. | `syscall_net.c:4721` | #6102 |

Served, with no option and no error to note: `listen` (`syscall_net.c:4739`), `sync` (`syscall_fs.c:7589`).

## The rules whole

As `nft -s list ruleset` printed them, for whoever writes the nftables front end and its tests.

The host, with Docker running one container on the default network, one on a network with a published port on 127.0.0.1, and one on an internal network:

```
table inet nixos-fw {
	set temp-ports {
		type inet_proto . inet_service
		flags interval
		comment "Temporarily opened ports"
	}

	chain rpfilter {
		type filter hook prerouting priority mangle + 10; policy drop;
		meta nfproto ipv4 udp sport . udp dport { 67 . 68, 68 . 67 } accept comment "DHCPv4 client/server"
		fib saddr . mark check exists accept
		jump rpfilter-allow
	}

	chain rpfilter-allow {
	}

	chain input {
		type filter hook input priority filter; policy drop;
		iifname { "control0", "lo" } accept comment "trusted interfaces"
		icmpv6 type echo-reply accept
		ct state vmap { invalid : drop, established : accept, related : accept, new : jump input-allow, untracked : jump input-allow }
	}

	chain input-allow {
		tcp dport 22 accept
		meta l4proto . th dport @temp-ports accept
		icmp type echo-request accept comment "allow ping"
		icmpv6 type != { nd-redirect, 139 } accept comment "Accept all ICMPv6 messages except redirects and node information queries (type 139).  See RFC 4890, section 4.4."
		ip6 daddr fe80::/64 udp dport 546 accept comment "DHCPv6 client"
	}
}
table ip filter {
	chain FORWARD {
		type filter hook forward priority filter; policy accept;
	}

	chain INPUT {
		type filter hook input priority filter; policy accept;
	}
}
table ip nat {
	chain POSTROUTING {
		type nat hook postrouting priority srcnat; policy accept;
	}
}
table ip6 filter {
	chain FORWARD {
		type filter hook forward priority filter; policy accept;
	}

	chain INPUT {
		type filter hook input priority filter; policy accept;
	}
}
table ip6 nat {
	chain POSTROUTING {
		type nat hook postrouting priority srcnat; policy accept;
	}
}
table ip docker-bridges {
	map filter-forward-in-jumps {
		type ifname : verdict
		elements = { "br-2a8db3c2d380" : jump filter-forward-in__br-2a8db3c2d380,
			     "br-a705a48d3895" : jump filter-forward-in__br-a705a48d3895,
			     "docker0" : jump filter-forward-in__docker0 }
	}

	map filter-forward-out-jumps {
		type ifname : verdict
		elements = { "br-2a8db3c2d380" : jump filter-forward-out__br-2a8db3c2d380,
			     "br-a705a48d3895" : jump filter-forward-out__br-a705a48d3895,
			     "docker0" : jump filter-forward-out__docker0 }
	}

	map nat-postrouting-in-jumps {
		type ifname : verdict
		elements = { "br-2a8db3c2d380" : jump nat-postrouting-in__br-2a8db3c2d380,
			     "br-a705a48d3895" : jump nat-postrouting-in__br-a705a48d3895,
			     "docker0" : jump nat-postrouting-in__docker0 }
	}

	map nat-postrouting-out-jumps {
		type ifname : verdict
		elements = { "br-2a8db3c2d380" : jump nat-postrouting-out__br-2a8db3c2d380,
			     "br-a705a48d3895" : jump nat-postrouting-out__br-a705a48d3895,
			     "docker0" : jump nat-postrouting-out__docker0 }
	}

	chain filter-FORWARD {
		type filter hook forward priority filter; policy accept;
		oifname vmap @filter-forward-in-jumps
		iifname vmap @filter-forward-out-jumps
	}

	chain nat-OUTPUT {
		type nat hook output priority dstnat; policy accept;
		ip daddr != 127.0.0.0/8 fib daddr type local counter jump nat-prerouting-and-output
	}

	chain nat-POSTROUTING {
		type nat hook postrouting priority srcnat; policy accept;
		iifname vmap @nat-postrouting-out-jumps
		oifname vmap @nat-postrouting-in-jumps
	}

	chain nat-PREROUTING {
		type nat hook prerouting priority dstnat; policy accept;
		fib daddr type local counter jump nat-prerouting-and-output
	}

	chain nat-prerouting-and-output {
		iifname != "docker0" tcp dport 8080 counter dnat to 172.17.0.2:80 comment "DNAT"
		iifname != "br-2a8db3c2d380" ip daddr 127.0.0.1 tcp dport 8081 counter dnat to 172.18.0.2:80 comment "DNAT"
	}

	chain raw-PREROUTING {
		type filter hook prerouting priority raw; policy accept;
		ip daddr 172.17.0.2 iifname != "docker0" counter drop comment "DROP DIRECT ACCESS"
		ip daddr 172.18.0.2 iifname != "br-2a8db3c2d380" counter drop comment "DROP DIRECT ACCESS"
		iifname != "lo" ip daddr 127.0.0.1 tcp dport 8081 counter drop comment "DROP REMOTE LOOPBACK"
	}

	chain filter-forward-in__docker0 {
		ct state established,related counter accept
		iifname "docker0" counter accept comment "ICC"
		ip daddr 172.17.0.2 tcp dport 80 counter accept
		counter drop comment "UNPUBLISHED PORT DROP"
	}

	chain filter-forward-out__docker0 {
		ct state established,related counter accept
		counter accept comment "OUTGOING"
	}

	chain nat-postrouting-in__docker0 {
	}

	chain nat-postrouting-out__docker0 {
		oifname != "docker0" ip saddr 172.17.0.0/16 counter masquerade comment "MASQUERADE"
	}

	chain filter-forward-in__br-2a8db3c2d380 {
		ct state established,related counter accept
		iifname "br-2a8db3c2d380" counter accept comment "ICC"
		ip daddr 172.18.0.2 tcp dport 80 counter accept
		counter drop comment "UNPUBLISHED PORT DROP"
	}

	chain filter-forward-out__br-2a8db3c2d380 {
		ct state established,related counter accept
		counter accept comment "OUTGOING"
	}

	chain nat-postrouting-in__br-2a8db3c2d380 {
	}

	chain nat-postrouting-out__br-2a8db3c2d380 {
		oifname != "br-2a8db3c2d380" ip saddr 172.18.0.0/16 counter masquerade comment "MASQUERADE"
	}

	chain filter-forward-in__br-a705a48d3895 {
		ct state established,related counter accept
		iifname != "br-a705a48d3895" counter drop comment "INTERNAL NETWORK INGRESS"
		counter accept comment "ICC"
	}

	chain filter-forward-out__br-a705a48d3895 {
		ct state established,related counter accept
		oifname != "br-a705a48d3895" counter drop comment "INTERNAL NETWORK EGRESS"
	}

	chain nat-postrouting-in__br-a705a48d3895 {
	}

	chain nat-postrouting-out__br-a705a48d3895 {
	}
}
table ip6 docker-bridges {
	map filter-forward-in-jumps {
		type ifname : verdict
	}

	map filter-forward-out-jumps {
		type ifname : verdict
	}

	map nat-postrouting-in-jumps {
		type ifname : verdict
	}

	map nat-postrouting-out-jumps {
		type ifname : verdict
	}

	chain filter-FORWARD {
		type filter hook forward priority filter; policy accept;
		oifname vmap @filter-forward-in-jumps
		iifname vmap @filter-forward-out-jumps
	}

	chain nat-OUTPUT {
		type nat hook output priority dstnat; policy accept;
		ip6 daddr != ::1 fib daddr type local counter jump nat-prerouting-and-output
	}

	chain nat-POSTROUTING {
		type nat hook postrouting priority srcnat; policy accept;
		iifname vmap @nat-postrouting-out-jumps
		oifname vmap @nat-postrouting-in-jumps
	}

	chain nat-PREROUTING {
		type nat hook prerouting priority dstnat; policy accept;
		fib daddr type local counter jump nat-prerouting-and-output
	}

	chain nat-prerouting-and-output {
	}

	chain raw-PREROUTING {
		type filter hook prerouting priority raw; policy accept;
	}
}
table ip mangle {
	chain PREROUTING {
		type filter hook prerouting priority mangle; policy accept;
	}

	chain OUTPUT {
		type filter hook output priority mangle; policy accept;
	}
}
table ip6 mangle {
	chain PREROUTING {
		type filter hook prerouting priority mangle; policy accept;
	}

	chain OUTPUT {
		type filter hook output priority mangle; policy accept;
	}
}
```

Inside a container on a user-defined network:

```
table ip docker-dns {
	chain dns-dnat {
		type nat hook output priority dstnat; policy accept;
		ip daddr 127.0.0.11 udp dport 53 counter dnat to 127.0.0.11:47672
		ip daddr 127.0.0.11 tcp dport 53 counter dnat to 127.0.0.11:40871
	}

	chain dns-snat {
		type nat hook postrouting priority srcnat; policy accept;
		ip saddr 127.0.0.11 udp sport 47672 counter snat to :53
		ip saddr 127.0.0.11 tcp sport 40871 counter snat to :53
	}
}
```

The host with Tailscale up:

```
table inet nixos-fw {
	set temp-ports {
		type inet_proto . inet_service
		flags interval
		comment "Temporarily opened ports"
	}

	chain rpfilter {
		type filter hook prerouting priority mangle + 10; policy drop;
		meta nfproto ipv4 udp sport . udp dport { 67 . 68, 68 . 67 } accept comment "DHCPv4 client/server"
		fib saddr . mark check exists accept
		jump rpfilter-allow
	}

	chain rpfilter-allow {
	}

	chain input {
		type filter hook input priority filter; policy drop;
		iifname { "control0", "lo" } accept comment "trusted interfaces"
		icmpv6 type echo-reply accept
		ct state vmap { invalid : drop, established : accept, related : accept, new : jump input-allow, untracked : jump input-allow }
	}

	chain input-allow {
		tcp dport 22 accept
		meta l4proto . th dport @temp-ports accept
		icmp type echo-request accept comment "allow ping"
		icmpv6 type != { nd-redirect, 139 } accept comment "Accept all ICMPv6 messages except redirects and node information queries (type 139).  See RFC 4890, section 4.4."
		ip6 daddr fe80::/64 udp dport 546 accept comment "DHCPv6 client"
	}
}
table ip filter {
	chain FORWARD {
		type filter hook forward priority filter; policy accept;
		counter jump ts-forward
	}

	chain INPUT {
		type filter hook input priority filter; policy accept;
		counter jump ts-input
	}

	chain ts-forward {
		iifname "tailscale0*" counter meta mark set meta mark & 0xff04ffff | 0x00040000
		meta mark & 0x00ff0000 == 0x00040000 counter accept
		oifname "tailscale0*" ip saddr 100.64.0.0/10 counter drop
		oifname "tailscale0*" counter accept
	}

	chain ts-input {
		iifname "lo*" ip saddr 100.64.0.1 counter accept
		iifname "tailscale0*" counter accept
		udp dport 41641 counter accept
		iifname != "tailscale0*" ip saddr 100.115.92.0/23 counter return
		iifname != "tailscale0*" ip saddr 100.64.0.0/10 counter drop
	}
}
table ip nat {
	chain POSTROUTING {
		type nat hook postrouting priority srcnat; policy accept;
		counter jump ts-postrouting
	}

	chain ts-postrouting {
		meta mark & 0x00ff0000 == 0x00040000 counter masquerade
	}
}
table ip6 filter {
	chain FORWARD {
		type filter hook forward priority filter; policy accept;
		counter jump ts-forward
	}

	chain INPUT {
		type filter hook input priority filter; policy accept;
		counter jump ts-input
	}

	chain ts-forward {
		iifname "tailscale0*" counter meta mark set meta mark & 0xff04ffff | 0x00040000
		meta mark & 0x00ff0000 == 0x00040000 counter accept
		oifname "tailscale0*" counter accept
	}

	chain ts-input {
		iifname "lo*" ip6 saddr fd7a:115c:a1e0::1 counter accept
		iifname "tailscale0*" counter accept
		udp dport 41641 counter accept
	}
}
table ip6 nat {
	chain POSTROUTING {
		type nat hook postrouting priority srcnat; policy accept;
		counter jump ts-postrouting
	}

	chain ts-postrouting {
		meta mark & 0x00ff0000 == 0x00040000 counter masquerade
	}
}
table ip docker-bridges {
	map filter-forward-in-jumps {
		type ifname : verdict
		elements = { "docker0" : jump filter-forward-in__docker0 }
	}

	map filter-forward-out-jumps {
		type ifname : verdict
		elements = { "docker0" : jump filter-forward-out__docker0 }
	}

	map nat-postrouting-in-jumps {
		type ifname : verdict
		elements = { "docker0" : jump nat-postrouting-in__docker0 }
	}

	map nat-postrouting-out-jumps {
		type ifname : verdict
		elements = { "docker0" : jump nat-postrouting-out__docker0 }
	}

	chain filter-FORWARD {
		type filter hook forward priority filter; policy accept;
		oifname vmap @filter-forward-in-jumps
		iifname vmap @filter-forward-out-jumps
	}

	chain nat-OUTPUT {
		type nat hook output priority dstnat; policy accept;
		ip daddr != 127.0.0.0/8 fib daddr type local counter jump nat-prerouting-and-output
	}

	chain nat-POSTROUTING {
		type nat hook postrouting priority srcnat; policy accept;
		iifname vmap @nat-postrouting-out-jumps
		oifname vmap @nat-postrouting-in-jumps
	}

	chain nat-PREROUTING {
		type nat hook prerouting priority dstnat; policy accept;
		fib daddr type local counter jump nat-prerouting-and-output
	}

	chain nat-prerouting-and-output {
	}

	chain raw-PREROUTING {
		type filter hook prerouting priority raw; policy accept;
	}

	chain filter-forward-in__docker0 {
		ct state established,related counter accept
		iifname "docker0" counter accept comment "ICC"
		counter drop comment "UNPUBLISHED PORT DROP"
	}

	chain filter-forward-out__docker0 {
		ct state established,related counter accept
		counter accept comment "OUTGOING"
	}

	chain nat-postrouting-in__docker0 {
	}

	chain nat-postrouting-out__docker0 {
		oifname != "docker0" ip saddr 172.17.0.0/16 counter masquerade comment "MASQUERADE"
	}
}
table ip6 docker-bridges {
	map filter-forward-in-jumps {
		type ifname : verdict
	}

	map filter-forward-out-jumps {
		type ifname : verdict
	}

	map nat-postrouting-in-jumps {
		type ifname : verdict
	}

	map nat-postrouting-out-jumps {
		type ifname : verdict
	}

	chain filter-FORWARD {
		type filter hook forward priority filter; policy accept;
		oifname vmap @filter-forward-in-jumps
		iifname vmap @filter-forward-out-jumps
	}

	chain nat-OUTPUT {
		type nat hook output priority dstnat; policy accept;
		ip6 daddr != ::1 fib daddr type local counter jump nat-prerouting-and-output
	}

	chain nat-POSTROUTING {
		type nat hook postrouting priority srcnat; policy accept;
		iifname vmap @nat-postrouting-out-jumps
		oifname vmap @nat-postrouting-in-jumps
	}

	chain nat-PREROUTING {
		type nat hook prerouting priority dstnat; policy accept;
		fib daddr type local counter jump nat-prerouting-and-output
	}

	chain nat-prerouting-and-output {
	}

	chain raw-PREROUTING {
		type filter hook prerouting priority raw; policy accept;
	}
}
table ip mangle {
	chain PREROUTING {
		type filter hook prerouting priority mangle; policy accept;
		ct state established,related ct mark & 0x00ff0000 != 0x00000000 meta mark set ct mark & 0x00ff0000
	}

	chain OUTPUT {
		type filter hook output priority mangle; policy accept;
		ct state new meta mark & 0x00ff0000 != 0x00000000 ct mark set meta mark & 0x00ff0000
	}
}
table ip6 mangle {
	chain PREROUTING {
		type filter hook prerouting priority mangle; policy accept;
		ct state established,related ct mark & 0x00ff0000 != 0x00000000 meta mark set ct mark & 0x00ff0000
	}

	chain OUTPUT {
		type filter hook output priority mangle; policy accept;
		ct state new meta mark & 0x00ff0000 != 0x00000000 ct mark set meta mark & 0x00ff0000
	}
}
```
