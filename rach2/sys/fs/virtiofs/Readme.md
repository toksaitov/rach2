# virtiofs

virtiofs shows a directory that the host serves to the virtual machine, through a virtio file system device and a daemon on the host such as virtiofsd. The kernel speaks FUSE's protocol to the daemon over the device's queues, and every operation, cache and limit of a FUSE mount applies ([FUSE](../fuse/Readme.md)). The test guests read the host's Nix store this way, read-only, so that no guest carries a copy of the packages it runs, and a test changes a disposable tree of its own through a writable share ([the shares](../../../../tools/etude/virtiofs/Readme.md)).

## Use

```sh
mount -t virtiofs -o ro TAG /nix/store
mount -t virtiofs TAG /mnt
```

[virtiofs(5)](../../../../man/man5/virtiofs.5) describes the mount, the host's side and the errors.

## Interfaces

`virtiofs_start`, which `components_start` calls after `fuse_start`, registers the type `virtiofs`, whose operations are FUSE's with its own unmount, and the driver of `VIRTIO_ID_FS`, and binds each device virtio-pci found ([virtio](../../virtio/Readme.md)). A device bound later through `/sys/bus/pci/drivers/virtio-pci/bind` is bound by the same probe.

The part reaches FUSE through `transport.h` alone: `fuse_conn_new` with the device's kick, `fuse_conn_limit_pages`, `fuse_mount_conn`, which mounts a connection a transport of the kernel made, `fuse_dequeue`, `fuse_reply_room`, `fuse_delivered`, `fuse_reply` and `fuse_conn_abort`.

## Sources and license

