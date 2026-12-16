# FUSE

FUSE lets a process serve a file system through the character device `/dev/fuse`. The VFS presents the daemon's nodes through ordinary file and directory descriptors. The kernel passes reads and writes through to the daemon and holds its node identities while the VFS uses them. An ordinary user mounts one through `fusermount3`, as libfuse 2 and 3 do on Linux.

## Interfaces

[fuse(4)](../../../../man/man4/fuse.4) describes the device, the mount data, who may reach a mount and how a connection ends. [fusectl(5)](../../../../man/man5/fusectl.5) describes the connection controls. [fuse3(1)](../../../../man/man1/fuse3.1) describes the installed helpers. [mount(2)](../../../../man/man2/mount.2) names the types an ordinary user may mount in a user namespace and the dotted names of subtypes.

`transport.h` gives a transport the connection, queue and reply interfaces. `protocol.h` gives the wire layout. A transport takes a connection reference while it can deliver messages and replies, and calls `fuse_conn_abort` before its final put. A dequeued request stays valid until `fuse_delivered`. A transport with a worker gives the connection a kick that wakes the worker without sleeping.

`device.h` gives the system calls what is particular to `/dev/fuse`: `fuse_device_is`, and `fuse_device_writev` and `fuse_device_readv`, which take one whole message from a vector or scatter one into it, since a daemon's message may not be split across calls.

## Sources and license

The wire values and layouts follow [Linux's FUSE UAPI header](https://github.com/torvalds/linux/blob/master/include/uapi/linux/fuse.h). [Linux's FUSE overview](https://docs.kernel.org/filesystems/fuse/fuse.html) describes the connection, interrupt and abort rules.

## Design

Each open of the device makes a connection, kept in the description's `struct fuse_dev`. Duplicates and passed descriptors share it, and `FUSE_DEV_IOC_CLONE` points a fresh description at the connection of a mounted one, as libfuse's threads with `clone_fd` ask. The connection counts its descriptions; the close of the last one aborts it. A mount takes a reference of its own, and the last mount release withdraws its control directory. A control file that is still open keeps its own reference.

The big kernel lock protects the queues, the request state and the node table. The scheduler gives it back while either side sleeps. Dequeue takes a transport reference before a user copy can sleep. Replies match a delivered request by its connection-local identity. They enter a kernel buffer, then the client copies data in its own address space. A late reply to a canceled request finds no matching identity. Lookup references are returned with FORGET or BATCH_FORGET after the last kernel hold on a node. A message with identity 0 is a notification; the three that invalidate or delete an entry are checked and taken, and change nothing, since the kernel keeps no cache of names or attributes.

A mount is checked against its device: it must be `/dev/fuse` opened in the mounter's user namespace, and its connection must be new. `mount_privileged` in `syscall_fs.c` lets a caller privileged over its own mount namespace mount `fuse` and its subtypes, as Linux's `FS_USERNS_MOUNT`. The type's `option` takes `subtype=`, so `fuse.sshfs` mounts `fuse` with the subtype the mount tables show. The mount owner's ids are kept in the first user namespace, and `fuse_permission` refuses any process whose ids are not all the owner's unless `allow_other` is set. Without `default_permissions` the mount sets the VFS's `permission` hook (`daemon_judges`), so that the kernel checks no mode bits and the daemon judges each request by the ids it carries.

A client's request waits for a process, the daemon, that may itself walk paths. The mount sets `names_by_upcall`, so the VFS begins its change of the walk sequence after the type's create, unlink or rename returns; inside the change the daemon's own full walks would wait for it to end. The types clear `ns_serialised` for the same reason, and the big kernel lock alone orders the node table.

A daemon's ENOSYS stops a request for the rest of the mount, as Linux treats it: OPEN and OPENDIR, whose files and directories then open with no handle and are not released; FLUSH, FSYNC and FSYNCDIR; and CREATE, after which a new file is made with MKNOD and opened with OPEN. A file made by CREATE keeps its handle on the node (`made`) for the open that follows; a mknod(2) of a regular file comes the same way, and a handle no open takes is released with RELEASE, without waiting for its reply, when the node's last hold goes.

An abort, by the last device close, the control file or a forced unmount (`umount_begin`), ends each request the daemon holds with ECONNABORTED and every later one with the connection's error, ENOTCONN, as Linux does; the daemon's next read is ENODEV. The unmount of a `fuseblk` mount first sends DESTROY and waits for its answer, as Linux does for a block-backed mount, so that a daemon such as ntfs-3g has written its volume back before `umount` returns.

## Limits

* Shared writable mappings need the later cache work.
* The kernel never sends ACCESS, since the VFS's access check cannot tell `access(2)` from a walk's search check, nor the extended attribute requests, which answer EOPNOTSUPP, nor READDIRPLUS, nor DESTROY to a `fuse` mount, which Linux too sends only to `fuseblk`.
* CREATE carries O_RDWR, O_CREAT and O_EXCL in place of the open's own flags, which the VFS's create does not pass, and is sent from minor 12 on.
* Without `default_permissions` the VFS still checks that only the owner changes a file's mode or owner.

## Tests

* `ARCH=i686 sh tests/system/fuse/core/run.sh` and `ARCH=x86_64 sh tests/system/fuse/core/run.sh` boot the standalone case, and the guest powers off after its result. `check.c` checks device readiness, INIT with an older daemon, malformed and repeated replies, descriptor passing over a Unix socket, the mount owner check, read and write data across address spaces, the control directory, both ways to abort a pending read, ECONNABORTED and then ENOTCONN, and lazy detach. `user.c` mounts a passthrough file system over a tmpfs as user 1000, through a helper that does what `fusermount3` does, once with `default_permissions` and `allow_other` and once without. It also mounts `fuseblk` over a loop device and checks that the unmount waits for DESTROY's answer, and that a mount table opened before a mount shows it at the read, as fusermount3's `auto_unmount` needs. Its daemon reads by `read` and `readv` in turn, replies by `writev`, refuses OPEN, OPENDIR and FLUSH once, and serves CREATE or refuses it; the user makes, moves, links, lists, truncates and removes files, and the case checks the mount tables, who judges a mode, root's EACCES without `allow_other`, EBUSY while a file is open, a forced unmount under a waiting read, and ENOTCONN after the daemon is killed.
