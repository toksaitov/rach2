# The cgroup2 file system

The cgroup2 file system exposes [the unified hierarchy](../../proc/cgroup/Readme.md). The kernel mounts it at `/sys/fs/cgroup` during boot. A privileged caller can mount another view with `mount -t cgroup2 none DIR`.

## Interfaces

[cgroup2(5)](../../../../man/man5/cgroup2.5) describes the files, delegation and the `nsdelegate` mount option. [fork(2)](../../../../man/man2/fork.2) describes `clone3` with `CLONE_INTO_CGROUP`.

## Design

Each group has one inode for its directory and one for each control file. The file inodes keep their own modes and owners for delegation. Mounts and binds reference the same groups. A reader of `cgroup.events` sees whether the group or any descendant holds a live thread, and whether the group is frozen, which [the freezer](../../proc/controllers/Readme.md) sets. Each change of either value posts an inotify modification event for every mounted view, to the watch of the group's directory and then to the file's own, as each change of a controller's file of events does (`cgroup2_file_changed`). [Control groups](../../proc/cgroup/Readme.md) names the locks the operations take. The mode and the owners of a file change under a spinlock and by a count of the changes, so that a `stat` and the check of a move give those of one change (`cgroup2_attrs`).

## Tests

* `tests/run cgroup2` boots [the check](../../../../tests/cases/machine/cgroup2_guest.c) as process 1 of a RAM root in QEMU, on two processors of either architecture. It is the case of [`machine.cgroup2.json`](../../../../tests/cases/machine.cgroup2.json).
* The case uses `clone3` to place a service in a new cgroup. It reads the worker and thread IDs after the launcher exits, moves the process, removes a killed group as soon as its list reads empty, checks population changes through inotify, and kills the service subtree while a sibling process survives. A delegated user moves its own process and is refused a move of another user's process in the same subtree.
