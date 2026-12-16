# virtiofs

virtiofs shows a directory that the host serves to the virtual machine, through a virtio file system device and a daemon on the host such as virtiofsd. The kernel speaks FUSE's protocol to the daemon over the device's queues, and every operation, cache and limit of a FUSE mount applies ([FUSE](../fuse/Readme.md)). The test guests read the host's Nix store this way, so that no guest carries a copy of the packages it runs ([the shares](../../../../tools/etude/virtiofs/Readme.md)).

## Use

```sh
mount -t virtiofs -o ro TAG /nix/store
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

The binding reads the device's tag and its count of request queues from its configuration and takes up to four request queues and the high-priority queue, queue 0, with indirect tables of 256 descriptors, a page each, sixteen to a queue. It does not take `VIRTIO_FS_F_NOTIFICATION`, so the daemon sends no notification, as Linux takes none. A device with no tag, with no request queue, without interrupts or with a tag another device has is refused, as Linux refuses it.

A request is a chain of whole pages: the message, which the device reads, then room for the reply, which it writes, sized by `fuse_reply_room`, the largest body the request takes. FORGET and BATCH_FORGET go on the high-priority queue with no room, and every other request on the request queues in turn. A READ or a WRITE carries at most as many pages as one chain's descriptors less four, 252, which `fuse_conn_limit_pages` gives the connection before INIT, as Linux bounds `max_pages_limit` by its queue. INTERRUPT is given back to the connection with ENOSYS and never sent, as Linux's virtiofs sends none: the client's wait then goes on until the answer or SIGKILL. The device keeps up to 64 pages between requests.

The connection's kick, a completion and the device's removal mark the device's work and wake `kvirtiofs`, which runs under the big lock, as a kernel thread does. It first passes the replies the device returned to the connection, then takes the connection's requests and adds them to the queues until the connection has none or a queue is full; a request a full queue could not take is held and goes first once that queue has room, before any other is taken. A queue's completion runs from its interrupt without the big lock (`irq_unlocked`), and only puts the request on the device's list under the device's spinlock. A reply shorter than its header, longer than its room or than what the device wrote, or naming another request ends its request with EIO; DESTROY returned with nothing written is done, since virtiofsd writes no reply to it, as Linux takes it. A reply longer than a page is gathered into one buffer for `fuse_reply`.

A mount brings the queues up if they are down, makes a connection whose kick is the device's, and waits in `fuse_mount_conn` for INIT's answer. Its unmount is FUSE's first, which sends DESTROY and ends the connection, then the device is reset and every request it held is freed, so that nothing the old connection sent is written after it; the next mount starts the queues again. A device removed through virtio-pci ends its mount's connection, is reset and let go, and its record stays until the mount is unmounted.

## Limits

* One mount of a tag at a time: a second is EBUSY, where Linux shares the first one's superblock. A bind mount shows it elsewhere.
* The daemon's death is not seen: its requests wait until SIGKILL, as on Linux, or until `umount2(2)` with `MNT_FORCE` ends them, which Linux's virtiofs refuses. A mount after it waits for an INIT no daemon answers until a signal ends it.
* No DAX window, no notification queue and no option, Linux's `dax` among them.

## Tests

`tests/run virtiofs` boots, on each architecture, the share case, `host.virtiofs.share-i686` or `host.virtiofs.share-x86-64`, on a share of a small tree that [`tools/etude/virtiofs/share.sh`](../../../../tools/etude/virtiofs/Readme.md) serves through the pinned virtiofsd, and the guest powers off after its result; `sh tests/system/virtiofs/run.sh share_i686` or `share_x86_64` runs it by hand once the kernel, `images/virtiofs-test.krffs` and `utils/sbin/virtiofs-guest` are built. `check.c` refuses a tag no device has and an option; mounts the share writable and sees the host refuse a new file, a write, a directory, a removal and a change of mode with EROFS, and a second mount of the tag with EBUSY; then mounts it read-only, which the guest refuses to change itself, and reads a small file, its attributes, a link, `statfs`, a file of 3 MiB by reads of 1 MiB, at an offset, past its end and with `O_DIRECT`, maps it privately and shared, lists a directory of 300 names, runs a program from the share and calls `sync`. It then has the host stop virtiofsd, sees a lookup wait for the answer, which a forced unmount ends, unmounts, and sees a new mount wait for INIT until SIGKILL ends it, with no mount left.

On x86-64 the store case, `host.virtiofs.store`, runs a program of Nix in two guests on shares of one store, loses one guest's daemon and starts that guest again, as [the share's Readme](../../../../tools/etude/virtiofs/Readme.md#tests) describes.
