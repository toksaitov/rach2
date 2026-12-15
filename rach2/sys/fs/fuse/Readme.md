# FUSE

FUSE lets a process serve a file system through the character device `/dev/fuse`. The VFS presents the daemon's nodes through ordinary file and directory descriptors. The kernel passes reads and writes through to the daemon and holds its node identities while the VFS uses them.

## Interfaces

[fuse(4)](../../../../man/man4/fuse.4) describes the device and the mount data. [fusectl(5)](../../../../man/man5/fusectl.5) describes the connection controls. [fuse3(1)](../../../../man/man1/fuse3.1) describes the installed helpers.

`transport.h` gives a transport the connection, queue and reply interfaces. `protocol.h` gives the wire layout. A transport takes a connection reference while it can deliver messages and replies, and calls `fuse_conn_abort` before its final put. A dequeued request stays valid until `fuse_delivered`. A transport with a worker gives the connection a kick that wakes the worker without sleeping.

## Sources and license

The wire values and layouts follow [Linux's FUSE UAPI header](https://github.com/torvalds/linux/blob/master/include/uapi/linux/fuse.h). [Linux's FUSE overview](https://docs.kernel.org/filesystems/fuse/fuse.html) describes the connection, interrupt and abort rules.

## Design

The device's open file description owns one connection. Duplicates and passed descriptors share it. A mount takes a second reference. The last device close aborts the connection, and the last mount release withdraws its control directory. A control file that is still open keeps its own reference.

The big kernel lock protects the queues and request state. The scheduler gives it back while either side sleeps. Dequeue takes a transport reference before a user copy can sleep. Replies match a delivered request by its connection-local identity. They enter a kernel buffer, then the client copies data in its own address space. A late reply to a canceled request finds no matching identity. Lookup references are returned with FORGET or BATCH_FORGET after the last kernel hold on a node.

## Limits

The device path takes one request or reply per scalar I/O call. Shared writable mappings need the later cache work. The VFS applies mode checks to every mount. The transport and VFS still need the shared vector I/O, subtype, permission and name-change interfaces before they can serve unmodified libfuse mounts.

## Tests

* `ARCH=i686 sh tests/system/fuse/core/run.sh` and `ARCH=x86_64 sh tests/system/fuse/core/run.sh` boot the standalone wire case. It checks device readiness, INIT with an older daemon, malformed and repeated replies, descriptor passing over a Unix socket, the mount owner check, read and write data across address spaces, the control directory, both ways to abort a pending read and lazy detach. The guest powers off after its result.
