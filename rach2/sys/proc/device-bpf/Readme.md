# The device programs of a cgroup

This part gives [bpf(2)](../../../../man/man2/bpf.2) for the one kind of program a container runtime and systemd need from it: the eBPF programs of type `BPF_PROG_TYPE_CGROUP_DEVICE` that decide which devices the members of a [cgroup](../cgroup/Readme.md) may open or make. Docker's runc starts no container without them, and systemd enforces a unit's `DeviceAllow=` and `DevicePolicy=` only through them.

## Interfaces

* `bpf(2)` takes `BPF_PROG_LOAD`, `BPF_PROG_ATTACH`, `BPF_PROG_DETACH`, `BPF_PROG_QUERY`, `BPF_PROG_GET_FD_BY_ID`, `BPF_PROG_GET_NEXT_ID` and `BPF_OBJ_GET_INFO_BY_FD`, on i686 as call 357 and on x86-64 as 321, with 357 for a 32-bit program, whose attributes have the same layout.
* The part sets the device policy of [devfs](../../fs/devfs.h), which every open of a device and every `mknod` of one asks. An open of a device node of tmpfs or ext2 asks it before the device's own open, as Linux's `inode_permission` asks the device cgroup, so that a number the program refuses is `EPERM` whether or not a device has it.
* It keeps each group's programs as a cgroup controller with no name and no files.
* `devbpf.h` gives the checker and the interpreter, which nothing else calls.

## Design

`prog.c` checks a program in one pass over its instructions. Since jumps go only forward, each instruction's state is known once every jump to it and the instruction before it have been seen. A register is unset, the context pointer, or a value with a known number of significant bits. That is enough to prove each load reads the context, the pointer never leaves the program, and R0 is 0 or 1 at every exit. The interpreter runs only what the checker accepted, so it reads a field of the context where the program loads through the pointer and needs no bounds check of its own.

`bpf.c` keeps the loaded programs on one list under the big lock, each counted by its open descriptions and the groups it is attached to. A group's programs share one set of flags, as Linux keeps them. The policy walks from the caller's group to the root as Linux builds the effective list: a group's own programs, then an ancestor's while none were found or the ancestor attached them with `BPF_F_ALLOW_MULTI`. A removed group keeps its programs until its last reference goes.

## Limits

Maps, helpers, links, BTF, pinning and every other program type answer `EINVAL`. The checker refuses multiplication, division, byte swaps, the stack and back jumps, which neither runc's nor systemd's device programs use. A tag is the start of the program's SHA-256, not Linux's SHA-1. `rach2/syscalls.md` lists the calls of the architectures' tables and so leaves out `bpf`, which the part registers at boot.

## Tests

* `tests/run devbpf` boots [the check](../../../../tests/cases/machine/devbpf_guest.c) as process 1 of a RAM root in QEMU, on either architecture, and with `RACH2_KERNEL=ia32` as a 32-bit program on the x86-64 kernel. It is the case of [`machine.devbpf.json`](../../../../tests/cases/machine.devbpf.json).
* The case has the checker refuse a dozen unsafe programs, then loads runc's program for one device rule, attaches it, replaces it with another as runc does on an update, adds a child group's own program and detaches each as systemd does. After each step a probe moved into the group opens `/dev/null` and `/dev/zero`, as root, and after `setuid` and `execve`; the case also checks the replacement probe, the ids, the information and the refusals to an unprivileged caller.
