# Containers run by runc, containerd and Docker

Two checks run containers on Rach2 and judge what each is given and refused. `tests/run containers` boots a RAM root in QEMU whose process 1, `check.c`, runs OCI containers with [runc](../../../../vendor/runc/Readme.md), with no network card, no systemd and no other daemon. The containers' root, `/ctr`, holds `probe.c` alone, which checks each part from inside and exits with the status the check expects. The machine powers off at the end, after `RUNTIME OK`, or at the first failure, after `RUNTIME FAIL:` and what failed. `tests/run nix-containers` boots the console system of [systemd](../../systemd/check.py) with the [Docker module](../../../../nix/containers/Readme.md) and its fixture, and in its case `engine`, `engine/guest.sh` runs containers there through Docker and through containerd's own client, `ctr`, on native snapshots and with no network. The suite's other cases are [the checks beside these](../docker/Readme.md).

## Running

```sh
ARCH=x86_64 tests/run containers
ARCH=i686 tests/run containers
RACH2_KERNEL=ia32 tests/run containers
ARCH=x86_64 tests/run nix-containers
make ARCH=x86_64 nix-containers-check NIX_CASES=engine
```

from the top of the tree. The one case of `containers`, of [`machine.containers.json`](../../../cases/machine.containers.json), reads the line that ends each part and passes when the machine powers off after `RUNTIME OK`; with `RACH2_KERNEL=ia32` the 32-bit runc runs on the x86-64 kernel. `nix-containers` needs Nix and runs on x86-64 alone. Its preparation has Nix build the generation and writes `build/nix/containers.disk` with the systemd check's `mkdisk.sh` when the generation changed ([`nix-system.mk`](../../../../mk/nix-system.mk)), and each case, of [`host.nix-containers.json`](../../../cases/host.nix-containers.json), boots an overlay of that disk through [`check.py`](../check.py), which uses that check's machine. The last line runs one case by hand: it prints `containers: engine: pass`, or `containers: engine: fail:` with the first `bad:` line and the directory kept with the console, and its QEMU uses KVM where the host has it.

## Results

Measured on 2026-12-16: every part of the suite passes on both architectures and under the ia32 profile, in under two seconds of the guest's time under KVM. runc warns once for each container that `keyctl` is absent, and goes on without a session keyring. Seven calls of the refusal part are not in the kernel and fail with `ENOSYS`: `init_module`, `delete_module`, `kexec_load`, `swapon`, `acct`, `iopl` and `ioperm`; the probe names each. The 28 checks of `engine/guest.sh` pass with Docker 29.10.1 and containerd 2.4.1. ctr reports after an `exec -t` of a command that ended at once that it cannot resize a stopped container, as it does on Linux.

## Design

Each part writes a bundle under `/run/bundles` from the configuration `runc spec` writes, with the root `/ctr` read-only, the host name `ctr`, the cgroup `rach2-runtime/NAME`, new PID, network, IPC, UTS, mount and cgroup namespaces, and that configuration's read-only paths and Docker's masked ones, which add `/proc/interrupts` and `/sys/devices/virtual/powercap` to its own. The parts, in order:

* user: uid and gid 1000, the extra groups 5 and 1234, the umask 027, and no capability left after the exec, as on Linux for a user other than root.
* capabilities: runc's default three, bounding, permitted and effective alike, none ambient or inheritable, `no_new_privs`, and refusals of what the set leaves out: `sethostname`, `mknod`, `fchown`, `setuid`, raising a capability by `capset` or as ambient, and dropping one from the bounding set. Port 80 binds.
* namespaces: process 1 with no parent, `/proc` with the container's processes alone, the host name `ctr` while the host keeps its own, `/proc/self/cgroup` at the namespace's root, and a child's SIGTERM and SIGKILL to process 1 ignored.
* mounts: every line of `/proc/self/mountinfo` is a mount the configuration makes; the root and the cgroup tree are read-only, so are `/proc/sys` and `/proc/sysrq-trigger`, `/proc/kcore`, `/proc/acpi` and `/proc/interrupts` are masked, the `/proc/self/fd` link of an `O_PATH` descriptor of `/proc/uptime` names it from the container's root, and `mount` and `umount` are refused. The host's table keeps its length.
* network: `lo` alone, where the host has a TUN device, and no route out.
* terminal: `runc create` sends the pty master to a Unix socket and `runc start` runs the probe on `/dev/pts/0` of a devpts of its own, which controls its session. The check types a line and reads it back, reaps the process, which runc's exit left to process 1, and `runc delete` removes the container.
* signals: `runc kill` sends SIGUSR1 to the process's handler, and `runc run` passes on the SIGTERM it receives. The process is in its cgroup.
* exit: runc exits with the process's status, 7, and with 137 for a process `runc kill` ended with SIGKILL.
* seccomp: a policy that fails `mkdir` with errno 42 and kills a process that calls `sync`; `/proc/self/status` shows `Seccomp: 2`.
* devices: given `CAP_MKNOD`, the process makes nodes of `/dev/mem`'s number, a disk's and `/dev/null`'s; runc's device program refuses the first two at the open and lets the third through.
* refused: a host process cannot be signalled, traced or seen in `/proc`, a host file cannot be opened from the root or above it, and `open_by_handle_at`, `chroot`, `pivot_root`, `unshare`, `setns`, `reboot`, `settimeofday`, the module, `kexec_load`, `swapon`, `acct`, I/O port and `bpf` calls are refused.
* cleanup: `runc list` shows nothing, the state directory and the `rach2-runtime` cgroup are empty, and the processes and mounts of the start are all that is left, the kernel's threads aside, since a work queue makes and keeps one more as it needs it.

After each container the check also finds its state directory and its cgroup gone.

`engine/guest.sh` serves the fixture's pinned image from its registry on loopback and checks, in order:

* Docker: the native snapshotter and systemd's cgroup v2, a pull by digest, a run's output and exit status, a container's process 1, `docker exec` with input and with a terminal, a container with the restart policy `unless-stopped` and a named volume started again by the restart of dockerd, which systemd reports done with a new invocation, with the value `docker exec` wrote once into the volume, a new container that reads the volume after the first is removed with nothing left of it, a build whose `RUN` step's file is in the image, and no container left.
* containerd, in a namespace of its own: a pull onto native snapshots, a run's output and exit status, a task held by its shim, `ctr task exec` with input and with a terminal, the task and its shim outliving containerd's restart, which systemd reports done with a new invocation, a kill's status 137, the shim ending with the task, and nothing left.

## Limits

The containers run as the host's root, in no user namespace, and have no network but `lo`. Docker's networks, published ports, limits and store are proved by [the checks beside these](../docker/Readme.md).
