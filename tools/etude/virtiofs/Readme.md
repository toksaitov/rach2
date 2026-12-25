# virtiofs shares for test guests

`share.sh` gives one QEMU guest a share through the pinned virtiofsd, read-only, of a directory or of the closure of some Nix store paths, or writable, of a disposable directory, which the guest mounts with `mount -t virtiofs TAG PLACE` ([virtiofs(5)](../../../man/man5/virtiofs.5)). A share of store paths lets every test guest of a host run the packages of the host's one store, with nothing copied: each guest reads the same files, and the host's collector keeps them while any guest may read them. `default.nix` gives virtiofsd, and the package the store case runs, from the pin in `nix/lock`.

## Use

```
sh tools/etude/virtiofs/share.sh start STATE -s /nix/store/...-hello-2.12.3
qemu-system-x86_64 ... \
    -object memory-backend-memfd,id=mem,size=256M,share=on -machine memory-backend=mem \
    $(sh tools/etude/virtiofs/share.sh qemu STATE store)
sh tools/etude/virtiofs/share.sh stop STATE
```

In the guest, `mount -t virtiofs -o ro store /nix/store` gives the closure at the paths the host has it at. `start STATE DIR` serves a directory instead, and `start STATE -w DIR` serves it writable. STATE is a new directory of the caller's, which holds the share's state until `stop`: the socket, virtiofsd's process ID and log, the collector's roots, the closure's list and the export's mount point. A guest's memory must be shared with virtiofsd, as the two QEMU arguments above make it.

A share serves one guest: virtiofsd ends when its guest goes. Two guests take two shares, each with its own STATE and tag, and may share the same paths.

`qemu` names the socket as STATE/socket, STATE as the caller wrote it. A socket's path has less than 108 bytes, so a caller whose STATE lies deep, as under a runner's work directory, starts QEMU in a directory near STATE and names STATE from there; virtiofsd makes the socket by the relative path `socket` in STATE.

## Results

The store case on the testing host, with x86-64 guests under QEMU's TCG, shares the closure of GNU hello, five paths of 40,044 KiB, glibc most of it. A guest's copy of the closure, the ext2 volume that `nix/guest-store/mkstore.sh` writes, takes 44,428 KiB of the host's disk; a guest's share takes 32 KiB, its STATE, and the guests read the store's own files. Ten guests save some 434 MiB of the host's disk, and more as the closure grows. From QEMU's start to the program's run, a guest took 1,287 to 1,515 ms on the share and 1,290 to 1,518 ms on the copy, in three runs: the boot does not change, and the program's run reads a few files of the store either way.

## Interfaces

* `start` returns once virtiofsd listens, with status 0. Its `-w` comes before a directory alone, never before store paths. It fails, with status 1 and a line `share: DETAIL` on standard error, when STATE exists, a path is not in `/nix/store` or is a derivation, the collector does not see the root of a path, the closure query fails or gives no paths, the closure holds a derivation, virtiofsd does not build, or it ends before it listens. A wrong usage is status 2. Nix's daemon does not see a root in a STATE on a file system that was mounted after the daemon started; it needs a restart, or STATE another place.
* `qemu` prints the device's arguments, `-chardev socket,id=share-TAG,...` and `-device vhost-user-fs-pci,...,tag=TAG,id=fs-TAG`, so that QMP's `device_del` names the device as `fs-TAG` and `chardev-remove` its socket as `share-TAG`.
* `stop` checks the daemon's boot and start time and uses a Linux pidfd to signal it and wait for its exit before removing the roots, the socket and the export's mount point. A daemon that has already gone needs no signal. If its identity cannot be read or it does not exit, `stop` fails and keeps the roots. An old PID-only record needs manual cleanup after the caller confirms that its daemon has ended. On success STATE keeps virtiofsd's log for the caller to remove. It does nothing for a STATE that is not there.
* `RACH2_VIRTIOFSD` names a virtiofsd to run in place of the pinned one, which `start` otherwise builds with `nix-build` and holds by the link STATE/virtiofsd.

## Design

### The export

A share of store paths serves exactly their closure, as `nix-store -qR` gives it. `start` refuses a derivation, among the paths or in their closure, since a derivation names its sources and builders. The export is built in a user and mount namespace of its own (`unshare --user --map-root-user --mount`): a tmpfs, with a read-only bind of each path of the closure and nothing else, itself made read-only. virtiofsd runs in that namespace, confined to the export (`--sandbox chroot`), so the guest reaches no other store path, no profile, no key, no `/nix/var` with its database and its daemon's socket, and no file of the host's account. In the store case the guest lists `/nix/store` and finds the closure's paths and no other name.

The store's files are root's. In the namespace, which maps only the caller's account, they belong to the overflow user 65534, which `--translate-uid map:0:65534:1` and its gid twin give back to the guest as root's, as a guest's own store has them.

A share of a directory serves it as it is, with `--sandbox none`, for a test's own tree, and with `-w` lets the guest change it as far as the account that runs virtiofsd may: a file the guest makes is that account's on the host.