The device follows virtio 1.2, 5.11. The choice of queue for each request, the bound on a request's pages and the treatment of INTERRUPT follow [Linux's fs/fuse/virtio_fs.c](https://github.com/torvalds/linux/blob/master/fs/fuse/virtio_fs.c); [Linux's virtiofs page](https://docs.kernel.org/filesystems/virtiofs.html) describes the transport.

## Design

| File | What it does |
| --- | --- |
| `virtiofs.h` | the device's record, which the two files share |
| `virtiofs.c` | the binding, the removal and the mount type |
| `queue.c` | requests on the queues and the worker thread `kvirtiofs` |

The binding reads the device's tag and its count of request queues from its configuration and takes up to four request queues and the high-priority queue, queue 0, with indirect tables of 256 descriptors, a page each, sixteen to a queue. It waits for its memory as long as there is none, as Linux's virtio_fs_probe does. It does not take `VIRTIO_FS_F_NOTIFICATION`, so the daemon sends no notification, as Linux takes none. A device with no tag, with no request queue, without interrupts or with a tag another device has is refused, as Linux refuses it.

A request is a chain of whole pages: the message, which the device reads, then room for the reply, which it writes, sized by `fuse_reply_room`, the largest body the request takes. FORGET and BATCH_FORGET go on the high-priority queue with no room, and every other request on the request queues in turn. A READ or a WRITE carries at most as many pages as one chain's descriptors less four, 252, which `fuse_conn_limit_pages` gives the connection before INIT, as Linux bounds `max_pages_limit` by its queue. INTERRUPT is given back to the connection with ENOSYS and never sent, as Linux's virtiofs sends none: the client's wait then goes on until the answer or SIGKILL. The device keeps up to 64 pages between requests.

The connection's kick, a completion and the device's removal mark the device's work and wake `kvirtiofs`, which takes no lock for its work but the connection's, as the calls on a mount do ([FUSE](../fuse/Readme.md#design)): at its turn at a device (`turn_begin`) the queues' requests and the spare pages are the thread's alone, and a teardown first says that it comes and waits for the turn's end. The thread first passes the replies the device returned to the connection, then takes the connection's requests and adds them to the queues until the connection has none or a queue is full; a request a full queue could not take is held and goes first once that queue has room, before any other is taken. A queue's completion runs from its interrupt, and only puts the request on the device's list under the device's spinlock. A reply shorter than its header, longer than its room or than what the device wrote, or naming another request ends its request with EIO; DESTROY returned with nothing written is done, since virtiofsd writes no reply to it, as Linux takes it. A reply longer than a page goes to the connection page by page (`fuse_reply_parts`), so that no reply is lost for want of memory. A request that is refused memory waits for reclaim in the thread, for four seconds at most (`refusal_wait_work`), since the program that asked sleeps in a call of its own that was refused nothing and would end with ENOMEM.

A mount brings the queues up if they are down, makes a connection whose kick is the device's, and waits in `fuse_mount_conn` for INIT's answer. Its unmount is FUSE's first, which sends DESTROY and ends the connection, then the device is reset and every request it held is freed, so that nothing the old connection sent is written after it; the next mount starts the queues again. A device taken away is described under [the daemon's death](#the-daemons-death).

### Locks

The list of the devices has a spinlock, `virtiofs_devices`, over each one's count of holders, its mount and whether it has gone. The bound device, its mount and the thread at its turn each hold the record, and the last to let go takes it off the list and frees it, as Linux counts a `virtio_fs`. A device's own spinlock, `virtiofs`, is over the requests it has returned and whose turn it is. A mutex, `virtiofs_device`, is held to bring the queues up and to tear them down, so that a removal, a mount and an unmount of one device do so one after another. It is not held while a mount waits for INIT, nor while an unmount waits for DESTROY, since the removal is what ends such a wait.

### Writing

A share the daemon serves writable takes every change as any FUSE mount does: a write goes to the daemon at once, as a WRITE that carries the open's flags, and returns once the daemon has written the bytes to the host's file, so that a write that returned is the host's whatever becomes of the daemon or the guest. sync(2), and syncfs(2) of one of its files, ask the daemon with SYNCFS to write its volume to the host's disk. virtiofsd appends a WRITE that carries O_APPEND at the end of the host's file, whatever offset the guest sent, so appends of the guest and the host interleave whole. The guest sees the host's changes through FUSE's caches alone, by the validity and the open flags the daemon gives. Under virtiofsd's default, `--cache auto`, a name or attributes stay a second, an absent name is not kept, an open drops the file's pages, and FUSE_AUTO_INVAL_DATA drops them at a read once the attributes have expired and the modification time read again has changed; a write of the guest's expires the file's attributes, so the next read of any of its clients reads them again. [virtiofs(5)](../../../../man/man5/virtiofs.5) gives the rules a user meets.

### The daemon's death

The guest cannot see the daemon die, since QEMU's vhost-user device reports nothing, and QEMU cannot give a device a new daemon. The host takes the device out instead, with QMP's `device_del`, which the ACPI hot plug of [the slot](../../acpi/Readme.md) passes to virtio-pci: `virtiofs_removed` ends the connection, so that each request the daemon held ends with ECONNABORTED and each later one with ENOTCONN, resets the device and lets it go. The mount stays, answering ENOTCONN, until it is unmounted, which frees the device's record. A new device with the same tag, which `device_add` puts in with a new daemon, is bound as it comes, since a device that has gone holds no tag, and mounts as any other.

## Limits

* One mount of a tag at a time: a second is EBUSY, where Linux shares the first one's superblock. A bind mount shows it elsewhere.
* The daemon's death is not seen: its requests wait until SIGKILL, as on Linux, until `umount2(2)` with `MNT_FORCE` ends them, which Linux's virtiofs refuses, or until the host takes the device out. A mount of the same device after it waits for an INIT no daemon answers until a signal ends it.
* A WRITE carries the open's O_APPEND, where Linux sends the description's flags of the moment. One that fcntl(2) sets later does not reach the daemon, so such a write lands where the guest's view of the file's end puts it, which a change of the host's in the last second may have moved; one that fcntl(2) clears still has the daemon append.
* No DAX window, no notification queue and no option, Linux's `dax` among them.

## Tests

`tests/run virtiofs` boots, on each architecture, the share case, `host.virtiofs.share-i686` or `host.virtiofs.share-x86-64`, on a share of a small tree that [`tools/etude/virtiofs/share.sh`](../../../../tools/etude/virtiofs/Readme.md) serves through the pinned virtiofsd, and the guest powers off after its result; `sh tests/system/virtiofs/run.sh share_i686` or `share_x86_64` runs it by hand once the kernel, `images/virtiofs-test.krffs` and `utils/sbin/test/virtiofs-guest` are built. `check.c` refuses a tag no device has and an option; mounts the share writable and sees the host refuse a new file, a write, a directory, a removal and a change of mode with EROFS, and a second mount of the tag with EBUSY; then mounts it read-only, which the guest refuses to change itself, and reads a small file, its attributes, a link, `statfs`, a file of 3 MiB by reads of 1 MiB, at an offset, past its end and with `O_DIRECT`, maps it privately and shared, lists a directory of 300 names, runs a program from the share and calls `sync`, after which the host finds the SYNCFS in virtiofsd's log while the share is still mounted. It then has the host stop virtiofsd, sees a lookup wait for the answer, which a forced unmount ends with ECONNABORTED, unmounts, and sees a new mount wait for INIT until SIGKILL ends it, with no mount left.

The write cases, `host.virtiofs.write-i686` and `host.virtiofs.write-x86-64`, are [`write.sh`](../../../../tests/system/virtiofs/write.sh), whose guest runs `write.c` on a writable share of a scratch tree; `sh tests/system/virtiofs/run.sh write_i686` or `write_x86_64` runs one by hand once the kernel and `images/virtiofs-write-test.krffs` are built. At each line `VIRTIOFS HOST STEP` the host checks or changes the tree and answers on the console. The guest makes files, a file of 1 MiB, a link, a hard link, a rename, a mode, a time, a truncation, removals, a patch and two lines appended through the open that made their file, with one of the host's between them, which the host finds in its tree and the guest reads back through a new mount; reads a file the host rewrote anew at its next open, and after a second the host's longer file, removal, new file and rename and the rewrite of a file it held open; writes 256 records of `both` and appends 256 lines to `log` from four processes while the host rewrites its 64 records and appends its lines, after which both sides find every record and line whole and in order, and the host's 64 records byte for byte those of its last round, which the count of its lines gives. The host then kills virtiofsd and finds the 16 records of `durable` the guest was answered for; takes the device out with `device_del`, which ends the guest's waiting write with ECONNABORTED and leaves the mount answering ENOTCONN; and puts in a new device of the same tag with a new virtiofsd, through which the guest finds the 16 records and writes the 17th.

On x86-64 the store case, `host.virtiofs.store`, runs a program of Nix in two guests on shares of one store, loses one guest's daemon and starts that guest again, as [the share's Readme](../../../../tools/etude/virtiofs/Readme.md#tests) describes.
