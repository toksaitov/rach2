# The cgroup hierarchy

The kernel keeps one cgroup v2 hierarchy from boot. Each live process belongs to one group. Its threads inherit that group on fork, and a process migration moves them together. The [cgroup2 file system](../../fs/cgroup2/Readme.md) shows the hierarchy. Each process also has a `cgroup` file in its proc directory.

## Interfaces

* `cgroup_member`, `cgroup_parent` and `cgroup_contains` give the current group and its ancestry. A cgroup namespace holds its root with `cgroup_get` and `cgroup_put` and registers its lookup through `cgroup_register_namespace`.
* A controller registers one permanent `struct cgroup_controller` at boot with `cgroup_register`. The core allocates zeroed state for each group and calls the controller's online operation. A failed online operation disposes of what it acquired. When the group's last reference goes, the offline operation frees any resources the controller owns, then the core frees the state. A removed group can remain alive through a reference to its charged resources.
* A controller supplies the names, modes and operations for its files. The parent's `cgroup.subtree_control` exposes named controllers to its children. A controller with no name supplies files independently of that setting. The core maintains the masks and enforces the domain rule against distributing resources from a populated non-root group.
* The fork hooks reserve and publish membership, undo a failed admission, and count the thread until exit. The migration hooks first check the whole process and then apply the accepted move. Time charges run with the scheduler lock held. Memory charges and migrations run with the big lock held. `cgroup.h` gives the callback contracts.

## Design

A group's directory, open control files, children, namespace roots and member records hold references to the group. Removal unlinks an empty leaf and retains its record while any of those holders need it. An exiting thread stops contributing to population at exit and retains its membership until it is reaped. A process with live threads still appears in the process view after its leader exits.

The big kernel lock covers tree changes, process migration and controller file operations. Publishing membership and changing the controller masks also take the scheduler lock, which protects the scheduler's reads of them and its CPU runtime counters. The population count changes along each affected branch. A migration leaves the count at the common ancestor and above it alone, so their watchers see no empty transition during the move.

## Limits

The hierarchy serves domain cgroups. The scheduler accounts total CPU runtime, including descendants. Resource policy is supplied by registered controllers: [the CPU, memory and process controllers and the freezer](../controllers/Readme.md), and [the BPF programs that judge its devices and packets](../device-bpf/Readme.md).