### Read-only on both sides

The host refuses every change but to a share of `-w`: virtiofsd runs with `--readonly`, and for store paths the binds are read-only and the files are not virtiofsd's to change. A store is never served writable; `-w` takes a directory alone. A guest that mounts the share writable is refused each change with EROFS, as the share case checks. A guest mounts it read-only too, so that its own kernel refuses the change first.

### The collector's roots

`start` holds an indirect root of Nix's collector for each path it is given, `STATE/roots/N`, registered by `nix-store --add-root`, before it reads the closure. The roots hold the closure for as long as the share lives, so the host's collector deletes no path a guest may read, while it deletes other paths as it always does; `stop` removes the roots. A path is collectable again once no share and no other root holds it. Each share holds roots of its own, so the last guest to go lets the paths go, whichever it is.

A share needs no lock of its own. The guest's view never changes, since store paths are never changed in place, and the roots are the only state two shares have in common. A lock a guest takes on a shared file is the guest's own: Rach2's FUSE sends no lock request, so two guests do not see each other's locks.

### Each guest's own state

A guest's writable state is its own: its temporary files, its machine identity and its homes are on its own root, RAM or disk, never on the share. Its boot and recovery files, the kernel, the root and its init, never come from the share either: the share is mounted once process 1 runs, so a guest whose share is gone still starts.

### Recovery

When virtiofsd dies, a guest's requests on the share wait for answers that cannot come, as [the kernel's Readme](../../../rach2/sys/fs/virtiofs/Readme.md#the-daemons-death) says, until a forced unmount ends them or the host takes the device out. Other guests, each with its own virtiofsd, go on. The host stops the share, which lets its roots go, and starts the guest again on a new share; or, for a guest that goes on running, as the write case does, starts a new share and gives the guest a new device for it through QMP: `device_del` of `fs-TAG`, `chardev-remove` of `share-TAG`, then `chardev-add` of the new socket and `device_add` of a `vhost-user-fs-pci` with the same tag. A script that dies leaves its roots in STATE/roots; they hold the paths until `stop` runs or STATE is removed, after which the collector finds the links gone and drops them.

## Limits

* The suite runs its guests from one account, since etude's cases gain no rights and cannot become another. Two accounts are shown by `accounts.sh`, which root runs by hand ([Tests](#tests)); its accounts are user ids with no name, login or other group, and it is for x86-64 alone.
* A share of store paths is read-only. A test that changes its store takes a copy on its own disk, as [nix/guest-store](../../../nix/guest-store/Readme.md) writes it.
* A writable share serves one guest's tree, which the host may change too, as virtiofs(5) says; virtiofsd runs as the caller, so the guest's root cannot give a file another owner.
* virtiofsd's file handles are off for a share of store paths: the user namespace cannot open by handle, which virtiofsd says once in its log.

## Tests

`tests/run virtiofs` runs the share cases, `host.virtiofs.share-i686` and `host.virtiofs.share-x86-64`, the write cases, `host.virtiofs.write-i686` and `host.virtiofs.write-x86-64`, and on x86-64 the store case, `host.virtiofs.store`, each a case of `tests/system/virtiofs/run.sh` ([tests/cases/host.virtiofs.json](../../../tests/cases/host.virtiofs.json)). The share and write cases are those of [the kernel's Readme](../../../rach2/sys/fs/virtiofs/Readme.md#tests). The store case, `store.sh`, boots two guests whose process 1 is `store.c`, each on a share of its own of GNU hello's closure and of a path of the run's own. Each guest finds the closure's paths and no other name in `/nix/store`, runs hello, has its loader list libc from the store, maps the loader to run, is refused a writable shared map, a write, a new file or directory, a removal and a change of mode with EROFS, and keeps its own machine identity, home and temporary file. While both run, the host's collector refuses to delete the run's path and deletes another the run added. The host then kills guest a's virtiofsd; guest b runs hello again, guest a unmounts by force and powers off, and starts again on a new share, while the run's path stays held by b's. Once both have gone, the collector deletes the run's path and Nix finds the closure unchanged. A third guest runs the same from the copy on its disk, and the case prints what it measured. A failure prints the whole console of each guest before the verdict, as `accounts.sh` does.

`sh tests/system/virtiofs/accounts.sh UID_A UID_B`, run by root on x86-64 and not a case of the suite, boots two guests at once, each with its virtiofsd and its collector's roots under a user id of its own. Both run hello from the host's store at the same paths and are refused every write to it, as in the store case. Both then mount one tree through a writable share of their own account's, in which each account has a directory of mode 0700 and a file of mode 0600. The guest's root reads and changes its own account's files; the host refuses it the other's, to list, read, write, cut, remove, move, link or make a file in, and to change the mode of. The script ends by finding both accounts' files as they were left, with what each guest made its own account's, and that neither account can reach the socket of the other's virtiofsd.
